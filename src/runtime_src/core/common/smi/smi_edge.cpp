// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Advanced Micro Devices, Inc. All rights reserved.

#include "core/common/smi/smi_edge.h"

#include "core/common/smi/smi.h"

#include <map>
#include <memory>
#include <string>
#include <vector>

namespace xrt_core::smi::edge {

static xrt_core::smi::subcommand
create_examine_subcommand()
{
  std::vector<xrt_core::smi::basic_option> examine_report_desc = {
    {"aie", "AIE metadata in xclbin", "common"},
    {"aiemem", "AIE memory tile information", "common"},
    {"aieshim", "AIE shim tile status", "common"},
    {"debug-ip-status", "Status of Debug IPs present in xclbin loaded on device", "common"},
    {"dynamic-regions", "Information about the xclbin and the compute units", "common"},
    {"error", "Asynchronous Error present on the device", "common"},
    {"host", "Host information", "common"},
    {"memory", "Memory information present on the device", "common"},
    {"platform", "Platforms flashed on the device", "common"}
  };

  std::map<std::string, std::shared_ptr<xrt_core::smi::option>> examine_suboptions;
  examine_suboptions.emplace("device", std::make_shared<xrt_core::smi::option>("device", "d", "The Bus:Device.Function (e.g., 0000:d8:00.0) device of interest", "common", "", "string"));
  examine_suboptions.emplace("format", std::make_shared<xrt_core::smi::option>("format", "f", "Report output format. Valid values are:\n"
                                "\tJSON        - Latest JSON schema\n"
                                "\tJSON-2020.2 - JSON 2020.2 schema (legacy)", "common", "JSON", "string"));
  examine_suboptions.emplace("output", std::make_shared<xrt_core::smi::option>("output", "o", "Direct the output to the given file", "common", "", "string"));
  examine_suboptions.emplace("help", std::make_shared<xrt_core::smi::option>("help", "h", "Help to use this sub-command", "common", "", "none"));
  examine_suboptions.emplace("report", std::make_shared<xrt_core::smi::listable_description_option>("report", "r", "The type of report to be produced. Reports currently available are:\n", "common", "", "array", examine_report_desc));
  examine_suboptions.emplace("element", std::make_shared<xrt_core::smi::option>("element", "e", "Filters individual elements(s) from the report. Format: '/<key>/<key>/...'", "hidden", "", "array"));

  return {"examine", "This command will 'examine' the state of the system/device and will generate a report of interest in a text or JSON format.", "common", std::move(examine_suboptions)};
}

static xrt_core::smi::subcommand
create_advanced_subcommand()
{
  std::map<std::string, std::shared_ptr<xrt_core::smi::option>> advanced_suboptions;
  advanced_suboptions.emplace("device", std::make_shared<xrt_core::smi::option>("device", "d", "The Bus:Device.Function (e.g., 0000:d8:00.0) device of interest", "common", "", "string"));
  advanced_suboptions.emplace("help", std::make_shared<xrt_core::smi::option>("help", "h", "Help to use this sub-command", "common", "", "none"));
#if defined(XRT_ENABLE_AIE)
  // AIE register and clock operations exist only on AIE-enabled edge builds.
  // read-mem/write-mem are not listed: zocl returns ENOSYS for unmanaged pread/pwrite.
  advanced_suboptions.emplace("read-aie-reg", std::make_shared<xrt_core::smi::option>("read-aie-reg", "", "Read given aie register from given row and column", "common", "", "string", true));
  advanced_suboptions.emplace("aie-clock", std::make_shared<xrt_core::smi::option>("aie-clock", "", "AIE clock frequency operations", "common", "", "string", true));
#endif

  return {"advanced", "Low level command operations", "hidden", std::move(advanced_suboptions)};
}

static xrt_core::smi::subcommand
create_program_subcommand()
{
  std::map<std::string, std::shared_ptr<xrt_core::smi::option>> o;
  o.emplace("device", std::make_shared<xrt_core::smi::option>("device", "d", "The Bus:Device.Function (e.g., 0000:d8:00.0) device of interest", "common", "", "string"));
  o.emplace("help", std::make_shared<xrt_core::smi::option>("help", "h", "Help to use this sub-command", "common", "", "none"));
  return {"program", "Download the acceleration program to a given device", "common", std::move(o)};
}

static xrt_core::smi::subcommand
create_reset_subcommand()
{
  std::map<std::string, std::shared_ptr<xrt_core::smi::option>> o;
  o.emplace("device", std::make_shared<xrt_core::smi::option>("device", "d", "The Bus:Device.Function (e.g., 0000:d8:00.0) device of interest", "common", "", "string"));
  o.emplace("type", std::make_shared<xrt_core::smi::option>("type", "t", "The type of reset to perform. Types resets available:\n"
                            "  user         - Hot reset (default)\n", "common", "user", "string"));
  o.emplace("help", std::make_shared<xrt_core::smi::option>("help", "h", "Help to use this sub-command", "common", "", "none"));
  return {"reset", "Resets the given device", "common", std::move(o)};
}

static void
populate_smi_instance(xrt_core::smi::smi* smi_instance)
{
  smi_instance->add_subcommand("examine", create_examine_subcommand());
  smi_instance->add_subcommand("advanced", create_advanced_subcommand());
  smi_instance->add_subcommand("program", create_program_subcommand());
  smi_instance->add_subcommand("reset", create_reset_subcommand());
}

// Build a fresh table on every call; never touches the shared singleton.
static std::unique_ptr<xrt_core::smi::smi>
make_edge_smi()
{
  auto smi_instance = std::make_unique<xrt_core::smi::smi>();
  populate_smi_instance(smi_instance.get());
  return smi_instance;
}

std::string
get_smi_config()
{
  return make_edge_smi()->build_json();
}

xrt_core::smi::tuple_vector
get_subcommands_list()
{
  return make_edge_smi()->get_subcommands_list();
}

xrt_core::smi::tuple_vector
get_list(const std::string& subcommand, const std::string& suboption)
{
  return make_edge_smi()->get_list(subcommand, suboption);
}
} // namespace xrt_core::smi::edge
