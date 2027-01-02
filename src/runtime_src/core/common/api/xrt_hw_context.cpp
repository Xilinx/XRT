// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2022-2026 Advanced Micro Devices, Inc. All rights reserved.

// This file implements XRT xclbin APIs as declared in
// core/include/experimental/xrt_queue.h
#define XRT_API_SOURCE         // exporting xrt_hwcontext.h
#define XCL_DRIVER_DLL_EXPORT  // exporting xrt_xclbin.h
#define XRT_CORE_COMMON_SOURCE // in same dll as coreutil
#include "core/include/xrt/xrt_hw_context.h"
#include "hw_context_int.h"

#include "core/include/xrt/detail/span.h"
#include "core/include/xrt/experimental/xrt_ext.h"

#include "core/common/buffer_dumper.h"
#include "core/common/config_reader.h"
#include "core/common/device.h"
#include "core/common/message.h"
#include "core/common/query_requests.h"
#include "core/common/time.h"
#include "core/common/trace.h"
#include "core/common/usage_metrics.h"
#include "core/common/utils.h"
#include "core/common/shim/hwctx_handle.h"
#include "core/common/xdp/profile.h"

#include "bo_int.h"
#include "elf_int.h"
#include "xclbin_int.h"

#include "core/common/aiebu/src/cpp/include/aiebu/aie_datatype.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>

namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers, bugprone-implicit-widening-of-multiplication-result)
constexpr std::size_t
operator""_kb(unsigned long long v) { return 1024U * v; }

constexpr std::size_t
operator""_mb(unsigned long long v) { return 1024U * 1024U * v; }

constexpr double
operator""_mhz(long double v) { return static_cast<double>(v) * 1'000'000.0; }
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers, bugprone-implicit-widening-of-multiplication-result)

template <typename T>
using span = xrt::detail::span<T>;

// Dumps the content into a file with given size from given offset
static void
dump_data_to_file(const std::string& fname, span<char> data)
{
  std::ofstream ofs(fname, std::ios::out | std::ios::binary);
  if (!ofs.is_open())
    throw std::runtime_error("Failure opening file " + fname + " for writing!");

  ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
}

// Convert experimental string config to cfg_param_type (uint32 values).
// Non-numeric values (e.g. context name) are omitted.
static xrt::hw_context::cfg_param_type
to_cfg_param_type(const xrt::hw_context::cfg_type& cfg)
{
  xrt::hw_context::cfg_param_type out;
  for (const auto& [key, val] : cfg) {
    try {
      std::size_t pos = 0;
      auto ul = std::stoul(val, &pos, 0);
      if (pos != val.size())
        continue;
      if (ul > std::numeric_limits<uint32_t>::max())
        continue;

      out[key] = static_cast<uint32_t>(ul);
    }
    catch (const std::exception&) {
      continue;
    }
  }
  return out;
}

// Convert cfg_param_type scalar map to cfg_type string map
static xrt::hw_context::cfg_type
to_cfg_type(const xrt::hw_context::cfg_param_type& cfg)
{
  xrt::hw_context::cfg_type out;
  for (const auto& [key, val] : cfg)
    out[key] = std::to_string(val);

  return out;
}

// class aie_datatype_rank_table - demand rank of each AIE datatype
//
// Datatypes tolerate different AIE clocks within the same voltage
// limit.  A higher rank means a more demanding datatype, which allows
// a lower clock.  XRT hints the driver with the most demanding datatype
// of a context, see inject_datatype_hint().
//
// The table is the built-in default, or the one given by the xrt.ini
// option Runtime.datatype_rank when it names any datatype.  A datatype
// that is not in the table, or a missing datatype note, ranks one above
// the highest rank in the table, which is the conservative choice.
class aie_datatype_rank_table
{
public:
  using rank_t = uint32_t;

private:
  using type2rank_t = std::map<aiebu::aie_datatype, rank_t>;
  type2rank_t m_type2rank;
  rank_t m_max_rank;

  static rank_t
  max_rank(const type2rank_t& t2r)
  {
    // t2r is never empty, see init_ranks()
    auto itr = std::max_element(t2r.begin(), t2r.end(),
        [](const auto& a, const auto& b) {
          return a.second < b.second;
        });

    return itr->second;
  }

  //   rank 0 = INT1/INT2/INT4/INT8/INT16/INT32      (1108 MHz, low demand)
  //   rank 1 = FP8/BF16/MXINT8/MXFP4/MXFP6/MXFP8    (1029 MHz, high demand)
  //   others (FP16/FP32/BFP16/MX4/MX6/MX9) are not listed, they rank above
  static type2rank_t
  default_ranks()
  {
    return {
      {aiebu::aie_datatype::int1,   0},
      {aiebu::aie_datatype::int2,   0},
      {aiebu::aie_datatype::int4,   0},
      {aiebu::aie_datatype::int8,   0},
      {aiebu::aie_datatype::int16,  0},
      {aiebu::aie_datatype::int32,  0},
      {aiebu::aie_datatype::fp8,    1},
      {aiebu::aie_datatype::bf16,   1},
      {aiebu::aie_datatype::mxint8, 1},
      {aiebu::aie_datatype::mxfp4,  1},
      {aiebu::aie_datatype::mxfp6,  1},
      {aiebu::aie_datatype::mxfp8,  1},
    };
  }

  static std::string
  trim(const std::string& s)
  {
    const auto first = s.find_first_not_of(" \t");
    if (first == std::string::npos)
      return {};

    return s.substr(first, s.find_last_not_of(" \t") - first + 1);
  }

  static void
  warn(const std::string& msg)
  {
    xrt_core::message::send(xrt_core::message::severity_level::warning,
                            "xrt_hw_context", "datatype_rank: " + msg + " in xrt.ini, ignored");
  }

  // Add the datatypes of one '/'-separated group at the given rank.
  // Unrecognized names are warned about and skipped.
  static void
  add_group(type2rank_t& t2r, const std::string& group, rank_t rank)
  {
    std::istringstream names(group);
    for (std::string token; std::getline(names, token, '/'); ) {
      const auto name = trim(token);
      if (name.empty())
        continue;

      if (auto dt = aiebu::to_aie_datatype(name))
        t2r.insert_or_assign(*dt, rank); // last occurrence wins if duplicate
      else
        warn("unrecognized datatype name \"" + name + "\"");
    }
  }

  // Parse the xrt.ini option value.  Groups are separated by '<' in
  // ascending demand, datatypes within a group by '/'.  Example:
  //   "INT2/INT4/INT8/INT16 < MXINT8/MXFP4/MXFP6/MXFP8/BF16/FP8"
  // An empty group is warned about and does not consume a rank.  A
  // value that names no datatype at all is warned about, and the
  // default ranks are used so that a typo cannot fail a hardware context.
  static type2rank_t
  config_ranks(const std::string& cfg)
  {
    type2rank_t t2r;
    rank_t rank = 0;
    std::istringstream groups(cfg);
    for (std::string group; std::getline(groups, group, '<'); ) {
      if (trim(group).empty()) {
        warn("empty group");
        continue;
      }

      add_group(t2r, group, rank++);
    }

    if (t2r.empty()) {
      warn("no recognized datatype");
      return default_ranks();
    }

    return t2r;
  }

  static type2rank_t
  init_ranks()
  {
    auto cfg = xrt_core::config::get_datatype_rank();
    return cfg.empty() ? default_ranks() : config_ranks(cfg);
  }

  aie_datatype_rank_table()
    : m_type2rank{init_ranks()}
    , m_max_rank{max_rank(m_type2rank)}
  {}

public:
  // The table in effect for this process, resolved once.
  static const aie_datatype_rank_table&
  instance()
  {
    static const aie_datatype_rank_table rt;
    return rt;
  }

  // Rank of datatypes that are not in the table
  rank_t
  unknown_rank() const
  {
    return m_max_rank + 1;
  }

  rank_t
  rank_of(aiebu::aie_datatype dt) const
  {
    auto itr = m_type2rank.find(dt);
    return (itr != m_type2rank.end()) ? itr->second : unknown_rank();
  }

  // Returns {rank, datatype} of the most demanding of datatypes.  No
  // datatypes at all is the most conservative: {unknown_rank, undefined}.
  std::pair<rank_t, aiebu::aie_datatype>
  most_demanding(const std::vector<aiebu::aie_datatype>& datatypes) const
  {
    if (datatypes.empty())
      return {unknown_rank(), aiebu::aie_datatype::undefined};

    // max_element keeps the first of equally demanding datatypes
    auto itr = std::max_element(datatypes.begin(), datatypes.end(),
        [this](auto a, auto b) {
          return rank_of(a) < rank_of(b);
        });

    return {rank_of(*itr), *itr};
  }
};

// Returns {rank, best_dt} for the most demanding datatype in the ELF.
static std::pair<aie_datatype_rank_table::rank_t, aiebu::aie_datatype>
get_best_datatype(const std::vector<aiebu::aie_datatype>& datatypes)
{
  return aie_datatype_rank_table::instance().most_demanding(datatypes);
}

// Rank of the datatype hint already sent to the driver, if any
using enforced_rank_t = std::optional<aie_datatype_rank_table::rank_t>;

// True if rank is more demanding than the enforced rank, or nothing was enforced yet
static bool
raises(aie_datatype_rank_table::rank_t rank, const enforced_rank_t& enforced_rank)
{
  return !enforced_rank || rank > *enforced_rank;
}

// Injects the most demanding datatype QoS hint into cfg if the new datatype rank
// exceeds already enforced_rank. Returns the new enforced rank (unchanged if no injection).
//
// A no-NOTE ELF (empty datatypes) is treated as conservative (unknown_rank, undefined),
// which blocks any lower-rank ELF from lowering the clock once a no-NOTE ELF is loaded.
static enforced_rank_t
inject_datatype_hint(xrt::hw_context::cfg_param_type& cfg,
                     const std::vector<aiebu::aie_datatype>& datatypes,
                     const enforced_rank_t& enforced_rank)
{
  auto [new_rank, best_dt] = get_best_datatype(datatypes);
  if (!raises(new_rank, enforced_rank))
    return enforced_rank;

  cfg.insert_or_assign("datatype", static_cast<uint32_t>(best_dt));
  return new_rank;
}

} // namespace

namespace xrt {

// class hw_context_impl - insulated implemention of an xrt::hw_context
//
class hw_context_impl : public std::enable_shared_from_this<hw_context_impl>
{
  using cfg_param_type = xrt::hw_context::cfg_param_type;
  using cfg_type = xrt::hw_context::cfg_type;
  using qos_type = cfg_param_type;
  using access_mode = xrt::hw_context::access_mode;
  using cfg_storage = std::variant<cfg_param_type, cfg_type>;

  // Get the effective configuration parameters as cfg_param_type
  static cfg_param_type
  effective_cfg_param(const cfg_storage& st)
  {
    return std::visit([] (const auto& v) -> cfg_param_type {
      using T = std::decay_t<decltype(v)>;
      if constexpr (std::is_same_v<T, cfg_param_type>)
        return v;
      else
        return to_cfg_param_type(v);
    }, st);
  }

  // Get the effective configuration parameters as cfg_type
  static cfg_type
  effective_cfg_type(const cfg_storage& st)
  {
    return std::visit([] (const auto& v) -> cfg_type {
      using T = std::decay_t<decltype(v)>;
      if constexpr (std::is_same_v<T, cfg_type>)
        return v;
      else
        return to_cfg_type(v);
    }, st);
  }

  // struct uc_log_buffer - initialize and dump firmware log buffer
  struct uc_log_buffer
  {
    size_t m_num_uc;     // number of uc's
    uint32_t m_slot_idx; // index of slot in which these uc's are present
    std::unique_ptr<xrt_core::buffer_dumper> m_uc_log_bo_dumper;

    static std::unique_ptr<xrt_core::buffer_dumper>
    init_uc_log_bo_dumper(const std::shared_ptr<xrt_core::device>& device,
                          xrt_core::hwctx_handle* ctx_hdl,
                          size_t num_uc)
    {
      // parameters for uc log buffer dumper
      constexpr size_t dump_interval_ms = 50;
      constexpr size_t metadata_size = sizeof(xrt_core::buffer_dumper::log_entry);
      constexpr size_t count_offset = 0;
      constexpr size_t count_size = 8;

      // Get per-uC cert log size from xrt.ini.
      // Make sure metadata_size bytes can fit in log size
      const auto size_per_uc = xrt_core::config::get_uc_log_size_per_uc_kb() * 1_kb;
      if (metadata_size > size_per_uc)
        throw std::runtime_error("Bad log buffer size");

      // Create a bo to collect all dump data across all uCs
      auto bo = xrt_core::bo_int::create_bo(
          ctx_hdl, device, (size_per_uc * num_uc), xrt_core::bo_int::use_type::log);

      auto bo_data = bo.map<char*>();
      if (!bo_data)
        throw std::runtime_error("Failed to map uc log buffer");

      // Build uc_buf_map and zero metadata for each uC
      std::map<uint32_t, size_t> uc_buf_map;
      for (uint32_t i = 0; i < num_uc; ++i) {
        std::memset(bo_data + (i * size_per_uc), 0, metadata_size);
        uc_buf_map.emplace(i, size_per_uc);
      }

      // Configure the log buffer
      xrt_core::bo_int::config_bo(bo, uc_buf_map, ctx_hdl);

      // Create buffer dumper object to dump the log buffer contents
      xrt_core::buffer_dumper::config config {};
      config.chunk_size = size_per_uc;
      config.metadata_size = metadata_size;
      config.count_offset = count_offset;
      config.count_size = count_size;
      config.num_chunks = num_uc;
      config.dump_interval_ms = dump_interval_ms;
      config.dump_file_prefix = "uc_log_" + std::to_string(ctx_hdl->get_slotidx());
      config.dump_buffer = std::move(bo);
      config.dump_bin_format = xrt_core::config::get_uc_log_bin_format();
      config.enable_dumper_thread = xrt_core::config::get_uc_log_dumper_thread();
      config.uc_log_dump = xrt_core::config::get_uc_log_dump();

      return std::make_unique<xrt_core::buffer_dumper>(std::move(config));
    }

    // may throw
    uc_log_buffer(const std::shared_ptr<xrt_core::device>& device,
                  xrt_core::hwctx_handle* ctx_hdl)
      : m_num_uc(ctx_hdl->get_num_uc())
      , m_slot_idx(ctx_hdl->get_slotidx())
      , m_uc_log_bo_dumper(init_uc_log_bo_dumper(device, ctx_hdl, m_num_uc))
    {}

    void
    dump()
    {
      m_uc_log_bo_dumper->flush();
    }
  };  // struct uc_log_buffer

  std::shared_ptr<xrt_core::device> m_core_device;
  xrt::xclbin m_xclbin;

  // map b/w kernel name and Elf
  // Stores the Elf corresponding to each kernel name it contains.
  // This map is used for lookup when creating xrt::kernel object
  // using kernel name.
  using elf_map_type = std::map<std::string, xrt::elf>;
  elf_map_type m_elf_map;

  // mutex to protect the data members of hw_context_impl (elf_map, cfg_param etc.)
  mutable std::mutex m_mutex;

  // No. of cols in the AIE partition managed by this hw ctx
  // Devices with no AIE will have partition size as 0
  uint32_t m_partition_size = 0;

  // Either legacy cfg_param_type or experimental cfg_type (mutually exclusive)
  cfg_storage m_cfg_storage;

  access_mode m_mode;
  enforced_rank_t m_enforced_datatype_rank;  // highest rank communicated to driver, if any
  std::unique_ptr<xrt_core::hwctx_handle> m_hdl;
  std::unique_ptr<uc_log_buffer> m_uc_log_buf;
  std::unique_ptr<xrt_core::dtrace_buffer_dumper> m_dtrace_result_buf;

  // During preemption, when a hardware context is interrupted
  // L2 memory contents are saved to a scratchpad memory allocated
  // specifically for that context.
  std::once_flag m_scratchpad_init_flag; // used for thread safe lazy init of scratchpad
  xrt::bo m_scratchpad_buf;

  std::shared_ptr<xrt_core::usage_metrics::base_logger> m_usage_logger =
      xrt_core::usage_metrics::get_usage_metrics_logger();

  bool m_elf_flow = false;

  // update_from_elf() - Insert all kernels in elf
  // A hwctx can be configured with multiple ELFs.  The elf map
  // maintains a mapping from kernel name to the ELF containing
  // the kernel.
  void
  update_from_elf(const xrt::elf& elf)
  {
    // Map each kernel in this elf Store the ELF in the map against all available kernels in the
    // it.  This will be useful for ELF lookup when creating
    // xrt::kernel object using kernel name
    for (const auto& kernel : elf.get_kernels()) {
      auto kernel_name = kernel.get_name();
      if (m_elf_map.find(kernel_name) != m_elf_map.end())
        throw std::runtime_error("kernel already exists, cannot use this ELF with this hw ctx\n");

      m_elf_map.emplace(kernel_name, elf);
    }

  }

  // init_from_elf() - Initialize this hwctx from an ELF
  // This function is called if and only if the hwctx has no
  // underlying representation (no m_hdl).
  //
  // The caller (add_config()) is responsible for calling
  // xdp::update_device() once this function has returned and the
  // hwctx lock has been released.
  void
  init_from_elf(const xrt::elf& elf, uint32_t partition_size)
  {
    m_hdl = m_core_device->create_hw_context(elf, cfg_param_with_datatype_hint(elf), m_mode);
    m_partition_size = partition_size;
    update_from_elf(elf);
    m_elf_flow = true; // ELF flow
    m_uc_log_buf = init_uc_log_buf(m_core_device, m_hdl.get()); // create only for first config
  }

  // Amend configuration parameters 
  static cfg_storage
  amend_cfg(cfg_storage cfg)
  {
    // Refactor if more to amend
    if (xrt_core::config::get_aie_coredump_file().empty())
      return cfg;

    std::visit([](auto& v) {
      using T = std::decay_t<decltype(v)>;
      if constexpr (std::is_same_v<T, cfg_param_type>) {
        v.emplace("aie_coredump", 1u);
      }
      else if constexpr (std::is_same_v<T, cfg_type>) {
        v.emplace("aie_coredump", "1");
      }
    }, cfg);

    return cfg;
  }

  // Build a cfg_param_type from m_cfg_storage with the datatype hint injected.
  // Also records m_enforced_datatype_rank for subsequent add_config() comparisons.
  // The hint is NOT stored back into m_cfg_storage — it is create-time only.
  cfg_param_type
  cfg_param_with_datatype_hint(const xrt::elf& elf)
  {
    auto param = effective_cfg_param(m_cfg_storage);
    // Pre-seed rank from any user-supplied "datatype" in the ctor QoS so the
    // ELF only wins if it is strictly more demanding than the user's choice.
    if (!m_enforced_datatype_rank) {
      if (auto it = param.find("datatype"); it != param.end())
        m_enforced_datatype_rank = get_best_datatype(
            {static_cast<aiebu::aie_datatype>(it->second)}).first;
    }
    m_enforced_datatype_rank = inject_datatype_hint(param,
        elf.get_handle()->get_aiebu_elf().get_datatypes(), m_enforced_datatype_rank);
    return param;
  }

  // The aie2ps parts whose shim already attaches a uC log buffer: T50, T20, T10.
  static bool
  platform_part_supports_uc_log(const std::string& part)
  {
    return part == "xc2ve3858"
        || part == "xc2ve3558"
        || part == "xc2ve3358";
  }

  // Skip UC logs for Phoenix and Strix. Every other PCI id keeps logging.
  // A missing PCI sysfs node is the platform/VE2 case; enable logging only for
  // the known aie2ps parts. Any other query failure still skips.
  static bool
  skip_uc_log(const std::shared_ptr<xrt_core::device>& device)
  {
    constexpr uint16_t phoenix_device_id = 0x1502;
    constexpr uint16_t strix_device_id   = 0x17f0;

    try {
      const auto pcie_id = xrt_core::device_query<xrt_core::query::pcie_id>(device.get());
      return pcie_id.device_id == phoenix_device_id || pcie_id.device_id == strix_device_id;
    }
    catch (const xrt_core::query::sysfs_error&) {
      try {
        const auto part = xrt_core::device_query_default<xrt_core::query::device_id_str>(
            device, std::string{});
        return !platform_part_supports_uc_log(part);
      }
      catch (const std::exception&) {
        return true;
      }
    }
    catch (const std::exception&) {
      return true;
    }
  }

  // Initializes uc log buffer
  static std::unique_ptr<uc_log_buffer>
  init_uc_log_buf(const std::shared_ptr<xrt_core::device>& device, xrt_core::hwctx_handle* ctx_hdl)
  {
    // If uc log buffer is not supported then this function returns nullptr
    static auto uc_log_enabled = xrt_core::config::get_uc_log();
    if (!ctx_hdl || !uc_log_enabled || skip_uc_log(device))
      return nullptr;

    try {
      return std::make_unique<uc_log_buffer>(device, ctx_hdl);
    }
    catch (const std::exception& e) {
      xrt_core::message::send(xrt_core::message::severity_level::debug, "xrt_hw_context",
                              std::string{"Failed to create UC log buffer : "} + e.what());
      return nullptr;
    }
  }

  // Initializes dtrace coalesce buffer
  static std::unique_ptr<xrt_core::dtrace_buffer_dumper>
  init_dtrace_buffer_dumper(xrt_core::hwctx_handle* ctx_hdl)
  {
    // Coalesce dtrace result requires both buffer mode and JSON output format
    static auto dtrace_coalesce_enabled = xrt_core::config::get_dtrace_coalesce_result()
                                       && xrt_core::config::get_dtrace_output_json_format();
    if (!ctx_hdl || !dtrace_coalesce_enabled)
      return nullptr;

    try {
      xrt_core::dtrace_buffer_dumper::config config {};
      config.slot_idx = ctx_hdl->get_slotidx();
      config.max_bytes = static_cast<size_t>(xrt_core::config::get_dtrace_coalesce_result_memory_mb()) * 1_mb;
      return std::make_unique<xrt_core::dtrace_buffer_dumper>(std::move(config));
    }
    catch (const std::exception& e) {
      xrt_core::message::send(xrt_core::message::severity_level::debug, "xrt_hw_context",
                              std::string{"Failed to create dtrace coalesce results buffer : "} + e.what());
      return nullptr;
    }
  }

  // Gets partition size from xclbin if AIE partition section is present
  static uint32_t
  get_partition_size_from_xclbin(const xrt::xclbin& xclbin)
  {
    if (!xclbin)
      return 0;

    try {
      auto axlf = xclbin.get_axlf();
      if (!axlf)
        return 0;

      // try to get partition size from xclbin AIE_METADATA section
      auto aie_part = xrt_core::xclbin::get_aie_partition(axlf);
      return aie_part.ncol;
    }
    catch (...) {
      return 0;
    }
  }

public:
  hw_context_impl(std::shared_ptr<xrt_core::device> device, const xrt::uuid& xclbin_id, cfg_storage cfg)
    : m_core_device(std::move(device))
    , m_xclbin(m_core_device->get_xclbin(xclbin_id))
    , m_partition_size(get_partition_size_from_xclbin(m_xclbin))
    , m_cfg_storage{amend_cfg(std::move(cfg))}
    , m_mode(xrt::hw_context::access_mode::shared)
    , m_hdl{m_core_device->create_hw_context(xclbin_id, effective_cfg_param(m_cfg_storage), m_mode)}
    , m_uc_log_buf(init_uc_log_buf(m_core_device, m_hdl.get()))
  {}

  hw_context_impl(std::shared_ptr<xrt_core::device> device, const xrt::uuid& xclbin_id, access_mode mode)
    : m_core_device{std::move(device)}
    , m_xclbin{m_core_device->get_xclbin(xclbin_id)}
    , m_partition_size(get_partition_size_from_xclbin(m_xclbin))
    , m_cfg_storage{amend_cfg(cfg_param_type{})}
    , m_mode{mode}
    , m_hdl{m_core_device->create_hw_context(xclbin_id, effective_cfg_param(m_cfg_storage), m_mode)}
    , m_uc_log_buf(init_uc_log_buf(m_core_device, m_hdl.get()))
  {}

  hw_context_impl(std::shared_ptr<xrt_core::device> device, cfg_storage cfg, access_mode mode)
    : m_core_device{std::move(device)}
    , m_cfg_storage{amend_cfg(std::move(cfg))}
    , m_mode{mode}
  {}

  hw_context_impl(std::shared_ptr<xrt_core::device> device, const xrt::elf& elf,
                  cfg_storage cfg, access_mode mode)
    : m_core_device{std::move(device)}
    , m_partition_size{elf.get_partition_size()}
    , m_cfg_storage{amend_cfg(std::move(cfg))}
    , m_mode{mode}
    , m_hdl{m_core_device->create_hw_context(elf, cfg_param_with_datatype_hint(elf), m_mode)}
    , m_uc_log_buf(init_uc_log_buf(m_core_device, m_hdl.get()))
    , m_elf_flow{true}
  {
    update_from_elf(elf);
  }

  std::shared_ptr<hw_context_impl>
  get_shared_ptr()
  {
    return shared_from_this();
  }

  void
  append_dtrace_result(const std::string& key, const std::string& result_json)
  {
    // Concurrent run clones can dump dtrace on the same hw context;
    // protect lazy init and append with m_mutex
    std::lock_guard lk(m_mutex);

    // Lazily create the coalesce buffer on first append for this hw context
    if (!m_hdl)
      return;

    if (!m_dtrace_result_buf)
      m_dtrace_result_buf = init_dtrace_buffer_dumper(m_hdl.get());

    m_dtrace_result_buf->append(key, result_json);
  }

  ~hw_context_impl()
  {
    // This trace point measures the time to tear down a hw context on the device
    XRT_TRACE_POINT_SCOPE(xrt_hw_context_dtor);

    // dump dtrace buffered results before shim hwctx handle is destroyed
    m_dtrace_result_buf.reset();

    // dump uC log buffer before shim hwctx handle is destroyed
    m_uc_log_buf.reset();

    try {
      // finish_flush_device should only be called when the underlying
      // hw_context_impl is destroyed. The xdp::update_device cannot exist
      // in the hw_context_impl constructor because an existing
      // shared pointer must already exist to call get_shared_ptr(),
      // which is not true at that time.
      xrt_core::xdp::finish_flush_device(this);

      // Reset within scope of dtor for trace point to measure time to reset
      m_hdl.reset();
    }
    catch (...) {
      // ignore, dtor cannot throw
    }
  }

  hw_context_impl() = delete;
  hw_context_impl(const hw_context_impl&) = delete;
  hw_context_impl(hw_context_impl&&) = delete;
  hw_context_impl& operator=(const hw_context_impl&) = delete;
  hw_context_impl& operator=(hw_context_impl&&) = delete;

  void
  add_config(const xrt::elf& elf)
  {
    auto part_size = elf.get_partition_size();
    bool initialized = false;

    {
      // The lock must be held here to prevent race on m_hdl
      // in case it is created in init_from_elf(). The lock
      // also protects updated data structures.
      std::lock_guard lk(m_mutex);
      if (m_hdl && m_partition_size != part_size)
        throw std::runtime_error("can not add config to ctx with different configuration\n");

      if (m_hdl) {
        // Add ELF kernels to elf map. Throws if kernel already in map.
        update_from_elf(elf);
        // Notify driver if the new ELF raises the demand rank.
        // Send only the datatype key — driver merges with its cached QoS.
        cfg_param_type dt_cfg;
        const auto new_rank = inject_datatype_hint(dt_cfg,
            elf.get_handle()->get_aiebu_elf().get_datatypes(), m_enforced_datatype_rank);
        if (new_rank != m_enforced_datatype_rank) {
          m_hdl->update_qos(dt_cfg);
          m_enforced_datatype_rank = new_rank;
        }
      }
      else {
        // Intialize this hwctx, and add kernels
        init_from_elf(elf, part_size);
        initialized = true;
      }
    }

    // XDP configuration is required only once, as all the elfs in one
    // HWCtx will have the same partition size.
    //
    // This must run with m_mutex released. The profiling plugins call
    // back into this hwctx from their hooks, both to read the
    // configuration elfs and to register their own control code elf via
    // add_config(). m_mutex is not recursive, so invoking the hooks with
    // it held self deadlocks the calling thread.
    if (initialized)
      xrt_core::xdp::update_device(this, true);
  }

  void
  update_qos(const qos_type& qos)
  {
    // update_qos is deprecated and not supported in new flows
    // update QoS only if the context is created with cfg_param_type
    std::lock_guard lk(m_mutex);
    if (std::holds_alternative<cfg_type>(m_cfg_storage))
      throw std::runtime_error("update_qos is not supported for experimental cfg_type");

    // If the user's datatype hint is lower than the already enforced rank,
    // strip it before forwarding to the driver
    auto effective_qos = qos;
    if (auto it = effective_qos.find("datatype"); it != effective_qos.end()) {
      const auto new_rank = get_best_datatype(
          {static_cast<aiebu::aie_datatype>(it->second)}).first;
      if (!raises(new_rank, m_enforced_datatype_rank))
        effective_qos.erase(it);
    }

    if (m_hdl)
      m_hdl->update_qos(effective_qos);

    // Store QoS
    m_cfg_storage = effective_qos;

    // Update rank tracking whenever "datatype" is part of qos, so that
    // a subsequent add_config() with a lower-rank ELF does not overwrite it.
    if (auto it = effective_qos.find("datatype"); it != effective_qos.end())
      m_enforced_datatype_rank = get_best_datatype(
          {static_cast<aiebu::aie_datatype>(it->second)}).first;
  }

  void
  set_exclusive()
  {
    m_mode = xrt::hw_context::access_mode::exclusive;
    m_hdl->update_access_mode(m_mode);
  }

  const std::shared_ptr<xrt_core::device>&
  get_core_device() const
  {
    return m_core_device;
  }

  // Dump uC log buffer if configured
  // This function can be called from different object like run, runlist
  // to dump the log buffer on demand
  void
  dump_uc_log_buffer()
  {
    if (!m_uc_log_buf)
      return;

    m_uc_log_buf->dump();
  }

  xrt::uuid
  get_uuid() const
  {
    return m_xclbin.get_uuid();
  }

  xrt::xclbin
  get_xclbin() const
  {
    return m_xclbin;
  }

  access_mode
  get_mode() const
  {
    return m_mode;
  }

  size_t
  get_partition_size() const
  {
    return m_partition_size;
  }

  size_t
  get_num_uc() const
  {
    if (!m_hdl) {
      throw std::runtime_error("Hardware Context Handle is not yet created, so cannot get number of micro-controllers.");
    }
    return m_hdl->get_num_uc();
  }

  xrt_core::hwctx_handle*
  get_hwctx_handle()
  {
    return m_hdl.get();
  }

  xrt_core::usage_metrics::base_logger*
  get_usage_logger()
  {
    return m_usage_logger.get();
  }

  xrt::elf
  get_elf(const std::string& kname) const
  {
    std::lock_guard lk(m_mutex);
    if (auto itr = m_elf_map.find(kname); itr != m_elf_map.end())
      return itr->second;

    throw std::runtime_error("no ELF found with given kernel name in ctx");
  }

  // Return unique set of configuration elf used by this hwctx
  std::vector<xrt::elf>
  get_config_elfs() const
  {
    std::set<xrt::elf> elfs;
    for (const auto& [nm, elf] : m_elf_map)
      elfs.insert(elf);

    return {elfs.begin(), elfs.end()};
  }

  bool
  get_elf_flow() const
  {
    if (!m_hdl) {
      throw std::runtime_error("Hardware Context Handle is not yet created, so cannot determine flow type.");
    }
    return m_elf_flow;
  }

  double
  get_aie_freq() const
  {
    try {
      auto freq_hz = m_hdl->get_aie_freq();
      // Convert Hz to MHz.
      return static_cast<double>(freq_hz) / 1.0_mhz; // NOLINT(cppcoreguidelines-avoid-magic-numbers)
    }
    catch (const xrt_core::error& e) {
      if (e.code() == std::errc::not_supported)
        throw std::runtime_error("get_aie_freq() API is not supported on this platform");

      throw std::runtime_error("Failed to read AIE frequency: " + std::string(e.what()));
    }
    catch (const std::exception& e) {
      throw std::runtime_error("Failed to read AIE frequency: " + std::string(e.what()));
    }
  }

  void
  set_aie_freq(double freq_mhz)
  {
    try {
      // Convert MHz to Hz.
      auto freq_hz = static_cast<uint64_t>(freq_mhz * 1.0_mhz); // NOLINT(cppcoreguidelines-avoid-magic-numbers)
      m_hdl->set_aie_freq(freq_hz);
    }
    catch (const xrt_core::error& e) {
      if (e.code() == std::errc::not_supported)
        throw std::runtime_error("set_aie_freq() API is not supported on this platform");

      throw std::runtime_error("Failed to set AIE frequency: " + std::string(e.what()));
    }
    catch (const std::exception& e) {
      throw std::runtime_error("Failed to set AIE frequency: " + std::string(e.what()));
    }
  }

  // Creates scratchpad memory buffer on demand
  // If buffer is already created, returns the existing one
  // std::call_once is used to ensure thread safe lazy initialization
  const xrt::bo&
  get_scratchpad_mem_buf(size_t size_per_col)
  {
    std::call_once(m_scratchpad_init_flag, [this, size_per_col] () {
      try {
        // create scratchpad memory buffer using this context
        auto buf_size = size_per_col * m_partition_size;
        m_scratchpad_buf = xrt_core::bo_int::create_bo(
            m_core_device, buf_size, xrt_core::bo_int::use_type::scratch_pad);
      }
      catch (...) { /*do nothing*/ }
    });

    return m_scratchpad_buf;
  }

  void
  dump_scratchpad_mem()
  {
    if (m_scratchpad_buf.size() == 0) {
      xrt_core::message::send(xrt_core::message::severity_level::debug, "xrt_hw_context",
                              "preemption scratchpad memory is not available");
      return;
    }

    // sync data from device before dumping into file
    m_scratchpad_buf.sync(XCL_BO_SYNC_BO_FROM_DEVICE);

    std::string dump_file_name =
        "preemption_scratchpad_mem_" + std::to_string(m_hdl->get_slotidx()) + "_" +
        xrt_core::get_timestamp_for_filename() + ".bin";
    dump_data_to_file(dump_file_name, {m_scratchpad_buf.map<char*>(), m_scratchpad_buf.size()});

    std::string msg {"Dumped scratchpad buffer into file : "};
    msg.append(dump_file_name);
    xrt_core::message::send(xrt_core::message::severity_level::debug, "xrt_hw_context", msg);
  }

  std::vector<char>
  get_aie_coredump() const
  {
    try {
      xrt_core::query::aie_coredump::args args{};
      args.pid = static_cast<uint64_t>(xrt_core::utils::get_pid());
      args.context_id = static_cast<uint32_t>(m_hdl->get_slotidx());
      return xrt_core::device_query<xrt_core::query::aie_coredump>(m_core_device, args);
    }
    catch (const xrt_core::query::no_such_key&) {
      throw std::runtime_error("AIE coredump is not supported on this platform");
    }
    catch (const std::exception& e) {
      throw std::runtime_error("Failed to get AIE coredump: " + std::string(e.what()));
    }
  }

  std::vector<char>
  get_aie_coredump_elf() const
  {
    xrt::elf elf = [this] {
      std::lock_guard lk(m_mutex);
      if (m_elf_map.empty())
        throw std::runtime_error("AIE coredump ELF not available: no ELF loaded in this context");
      return m_elf_map.begin()->second;
    }();

    return xrt_core::elf_int::make_aie_coredump_elf(
        elf, get_aie_coredump(), m_core_device.get(), m_hdl->get_slotidx());
  }

  static void
  is_4byte_aligned_or_throw(uint32_t offset)
  {
    if ((offset & 0x3) != 0)
      throw std::runtime_error("address is not 4 byte aligned");
  }

  std::vector<char>
  read_aie_tile(xrt_core::query::aie_read::args args) const
  {
    if (!m_hdl)
      throw std::runtime_error("Invalid hw context: cannot read AIE tile");

    is_4byte_aligned_or_throw(args.offset);

    args.pid = static_cast<uint64_t>(xrt_core::utils::get_pid());
    args.context_id = static_cast<uint16_t>(m_hdl->get_slotidx());

    try {
      return xrt_core::device_query<xrt_core::query::aie_read>(m_core_device, args);
    }
    catch (const xrt_core::query::no_such_key&) {
      throw std::runtime_error("AIE tile read is not supported on this platform");
    }
  }

  size_t
  write_aie_tile(xrt_core::query::aie_write::args args)
  {
    if (!m_hdl)
      throw std::runtime_error("Invalid hw context: cannot write AIE tile");

    is_4byte_aligned_or_throw(args.offset);

    args.pid = static_cast<uint64_t>(xrt_core::utils::get_pid());
    args.context_id = static_cast<uint16_t>(m_hdl->get_slotidx());

    try {
      return xrt_core::device_query<xrt_core::query::aie_write>(m_core_device, args);
    }
    catch (const xrt_core::query::no_such_key&) {
      throw std::runtime_error("AIE tile write is not supported on this platform");
    }
  }

  uint32_t
  read_aie_reg(const hw_context::aie_tile& tile, uint32_t reg_addr) const
  {
    xrt_core::query::aie_read::args args{};
    args.type = xrt_core::query::aie_read::access_type::reg;
    args.col = tile.col;
    args.row = tile.row;
    args.offset = reg_addr;
    args.size = sizeof(uint32_t);

    auto vec = read_aie_tile(args);
    if (vec.size() != sizeof(uint32_t))
      throw std::runtime_error("AI engine register read must return 4 bytes");

    uint32_t value = 0;
    std::memcpy(&value, vec.data(), sizeof(value));
    return value;
  }

  bool
  write_aie_reg(const hw_context::aie_tile& tile, uint32_t reg_addr, uint32_t reg_val)
  {
    xrt_core::query::aie_write::args args{};
    args.type = xrt_core::query::aie_write::access_type::reg;
    args.col = tile.col;
    args.row = tile.row;
    args.offset = reg_addr;
    args.data.resize(sizeof(reg_val));
    std::memcpy(args.data.data(), &reg_val, sizeof(reg_val));

    return write_aie_tile(args) == sizeof(reg_val);
  }

  // Returns map of kernel names to their corresponding elf files
  // registered with this hardware context
  std::map<std::string, xrt::elf>
  get_elf_map() const
  {
    std::lock_guard lk(m_mutex);
    return m_elf_map;
  }

  // Get the configuration parameter / QoS map from the hw context.
  // Only valid when the context stores cfg_param_type (not experimental cfg_type).
  xrt::hw_context::qos_type
  get_qos_map() const
  {
    std::lock_guard lk(m_mutex);
    if (!std::holds_alternative<cfg_param_type>(m_cfg_storage))
      throw std::runtime_error(
          "get_qos_map: hardware context does not use cfg_param_type (QoS) configuration");
    return std::get<cfg_param_type>(m_cfg_storage);
  }

  // Get the configuration as cfg_type (string values).
  // Converts to string values if necessary
  xrt::hw_context::cfg_type
  get_cfg_map() const
  {
    std::lock_guard lk(m_mutex);
    return effective_cfg_type(m_cfg_storage);
  }
};

} // xrt

////////////////////////////////////////////////////////////////
// xrt_hw_context implementation of extension APIs not exposed to end-user
////////////////////////////////////////////////////////////////
namespace xrt_core::hw_context_int {

std::shared_ptr<xrt_core::device>
get_core_device(const xrt::hw_context& hwctx)
{
  return hwctx.get_handle()->get_core_device();
}

xrt_core::device*
get_core_device_raw(const xrt::hw_context& hwctx)
{
  return hwctx.get_handle()->get_core_device().get();
}

void
set_exclusive(xrt::hw_context& hwctx)
{
  hwctx.get_handle()->set_exclusive();
}

xrt::hw_context
create_hw_context_from_implementation(void* hwctx_impl)
{
  if (!hwctx_impl)
    throw std::runtime_error("Invalid hardware context implementation.");

  auto impl_ptr = static_cast<xrt::hw_context_impl*>(hwctx_impl);
  return xrt::hw_context(impl_ptr->get_shared_ptr());
}

xrt::elf
get_elf(const xrt::hw_context& ctx, const std::string& kname)
{
  return ctx.get_handle()->get_elf(kname);
}

std::vector<xrt::elf>
get_config_elfs(const xrt::hw_context& hwctx)
{
  return hwctx.get_handle()->get_config_elfs();
}

size_t
get_partition_size(const xrt::hw_context& ctx)
{
  return ctx.get_handle()->get_partition_size();
}

size_t
get_num_uc(const xrt::hw_context& ctx)
{
  return ctx.get_handle()->get_num_uc();
}

bool
get_elf_flow(const xrt::hw_context& ctx)
{
  return ctx.get_handle()->get_elf_flow();
}

const xrt::bo&
get_scratchpad_mem_buf(const xrt::hw_context& hwctx, size_t size_per_col)
{
  return hwctx.get_handle()->get_scratchpad_mem_buf(size_per_col);
}

void
dump_scratchpad_mem(const xrt::hw_context& hwctx)
{
  return hwctx.get_handle()->dump_scratchpad_mem();
}

void
dump_uc_log_buffer(const xrt::hw_context& hwctx)
{
  return hwctx.get_handle()->dump_uc_log_buffer();
}

std::map<std::string, xrt::elf>
get_elf_map(const xrt::hw_context& hwctx)
{
  return hwctx.get_handle()->get_elf_map();
}

xrt::hw_context::qos_type
get_qos_map(const xrt::hw_context& hwctx)
{
  return hwctx.get_handle()->get_qos_map();
}

xrt::hw_context::cfg_type
get_cfg_map(const xrt::hw_context& hwctx)
{
  return hwctx.get_handle()->get_cfg_map();
}

void
append_dtrace_result(const xrt::hw_context& hwctx,
                     const std::string& key, const std::string& result_json)
{
  // Append a per-run dtrace JSON result to the hw context coalesce buffer
  hwctx.get_handle()->append_dtrace_result(key, result_json);
}

std::vector<char>
get_aie_coredump_elf(const xrt::hw_context& hwctx, const xrt::elf& elf)
{
  auto* impl = hwctx.get_handle().get();
  auto cfg_uuid = elf.get_cfg_uuid();
  return xrt_core::elf_int::make_aie_coredump_elf(
      elf, impl->get_aie_coredump(), impl->get_core_device().get(),
      static_cast<uint32_t>(static_cast<xrt_core::hwctx_handle*>(hwctx)->get_slotidx()),
      cfg_uuid ? cfg_uuid.to_string() : std::string{});
}

} // xrt_core::hw_context_int

////////////////////////////////////////////////////////////////
// xrt_hwcontext C++ API implmentations (xrt_hw_context.h)
////////////////////////////////////////////////////////////////
namespace xrt {

using hwctx_cfg_storage = std::variant<hw_context::cfg_param_type, hw_context::cfg_type>;

// common function called with hw ctx created from different ways
static std::shared_ptr<hw_context_impl>
post_alloc_hwctx(const std::shared_ptr<hw_context_impl>& handle)
{
  // Update device is called with a raw pointer to dyanamically
  // link to callbacks that exist in XDP via a C-style interface
  // The create_hw_context_from_implementation function is then
  // called in XDP create a hw_context to the underlying implementation
  xrt_core::xdp::update_device(handle.get(), true);
  handle->get_usage_logger()->log_hw_ctx_info(handle.get());
  return handle;
}

template<typename Cfg>
static std::shared_ptr<hw_context_impl>
alloc_hwctx_from_cfg(const xrt::device& device, const xrt::uuid& xclbin_id, Cfg&& cfg)
{
  XRT_TRACE_POINT_SCOPE(xrt_hw_context);
  return post_alloc_hwctx(std::make_shared<hw_context_impl>(
      device.get_handle(), xclbin_id, hwctx_cfg_storage{std::forward<Cfg>(cfg)}));
}

static std::shared_ptr<hw_context_impl>
alloc_hwctx_from_mode(const xrt::device& device, const xrt::uuid& xclbin_id, xrt::hw_context::access_mode mode)
{
  XRT_TRACE_POINT_SCOPE(xrt_hw_context);
  return post_alloc_hwctx(std::make_shared<hw_context_impl>(device.get_handle(), xclbin_id, mode));
}

template<typename Cfg>
static std::shared_ptr<hw_context_impl>
alloc_empty_hwctx(const xrt::device& device, Cfg&& cfg, xrt::hw_context::access_mode mode)
{
  XRT_TRACE_POINT_SCOPE(xrt_hw_context);
  return post_alloc_hwctx(std::make_shared<hw_context_impl>(
      device.get_handle(), hwctx_cfg_storage{std::forward<Cfg>(cfg)}, mode));
}

template<typename Cfg>
static std::shared_ptr<hw_context_impl>
alloc_hwctx_from_elf(const xrt::device& device, const xrt::elf& elf, Cfg&& cfg,
                     xrt::hw_context::access_mode mode)
{
  XRT_TRACE_POINT_SCOPE(xrt_hw_context);
  return post_alloc_hwctx(std::make_shared<hw_context_impl>(
      device.get_handle(), elf, hwctx_cfg_storage{std::forward<Cfg>(cfg)}, mode));
}

hw_context::
hw_context(const xrt::device& device, const xrt::uuid& xclbin_id, const xrt::hw_context::cfg_param_type& cfg_param)
  : detail::pimpl<hw_context_impl>(alloc_hwctx_from_cfg(device, xclbin_id, cfg_param))
{}

hw_context::
hw_context(const xrt::device& device, const xrt::uuid& xclbin_id, access_mode mode)
  : detail::pimpl<hw_context_impl>(alloc_hwctx_from_mode(device, xclbin_id, mode))
{}

hw_context::
hw_context(const xrt::device& device, const xrt::elf& elf, const cfg_param_type& cfg_param, access_mode mode)
  : detail::pimpl<hw_context_impl>(alloc_hwctx_from_elf(device, elf, cfg_param, mode))
{}

hw_context::
hw_context(const xrt::device& device, const xrt::elf& elf)
  : hw_context(device, elf, cfg_param_type{}, access_mode::shared)
{}

hw_context::
hw_context(const xrt::device& device, const cfg_param_type& cfg_param, access_mode mode)
  : detail::pimpl<hw_context_impl>(alloc_empty_hwctx(device, cfg_param, mode))
{}

hw_context::
hw_context(const xrt::device& device, const cfg_type& cfg, access_mode mode)
  : detail::pimpl<hw_context_impl>(alloc_empty_hwctx(device, cfg, mode))
{}

hw_context::
hw_context(const xrt::device& device, const xrt::elf& elf, const cfg_type& cfg, access_mode mode)
  : detail::pimpl<hw_context_impl>(alloc_hwctx_from_elf(device, elf, cfg, mode))
{}

hw_context::
hw_context(const xrt::device& device, const xrt::uuid& xclbin_id, const cfg_type& cfg)
  : detail::pimpl<hw_context_impl>(alloc_hwctx_from_cfg(device, xclbin_id, cfg))
{}

void
hw_context::
add_config(const xrt::elf& elf)
{
  get_handle()->add_config(elf);
}

void
hw_context::
update_qos(const qos_type& qos)
{
  XRT_TRACE_POINT_SCOPE(xrt_hw_context_update_qos);
  get_handle()->update_qos(qos);
}

xrt::device
hw_context::
get_device() const
{
  return xrt::device{get_handle()->get_core_device()};
}

xrt::uuid
hw_context::
get_xclbin_uuid() const
{
  return get_handle()->get_uuid();
}

xrt::xclbin
hw_context::
get_xclbin() const
{
  return get_handle()->get_xclbin();
}

hw_context::access_mode
hw_context::
get_mode() const
{
  return get_handle()->get_mode();
}

hw_context::
operator xrt_core::hwctx_handle* () const
{
  return get_handle()->get_hwctx_handle();
}

hw_context::
~hw_context()
{}

std::vector<char>
hw_context::
get_aie_coredump() const
{
  return get_handle()->get_aie_coredump();
}

std::vector<char>
hw_context::
get_aie_coredump_elf() const
{
  return get_handle()->get_aie_coredump_elf();
}

std::vector<char>
hw_context::
read_aie_mem(const aie_tile& tile, uint32_t offset, uint32_t size) const
{
  if (size == 0)
    throw std::runtime_error("AIE memory read size must be greater than zero");

  xrt_core::query::aie_read::args args{};
  args.type = xrt_core::query::aie_read::access_type::mem;
  args.col = tile.col;
  args.row = tile.row;
  args.offset = offset;
  args.size = size;
  return get_handle()->read_aie_tile(args);
}

size_t
hw_context::
write_aie_mem(const aie_tile& tile, uint32_t offset, const std::vector<char>& data)
{
  if (data.empty())
    throw std::runtime_error("AIE memory write data must not be empty");

  xrt_core::query::aie_write::args args{};
  args.type = xrt_core::query::aie_write::access_type::mem;
  args.col = tile.col;
  args.row = tile.row;
  args.offset = offset;
  args.data = data;
  return get_handle()->write_aie_tile(args);
}

uint32_t
hw_context::
read_aie_reg(const aie_tile& tile, uint32_t reg_addr) const
{
  return get_handle()->read_aie_reg(tile, reg_addr);
}

bool
hw_context::
write_aie_reg(const aie_tile& tile, uint32_t reg_addr, uint32_t reg_val)
{
  return get_handle()->write_aie_reg(tile, reg_addr, reg_val);
}

} // xrt

////////////////////////////////////////////////////////////////
// xrt_aie_hw_context C++ API implmentations (xrt_aie.h)
////////////////////////////////////////////////////////////////
namespace xrt::aie {

double
hw_context::
get_aie_freq() const
{
  return get_handle()->get_aie_freq();
}

void
hw_context::
set_aie_freq(double freq_mhz)
{
  get_handle()->set_aie_freq(freq_mhz);
}

void
hw_context::
reset_array()
{
  auto core_handle = get_handle()->get_hwctx_handle();
  core_handle->reset_array();
}
} //xrt::aie
