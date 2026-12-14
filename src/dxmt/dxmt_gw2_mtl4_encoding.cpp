#include "dxmt_gw2_mtl4_encoding.hpp"
#include <algorithm>
#include <cstring>

namespace dxmt::gw2 {

namespace {

// before each encoder, at least this much of the bytes arena is free; a new arena is this large
constexpr uint64_t kBytesReserve = 64 * 1024;
constexpr uint64_t kBytesArena = 256 * 1024;

} // namespace

Mtl4Encoding::Mtl4Encoding(Mtl4Queue &queue, uint64_t seq, BytesAllocator bytes, uint64_t frame) :
    queue_(queue),
    seq_(seq),
    bytes_(std::move(bytes)),
    frame_(frame) {
  if (queue_.observing())
    queue_.setFrame(seq, frame);
  state_.residency_set = queue_.residency(seq_).handle;
  if (auto *audit = queue_.audit()) // gw2 (#375)
    state_.audit.set(audit->log());
}

Mtl4Encoding::~Mtl4Encoding() {
  metal4EncodeCounters(state_);
}

Mtl4Commit &
Mtl4Encoding::open() {
  if (auto *commit = queue_.current(seq_))
    return *commit;
  auto &commit = queue_.begin(seq_);
  segments_.push_back({&commit, position_});
  waited_ = false;
  return commit;
}

void
Mtl4Encoding::commitOpen() {
  if (queue_.current(seq_))
    queue_.commit(seq_);
}

void
Mtl4Encoding::openForTimestamps(bool extra) {
  if (extra || segments_.empty() || waited_)
    open();
}

void
Mtl4Encoding::prepare(Kind kind, uint32_t flags) {
  // a new encoder binds nothing yet (as on Metal 3): no buffer for a Set*BufferOffset to move in
  std::memset(state_.buffer_base, 0, sizeof(state_.buffer_base));
  auto &tables = queue_.tables();
  for (auto &table : state_.tables)
    table = NULL_OBJECT_HANDLE;
  if (kind == Kind::Render) {
    state_.tables[WMTMtl4TableVertex] = tables.vertex.handle;
    state_.tables[WMTMtl4TableFragment] = tables.fragment.handle;
    state_.tables[WMTMtl4TableObject] = tables.object.handle;
    state_.tables[WMTMtl4TableMesh] = tables.mesh.handle;
  } else if (kind == Kind::Compute) {
    state_.tables[WMTMtl4TableCompute] = tables.compute.handle;
  }
  state_.flags = flags | bytes_flags_;
  if (state_.bytes_end - state_.bytes_offset < kBytesReserve)
    newArena(kBytesArena);
  if (auto *audit = queue_.audit()) // gw2 (#375)
    audit->encoder(seq_, frame_, unsigned(kind));
}

void
Mtl4Encoding::newArena(uint64_t size) {
  size = std::max(size, kBytesArena);
  auto bytes = bytes_(size);
  state_.bytes_buffer = bytes.buffer.handle;
  state_.bytes_offset = bytes.offset;
  state_.bytes_end = bytes.offset + size;
  bytes_flags_ = bytes.resident ? WMT_MTL4_BYTES_RESIDENT : 0; // gw2 (#153)
  state_.flags = (state_.flags & ~WMT_MTL4_BYTES_RESIDENT) | bytes_flags_;
}

void
Mtl4Encoding::refill(void *context, WMTMtl4BindingState *state) {
  auto *self = static_cast<Mtl4Encoding *>(context);
  self->newArena(state->bytes_needed);
}

template <typename Encoder>
Encoder
Mtl4Encoding::withRefill(Encoder encoder) {
  encoder.refill = &Mtl4Encoding::refill;
  encoder.refill_context = this;
  // gw2 (#382, #384): DXMT_MTL4_SERIALIZE's `barriers`: nothing of the encoder starts before everything
  // the queue ran before it finished, its writes visible to the device; `exec`: the same, no flush
  const uint32_t parts = queue_.serialParts();
  if ((parts & (kSerializeBarriers | kSerializeExec)) && encoder.handle) {
    const bool flush = parts & kSerializeBarriers;
    encoder.barrier(WMTMtl4BarrierAfterQueue, WMTStageAll, WMTStageAll,
                    flush ? WMTMtl4VisibilityDevice : WMTMtl4VisibilityNone);
    metal4SerialCount(flush ? kSerializeBarriers : kSerializeExec);
  }
  return encoder;
}

Mtl4RenderEncoder
Mtl4Encoding::renderCommandEncoder(WMTRenderPassInfo &info, uint32_t flags) {
  auto &commit = open();
  prepare(Kind::Render, flags);
  Mtl4RenderEncoder encoder(withRefill(WMT::MTL4CommandBuffer{commit.cmdbuf.handle}.renderCommandEncoder(info, &state_)));
  // gw2 (#384): DXMT_MTL4_RENDER_FENCE_ALL_STAGES=1 (no serialize counter) or DXMT_MTL4_SERIALIZE's `stages`
  const bool serial_stages = (queue_.serialParts() & kSerializeStages) != 0;
  encoder.all_stages = queue_.renderFenceAllStages() || serial_stages;
  encoder.count_stages = serial_stages;
  return encoder;
}

WMT::MTL4ComputeCommandEncoder
Mtl4Encoding::computeCommandEncoder(bool) {
  // a Metal 4 compute encoder's dispatches may run concurrently, as DXMT's concurrent Metal 3 ones
  auto &commit = open();
  prepare(Kind::Compute);
  return withRefill(WMT::MTL4CommandBuffer{commit.cmdbuf.handle}.computeCommandEncoder(&state_));
}

Mtl4BlitEncoder
Mtl4Encoding::blitCommandEncoder() {
  auto &commit = open();
  prepare(Kind::Blit);
  WMT::MTL4BlitCommandEncoder encoder;
  encoder.handle = MTL4CommandBuffer_computeCommandEncoder(commit.cmdbuf.handle, &state_);
  encoder.state = &state_;
  Mtl4BlitEncoder blit(withRefill(encoder));
  if (queue_.serialParts() & kSerializeRelays) { // gw2 (#384)
    blit.relays = &queue_;
    blit.relay_seq = seq_;
  }
  return blit;
}

// gw2 (#384)
WMTRenderStages
Mtl4RenderEncoder::widen(WMTRenderStages stages) {
  if (!all_stages || stages == kAllStages)
    return stages;
  if (count_stages)
    metal4SerialCount(kSerializeStages);
  return kAllStages;
}

// gw2 (#384)
void
Mtl4BlitEncoder::updateFence(WMT::Fence fence) {
  // without a buffer from Metal, no copy (and no count)
  auto word = relays && !worked_ ? relays->relayWord(relay_seq) : Mtl4Queue::RelayWord{};
  if (word.buffer.handle) {
    wmtcmd_blit_copy_from_buffer_to_buffer copy{};
    copy.type = WMTBlitCommandCopyFromBufferToBuffer;
    copy.next.set(nullptr);
    copy.src = word.buffer.handle;
    copy.src_offset = word.offset;
    copy.dst = word.buffer.handle;
    copy.dst_offset = word.offset + 4;
    copy.copy_length = 4;
    WMT::MTL4BlitCommandEncoder::encodeCommands((const wmtcmd_blit_nop *)&copy);
    worked_ = true;
    metal4SerialCount(kSerializeRelays);
  }
  WMT::MTL4BlitCommandEncoder::updateFence(fence);
}

void
Mtl4Encoding::encodeSignalEvent(WMT::Event event, uint64_t value) {
  commitOpen();
  queue_.signalEvent(event, value);
}

void
Mtl4Encoding::encodeWaitForEvent(WMT::Event event, uint64_t value) {
  commitOpen();
  queue_.waitForEvent(event, value);
  waited_ = true; // gw2 (#154)
}

void
Mtl4Encoding::encodeSpatialScale(WMT::FXSpatialScaler scaler, WMT::Texture color, WMT::Texture output, WMT::Fence fence) {
  auto &commit = open();
  WMT::MTL4CommandBuffer{commit.cmdbuf.handle}.encodeSpatialScale(
      scaler, color, output, fence, WMT::ResidencySet{state_.residency_set}
  );
}

void
Mtl4Encoding::useResidencySet(WMT::ResidencySet set) {
  open();
  queue_.useResidencySet(seq_, set);
}

void
Mtl4Encoding::waitForDrawable(WMT::MetalDrawable drawable) {
  if (!queue_.removed())
    queue_.queue().waitForDrawable(drawable);
}

void
Mtl4Encoding::signalDrawable(WMT::MetalDrawable drawable) {
  commitOpen();
  if (!queue_.removed())
    queue_.queue().signalDrawable(drawable);
}

uint64_t
Mtl4Encoding::beginMetal3Present(WMT::CommandBuffer present) {
  uint64_t value = queue_.nextMetal3PresentValue();
  encodeSignalEvent(queue_.frameEvent(), value); // after every commit so far: the frame's work
  present.encodeWaitForEvent(queue_.frameEvent(), value);
  return value;
}

void
Mtl4Encoding::commitMetal3Present(WMT::CommandBuffer present, uint64_t value, bool wait) {
  present.encodeSignalEvent(queue_.shownEvent(), value);
  if (queue_.observing())
    queue_.addMetal3Present(seq_, present, value);
  if (!queue_.removed())
    present.commit();
  if (!queue_.observing())
    queue_.addMetal3Present(seq_, present, value);
  // nothing is open here (the pass went into `present`): this commits nothing
  if (wait) {
    encodeWaitForEvent(queue_.shownEvent(), value);
    if (queue_.serialParts() & kSerializePresent) // gw2 (#384): DXMT_MTL4_SERIALIZE's `present`
      metal4SerialCount(kSerializePresent);
  }
}

void
Mtl4Encoding::waitShown(uint64_t value) {
  encodeWaitForEvent(queue_.shownEvent(), value);
}

} // namespace dxmt::gw2
