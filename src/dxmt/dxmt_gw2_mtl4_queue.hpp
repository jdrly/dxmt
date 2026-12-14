#pragma once

// gw2 (#32): Metal 4 submission for a DXMT command queue (DXMT_METAL4=1, jdrly/dxmt #32 part 2).
//
// - One MTL4CommandQueue, with the device's residency set attached (Metal 4 has no useResource).
// - Command allocators from a pool (gw2 #204, the default): a chunk takes one from the queue's pool
//   at its first begin(), its command buffers take their memory from it, and the finish thread resets
//   it when it retires the chunk, after the GPU completed every buffer of it; retire() gives it back.
//   The pool makes an allocator only when it has none idle and keeps at most kIdleAllocators idle
//   (one more is released). With DXMT_MTL4_ALLOCATOR_POOL=0 (Mtl4Queue's allocator_pool false), one
//   MTL4CommandAllocator per chunk slot (the ring's size, 32), made with the queue and reset
//   the same way.
// - A chunk commits one command buffer, or several (the present split commits the frame before
//   nextDrawable and the present pass gets its own, and queue-level events commit as well). Each commit carries its own
//   MTL4CommitOptions feedback (GPU start and end, error), written into an Mtl4Commit record, and
//   raises the queue's shared event to the commit's value once written. The finish thread waits on
//   that event instead of waitUntilCompleted.
// - Each slot also has a residency set of its own (part 3): the replays put every allocation the
//   chunk's packets name directly into it (Metal 4 makes nothing resident by itself), except what the
//   device's set holds (gw2 #153), and it is committed, used and emptied only while it has
//   allocations. With DXMT_MTL4_DEVICE_RESIDENCY=0 it gets every allocation, each commit commits it,
//   the command buffer uses it and retire() empties it.
// - Command buffers and records are recycled (an MTL4CommandBuffer is reusable after completion).
// - gw2 (#227), DXMT_MTL4_PRESENT=mtl3: the present goes through a Metal 3 command buffer of the
//   command queue's MTLCommandQueue (Mtl4Encoding::beginMetal3Present). Two shared events order the
//   queues: this queue signals `frame` after the frame's commits, the Metal 3 buffer waits for it and
//   signals `shown` after the present pass, and this queue waits for `shown` before its first commit
//   that writes the presented texture (gw2 #271, the default since #332), or with
//   DXMT_MTL4_SHOWN_WAIT=next before its next commit.
//   The Metal 3 buffer belongs to its chunk's slot: wait() waits for it, retire() lets it go.
//
// Threads: begin/commit/waitForEvent/signalEvent on the encode thread, for the chunk being encoded;
// wait/retire on the finish thread, for the oldest chunk not retired; waitIdle at teardown, once
// both have stopped. The queue's existing chunk handshake (ready_for_commit, chunk_ongoing) orders
// a slot's use between them.
//
// The METAL4 section (2 s, with DXMT_STATS): commits= buffers=<per chunk, max> allocmb=<largest
// allocator at reset> allocators=<alive now> allocheld=<their sizes at their last reset, MB>
// slow=<chunks the finish thread waited for over 1 s> errors=. gw2 (#382, #384), with DXMT_MTL4_SERIALIZE:
// serialize=<part>:<n>,... for each part on: barriers and exec, the queue barriers (one per encoder);
// waits (split), the commits that waited for the one before; present, the Metal 3 presents the next
// frame waited for right after; relays, the copies fence-only encoders made; stages, the render fence
// waits and updates widened to all stages.

#include "Metal4.hpp"
#include "dxmt_gw2_device_loss.hpp"
#include "dxmt_gw2_serialize.hpp"
#include "dxmt_gw2_shown_wait.hpp"
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace dxmt::gw2 {

// One Metal 4 command buffer of a chunk and what its commit's feedback handler writes. Its address
// is stable from begin() until retire() of its chunk.
struct RunFeedback : WMTMtl4CommitFeedback {
  RunFeedback *previous = nullptr;
  uint64_t allocations = 0, bytes = 0, reset = 0;
  bool used = false;
};

struct Mtl4Commit {
  WMT::Reference<WMT::MTL4CommandBuffer> cmdbuf;
  RunFeedback feedback{};
  uint64_t value = 0; // the queue event's value once the feedback is written; 0 = not committed

  bool
  done() const {
    return __atomic_load_n(&feedback.done, __ATOMIC_ACQUIRE) != 0;
  }

  // after done(): the GPU times in ns (CACurrentMediaTime's clock, as Metal 3's gpuStartTime), 0 if
  // Metal gave none
  uint64_t
  gpuStartNs() const {
    return feedback.gpu_start > 0 ? uint64_t(feedback.gpu_start * 1e9) : 0;
  }
  uint64_t
  gpuEndNs() const {
    return feedback.gpu_end > 0 ? uint64_t(feedback.gpu_end * 1e9) : 0;
  }
  // after done(): the commit's error, or null
  WMT::Error
  error() const {
    return WMT::Error{feedback.error};
  }
};

// The argument tables a queue's Metal 4 encoders bind, one per stage (part 3). Created with the
// queue and reused by every encoder on the encode thread: Metal 4 snapshots a table at each draw
// and dispatch.
struct Mtl4Tables {
  WMT::Reference<WMT::MTL4ArgumentTable> vertex, fragment, object, mesh, compute;
};

// gw2 (#375): DXMT_MTL4_RESIDENCY_AUDIT's checks (dxmt_gw2_residency_audit.cpp). A queue has one only
// with the switch on (setAudit); with none, the queue and the encoding skip every call below.
class Mtl4Audit {
public:
  virtual ~Mtl4Audit() = default;
  // encode thread: what the encoding's binding state points at (WMTMtl4BindingState::audit)
  virtual WMTMtl4AuditLog *log() = 0;
  // encode thread: chunk `seq` of `frame` begins its next encoder (0 render, 1 compute, 2 blit); the
  // audit numbers it in the log
  virtual void encoder(uint64_t seq, uint64_t frame, unsigned kind) = 0;
  // encode thread, Mtl4Queue::commit, after the sets' commits and before the queue commit: the log's
  // allocations, of chunk `seq`'s command buffer `buffer` (1: its first), which uses `chunk_set` and
  // `extra_set` (0: none) besides the queue's and is committed at `value` of `event`
  virtual void beforeCommit(
      uint64_t seq, unsigned buffer, obj_handle_t chunk_set, obj_handle_t extra_set, uint64_t value,
      obj_handle_t event
  ) = 0;
  // a command allocator found in use: `what`, chunk `seq`'s command buffer `buffer` of `buffers`
  // (0: none in particular), its value and the queue event's
  virtual void allocator(
      const char *what, uint64_t seq, unsigned buffer, unsigned buffers, uint64_t value, uint64_t reached
  ) = 0;
};

// part 3: a chunk's binding-state counters, into the METAL4 section (encode thread)
void metal4EncodeCounters(const WMTMtl4BindingState &state);
// gw2 (#382, #384), with DXMT_MTL4_SERIALIZE's part `part` (a SerializePart bit) on, encode thread: `n`
// more of what it adds (METAL4 serialize=<part>:<n>,...)
void metal4SerialCount(uint32_t part, uint64_t n = 1);

// gw2 (#271): DXMT_MTL4_SHOWN_WAIT=write is in effect on a queue: METAL4 gets its shown field
void metal4ShownWaitInUse();
// gw2 (#271), with DXMT_STATS and DXMT_MTL4_SHOWN_WAIT=write, encode thread: a Metal 3 present whose
// wait for `shown` was left to a later write (METAL4 shown deferred); that wait placed before the
// chunk's encoder `index` of `count` (shown waited and at)
void metal4ShownDeferred();
void metal4ShownWaited(unsigned index, unsigned count);

class Mtl4Queue {
public:
  // gw2 (#204): the most allocators the pool keeps idle (DXMT_MTL4_ALLOCATOR_POOL=1)
  static constexpr size_t kIdleAllocators = 8;

  // `slots`: the chunk ring's size. `allocator_pool`: gw2 (#204), DXMT_MTL4_ALLOCATOR_POOL=1 (the
  // caller reads it once per queue). Check the result with valid().
  Mtl4Queue(WMT::Device device, uint32_t slots, bool allocator_pool = false);
  ~Mtl4Queue();

  DeviceLoss *enableDeviceLoss(DeviceLoss::Log log, DeviceLoss::Clock::duration grace = std::chrono::seconds(5));
  void setDepth(std::atomic_uint64_t *depth) { depth_ = depth; }
  void setFrame(uint64_t seq, uint64_t frame) { slot(seq).frame = frame; }
  bool observing() const { return bool(loss_); }
  bool removed() { return loss_ && loss_->removed(); }
  DeviceLoss *loss() { return loss_ && !loss_->observe_only ? loss_.get() : nullptr; }
  bool waitCompletion(WMT::SharedEvent event, uint64_t seq, uint64_t value);
  void trackCompletion(WMT::SharedEvent event, uint64_t seq, uint64_t value) {
    completion_ = event;
    last_seq_ = seq;
    last_completion_ = value;
  }

  Mtl4Queue(const Mtl4Queue &) = delete;
  Mtl4Queue &operator=(const Mtl4Queue &) = delete;

  // the queue, its event, every slot's allocator (with the pool: its first one) and the first
  // command buffers were created
  bool
  valid() const {
    return ready_;
  }

  WMT::MTL4CommandQueue
  queue() const {
    return queue_;
  }

  // gw2 (#204): this queue's command allocators alive now (the slots', in use and idle), and the sum
  // of their sizes at their last reset
  uint32_t
  allocators() const {
    return allocators_.load(std::memory_order_relaxed);
  }
  uint64_t
  allocatorBytes() const {
    return allocator_bytes_.load(std::memory_order_relaxed);
  }
  // The allocator chunk `seq`'s command buffers take their memory from; null with the pool before
  // its first begin() and after its retire()
  WMT::MTL4CommandAllocator
  allocator(uint64_t seq) {
    return slot(seq).allocator.ref;
  }

  // encode thread
  Mtl4Tables &
  tables() {
    return tables_;
  }

  // --- encode thread, chunk `seq`

  // Begins the chunk's next command buffer on its slot's allocator (the first of the chunk, or the
  // one after commit()). The record stays valid until retire(seq). gw2 (#204), with the pool: the
  // chunk's first begin() takes the allocator all of its command buffers use.
  Mtl4Commit &begin(uint64_t seq);

  // The command buffer begin() opened, or null if none is open.
  Mtl4Commit *
  current(uint64_t seq) {
    return slot(seq).open;
  }

  // Ends and commits the open command buffer of chunk `seq`, with its feedback; before that, the
  // device set's and the slot set's pending changes are committed and the command buffer uses the
  // slot's set (gw2 #153, DXMT_MTL4_DEVICE_RESIDENCY=1: if it has allocations).
  void commit(uint64_t seq);
  void flightPresent(uint64_t seq, bool on_metal3);

  // gw2 (#375): DXMT_MTL4_RESIDENCY_AUDIT, before the first chunk; null with it off
  void
  setAudit(std::unique_ptr<Mtl4Audit> audit) {
    audit_ = std::move(audit);
  }
  Mtl4Audit *
  audit() {
    return audit_.get();
  }
  // gw2 (#375): chunk `seq`'s open command buffer uses `set` (the layer's, for a Metal 4 present)
  void useResidencySet(uint64_t seq, WMT::ResidencySet set);

  // gw2 (#384): DXMT_MTL4_RENDER_FENCE_ALL_STAGES=1, before the first chunk: every render pass
  // widens its fence waits and updates to Mtl4RenderEncoder::kAllStages, with no diagnostic warning
  // and no METAL4 serialize counter
  void
  enableRenderFenceAllStages() {
    render_fence_all_stages_ = true;
  }
  bool
  renderFenceAllStages() const {
    return render_fence_all_stages_;
  }

  // gw2 (#382, #384): DXMT_MTL4_SERIALIZE's parts (dxmt_gw2_serialize.hpp), before the first chunk.
  // `split` makes the event that orders commits: from then on every command buffer waits at the queue
  // for the one committed before it (commit). Mtl4Encoding applies `barriers`, `exec`, `relays` and
  // `stages` to its encoders, and `present` is the context's (mtl4ShownWaitWrite). Returns the parts
  // in effect: `split` is dropped if Metal gave no event, and the rest stay.
  uint32_t enableSerialize(uint32_t parts);
  uint32_t
  serialParts() const {
    return serial_parts_;
  }
  // gw2 (#384), `relays`, encode thread: the two words chunk `seq`'s next relay copies between (the
  // first into the second), in a buffer of its ring slot (shared storage) that retire() hands back
  // only once the GPU completed the chunk, so no two relays in flight share bytes. A chunk that needs
  // more words than the buffer has gets a larger one; the old one stays until the chunk retires.
  // `take` false: where the next one will copy, without using it (tests). A null buffer if Metal gave
  // none; the first such refusal on the queue logs an error with the chunk.
  struct RelayWord {
    WMT::Buffer buffer;
    uint64_t offset = 0;
  };
  RelayWord relayWord(uint64_t seq, bool take = true);
  static constexpr uint32_t kRelayWords = 64; // a slot's first buffer, in pairs of words

  // The residency set of chunk `seq`'s slot (WMTMtl4BindingState::residency_set)
  WMT::ResidencySet
  residency(uint64_t seq) {
    return slot(seq).residency;
  }

  // Queue-level event operations: they apply to the command buffers committed after (wait) or
  // before (signal) the call.
  void waitForEvent(WMT::Event event, uint64_t value);
  void signalEvent(WMT::Event event, uint64_t value);

  // --- gw2 (#227): DXMT_MTL4_PRESENT=mtl3

  // Before the first chunk: makes the `frame` and `shown` events. False if Metal gave none; the
  // present then stays Metal 4's.
  bool enableMetal3Present();
  bool
  metal3Present() const {
    return metal3_present_;
  }
  // encode thread: the value of the next Metal 3 present (both events reach it once per present)
  uint64_t
  nextMetal3PresentValue() {
    return ++metal3_value_;
  }
  WMT::SharedEvent
  frameEvent() const {
    return frame_event_;
  }
  WMT::SharedEvent
  shownEvent() const {
    return shown_event_;
  }
  // A committed Metal 3 present command buffer and the value it signals `shown` at
  struct Metal3Present {
    WMT::Reference<WMT::CommandBuffer> cmdbuf;
    uint64_t value = 0;
    RunFeedback *observation;
  };
  // encode thread: chunk `seq` committed `cmdbuf`; the slot holds it until retire(seq)
  void addMetal3Present(uint64_t seq, WMT::CommandBuffer cmdbuf, uint64_t value);
  // finish thread, after wait(seq): chunk `seq`'s Metal 3 present buffers, completed, in commit order
  const std::vector<Metal3Present> &
  metal3Presents(uint64_t seq) {
    return slot(seq).metal3;
  }

  // --- finish thread

  // Blocks until every command buffer chunk `seq` committed has completed and its feedback is
  // written; returns them in commit order (valid until retire(seq)). gw2 (#227): the chunk's Metal 3
  // present buffers are waited for first (metal3Presents).
  const std::vector<Mtl4Commit *> &wait(uint64_t seq);

  // After wait(seq), once nothing reads the records: releases their errors, resets the slot's
  // allocator, and recycles the command buffers. gw2 (#204), with the pool: the reset allocator goes
  // back to it, or is released if kIdleAllocators are idle.
  void retire(uint64_t seq);

  // --- teardown, both threads stopped

  // Blocks until every committed command buffer completed and its feedback is written.
  void waitIdle();

private:
  struct Allocator {
    WMT::Reference<WMT::MTL4CommandAllocator> ref;
    uint64_t bytes = 0; // its size at its last reset (allocatedSize)
    uint64_t reset_seq = 0;
    bool used = false;  // gw2 (#375), with the audit: a command buffer began on it since its last reset
  };
  struct Slot {
    RunFeedback *latest = nullptr;
    RunFeedback first_present{};
    std::vector<std::unique_ptr<RunFeedback>> more_presents;
    WMTResidencyTotals baseline{};
    uint64_t frame = 0, depth = 0;
    Slot() = default;
    Slot(Slot &&) = default;
    Allocator allocator; // gw2 (#204), with the pool: only from the chunk's first begin() to its retire()
    WMT::Reference<WMT::ResidencySet> residency;
    std::vector<Mtl4Commit *> commits; // committed, in order
    Mtl4Commit *open = nullptr;        // begun, not committed
    std::vector<Metal3Present> metal3; // gw2 (#227): committed Metal 3 presents, in order
    obj_handle_t extra_set = 0;        // gw2 (#375): a set the open command buffer uses directly
    uint64_t seq = 0;                  // gw2 (#375), with the audit: the chunk that began on it last
    // gw2 (#384), `relays`: the chunk's relay words (the last buffer is current; retire() keeps only
    // it), its capacity in pairs of words, and the pairs the chunk used of it
    std::vector<WMT::Reference<WMT::Buffer>> relay_words;
    uint32_t relay_capacity = 0, relay_used = 0;
  };

  Slot &
  slot(uint64_t seq) {
    return slots_[seq % slots_.size()];
  }

  Mtl4Commit *acquire();
  void recycle(Mtl4Commit *commit);
  // gw2 (#204)
  bool newAllocator(Allocator &allocator);
  void releaseAllocator(Allocator &allocator);
  Allocator takeAllocator();
  void giveBackAllocator(Allocator &allocator);
  void waitCommit(Mtl4Commit *commit, uint64_t seq);
  void waitMetal3(const Metal3Present &present);

  void noteCommit(uint64_t seq, RunFeedback &fb, uint64_t value);
  void reportRun();
  void flightComplete(const RunFeedback &fb, bool failed);
  std::atomic_uint64_t *depth_ = nullptr;
  std::once_flag reported_;
  std::unique_ptr<DeviceLoss> loss_;
  WMT::SharedEvent completion_{};
  uint64_t last_seq_ = 0, last_completion_ = 0;
  WMT::Device device_;
  // gw2 (#227)
  WMT::Reference<WMT::SharedEvent> frame_event_, shown_event_;
  WMT::Reference<WMT::SharedEvent> serial_event_; // gw2 (#382): reaches each commit's value on the GPU
  uint32_t serial_parts_ = 0;                     // gw2 (#384): DXMT_MTL4_SERIALIZE's parts in effect
  bool render_fence_all_stages_ = false;          // gw2 (#384): DXMT_MTL4_RENDER_FENCE_ALL_STAGES=1
  bool relay_failed_ = false;                     // gw2 (#384): encode thread, a relay buffer was refused
  ShownRepair shown_repair_; // gw2 (#316): finish thread, then waitIdle
  bool metal3_present_ = false;
  uint64_t metal3_value_ = 0; // encode thread
  WMT::Reference<WMT::MTL4CommandQueue> queue_;
  WMT::Reference<WMT::SharedEvent> event_;
  uint64_t next_value_ = 0; // encode thread; the last value committed
  std::atomic<uint64_t> committed_value_{0};
  std::vector<Slot> slots_;
  Mtl4Tables tables_;
  bool ready_ = false;
  bool allocator_pool_ = false; // gw2 (#204)
  std::unique_ptr<Mtl4Audit> audit_; // gw2 (#375)
  std::atomic<uint32_t> allocators_{0};
  std::atomic<uint64_t> allocator_bytes_{0};

  std::mutex pool_mutex_;
  std::vector<std::unique_ptr<Mtl4Commit>> records_; // every record, for stable addresses
  std::vector<Mtl4Commit *> free_;
  std::vector<Allocator> idle_allocators_; // gw2 (#204): the pool's, reset; at most kIdleAllocators
};

} // namespace dxmt::gw2
