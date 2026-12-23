// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2025-2026 Advanced Micro Devices, Inc. All rights reserved.

#ifndef DEVICE_ZOCL_PLUGIN_H_
#define DEVICE_ZOCL_PLUGIN_H_

#include "xrt.h"
#include "core/common/ishim.h"
#include "core/common/shim/buffer_handle.h"
#include "core/common/shim/hwctx_handle.h"
#include "core/common/shim/shared_handle.h"
#include "core/common/shim/graph_handle.h"
#include "core/common/shim/profile_handle.h"
#include "core/common/shim/aie_buffer_handle.h"
#include "core/pcie/common/device_pcie.h"

namespace ZYNQ { class shim; }

namespace xrt_core {

// PCIe-based device class for the zocl plugin.
// Inherits from device_pcie (not device_edge) so it works with the PCIe
// xrt_core singleton.  All query handlers are independent of edge_linux::get_dev().
class device_zocl : public noshim<device_pcie>
{
public:
  device_zocl(handle_type device_handle, id_type device_id);

  void
  read(uint64_t addr, void* buf, uint64_t len) const override;

  void
  write(uint64_t addr, const void* buf, uint64_t len) const override;

  void
  reset(query::reset_type& key) const override;

  void
  reset() const override;

  void
  set_cu_read_range(cuidx_type ip_index, uint32_t start, uint32_t size) override;

  std::unique_ptr<xrt_core::graph_handle>
  open_graph_handle(const xrt::uuid& xclbin_id, const char* name,
                    xrt::graph::access_mode am) override;

  std::unique_ptr<xrt_core::profile_handle>
  open_profile_handle() override;

  std::unique_ptr<xrt_core::aie_buffer_handle>
  open_aie_buffer_handle(const xrt::uuid& xclbin_id, const char* name) override;

  void
  get_device_info(xclDeviceInfo2* info) override;

  std::string
  get_sysfs_path(const std::string& subdev, const std::string& entry) override;

  void
  close_device() override;

  void 
  open_context(const xrt::uuid& xclbin_uuid, unsigned int ip_index, bool shared) override;

  void
  close_context(const xrt::uuid& xclbin_uuid, unsigned int ip_index) override;

  void
  reg_read(uint32_t ipidx, uint32_t offset, uint32_t* data) const override;

  void
  reg_write(uint32_t ipidx, uint32_t offset, uint32_t data) override;

  void
  xread(enum xclAddressSpace addr_space, uint64_t offset, void* buffer, size_t size) const override;

  void
  xwrite(enum xclAddressSpace addr_space, uint64_t offset, const void* buffer, size_t size) override;

  void
  exec_buf(xrt_core::buffer_handle* bo) override;

  int
  exec_wait(int timeout_ms) const override;

  void
  load_axlf(const axlf* buffer) override;

  void
  load_axlf_meta(const axlf* buffer) override;

#ifdef XRT_ENABLE_AIE
  void
  open_aie_context(xrt::aie::access_mode am) override;

  void
  reset_aie() override;

  void
  wait_gmio(const char* gmioName) override;
#endif

  xclInterruptNotifyHandle
  open_ip_interrupt_notify(unsigned int ip_index) override;

  void
  close_ip_interrupt_notify(xclInterruptNotifyHandle handle) override;

  void
  enable_ip_interrupt(xclInterruptNotifyHandle) override;

  void
  disable_ip_interrupt(xclInterruptNotifyHandle) override;

  void
  wait_ip_interrupt(xclInterruptNotifyHandle) override;

  std::cv_status
  wait_ip_interrupt(xclInterruptNotifyHandle, int32_t timeout) override;

  std::unique_ptr<hwctx_handle>
  create_hw_context(const xrt::uuid& xclbin_uuid,
                    const xrt::hw_context::cfg_param_type& cfg_param,
                    xrt::hw_context::access_mode mode) const override;

  void
  register_xclbin(const xrt::xclbin& xclbin) const override;

  std::unique_ptr<buffer_handle>
  alloc_bo(size_t size, uint64_t flags) override;

  std::unique_ptr<buffer_handle>
  alloc_bo(void* userptr, size_t size, uint64_t flags) override;

  std::unique_ptr<buffer_handle>
  import_bo(pid_t pid, shared_handle::export_handle ehdl) override;

private:
  ZYNQ::shim*
  get_shim() const;

  void
  load_axlf_impl(const axlf* buffer, bool meta);

  void
  user_reset(xclResetKind kind) override;

  const query::request&
  lookup_query(query::key_type query_key) const override;
};

} // namespace xrt_core

#endif /* DEVICE_ZOCL_H_ */
