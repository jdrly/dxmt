// gw2-test: pure
// gw2-build: clang++ -std=c++20 -Wall -Wextra -Itests/gw2/shim -Isrc/dxmt -Isrc/util -Isrc/winemetal tests/gw2/ring_residency_test.cpp -o $OUT
//
// gw2 (#418): unit test for GpuPrivateBufferBlockAllocator and StagingBufferBlockAllocator
// device-residency lifecycle (add on allocate, single remove on move + destroy, off when disabled)
// and WMTBlitFlags operand marking. No Metal.

#include "dxmt_ring_bump_allocator.hpp"
#include <cassert>
#include <cstdint>
#include <unordered_map>

namespace {
bool g_mtl4_device_residency = true;
uint64_t g_next_handle = 100;
std::unordered_map<obj_handle_t, uint64_t> g_resident;
uint64_t g_adds = 0, g_removes = 0, g_freed = 0;
} // namespace

extern "C" {
void
NSObject_retain(obj_handle_t) {}
void
NSObject_release(obj_handle_t) {}
obj_handle_t
MTLDevice_newBuffer(obj_handle_t, struct WMTBufferInfo *info) {
  obj_handle_t h = ++g_next_handle;
  info->gpu_address = h * 0x1000ull;
  return h;
}
}

namespace dxmt::gw2 {
std::atomic<bool> g_residency_audit{false};
void
residencyAuditDeviceSetSlow(const obj_handle_t *, uint32_t, bool) {}
void
residencyAuditFreedSlow(const obj_handle_t *, uint32_t) {
  g_freed++;
}
void
residencyAuditReusedSlow(const char *, const obj_handle_t *, uint32_t) {}
bool
mtl4DeviceResidency() {
  return g_mtl4_device_residency;
}
bool
residencyAdd(WMT::Device, const obj_handle_t *allocations, uint32_t count, uint64_t bytes) {
  for (uint32_t i = 0; i < count; ++i) {
    if (allocations[i]) {
      assert(!g_resident.count(allocations[i]));
      g_resident[allocations[i]] = bytes;
      g_adds++;
    }
  }
  return true;
}
void
residencyRemove(const obj_handle_t *allocations, uint32_t count, uint64_t bytes, bool) {
  for (uint32_t i = 0; i < count; ++i) {
    if (allocations[i]) {
      auto it = g_resident.find(allocations[i]);
      assert(it != g_resident.end() && it->second == bytes);
      g_resident.erase(it);
      g_removes++;
    }
  }
}
} // namespace dxmt::gw2

using namespace dxmt;

int
main() {
  WMT::Device dev{1};

  // GpuPrivateBufferBlockAllocator with gw2_resident = true: add on allocate, move without double-remove, remove on free.
  {
    RingBumpState<GpuPrivateBufferBlockAllocator, 4096> ring({dev, WMTResourceStorageModePrivate, true});
    auto [b1, off1] = ring.allocate(1, 0, 1024, 256);
    assert(off1 == 0 && b1.gw2_resident_bytes == 4096);
    assert(g_adds == 1 && g_removes == 0 && g_resident.size() == 1);
    auto [b2, off2] = ring.allocate(2, 0, 8192, 256); // adhoc > BlockSize triggers move/push + second block
    assert(off2 == 0 && b2.gw2_resident_bytes == 8192);
    assert(g_adds == 2 && g_removes == 0 && g_resident.size() == 2);
    ring.free_blocks(2); // expires nothing (only adhoc behind front? front is seq 1, not expired yet)
    ring.free_blocks(~0ull); // expires all blocks
    assert(g_adds == 2 && g_removes == 2 && g_resident.empty());
  }

  // Direct move test on GpuPrivateBufferBlockAllocator::Block.
  {
    GpuPrivateBufferBlockAllocator alloc(dev, WMTResourceStorageModePrivate, true);
    auto moved_from = alloc.allocate(2048);
    assert(moved_from.gw2_resident_bytes == 2048 && g_resident.size() == 1);
    auto moved_to = std::move(moved_from);
    assert(moved_from.gw2_resident_bytes == 0 && moved_to.gw2_resident_bytes == 2048);
  }
  assert(g_adds == 3 && g_removes == 3 && g_resident.empty());

  // StagingBufferBlockAllocator with gw2_resident = true (placed_buffer = false, as staging_allocator).
  {
    RingBumpState<StagingBufferBlockAllocator, 4096> ring({dev, WMTResourceStorageModeManaged, false, true});
    auto [b, off] = ring.allocate(1, 0, 512, 16);
    assert(off == 0 && b.gw2_resident_bytes == 4096);
    assert(g_adds == 4 && g_removes == 3 && g_resident.size() == 1);
    ring.free_blocks(~0ull);
    assert(g_adds == 4 && g_removes == 4 && g_resident.empty());
  }

  // Disabled via gw2_resident = false or mtl4DeviceResidency() = false.
  {
    GpuPrivateBufferBlockAllocator off_flag(dev, WMTResourceStorageModePrivate, false);
    auto b1 = off_flag.allocate(1024);
    assert(b1.gw2_resident_bytes == 0 && g_adds == 4);

    g_mtl4_device_residency = false;
    GpuPrivateBufferBlockAllocator off_res(dev, WMTResourceStorageModePrivate, true);
    auto b2 = off_res.allocate(1024);
    assert(b2.gw2_resident_bytes == 0 && g_adds == 4);
    StagingBufferBlockAllocator off_staging(dev, WMTResourceStorageModeManaged, false, true);
    auto b3 = off_staging.allocate(1024);
    assert(b3.gw2_resident_bytes == 0 && g_adds == 4);
  }

  // WMTBlitFlags: off always returns 0; on marks src/dst/both independently.
  assert(WMTBlitFlags(false, true, true) == 0);
  assert(WMTBlitFlags(true, false, false) == 0);
  assert(WMTBlitFlags(true, true, false) == WMT_CMD_BLIT_SRC_RESIDENT);
  assert(WMTBlitFlags(true, false, true) == WMT_CMD_BLIT_DST_RESIDENT);
  assert(WMTBlitFlags(true, true, true) == WMT_CMD_RESIDENT);
  return 0;
}
