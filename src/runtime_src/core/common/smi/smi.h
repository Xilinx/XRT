// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2025-2026 Advanced Micro Devices, Inc. All rights reserved.

#pragma once
// Local include files
#include "core/common/config.h"
#include "core/common/query_requests.h"

// 3rd Party Library - Include Files
#include <boost/property_tree/ptree.hpp>

#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

namespace xq = xrt_core::query;

namespace xrt_core {
class device;
}

namespace xrt_core::smi {

using tuple_vector = std::vector<std::tuple<std::string, std::string, std::string>>; 

// This is a basic option structure that contains the name, description, and type of the option.
struct basic_option {
  std::string m_name;
  std::string m_description;
  std::string m_type;
};

class option : public basic_option {
  std::string m_alias;
  std::string m_default_value;
  std::string m_value_type;

  // OptionOption are special type of options that can have further suboptions.
  bool b_is_optionOption;

public:

  option(std::string name, 
         std::string alias, 
         std::string description,
         std::string type, 
         std::string default_value, 
         std::string value_type, 
         bool is_optionOption = false)
      : basic_option{std::move(name), std::move(description), std::move(type)}, 
        m_alias(std::move(alias)), 
        m_default_value(std::move(default_value)), 
        m_value_type(std::move(value_type)),
        b_is_optionOption(is_optionOption) {} 

  virtual 
  ~option() = default; 

  XRT_CORE_COMMON_EXPORT
  virtual 
  boost::property_tree::ptree 
  to_ptree() const;

  // Default implementation throws an error 
  virtual tuple_vector
  get_description_array() const { 
    throw std::runtime_error("Illegal call to get_description_array()");
   } 

  bool 
  get_is_optionOption() const { 
    return b_is_optionOption; 
  }
};

// This class is used to represent an option with a multiline description.
// For example, --run can have multiple test names as its description.
// These subnames are also queried using the generic API get_list
class listable_description_option : public option {
  std::vector<basic_option> m_description_array;
public:
  listable_description_option(std::string name, 
                              std::string alias, 
                              std::string description,
                              std::string type, 
                              std::string default_value, 
                              std::string value_type, 
                              std::vector<basic_option> description_array)
      : option(std::move(name), std::move(alias), std::move(description), 
               std::move(type), std::move(default_value), std::move(value_type)), 
        m_description_array(std::move(description_array)) {}

  XRT_CORE_COMMON_EXPORT
  boost::property_tree::ptree 
  to_ptree() const override;

  XRT_CORE_COMMON_EXPORT
  tuple_vector
  get_description_array() const override; 
};

class subcommand {
  std::string m_name;
  std::string m_description;
  std::string m_type;
  std::map<std::string, std::shared_ptr<option>> m_options;

public:

  const std::map<std::string, std::shared_ptr<option>>&
  get_options() const 
  { return m_options; }

  tuple_vector
  get_option_options() const; 

  boost::property_tree::ptree 
  construct_subcommand_json() const;

  const std::string&
  get_name() const
  { return m_name; }

  const std::string&
  get_description() const
  { return m_description; }

  const std::string&
  get_type() const
  { return m_type; }

  subcommand(std::string name, 
             std::string description, 
             std::string type, 
             std::map<std::string, std::shared_ptr<option>> options)
      : m_name(std::move(name)), 
        m_description(std::move(description)), 
        m_type(std::move(type)), 
        m_options(std::move(options)) {}
};

// This class provides utilities for xrt-smi specific option/subcommand handling.
// Each shim (including smi_default) should create objects of smi class and populate
// them with their custom fields. Currently, shims create singleton instanced of it. 
class smi {
  mutable std::mutex m_mutex;
  std::map<std::string, subcommand> m_subcommands;

public:
  void
  add_subcommand(std::string name, subcommand subcmd)
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_subcommands.emplace(std::move(name), std::move(subcmd));
  }

  XRT_CORE_COMMON_EXPORT
  std::string
  build_json() const;

  XRT_CORE_COMMON_EXPORT
  tuple_vector
  get_list(const std::string& subcommand, const std::string& suboption) const;

  XRT_CORE_COMMON_EXPORT
  tuple_vector
  get_option_options(const std::string& subcommand) const;

  bool
  empty() const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_subcommands.empty();
  }

  XRT_CORE_COMMON_EXPORT
  tuple_vector
  get_subcommands_list() const;

};

// class config_generator
// This class is used to generate configuration objects for xrt-smi.
// It provides methods to create subcommands for validating, examining, and configuring devices.
// Derived classes should implement these methods to provide platform-specific and hardware-specific options.
// It is designed to be extended for different hardware configurations, such as NPU1, NPU2 and NPU3 and
// different platforms like linux, windows, etc.

class config_generator {
public:
  virtual ~config_generator() = default;

  // Creates the "validate" subcommand.
  // This subcommand is used to validate the given device by executing the platform's validate executable.
  // Derived classes must implement this method to define hardware-specific validation logic.
  virtual subcommand 
  create_validate_subcommand() = 0;

  // Creates the "examine" subcommand.
  // This subcommand generates a report of interest in a text or JSON format.
  // Derived classes must implement this method to define hardware-specific examination logic.
  virtual subcommand 
  create_examine_subcommand() = 0;

  // Creates the "configure" subcommand.
  // This subcommand is used for device and host configuration.
  // Derived classes must implement this method to define hardware-specific configuration logic.
  virtual subcommand 
  create_configure_subcommand() = 0;
};

// class smi_hardware_config
// This class is used to determine the hardware type based on the PCIe ID, Rev ID of the device.
// It provides a mapping of known hardware types to their corresponding PCIe IDs.
// This is required since xrt-smi needs to know the hardware type to provide appropriate runnable 
// tests and reports for the combination of plarform and hardware. 
class smi_hardware_config {
public:
  enum class hardware_type {
    phx,
    stxA0,
    stxB0,
    stxB0_virtio,
    stxH,
    krk1,
    npu3_f0, // deprecated
    npu3_f1, // npu3 classic (17f1:10)
    npu3_B01, // npu3 classic SWV (1B0A:00)
    npu3a_pf, // npu3a PF (17f2:10)
    npu3a_vf, // npu3a VF (17f3:10)
    npu3_B02_pf, // npu3a PF SWV (1B0B:00)
    npu3_B03_vf, // npu3a VF SWV (1B0C:00)
    npu7, // npu7 classic (17f1:11)
    npu7_pf,
    npu7_vf,
    npu8, // npu8 classic (17f1:12)
    npu8_pf,
    npu8_vf,
    npu9, // npu9 classic (17f1:13)
    npu9_pf,
    npu9_vf,
    npu10, // npu10 classic (17f1:14)
    npu10_pf,
    npu10_vf,
    npu11, // npu11 classic (17f1:15)
    npu11_pf,
    npu11_vf,
    npu12, // npu12 classic (17f1:16)
    npu12_pf, // npu12 PF (17f2:16)
    npu12_vf, // npu12 VF (17f3:16)
    aie2ps,
    unknown // Unknown hardware type
  };

  // Coarse hardware grouping used for xrt-smi config, AIE arch strings, and test routing.
  enum class hardware_family {
    phoenix, // AIE2 (PHX)
    strix,   // AIE2P (STX, KRK)
    npu3,    // AIE4
    aie2ps,
    unknown
  };

  // NPU3 xrt-smi config variant (classic host, VF, or PF).
  enum class npu3_variant {
    classic,
    vf,
    pf,
  };

  XRT_CORE_COMMON_EXPORT
  smi_hardware_config();

  // Returns the hardware type based on the PCIe ID and Revision ID.
  XRT_CORE_COMMON_EXPORT
  hardware_type
  get_hardware_type(const xq::pcie_id::data&) const;

  // Returns the hardware type based on device / part name string (e.g. "xc2ve3858").
  XRT_CORE_COMMON_EXPORT
  hardware_type
  get_hardware_type(const std::string& devid_str) const;

  // Returns the hardware type for a device, checking device_id_str first, then pcie_id.
  XRT_CORE_COMMON_EXPORT
  hardware_type
  get_hardware_type(const xrt_core::device* dev) const;

  // Maps a specific hardware_type to its family. All per-device case logic lives here.
  XRT_CORE_COMMON_EXPORT
  static hardware_family
  get_family(hardware_type hw);

  XRT_CORE_COMMON_EXPORT
  hardware_family
  get_family(const xq::pcie_id::data& dev) const
  {
    return get_family(get_hardware_type(dev));
  }

  XRT_CORE_COMMON_EXPORT
  hardware_family
  get_family(const std::string& devid_str) const
  {
    return get_family(get_hardware_type(devid_str));
  }

  XRT_CORE_COMMON_EXPORT
  hardware_family
  get_family(const xrt_core::device* dev) const
  {
    return get_family(get_hardware_type(dev));
  }

  // AIE architecture version string for examine JSON; nullopt when unknown.
  XRT_CORE_COMMON_EXPORT
  static std::optional<std::string>
  get_aie_architecture_version(hardware_type hw);

  // True for PHX, STX/KRK, and AIE2PS (AIE2/AIE2P/AIE2PS); false for NPU3 (AIE4).
  XRT_CORE_COMMON_EXPORT
  static bool
  is_aie2_platform(hardware_type hw);

  // NPU3 variant (classic host, VF, or PF) for xrt-smi config generator selection.
  XRT_CORE_COMMON_EXPORT
  static npu3_variant
  get_npu3_variant(hardware_type hw);

  // Validate-runner archive path relative to the platform archive root.
  XRT_CORE_COMMON_EXPORT
  static std::string
  get_validate_archive_path(hardware_type hw);

private:
  std::map<xq::pcie_id::data, hardware_type> hardware_map;
};

// Function to get the singleton instance of type smi
// This is to ensure that the smi instance is created only once
// per xrt-smi execution. 
XRT_CORE_COMMON_EXPORT
smi*
instance();

// Function to get the list of applicable options for a given subcommand and suboption.
// Example : xrt-smi validate --run=[test1, test2, test3]
// This function returns a vector of tuples containing the name, description, and type 
// of each option test1, test2 and test3.
XRT_CORE_COMMON_EXPORT
tuple_vector
get_list(const std::string& subcommand, const std::string& suboption);

// Function to get the options for a given subcommand.
// Example : xrt-smi configure --pmode --device 1 
// This function returns a vector of tuples containing the name, description, and type
// of each option option once example of which is --pmode
XRT_CORE_COMMON_EXPORT
tuple_vector
get_option_options(const std::string& subcommand);

// Top-level xrt-smi subcommand names (and metadata) for the current smi singleton state.
XRT_CORE_COMMON_EXPORT
tuple_vector
get_subcommands_list();

} // namespace xrt_core::smi
