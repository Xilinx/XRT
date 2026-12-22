// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Advanced Micro Devices, Inc. All rights reserved.
#pragma once

#include "core/common/smi/smi.h"

#include <string>

// Command table for edge (zocl) devices. Each call builds its own smi object,
// so the edge table never mixes with the shared smi singleton used by other
// device classes.
namespace xrt_core::smi::edge {

// has_aie: the device has an AI Engine, so the AIE advanced options are listed
std::string
get_smi_config(bool has_aie);

xrt_core::smi::tuple_vector
get_subcommands_list();

xrt_core::smi::tuple_vector
get_list(const std::string& subcommand, const std::string& suboption);

} // namespace xrt_core::smi::edge
