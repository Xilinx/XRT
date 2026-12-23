# SPDX-License-Identifier: Apache-2.0
# Copyright (C) 2019-2022 Xilinx, Inc. All rights reserved.
# Copyright (C) 2025-2026 Advanced Micro Devices, Inc. All rights reserved.

# In XRT_EDGE builds, xrt_core is built and installed by pcie/linux.  This
# file augments xrt_core with edge-specific objects and builds the zocl plugin
# (libxrt_driver_zocl.so) that registers via the PCIe driver manager at
# dlopen() time.

include_directories(
  ${DRM_INCLUDE_DIRS}
  ${CMAKE_BINARY_DIR} # include gen/version.h
  )

add_subdirectory(plugin/xdp)

if (DEFINED XRT_AIE_BUILD)
  file(GLOB XRT_CORE_EDGE_USER_AIE_FILES
    "aie/*.h"
    "aie/*.cpp"
    "aie/*.c"
    "aie/common_layer/*.h"
    "aie/common_layer/*.cpp"
  )

  set(CMAKE_CXX_FLAGS "-DXAIE_DEBUG ${CMAKE_CXX_FLAGS}")
  add_library(core_edge_user_aie_object OBJECT ${XRT_CORE_EDGE_USER_AIE_FILES})
endif()

set(CMAKE_CXX_FLAGS "-DXCLHAL_MAJOR_VER=2 ${CMAKE_CXX_FLAGS}")
set(CMAKE_CXX_FLAGS "-DXCLHAL_MINOR_VER=1 ${CMAKE_CXX_FLAGS}")

set(AIE_BUILD_DEFINED "$<BOOL:DEFINED XRT_AIE_BUILD>")
set(AIE_TARGET_EXISTS "$<TARGET_EXISTS:core_edge_user_aie_object>")

# -----------------------------------------------------------------------
# xrt_core is built and installed by pcie/linux.  Augment it with
# edge-specific base-class objects (device_edge, system_edge, aie_parser).
# -----------------------------------------------------------------------
target_sources(xrt_core PRIVATE $<TARGET_OBJECTS:core_edge_common_objects>)

# -----------------------------------------------------------------------
# xrt_driver_zocl — loadable plugin; links against xrt_core at runtime.
# Registers drv_zocl with pci::register_driver() via static initializer.
# -----------------------------------------------------------------------
set(XRT_ZOCL_PLUGIN_FILES
  drv_zocl.cpp
  dev_zocl.cpp
  device_zocl_plugin.cpp
  zocl_plugin.cpp
  shim.cpp
  hwctx_object.cpp
  aie_sys_parser.cpp
  dev.cpp
)

add_library(xrt_driver_zocl SHARED ${XRT_ZOCL_PLUGIN_FILES}
  $<TARGET_OBJECTS:core_edgeuser_plugin_xdp_objects>
  $<$<AND:${AIE_BUILD_DEFINED},${AIE_TARGET_EXISTS}>:$<TARGET_OBJECTS:core_edge_user_aie_object>>
  )

set_target_properties(xrt_driver_zocl PROPERTIES VERSION ${XRT_VERSION_STRING}
  SOVERSION ${XRT_SOVERSION})

if (DEFINED XRT_AIE_BUILD)
  target_link_libraries(xrt_driver_zocl
    PRIVATE
    xrt_core
    xrt_coreutil
    pthread
    rt
    dl
    uuid
    xaiengine
    )
else()
  target_link_libraries(xrt_driver_zocl
    PRIVATE
    xrt_core
    xrt_coreutil
    pthread
    rt
    dl
    uuid
    )
endif()

if (DEFINED XRT_LIBDFX)
  cmake_policy(PUSH)
    cmake_policy(SET CMP0079 NEW)
    target_link_libraries(xrt_driver_zocl PRIVATE dfx)
    target_compile_definitions(xrt_driver_zocl PRIVATE XRT_ENABLE_LIBDFX)
  cmake_policy(POP)
endif()

install(TARGETS xrt_driver_zocl
  EXPORT xrt-targets
  LIBRARY DESTINATION ${XRT_INSTALL_LIB_DIR}
)
