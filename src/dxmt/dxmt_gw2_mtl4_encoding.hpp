#pragma once

// gw2 (#32 part 3): a chunk's Metal 4 encoding, shaped like the WMT::CommandBuffer that
// ArgumentEncodingContext::flushCommands encodes into on Metal 3, so one templated flushCommands
// serves both.
//
// - Command buffers begin when an encoder needs one (Mtl4Queue::begin, on the chunk slot's
//   allocator) and are committed at a queue-level event (a Metal 4 queue signals and waits between
//   commits, not inside a command buffer), at the present split, and at the end of the chunk.
// - Every encoder replays today's packets (src/winemetal/unix/mtl4.c) through one binding state:
//   the queue's argument tables for its kind (render: vertex, fragment, object, mesh; compute: one;
//   blit: none), the chunk slot's residency set, and a bytes arena from the argument-buffer ring
//   for Set*Bytes (at least 64 KB free before each encoder; a replay that fills it stops at the
//   Set*Bytes that didn't fit and resumes with a new arena; the ring frees them after the chunk).
//   gw2 (#153): an arena in the device's residency set stays out of the chunk's
//   (WMT_MTL4_BYTES_RESIDENT).
// - The binding state's counters go to the METAL4 section when the chunk is done.
// - gw2 (#382, #384), DXMT_MTL4_SERIALIZE's parts (the queue's serialParts()): `barriers`, every
//   encoder begins with a queue barrier from all stages to all stages with device visibility (`exec`:
//   the same without); `stages`, every render fence wait and update covers all render stages
//   (Mtl4RenderEncoder); `relays`, a blit encoder that updates a fence with no blit command of its own
//   copies 4 bytes first (Mtl4BlitEncoder); `present`, counted where the next frame waits for a Metal 3
//   present.

#include "Metal4.hpp"
#include "dxmt_gw2_mtl4_queue.hpp"
#include <cstdint>
#include <functional>
#include <utility>
#include <vector>

namespace dxmt::gw2 {

// gw2 (#384): a render encoder as Mtl4Encoding gives it out. With DXMT_MTL4_RENDER_FENCE_ALL_STAGES=1
// or DXMT_MTL4_SERIALIZE's `stages` (all_stages), a fence wait holds every render stage of the pass
// and an update follows all of them, where DXMT asks for pre-raster or fragment. Only
// DXMT_MTL4_SERIALIZE's `stages` sets count_stages (METAL4 serialize=stages).
class Mtl4RenderEncoder : public WMT::MTL4RenderCommandEncoder {
public:
  static constexpr WMTRenderStages kAllStages = WMTRenderStages(
      WMTRenderStageVertex | WMTRenderStageFragment | WMTRenderStageTile | WMTRenderStageObject | WMTRenderStageMesh
  );

  Mtl4RenderEncoder() = default;
  explicit Mtl4RenderEncoder(const WMT::MTL4RenderCommandEncoder &encoder) : WMT::MTL4RenderCommandEncoder(encoder) {}

  void
  waitForFence(WMT::Fence fence, WMTRenderStages before) {
    WMT::MTL4RenderCommandEncoder::waitForFence(fence, widen(before));
  }
  void
  updateFence(WMT::Fence fence, WMTRenderStages after) {
    WMT::MTL4RenderCommandEncoder::updateFence(fence, widen(after));
  }

  bool all_stages = false;
  bool count_stages = false;

private:
  WMTRenderStages widen(WMTRenderStages stages);
};

// gw2 (#384): a blit encoder (a Metal 4 compute encoder) as Mtl4Encoding gives it out. With
// DXMT_MTL4_SERIALIZE's `relays` (relays: the queue, relay_seq: the chunk), an encoder that updates a
// fence before any blit command of its own first copies the first of two words of its own into the
// second (Mtl4Queue::relayWord): the waits before it hold that copy, and the update follows its
// store, as Apple documents a fence wait and update. Fence-only encoders are the present's relay,
// MetalFX's begin and end, and the passes the Metal 4 path skips.
class Mtl4BlitEncoder : public WMT::MTL4BlitCommandEncoder {
public:
  Mtl4BlitEncoder() = default;
  explicit Mtl4BlitEncoder(const WMT::MTL4BlitCommandEncoder &encoder) : WMT::MTL4BlitCommandEncoder(encoder) {}

  void
  encodeCommands(const wmtcmd_blit_nop *cmd_head) {
    worked_ = worked_ || (cmd_head && (cmd_head->type != WMTBlitCommandNop || cmd_head->next.ptr));
    WMT::MTL4BlitCommandEncoder::encodeCommands(cmd_head);
  }
  void updateFence(WMT::Fence fence);

  Mtl4Queue *relays = nullptr;
  uint64_t relay_seq = 0;

private:
  bool worked_ = false;
};

class Mtl4Encoding {
public:
  // size bytes in a shared buffer that stays alive until the chunk retired
  struct Bytes {
    WMT::Buffer buffer;
    uint64_t offset;
    bool resident; // gw2 (#153): the device's residency set holds the buffer
  };
  using BytesAllocator = std::function<Bytes(uint64_t size)>;

  // gw2 (#375): `frame`, the chunk's, for DXMT_MTL4_RESIDENCY_AUDIT's lines
  Mtl4Encoding(Mtl4Queue &queue, uint64_t seq, BytesAllocator bytes, uint64_t frame = 0);
  ~Mtl4Encoding();

  Mtl4Encoding(const Mtl4Encoding &) = delete;
  Mtl4Encoding &operator=(const Mtl4Encoding &) = delete;

  // --- as WMT::CommandBuffer's
  // flags: WMTMtl4BindingState::flags for this encoder (WMT_MTL4_NO_ATTACHMENT_RESIDENCY: the
  // attachments stay out of the chunk's set; the present pass's drawable is in the layer's own set,
  // which its command buffer uses (gw2 #184); gw2 #153: other attachments in the device's)
  Mtl4RenderEncoder renderCommandEncoder(WMTRenderPassInfo &info, uint32_t flags = 0);
  WMT::MTL4ComputeCommandEncoder computeCommandEncoder(bool concurrent);
  Mtl4BlitEncoder blitCommandEncoder();
  // after the work committed so far (commits the open command buffer first)
  void encodeSignalEvent(WMT::Event event, uint64_t value);
  // before the work committed from now on (commits the open command buffer first)
  void encodeWaitForEvent(WMT::Event event, uint64_t value);
  // gw2 (#56): an MTL4FXSpatialScaler's work into the open command buffer, outside any encoder; color's
  // and output's memory go into the chunk's residency set
  void encodeSpatialScale(WMT::FXSpatialScaler scaler, WMT::Texture color, WMT::Texture output, WMT::Fence fence);

  // gw2 (#375): the open command buffer (begun if none is) uses `set` besides the queue's and the
  // chunk's (the layer's, for a Metal 4 present); the residency audit counts it
  void useResidencySet(WMT::ResidencySet set);

  // --- present (part 4)
  // the command buffers committed from now on wait for the drawable (the present pass's, and the
  // open one if there is one: it isn't committed yet)
  void waitForDrawable(WMT::MetalDrawable drawable);
  // commits the open command buffer (the present pass), then signals the drawable at the queue
  void signalDrawable(WMT::MetalDrawable drawable);

  // --- gw2 (#227): present through a Metal 3 command buffer (DXMT_MTL4_PRESENT=mtl3, the queue's
  // metal3Present()). In place of waitForDrawable, the pass, signalDrawable and the drawable's present:
  //   value = beginMetal3Present(present);  // present: a new, open Metal 3 command buffer
  //   the pass into `present` (Presenter::encodeCommands), and its present call
  //   commitMetal3Present(present, value);
  // begin commits the open command buffer, signals the queue's `frame` event at a new value at the
  // queue, and makes `present` wait for it; returns the value.
  uint64_t beginMetal3Present(WMT::CommandBuffer present);
  // `present` signals `shown` at `value` and is committed; the chunk holds it (Mtl4Queue::wait waits
  // for it, retire lets it go), and the command buffers committed from now on wait for `shown`.
  // gw2 (#271): `wait` false (DXMT_MTL4_SHOWN_WAIT=write): they don't; waitShown places the wait later.
  void commitMetal3Present(WMT::CommandBuffer present, uint64_t value, bool wait = true);
  // gw2 (#271): commits the open command buffer; the command buffers committed from now on wait for
  // `shown` at `value`
  void waitShown(uint64_t value);

  Mtl4Queue &
  queue() {
    return queue_;
  }

  // --- the chunk
  // the chunk's position in flushCommands (2 x the encoders done), for the timestamp segments
  void
  setPosition(uint64_t position) {
    position_ = position;
  }
  // the open command buffer; begins one if none is open
  Mtl4Commit &open();
  // commits the open command buffer, if any
  void commitOpen();
  // gw2 (#154): at the chunk's end, for its timestamp readbacks (they read segments()): begins a
  // command buffer only if the chunk has none, or if a queue-level wait came after its last one (the
  // queries then read a time after the wait), so queries after the present read the present's.
  // `extra` (DXMT_MTL4_TIMESTAMP_REUSE=0): as open(), so a chunk whose last buffer is
  // committed commits an empty one after it, as before #154.
  void openForTimestamps(bool extra);

  // each command buffer begun, with the position it began at (timestamp estimates)
  struct Segment {
    const Mtl4Commit *commit;
    uint64_t begin;
  };
  const std::vector<Segment> &
  segments() const {
    return segments_;
  }

  WMTMtl4BindingState &
  state() {
    return state_;
  }

private:
  enum class Kind { Render, Compute, Blit };
  void prepare(Kind kind, uint32_t flags = 0);
  // a new bytes arena of at least `size` (the old one stays with the chunk until it retires)
  void newArena(uint64_t size);
  static void refill(void *context, WMTMtl4BindingState *state);
  // a new encoder's refill hook; gw2 (#382, #384), with `barriers` or `exec`: its queue barrier first
  template <typename Encoder> Encoder withRefill(Encoder encoder);

  Mtl4Queue &queue_;
  uint64_t seq_;
  BytesAllocator bytes_;
  uint64_t frame_; // gw2 (#375)
  uint64_t position_ = 0;
  std::vector<Segment> segments_;
  WMTMtl4BindingState state_{};
  uint32_t bytes_flags_ = 0; // gw2 (#153): WMT_MTL4_BYTES_RESIDENT for the current arena
  bool waited_ = false;      // gw2 (#154): a queue-level wait after the last command buffer began
};

} // namespace dxmt::gw2
