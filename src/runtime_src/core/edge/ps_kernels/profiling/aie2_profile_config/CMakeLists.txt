# SPDX-License-Identifier: Apache-2.0
# Copyright (C) 2018-2022 Xilinx, Inc. All rights reserved.
# Copyright (C) 2023-2026 Advanced Micro Devices, Inc. All rights reserved.
set(PS_KERNEL_INSTALL_DIR "${XRT_INSTALL_LIB_DIR}/ps_kernels_lib")

include_directories(
  ${XRT_SOURCE_DIR}/runtime_src/core/include
  ${XRT_SOURCE_DIR}/runtime_src/
  ${XRT_SOURCE_DIR}/runtime_src/core/edge/include
  )

add_library(aie2_profile_config SHARED "aie2_profile_config.cpp")

set_target_properties(aie2_profile_config PROPERTIES VERSION ${XRT_VERSION_STRING}
  SOVERSION ${XRT_SOVERSION})

target_compile_definitions(aie2_profile_config PRIVATE
  XAIE_DEBUG
  __PS_ENABLE_AIE__
  XCLHAL_MAJOR_VER=1
  XCLHAL_MINOR_VER=0
  FAL_LINUX="on"
)

# ZYNQ::shim symbols resolve from RTLD_GLOBAL at load time (from
# libxrt_driver_zocl.so on hardware, libxrt_hwemu.so in hw_emu).
# Strip -z,defs so the linker accepts unresolved shim references.
string(REPLACE "-Wl,-z,defs" "" CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS}")

target_link_libraries(aie2_profile_config
    PRIVATE
    xrt_coreutil
    xrt_core
    xilinxopencl
    pthread
    dl
    xaiengine
)

install (TARGETS aie2_profile_config
  EXPORT xrt-targets
  LIBRARY DESTINATION ${PS_KERNEL_INSTALL_DIR}
)
