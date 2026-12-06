#pragma once

// gw2 (#32): Metal 4 (DXMT_METAL4, default 1): the command queue, allocators, encoders and argument
// tables of Metal 4 instead of Metal 3's, for a device that has them (MTLGPUFamilyMetal4, macOS 26).
// The choice is made once per process, at the first command queue, and a device never mixes the
// two. The port came in four parts (jdrly/dxmt #32): the bridge (src/winemetal, unix/mtl4.c), the
// queue and submission, the encoders and argument tables, and present. On by default since my
// in-game session of 2026-11-04 (#32's follow-up); a device without Metal 4 stays on Metal 3 with a
// warning. DXMT_METAL4=0 does nothing at all: no bridge call, no log line (the startup line shows
// the value).

#include "Metal.hpp"
#include <string>

namespace dxmt::gw2 {

// DXMT_METAL4 ("0" is Metal 3; anything else, or unset, asks for Metal 4: the default)
bool metal4Requested();

// gw2 (#60): DXMT_METALFX_SPATIAL_SWAPCHAIN=1 (exactly "1"), read from the environment at each call,
// for metal4AttachQueue: the device stays on Metal 3. CreateSwapChain reads the variable with
// upstream's own line (the same grammar) and makes the MetalFX spatial swapchain.
bool metalfxSpatialSwapchain();

// gw2 (#154): DXMT_MTL4_TIMESTAMP_REUSE (on unless exactly "0"), read once per process.
// On (the default), a Metal 4 chunk's timestamp queries read its last command buffer, the present's
// after a present. =0 gives them an empty command buffer of their own after it, as before #154.
bool mtl4TimestampReuse();

// gw2 (#227): DXMT_MTL4_PRESENT=mtl3 (exactly), read once per process: a queue on Metal 4 presents
// through a Metal 3 command buffer (gw2::Mtl4Queue::enableMetal3Present). Off in my fork and on 0.1.x;
// the app sets it for 0.2's arm64 engine (#223, ADR 0008).
bool mtl4PresentMetal3();

// gw2 (#271): DXMT_MTL4_SHOWN_WAIT=write with DXMT_MTL4_PRESENT=mtl3, read once per process: the
// Metal 4 queue waits for a Metal 3 present's `shown` only before the next encoder that writes the
// presented texture, not right after the present (dxmt_gw2_shown_wait.hpp). The default since #332
// (ADR 0017); `next` (exactly) puts the wait right after the present again.
bool mtl4ShownWaitWrite();

// gw2 (#353): DXMT_MTL4_PRESENT_FENCES=1 (exactly), read once per process. With DXMT_MTL4_PRESENT=mtl3
// the present pass encodes no fences; with it on, an encoder of the Metal 4 queue waits on the pass's
// waits and updates its fence (dxmt_gw2_present_fences.hpp, ADR 0018). Off by default.
bool mtl4PresentFences();
// For the startup line and the device-error line: "0", "1", or "unused" (on without mtl3 on Metal 4)
const char *mtl4PresentFencesState();

// gw2 (#384): DXMT_MTL4_RENDER_FENCE_ALL_STAGES=1 (exactly), read once per process. Off by default
// (ADR 0007, ADR 0025). On Metal 4, every render pass (render, clear, resolve, Metal 4 present)
// waits on its fences before all render stages and updates them after all render stages
// (Mtl4RenderEncoder::kAllStages), with no diagnostic warning and no serialize counter.
bool mtl4RenderFenceAllStages();

// gw2 (#382, #384): DXMT_MTL4_SERIALIZE's parts (dxmt_gw2_serialize.hpp's SerializePart bits), read
// once per process. A diagnostic, off by default: each part orders one class of Metal 4 work
// (gw2::Mtl4Queue::enableSerialize). The `present` part, with DXMT_MTL4_PRESENT=mtl3, turns
// DXMT_MTL4_SHOWN_WAIT=write into `next` (mtl4ShownWaitWrite).
uint32_t mtl4SerializeParts();
// gw2 (#384): the value didn't parse (no part is on); the device logs an error with the text
bool mtl4SerializeInvalid();
std::string mtl4SerializeRequested();
// gw2 (#382): a queue couldn't make what its parts need; the startup line shows `failed`
void mtl4SerializeFailed();

// gw2 (#204): DXMT_MTL4_ALLOCATOR_POOL (on unless exactly "0"), read on each call: the command queue
// reads it once, for its Metal 4 queue (gw2::Mtl4Queue's allocator_pool).
// On (the default), the queue's command allocators come from a pool; =0: one per chunk slot.
bool mtl4AllocatorPool();

// Whether this process's queues take the Metal 4 path (DXMT_METAL4 on, on a device that has it).
bool metal4Active();

// For the startup line: "0" (DXMT_METAL4=0), "1" (Metal 4 in use), "unsupported" (asked
// for, but the device, macOS or another setting keeps it on Metal 3). Settled by the first
// metal4AttachQueue.
const char *metal4State();

// A command queue on `device` is being created: decide once per process and log the decision.
// Metal 4 needs the residency set (DXMT_RESIDENCY_SET): Metal 4 encoders have no useResource.
void metal4AttachQueue(WMT::Device device);

// The queue's Metal 4 objects couldn't be created (gw2::Mtl4Queue::valid()): this process stays on
// Metal 3, with a warning naming `what`.
void metal4Failed(const char *what);

// A feature the Metal 4 path runs through the packet replay without having been tested there
// (geometry and tessellation emulation, deferred command lists): a warning once per kind. Issue #32
// kept them on Metal 3 "at first"; the coordinator chose (2026-11-04) to let them run on Metal 4
// instead (GW2 uses none of them, refusing them would break games).
void metal4Untested(const char *what);

} // namespace dxmt::gw2
