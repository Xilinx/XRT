// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Advanced Micro Devices, Inc. All rights reserved.
#ifndef XRT_COMMON_ELF_PATCH_VALIDATE_H_
#define XRT_COMMON_ELF_PATCH_VALIDATE_H_

// Dual-write validation for moving patching from XRT to AIEBU (Step 2.1b of
// docs/design/elf-aiebu-migration.md).
//
// When XRT_PATCH_VALIDATE is defined, every patch that module_run performs
// with symbol_patcher is repeated with aiebu::patch_context on a scratch copy
// of the buffer, and any difference is reported by throwing.  Without the
// define this header contributes nothing, so release builds pay no cost.
#ifdef XRT_PATCH_VALIDATE

#include "elf_patcher.h"
#include "core/common/aiebu/src/cpp/include/aiebu/elf.h"
#include "core/common/aiebu/src/cpp/include/aiebu/patch_context.h"
#include "core/common/error.h"
#include "core/common/message.h"
#include "xrt/xrt_bo.h"

#include <cstdint>
#include <cstring>
#include <exception>
#include <map>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace xrt_core::elf_patcher {

// The two buffer type enums are converted with a cast, so their values must agree.
static_assert(static_cast<uint32_t>(buf_type::ctrltext) == static_cast<uint32_t>(aiebu::elf::buf_type::ctrltext));
static_assert(static_cast<uint32_t>(buf_type::ctrldata) == static_cast<uint32_t>(aiebu::elf::buf_type::ctrldata));
static_assert(static_cast<uint32_t>(buf_type::preempt_save) == static_cast<uint32_t>(aiebu::elf::buf_type::preempt_save));
static_assert(static_cast<uint32_t>(buf_type::preempt_restore) == static_cast<uint32_t>(aiebu::elf::buf_type::preempt_restore));
static_assert(static_cast<uint32_t>(buf_type::pdi) == static_cast<uint32_t>(aiebu::elf::buf_type::pdi));
static_assert(static_cast<uint32_t>(buf_type::ctrlpkt_pm) == static_cast<uint32_t>(aiebu::elf::buf_type::ctrlpkt_pm));
static_assert(static_cast<uint32_t>(buf_type::pad) == static_cast<uint32_t>(aiebu::elf::buf_type::pad));
static_assert(static_cast<uint32_t>(buf_type::dump) == static_cast<uint32_t>(aiebu::elf::buf_type::dump));
static_assert(static_cast<uint32_t>(buf_type::ctrlpkt) == static_cast<uint32_t>(aiebu::elf::buf_type::ctrlpkt));
static_assert(static_cast<uint32_t>(buf_type::buf_type_count) == static_cast<uint32_t>(aiebu::elf::buf_type::buf_type_count));

// Runs aiebu::patch_context next to each symbol_patcher patch of one module_run
// and throws std::runtime_error when the two disagree on the lookup result,
// the patched bytes, the ranges to sync, or the kind of error raised.
class patch_validator
{
  using configs_t = std::map<std::string, patcher_config>;

  // Categories of failure that both implementations must agree on.
  enum class failure { none, bounds, alignment, other };

  aiebu::patch_context m_ctx;
  const configs_t* m_configs;

  static aiebu::elf::buf_type
  to_aiebu(buf_type type)
  {
    return static_cast<aiebu::elf::buf_type>(type);
  }

  // symbol_patcher keys carry the ctrlpkt section id appended to the name;
  // patch_context keeps the two apart.
  static std::string_view
  without_suffix(std::string_view name, std::string_view suffix)
  {
    if (name.size() < suffix.size() || name.substr(name.size() - suffix.size()) != suffix)
      throw std::runtime_error("patch validation: '" + std::string(name) +
                               "' does not end with section id '" + std::string(suffix) + "'");

    return name.substr(0, name.size() - suffix.size());
  }

  std::optional<aiebu::reloc_id>
  find_new(buf_type type, std::string_view arg, std::string_view index,
           std::string_view section_id) const
  {
    auto id = m_ctx.find(without_suffix(arg, section_id), std::nullopt,
                         to_aiebu(type), section_id);
    if (id || index.empty())
      return id;

    return m_ctx.find(without_suffix(index, section_id), std::nullopt,
                      to_aiebu(type), section_id);
  }

  static failure
  classify(const std::exception_ptr& ep)
  {
    if (!ep)
      return failure::none;

    try {
      std::rethrow_exception(ep);
    }
    catch (const xrt_core::error&) {
      return failure::bounds;
    }
    catch (const std::out_of_range&) {
      return failure::bounds;
    }
    catch (const std::runtime_error& e) {
      return std::string_view(e.what()).find("4 byte aligned") != std::string_view::npos
          ? failure::alignment : failure::other;
    }
    catch (...) {
      return failure::other;
    }
  }

  // The ranges symbol_patcher syncs for one argument, in site order.
  static std::vector<std::pair<uint64_t, uint64_t>>
  expected_ranges(const patcher_config& cfg)
  {
    std::vector<std::pair<uint64_t, uint64_t>> ranges;
    auto bytes = required_patch_bytes(cfg.m_symbol_type);
    for (const auto& pc : cfg.m_patch_configs) {
      if (cfg.m_symbol_type == symbol_type::scalar_32bit_kind && !pc.mask)
        continue;

      if (cfg.m_symbol_type == symbol_type::pl_ddr_64)
        ranges.emplace_back(pc.offset_to_patch_buffer + 8 * sizeof(uint32_t), 2 * sizeof(uint32_t));
      else
        ranges.emplace_back(pc.offset_to_patch_buffer, bytes);
    }
    return ranges;
  }

  static std::string
  describe(buf_type type, std::string_view arg, uint64_t value, bool is_arg)
  {
    std::ostringstream ss;
    ss << "patch validation: " << get_section_name(type) << " '" << arg
       << "' value 0x" << std::hex << value << (is_arg ? " (argument)" : " (internal)") << ": ";
    return ss.str();
  }

public:
  patch_validator(const aiebu::elf& elf, uint32_t grp_idx, const configs_t* configs)
    : m_ctx(elf, grp_idx, get_ddr_aie_addr_offset())
    , m_configs(configs)
  {
    auto expected = m_configs ? m_configs->size() : 0;
    if (m_ctx.expected_patch_count() != expected)
      throw std::runtime_error("patch validation: group " + std::to_string(grp_idx) + " has " +
                               std::to_string(expected) + " patcher configs but patch_context has " +
                               std::to_string(m_ctx.expected_patch_count()) + " relocations");
  }

  // symbol_patcher found nothing for this argument; patch_context must agree.
  void
  check_miss(buf_type type, std::string_view arg, std::string_view index,
             std::string_view section_id) const
  {
    if (find_new(type, arg, index, section_id))
      throw std::runtime_error(describe(type, arg, 0, true) +
                               "patch_context resolved an argument symbol_patcher did not");
  }

  // Run old_patch (the symbol_patcher patch of bo) and the same patch through
  // patch_context on a copy of bo's prior contents, then compare.  Rethrows
  // whatever old_patch threw so callers see unchanged behaviour.
  template <typename OldPatch>
  void
  patch_and_compare(xrt::bo& bo, buf_type type, std::string_view arg, std::string_view index,
                    std::string_view section_id, const patcher_config& cfg,
                    uint64_t value, bool is_arg, OldPatch&& old_patch)
  {
    patch_and_compare(reinterpret_cast<uint8_t*>(bo.map()), bo.size(), type, arg, index,
                      section_id, cfg, value, is_arg, std::forward<OldPatch>(old_patch));
  }

  // Same, for a buffer given by pointer and size.
  template <typename OldPatch>
  void
  patch_and_compare(uint8_t* base, size_t size, buf_type type, std::string_view arg,
                    std::string_view index, std::string_view section_id,
                    const patcher_config& cfg, uint64_t value, bool is_arg, OldPatch&& old_patch)
  {
    auto where = describe(type, arg, value, is_arg);
    auto id = find_new(type, arg, index, section_id);
    if (!id)
      throw std::runtime_error(where + "symbol_patcher resolved an argument patch_context did not");

    std::vector<uint8_t> scratch(base, base + size);

    std::exception_ptr old_ex;
    try {
      old_patch();
    }
    catch (...) {
      old_ex = std::current_exception();
    }

    std::exception_ptr new_ex;
    aiebu::patch_result result;
    try {
      result = m_ctx.patch(*id, scratch.data(), size, value, is_arg);
    }
    catch (...) {
      new_ex = std::current_exception();
    }

    if (classify(old_ex) != classify(new_ex))
      throw std::runtime_error(where + "symbol_patcher and patch_context failed differently");

    if (old_ex)
      std::rethrow_exception(old_ex);  // both failed the same way; nothing to compare

    compare_bytes(where, base, scratch, size);
    compare_ranges(where, cfg, result);

    xrt_core::message::send(xrt_core::message::severity_level::debug, "patch validate", where);
  }

private:
  static void
  compare_bytes(const std::string& where, const uint8_t* base,
                const std::vector<uint8_t>& scratch, size_t size)
  {
    if (std::memcmp(base, scratch.data(), size) == 0)
      return;

    size_t at = 0;
    while (base[at] == scratch[at])
      ++at;

    std::ostringstream ss;
    ss << where << "bytes differ, first at offset " << at << " (symbol_patcher 0x" << std::hex
       << static_cast<unsigned>(base[at]) << ", patch_context 0x" << static_cast<unsigned>(scratch[at]) << ")";
    throw std::runtime_error(ss.str());
  }

  static void
  compare_ranges(const std::string& where, const patcher_config& cfg,
                 const aiebu::patch_result& result)
  {
    auto want = expected_ranges(cfg);
    size_t i = 0;
    for (auto r : result.ranges) {
      if (i >= want.size() || want[i].first != r.offset || want[i].second != r.size)
        throw std::runtime_error(where + "sync range " + std::to_string(i) + " differs");

      ++i;
    }

    if (i != want.size())
      throw std::runtime_error(where + "patch_context reports " + std::to_string(i) +
                               " sync ranges, symbol_patcher syncs " + std::to_string(want.size()));
  }
};

} // namespace xrt_core::elf_patcher

#endif // XRT_PATCH_VALIDATE

#endif
