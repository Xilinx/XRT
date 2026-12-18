// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Advanced Micro Devices, Inc. All rights reserved.
#pragma once

#include "core/common/smi/smi.h"

#include <string>

// Command table for edge (zocl) devices. Each call builds its own smi object,
// so the edge table never mixes with the shared smi singleton used by other
// device classes.
namespace xrt_core::smi::edge {

std::string
get_smi_config();

xrt_core::smi::tuple_vector
get_subcommands_list();

xrt_core::smi::tuple_vector
get_list(const std::string& subcommand, const std::string& suboption);

xrt_core::smi::tuple_vector
get_option_options(const std::string& subcommand);

} // namespace xrt_core::smi::edge
