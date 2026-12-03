// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2025-2026 Advanced Micro Devices, Inc. All rights reserved.

#ifndef __HWEM__

#include "drv_zocl.h"
#include "core/pcie/linux/system_linux.h"

namespace {
struct PluginInit {
  PluginInit()
  {
    xrt_core::pci::register_driver(std::make_shared<xrt_core::edge::drv_zocl>());
  }
} plugin_init;
} // namespace

#endif  // !__HWEM__
