// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2025-2026 Advanced Micro Devices, Inc. All rights reserved.
#ifndef __HWEM__
#include "device_zocl_plugin.h"
#include "xrt.h"
#include "xrt/detail/xrt_mem.h"
#include "dev_zocl.h"
#include "aie_sys_parser.h"
#include "core/common/smi/smi.h"
#include "core/common/smi/smi_alveo.h"

#include "core/common/debug_ip.h"
#include "core/common/query_requests.h"
#include "core/common/xrt_profiling.h"
#include "core/pcie/linux/pcidev.h"
#include "plugin/xdp/shim_callbacks.h"
#include "plugin/xdp/hal_api_interface.h"
#include "plugin/xdp/hal_profile.h"
#include "core/common/xclbin_parser.h"
#include "shim.h"
#ifdef XRT_ENABLE_AIE
#include "core/edge/user/aie/graph_object.h"
#include "core/edge/user/aie/aie_buffer_object.h"
#endif
#include "core/edge/user/aie/profile_object.h"
#include <boost/format.hpp>
#include <filesystem>
#include <map>
#include <memory>
#include <poll.h>
#include <regex>
#include <string>

#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>

#include <boost/format.hpp>
#include <boost/tokenizer.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/json_parser.hpp>

#include "core/edge/include/zynq_ioctl.h"
#include "aie/aiereg.h"
#ifdef XRT_ENABLE_AIE
extern "C" {
#include <xaiengine.h>
}
#include "xaiengine/xlnx-ai-engine.h"
#endif

namespace {

namespace query = xrt_core::query;
using key_type = query::key_type;

struct drm_fd
{
  int fd;
  drm_fd(const std::string& file_path, int flags)
  {
    fd = open(file_path.c_str(), flags);
  }
  ~drm_fd()
  {
    if (fd > 0)
      close(fd);
  }
};

static std::map<query::key_type, std::unique_ptr<query::request>> query_tbl;

// Replace edge_linux::get_dev() with pci::get_dev() + cast to dev_zocl.
xrt_core::edge::dev_zocl*
get_zocldev(const xrt_core::device* device)
{
  auto pdev = xrt_core::pci::get_dev(device->get_device_id(), true);
  if (!pdev)
    throw xrt_core::error("Invalid device handle");
  auto* zdev = dynamic_cast<xrt_core::edge::dev_zocl*>(pdev.get());
  if (!zdev)
    throw xrt_core::error("Device is not a zocl device");
  return zdev;
}

struct bdf
{
  using result_type = query::pcie_bdf::result_type;

  static result_type
  get(const xrt_core::device* device, key_type)
  {
    auto dev = get_zocldev(device);
    return std::make_tuple(dev->m_domain, dev->m_bus, dev->m_dev, dev->m_func);
  }
};

struct board_name
{
  using result_type = query::board_name::result_type;

  static result_type
  get(const xrt_core::device* /*device*/, key_type)
  {
    result_type deviceName("edge");
    std::ifstream VBNV("/etc/xocl.txt");
    if (VBNV.is_open())
      VBNV >> deviceName;
    VBNV.close();
    return deviceName;
  }
};

static xclDeviceInfo2
init_device_info(const xrt_core::device* device)
{
  xclDeviceInfo2 dinfo = {};
  auto drv = ZYNQ::shim::handleCheck(device->get_user_handle());
  if (drv)
    drv->xclGetDeviceInfo2(&dinfo);
  return dinfo;
}

struct dev_info
{
  static std::any
  get(const xrt_core::device* device, key_type key)
  {
    static std::map<const xrt_core::device*, xclDeviceInfo2> infomap;
    auto it = infomap.find(device);
    if (it == infomap.end()) {
      auto ret = infomap.emplace(device, init_device_info(device));
      it = ret.first;
    }

    auto& deviceInfo = (*it).second;
    switch (key) {
    case key_type::edge_vendor:
      return deviceInfo.mVendorId;
    case key_type::rom_vbnv:
      return std::string(deviceInfo.mName);
    case key_type::rom_ddr_bank_size_gb:
    {
      static const uint32_t BYTES_TO_GBYTES = 30;
      return (deviceInfo.mDDRSize >> BYTES_TO_GBYTES);
    }
    case key_type::rom_ddr_bank_count_max:
      return static_cast<uint64_t>(deviceInfo.mDDRBankCount);
    case key_type::clock_freqs_mhz:
    {
      std::vector<std::string> clk_freqs;
      for (int i = 0; i < static_cast<int>(sizeof(deviceInfo.mOCLFrequency)/sizeof(deviceInfo.mOCLFrequency[0])); i++)
        clk_freqs.push_back(std::to_string(deviceInfo.mOCLFrequency[i]));
      return clk_freqs;
    }
    case key_type::rom_time_since_epoch:
      return static_cast<uint64_t>(deviceInfo.mTimeStamp);
    case key_type::device_class:
      return xrt_core::query::device_class::type::alveo;
    default:
      throw query::no_such_key(key);
    }
  }
};

struct aie_metadata_info {
  uint32_t num_cols;
  uint32_t num_rows;
  uint32_t shim_row;
  uint32_t core_row;
  uint32_t mem_row;
  uint32_t num_mem_row;
  uint8_t hw_gen;
};

static aie_metadata_info
get_aie_metadata_info(const xrt_core::device* device)
{
  std::string err;
  std::string value;
  static const std::string AIE_TAG = "aie_metadata";
  constexpr uint32_t major = 1;
  constexpr uint32_t minor = 0;
  constexpr uint32_t patch = 0;
  aie_metadata_info aie_meta;

  auto dev = get_zocldev(device);

  dev->sysfs_get("", AIE_TAG, err, value);
  if (!err.empty())
    throw xrt_core::query::sysfs_error(err);

  std::stringstream ss(value);
  boost::property_tree::ptree pt;
  boost::property_tree::read_json(ss, pt);

  if (pt.get<uint32_t>("schema_version.major") != major ||
      pt.get<uint32_t>("schema_version.minor") != minor ||
      pt.get<uint32_t>("schema_version.patch") != patch)
    throw xrt_core::error(-EINVAL, boost::str(boost::format("Aie Metadata major:minor:patch [%d:%d:%d] version are not matching")
        % pt.get<uint32_t>("schema_version.major")
        % pt.get<uint32_t>("schema_version.minor")
        % pt.get<uint32_t>("schema_version.patch")));

  aie_meta.num_cols = pt.get<uint32_t>("aie_metadata.driver_config.num_columns");
  aie_meta.num_rows = pt.get<uint32_t>("aie_metadata.driver_config.num_rows");
  aie_meta.shim_row = pt.get<uint32_t>("aie_metadata.driver_config.shim_row");
  aie_meta.core_row = pt.get<uint32_t>("aie_metadata.driver_config.aie_tile_row_start");
  if (!pt.get_optional<uint32_t>("aie_metadata.driver_config.mem_tile_row_start") ||
      !pt.get_optional<uint32_t>("aie_metadata.driver_config.mem_tile_num_rows")) {
    aie_meta.mem_row = pt.get<uint32_t>("aie_metadata.driver_config.reserved_row_start");
    aie_meta.num_mem_row = pt.get<uint32_t>("aie_metadata.driver_config.reserved_num_rows");
  }
  else {
    aie_meta.mem_row = pt.get<uint32_t>("aie_metadata.driver_config.mem_tile_row_start");
    aie_meta.num_mem_row = pt.get<uint32_t>("aie_metadata.driver_config.mem_tile_num_rows");
  }
  aie_meta.hw_gen = pt.get<uint8_t>("aie_metadata.driver_config.hw_gen");
  return aie_meta;
}

struct aie_core_info_sysfs
{
  using result_type = query::aie_core_info_sysfs::result_type;
  static result_type
  get(const xrt_core::device* device, key_type)
  {
    boost::property_tree::ptree ptarray;
    aie_metadata_info aie_meta = get_aie_metadata_info(device);
    auto base_path = "/sys/class/aie/";
    std::regex pattern(R"(aiepart_(\d+)_(\d+))");

    for (const auto& entry : std::filesystem::directory_iterator(base_path)) {
      if (!entry.is_directory())
        continue;

      std::string dir_name = entry.path().filename().string();
      std::smatch matches;

      if (!std::regex_match(dir_name, matches, pattern))
        continue;

      auto start_col = std::stoi(matches[1].str());
      auto num_col = std::stoi(matches[2].str());
      auto aiepart = std::to_string(start_col) + "_" + std::to_string(num_col);
      const aie_sys_parser asp(aiepart);

      for (int i = start_col; i < (start_col + num_col); ++i)
        for (int j = 0; j < (aie_meta.num_rows - 1); ++j)
          ptarray.push_back(std::make_pair(std::to_string(i) + "_" + std::to_string(j),
                            asp.aie_sys_read(i, (j + aie_meta.core_row))));
    }

    boost::property_tree::ptree pt;
    pt.add_child("aie_core", ptarray);
    pt.put("hw_gen", std::to_string(aie_meta.hw_gen));
    std::ostringstream oss;
    boost::property_tree::write_json(oss, pt);
    return oss.str();
  }
};

struct aie_shim_info_sysfs
{
  using result_type = query::aie_shim_info_sysfs::result_type;

  static result_type
  get(const xrt_core::device* device, key_type)
  {
    boost::property_tree::ptree ptarray;
    aie_metadata_info aie_meta = get_aie_metadata_info(device);
    const std::string aiepart = std::to_string(aie_meta.shim_row) + "_" + std::to_string(aie_meta.num_cols);
    const aie_sys_parser asp(aiepart);

    for (int i = 0; i < aie_meta.num_cols; ++i)
      ptarray.push_back(std::make_pair(std::to_string(i) + "_" + std::to_string(aie_meta.shim_row),
                         asp.aie_sys_read(i, aie_meta.shim_row)));

    boost::property_tree::ptree pt;
    pt.add_child("aie_shim", ptarray);
    pt.put("hw_gen", std::to_string(aie_meta.hw_gen));
    std::ostringstream oss;
    boost::property_tree::write_json(oss, pt);
    return oss.str();
  }
};

struct aie_mem_info_sysfs
{
  using result_type = query::aie_mem_info_sysfs::result_type;

  static result_type
  get(const xrt_core::device* device, key_type)
  {
    boost::property_tree::ptree ptarray;
    aie_metadata_info aie_meta = get_aie_metadata_info(device);
    const std::string aiepart = std::to_string(aie_meta.shim_row) + "_" + std::to_string(aie_meta.num_cols);
    const aie_sys_parser asp(aiepart);

    if (aie_meta.num_mem_row != 0) {
      for (int i = 0; i < aie_meta.num_cols; ++i)
        for (int j = 0; j < (aie_meta.num_mem_row - 1); ++j)
          ptarray.push_back(std::make_pair(std::to_string(i) + "_" + std::to_string(j),
                            asp.aie_sys_read(i, (j + aie_meta.mem_row))));
    }

    boost::property_tree::ptree pt;
    pt.add_child("aie_mem", ptarray);
    pt.put("hw_gen", std::to_string(aie_meta.hw_gen));
    std::ostringstream oss;
    boost::property_tree::write_json(oss, pt);
    return oss.str();
  }
};

struct kds_cu_info
{
  using result_type = query::kds_cu_info::result_type;
  using data_type = query::kds_cu_info::data_type;

  static result_type
  get(const xrt_core::device* device, key_type)
  {
    auto edev = get_zocldev(device);

    using tokenizer = boost::tokenizer<boost::char_separator<char>>;
    std::vector<std::string> stats;
    std::string errmsg;

    edev->sysfs_get("", "kds_custat_raw", errmsg, stats);
    if (!errmsg.empty())
      throw xrt_core::query::sysfs_error(errmsg);

    result_type cuStats;
    for (auto& line : stats) {
      boost::char_separator<char> sep(",");
      tokenizer tokens(line, sep);

      if (std::distance(tokens.begin(), tokens.end()) != 6)
        throw xrt_core::query::sysfs_error("CU statistic sysfs node corrupted");

      data_type data = { 0 };
      constexpr int radix = 16;
      tokenizer::iterator tok_it = tokens.begin();
      data.slot_index = std::stoi(std::string(*tok_it++));
      data.index      = std::stoi(std::string(*tok_it++));
      data.name       = std::string(*tok_it++);
      data.base_addr  = std::stoull(std::string(*tok_it++), nullptr, radix);
      data.status     = std::stoul(std::string(*tok_it++), nullptr, radix);
      data.usages     = std::stoul(std::string(*tok_it++));

      cuStats.push_back(std::move(data));
    }

    return cuStats;
  }
};

struct xclbin_uuid
{
  using result_type = query::xclbin_uuid::result_type;

  static result_type
  get(const xrt_core::device* device, key_type)
  {
    using tokenizer = boost::tokenizer<boost::char_separator<char>>;
    std::vector<std::string> xclbin_info;
    std::string errmsg;
    auto edev = get_zocldev(device);
    edev->sysfs_get("", "xclbinid", errmsg, xclbin_info);
    if (!errmsg.empty())
      throw xrt_core::query::sysfs_error(errmsg);

    for (auto& line : xclbin_info) {
      boost::char_separator<char> sep(" ");
      tokenizer tokens(line, sep);

      if (std::distance(tokens.begin(), tokens.end()) != 2)
        throw xrt_core::query::sysfs_error("xclbinid sysfs node corrupted");

      tokenizer::iterator tok_it = tokens.begin();
      tok_it++;  // skip slot_id
      return std::string(*tok_it);
    }

    return "";
  }
};

struct xclbin_slots
{
  using result_type = query::xclbin_slots::result_type;
  using slot_info = query::xclbin_slots::slot_info;
  using slot_id = query::xclbin_slots::slot_id;

  static result_type
  get(const xrt_core::device* device, key_type)
  {
    using tokenizer = boost::tokenizer<boost::char_separator<char>>;
    std::vector<std::string> xclbin_info;
    std::string errmsg;
    auto edev = get_zocldev(device);
    edev->sysfs_get("", "xclbinid", errmsg, xclbin_info);
    if (!errmsg.empty())
      throw xrt_core::query::sysfs_error(errmsg);

    result_type xclbin_data;
    for (auto& line : xclbin_info) {
      boost::char_separator<char> sep(" ");
      tokenizer tokens(line, sep);

      if (std::distance(tokens.begin(), tokens.end()) != 2)
        throw xrt_core::query::sysfs_error("xclbinid sysfs node corrupted");

      slot_info data{};
      tokenizer::iterator tok_it = tokens.begin();
      data.slot = std::stoi(std::string(*tok_it++));
      data.uuid = std::string(*tok_it++);

      xclbin_data.push_back(std::move(data));
    }

    return xclbin_data;
  }
};

struct instance
{
  using result_type = query::instance::result_type;

  static result_type
  get(const xrt_core::device* device, key_type)
  {
    std::string errmsg;
    auto edev = get_zocldev(device);

    std::string drv_exists;
    edev->sysfs_get("", "driver", errmsg, drv_exists);
    if (!errmsg.empty())
      throw xrt_core::query::sysfs_error(errmsg);

    return 0;
  }
};

struct aie_reg_read
{
  using result_type = query::aie_reg_read::result_type;

  static result_type
  get(const xrt_core::device* device, key_type, const std::any& r, const std::any& c, const std::any& reg)
  {
    auto dev = get_zocldev(device);
    uint32_t val = 0;
    const auto row = std::any_cast<query::aie_reg_read::row_type>(r) + 1;
    const auto col = std::any_cast<query::aie_reg_read::col_type>(c);
    const auto v   = std::any_cast<query::aie_reg_read::reg_type>(reg);

#ifdef XRT_ENABLE_AIE
    const static std::string aie_tag = "aie_metadata";
    const std::string zocl_device = dev->get_subdev_path("", 0);
    const uint32_t major = 1;
    const uint32_t minor = 0;
    const uint32_t patch = 0;

    std::string err;
    std::string value;

    dev->sysfs_get("", aie_tag, err, value);
    if (!err.empty())
      throw xrt_core::query::sysfs_error
        (err + ", The loading xclbin acceleration image doesn't use the Artificial "
         + "Intelligent Engines (AIE). No action will be performed.");

    std::stringstream ss(value);
    boost::property_tree::ptree pt;
    boost::property_tree::read_json(ss, pt);

    if (pt.get<uint32_t>("schema_version.major") != major ||
        pt.get<uint32_t>("schema_version.minor") != minor ||
        pt.get<uint32_t>("schema_version.patch") != patch)
      throw xrt_core::error(-EINVAL, boost::str(boost::format("Aie Metadata major:minor:patch [%d:%d:%d] version are not matching")
                                                               % pt.get<uint32_t>("schema_version.major")
                                                               % pt.get<uint32_t>("schema_version.minor")
                                                               % pt.get<uint32_t>("schema_version.patch")));

    int mKernelFD = open(zocl_device.c_str(), O_RDWR);
    if (!mKernelFD)
      throw xrt_core::error(-EINVAL, boost::str(boost::format("Cannot open %s") % zocl_device));

    XAie_DevInst* devInst;         // AIE Device Instance

    auto max_col = pt.get<uint32_t>("aie_metadata.driver_config.num_columns");
    auto max_row = pt.get<uint32_t>("aie_metadata.driver_config.num_rows");

    uint8_t mem_row_start, mem_num_rows;
    if (!pt.get_optional<uint8_t>("aie_metadata.driver_config.mem_tile_row_start") ||
        !pt.get_optional<uint8_t>("aie_metadata.driver_config.mem_tile_num_rows")) {
      mem_row_start = pt.get<uint8_t>("aie_metadata.driver_config.reserved_row_start");
      mem_num_rows = pt.get<uint8_t>("aie_metadata.driver_config.reserved_num_rows");
    }
    else {
      mem_row_start = pt.get<uint8_t>("aie_metadata.driver_config.mem_tile_row_start");
      mem_num_rows = pt.get<uint8_t>("aie_metadata.driver_config.mem_tile_num_rows");
    }

    XAie_SetupConfig(ConfigPtr,
      pt.get<uint8_t>("aie_metadata.driver_config.hw_gen"),
      pt.get<uint64_t>("aie_metadata.driver_config.base_address"),
      pt.get<uint8_t>("aie_metadata.driver_config.column_shift"),
      pt.get<uint8_t>("aie_metadata.driver_config.row_shift"),
      pt.get<uint8_t>("aie_metadata.driver_config.num_columns"),
      pt.get<uint8_t>("aie_metadata.driver_config.num_rows"),
      pt.get<uint8_t>("aie_metadata.driver_config.shim_row"),
      mem_row_start,
      mem_num_rows,
      pt.get<uint8_t>("aie_metadata.driver_config.aie_tile_row_start"),
      pt.get<uint8_t>("aie_metadata.driver_config.aie_tile_num_rows"));
    ConfigPtr.PartProp = {0};

    /* TODO get aie partition id and uid from XCLBIN or PDI, currently not supported*/
    uint32_t partition_id = 1;
    uint32_t uid = 0;
    drm_zocl_aie_fd aiefd_struct = {0, partition_id, uid, 0};
    if (ioctl(mKernelFD, DRM_IOCTL_ZOCL_AIE_FD, &aiefd_struct))
      throw xrt_core::error(-errno, "Create AIE failed. Can not get AIE fd");
    ConfigPtr.PartProp.Handle = aiefd_struct.fd;

    AieRC rc;
    XAie_InstDeclare(DevInst, &ConfigPtr);
    if ((rc = XAie_CfgInitialize(&DevInst, &ConfigPtr)) != XAIE_OK)
      throw xrt_core::error(-EINVAL, "Failed to initialize AIE configuration, error: " + std::to_string(rc));

    devInst = &DevInst;
    if (!devInst)
      throw xrt_core::error(-EINVAL, "Invalid aie object");

    if ((row <= 0) || (row >= max_row))
      throw xrt_core::error(-EINVAL, boost::str(boost::format("Invalid row, Row should be in range [0,%u]") % (max_row - 2)));

    if ((col < 0) || (col >= max_col))
      throw xrt_core::error(-EINVAL, boost::str(boost::format("Invalid column, Column should be in range [0,%u]") % (max_col - 1)));

    const std::map<std::string, uint32_t>& regmap = get_aie_register_map();
    auto it = regmap.find(v);
    if (it == regmap.end())
      throw xrt_core::error(-EINVAL, "Invalid register");

    rc = XAie_Read32(devInst, it->second + XAie_GetTileAddr(devInst, row, col), &val);
    if (rc != XAIE_OK)
      throw xrt_core::error(-EINVAL, boost::str(boost::format("Error reading register '%s' (0x%8x) for AIE[%u:%u]")
                                                               % v.c_str() % it->second % col % (row - 1)));
    close(mKernelFD);
#endif
    return val;
  }
};

static std::unique_ptr<drm_fd>
aie_get_drmfd(const xrt_core::device* device, const std::string& dev_path)
{
  const static std::string aie_tag = "aie_metadata";
  std::string err;
  std::string value;

  auto dev = get_zocldev(device);
  dev->sysfs_get("", aie_tag, err, value);
  if (!err.empty())
    throw xrt_core::query::sysfs_error
      (err + ", The loading xclbin acceleration image doesn't use the Artificial "
       + "Intelligent Engines (AIE). No action will be performed.");

  return std::make_unique<drm_fd>(dev_path, O_RDWR);
}

struct aie_get_freq
{
  using result_type = query::aie_get_freq::result_type;

  static result_type
  get(const xrt_core::device* device, key_type, const std::any& partition_id)
  {
    result_type freq = 0;
#if defined(XRT_ENABLE_AIE)
    const std::string zocl_device = get_zocldev(device)->get_subdev_path("", 0);
    auto fd_obj = aie_get_drmfd(device, zocl_device);
    if (fd_obj->fd < 0)
      throw xrt_core::error(-EINVAL, boost::str(boost::format("Cannot open %s") % zocl_device));

    struct drm_zocl_aie_freq_scale aie_arg;
    aie_arg.hw_ctx_id = 0;
    aie_arg.partition_id = std::any_cast<uint32_t>(partition_id);
    aie_arg.freq = 0;
    aie_arg.dir = 0;

    if (ioctl(fd_obj->fd, DRM_IOCTL_ZOCL_AIE_FREQSCALE, &aie_arg))
      throw xrt_core::error(-errno, boost::str(boost::format("Reading clock frequency from AIE partition(%d) failed") % aie_arg.partition_id));

    freq = aie_arg.freq;
#else
    throw xrt_core::error(-EINVAL, "AIE is not enabled for this device");
#endif
    return freq;
  }
};

struct aie_set_freq
{
  using result_type = query::aie_set_freq::result_type;

  static result_type
  get(const xrt_core::device* device, key_type, const std::any& partition_id, const std::any& freq)
  {
#if defined(XRT_ENABLE_AIE)
    const std::string zocl_device = get_zocldev(device)->get_subdev_path("", 0);
    auto fd_obj = aie_get_drmfd(device, zocl_device);
    if (fd_obj->fd < 0)
      throw xrt_core::error(-EINVAL, boost::str(boost::format("Cannot open %s") % zocl_device));

    struct drm_zocl_aie_freq_scale aie_arg;
    aie_arg.partition_id = std::any_cast<uint32_t>(partition_id);
    aie_arg.freq = std::any_cast<uint64_t>(freq);
    aie_arg.dir = 1;

    if (ioctl(fd_obj->fd, DRM_IOCTL_ZOCL_AIE_FREQSCALE, &aie_arg))
      throw xrt_core::error(-errno, boost::str(boost::format("Setting clock frequency for AIE partition (%d) failed") % aie_arg.partition_id));
#else
    throw xrt_core::error(-EINVAL, "AIE is not enabled for this device");
#endif
    return true;
  }
};

static float
get_thermal_temperature()
{
  const std::string path = "/sys/class/thermal/thermal_zone1/temp";
  std::ifstream file(path);
  if (!file.is_open())
    throw xrt_core::error(-ENODEV, "Failed to open file: " + path);

  int millidc;
  file >> millidc;
  file.close();

  return millidc / 1000.0f;
}

static void
set_thermal_threshold_temperature(uint32_t /*val*/)
{
  throw xrt_core::error(-ENOTSUP, "Feature Not Supported");
}

struct aie_thermal
{
  using result_type = query::aie_thermal::result_type;
  using thermal_type = xrt::aie::device::thermal_type;

  static result_type
  get(const xrt_core::device* /*device*/, key_type, const std::any& thermal)
  {
    auto thermal_t = std::any_cast<thermal_type>(thermal);

    switch (thermal_t) {
    case thermal_type::temperature:
      return get_thermal_temperature();
    default:
      throw xrt_core::error(-EINVAL, "Invalid thermal argument");
    }
  }

  static void
  put(const xrt_core::device* /*device*/, key_type, const std::any& thermal, const std::any& value)
  {
    auto thermal_t = std::any_cast<thermal_type>(thermal);
    auto val = std::any_cast<uint32_t>(value);

    switch (thermal_t) {
    case thermal_type::temperature:
      set_thermal_threshold_temperature(val);
      break;
    default:
      throw xrt_core::error(-EINVAL, "Invalid thermal argument");
    }
  }
};

struct aim_counter
{
  using result_type = query::aim_counter::result_type;

  static result_type
  get(const xrt_core::device* device, key_type, const std::any& dbg_ip_dt)
  {
    const auto dbg_ip_data = std::any_cast<query::aim_counter::debug_ip_data_type>(dbg_ip_dt);
    return xrt_core::debug_ip::get_aim_counter_result(device, dbg_ip_data);
  }
};

struct am_counter
{
  using result_type = query::am_counter::result_type;

  static result_type
  get(const xrt_core::device* device, key_type, const std::any& dbg_ip_dt)
  {
    const auto dbg_ip_data = std::any_cast<query::am_counter::debug_ip_data_type>(dbg_ip_dt);
    return xrt_core::debug_ip::get_am_counter_result(device, dbg_ip_data);
  }
};

struct xrt_smi_config
{
  using result_type = std::any;

  static result_type
  get(const xrt_core::device* /*device*/, key_type key, const std::any& reqType)
  {
    if (key != key_type::xrt_smi_config)
      throw xrt_core::query::no_such_key(key, "Not implemented");

    const auto xrt_smi_config_type = std::any_cast<xrt_core::query::xrt_smi_config::type>(reqType);
    switch (xrt_smi_config_type) {
    case xrt_core::query::xrt_smi_config::type::options_config:
      return xrt_core::smi::alveo::get_smi_config();
    default:
      throw xrt_core::query::no_such_key(key, "Not implemented");
    }
  }
};

struct xrt_smi_lists
{
  using result_type = std::any;

  static result_type
  get(const xrt_core::device* /*device*/, key_type key)
  {
    throw xrt_core::query::no_such_key(key, "Not implemented");
  }

  static result_type
  get(const xrt_core::device* /*device*/, key_type key, const std::any& reqType)
  {
    if (key != key_type::xrt_smi_lists)
      throw xrt_core::query::no_such_key(key, "Not implemented");

    const auto xrt_smi_lists_type = std::any_cast<xrt_core::query::xrt_smi_lists::type>(reqType);
    switch (xrt_smi_lists_type) {
    case xrt_core::query::xrt_smi_lists::type::validate_tests:
      return xrt_core::smi::get_list("validate", "run");
    case xrt_core::query::xrt_smi_lists::type::examine_reports:
      return xrt_core::smi::get_list("examine", "report");
    case xrt_core::query::xrt_smi_lists::type::configure_option_options:
      return xrt_core::smi::get_option_options("configure");
    case xrt_core::query::xrt_smi_lists::type::subcommands:
      return xrt_core::smi::alveo::get_subcommands_list();
    default:
      throw xrt_core::query::no_such_key(key, "Not implemented");
    }
  }
};

struct asm_counter
{
  using result_type = query::asm_counter::result_type;

  static result_type
  get(const xrt_core::device* device, key_type, const std::any& dbg_ip_dt)
  {
    const auto dbg_ip_data = std::any_cast<query::asm_counter::debug_ip_data_type>(dbg_ip_dt);
    return xrt_core::debug_ip::get_asm_counter_result(device, dbg_ip_data);
  }
};

struct lapc_status
{
  using result_type = query::lapc_status::result_type;

  static result_type
  get(const xrt_core::device* device, key_type, const std::any& dbg_ip_dt)
  {
    const auto dbg_ip_data = std::any_cast<query::lapc_status::debug_ip_data_type>(dbg_ip_dt);
    return xrt_core::debug_ip::get_lapc_status(device, dbg_ip_data);
  }
};

struct spc_status
{
  using result_type = query::spc_status::result_type;

  static result_type
  get(const xrt_core::device* device, key_type, const std::any& dbg_ip_dt)
  {
    const auto dbg_ip_data = std::any_cast<query::spc_status::debug_ip_data_type>(dbg_ip_dt);
    return xrt_core::debug_ip::get_spc_status(device, dbg_ip_data);
  }
};

struct accel_deadlock_status
{
  using result_type = query::accel_deadlock_status::result_type;

  static result_type
  get(const xrt_core::device* device, key_type, const std::any& dbg_ip_dt)
  {
    const auto dbg_ip_data = std::any_cast<query::accel_deadlock_status::debug_ip_data_type>(dbg_ip_dt);
    return xrt_core::debug_ip::get_accel_deadlock_status(device, dbg_ip_data);
  }
};

struct dtbo_path
{
  using result_type = query::dtbo_path::result_type;
  using slot_id_type = query::dtbo_path::slot_id_type;

  static result_type
  get(const xrt_core::device* device, key_type, const std::any& slot_id)
  {
    std::vector<std::string> dtbo_path_vec;
    std::string errmsg;
    auto edev = get_zocldev(device);
    edev->sysfs_get("", "dtbo_path", errmsg, dtbo_path_vec);
    if (!errmsg.empty() || dtbo_path_vec.empty())
      return {};

    using tokenizer = boost::tokenizer<boost::char_separator<char>>;
    for (auto& line : dtbo_path_vec) {
      boost::char_separator<char> sep(" ");
      tokenizer tokens(line, sep);

      if (std::distance(tokens.begin(), tokens.end()) != 2)
        throw xrt_core::query::sysfs_error("xclbinid sysfs node corrupted");

      tokenizer::iterator tok_it = tokens.begin();

      uint32_t slotId = static_cast<slot_id_type>(std::stoi(std::string(*tok_it++)));
      if (slotId == std::any_cast<slot_id_type>(slot_id))
        return std::string(*tok_it);
    }
    throw xrt_core::query::sysfs_error("no matching slot is found");
  }
};

struct debug_ip_layout_path
{
  using result_type = xrt_core::query::debug_ip_layout_path::result_type;

  static result_type
  get(const xrt_core::device* device, key_type, const std::any& param)
  {
    uint32_t size = std::any_cast<uint32_t>(param);
    std::string path;
    path.resize(size);
    auto drv = ZYNQ::shim::handleCheck(device->get_user_handle());
    if (drv)
      drv->xclGetDebugIPlayoutPath(const_cast<char*>(path.data()), size);
    return path;
  }
};

struct device_clock_freq_mhz
{
  using result_type = xrt_core::query::device_clock_freq_mhz::result_type;

  static result_type
  get(const xrt_core::device* device, key_type)
  {
    auto drv = ZYNQ::shim::handleCheck(device->get_user_handle());
    return drv ? drv->xclGetDeviceClockFreqMHz() : 0.0;
  }
};

struct trace_buffer_info
{
  using result_type = xrt_core::query::trace_buffer_info::result_type;

  static result_type
  get(const xrt_core::device* device, key_type, const std::any& param)
  {
    uint32_t input_samples = std::any_cast<uint32_t>(param);
    result_type buf_info;
    auto drv = ZYNQ::shim::handleCheck(device->get_user_handle());
    if (drv)
      drv->xclGetTraceBufferInfo(input_samples, buf_info.samples, buf_info.buf_size);
    return buf_info;
  }
};

struct host_max_bandwidth_mbps
{
  using result_type = xrt_core::query::host_max_bandwidth_mbps::result_type;

  static result_type
  get(const xrt_core::device* device, key_type, const std::any& param)
  {
    bool read = std::any_cast<bool>(param);
    auto drv = ZYNQ::shim::handleCheck(device->get_user_handle());
    if (!drv)
      return 0.0;
    return read ? drv->xclGetHostReadMaxBandwidthMBps()
                : drv->xclGetHostWriteMaxBandwidthMBps();
  }
};

struct kernel_max_bandwidth_mbps
{
  using result_type = xrt_core::query::kernel_max_bandwidth_mbps::result_type;

  static result_type
  get(const xrt_core::device* device, key_type, const std::any& param)
  {
    bool read = std::any_cast<bool>(param);
    auto drv = ZYNQ::shim::handleCheck(device->get_user_handle());
    if (!drv)
      return 0.0;
    return read ? drv->xclGetKernelReadMaxBandwidthMBps()
                : drv->xclGetKernelWriteMaxBandwidthMBps();
  }
};

struct read_trace_data
{
  using result_type = xrt_core::query::read_trace_data::result_type;

  static result_type
  get(const xrt_core::device* device, key_type, const std::any& param)
  {
    auto args = std::any_cast<xrt_core::query::read_trace_data::args>(param);

    result_type trace_buf;
    trace_buf.resize(args.buf_size);

    auto drv = ZYNQ::shim::handleCheck(device->get_user_handle());
    if (drv)
      drv->xclReadTraceData(trace_buf.data(), args.buf_size, args.samples,
                            args.ip_base_addr, args.words_per_sample);
    return trace_buf;
  }
};

template <typename ValueType>
struct sysfs_fcn
{
  static ValueType
  get(xrt_core::edge::dev_zocl* dev, const char* entry)
  {
    std::string err;
    ValueType value;
    dev->sysfs_get("", entry, err, value, static_cast<ValueType>(-1));
    if (!err.empty())
      throw xrt_core::query::sysfs_error(err);

    return value;
  }
};

template <>
struct sysfs_fcn<std::string>
{
  static std::string
  get(xrt_core::edge::dev_zocl* dev, const char* entry)
  {
    std::string err;
    std::string value;
    dev->sysfs_get("", entry, err, value);
    if (!err.empty())
      throw xrt_core::query::sysfs_error(err);

    return value;
  }
};

template <typename VectorValueType>
struct sysfs_fcn<std::vector<VectorValueType>>
{
  using ValueType = std::vector<VectorValueType>;

  static ValueType
  get(xrt_core::edge::dev_zocl* dev, const char* entry)
  {
    std::string err;
    ValueType value;
    dev->sysfs_get("", entry, err, value);
    if (!err.empty())
      throw xrt_core::query::sysfs_error(err);

    return value;
  }
};

template <typename QueryRequestType>
struct sysfs_get : QueryRequestType
{
  const char* entry;

  sysfs_get(const char* e)
    : entry(e)
  {}

  std::any
  get(const xrt_core::device* device) const
  {
    return sysfs_fcn<typename QueryRequestType::result_type>
      ::get(get_zocldev(device), entry);
  }
};

template <typename QueryRequestType, typename Getter>
struct function0_get : QueryRequestType
{
  std::any
  get(const xrt_core::device* device) const
  {
    auto k = QueryRequestType::key;
    return Getter::get(device, k);
  }
};

template <typename QueryRequestType, typename Getter>
struct function2_get : QueryRequestType
{
  std::any
  get(const xrt_core::device* device, const std::any& arg1, const std::any& arg2) const
  {
    auto k = QueryRequestType::key;
    return Getter::get(device, k, arg1, arg2);
  }
};

template <typename QueryRequestType, typename Getter, typename Setter>
struct function2_getput : virtual QueryRequestType
{
  std::any
  get(const xrt_core::device* device, const std::any& arg1) const
  {
    auto k = QueryRequestType::key;
    return Getter::get(device, k, arg1);
  }

  void
  put(const xrt_core::device* device, const std::any& arg1, const std::any& value) const
  {
    auto k = QueryRequestType::key;
    Setter::put(device, k, arg1, value);
  }
};

template <typename QueryRequestType, typename Getter>
struct function3_get : QueryRequestType
{
  std::any
  get(const xrt_core::device* device, const std::any& arg1, const std::any& arg2, const std::any& arg3) const
  {
    auto k = QueryRequestType::key;
    return Getter::get(device, k, arg1, arg2, arg3);
  }
};

template <typename QueryRequestType, typename Getter>
struct function4_get : virtual QueryRequestType
{
  std::any
  get(const xrt_core::device* device, const std::any& arg1) const
  {
    auto k = QueryRequestType::key;
    return Getter::get(device, k, arg1);
  }
};

template <typename QueryRequestType>
static void
emplace_sysfs_get(const char* entry)
{
  auto x = QueryRequestType::key;
  query_tbl.emplace(x, std::make_unique<sysfs_get<QueryRequestType>>(entry));
}

template <typename QueryRequestType, typename Getter>
static void
emplace_func0_request()
{
  auto k = QueryRequestType::key;
  query_tbl.emplace(k, std::make_unique<function0_get<QueryRequestType, Getter>>());
}

template <typename QueryRequestType, typename Getter>
static void
emplace_func2_request()
{
  auto k = QueryRequestType::key;
  query_tbl.emplace(k, std::make_unique<function2_get<QueryRequestType, Getter>>());
}

template <typename QueryRequestType, typename Getter, typename Setter = Getter>
static void
emplace_func2_getput()
{
  auto k = QueryRequestType::key;
  query_tbl.emplace(k, std::make_unique<function2_getput<QueryRequestType, Getter, Setter>>());
}

template <typename QueryRequestType, typename Getter>
static void
emplace_func3_request()
{
  auto k = QueryRequestType::key;
  query_tbl.emplace(k, std::make_unique<function3_get<QueryRequestType, Getter>>());
}

template <typename QueryRequestType, typename Getter>
static void
emplace_func4_request()
{
  auto k = QueryRequestType::key;
  query_tbl.emplace(k, std::make_unique<function4_get<QueryRequestType, Getter>>());
}

static void
initialize_query_table()
{
  emplace_func0_request<query::edge_vendor,             dev_info>();

  emplace_func0_request<query::rom_vbnv,                dev_info>();
  emplace_func0_request<query::rom_ddr_bank_size_gb,    dev_info>();
  emplace_func0_request<query::rom_ddr_bank_count_max,  dev_info>();
  emplace_func0_request<query::rom_time_since_epoch,    dev_info>();

  emplace_func0_request<query::clock_freqs_mhz,         dev_info>();
  emplace_func0_request<query::device_class,            dev_info>();
  emplace_func0_request<query::aie_core_info_sysfs,     aie_core_info_sysfs>();
  emplace_func0_request<query::aie_shim_info_sysfs,     aie_shim_info_sysfs>();
  emplace_func0_request<query::aie_mem_info_sysfs,      aie_mem_info_sysfs>();
  emplace_func3_request<query::aie_reg_read,            aie_reg_read>();
  emplace_func4_request<query::aie_get_freq,            aie_get_freq>();
  emplace_func2_request<query::aie_set_freq,            aie_set_freq>();
  emplace_func2_getput<query::aie_thermal,              aie_thermal>();

  emplace_sysfs_get<query::mem_topology_raw>          ("mem_topology");
  emplace_sysfs_get<query::group_topology>            ("mem_topology");
  emplace_sysfs_get<query::ip_layout_raw>             ("ip_layout");
  emplace_sysfs_get<query::debug_ip_layout_raw>       ("debug_ip_layout");
  emplace_sysfs_get<query::aie_metadata>              ("aie_metadata");
  emplace_sysfs_get<query::graph_status>              ("graph_status");
  emplace_sysfs_get<query::memstat>                   ("memstat");
  emplace_sysfs_get<query::memstat_raw>               ("memstat_raw");
  emplace_sysfs_get<query::error>                     ("errors");
  emplace_sysfs_get<query::xclbin_full>               ("xclbin_full");
  emplace_sysfs_get<query::host_mem_addr>             ("host_mem_addr");
  emplace_sysfs_get<query::host_mem_size>             ("host_mem_size");
  emplace_func0_request<query::pcie_bdf,                bdf>();
  emplace_func0_request<query::board_name,              board_name>();
  emplace_func0_request<query::xclbin_uuid,             xclbin_uuid>();

  emplace_func0_request<query::kds_cu_info,             kds_cu_info>();
  emplace_func0_request<query::instance,                instance>();
  emplace_func0_request<query::xclbin_slots,            xclbin_slots>();

  emplace_func4_request<query::aim_counter,             aim_counter>();
  emplace_func4_request<query::am_counter,              am_counter>();
  emplace_func4_request<query::asm_counter,             asm_counter>();
  emplace_func4_request<query::xrt_smi_config,          xrt_smi_config>();
  emplace_func4_request<query::xrt_smi_lists,           xrt_smi_lists>();
  emplace_func4_request<query::lapc_status,             lapc_status>();
  emplace_func4_request<query::spc_status,              spc_status>();
  emplace_func4_request<query::accel_deadlock_status,   accel_deadlock_status>();
  emplace_func4_request<query::dtbo_path,               dtbo_path>();

  emplace_func4_request<query::debug_ip_layout_path,    debug_ip_layout_path>();
  emplace_func0_request<query::device_clock_freq_mhz,   device_clock_freq_mhz>();
  emplace_func4_request<query::trace_buffer_info,       trace_buffer_info>();
  emplace_func4_request<query::read_trace_data,         read_trace_data>();
  emplace_func4_request<query::host_max_bandwidth_mbps, host_max_bandwidth_mbps>();
  emplace_func4_request<query::kernel_max_bandwidth_mbps, kernel_max_bandwidth_mbps>();
}

struct X { X() { initialize_query_table(); } };
static X x;

} // anonymous namespace

namespace xrt_core {

const query::request&
device_zocl::
lookup_query(query::key_type query_key) const
{
  auto it = query_tbl.find(query_key);

  if (it == query_tbl.end())
    throw query::no_such_key(query_key);

  return *(it->second);
}

device_zocl::
device_zocl(handle_type device_handle, id_type device_id)
  : noshim<device_pcie>(device_handle, device_id, true)
{
}

ZYNQ::shim*
device_zocl::
get_shim() const
{
  auto drv = ZYNQ::shim::handleCheck(get_device_handle());
  if (!drv)
    throw xrt_core::system_error(ENODEV, "invalid zocl device handle");
  return drv;
}

void
device_zocl::
read(uint64_t /*offset*/, void* /*buf*/, uint64_t /*len*/) const
{
  throw error(-ENODEV, "read failed");
}

void
device_zocl::
write(uint64_t /*offset*/, const void* /*buf*/, uint64_t /*len*/) const
{
  throw error(-ENODEV, "write failed");
}

void
device_zocl::
reset(query::reset_type& key) const
{
  switch (key.get_key()) {
  case query::reset_key::hot:
    throw error(-ENODEV, "Hot reset not supported");
  case query::reset_key::kernel:
    throw error(-ENODEV, "OCL dynamic region reset not supported");
  case query::reset_key::ert:
    throw error(-ENODEV, "ERT reset not supported");
  case query::reset_key::ecc:
    throw error(-ENODEV, "Soft Kernel reset not supported");
  case query::reset_key::aie:
    throw error(-ENODEV, "AIE reset not supported");
  default:
    throw error(-ENODEV, "invalid argument");
  }
}

void
device_zocl::
reset() const
{
  get_shim()->xclReset();
}

void
device_zocl::
user_reset(xclResetKind kind)
{
  if (auto ret = get_shim()->resetDevice(kind))
    throw error(ret, "failed to reset device");
}

// profiling_wrapper calls below use canonical xcl* HAL API names from xdp::hal::APIs
// (xdp/profile/writer/hal/hal_apis.h). The summary writer filters by that whitelist,
// so any other name would be silently excluded from the HAL API Calls section in summary.csv.
void
device_zocl::
close_device()
{
  xdp::hal::profiling_wrapper("xclClose", [this] {
    auto drv = ZYNQ::shim::handleCheck(get_device_handle());
    if (drv)
      delete drv;
  });
}

void
device_zocl::
open_context(const xrt::uuid& xclbin_uuid, unsigned int ip_index, bool shared)
{
  xdp::hal::profiling_wrapper("xclOpenContext", [this, &xclbin_uuid, ip_index, shared] {
    auto drv = get_shim();
    if (auto ret = drv->xclOpenContext(xclbin_uuid.get(), ip_index, shared))
      throw xrt_core::system_error(ret, "failed to open ip context");
  });
}

void
device_zocl::
close_context(const xrt::uuid& xclbin_uuid, unsigned int ip_index)
{
  xdp::hal::profiling_wrapper("xclCloseContext", [this, &xclbin_uuid, ip_index] {
    auto drv = get_shim();
    if (auto ret = drv->xclCloseContext(xclbin_uuid.get(), ip_index))
      throw xrt_core::system_error(ret, "failed to close ip context");
  });
}

void
device_zocl::
reg_read(uint32_t ipidx, uint32_t offset, uint32_t* data) const
{
  xdp::hal::profiling_wrapper("xclRegRead", [this, ipidx, offset, data] {
    auto drv = get_shim();
    if (auto ret = drv->xclRegRead(ipidx, offset, data))
      throw xrt_core::system_error(ret, "failed to read ip(" + std::to_string(ipidx) + ")");
  });
}

void
device_zocl::
reg_write(uint32_t ipidx, uint32_t offset, uint32_t data)
{
  xdp::hal::profiling_wrapper("xclRegWrite", [this, ipidx, offset, data] {
    auto drv = get_shim();
    if (auto ret = drv->xclRegWrite(ipidx, offset, data))
      throw xrt_core::system_error(ret, "failed to write ip(" + std::to_string(ipidx) + ")");
  });
}

void
device_zocl::
xread(enum xclAddressSpace addr_space, uint64_t offset, void* buffer, size_t size) const
{
  xdp::hal::profiling_wrapper("xclRead", [this, addr_space, offset, buffer, size] {
    auto drv = get_shim();
    if (size != drv->xclRead(addr_space, offset, buffer, size))
      throw xrt_core::system_error(-1, "failed to read at address (" + std::to_string(offset) + ")");
  });
}

void
device_zocl::
xwrite(enum xclAddressSpace addr_space, uint64_t offset, const void* buffer, size_t size)
{
  xdp::hal::profiling_wrapper("xclWrite", [this, addr_space, offset, buffer, size] {
    auto drv = get_shim();
    if (size != drv->xclWrite(addr_space, offset, buffer, size))
      throw xrt_core::system_error(-1, "failed to write to address (" + std::to_string(offset) + ")");
  });
}

void
device_zocl::
exec_buf(xrt_core::buffer_handle* bo)
{
  xdp::hal::profiling_wrapper("xclExecBuf", [this, bo] {
    auto drv = get_shim();
    if (auto ret = drv->xclExecBuf(bo->get_xcl_handle()))
      throw xrt_core::system_error(ret, "failed to launch execution buffer");
  });
}

int
device_zocl::
exec_wait(int timeout_ms) const
{
  return xdp::hal::profiling_wrapper("xclExecWait", [this, timeout_ms] {
    return get_shim()->xclExecWait(timeout_ms);
  });
}

void
device_zocl::
load_axlf_impl(const axlf* buffer, bool meta)
{
  bool checkDrmFD = xrt_core::config::get_enable_flat() ? false : true;
  auto drv = ZYNQ::shim::handleCheck(get_device_handle(), checkDrmFD);
  if (!drv)
    throw xrt_core::system_error(ENODEV, "invalid zocl device handle");
  auto handle = get_device_handle();

  // Retrieve any profiling information still on this device from any previous
  // configuration before the device is reconfigured with the new xclbin (when
  // profiling is enabled).
  xdp::flush_device(handle);

  if (!meta) {
    if (auto ret = drv->xclLoadXclBin(buffer))
      throw xrt_core::system_error(-ret, "failed to load xclbin");
  }

  register_axlf(buffer);

#ifdef XRT_ENABLE_AIE
  auto data = get_axlf_section(AIE_METADATA);
  if (data.first && data.second)
    drv->registerAieArray();
#endif

  /* If PDI is the only section, return here */
  if (xrt_core::xclbin::is_aie_only(buffer)) {
    // Update the profiling library with the information on this new AIE xclbin
    // configuration on this device as appropriate (when profiling is enabled).
    if (!drv->get_hw_context_enable())
      xdp::update_device(handle, false);
#ifndef __HWEM__
    // Setup the user-accessible HAL API profiling interface so user host
    // code can call functions to directly read counter values on profiling IP
    // (if enabled in the xrt.ini).
    START_DEVICE_PROFILING_CB(handle);
#endif
    return;
  }

  // Skipping if only loading xclbin metadata
  if (!meta) {
    // scheduler::init skipped — calls raw xcl* globals that collide with pcie shim
    if (auto ret = drv->mapKernelControl(xrt_core::xclbin::get_cus_pair(buffer)))
      throw xrt_core::system_error(ret, "failed to map CUs");
    if (auto ret = drv->mapKernelControl(xrt_core::xclbin::get_dbg_ips_pair(buffer), true))
      throw xrt_core::system_error(ret, "failed to map debug IPs");
  }

  // Update the profiling library with the information on this new xclbin
  // configuration on this device as appropriate (when profiling is enabled).
  if (!drv->get_hw_context_enable())
    xdp::update_device(handle, false);
#ifndef __HWEM__
  // Setup the user-accessible HAL API profiling interface so user host
  // code can call functions to directly read counter values on profiling IP
  // (if enabled in the xrt.ini).
  START_DEVICE_PROFILING_CB(handle);
#endif
}

void
device_zocl::
load_axlf(const axlf* buffer)
{
  xdp::hal::profiling_wrapper("xclLoadXclbin", [this, buffer] {
    load_axlf_impl(buffer, false);
  });
}

void
device_zocl::
set_cu_read_range(cuidx_type cuidx, uint32_t start, uint32_t size)
{
  auto drv = get_shim();
  if (auto ret = drv->xclIPSetReadRange(cuidx.index, start, size))
    throw xrt_core::error(ret, "failed to set cu read range");
}

std::unique_ptr<xrt_core::graph_handle>
device_zocl::
open_graph_handle(const xrt::uuid& xclbin_id, const char* name, xrt::graph::access_mode am)
{
#ifdef XRT_ENABLE_AIE
  return std::make_unique<zynqaie::graph_object>(
                 static_cast<ZYNQ::shim*>(get_device_handle()), xclbin_id, name, am);
#else
  throw xrt_core::error(std::errc::not_supported, __func__);
#endif
}

std::unique_ptr<xrt_core::profile_handle>
device_zocl::
open_profile_handle()
{
#ifdef XRT_ENABLE_AIE
  auto drv = get_shim();

  if (not drv->isAieRegistered())
    throw xrt_core::error(-EINVAL, "No AIE presented");

  auto aie_array = drv->get_aie_array_shared();

  return std::make_unique<zynqaie::profile_object>(static_cast<ZYNQ::shim*>(get_device_handle()), aie_array);
#else
  throw xrt_core::error(std::errc::not_supported, __func__);
#endif
}

std::unique_ptr<xrt_core::aie_buffer_handle>
device_zocl::
open_aie_buffer_handle(const xrt::uuid& xclbin_id, const char* name)
{
#ifdef XRT_ENABLE_AIE
  return std::make_unique<zynqaie::aie_buffer_object>(this, xclbin_id, name);
#else
  throw xrt_core::error(std::errc::not_supported, __func__);
#endif
}

std::unique_ptr<hwctx_handle>
device_zocl::
create_hw_context(const xrt::uuid& xclbin_uuid,
                  const xrt::hw_context::cfg_param_type& cfg_param,
                  xrt::hw_context::access_mode mode) const
{
  return xdp::hal::profiling_wrapper("create_hw_context", [this, &xclbin_uuid, &cfg_param, mode] {
    // Call ZYNQ member directly — global xrt::shim_int::create_hw_context resolves
    // to the pcie version under the plugin model (xocl::shim::handleCheck misinterprets
    // the ZYNQ::shim* handle).
    return get_shim()->create_hw_context(get_device_handle(), xclbin_uuid, cfg_param, mode);
  });
}

void
device_zocl::
register_xclbin(const xrt::xclbin& xclbin) const
{
  get_shim()->register_xclbin(xclbin);
}

std::unique_ptr<buffer_handle>
device_zocl::
alloc_bo(size_t size, uint64_t flags)
{
  return xdp::hal::profiling_wrapper("xclAllocBO", [this, size, flags] {
    return get_shim()->xclAllocBO(size, xcl_bo_flags{flags}.flags);
  });
}

std::unique_ptr<buffer_handle>
device_zocl::
alloc_bo(void* userptr, size_t size, uint64_t flags)
{
  return xdp::hal::profiling_wrapper("xclAllocUserPtrBO", [this, userptr, size, flags] {
    return get_shim()->xclAllocUserPtrBO(userptr, size, xcl_bo_flags{flags}.flags);
  });
}

std::unique_ptr<buffer_handle>
device_zocl::
import_bo(pid_t pid, shared_handle::export_handle ehdl)
{
  if (pid == 0 || getpid() == pid)
    return get_shim()->xclImportBO(ehdl, 0);

#if defined(SYS_pidfd_open) && defined(SYS_pidfd_getfd)
  auto pidfd = syscall(SYS_pidfd_open, pid, 0);
  if (pidfd < 0)
    throw xrt_core::system_error(errno, "pidfd_open failed");

  auto bofd = syscall(SYS_pidfd_getfd, pidfd, ehdl, 0);
  if (bofd < 0) {
    ::close(pidfd);
    throw xrt_core::system_error
      (errno, "pidfd_getfd failed, check that ptrace access mode "
       "allows PTRACE_MODE_ATTACH_REALCREDS.  For more details please "
       "check /etc/sysctl.d/10-ptrace.conf");
  }

  auto bo = get_shim()->xclImportBO(bofd, 0);
  ::close(bofd);
  ::close(pidfd);
  return bo;
#else
  throw xrt_core::system_error
    (std::errc::not_supported,
     "Importing buffer object from different process requires XRT "
     " built and installed on a system with 'pidfd' kernel support");
#endif
}

void
device_zocl::
get_device_info(xclDeviceInfo2* info)
{
  auto drv = get_shim();
  if (auto ret = drv->xclGetDeviceInfo2(info))
    throw system_error(ret, "failed to get device info");
}

std::string
device_zocl::
get_sysfs_path(const std::string& /*subdev*/, const std::string& entry)
{
  auto drv = get_shim();
  return drv->xclGetSysfsPath(entry);
}

#ifdef XRT_ENABLE_AIE

void
device_zocl::
open_aie_context(xrt::aie::access_mode am)
{
  auto drv = get_shim();

  if (int ret = drv->openAIEContext(am))
    throw xrt_core::error(ret, "Fail to open AIE context");

  drv->setAIEAccessMode(am);
}

void
device_zocl::
reset_aie()
{
  auto drv = get_shim();

  if (!drv->isAieRegistered())
    throw xrt_core::error(-EINVAL, "No AIE presented");

  auto aie_array = drv->get_aie_array_shared();

  if (!aie_array->is_context_set())
    aie_array->open_context(this, xrt::aie::access_mode::primary);

  aie_array->reset(this, 0 /*hw_context_id*/, xrt_core::edge::aie::full_array_id);
}

void
device_zocl::
wait_gmio(const char* gmioName)
{
  auto drv = get_shim();

  if (!drv->isAieRegistered())
    throw xrt_core::error(-EINVAL, "No AIE presented");

  auto aie_array = drv->get_aie_array_shared();

  if (!aie_array->is_context_set())
    aie_array->open_context(this, xrt::aie::access_mode::primary);

  aie_array->wait_gmio(gmioName);
}

#endif // XRT_ENABLE_AIE

void
device_zocl::
load_axlf_meta(const axlf* buffer)
{
  xdp::hal::profiling_wrapper("xclLoadXclbin", [this, buffer] {
    load_axlf_impl(buffer, true);
  });
}

xclInterruptNotifyHandle
device_zocl::
open_ip_interrupt_notify(unsigned int ip_index)
{
  auto drv = get_shim();
  int fd = drv->xclOpenIPInterruptNotify(ip_index, 0);
  if (fd < 0)
    throw xrt_core::system_error(-fd, "failed to open ip interrupt notify");
  return fd;
}

void
device_zocl::
close_ip_interrupt_notify(xclInterruptNotifyHandle handle)
{
  auto drv = get_shim();
  drv->xclCloseIPInterruptNotify(handle);
}

void
device_zocl::
enable_ip_interrupt(xclInterruptNotifyHandle handle)
{
  int enable = 1;
  if (::write(handle, &enable, sizeof(enable)) == -1)
    throw error(errno, "enable_ip_interrupt failed POSIX write");
}

void
device_zocl::
disable_ip_interrupt(xclInterruptNotifyHandle handle)
{
  int disable = 1;
  if (::write(handle, &disable, sizeof(disable)) == -1)
    throw error(errno, "disable_ip_interrupt failed POSIX write");
}

void
device_zocl::
wait_ip_interrupt(xclInterruptNotifyHandle handle)
{
  int pending = 0;
  if (::read(handle, &pending, sizeof(pending)) == -1)
    throw error(errno, "wait_ip_interrupt failed POSIX read");
}

std::cv_status
device_zocl::
wait_ip_interrupt(xclInterruptNotifyHandle handle, int32_t timeout)
{
  struct pollfd pfd = {.fd=handle, .events=POLLIN};
  int32_t ret = 0;

  ret = ::poll(&pfd, 1, timeout);
  if (ret < 0)
    throw error(errno, "wait_timeout: failed POSIX poll");

  if (ret == 0)
    return std::cv_status::timeout;

  if (pfd.revents & POLLIN) {
    int pending = 0;
    if (::read(handle, &pending, sizeof(pending)) == -1)
      throw error(errno, "Interrupt received but read failed");
    return std::cv_status::no_timeout;
  }

  throw error(-EINVAL, boost::str(boost::format("wait_timeout: POSIX poll unexpected event: %d") % pfd.revents));
}

} // namespace xrt_core

#endif  // !__HWEM__
