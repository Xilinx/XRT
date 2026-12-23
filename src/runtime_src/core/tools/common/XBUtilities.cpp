// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2019-2022 Xilinx, Inc
// Copyright (C) 2022-2026 Advanced Micro Devices, Inc. All rights reserved.

#include "XBUtilities.h"
#include "XBUtilitiesCore.h"

#include "common/error.h"
#include "common/info_platform.h"
#include "common/info_vmr.h"
#include "common/utils.h"
#include "common/message.h"
#include "common/system.h"
#include "common/sysinfo.h"
#include "common/utils.h"
#include "common/smi/smi.h"
#include "common/module_loader.h"
#include "xrt/detail/version-slim.h"

#include <boost/algorithm/string/split.hpp>
#include <boost/format.hpp>
#include <boost/property_tree/json_parser.hpp>
#include <boost/tokenizer.hpp>

#include <algorithm>
#include <filesystem>
#include <limits>
#include <iostream>
#include <map>
#include <regex>
#include <set>
#include <stdexcept>


#ifdef _WIN32
# pragma comment(lib, "Ws2_32.lib")
/* need to link the lib for the following to work */
# define be32toh ntohl
#else
# include <unistd.h> // SUDO check
#endif

#define ALIGN(x, a)     (((x) + ((a) - 1)) & ~((a) - 1))
#define PALIGN(p, a)    ((char *)(ALIGN((unsigned long long)(p), (a))))
#define GET_CELL(p)     (p += 4, *((const uint32_t *)(p-4)))

// ------ C O N S T A N T   V A R I A B L E S ---------------------------------
static const uint32_t FDT_BEGIN_NODE = 0x1;
static const uint32_t FDT_PROP = 0x3;
static const uint32_t FDT_END = 0x9;

// ------ L O C A L  F U N C T I O N S  A N D  S T R U C T S ------------------
struct fdt_header {
  uint32_t magic;
  uint32_t totalsize;
  uint32_t off_dt_struct;
  uint32_t off_dt_strings;
  uint32_t off_mem_rsvmap;
  uint32_t version;
  uint32_t last_comp_version;
  uint32_t boot_cpuid_phys;
  uint32_t size_dt_strings;
  uint32_t size_dt_struct;
};

namespace xq = xrt_core::query;

namespace {

// User-domain paths enumerate user devices first, then mgmt devices.
// Mgmt-domain paths (xbmgmt) use mgmt devices only.
std::pair<bool, xrt_core::device::id_type>
map_device_index(xrt_core::device::id_type index, bool in_user_domain)
{
  if (!in_user_domain)
    return {false, index};

  const auto user_total = xrt_core::get_total_devices(true).first;
  if (index < user_total)
    return {true, index};
  return {false, index - user_total};
}

} // namespace

xrt_core::device::id_type
XBUtilities::get_enumerated_device_count(bool inUserDomain)
{
  if (!inUserDomain)
    return xrt_core::get_total_devices(false).first;

  const auto user_total = xrt_core::get_total_devices(true).first;
  const auto mgmt_total = xrt_core::get_total_devices(false).first;

  // xrt-smi user domain: include mgmt PF only on Ryzen (NPU) platforms.
  if (mgmt_total) {
    try {
      const auto device = xrt_core::get_mgmtpf_device(0);
      const auto device_class = xrt_core::device_query_default<xq::device_class>(
        device, xq::device_class::type::alveo);
      if (device_class == xq::device_class::type::ryzen)
        return user_total + mgmt_total;
    }
    catch (const std::exception&) {
      // mgmt present but not accessible; omit from xrt-smi user enumeration
    }
  }

  return user_total;
}

// ------ F U N C T I O N S ---------------------------------------------------

std::string
XBUtilities::Timer::format_time(std::chrono::duration<double> duration) 
{
  auto hours = std::chrono::duration_cast<std::chrono::hours>(duration);
  auto minutes = std::chrono::duration_cast<std::chrono::minutes>(duration);
  auto seconds = std::chrono::duration_cast<std::chrono::seconds>(duration);

  std::string formatted_time;
  if (hours.count() != 0) 
    formatted_time += std::to_string(hours.count()) + "h ";

  if (hours.count() != 0 || minutes.count() != 0) 
    formatted_time += std::to_string(minutes.count() % 60) + "m ";

  formatted_time += std::to_string(seconds.count() % 60) + "s";

  return formatted_time;
}


boost::property_tree::ptree
XBUtilities::get_available_bdfs(bool inUserDomain)
{
  // Minimal listing for BDF selection and str_available_devs.
  xrt_core::device_collection deviceCollection;
  collect_devices(std::set<std::string> {"_all_"}, inUserDomain, deviceCollection);
  boost::property_tree::ptree pt;
  for (const auto & device : deviceCollection) {
    boost::property_tree::ptree pt_dev;
    pt_dev.put("bdf", xrt_core::query::pcie_bdf::to_string(xrt_core::device_query<xrt_core::query::pcie_bdf>(device)));

    const auto device_class = xrt_core::device_query_default<xrt_core::query::device_class>(device, xrt_core::query::device_class::type::alveo);
    pt_dev.put("device_class", xrt_core::query::device_class::enum_to_str(device_class));

    const auto is_mfg = xrt_core::device_query_default<xrt_core::query::is_mfg>(device, false);

    if (is_mfg) {
      auto mGoldenVer = xrt_core::device_query<xrt_core::query::mfg_ver>(device);
      std::string vbnv = "xilinx_" + xrt_core::device_query<xrt_core::query::board_name>(device) + "_GOLDEN_"+ std::to_string(mGoldenVer);
      pt_dev.put("vbnv", vbnv);
    }
    else {
      switch (device_class) {
      case xrt_core::query::device_class::type::alveo:
      case xrt_core::query::device_class::type::edge:
        pt_dev.put("vbnv", xrt_core::device_query<xrt_core::query::rom_vbnv>(device));
        break;
      case xrt_core::query::device_class::type::ryzen:
        pt_dev.put("name", xrt_core::platform::get_device_name(device.get()));
        break;
      }
    }

    pt.push_back(std::make_pair("", pt_dev));
  }
  return pt;
}

boost::property_tree::ptree
XBUtilities::get_available_devices(bool inUserDomain)
{
  xrt_core::device_collection deviceCollection;
  collect_devices(std::set<std::string> {"_all_"}, inUserDomain, deviceCollection);
  boost::property_tree::ptree pt;
  for (const auto & device : deviceCollection) {
    boost::property_tree::ptree pt_dev;
    pt_dev.put("bdf", xrt_core::query::pcie_bdf::to_string(xrt_core::device_query<xrt_core::query::pcie_bdf>(device)));

    const auto device_class = xrt_core::device_query_default<xrt_core::query::device_class>(device, xrt_core::query::device_class::type::alveo);
    pt_dev.put("device_class", xrt_core::query::device_class::enum_to_str(device_class));

    //user pf doesn't have mfg node. Also if user pf is loaded, it means that the card is not is mfg mode
    const auto is_mfg = xrt_core::device_query_default<xrt_core::query::is_mfg>(device, false);

    //if factory mode
    if (is_mfg) {
      auto mGoldenVer = xrt_core::device_query<xrt_core::query::mfg_ver>(device);
      std::string vbnv = "xilinx_" + xrt_core::device_query<xrt_core::query::board_name>(device) + "_GOLDEN_"+ std::to_string(mGoldenVer);
      pt_dev.put("vbnv", vbnv);
      pt_dev.put("id", "n/a");
      pt_dev.put("instance","n/a");
    }
    else {
      switch (device_class) {
      case xrt_core::query::device_class::type::alveo:
      case xrt_core::query::device_class::type::edge:
        pt_dev.put("vbnv", xrt_core::device_query<xrt_core::query::rom_vbnv>(device));
        break;
      case xrt_core::query::device_class::type::ryzen:
        pt_dev.put("name", xrt_core::platform::get_device_name(device.get()));
        break;
      }

      if (device_class == xrt_core::query::device_class::type::ryzen) {
        try { // Ryzen/NPU: derive UUID from PCIe BDF
          pt_dev.put("id", xrt_core::query::pcie_bdf::to_uuid(
            xrt_core::device_query<xrt_core::query::pcie_bdf>(device)).to_string());
        }
        catch(...) {}
      }
      else {
        try { //1RP
          pt_dev.put("id", xrt_core::query::rom_time_since_epoch::to_string(
            xrt_core::device_query<xrt_core::query::rom_time_since_epoch>(device)));
        }
        catch(...) {}

        try { //2RP - overwrites 1RP if available
          auto logic_uuids = xrt_core::device_query<xrt_core::query::logic_uuids>(device);
          if (!logic_uuids.empty())
            pt_dev.put("id", xrt_core::query::interface_uuids::to_uuid_upper_string(logic_uuids[0]));
        }
        catch(...) {}
      }

      try {
        const auto fw_ver = xrt_core::device_query<xq::firmware_version>(device, xq::firmware_version::firmware_type::npu_firmware);
        std::string version = "N/A";
        if (fw_ver.major != 0 || fw_ver.minor != 0 || fw_ver.patch != 0 || fw_ver.build != 0) {
          version = boost::str(boost::format("%u.%u.%u.%u")
            % fw_ver.major % fw_ver.minor % fw_ver.patch % fw_ver.build);
        }
        pt_dev.put("firmware_version", version);
      }
      catch(...) {
        // The npu firmware wasn't added
      }
      try {
        const auto cert_fw_ver = xrt_core::device_query<xq::cert_firmware_version>(device);
        std::string version = "N/A";
        if (cert_fw_ver.major != 0 || cert_fw_ver.minor != 0 || cert_fw_ver.hotfix != 0 || cert_fw_ver.build != 0) {
          version = boost::str(boost::format("%u.%u.%u.%u")
            % cert_fw_ver.major % cert_fw_ver.minor % cert_fw_ver.hotfix % cert_fw_ver.build);
        }
        pt_dev.put("cert_firmware_version", version);
      }
      catch(...) {
        // The CERT firmware wasn't added
      }
      try {
        const auto aie_tiles = xrt_core::device_query<xq::aie_tiles_stats>(device);
        std::string topology = boost::str(boost::format("%ux%u") % aie_tiles.rows % aie_tiles.cols);
        pt_dev.put("aie_topology", topology);
      }
      catch (...) {
        // AIE topology wasn't added
      }

      try {
        const auto hardware_type = XBUtilities::get_hardware_type(device.get());
        const auto aie_arch = xrt_core::smi::smi_hardware_config::get_aie_architecture_version(hardware_type);
        pt_dev.put("aie_architecture_version", aie_arch.value_or("N/A"));
      }
      catch (...) {
        // AIE architecture version wasn't added
      }

      try {
        auto instance = xrt_core::device_query<xrt_core::query::instance>(device);
        std::string pf = device->is_userpf() ? "user" : "mgmt";
        pt_dev.put("instance", boost::str(boost::format("%s(inst=%d)") % pf % instance));
      }
      catch(const xrt_core::query::exception&) {
          // The instance wasn't added
      }

    }
    pt_dev.put("is_ready", xrt_core::device_query_default<xrt_core::query::is_ready>(device, true));

    pt.push_back(std::make_pair("", pt_dev));
  }

  return pt;
}

void
XBUtilities::resolve_device(bool is_user_domain,
                            const boost::program_options::variables_map& vm,
                            std::string& device_bdf)
{
  const auto& device_var = vm["device"];
  if (device_var.defaulted()) {
    if (boost::iequals(device_bdf, "default")) {
      boost::property_tree::ptree available_devices = get_available_bdfs(is_user_domain);
      if (available_devices.empty())
        throw std::runtime_error("No devices found.");
      const auto kd = available_devices.begin();
      device_bdf = kd->second.get<std::string>("bdf");
    }
  }
  else if (device_bdf.empty() || boost::iequals(device_bdf, "default")) {
    std::cerr << "\nERROR: Option --device (-d) requires a BDF.\n";
    std::cerr << str_available_devs(is_user_domain) << std::endl;
    throw xrt_core::error(std::errc::operation_canceled);
  }
}

std::vector<std::shared_ptr<SubCmd>>
XBUtilities::filter_subcmds(bool is_user_domain,
                            const std::string& device_bdf,
                            const std::vector<std::shared_ptr<SubCmd>>& all_subcmds)
{
  if (!is_user_domain || device_bdf.empty())
    return {};

  try {
    auto device = get_device(boost::algorithm::to_lower_copy(device_bdf), is_user_domain);
    const auto rows = xrt_core::device_query<xrt_core::query::xrt_smi_lists>(
      device, xrt_core::query::xrt_smi_lists::type::subcommands);

    std::vector<std::shared_ptr<SubCmd>> out;
    for (const auto& cmd : all_subcmds) {
      const std::string& name = cmd->getName();
      for (const auto& row : rows) {
        const std::string& n = std::get<0>(row);
        if (n.empty() || n != name)
          continue;
        // Subcommands typed "advanced" are omitted unless --advanced was passed.
        if (std::get<2>(row) == "advanced" && !getAdvance())
          break;
        out.emplace_back(cmd);
        break;
      }
    }
    return out;
  }
  catch (const std::exception&) {
    return {};
  }
}

std::string
XBUtilities::str_available_devs(bool _inUserDomain)
{
  //gather available devices for user to pick from
  std::stringstream available_devs;
  available_devs << "\n Available devices:\n";
  boost::property_tree::ptree available_devices = XBUtilities::get_available_bdfs(_inUserDomain);
  for (auto& kd : available_devices) {
    boost::property_tree::ptree& dev = kd.second;
    if (boost::iequals(dev.get<std::string>("device_class"), xrt_core::query::device_class::enum_to_str(xrt_core::query::device_class::type::alveo)) ||
        boost::iequals(dev.get<std::string>("device_class"), xrt_core::query::device_class::enum_to_str(xrt_core::query::device_class::type::edge)))
      available_devs << boost::format("  [%s] : %s\n") % dev.get<std::string>("bdf") % dev.get<std::string>("vbnv");
    if (boost::iequals(dev.get<std::string>("device_class"), xrt_core::query::device_class::enum_to_str(xrt_core::query::device_class::type::ryzen)))
      available_devs << boost::format("  [%s] : %s\n") % dev.get<std::string>("bdf") % dev.get<std::string>("name");
  }
  return available_devs.str();
}

/*
 * Parse the bdf passed in by the user to an index
 * DDDD:BB:DD.F where domain and function are optional
 */
static uint16_t
bdf2index(const std::string& bdfstr, bool _inUserDomain)
{
  if (!std::regex_match(bdfstr,std::regex("[A-Za-z0-9:.]+")))
    throw std::runtime_error("Invalid BDF format. Please specify valid BDF" + XBUtilities::str_available_devs(_inUserDomain));

  std::vector<std::string> tokens;
  boost::split(tokens, bdfstr, boost::is_any_of(":"));
  int radix = 16;
  uint16_t domain = 0;
  uint16_t bus = 0;
  uint16_t dev = 0;
  uint16_t func = std::numeric_limits<uint16_t>::max();

  // check if we have 2-3 tokens: domain, bus, device.function
  // domain is optional
  if (tokens.size() <= 1 || tokens.size() > 3)
    throw std::runtime_error(boost::str(boost::format("Invalid BDF '%s'. Please spcify the BDF using 'DDDD:BB:DD.F' format") % bdfstr) + XBUtilities::str_available_devs(_inUserDomain));

  std::reverse(std::begin(tokens), std::end(tokens));

try {
    //check if func was specified. func is optional
    auto pos_of_func = tokens[0].find('.');
    if (pos_of_func != std::string::npos) {
      dev = static_cast<uint16_t>(std::stoi(std::string(tokens[0].substr(0, pos_of_func)), nullptr, radix));
      func = static_cast<uint16_t>(std::stoi(std::string(tokens[0].substr(pos_of_func+1)), nullptr, radix));
    }
    else
      dev = static_cast<uint16_t>(std::stoi(std::string(tokens[0]), nullptr, radix));

    bus = static_cast<uint16_t>(std::stoi(std::string(tokens[1]), nullptr, radix));

    // domain is not mandatory if it is "0000"
    if(tokens.size() > 2)
      domain = static_cast<uint16_t>(std::stoi(std::string(tokens[2]), nullptr, radix));
  } catch (const std::invalid_argument&) {
    throw std::runtime_error(boost::str(boost::format("Invalid BDF '%s'") % bdfstr) + XBUtilities::str_available_devs(_inUserDomain));
  }

  // Iterate through the available devices to find a BDF match
  // This must not open any devices! Doing do would slow down the software
  // quite a bit and cause other undesirable side affects
  const auto device_count = XBUtilities::get_enumerated_device_count(_inUserDomain);
  for (xrt_core::device::id_type i = 0; i < device_count; ++i) {
    const auto mapped = map_device_index(i, _inUserDomain);
    const bool is_user = mapped.first;
    const xrt_core::device::id_type domain_index = mapped.second;

    auto bdf = xrt_core::get_bdf_info(domain_index, is_user);
    //if the user specifies func, compare
    //otherwise safely ignore
    auto cmp_func = [bdf](uint16_t func)
    {
      if (func != std::numeric_limits<uint16_t>::max())
        return func == std::get<3>(bdf);
      return true;
    };

    if (domain == std::get<0>(bdf) && bus == std::get<1>(bdf) && dev == std::get<2>(bdf) && cmp_func(func))
      return static_cast<uint16_t>(i);
  }

  throw std::runtime_error(boost::str(boost::format("Specified device BDF '%s' not found") % bdfstr) + XBUtilities::str_available_devs(_inUserDomain));
}

static std::shared_ptr<xrt_core::device>
get_device_internal(xrt_core::device::id_type index, bool in_user_domain)
{
  static std::mutex mutex;
  std::lock_guard guard(mutex);

  const auto mapped = map_device_index(index, in_user_domain);
  const bool is_user = mapped.first;
  const xrt_core::device::id_type domain_index = mapped.second;

  if (is_user) {
    static std::vector<std::shared_ptr<xrt_core::device>> user_devices(xrt_core::get_total_devices(true).first, nullptr);
  
    if (user_devices.size() <= domain_index )
      throw std::runtime_error("no device present with index " + std::to_string(index));
    
    if (!user_devices[domain_index])
      user_devices[domain_index] = xrt_core::get_userpf_device(domain_index);

    return user_devices[domain_index];
  }

  static std::vector<std::shared_ptr<xrt_core::device>> mgmt_devices(xrt_core::get_total_devices(false).first, nullptr);
  
  if (mgmt_devices.size() <= domain_index )
    throw std::runtime_error("no device present with index " + std::to_string(index));

  if (!mgmt_devices[domain_index])
    mgmt_devices[domain_index] = xrt_core::get_mgmtpf_device(domain_index);

  return mgmt_devices[domain_index];
}

/*
 * Map the string passed in by the user to a valid index
 * Supports pcie and edge devices
 */
static uint16_t
str2index(const std::string& str, bool _inUserDomain)
{
  //throw an error if no devices are present
  uint64_t devices = XBUtilities::get_enumerated_device_count(_inUserDomain);
  if (devices == 0)
    throw std::runtime_error("No devices found");
  try {
    int idx(boost::lexical_cast<int>(str));
    auto device = get_device_internal(idx, _inUserDomain);

    auto bdf = xrt_core::device_query<xrt_core::query::pcie_bdf>(device);
    if (std::get<0>(bdf) == 0 && std::get<1>(bdf) == 0 && std::get<2>(bdf) == 0)
      return std::get<3>(bdf);
  } catch (...) {
    /* not an edge device so safe to ignore this error */
  }
  return bdf2index(str, _inUserDomain);
}

void
XBUtilities::xrt_version_cmp(bool isUserDomain)
{
  boost::property_tree::ptree pt_xrt;
  xrt_core::sysinfo::get_xrt_info(pt_xrt);
  const boost::property_tree::ptree empty_ptree;

  std::string xrt_version = pt_xrt.get<std::string>("version", "<unknown>");
  const boost::property_tree::ptree& available_drivers = pt_xrt.get_child("drivers", empty_ptree);
  const std::string expected_drv_name = isUserDomain ? "xocl" : "xclmgmt";
  for(const auto& drv : available_drivers) {
    const boost::property_tree::ptree& driver = drv.second;
    const std::string drv_name = driver.get<std::string>("name", "<unknown>");
    const std::string drv_version = driver.get<std::string>("version", "<unknown>");
    if (drv_name.compare(expected_drv_name) == 0 && drv_version.compare("unknown") != 0 && xrt_version.compare(drv_version) != 0) {
      const auto & warnMsg = boost::str(boost::format("WARNING: Unexpected %s version (%s) was found. Expected %s, to match XRT tools.") % expected_drv_name % drv_version % xrt_version);
      std::cout << warnMsg << std::endl;
    }
  }
}

void
XBUtilities::collect_devices( const std::set<std::string> &_deviceBDFs,
                              bool _inUserDomain,
                              xrt_core::device_collection &_deviceCollection)
{
  // -- If the collection is empty then do nothing
  if (_deviceBDFs.empty())
    return;

  // -- Collect all of devices if the "all" option is used...anywhere in the collection
  if (_deviceBDFs.find("_all_") != _deviceBDFs.end()) {
    xrt_core::device::id_type total = 0;
    try {
      // If there are no devices in the server a runtime exception is thrown in  mgmt.cpp probe()
      total = XBUtilities::get_enumerated_device_count(_inUserDomain);
    } catch (...) {
      /* Do nothing */
    }

    // No devices found
    if (total == 0)
      return;

    // Now collect the devices and add them to the collection
    for(xrt_core::device::id_type index = 0; index < total; ++index) {
      try {
        _deviceCollection.push_back(get_device_internal(index, _inUserDomain));
      } catch (const std::runtime_error& e) {
        throw std::runtime_error(e.what());
      }

    }

    return;
  }

  // -- Collect the devices by name
  for (const auto & deviceBDF : _deviceBDFs) {
    auto index = str2index(deviceBDF, _inUserDomain);         // Can throw
    _deviceCollection.push_back(get_device_internal(index, _inUserDomain));
  }
}

  static void 
  check_versal_boot(const std::shared_ptr<xrt_core::device> &device)
  {
    std::vector<std::string> warnings;

    try {
      const auto is_default = xrt_core::vmr::get_vmr_status(device.get(), xrt_core::vmr::vmr_status_type::has_fpt);
      if (!is_default)
        warnings.push_back("Versal Platform is NOT migrated");
    } catch (const xrt_core::error& e) {
      warnings.push_back(e.what());
    }

    try {
      const auto is_default = xrt_core::vmr::get_vmr_status(device.get(), xrt_core::vmr::vmr_status_type::boot_on_default);
      if (!is_default)
        warnings.push_back("Versal Platform is NOT in default boot");
    } catch (const xrt_core::error& e) {
      warnings.push_back(e.what());
    }

    try {
      const std::string unavail = "N/A";
      const std::string zeroes = "0.0.0";
      auto cur_ver = xrt_core::device_query_default<xrt_core::query::hwmon_sdm_active_msp_ver>(device, unavail);
      auto exp_ver = xrt_core::device_query_default<xrt_core::query::hwmon_sdm_target_msp_ver>(device, unavail);
      cur_ver = (boost::equals(cur_ver, zeroes)) ? unavail : cur_ver;
      exp_ver = (boost::equals(exp_ver, zeroes)) ? unavail : exp_ver;
      if ((boost::equals(cur_ver, unavail) || boost::equals(exp_ver, unavail)) && !boost::equals(cur_ver, exp_ver))
        warnings.push_back("SC version data missing. Upgrade your shell");
      else if (!boost::equals(cur_ver, exp_ver))
        warnings.push_back(boost::str(boost::format("Invalid SC version. Expected: %s Current: %s") % exp_ver % cur_ver));
    } catch (const xrt_core::error& e) {
      warnings.push_back(e.what());
    }

    if (warnings.empty())
      return;

    const std::string star_line = "***********************************************************";

    std::cout << star_line << "\n";
    std::cout << "*        WARNING          WARNING          WARNING        *\n";

    // Print all warnings
    for (const auto& warning : warnings) {
      // Subtract the:
      // 1. Side stars
      // 2. Single space next to the side star
      const size_t available_space = star_line.size() - 2 - 2;
      // Account for strings who are larger than the star line
      size_t warning_index = 0;
      while (warning_index < warning.size()) {
        // Extract the largest possible string from the warning
        const auto warning_msg = warning.substr(warning_index, available_space);
        // Update the index so the next substring is valid
        warning_index += warning_msg.size();
        const auto side_spaces = available_space - warning_msg.size();
        // The left side should be larger than the right if there is an imbalance
        const size_t left_spaces = (side_spaces % 2 == 0) ? side_spaces / 2 : (side_spaces / 2) + 1;
        const size_t right_spaces = side_spaces / 2;
        std::cout << "* " << std::string(left_spaces, ' ') << warning_msg << std::string(right_spaces, ' ') << " *\n";
      }
    }

    std::cout << star_line << "\n";
  }

  std::shared_ptr<xrt_core::device>
  XBUtilities::get_device( const std::string &deviceBDF, bool in_user_domain)
  {
    // -- If the deviceBDF is empty then do nothing
    if (deviceBDF.empty())
      throw std::runtime_error("Please specify a device using --device option" + XBUtilities::str_available_devs(in_user_domain));

    // -- Collect the devices by name
    auto index = str2index(deviceBDF, in_user_domain);    // Can throw
    std::shared_ptr<xrt_core::device> device;
    device = get_device_internal(index, in_user_domain);

    if (xrt_core::device_query_default<xq::is_versal>(device, false))
      check_versal_boot(device);

    return device;
  }

static std::string
deviceMapping(const xrt_core::query::device_class::type type)
{
  switch (type) {
  case xrt_core::query::device_class::type::alveo:
    return "alveo";
  case xrt_core::query::device_class::type::ryzen:
    return "aie";
  case xrt_core::query::device_class::type::edge:
    return "edge";
  }

  return "";
}

std::string
XBUtilities::get_device_class(const std::string &deviceBDF, bool in_user_domain)
{
  if (deviceBDF.empty()) 
    return "";

  std::shared_ptr<xrt_core::device> device = get_device(boost::algorithm::to_lower_copy(deviceBDF), in_user_domain);
  auto device_class = xrt_core::device_query_default<xrt_core::query::device_class>(device, xrt_core::query::device_class::type::alveo);
  return deviceMapping(device_class);
}

void
XBUtilities::can_proceed_or_throw(const std::string& info, const std::string& error)
{
  std::cout << info << "\n";
  if (!XBUtilities::can_proceed(getForce()))
    throw xrt_core::system_error(ECANCELED, error);
}

void
XBUtilities::print_exception(const std::system_error& e)
{
  try {
    // Remove the type of error from the message.
    const std::string msg = std::regex_replace(e.what(), std::regex(std::string(": ") + e.code().message()), "");

    if ((!msg.empty()) && (!boost::icontains(msg, "operation canceled")))
      std::cerr << boost::format("ERROR: %s\n") % msg;
  }
  catch (const std::exception&)
  {
    // exception can occur while formatting message, print normal message
    std::cerr << e.what() << std::endl;
  }
}

std::vector<char>
XBUtilities::get_axlf_section(const std::string& filename, axlf_section_kind kind)
{
  std::ifstream in(filename, std::ios::binary);
  if (!in.is_open())
    throw std::runtime_error(boost::str(boost::format("Can't open %s") % filename));

  // Read axlf from dsabin file to find out number of sections in total.
  axlf a;
  size_t sz = sizeof (axlf);
  in.read(reinterpret_cast<char *>(&a), sz);
  if (!in.good())
    throw std::runtime_error(boost::str(boost::format("Can't read axlf from %s") % filename));

  // Reread axlf from dsabin file, including all sections headers.
  // Sanity check for number of sections coming from user input file.
  // Reject zero explicitly: (m_numSections - 1) would wrap uint32_t to ~4B (SWSPLAT-30722).
  if (a.m_header.m_numSections == 0 || a.m_header.m_numSections > 10000) // NOLINT
    throw std::runtime_error("Incorrect file passed in");

  sz = sizeof (axlf) + sizeof (axlf_section_header) * (a.m_header.m_numSections - 1);

  std::vector<char> top(sz);
  in.seekg(0);
  in.read(top.data(), sz);
  if (!in.good())
    throw std::runtime_error(boost::str(boost::format("Can't read axlf and section headers from %s") % filename));

  const axlf *ap = reinterpret_cast<const axlf *>(top.data());
  auto section = ::xclbin::get_axlf_section(ap, kind);
  if (!section)
    throw std::runtime_error("Section not found");

  // Validate section bounds against the header-declared totalsize to guard
  // against a crafted file pointing m_sectionOffset past the file (SWSPLAT-30722).
  const uint64_t totalsize = a.m_header.m_length;
  if (section->m_sectionOffset > totalsize ||
      section->m_sectionSize  > totalsize - section->m_sectionOffset)
    throw std::runtime_error(boost::str(
      boost::format("File (%5%): section (%1%) offset/size (%2%/%3%) exceeds file totalsize (%4%)")
      % kind % section->m_sectionOffset % section->m_sectionSize % totalsize % filename));

  std::vector<char> buf(section->m_sectionSize);
  in.seekg(section->m_sectionOffset);
  in.read(buf.data(), section->m_sectionSize);

  return buf;
}

std::vector<std::string>
XBUtilities::get_uuids(const void *dtbuf, size_t buf_size)
{
  std::vector<std::string> uuids;
  if (!dtbuf || buf_size < sizeof(fdt_header))
    return uuids;

  const auto* buf_begin = static_cast<const char*>(dtbuf);
  const char* buf_end   = buf_begin + buf_size;

  const auto* bph  = static_cast<const struct fdt_header*>(dtbuf);
  uint32_t version = be32toh(bph->version);
  uint32_t off_dt  = be32toh(bph->off_dt_struct);
  uint32_t off_str = be32toh(bph->off_dt_strings);

  // Validate offsets before forming any pointer (SWSPLAT-30722).
  if (off_dt  >= buf_size || off_str >= buf_size)
    throw std::runtime_error("FDT: off_dt_struct or off_dt_strings exceeds buffer");

  const char *p_struct  = buf_begin + off_dt;
  const char *p_strings = buf_begin + off_str;
  const char *p = p_struct;

  // Helper: ensure [ptr, ptr+n) lies within the buffer.
  auto in_bounds = [&](const char* ptr, size_t n = 0) {
    return ptr >= buf_begin && ptr <= buf_end && (buf_end - ptr) >= static_cast<ptrdiff_t>(n);
  };

  while (true) {
    if (!in_bounds(p, sizeof(uint32_t)))
      break;
    
    uint32_t tag = be32toh(GET_CELL(p));
    if (tag == FDT_END)
      break;

    if (tag == FDT_BEGIN_NODE) {
      if (!in_bounds(p))
        break;
      
      const char* s = p;
      // strnlen to avoid running off the buffer
      auto max_len = static_cast<size_t>(buf_end - p);
      size_t slen = strnlen(s, max_len);
      if (slen == max_len)
        break; // no null terminator within buffer
      
      p = PALIGN(p + slen + 1, 4);
      continue;
    }
    if (tag != FDT_PROP)
      continue;

    if (!in_bounds(p, 2 * sizeof(uint32_t)))
      break;
    
    int sz = static_cast<int>(be32toh(GET_CELL(p)));
    uint32_t name_off = be32toh(GET_CELL(p));

    if (version < 16 && sz >= 8)
      p = PALIGN(p, 8);

    // Validate the property name pointer
    if (!in_bounds(p_strings + name_off))
      break;
    
    size_t str_max = static_cast<size_t>(buf_end - (p_strings + name_off));
    const char* s = p_strings + name_off;

    // Validate the property value pointer
    if (sz < 0 || !in_bounds(p, static_cast<size_t>(sz)))
      break;

    if (strnlen(s, str_max) < str_max) {
      if (strcmp(s, "logic_uuid") == 0)
        uuids.insert(uuids.begin(), std::string(p, strnlen(p, static_cast<size_t>(buf_end - p))));
      else if (strcmp(s, "interface_uuid") == 0)
        uuids.emplace_back(p, strnlen(p, static_cast<size_t>(buf_end - p)));
    }

    p = PALIGN(p + sz, 4);
  }
  return uuids;
}

static const std::map<std::string, xrt_core::query::reset_type> reset_map = {
    { "hot", xrt_core::query::reset_type(xrt_core::query::reset_key::hot, "HOT Reset", "", "mgmt_reset", "Please make sure xocl driver is unloaded.", "1") },
    { "kernel", xrt_core::query::reset_type(xrt_core::query::reset_key::kernel, "KERNEL Reset", "", "mgmt_reset", "Please make sure no application is currently running.", "2") },
    { "ert", xrt_core::query::reset_type(xrt_core::query::reset_key::ert, "ERT Reset", "", "mgmt_reset", "", "3") },
    { "ecc", xrt_core::query::reset_type(xrt_core::query::reset_key::ecc, "ECC Reset", "", "ecc_reset", "", "4") },
    { "soft-kernel", xrt_core::query::reset_type(xrt_core::query::reset_key::soft_kernel, "SOFT KERNEL Reset", "", "mgmt_reset", "", "5") },
    { "aie", xrt_core::query::reset_type(xrt_core::query::reset_key::aie, "AIE Reset", "", "mgmt_reset", "", "6") },
    { "user", xrt_core::query::reset_type(xrt_core::query::reset_key::user, "HOT Reset", "", "", "", "") },
    { "flr", xrt_core::query::reset_type(xrt_core::query::reset_key::flr, "FLR Reset", "", "", "", "") },
  };

xrt_core::query::reset_type
XBUtilities::str_to_reset_obj(const std::string& str)
{
  auto it = reset_map.find(str);
  if (it != reset_map.end())
    return it->second;
  throw xrt_core::error(str + " is invalid. Please specify a valid reset type");
}

std::string
XBUtilities::string_to_UUID(std::string str)
{
  //make sure that a UUID is passed in
  assert(str.length() == 32);
  std::string uuid = "";
  //positions to insert hyphens
  //before: 00000000000000000000000000000000
  std::vector<int> pos = {8, 4, 4, 4};
  //before: 00000000-0000-0000-0000-000000000000

  for(auto const p : pos) {
    std::string token = str.substr(0, p);
    boost::to_upper(token);
    uuid.append(token + "-");
    str.erase(0, p);
  }
  boost::to_upper(str);
  uuid.append(str);

  return uuid;
}

static const std::map<uint64_t, std::string> oemid_map = {
  {0x10da, "Xilinx"},
  {0x02a2, "Dell"},
  {0x12a1, "IBM"},
  {0xb85c, "HP"},
  {0x2a7c, "Super Micro"},
  {0x4a66, "Lenovo"},
  {0xbd80, "Inspur"},
  {0x12eb, "Amazon"},
  {0x2b79, "Google"}
};

std::string
XBUtilities::parse_oem_id(const std::string& oemid)
{
  uint64_t oem_id_val = 0;
  std::stringstream ss;

  try {
    oem_id_val = std::stoul(oemid, nullptr, 16);
  } catch (const std::exception&) {
    //failed to parse oemid to hex value, ignore erros and print original value
  }

  auto oemstr = oemid_map.find(oem_id_val);
  return oemstr != oemid_map.end() ? oemstr->second : "N/A";
}

static const std::map<std::string, std::string> clock_map = {
  {"DATA_CLK", "Data"},
  {"KERNEL_CLK", "Kernel"},
  {"SYSTEM_CLK", "System"},
};

std::string
XBUtilities::parse_clock_id(const std::string& id)
{
  auto clock_str = clock_map.find(id);
  if (clock_str != clock_map.end())
    return clock_str->second;

  throw xrt_core::error(std::errc::invalid_argument);
}

uint64_t
XBUtilities::string_to_base_units(std::string str, const unit& conversion_unit)
{
  boost::algorithm::trim(str);

  if(str.empty())
    throw xrt_core::error(std::errc::invalid_argument);

  int factor;
  switch(conversion_unit) {
    case unit::bytes :
      factor = 1024;
      break;
    case unit::Hertz :
      factor = 1000;
      break;
    default :
      throw xrt_core::error(std::errc::invalid_argument);
  }

  std::string units = "B";
  if(std::isalpha(str.back())) {
    units = str.back();
    str.pop_back();
  }

  uint64_t unit_value = 0;
  boost::to_upper(units);
  if(units.compare("B") == 0)
    unit_value = 1;
  else if(units.compare("K") == 0)
    unit_value = factor;
  else if(units.compare("M") == 0)
    unit_value = factor * factor;
  else if(units.compare("G") == 0)
    unit_value = factor * factor * factor;
  else
    throw xrt_core::error(std::errc::invalid_argument);

  boost::algorithm::trim(str);
  uint64_t size = 0;
  try {
    size = std::stoll(str);
  }
  catch (const std::exception&) {
    //out of range, invalid argument ex
    throw xrt_core::error(std::errc::invalid_argument);
  }

  if (unit_value > 1 && size > std::numeric_limits<uint64_t>::max() / unit_value)
    throw xrt_core::error(std::errc::invalid_argument);
  
  size *= unit_value;
  return size;
}

std::string
XBUtilities::
get_xrt_pretty_version()
{
  std::stringstream ss;
  boost::property_tree::ptree pt_xrt;
  xrt_core::sysinfo::get_xrt_info(pt_xrt);
  const boost::property_tree::ptree available_devices = XBUtilities::get_available_devices(true);
  XBUtilities::fill_xrt_versions(pt_xrt, ss, available_devices);
  return ss.str();
}

void 
XBUtilities::
fill_xrt_versions(const boost::property_tree::ptree& pt_xrt, 
                 std::stringstream& output, 
                 const boost::property_tree::ptree& available_devices)
{
  boost::property_tree::ptree empty_ptree;
  output << boost::format("  %-20s : %s\n") % "Version" % pt_xrt.get<std::string>("version", "N/A");

  auto branch = pt_xrt.get<std::string>("branch", "N/A");
  auto hash = pt_xrt.get<std::string>("hash", "N/A");
  auto build_hash_date = pt_xrt.get<std::string>("build_hash_date", "N/A");
  if (!branch.empty() && !boost::iequals(branch, "N/A"))
    output << boost::format("  %-20s : %s\n") % "Branch" % branch;
  
  if (!hash.empty() && !boost::iequals(hash, "N/A"))
    output << boost::format("  %-20s : %s\n") % "Hash" % hash;
  
  if (!build_hash_date.empty() && !boost::iequals(build_hash_date, "N/A"))
    output << boost::format("  %-20s : %s\n") % "Hash Date" % build_hash_date;

  const boost::property_tree::ptree& available_drivers = pt_xrt.get_child("drivers", empty_ptree);
  std::set<std::string> reported_drivers;
  for(auto& drv : available_drivers) {
    const boost::property_tree::ptree& driver = drv.second;
    auto drv_name = driver.get<std::string>("name", "N/A");
    if (!reported_drivers.insert(drv_name).second)
      continue;

    auto drv_hash = driver.get<std::string>("hash", "N/A");
    auto drv_ver = driver.get<std::string>("version", "N/A");

    // If driver is in-tree then use OS kernel version
    if (drv_ver == "unknown" || drv_ver == "N/A") {
      static auto pt_os = xrt_core::sysinfo::get_os_info();
      drv_ver = pt_os.get<std::string>("release", "N/A");
    }

    std::string drv_label = boost::iequals(drv_name, "N/A") ? drv_name : drv_name.append(" Version");
    if (drv_hash == "unknown" || drv_hash == "N/A")
      output << boost::format("  %-20s : %s\n") % drv_label % drv_ver;
    else
      output << boost::format("  %-20s : %s, %s\n") % drv_label % drv_ver % drv_hash;
  }

  if (available_devices.empty())
    return;

  try {
    const boost::property_tree::ptree& dev = available_devices.begin()->second;
    auto fw_ver = dev.get<std::string>("firmware_version", "N/A");
    auto device_class = dev.get<std::string>("device_class", "");

    if (device_class == xrt_core::query::device_class::enum_to_str(xrt_core::query::device_class::type::ryzen)) {
      if (fw_ver != "N/A")
        output << boost::format("  %-20s : %s\n") % "NPU Firmware Version" % fw_ver;

      auto cert_fw_ver = dev.get<std::string>("cert_firmware_version", "N/A");
      if (cert_fw_ver != "N/A")
        output << boost::format("  %-20s: %s\n") % "CERT Firmware Version" % cert_fw_ver;
    }
    else
      output << boost::format("  %-20s : %s\n") % "Firmware Version" % fw_ver;
  }
  catch (...) {
    //no device available
  }
}

xrt_core::runner::artifacts_repository 
XBUtilities::
extract_artifacts_from_archive(const xrt_core::archive* archive, 
                               const std::vector<std::string>& artifact_names)
{
  xrt_core::runner::artifacts_repository artifacts_repo;
  
  for (const auto& artifact_name : artifact_names) {
    try {
      artifacts_repo.add_data(artifact_name, archive->data(artifact_name));
    } catch (const std::exception& /*e*/) {
      //Ignore files that are not found
    }
  }
  return artifacts_repo;
}

void
XBUtilities::
report_missing_archive(const xrt_core::device* device)
{
  std::string archive_path = xrt_core::device_query<xrt_core::query::archive_path>(device);
  std::string xrt_version = xrt_build_version;
  std::string install_path = get_archive_install_path(xrt_version);
  
  // Extract archive name from archive path (e.g., "amdxdna/bins/xrt_smi_phx.a" -> "xrt_smi_phx.a")
  std::filesystem::path arch_path(archive_path);
  std::string archive_name = arch_path.filename().string();
  
  XBUtilities::error(boost::str(boost::format(
    "Archive not found: %s\n"
    "To install the required archive, run:\n"
    "  smi_install_archive.sh %s %s\n"
    "Or download manually from:\n"
    "  https://github.com/Xilinx/VTD/tree/main/archive\n"
    "And place it in: %s/")
    % archive_path
    % archive_name
    % xrt_version
    % install_path));
}

std::unique_ptr<xrt_core::archive>
XBUtilities::
open_archive(const xrt_core::device* device)
{
  // Archives only applicable to Ryzen devices
  if (xrt_core::device_query<xrt_core::query::device_class>(device) != xrt_core::query::device_class::type::ryzen)
    return nullptr;

  std::unique_ptr<xrt_core::archive> archive;
  
  try {
    std::string archive_path = xrt_core::device_query<xrt_core::query::archive_path>(device);
    std::string full_archive_path = xrt_core::environment::platform_path(archive_path).string();
    archive = std::make_unique<xrt_core::archive>(full_archive_path);
  } catch (const std::exception& e) {
    report_missing_archive(device);
    throw std::runtime_error(e.what());
  }
  return archive;
}

// Helper function to determine if hardware type is STRX or NPU3
bool
XBUtilities::
is_strix_hardware(xrt_core::smi::smi_hardware_config::hardware_type hw_type)
{
  return xrt_core::smi::smi_hardware_config::is_aie2_platform(hw_type);
}

xrt_core::smi::smi_hardware_config::hardware_type
XBUtilities::
get_hardware_type(const xrt_core::device* dev)
{
  if (!dev)
    return xrt_core::smi::smi_hardware_config::hardware_type::unknown;

  xrt_core::smi::smi_hardware_config smi_hrdw;

  try {
    const auto name = xrt_core::device_query_default<xrt_core::query::device_id_str>(dev, std::string{});
    const auto hw = smi_hrdw.get_hardware_type(name);
    if (hw != xrt_core::smi::smi_hardware_config::hardware_type::unknown)
      return hw;
  }
  catch (...) {
  }

  try {
    const auto pcie_id = xrt_core::device_query<xrt_core::query::pcie_id>(dev);
    return smi_hrdw.get_hardware_type(pcie_id);
  }
  catch (...) {
  }

  return xrt_core::smi::smi_hardware_config::hardware_type::unknown;
}

std::string
XBUtilities::
get_archive_install_path(const std::string& xrt_version)
{
  auto home = xrt_core::utils::getenv("HOME");
  if (home.empty())
    throw std::runtime_error("HOME environment variable is not set");
  
  return std::string(home) + "/.local/share/xrt/" + xrt_version + "/amdxdna/bins";
}

void
XBUtilities::
printAdvancedDisclaimer()
{
  std::cout << "-------------------------------------------------------------------------\n";
  std::cout << "                    DISCLAIMER  (xrt-smi --advanced)                     \n";
  std::cout << "You are running a developer command that may change system configuration.\n";
  std::cout << "                Continue only if you understand the risks.               \n";
  std::cout << "-------------------------------------------------------------------------\n";
}
