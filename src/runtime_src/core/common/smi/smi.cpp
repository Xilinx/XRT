// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2025-2026 Advanced Micro Devices, Inc. All rights reserved.

#define XRT_CORE_COMMON_SOURCE

// Local - Include Files
#include "core/common/smi/smi.h"
#include "core/common/device.h"

// 3rd Party Library - Include Files
#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>

#include <stdexcept>
#include <string>
#include <vector>

namespace xrt_core::smi {

using ptree = boost::property_tree::ptree;

ptree 
option::
to_ptree() const 
{
  boost::property_tree::ptree pt;
  pt.put("name", m_name);
  pt.put("description", m_description);
  pt.put("type", m_type);
  pt.put("alias", m_alias);
  pt.put("default_value", m_default_value);
  pt.put("value_type", m_value_type);
  return pt;
}

ptree
listable_description_option::
to_ptree() const 
{
  boost::property_tree::ptree pt = option::to_ptree();
  boost::property_tree::ptree description_array_ptree;
  for (const auto& desc : m_description_array) {
    boost::property_tree::ptree desc_node;
    desc_node.put("name", desc.m_name);
    desc_node.put("description", desc.m_description);
    desc_node.put("type", desc.m_type);
    description_array_ptree.push_back(std::make_pair("", desc_node));
  }
  pt.add_child("description_array", description_array_ptree);
  return pt;
}

tuple_vector
listable_description_option::
get_description_array() const 
{
  tuple_vector desc_array;
  for (const auto& desc : m_description_array) {
    desc_array.emplace_back(std::make_tuple(desc.m_name, desc.m_description, desc.m_type));
  }
  return desc_array;
}

ptree 
subcommand::
construct_subcommand_json() const 
{
  boost::property_tree::ptree pt;
  pt.put("name", m_name);
  pt.put("description", m_description);
  pt.put("type", m_type);

  boost::property_tree::ptree options_ptree;
  for (const auto& opt : m_options) {
    options_ptree.push_back(std::make_pair("", opt.second->to_ptree()));
  }
  pt.add_child("options", options_ptree);
  return pt;
}

tuple_vector
subcommand::
get_option_options() const 
{
  tuple_vector option_options;
  for (const auto& [name, option] : m_options) {
    if (option->get_is_optionOption()) {
      option_options.emplace_back(std::make_tuple(name, option->m_description, option->m_type));
    }
  }
  return option_options;
}

std::string 
smi::
build_json() const 
{
  std::lock_guard<std::mutex> lock(m_mutex);

  ptree config;
  ptree subcommands;

  for (const auto& [name, subcmd] : m_subcommands) {
    subcommands.push_back(std::make_pair("", subcmd.construct_subcommand_json()));
  }

  config.add_child("subcommands", subcommands);

  std::ostringstream oss;
  boost::property_tree::write_json(oss, config, true); 
  return oss.str();
}

tuple_vector
smi::
get_list(const std::string& subcommand, const std::string& suboption) const 
{
  std::lock_guard<std::mutex> lock(m_mutex);

  const auto it = m_subcommands.find(subcommand);
  if (it == m_subcommands.end()) {
    throw std::runtime_error("Subcommand not found: " + subcommand);
  }

  const auto& subcmd = it->second;

  const auto it_suboption = subcmd.get_options().find(suboption);
  if (it_suboption == subcmd.get_options().end()) {
    throw std::runtime_error("Suboption not found: " + suboption);
  }

  const auto& option = it_suboption->second;
  return option->get_description_array();
}

tuple_vector
smi::
get_option_options(const std::string& subcommand) const 
{
  std::lock_guard<std::mutex> lock(m_mutex);

  const auto it = m_subcommands.find(subcommand);
  if (it == m_subcommands.end()) {
    throw std::runtime_error("Subcommand not found: " + subcommand);
  }

  const auto& subcmd = it->second;

  return subcmd.get_option_options();
}

smi*
instance() 
{
  static smi instance;
  return &instance;
}

smi_hardware_config::
smi_hardware_config()
{
  // NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
  // PCI ID map aligned with NPU product table (device_id, revision_id) -> hardware_type.
  hardware_map = {
    // npu1
    {{0x1502, 0x00}, hardware_type::phx},

    // npu2
    {{0x17f0, 0x00}, hardware_type::stxA0},

    // npu4
    {{0x17f0, 0x10}, hardware_type::stxB0},

    {{0x1050, 0x01}, hardware_type::stxB0_virtio},

    // npu5
    {{0x17f0, 0x11}, hardware_type::stxH},

    // npu6
    {{0x17f0, 0x20}, hardware_type::krk1},

    // npu3 classic (17f1:10 / 1B0A:00)
    {{0x17f1, 0x00}, hardware_type::npu3_f0}, // deprecated
    {{0x17f1, 0x10}, hardware_type::npu3_f1},
    {{0x1B0A, 0x00}, hardware_type::npu3_B01},

    // npu3a VF (17f3:10 / 1B0C:00)
    {{0x17f3, 0x10}, hardware_type::npu3a_vf},
    {{0x1B0C, 0x00}, hardware_type::npu3_B03_vf},

    // npu3a PF (17f2:10 / 1B0B:00)
    {{0x17f2, 0x10}, hardware_type::npu3a_pf},
    {{0x1B0B, 0x00}, hardware_type::npu3_B02_pf},

    // npu7
    {{0x17f1, 0x11}, hardware_type::npu7},
    {{0x17f2, 0x11}, hardware_type::npu7_pf},
    {{0x17f3, 0x11}, hardware_type::npu7_vf},

    // npu8
    {{0x17f1, 0x12}, hardware_type::npu8},
    {{0x17f2, 0x12}, hardware_type::npu8_pf},
    {{0x17f3, 0x12}, hardware_type::npu8_vf},

    // npu9
    {{0x17f1, 0x13}, hardware_type::npu9},
    {{0x17f2, 0x13}, hardware_type::npu9_pf},
    {{0x17f3, 0x13}, hardware_type::npu9_vf},

    // npu10
    {{0x17f1, 0x14}, hardware_type::npu10},
    {{0x17f2, 0x14}, hardware_type::npu10_pf},
    {{0x17f3, 0x14}, hardware_type::npu10_vf},

    // npu11
    {{0x17f1, 0x15}, hardware_type::npu11},
    {{0x17f2, 0x15}, hardware_type::npu11_pf},
    {{0x17f3, 0x15}, hardware_type::npu11_vf},

    // npu12
    {{0x17f1, 0x16}, hardware_type::npu12},
    {{0x17f2, 0x16}, hardware_type::npu12_pf},
    {{0x17f3, 0x16}, hardware_type::npu12_vf},

    {{0xb052, 0x01}, hardware_type::aie2ps},
  };
  // NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
}

smi_hardware_config::hardware_type
smi_hardware_config::
get_hardware_type(const xq::pcie_id::data& dev) const
{
  auto it = hardware_map.find(dev);
  return (it != hardware_map.end())
    ? it->second
    : hardware_type::unknown;
}

smi_hardware_config::hardware_type
smi_hardware_config::
get_hardware_type(const std::string& devid_str) const
{
  // Part-name prefix -> hardware_type, matched as a prefix of devid_str
  // (e.g. "xc2ve3858" for T50/npu12 -> aie2ps). Kept local so the exported
  // smi_hardware_config layout stays ABI-stable across the xrt/xdna boundary.
  static const std::map<std::string, hardware_type> name_prefix_map = {
    {"xc2ve", hardware_type::aie2ps}, // VE2 parts (e.g. xc2ve3858 for T50/npu12)
  };
  for (const auto& [prefix, hw] : name_prefix_map) {
    if (devid_str.rfind(prefix, 0) == 0)
      return hw;
  }
  return hardware_type::unknown;
}

smi_hardware_config::hardware_type
smi_hardware_config::
get_hardware_type(const xrt_core::device* dev) const
{
  if (!dev)
    return hardware_type::unknown;

  try {
    const auto name = xrt_core::device_query_default<xq::device_id_str>(dev, std::string{});
    if (!name.empty()) {
      auto hw = get_hardware_type(name);
      if (hw != hardware_type::unknown)
        return hw;
    }
  }
  catch (...) {
  }

  try {
    const auto pcie_id = xrt_core::device_query<xq::pcie_id>(dev);
    return get_hardware_type(pcie_id);
  }
  catch (...) {
  }

  return hardware_type::unknown;
}

smi_hardware_config::hardware_family
smi_hardware_config::
get_family(hardware_type hw)
{
  switch (hw) {
  case hardware_type::phx:
    return hardware_family::phoenix;
  case hardware_type::stxA0:
  case hardware_type::stxB0:
  case hardware_type::stxB0_virtio:
  case hardware_type::stxH:
  case hardware_type::krk1:
    return hardware_family::strix;
  case hardware_type::npu3_f0:
  case hardware_type::npu3_f1:
  case hardware_type::npu3_B01:
  case hardware_type::npu3a_pf:
  case hardware_type::npu3a_vf:
  case hardware_type::npu3_B02_pf:
  case hardware_type::npu3_B03_vf:
  case hardware_type::npu7:
  case hardware_type::npu7_pf:
  case hardware_type::npu7_vf:
  case hardware_type::npu8:
  case hardware_type::npu8_pf:
  case hardware_type::npu8_vf:
  case hardware_type::npu9:
  case hardware_type::npu9_pf:
  case hardware_type::npu9_vf:
  case hardware_type::npu10:
  case hardware_type::npu10_pf:
  case hardware_type::npu10_vf:
  case hardware_type::npu11:
  case hardware_type::npu11_pf:
  case hardware_type::npu11_vf:
  case hardware_type::npu12:
  case hardware_type::npu12_pf:
  case hardware_type::npu12_vf:
    return hardware_family::npu3;
  case hardware_type::aie2ps:
    return hardware_family::aie2ps;
  case hardware_type::unknown:
  default:
    return hardware_family::unknown;
  }
}

std::optional<std::string>
smi_hardware_config::
get_aie_architecture_version(hardware_type hw)
{
  switch (get_family(hw)) {
  case hardware_family::phoenix:
    return "aie2";
  case hardware_family::strix:
    return "aie2p";
  case hardware_family::npu3:
    return "aie4";
  case hardware_family::aie2ps:
    return "aie2ps";
  default:
    return std::nullopt;
  }
}

smi_hardware_config::npu3_variant
smi_hardware_config::
get_npu3_variant(hardware_type hw)
{
  switch (hw) {
  case hardware_type::npu3a_vf:
  case hardware_type::npu3_B03_vf:
  case hardware_type::npu7_vf:
  case hardware_type::npu8_vf:
  case hardware_type::npu9_vf:
  case hardware_type::npu10_vf:
  case hardware_type::npu11_vf:
  case hardware_type::npu12_vf:
    return npu3_variant::vf;
  case hardware_type::npu3a_pf:
  case hardware_type::npu3_B02_pf:
  case hardware_type::npu7_pf:
  case hardware_type::npu8_pf:
  case hardware_type::npu9_pf:
  case hardware_type::npu10_pf:
  case hardware_type::npu11_pf:
  case hardware_type::npu12_pf:
    return npu3_variant::pf;
  default:
    return npu3_variant::classic;
  }
}

bool
smi_hardware_config::
is_aie2_platform(hardware_type hw)
{
  switch (get_family(hw)) {
  case hardware_family::phoenix:
  case hardware_family::strix:
  case hardware_family::aie2ps:
    return true;
  case hardware_family::npu3:
    return false;
  default:
    throw std::runtime_error("Unsupported hardware type");
  }
}

std::string
smi_hardware_config::
get_validate_archive_path(hardware_type hw)
{
  switch (get_family(hw)) {
  case hardware_family::phoenix:
    return "Runner/xrt_smi_phx.a";
  case hardware_family::strix:
    return "Runner/xrt_smi_strx.a";
  case hardware_family::npu3:
    return "Runner/xrt_smi_npu3.a";
  case hardware_family::aie2ps:
    return "Runner/xrt_smi_ve2.a";
  default:
    throw std::runtime_error("Unsupported hardware type");
  }
}

tuple_vector
smi::
get_subcommands_list() const 
{
  std::lock_guard<std::mutex> lock(m_mutex);
  tuple_vector out;
  out.reserve(m_subcommands.size());
  for (const auto& [name, subcmd] : m_subcommands) {
    out.emplace_back(std::make_tuple(name, subcmd.get_description(), subcmd.get_type()));
  }
  return out;
}

tuple_vector
get_list(const std::string& subcommand, const std::string& suboption) 
{
  return instance()->get_list(subcommand, suboption);
}

tuple_vector
get_option_options(const std::string& subcommand) 
{
  return instance()->get_option_options(subcommand);
}

tuple_vector
get_subcommands_list() 
{
  return instance()->get_subcommands_list();
}

} // namespace xrt_core::smi
