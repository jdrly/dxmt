#pragma once

// gw2 (#375): DXMT_MTL4_RESIDENCY_AUDIT (off unless exactly "1"): on the Metal 4 path, DXMT checks
// what each command buffer uses against what Metal holds resident for it, in the player's own
// session (#353: page faults in the frame's first command buffer that nobody can reproduce, and
// Metal's validation layer stops GW2 before DXMT makes a device).
//
// - What a command buffer uses: Metal 4's replays (src/winemetal/unix/mtl4.c) note every allocation
//   their packets and render passes name, as the residency sets see it (a view's parent, a
//   buffer-backed texture's buffer, a heap), including what they leave to another set: attachments
//   under WMT_MTL4_NO_ATTACHMENT_RESIDENCY, WMT_CMD_RESIDENT packets, the bytes arena with
//   WMT_MTL4_BYTES_RESIDENT. What an argument buffer points at and the device's set holds has no
//   packet otherwise: with the audit on, ArgumentEncodingContext encodes a WMT_CMD_RESIDENT
//   UseResource for it (once per encoder), which the replay notes and Metal never sees.
// - At each commit (Mtl4Queue::commit, after the device set's and the chunk set's commits, before the
//   queue commit) one bridge call asks Metal which of the sets this command buffer sees hold each
//   allocation: the device's set (on the queue), the chunk's set (if the command buffer uses it), and
//   a set the command buffer uses directly (the layer's, for a Metal 4 present). In none: a violation.
// - What happened to an allocation is kept per Metal handle: its device-set adds and removes
//   (residency.cpp) and DXMT's frees (BufferAllocation::free, TextureAllocation::free, the argument
//   buffer ring's blocks), each with
//   the frame (the encode thread's last chunk's) and an event clock, and the last commit that used
//   it. A violation is one of:
//     noset     in no set at the commit;
//     removed   in no set at the commit, and it left the device's set after it was encoded;
//     released  DXMT freed it after it was encoded (Metal isn't asked: the handle may dangle);
//     early     it left the device's set while a commit for which only that set held it (by Metal's
//               answer at the commit) hadn't completed,
//               or DXMT freed it while any commit that used it hadn't (the queue's event is below
//               that commit's value);
//     reuse     a rename queue (dynamic and staging resources), the Map fast path or a ring handed
//               it out again for new contents while a commit that used it hadn't completed, or after
//               an encoder that uses it and before its commit (residencyAuditReused);
//     allocator the chunk's command allocator was reset while one of its command buffers (any of
//               the chunk's, the split-off ones too) hadn't completed or was still open, or a chunk
//               began on an allocator that wasn't reset since its last use.
//   A rename queue's allocation, a Map fast path page or a ring block handed out again for new
//   contents is checked too (reuse): a commit still reading it would read the new contents, and an
//   index or indirect-argument buffer overwritten that way makes the GPU run garbage (#353's hangs).
//   One that is freed (the trim, a ring's expiry) is a free.
// - The log holds 32,768 notes a command buffer; past half of it, repeats merge before the next
//   encoder, so the limit is on distinct allocations.
// - The first 20 violations of the process each log one `AUDIT:` line (Logger::err); after them only
//   the AUDIT section counts.
// - The AUDIT section (2 s, with DXMT_STATS): commits= refs=<allocations noted> unique=<after
//   merging repeats> noset= removed= released= early= reuse= allocator= dropped=<notes past the log's
//   capacity> us=<the check's mean µs per commit> max=<its longest>.
// - Off: the replays get no log (one null check where they name an allocation), the queue has no
//   audit object (one null check per commit, begin and retire), and the hooks below are one relaxed
//   load each.

#include "winemetal.h"
#include <atomic>
#include <cstdint>
#include <memory>

namespace dxmt::gw2 {

class Mtl4Audit;

extern std::atomic<bool> g_residency_audit;

// DXMT_MTL4_RESIDENCY_AUDIT=1 (read once)
bool residencyAuditRequested();

// The audit runs: requested, and a Metal 4 queue took it (newResidencyAudit)
inline bool
residencyAuditOn() {
  return g_residency_audit.load(std::memory_order_relaxed);
}

// A Metal 4 queue's checks (Mtl4Queue::setAudit), with `device_set` the device's residency set (0:
// none). Turns the hooks on and logs once.
std::unique_ptr<Mtl4Audit> newResidencyAudit(obj_handle_t device_set);

// residency.cpp: `count` handles (at most 2, one DXMT allocation's; 0s skipped) entered (`added`) or
// left the device's set
void residencyAuditDeviceSetSlow(const obj_handle_t *handles, uint32_t count, bool added);
inline void
residencyAuditDeviceSet(const obj_handle_t *handles, uint32_t count, bool added) {
  if (residencyAuditOn())
    residencyAuditDeviceSetSlow(handles, count, added);
}

// BufferAllocation::free, TextureAllocation::free, a ring block's free: DXMT's last reference to these
// Metal objects (at most 2) goes
void residencyAuditFreedSlow(const obj_handle_t *handles, uint32_t count);
inline void
residencyAuditFreed(const obj_handle_t *handles, uint32_t count) {
  if (residencyAuditOn())
    residencyAuditFreedSlow(handles, count);
}

// gw2 (#375): a rename queue (`kind` "rename"), the Map fast path ("map-page") or an allocation ring
// ("ring") hands `count` Metal handles (one allocation's, or a ring block's buffer) out again for new
// contents. A commit that used them and hasn't completed is a violation (reuse).
void residencyAuditReusedSlow(const char *kind, const obj_handle_t *handles, uint32_t count);
inline void
residencyAuditReused(const char *kind, const obj_handle_t *handles, uint32_t count) {
  if (residencyAuditOn())
    residencyAuditReusedSlow(kind, handles, count);
}
// a ring's block, rewound for a new chunk: its Metal buffer, if the ring's blocks have one
template <typename Block>
inline void
residencyAuditRingReused(Block &block) {
  if constexpr (requires { block.buffer.handle; })
    residencyAuditReused("ring", &block.buffer.handle, 1);
}

} // namespace dxmt::gw2
