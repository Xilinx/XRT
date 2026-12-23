// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2025-2026 Advanced Micro Devices, Inc. All rights

#include "drv_zocl.h"
#include "dev_zocl.h"

#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <memory>
#include <regex>
#include <string>
#include <sys/ioctl.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <drm/drm.h>
#include "core/common/message.h"

namespace {

namespace fs = std::filesystem;

constexpr size_t version_name_len{128};
constexpr size_t version_desc_len{512};
constexpr size_t version_date_len{128};

// Locate the zocl DRM render node via /dev/dri/by-path/, open it, validate
// the DRM driver name, and return the full device path (e.g. /dev/dri/renderD128).
// Throws std::runtime_error on any failure; callers wrap with try/catch.
static std::string
find_zocl_drm_node()
{
  auto match = [](const std::string& dir_path, const std::regex& filter) {
    if (!fs::exists(dir_path))
      throw std::runtime_error("Device search path: " + dir_path + " doesn't exist\n");

    fs::directory_iterator end_itr;
    for (fs::directory_iterator itr{dir_path}; itr != end_itr; ++itr) {
      if (std::regex_match(itr->path().filename().string(), filter))
        return fs::read_symlink(itr->path()).filename().string();
    }
    throw std::runtime_error("Device node symlink cannot be found\n");
  };

  static const std::regex zocl_filter{"platform.*zyxclmm_drm-render"};
  const std::string ver_name = "zocl";
  const std::string dev_path{"/dev/dri/"};
  const std::string render_dev_sym_dir{"/dev/dri/by-path/"};

  auto drm_dev_name = dev_path + match(render_dev_sym_dir, zocl_filter);
  if (!fs::exists(drm_dev_name))
    throw std::runtime_error(drm_dev_name + " device node doesn't exist");

  auto file_d = open(drm_dev_name.c_str(), O_RDWR); // NOLINT
  auto fd_close = [](int* fd) { if (fd && *fd >= 0) ::close(*fd); };
  auto fd = std::unique_ptr<int, decltype(fd_close)>(&file_d, fd_close);
  if (*fd < 0)
    throw std::runtime_error("Failed to open device file " + drm_dev_name);

  std::vector<char> name(version_name_len, 0);
  std::vector<char> desc(version_desc_len, 0);
  std::vector<char> date(version_date_len, 0);
  drm_version version{};
  std::memset(&version, 0, sizeof(version));
  version.name = name.data();
  version.name_len = version_name_len;
  version.desc = desc.data();
  version.desc_len = version_desc_len;
  version.date = date.data();
  version.date_len = version_date_len;

  if (ioctl(*fd, DRM_IOCTL_VERSION, &version) != 0) // NOLINT
    throw std::runtime_error("Failed to get DRM version for device file " + drm_dev_name);

  if (std::strncmp(version.name, ver_name.c_str(), ver_name.length()) != 0)
    throw std::runtime_error("Driver DRM version check failed for device file " + drm_dev_name);

  return drm_dev_name;
}

} // anonymous namespace

#ifdef __HWEM__

namespace xrt_core::edge {

namespace fs = std::filesystem;

void
drv_zocl::
scan_devices(std::vector<std::shared_ptr<dev>>& dev_list)
{
  // hw_emu: wait up to 60 s for the render node symlink to appear
  const std::string render_dev_sym{"/dev/dri/by-path/platform-zyxclmm_drm-render"};
  for (int attempt = 0; attempt < 60; ++attempt) {
    std::error_code ec;
    if (fs::exists(render_dev_sym, ec))
      break;
    xrt_core::message::send(xrt_core::message::severity_level::debug, "XRT",
      render_dev_sym + " is not created yet, 0 devices");
    if (attempt + 1 < 60)
      std::this_thread::sleep_for(std::chrono::seconds(1));
  }

  try {
    dev_list.push_back(create_edev(find_zocl_drm_node()));
  }
  catch (const std::exception& e) {
    xrt_core::message::send(xrt_core::message::severity_level::info, "XRT", e.what());
  }
}

std::shared_ptr<dev>
drv_zocl::create_edev(const std::string& sysfs) const
{
  return std::make_shared<dev_zocl>(sysfs);
}

} // namespace xrt_core::edge

#else  // !__HWEM__

namespace xrt_core::edge {

void
drv_zocl::
scan_devices(std::vector<std::shared_ptr<xrt_core::pci::dev>>& ready_list,
             std::vector<std::shared_ptr<xrt_core::pci::dev>>& nonready_list) const
{
  try {
    auto dev = create_pcidev(find_zocl_drm_node());
    if (!dev)
      return;
    // Align m_func with list position so str2index("N") and
    // bdf2index("0000:00:00.N") both return the correct device index.
    dev->m_func = static_cast<uint16_t>(ready_list.size());
    if (dev->m_is_ready)
      ready_list.push_back(std::move(dev));
    else
      nonready_list.push_back(std::move(dev));
  }
  catch (const std::exception& e) {
    xrt_core::message::send(xrt_core::message::severity_level::info, "XRT", e.what());
  }
}

std::shared_ptr<xrt_core::pci::dev>
drv_zocl::
create_pcidev(const std::string& sysfs) const
{
  return std::make_shared<dev_zocl>(shared_from_this(), sysfs);
}

} // namespace xrt_core::edge

#endif  // !__HWEM__
