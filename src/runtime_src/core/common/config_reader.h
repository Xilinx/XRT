// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2016-2022 Xilinx, Inc. All rights reserved.
// Copyright (C) 2024-2026 Advanced Micro Devices, Inc. All rights reserved.

#ifndef xrtcore_config_reader_h_
#define xrtcore_config_reader_h_

#include "core/common/config.h"
#include <climits>
#include <iosfwd>
#include <map>
#include <string>

#include <boost/property_tree/ptree_fwd.hpp>

namespace xrt_core { namespace config {

/**
 * Config (ini) reader for runtime
 *
 * Reads an sdaccel.ini file in the directory containing the
 * the host executable that is running.
 *
 * The format is of the form:
 *
 *  [Debug]
 *   debug = true
 *   profile = false
 *  [Runtime]
 *    runtime_log = console
 *    api_checks = true
 *    dma_channels = 2
 *   [<any section>]
 *    <any key> = <any value>
 *
 * The file is read into memory and values are cached by the public
 * API in this file, the very first time they are accessed.
 *
 * The reader itself could be separated from xrt, and the caching of
 * values could be distributed to where the values are used.  For
 * example some of the values cached in this header file are not xrt
 * related and could easily be cached in a simular fashion some place
 * else.  E.g. xdp::config, xocl::config, etc all sharing the same
 * data read at start up.
 *
 * For a unit test live example see xrt/test/util/tconfig.cpp
 */

namespace detail {

// Get all values as a map of key / value pairs
XRT_CORE_COMMON_EXPORT
std::map<std::string, std::string>
get_ini_values();
  
/**
 * Raw uncached accessors, should not be used
 * See xrt/test/util/tconfig.cpp for unit test
 */
XRT_CORE_COMMON_EXPORT
bool
get_bool_value(const char*, bool);

XRT_CORE_COMMON_EXPORT
std::string
get_env_value(const char*);

XRT_CORE_COMMON_EXPORT
std::string
get_string_value(const char*, const std::string&);

XRT_CORE_COMMON_EXPORT
unsigned int
get_uint_value(const char*, unsigned int);

XRT_CORE_COMMON_EXPORT
const boost::property_tree::ptree&
get_ptree_value(const char*);

XRT_CORE_COMMON_EXPORT
std::ostream&
debug(std::ostream&, const std::string& ini="");

// Internal method for xrt_ini.cpp implementation
void
set(const std::string& key, const std::string& value);

}

/**
 * Public API.  Cached accessors.
 *
 * First argument to detail::get function is the key that identifies
 * an entry in the ini file.  The second argument is default value if
 * config file is missing or no value is specified for key in config
 * file
 */
inline bool
get_app_debug()
{
  static bool value  = detail::get_bool_value("Debug.app_debug",false);
  return value;
}

inline bool
get_xocl_debug()
{
  static bool value  = detail::get_bool_value("Debug.xocl_debug",false);
  return value;
}

inline bool
get_xrt_debug()
{
  static bool value  = detail::get_bool_value("Debug.xrt_debug",false);
  return value;
}

inline bool
get_profile()
{
  static bool value = detail::get_bool_value("Debug.profile",false);
  return value;
}

inline bool
get_container()
{
  static bool value = detail::get_bool_value("Debug.container",false);
  return value;
}

inline std::string
get_device_trace()
{
  static std::string value = detail::get_string_value("Debug.device_trace", "off");
  return value;
}

inline std::string
get_profiling_directory()
{
  static std::string value = detail::get_string_value("Debug.profiling_directory", "") ;
  return value ;
}

inline bool
get_power_profile()
{
  static bool value = detail::get_bool_value("Debug.power_profile",false);
  return value;
}

inline unsigned int
get_power_profile_interval_ms()
{
  // NOLINTNEXTLINE
  static unsigned int value = detail::get_uint_value("Debug.power_profile_interval_ms", 20) ;
  return value ;
}

inline std::string
get_xdp_mode()
{
  static std::string value = detail::get_string_value("Debug.xdp_mode", "zocl");
  return value;
}

inline bool
get_aie_profile()
{
  static bool value = detail::get_bool_value("Debug.aie_profile",false);
  return value;
}

inline bool
get_aie_dtrace()
{
  static bool value = detail::get_bool_value("Debug.aie_dtrace", false);
  return value;
}

// Inline JSON blob carrying XDP profiling runtime configuration.
// When non-empty, XDP parses this and uses it to drive per-plugin settings
// (e.g. control_instrumentation for aie_dtrace) in preference to the
// legacy AIE_*_settings.* xrt.ini sections. See
// xdp/profile/plugin/vp_base/profiling_runtime_config.h for the consumer.
inline std::string
get_profiling_runtime_config()
{
  static std::string value = detail::get_string_value("Debug.profiling_runtime_config", "");
  return value;
}

inline bool
get_aie_debug()
{
  static bool value = detail::get_bool_value("Debug.aie_debug",false);
  return value;
}

inline bool
get_aie_status()
{
  static bool value = detail::get_bool_value("Debug.aie_status", false);
  return value;
}

inline unsigned int
get_aie_status_interval_us()
{
  // NOLINTNEXTLINE
  static unsigned int value = detail::get_uint_value("Debug.aie_status_interval_us", 1000);
  return value;
}

inline std::string
get_stall_trace()
{
  static std::string value = (get_device_trace() == "off") ? "off"
                             : detail::get_string_value("Debug.stall_trace", "off");
  return value;
}

inline bool
get_continuous_trace()
{
  static bool value = detail::get_bool_value("Debug.continuous_trace", false);
  return value;
}

inline unsigned int
get_trace_buffer_offload_interval_ms()
{
  static unsigned int value = detail::get_uint_value("Debug.trace_buffer_offload_interval_ms", 10);
  return value;
}

inline unsigned int
get_trace_file_dump_interval_s()
{
  static unsigned int value = detail::get_uint_value("Debug.trace_file_dump_interval_s", 5);
  return value;
}

inline std::string
get_trace_buffer_size()
{
  static std::string value = detail::get_string_value("Debug.trace_buffer_size", "1M");
  return value;
}

inline bool
get_ml_timeline()
{
  static bool value = detail::get_bool_value("Debug.ml_timeline",false);
  return value;
}

inline std::string
get_ml_timeline_settings_buffer_size()
{
  static std::string value = detail::get_string_value("ML_timeline_settings.buffer_size", "1920K");
  return value;
}

inline std::string
get_ml_timeline_settings_buffer_config()
{
  static std::string value = detail::get_string_value("ML_timeline_settings.buffer_config", "");
  return value;
}

inline bool
get_aie_halt()
{
  static bool value = detail::get_bool_value("Debug.aie_halt", false);
  return value;
}

inline std::string
get_aie_halt_settings_control_code()
{
  static std::string value = detail::get_string_value("AIE_halt_settings.control_code", "");
  return value;
}

inline bool
get_aie_halt_settings_halt_on_every_run()
{
  static bool value = detail::get_bool_value("AIE_halt_settings.halt_on_every_run", false);
  return value;
}

inline bool
get_profile_api()
{
  static bool value = detail::get_bool_value("Debug.profile_api", false);
  return value;
}

inline bool
get_host_trace()
{
  // The host_trace switch is intended to turn on only one layer of host trace,
  // either OpenCL level, Native XRT level, or HAL level.  If the user
  // sets host_trace=true in the xrt.ini file, then the level of trace that
  // will be enabled is the level at which the host application is written.

  static bool value = detail::get_bool_value("Debug.host_trace", false);
  return value;
}

inline bool
get_xrt_trace()
{
  static bool value = detail::get_bool_value("Debug.xrt_trace", false);
  return value;
}

inline bool
get_native_xrt_trace()
{
  static bool value = detail::get_bool_value("Debug.native_xrt_trace", false);
  return value;
}

inline bool
get_opencl_trace()
{
  static bool value = detail::get_bool_value("Debug.opencl_trace", false);
  return value;
}

inline bool
get_device_counters()
{
  static bool value = detail::get_bool_value("Debug.device_counters", false);
  return value;
}

inline bool
get_aie_trace()
{
  static bool value = detail::get_bool_value("Debug.aie_trace", false);
  return value;
}

inline bool
get_lop_trace()
{
  static bool value = detail::get_bool_value("Debug.lop_trace", false);
  return value;
}

inline bool
get_vitis_ai_profile()
{
  static bool value = detail::get_bool_value("Debug.vitis_ai_profile", false);
  return value;
}

inline bool
get_pl_deadlock_detection()
{
  static bool value = detail::get_bool_value("Debug.pl_deadlock_detection", false);
  return value;
}

inline std::string
get_xdp_json()
{
  static std::string value = detail::get_string_value("Debug.profile_settings", "");
  return value;
}

inline bool
get_api_checks()
{
  static bool value = detail::get_bool_value("Runtime.api_checks",true);
  return value;
}

inline bool
get_use_xclbin_group_sections()
{
  static bool value = detail::get_bool_value("Runtime.use_xclbin_group_sections",true);
  return value;
}

inline std::string
get_logging()
{
  static std::string value = detail::get_string_value("Runtime.runtime_log","console");
  return value;
}

inline bool
get_trace_logging()
{
  static bool value = detail::get_bool_value("Runtime.trace_logging", false)
    || !detail::get_env_value("XRT_TRACE_LOGGING_ENABLE").empty();
  return value;
}

inline bool
get_usage_metrics_logging()
{
  static bool value = detail::get_bool_value("Runtime.usage_metrics_logging", false);
  return value;
}

inline unsigned int
get_verbosity()
{
  // NOLINTNEXTLINE
  static unsigned int value = detail::get_uint_value("Runtime.verbosity",4);
  return value;
}

inline unsigned int
get_dma_threads()
{
  static unsigned int value = detail::get_uint_value("Runtime.dma_channels",0);
  return value;
}

inline unsigned int
get_polling_throttle()
{
  static unsigned int value = detail::get_uint_value("Runtime.polling_throttle",0);
  return value;
}

inline std::string
get_hal_logging()
{
  static std::string value = detail::get_string_value("Runtime.hal_log","");
  return value;
}

inline bool
get_xclbin_programing()
{
  static bool value = detail::get_bool_value("Runtime.xclbin_programing",true);
  return value;
}

inline unsigned int
get_cert_timeout()
{
  static unsigned int value = detail::get_uint_value("Runtime.cert_timeout_ms", 50); // NOLINT
  return value;
}

inline bool
get_xclbin_programming()
{
  return get_xclbin_programing();
}

inline std::string
get_platform_repo()
{
  static std::string value = detail::get_string_value("Runtime.platform_repo_path","");
  return value;
}

inline bool
get_enable_flat()
{
  static bool value = detail::get_bool_value("Runtime.enable_flat",false);
  return value;
}

/**
 * Enable / Disable kernel driver scheduling when running in hardware.
 * If disabled, xrt will be scheduling either using the software scheduler
 * (sws) or the microblaze scheduler (mbs) if ert is enabled
 */
inline bool
get_kds()
{
  static bool value = detail::get_bool_value("Runtime.kds",true);
  return value;
}

/**
 * Enable / disable embedded runtime scheduler
 */
inline bool
get_ert()
{
  static bool value = detail::get_bool_value("Runtime.ert",true);
  return value;
}
/**
 * Poll for command completion
 */
inline bool
get_ert_polling()
{
  /**
   * enable_flat flag is added for embedded platforms where it load full bitstream after boot.
   * This feature does not support interrupt mode as interrupt controller exist in pl
   * and is configured at boot time.
   * So if enable_flat is true, polling mode should be enabled by default.
   */
  static bool value = get_enable_flat() || detail::get_bool_value("Runtime.ert_polling",false);
  return value;
}

/**
  * Poll for XGQ command completion
  */
inline bool
get_xgq_polling()
{
  /**
   * xgq_polling flag will force KDS to poll XGQ commands regardless of interrupt config.
   * This is added for XRT team interrupt debugging purpose and will not be documented.
   */
  static bool value = get_enable_flat() || detail::get_bool_value("Runtime.xgq_polling",false);
  return value;
}

/**
 * Use new hw context for multi slot application
 */
inline bool
get_hw_context_flag()
{
  /**
   * Temporary flag to backward compatibility for legacy context over
   * new hw context. Remove once hw context is fully functional.
   */
  static bool value = detail::get_bool_value("Runtime.hw_context",true);
  return value;
}

/**
 * Enable embedded scheduler CUDMA module
 */
inline bool
get_ert_cudma()
{
  static bool value = get_ert() && detail::get_bool_value("Runtime.ert_cudma",true);
  return value;
}

/**
 * Enable embedded scheduler CUISR module
 */
inline bool
get_ert_cuisr()
{
  static bool value = get_ert() && detail::get_bool_value("Runtime.ert_cuisr",false);
  return value;
}

/**
 * Enable embedded scheduler CQ STATUS interrupt from host -> mb
 */
inline bool
get_ert_cqint()
{
  static bool value = get_ert() && detail::get_bool_value("Runtime.ert_cqint",false);
  return value;
}

/**
 * Set slot size for embedded scheduler CQ
 */
inline unsigned int
get_ert_slotsize()
{
  static unsigned int value = detail::get_uint_value("Runtime.ert_slotsize",0);
  return value;
}

inline bool
get_cdma()
{
  static bool value = detail::get_bool_value("Runtime.cdma",true);
  return value;
}

inline bool
get_enable_pr()
{
  static unsigned int value = detail::get_bool_value("Runtime.enable_pr",true);
  return value;
}

inline bool
get_enable_aied()
{
  static bool value = detail::get_bool_value("Runtime.enable_aied",true);
  return value;
}

inline std::string
get_aie_coredump_file()
{
  static std::string value = detail::get_string_value("Runtime.aie_coredump_file", "");
  return value;
}

inline bool
get_multiprocess()
{
  static bool value = get_kds() && detail::get_bool_value("Runtime.multiprocess",true);
  return value;
}

/**
 * Set to false if host code uses post xcl style buffer handles with
 * new kernel API variadic arguments.  This affects how the kernel
 * APIs treat C-style variadic args for global memory arguments.
 */
inline bool
get_xrt_bo()
{
  static bool value = detail::get_bool_value("Runtime.xrt_bo", true);
  return value;
}

inline bool
get_feature_toggle(const std::string& feature)
{
  return detail::get_bool_value(feature.c_str(),false);
}

/**
 * Set CMD BO cache size. CUrrently it is only used in xclCopyBO()
 */
inline unsigned int
get_cmdbo_cache()
{
  static unsigned int value = detail::get_uint_value("Runtime.cmdbo_cache",0x4);
  return value;
}

/**
 * Enable QDMA AIO (Asynchronous I/O) support.
 * Default is false.
 * Set to true in xrt.ini to enable AIO if needed.
 */
inline bool
get_qdma_aio_enable()
{
  static bool value = detail::get_bool_value("Runtime.qdma_aio_enable", false);
  return value;
}

inline std::string
get_hw_em_driver()
{
  static std::string value = detail::get_string_value("Runtime.hw_em_driver","null");
  return value;
}

inline std::string
get_sw_em_driver()
{
  static std::string value = detail::get_string_value("Runtime.sw_em_driver","null");
  return value;
}

// Kernel mailbox
// Needed until implicit meta-data support (Vitis-1147)
// Format is "[/kernel_name/]*"
// mailbox="/kernel1_name/kernel2_name/"
inline std::string
get_mailbox_kernels()
{
  static auto value = detail::get_string_value("Runtime.mailbox_kernels", "");
  return value;
}

// Kernel auto restart counter
// Needed until implicit meta-data support (Vitis-1147)
// Format is "[/kernel_name/]*"
// auto_restart_kernels="/kernel1_name/kernel2_name/"
inline std::string
get_auto_restart_kernels()
{
  static auto value = detail::get_string_value("Runtime.auto_restart_kernels", "");
  return value;
}

// Kernel sw_reset
// Needed until meta-data support (Vitis-2931)
// Format is "[/kernel_name/]*"
// sw_reset_kernels="/kernel1_name/kernel2_name/"
inline std::string
get_sw_reset_kernels()
{
  static auto value = detail::get_string_value("Runtime.sw_reset_kernels", "");
  return value;
}

// WORKAROUND: KDS would only allow xclRegWrite/xclRegRead access
// exclusively reserved CU.  This switch can loose the limitation. It
// means xclRegWrite/xclRegRead can access shared CU.
//
// Currently needed for writing and reading mailbox
inline bool
get_rw_shared()
{
  static bool value = detail::get_bool_value("Runtime.rw_shared",false);
  return value;
}

inline unsigned int
get_capture_frames()
{
  static auto value = detail::get_uint_value("Runtime.capture_frames", 0);
  return value;
}

inline std::string
get_capture_dir()
{
  static auto value = detail::get_string_value("Runtime.capture_output_dir", "./");
  return value;
}

// Enable residency trim in xrt core.  This is used to trim down the
// residency of buffers in the system when the buffers are unused
// since last trim notification.  Affects Winndows MCDM UMD only.  If
// set, then UMD creates a thread that invokes trim operation every
// set interval.  The option is in addition to OS trim notification.
inline unsigned int
get_residency_trim_interval_ms()
{
  static auto value = detail::get_uint_value("Runtime.residency_trim_interval_ms", 0);
  return value;
}

/**
 * Indicate whether Block automation based Emulation Models are
 * used. By default, it is turned off.  This is used to turn on
 * xclRead/Write based counter and trace data collection flow in
 * ProfileIP objects in XDP.  Otherwise, fall back on old HwEmuShim
 * layer based RPC call mechanism.
 */
inline bool
get_system_dpa_emulation()
{
  static bool value = detail::get_bool_value("Emulation.system_dpa", true);
  return value;
}

inline std::string
get_launch_waveform()
{
  static std::string value = detail::get_string_value("Emulation.launch_waveform","batch");
  return value;
}

inline std::string
get_kernel_channel_info()
{
  static std::string value = detail::get_string_value("Runtime.kernel_channels","");
  return value;
}

/**
 * Direct OpenCL kernel execution to acquire exclusive context on CU
 */
inline bool
get_exclusive_cu_context()
{
  static bool value = detail::get_bool_value("Runtime.exclusive_cu_context", false);
  return value;
}

inline bool
get_flag_kds_sw_emu()
{
  static bool value = detail::get_bool_value("Runtime.kds_sw_emu", true);
  return value;
}

// This flag is added to support force xclbin download eventhough same xclbin is already programmed.
// This is required for aie reset/reinit in next run. Aie is not clean after first
// run. We need to work with aie team to figureout a solution to reset/reinit AIE in second run.
// This flow is enabled in both edge/dc
inline bool
get_force_program_xclbin()
{
  static bool value = detail::get_bool_value("Runtime.force_program_xclbin", false);
  return value;
}

inline std::string
get_hardware_context_type()
{
  static std::string value = detail::get_string_value("Runtime.hardware_context_type", "default");
  return value;
}

// This flag is added to support opening privileged/non-privileged context in ve2.
// By default privileged context is being opened in ve2 which restricts certain register spaces.
// Non-privilege context is required to support XDP (eg. accessing MDM registers) and other usecases.
inline bool
get_privileged_context()
{
  static bool value = detail::get_bool_value("Runtime.privileged_context", true);
  return value;
}

// This flag is added to skip kernel argument connectivity validation.
// By default, XRT validates that kernel arguments are allocated in memory banks
// that are connected to the compute units. When enabled, this check is bypassed,
// and the buffer is used as-is without creating a local copy in a connected bank.
inline bool
get_skip_connectivity()
{
  static bool value = detail::get_bool_value("Runtime.skip_connectivity", false);
  return value;
}

inline bool
get_is_enable_prep_target()
{
  static bool value = detail::get_bool_value("Emulation.enable_prep_target", true);
  return value;
}

inline bool
get_is_enable_debug()
{
  static bool value = detail::get_bool_value("Emulation.enable_debug", false);
  return value;
}

inline std::string
get_aie_sim_options()
{
  static std::string value = detail::get_string_value("Emulation.aie_sim_options", "");
  return value;
}

inline bool
get_flag_sw_emu_kernel_debug()
{
  static bool value = detail::get_bool_value("Emulation.kernel-dbg", false);
  return value;
}

// This flag is added to exit device offline status check loop forcibly.
// By default, device offline status loop runs for 320 seconds.
inline unsigned int
get_device_offline_timer()
{
  static unsigned int value = detail::get_uint_value("Runtime.dev_offline_timer", 320);
  return value;
}

inline std::string
get_aie_debug_settings_core_registers()
{
  static std::string value = detail::get_string_value("AIE_debug_settings.core_registers", "all");
  return value;
}

inline std::string
get_aie_debug_settings_memory_registers()
{
  static std::string value = detail::get_string_value("AIE_debug_settings.memory_registers", "all");
  return value;
}

inline std::string
get_aie_debug_settings_interface_registers()
{
  static std::string value = detail::get_string_value("AIE_debug_settings.interface_registers", "all");
  return value;
}

inline std::string
get_aie_debug_settings_memory_tile_registers()
{
  static std::string value = detail::get_string_value("AIE_debug_settings.memory_tile_registers", "all");
  return value;
}

// Configurations under AIE_profile_settings section
inline unsigned int
get_aie_profile_settings_interval_us()
{
  static unsigned int value = detail::get_uint_value("AIE_profile_settings.interval_us", 1000) ;
  return value ;
}

inline bool
get_aie_profile_settings_config_one_partition()
{
  static bool value = detail::get_bool_value("AIE_profile_settings.config_one_partition", false) ;
  return value ;
}

inline std::string
get_aie_profile_settings_graph_based_aie_metrics()
{
  static std::string value = detail::get_string_value("AIE_profile_settings.graph_based_aie_metrics", "");
  return value;
}

inline std::string
get_aie_profile_settings_graph_based_aie_memory_metrics()
{
  static std::string value = detail::get_string_value("AIE_profile_settings.graph_based_aie_memory_metrics", "");
  return value;
}

inline std::string
get_aie_profile_settings_graph_based_memory_tile_metrics()
{
  static std::string value = detail::get_string_value("AIE_profile_settings.graph_based_memory_tile_metrics", "");
  return value;
}

inline std::string
get_aie_profile_settings_graph_based_interface_tile_metrics()
{
  static std::string value = detail::get_string_value("AIE_profile_settings.graph_based_interface_tile_metrics", "");
  return value;
}

inline std::string
get_aie_profile_settings_tile_based_aie_metrics()
{
  static std::string value = detail::get_string_value("AIE_profile_settings.tile_based_aie_metrics", "");
  return value;
}

inline std::string
get_aie_profile_settings_tile_based_aie_memory_metrics()
{
  static std::string value = detail::get_string_value("AIE_profile_settings.tile_based_aie_memory_metrics", "");
  return value;
}

inline std::string
get_aie_profile_settings_tile_based_memory_tile_metrics()
{
  static std::string value = detail::get_string_value("AIE_profile_settings.tile_based_memory_tile_metrics", "");
  return value;
}

inline std::string
get_aie_profile_settings_tile_based_interface_tile_metrics()
{
  static std::string value = detail::get_string_value("AIE_profile_settings.tile_based_interface_tile_metrics", "");
  return value;
}

inline std::string
get_aie_profile_settings_interface_tile_latency_metrics()
{
  static std::string value = detail::get_string_value("AIE_profile_settings.interface_tile_latency", "");
  return value;
}

inline std::string
get_aie_profile_settings_tile_based_microcontroller_metrics()
{
  static std::string value = detail::get_string_value("AIE_profile_settings.tile_based_microcontroller_metrics", "");
  return value;
}

inline std::string
get_aie_profile_settings_start_type()
{
  static std::string value = detail::get_string_value("AIE_profile_settings.start_type", "time");
  return value;
}

inline unsigned int
get_aie_profile_settings_start_iteration()
{
  static unsigned int value = detail::get_uint_value("AIE_profile_settings.start_iteration", 1);
  return value;
}

// Configurations under AIE_dtrace_settings (bandwidth / CT for Debug.aie_dtrace; no aie_profile CSV)
inline unsigned int
get_aie_dtrace_settings_interval_us()
{
  static unsigned int value = detail::get_uint_value("AIE_dtrace_settings.interval_us", 1000);
  return value;
}

inline std::string
get_aie_dtrace_settings_graph_based_interface_tile_metrics()
{
  static std::string value =
      detail::get_string_value("AIE_dtrace_settings.graph_based_interface_tile_metrics", "");
  return value;
}

inline std::string
get_aie_dtrace_settings_tile_based_interface_tile_metrics()
{
  static std::string value =
      detail::get_string_value("AIE_dtrace_settings.tile_based_interface_tile_metrics", "");
  return value;
}

inline std::string
get_aie_dtrace_settings_tile_based_aie_metrics()
{
  static std::string value =
      detail::get_string_value("AIE_dtrace_settings.tile_based_aie_metrics", "");
  return value;
}

inline std::string
get_aie_dtrace_settings_tile_based_memory_tile_metrics()
{
  static std::string value =
      detail::get_string_value("AIE_dtrace_settings.tile_based_memory_tile_metrics", "");
  return value;
}

inline std::string
get_aie_dtrace_settings_memory_tile_input_ports()
{
  static std::string value =
      detail::get_string_value("AIE_dtrace_settings.memory_tile_input_ports", "");
  return value;
}

inline std::string
get_aie_dtrace_settings_memory_tile_conflict_points()
{
  static std::string value =
      detail::get_string_value("AIE_dtrace_settings.memory_tile_conflict_points", "");
  return value;
}

// AIE_trace_settings

inline std::string
get_aie_trace_settings_start_type()
{
  static std::string value = detail::get_string_value("AIE_trace_settings.start_type", "time");
  return value;
}

inline std::string
get_aie_trace_settings_end_type()
{
  static std::string value = detail::get_string_value("AIE_trace_settings.end_type", "disable_event");
  return value;
}

inline std::string
get_aie_trace_settings_start_time()
{
  static std::string value = detail::get_string_value("AIE_trace_settings.start_time", "0");
  return value;
}

inline unsigned int
get_aie_trace_settings_start_iteration()
{
  static unsigned int value = detail::get_uint_value("AIE_trace_settings.start_iteration", 1);
  return value;
}

inline unsigned int
get_aie_trace_settings_start_layer()
{
  static unsigned int value = detail::get_uint_value("AIE_trace_settings.start_layer", UINT_MAX);
  return value;
}

inline bool
get_aie_trace_settings_config_one_partition()
{
  static bool value = detail::get_bool_value("AIE_trace_settings.config_one_partition", false) ;
  return value ;
}

inline std::string
get_aie_trace_settings_graph_based_aie_tile_metrics()
{
  static std::string value = detail::get_string_value("AIE_trace_settings.graph_based_aie_tile_metrics", "");
  return value;
}

inline std::string
get_aie_trace_settings_tile_based_aie_tile_metrics()
{
  static std::string value = detail::get_string_value("AIE_trace_settings.tile_based_aie_tile_metrics", "");
  return value;
}

inline std::string
get_aie_trace_settings_graph_based_memory_tile_metrics()
{
  static std::string value = detail::get_string_value("AIE_trace_settings.graph_based_memory_tile_metrics", "");
  return value;
}

inline std::string
get_aie_trace_settings_tile_based_memory_tile_metrics()
{
  static std::string value = detail::get_string_value("AIE_trace_settings.tile_based_memory_tile_metrics", "");
  return value;
}

inline std::string
get_aie_trace_settings_graph_based_interface_tile_metrics()
{
  static std::string value = detail::get_string_value("AIE_trace_settings.graph_based_interface_tile_metrics", "");
  return value;
}

inline std::string
get_aie_trace_settings_tile_based_interface_tile_metrics()
{
  static std::string value = detail::get_string_value("AIE_trace_settings.tile_based_interface_tile_metrics", "");
  return value;
}

inline std::string
get_aie_trace_settings_buffer_size()
{
  static std::string value = detail::get_string_value("AIE_trace_settings.buffer_size", "8M");
  return value;
}

inline std::string
get_aie_trace_settings_counter_scheme()
{
  static std::string value = detail::get_string_value("AIE_trace_settings.counter_scheme", "es2");
  return value;
}

inline bool
get_aie_trace_settings_periodic_offload()
{
  static bool value = detail::get_bool_value("AIE_trace_settings.periodic_offload", true);
  return value;
}

inline bool
get_aie_trace_settings_trace_start_broadcast()
{
  static bool value = detail::get_bool_value("AIE_trace_settings.trace_start_broadcast", true);
  return value;
}

inline bool
get_aie_trace_settings_reuse_buffer()
{
  static bool value = detail::get_bool_value("AIE_trace_settings.reuse_buffer", false);
  return value;
}

inline unsigned int
get_aie_trace_settings_buffer_offload_interval_us()
{
  static unsigned int value = detail::get_uint_value("AIE_trace_settings.buffer_offload_interval_us", 100);
  return value;
}

inline unsigned int
get_aie_trace_settings_file_dump_interval_s()
{
  static unsigned int value = detail::get_uint_value("AIE_trace_settings.file_dump_interval_s", 5);
  return value;
}

inline unsigned int
get_aie_trace_settings_poll_timers_interval_us()
{
  static unsigned int value = detail::get_uint_value("AIE_trace_settings.poll_timers_interval_us", 50);
  return value;
}

inline unsigned int
get_aie_trace_settings_max_timer_samples()
{
  static unsigned int value = detail::get_uint_value("AIE_trace_settings.max_timer_samples", 2000000);
  return value;
}

inline bool
get_aie_trace_settings_enable_system_timeline()
{
  static bool value = detail::get_bool_value("AIE_trace_settings.enable_system_timeline", true);
  return value;
}

inline std::string
get_dtrace_control_file_path()
{
  static std::string value = detail::get_string_value("Debug.dtrace_control_file_path", "");
  return value;
}

inline unsigned int
get_dtrace_log_level()
{
  static unsigned int value = detail::get_uint_value("Debug.dtrace_log_level", 0);
  return value;
}

inline bool
get_dtrace_output_json_format()
{
  static bool value = detail::get_bool_value("Debug.dtrace_output_json_format", false);
  return value;
}

inline bool
get_dtrace_coalesce_result()
{
  static bool value = detail::get_bool_value("Debug.dtrace_coalesce_result", false);
  return value;
}

inline unsigned int
get_dtrace_coalesce_result_memory_mb()
{
  static constexpr unsigned int default_result_mb = 256U;
  static unsigned int value = detail::get_uint_value("Debug.dtrace_coalesce_result_memory_mb", default_result_mb);
  return value;
}

inline unsigned int
get_run_buffer_pool_memory_mb()
{
  static constexpr unsigned int default_pool_memory_mb = 64;
  static unsigned int value = detail::get_uint_value("Runtime.run_buffer_pool_memory_mb", default_pool_memory_mb);
  return value;
}

inline unsigned int
get_run_buffer_pool_max_size()
{
  static constexpr unsigned int default_pool_max_size = 8;
  static unsigned int value = detail::get_uint_value("Runtime.run_buffer_pool_max_size", default_pool_max_size);
  return value;
}

inline bool
get_uc_log()
{
  // Enabled by default for failure logs.
  // This creates a per-uC log buffer (default 16KB per uC).
  static bool value = detail::get_bool_value("Debug.uc_log", true);
  return value;
}

// datatype demand rank configuration.
// Format: slash-separated groups ordered by ascending demand, separated by '<'.
// Example: "INT2/INT4/INT8/INT16 < MXINT8/MXFP4/MXFP6/MXFP8/BF16/FP8"
// When absent, XRT uses its built-in rank table.
inline std::string
get_datatype_rank()
{
  static std::string value = detail::get_string_value("Runtime.datatype_rank", "");
  return value;
}

inline bool
get_uc_log_bin_format()
{
  static bool value = detail::get_bool_value("Debug.uc_log_bin_format", false);
  return value;
}

inline bool
get_uc_log_dumper_thread()
{
  // Optional background dump thread; default false keeps dumping on-demand only.
  static bool value = detail::get_bool_value("Debug.uc_log_dumper_thread", false);
  return value;
}

inline unsigned int
get_uc_log_size_per_uc_kb()
{
  // Per-uC log buffer size in KB. Default is 16KB per uC.
  static constexpr unsigned int default_uc_log_size_per_uc_kb = 16U;
  static unsigned int value =
      detail::get_uint_value("Debug.uc_log_size_per_uc_kb", default_uc_log_size_per_uc_kb);
  return value;
}

inline std::string
get_uc_log_dump()
{
  // Sink for parsed uC log output: "file" (default), "syslog", "console", or "null"
  // "file" or "" (default) -> write to timestamped per-chunk files
  // "syslog"  -> route to OS system log (Linux syslog / Windows Event Log under AMD_XRT)
  // "console" -> write to stderr
  // "null"    -> discard
  // Note: uc_log_bin_format=true always writes raw binary to 'file' regardless of this setting.
  static std::string value = detail::get_string_value("Debug.uc_log_dump", "file");
  return value;
}

}} // config,xrt_core

#endif
