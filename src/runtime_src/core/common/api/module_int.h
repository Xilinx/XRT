// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2023-2026 Advanced Micro Devices, Inc. All rights reserved.
//
// Xilinx Runtime (XRT) Experimental APIs

#ifndef _XRT_COMMON_MODULE_INT_H_
#define _XRT_COMMON_MODULE_INT_H_

// This file defines implementation extensions to the XRT Kernel APIs.
#include "core/common/xclbin_parser.h"
#include "core/include/xrt/xrt_bo.h"
#include "core/include/xrt/experimental/xrt_module.h"
#include "elf_int.h"

#include "ert.h"

#include <string>

namespace xrt_core::module_int {

// create module object that will be used with run object
// The object created holds buffers for instruction/control-pkt
// These buffers are patched and sent to driver/firmware for execution
// If module has multiple control codes, ctrl_code_id is used to
// identify the control code that needs to be run.
// Also pre created ctrlpkt bo with data filled from ELF is passed
// to reduce overhead of bo creation during module object init
XRT_CORE_COMMON_EXPORT
xrt::module
create_module_run(const xrt::elf& elf, const xrt::hw_context& hwctx,
                  uint32_t ctrl_code_id, const xrt::bo& ctrlpkt_bo,
                  std::string kernel_name = {});

// Get the underlying elf handle from module object
XRT_CORE_COMMON_EXPORT
std::shared_ptr<xrt::elf_impl>
get_elf_handle(const xrt::module& module);

// Fill in ERT command payload in ELF flow. The payload is after extra_cu_mask
// and before CU arguments.
XRT_CORE_COMMON_EXPORT
uint32_t*
fill_ert_dpu_data(const xrt::module& module, uint32_t *payload);

// Patch buffer object into control code at given argument
XRT_CORE_COMMON_EXPORT
void
patch(const xrt::module&, const std::string& argnm, size_t index, const xrt::bo& bo);

// Returns patch buffer size of the given module based on buffer type passed
// This API may be useful for developing unit test case at SHIM level
// New ELfs pack multiple control codes info in it, to identify which control code
// to run we use ctrl code id
XRT_CORE_COMMON_EXPORT
XRT_CORE_UNUSED
size_t
get_patch_buf_size(const xrt::module&, aiebu::elf::buf_type type,
                   uint32_t ctrl_code_id = xrt_core::elf_int::no_ctrl_code_id);

// Extract control code buffer and patch it with addresses from all arguments.
// This API may be useful for developing unit test case at SHIM level where
// you do not have access to device related "xrt::" objects, but still want
// to obtain a patched control code buffer for device to run.
// This API expects buffer type that needs to be patched to identify which buffer
// to patch (control code, control pkt, save/restore buffer etc)
// New ELfs pack multiple control codes info in it, to identify which control code
// to run we use ctrl code id (group index)
XRT_CORE_COMMON_EXPORT
XRT_CORE_UNUSED
void
patch(const xrt::module&, uint8_t*, size_t, const std::vector<std::pair<std::string, uint64_t>>*,
      aiebu::elf::buf_type, uint32_t ctrl_code_id = xrt_core::elf_int::no_ctrl_code_id);

// Patch one symbol of a raw control code buffer with the given address.  The
// relocations are those of control code ctrl_code_id in the ELF, and the
// platform's DDR address offset is applied where the relocation needs it.
// Returns false if the ELF has no relocation for the symbol, in which case
// buf is untouched.  This API is for SHIM level tests that build their own
// control code buffers without xrt::run objects.
XRT_CORE_COMMON_EXPORT
XRT_CORE_UNUSED
bool
patch_raw_symbol(const xrt::elf&, uint32_t ctrl_code_id, uint8_t* buf, size_t buf_size,
                 const std::string& symbol, uint64_t addr, aiebu::elf::buf_type);

// Patch scalar into control code at given argument
XRT_CORE_COMMON_EXPORT
void
patch(const xrt::module&, const std::string& argnm, size_t index, const void* value, size_t size);

// Check that all arguments have been patched and sync the buffer
// to device if necessary.  Throw if not all arguments have been
// patched.
XRT_CORE_COMMON_EXPORT
void
sync(const xrt::module&);

// Check if dtrace is enabled
XRT_CORE_COMMON_EXPORT
bool
is_dtrace_enabled(const xrt::module& module);

// Dump dynamic trace buffer
// Buffer is dumped after the kernel run is finished
// Postfix is used to create unique filename for each run
XRT_CORE_COMMON_EXPORT
void
dump_dtrace_buffer(const xrt::module& module, const std::string& postfix);

// Set dtrace control file for this run's module (run-level overrides config).
// Reinitializes dtrace with the given path; empty path means use config.
// json_format selects the output format (true: JSON, false: Python).
// No-op for module types that do not support dtrace.
XRT_CORE_COMMON_EXPORT
void
set_dtrace_control_file(const xrt::module& module, const std::string& path, bool json_format);

// Turn dtrace off for this run's module. Distinct from passing an empty path
// to set_dtrace_control_file, which falls back to the config file path.
XRT_CORE_COMMON_EXPORT
void
clear_dtrace(const xrt::module& module);

// Returns buffer object associated with control scratchpad memory.
// This memory is created using ELF associated with run object.
// Throws if ELF doesn't contain scratchpad memory
XRT_CORE_COMMON_EXPORT
xrt::bo
get_ctrl_scratchpad_bo(const xrt::module& module);

// Get the name of the module
// This is optional and only available for modules created with name
// Returns empty string if the module is default-constructed or not created with name
XRT_CORE_COMMON_EXPORT
std::string
get_name(const xrt::module& module);

} // xrt_core::module_int

#endif
