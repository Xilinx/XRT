// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2025-2026 Advanced Micro Devices, Inc. All rights

#ifndef DEV_ZOCL_H_
#define DEV_ZOCL_H_

#ifdef __HWEM__
// In hw_emu context, provide the original edge-compatible interface so that
// device_linux.cpp / system_linux.cpp (which are glob'd into xrt_hwemu) can
// compile.  The PCIe plugin path is inactive in hw_emu.
#include <memory>
#include <string>
#include "dev.h"

namespace xrt_core::edge {

class dev_zocl : public dev, public std::enable_shared_from_this<dev_zocl> {
public:
  explicit dev_zocl(const std::string& root);
  ~dev_zocl() override;
  dev_zocl(const dev_zocl&) = delete;
  dev_zocl& operator=(const dev_zocl&) = delete;

  device::handle_type
  create_shim(device::id_type id) const override;

  std::shared_ptr<xrt_core::device>
  create_device(device::handle_type handle, device::id_type id) const override;
};

} // namespace xrt_core::edge

#else  // !__HWEM__

// Real hardware: PCIe-based interface.
// This is the class used by the xrt_driver_zocl plugin.
#include <cstdint>
#include <memory>
#include <string>
#include "core/pcie/linux/pcidev.h"

namespace xrt_core::edge {

class dev_zocl : public xrt_core::pci::dev,
                 public std::enable_shared_from_this<dev_zocl> {
public:
  dev_zocl(std::shared_ptr<const xrt_core::pci::drv> drv,
           const std::string& sysfs);
  ~dev_zocl() override;
  dev_zocl(const dev_zocl&) = delete;
  dev_zocl& operator=(const dev_zocl&) = delete;
  dev_zocl(dev_zocl&&) = delete;
  dev_zocl& operator=(dev_zocl&&) = delete;

  std::string
  get_subdev_path(const std::string& subdev, uint32_t idx) const override;

  std::shared_ptr<xrt_core::device>
  create_device(device::handle_type handle, device::id_type id) const override;

  device::handle_type
  create_shim(device::id_type id) const override;

private:
  std::string m_drm_node;   // /dev/dri/renderD<N>
};

} // namespace xrt_core::edge

#endif  // __HWEM__
#endif  // DEV_ZOCL_H_
