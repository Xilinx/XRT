// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2025-2026 Advanced Micro Devices, Inc. All rights

#ifndef DRV_ZOCL_H_
#define DRV_ZOCL_H_

#ifdef __HWEM__
// In hw_emu context, provide the original edge-compatible driver interface.
// system_linux.cpp (glob'd into xrt_hwemu) registers drv_zocl as an edge driver.
#include <memory>
#include <string>
#include <vector>
#include "drv.h"

namespace xrt_core::edge {

class drv_zocl : public drv {
public:
  std::string name() const override { return "zocl"; }
  void scan_devices(std::vector<std::shared_ptr<dev>>& dev_list) override;
  std::shared_ptr<dev> create_edev(const std::string& sysfs="") const override;
};

} // namespace xrt_core::edge

#else  // !__HWEM__

// Real hardware: PCIe-based driver for the xrt_driver_zocl plugin.
#include <memory>
#include <string>
#include <vector>
#include "core/pcie/linux/pcidrv.h"

namespace xrt_core::edge {

class drv_zocl : public xrt_core::pci::drv
{
public:
  std::string name() const override { return "zocl"; }
  bool is_user() const override { return true; }
  std::string dev_node_prefix() const override { return "renderD"; }
  std::string dev_node_dir() const override { return "dri"; }
  std::string sysfs_dev_node_dir() const override { return "drm"; }

  void
  scan_devices(std::vector<std::shared_ptr<xrt_core::pci::dev>>& ready_list,
               std::vector<std::shared_ptr<xrt_core::pci::dev>>& nonready_list) const override;

  std::shared_ptr<xrt_core::pci::dev>
  create_pcidev(const std::string& sysfs) const override;
};

} // namespace xrt_core::edge

#endif  // __HWEM__
#endif  // DRV_ZOCL_H_
