#include "dxmt_gw2_metal4.hpp"
#include "dxmt_gw2_lifetime.hpp"
#include "dxmt_gw2_present.hpp"
#include "dxmt_gw2_residency.hpp"
#include "dxmt_gw2_serialize.hpp"
#include "dxmt_gw2_shown_wait.hpp"
#include "dxmt_gw2_switches.hpp"
#include "log/log.hpp"
#include "util_env.hpp"
#include <atomic>
#include <format>
#include <algorithm>
#include <mutex>
#include <string>
#include <vector>

namespace dxmt::gw2 {

namespace {

enum class Metal4 { Unset, Off, On, Unsupported };

std::atomic<Metal4> g_metal4{Metal4::Unset};

const char *
supportReason(WMTMetal4Support support) {
  switch (support) {
  case WMTMetal4NoOS:
    return "Metal 4 needs macOS 26";
  case WMTMetal4NoFamily:
    return "the GPU isn't in MTLGPUFamilyMetal4";
  case WMTMetal4NoQueue:
    return "newMTL4CommandQueue failed";
  default:
    return "unknown";
  }
}

} // namespace

namespace {
// gw2 (#60): =1 only; not on the startup line (it never was). CreateSwapChain reads the variable itself, with upstream's line.
sw::Switch<bool> kMetalfxSpatialSwapchain{
    "DXMT_METALFX_SPATIAL_SWAPCHAIN", false, sw::legacy::exactlyOne, sw::Line::Unlisted
};
// gw2 (#154): on unless exactly "0" (the default since #301)
sw::Switch<bool> kMtl4TimestampReuse{"DXMT_MTL4_TIMESTAMP_REUSE", true, sw::legacy::notZero};
// gw2 (#227): `mtl4` (the default) or `mtl3`
sw::Switch<std::string> kMtl4Present{"DXMT_MTL4_PRESENT", "mtl4", mtl4PresentGrammar};
// gw2 (#204): on unless exactly "0" (the default since #301)
sw::Switch<bool> kMtl4AllocatorPool{"DXMT_MTL4_ALLOCATOR_POOL", true, sw::legacy::notZero};
// gw2 (#271): `write` (the default since #332, ADR 0017) or `next`. The startup line shows `unused`
// for `write` without DXMT_MTL4_PRESENT=mtl3 on Metal 4
sw::Switch<std::string> kMtl4ShownWait{"DXMT_MTL4_SHOWN_WAIT", "write", mtl4ShownWaitGrammar};
sw::Effective kMtl4ShownWaitLine{"DXMT_MTL4_SHOWN_WAIT", [] {
  if (kMtl4ShownWait() != "write")
    return std::string("next");
  if (!mtl4PresentMetal3() || !metal4Active())
    return std::string("unused");
  return std::string(mtl4ShownWaitWrite() ? "write" : "next"); // gw2 (#382): `next` under the `present` part
}};
// gw2 (#353): =1 only, off by default (ADR 0018). The startup line shows `unused` for 1 without
// DXMT_MTL4_PRESENT=mtl3 on Metal 4
sw::Switch<bool> kMtl4PresentFences{"DXMT_MTL4_PRESENT_FENCES", false, sw::legacy::exactlyOne};
sw::Effective kMtl4PresentFencesLine{"DXMT_MTL4_PRESENT_FENCES", [] { return std::string(mtl4PresentFencesState()); }};
// gw2 (#384): =1 only, off by default (ADR 0007, ADR 0025). The startup line shows `unused` for 1
// off Metal 4
sw::Switch<bool> kMtl4RenderFenceAllStages{"DXMT_MTL4_RENDER_FENCE_ALL_STAGES", false, sw::legacy::exactlyOne};
sw::Effective kMtl4RenderFenceAllStagesLine{"DXMT_MTL4_RENDER_FENCE_ALL_STAGES", [] {
  if (!mtl4RenderFenceAllStages())
    return std::string("0");
  return std::string(metal4Active() ? "1" : "unused");
}};
// gw2 (#382, #384): off by default; `1` or a list of parts (dxmt_gw2_serialize.hpp). The startup line
// shows the parts by name, `0`, `invalid`, `unused` off Metal 4, and `failed` when a queue couldn't
// make what its parts need
sw::Switch<uint32_t> kMtl4Serialize{"DXMT_MTL4_SERIALIZE", 0, mtl4SerializeGrammar};
std::atomic<bool> g_serialize_failed{false};
sw::Effective kMtl4SerializeLine{"DXMT_MTL4_SERIALIZE", [] {
  if (mtl4SerializeInvalid())
    return std::string("invalid");
  if (!mtl4SerializeParts())
    return std::string("0");
  if (g_serialize_failed.load(std::memory_order_relaxed))
    return std::string("failed");
  return metal4Active() ? serializePartNames(mtl4SerializeParts()) : std::string("unused");
}};
const uint32_t &
serializeValue() {
  static const uint32_t value = kMtl4Serialize();
  return value;
}
} // namespace

bool
metalfxSpatialSwapchain() {
  return kMetalfxSpatialSwapchain();
}

bool
mtl4TimestampReuse() {
  static const bool on = kMtl4TimestampReuse();
  return on;
}

bool
mtl4PresentMetal3() {
  static const bool on = kMtl4Present() == "mtl3";
  return on;
}

bool
mtl4ShownWaitWrite() {
  // gw2 (#382, #384): DXMT_MTL4_SERIALIZE's `present` part orders the next frame after each Metal 3
  // present, as `next` does
  static const bool on = shownWaitWriteInEffect(kMtl4ShownWait() == "write", mtl4PresentMetal3(), mtl4SerializeParts());
  return on;
}

bool
mtl4PresentFences() {
  static const bool on = kMtl4PresentFences();
  return on;
}

const char *
mtl4PresentFencesState() {
  if (!mtl4PresentFences())
    return "0";
  return mtl4PresentMetal3() && metal4Active() ? "1" : "unused";
}

bool
mtl4RenderFenceAllStages() {
  static const bool on = kMtl4RenderFenceAllStages();
  return on;
}

uint32_t
mtl4SerializeParts() {
  return serializeValue() & kSerializeAll;
}

bool
mtl4SerializeInvalid() {
  return serializeValue() & kSerializeInvalid;
}

std::string
mtl4SerializeRequested() {
  return kMtl4Serialize.requested();
}

void
mtl4SerializeFailed() {
  g_serialize_failed.store(true, std::memory_order_relaxed);
}

bool
mtl4AllocatorPool() {
  return kMtl4AllocatorPool();
}

bool
metal4Requested() {
  // gw2 (#32): on by default (2026-11-04); =0 restores Metal 3 exactly
  static const bool on = env::getEnvVar("DXMT_METAL4") != "0";
  return on;
}

bool
metal4Active() {
  return g_metal4.load(std::memory_order_acquire) == Metal4::On;
}

const char *
metal4State() {
  switch (g_metal4.load(std::memory_order_acquire)) {
  case Metal4::On:
    return "1";
  case Metal4::Unsupported:
    return "unsupported";
  default:
    return "0";
  }
}

void
metal4AttachQueue(WMT::Device device) {
  static std::mutex mutex;
  std::lock_guard lock(mutex);
  if (g_metal4.load(std::memory_order_relaxed) != Metal4::Unset)
    return;
  if (!metal4Requested()) {
    g_metal4.store(Metal4::Off, std::memory_order_release); // today's path: no call, no line
    return;
  }
  auto support = device.metal4Support();
  if (support != WMTMetal4Supported) {
    g_metal4.store(Metal4::Unsupported, std::memory_order_release);
    Logger::warn(std::format("Metal 4: unavailable ({}), staying on Metal 3", supportReason(support)));
    return;
  }
  if (metalfxSpatialSwapchain()) {
    g_metal4.store(Metal4::Unsupported, std::memory_order_release);
    Logger::warn("Metal 4: DXMT_METALFX_SPATIAL_SWAPCHAIN=1: MetalFX upscaling stays on Metal 3, staying on Metal 3");
    return;
  }
  if (!lifetime::keepUntilRetired()) {
    g_metal4.store(Metal4::Unsupported, std::memory_order_release);
    Logger::warn("Metal 4: needs DXMT_UNRETAINED=1 (the default): Metal 4 command buffers retain nothing, so the "
                 "chunk must hold what it uses; staying on Metal 3");
    return;
  }
  if (!residencyActive()) {
    g_metal4.store(Metal4::Unsupported, std::memory_order_release);
    Logger::warn(std::format(
        "Metal 4: needs the residency set (DXMT_RESIDENCY_SET={}: Metal 4 encoders have no useResource), staying "
        "on Metal 3",
        residencySetState()
    ));
    return;
  }
  g_metal4.store(Metal4::On, std::memory_order_release);
}

void
metal4Failed(const char *what) {
  g_metal4.store(Metal4::Unsupported, std::memory_order_release);
  Logger::warn(std::format("Metal 4: unavailable ({} failed), staying on Metal 3", what));
}

void
metal4Untested(const char *what) {
  static std::mutex mutex;
  static std::vector<std::string> seen;
  std::lock_guard lock(mutex);
  if (std::find(seen.begin(), seen.end(), what) != seen.end())
    return;
  seen.emplace_back(what);
  Logger::warn(std::format("Metal 4: {} run on the Metal 4 path through the packet replay, untested there", what));
}

} // namespace dxmt::gw2
