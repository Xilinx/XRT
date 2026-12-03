// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2025-2026 Advanced Micro Devices, Inc. All rights

#include "dev_zocl.h"

#ifdef __HWEM__
#include "device_linux.h"
#include "shim.h"

#include <filesystem>

namespace xrt_core::edge {

// edge::dev::sysfs_root is used as sysfs_root + entry.
// Derive the DRM class sysfs path from the render node.
dev_zocl::
dev_zocl(const std::string& render_node)
  : dev("/sys/class/drm/" +
        std::filesystem::path(render_node).filename().string() + "/device/")
{}

dev_zocl::
~dev_zocl() = default;

device::handle_type
dev_zocl::
create_shim(device::id_type id) const
{
  auto handle = new ZYNQ::shim(id,
    std::const_pointer_cast<dev_zocl>(shared_from_this()));
  return static_cast<device::handle_type>(handle);
}

std::shared_ptr<xrt_core::device>
dev_zocl::
create_device(device::handle_type handle, device::id_type id) const
{
  return std::shared_ptr<xrt_core::device_linux>(new xrt_core::device_linux(handle, id, true));
}

} // namespace xrt_core::edge

#else  // !__HWEM__

#include "device_zocl_plugin.h"
#include "drv_zocl.h"
#include "plugin/xdp/aie_status.h"
#include "shim.h"

#include <filesystem>
#include <string>

namespace xrt_core::edge {

namespace fs = std::filesystem;

dev_zocl::
dev_zocl(std::shared_ptr<const xrt_core::pci::drv> drv,
         const std::string& render_node)
  : xrt_core::pci::dev(drv,
      "/sys/class/drm/" + fs::path(render_node).filename().string() + "/device")
{
  // render_node is the DRM device path (e.g. /dev/dri/renderD*).
  // m_sysfs_name is set to the DRM class sysfs path so that pci::dev::sysfs_get
  // routes queries (xclbinid, mem_topology, etc.) to the right kernel files.
  m_drm_node = render_node;
  m_is_ready = true;

  // Synthetic BDF: domain/bus/dev=0, m_func set to list position by scan_devices.
  m_domain = 0;
  m_bus    = 0;
  m_dev    = 0;
  m_func   = 0;
}

dev_zocl::
~dev_zocl()
{
  xdp::aie::sts::end_poll(nullptr);
}

std::string
dev_zocl::
get_subdev_path(const std::string& /*subdev*/, uint32_t /*idx*/) const
{
  return m_drm_node;
}

device::handle_type
dev_zocl::
create_shim(device::id_type id) const
{
  auto handle = new ZYNQ::shim(id,
      std::const_pointer_cast<xrt_core::edge::dev_zocl>(shared_from_this()));
  return static_cast<device::handle_type>(handle);
}

std::shared_ptr<xrt_core::device>
dev_zocl::
create_device(device::handle_type handle, device::id_type id) const
{
  auto outer = std::shared_ptr<xrt_core::device_zocl>(new xrt_core::device_zocl(handle, id));
  // Redirect shim's mCoreDevice to the outer device so AIE/XDP code that
  // reads mCoreDevice directly sees the same object as get_userpf_device().
  static_cast<ZYNQ::shim*>(handle)->set_core_device(outer);
  return outer;
}

} // namespace xrt_core::edge

#endif  // !__HWEM__
