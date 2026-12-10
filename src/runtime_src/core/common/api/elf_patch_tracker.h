// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Advanced Micro Devices, Inc. All rights reserved.
#ifndef XRT_COMMON_ELF_PATCH_TRACKER_H_
#define XRT_COMMON_ELF_PATCH_TRACKER_H_

#include "xrt/xrt_bo.h"

#include <cstdint>
#include <vector>

namespace xrt_core::elf_patcher {

// Tracks which relocations of one ctrl-code group a run has patched, so a run
// can tell whether every one has been.  Relocations are identified by their
// dense id, 0 <= id < total.  Used by the Gen2+ module run, which refuses to
// submit until all relocations are patched; Gen2 does not check and keeps none.
//
// A patch is either patched, meaning its changed bytes are on the device, or
// pending, meaning it is written to the buffer but waits for a full buffer
// upload to reach the device.  Pending patches count only once promoted.
class completion_tracker
{
  std::vector<bool> m_patched;
  std::vector<bool> m_pending;
  uint32_t m_patched_count = 0;

  // The only place the count changes.  Patching an argument again with a new
  // address is the normal case, and must not count it a second time.
  void
  set_patched(uint32_t id)
  {
    if (m_patched[id])
      return;

    m_patched[id] = true;
    ++m_patched_count;
  }

public:
  explicit completion_tracker(uint32_t total)
    : m_patched(total, false)
    , m_pending(total, false)
  {}

  // The relocation's bytes are on the device.
  void
  patched(uint32_t id)
  {
    set_patched(id);
  }

  // The relocation is written but not yet on the device.
  void
  pending(uint32_t id)
  {
    m_pending[id] = true;
  }

  // A full buffer upload succeeded: every pending relocation is now patched.
  // Walks all ids, so call it on first upload or recovery, never per patch.
  void
  promote_pending()
  {
    for (uint32_t id = 0; id < m_pending.size(); ++id) {
      if (!m_pending[id])
        continue;

      set_patched(id);
      m_pending[id] = false;
    }
  }

  // O(1): compares a counter, never scans.
  bool
  complete() const
  {
    return m_patched_count == m_patched.size();
  }

  uint32_t
  patched_count() const
  {
    return m_patched_count;
  }

  uint32_t
  total() const
  {
    return static_cast<uint32_t>(m_patched.size());
  }
};

// Get the byte ranges a patch changed onto the device.
//
// Normally each range is synced as it is patched.  Two cases defer the work to a
// full upload of every buffer instead, and only record the patch as pending: the
// run's first upload (the whole buffer goes out then anyway), and while a failed
// sync is waiting for recovery (some buffer is stale, so a partial sync would not
// make the device copy right).
//
// If a sync fails, needs_full_resync is set, the patch is recorded as pending so
// the recovery upload counts it, and the failure is rethrown.  The patch is
// recorded as patched only once all its ranges are on the device.
template <typename Bo, typename Ranges, typename OnPatched, typename OnPending>
void
sync_patch_ranges(Bo& bo, const Ranges& ranges, bool first_patch, bool& needs_full_resync,
                  OnPatched on_patched, OnPending on_pending)
{
  if (first_patch || needs_full_resync) {
    on_pending();
    return;
  }

  try {
    for (auto r : ranges)
      bo.sync(XCL_BO_SYNC_BO_TO_DEVICE, r.size, r.offset);
  }
  catch (...) {
    needs_full_resync = true;
    on_pending();
    throw;
  }
  on_patched();
}

} // namespace xrt_core::elf_patcher

#endif
