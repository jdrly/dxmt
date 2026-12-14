#include "dxmt_gw2_mtl4_queue.hpp"
#include "dxmt_gw2_residency.hpp"
#include "dxmt_gw2_flight.hpp"
#include "dxmt_gw2_stats.hpp"
#include "log/log.hpp"
#include <algorithm>
#include <bit>
#include <cstdlib>
#include <format>
#include <iterator>
#include <thread>
#include <tuple>

namespace dxmt::gw2 {

namespace {

// METAL4 window totals (2 s); maxima reset with the window
std::atomic<uint64_t> g_commits{0}, g_max_buffers{0}, g_max_alloc_bytes{0}, g_slow{0}, g_errors{0};
// part 3: the replays' counters (WMTMtl4BindingState)
std::atomic<uint64_t> g_res_adds{0}, g_missed{0}, g_unsupported{0}, g_bytes_overflow{0}, g_blit_barriers{0};
std::atomic<bool> g_any{false};
// gw2 (#227): DXMT_MTL4_PRESENT in use, as METAL4 present= names it
std::atomic<const char *> g_present_name{"mtl4"};
// gw2 (#271): DXMT_MTL4_SHOWN_WAIT=write's presents with a deferred wait, the waits placed and their
// positions in their chunks (per mille of the chunk's encoders before the wait)
std::atomic<uint64_t> g_shown_deferred{0}, g_shown_waited{0}, g_shown_at_permille{0};
std::atomic<bool> g_shown_on{false};
// gw2 (#382, #384): DXMT_MTL4_SERIALIZE's parts, as the latest queue enabled them (every queue of a
// process gets the same from the switch), and what each added, by part bit
std::atomic<uint32_t> g_serial_parts{0};
std::atomic<uint64_t> g_serial[6]{};
static_assert(kSerializeAll == (1u << std::size(g_serial)) - 1);
// gw2 (#204): every queue's command allocators alive now, and their sizes at their last reset (not
// reset with the window)
std::atomic<uint64_t> g_allocators{0}, g_alloc_held_bytes{0};

void
atomicMax(std::atomic<uint64_t> &target, uint64_t value) {
  uint64_t seen = target.load(std::memory_order_relaxed);
  while (value > seen && !target.compare_exchange_weak(seen, value, std::memory_order_relaxed))
    ;
}

std::string
metal4Section(double, uint32_t) {
  if (!g_any.load(std::memory_order_relaxed))
    return {};
  // gw2 (#271): only with DXMT_MTL4_SHOWN_WAIT=write in effect
  std::string shown;
  if (g_shown_on.load(std::memory_order_relaxed)) {
    uint64_t waited = g_shown_waited.exchange(0, std::memory_order_relaxed);
    uint64_t at = g_shown_at_permille.exchange(0, std::memory_order_relaxed);
    shown = std::format(" shown=deferred:{},waited:{},at:{:.2f}", g_shown_deferred.exchange(0, std::memory_order_relaxed),
                        waited, waited ? at / 1000.0 / waited : 0.0);
  }
  // gw2 (#382, #384): each part on, by its name (`split`'s count is `waits`, as #382 named it)
  if (uint32_t parts = g_serial_parts.load(std::memory_order_relaxed)) {
    std::string fields;
    for (auto &entry : kSerializePartNames) {
      if (!(parts & entry.part))
        continue;
      uint64_t n = g_serial[std::countr_zero(uint32_t(entry.part))].exchange(0, std::memory_order_relaxed);
      fields += std::format("{}{}:{}", fields.empty() ? "" : ",", entry.part == kSerializeSplit ? "waits" : entry.name, n);
    }
    shown += " serialize=" + fields;
  }
  return std::format(
      "commits={} buffers={} allocmb={:.2f} allocators={} allocheld={:.2f} slow={} errors={} resadds={} missed={} "
      "unsupported={} bytesover={} blitbar={} present={}",
      g_commits.exchange(0, std::memory_order_relaxed), g_max_buffers.exchange(0, std::memory_order_relaxed),
      g_max_alloc_bytes.exchange(0, std::memory_order_relaxed) / 1e6, g_allocators.load(std::memory_order_relaxed),
      g_alloc_held_bytes.load(std::memory_order_relaxed) / 1e6, g_slow.exchange(0, std::memory_order_relaxed),
      g_errors.exchange(0, std::memory_order_relaxed), g_res_adds.exchange(0, std::memory_order_relaxed),
      g_missed.exchange(0, std::memory_order_relaxed), g_unsupported.exchange(0, std::memory_order_relaxed),
      g_bytes_overflow.exchange(0, std::memory_order_relaxed), g_blit_barriers.exchange(0, std::memory_order_relaxed),
      g_present_name.load(std::memory_order_relaxed)
  ) + shown;
}

SectionRegistrar s_metal4("METAL4", &metal4Section);

// part 3: buffers 31 (Metal's maximum, airconv's [[buffer(n)]] are below it), textures 32 (DXMT binds
// textures through argument buffers; direct ones are internal passes'), no samplers (the same)
WMT::Reference<WMT::MTL4ArgumentTable>
newTable(WMT::Device device) {
  WMTArgTableInfo info{};
  info.max_buffers = WMT_MTL4_MAX_BUFFERS;
  info.max_textures = WMT_MTL4_MAX_TEXTURES;
  info.max_samplers = 0;
  WMT::Error err;
  auto table = WMT::newArgumentTable(device, info, err);
  if (!table)
    Logger::warn(std::format(
        "Metal 4: newArgumentTable failed ({})", err ? err.description().getUTF8String() : std::string("no error")
    ));
  return table;
}

} // namespace

void
metal4EncodeCounters(const WMTMtl4BindingState &state) {
  if (!statsEnabled())
    return;
  g_res_adds.fetch_add(state.residency_adds, std::memory_order_relaxed);
  g_missed.fetch_add(state.use_resource_dropped, std::memory_order_relaxed);
  g_unsupported.fetch_add(state.unsupported, std::memory_order_relaxed);
  g_bytes_overflow.fetch_add(state.bytes_overflow, std::memory_order_relaxed);
  g_blit_barriers.fetch_add(state.blit_barriers, std::memory_order_relaxed);
}

void
metal4SerialCount(uint32_t part, uint64_t n) {
  if (statsEnabled() && part && part <= kSerializeAll)
    g_serial[std::countr_zero(part)].fetch_add(n, std::memory_order_relaxed);
}

void
metal4ShownWaitInUse() {
  g_shown_on.store(true, std::memory_order_relaxed);
}

void
metal4ShownDeferred() {
  if (statsEnabled())
    g_shown_deferred.fetch_add(1, std::memory_order_relaxed);
}

void
metal4ShownWaited(unsigned index, unsigned count) {
  if (!statsEnabled())
    return;
  g_shown_waited.fetch_add(1, std::memory_order_relaxed);
  g_shown_at_permille.fetch_add(count ? uint64_t(index) * 1000 / count : 0, std::memory_order_relaxed);
}

Mtl4Queue::Mtl4Queue(WMT::Device device, uint32_t slots, bool allocator_pool) :
    device_(device),
    allocator_pool_(allocator_pool) {
  queue_ = WMT::newMTL4CommandQueue(device);
  event_ = device.newSharedEvent();
  if (!queue_ || !event_)
    return;
  slots_.resize(slots);
  for (auto &slot : slots_) {
    if (!allocator_pool_ && !newAllocator(slot.allocator))
      return; // valid() is false
    WMT::Error err;
    slot.residency = device.newResidencySet(256, err);
    if (!slot.residency)
      return; // valid() is false
  }
  // gw2 (#204): the pool's first allocator, so a device that makes none fails here, while the
  // device can still stay on Metal 3
  if (allocator_pool_) {
    Allocator first;
    if (!newAllocator(first))
      return; // valid() is false
    idle_allocators_.push_back(std::move(first));
  }
  tables_.vertex = newTable(device);
  tables_.fragment = newTable(device);
  tables_.object = newTable(device);
  tables_.mesh = newTable(device);
  tables_.compute = newTable(device);
  if (!tables_.vertex || !tables_.fragment || !tables_.object || !tables_.mesh || !tables_.compute)
    return; // valid() is false
  // a command buffer per slot, and two spare for the present split: a failure here still leaves the
  // device on Metal 3 (nothing was committed yet); later ones are fatal (acquire)
  for (uint32_t i = 0; i < slots + 2; i++) {
    auto record = std::make_unique<Mtl4Commit>();
    record->cmdbuf = WMT::newMTL4CommandBuffer(device);
    if (!record->cmdbuf)
      return; // valid() is false
    free_.push_back(record.get());
    records_.push_back(std::move(record));
  }
  if (flight)
    enableDeviceLoss(nullptr);
  ready_ = true;
  g_any.store(true, std::memory_order_relaxed);
}

Mtl4Queue::~Mtl4Queue() {
  if (!removed())
    waitIdle();
  if (removed()) {
    loss_->diagnostic = {};
    new std::tuple(std::move(loss_), std::move(records_), std::move(slots_), std::move(tables_), std::move(queue_),
                   std::move(frame_event_), std::move(shown_event_), std::move(serial_event_), std::move(event_));
    return;
  }
  for (auto &slot : slots_) {
    for (auto *commit : slot.commits)
      if (commit->feedback.error)
        WMT::Object{commit->feedback.error}.release();
    slot.commits.clear();
    slot.open = nullptr; // begun, never committed: nothing of it runs
    if (slot.allocator.ref)
      releaseAllocator(slot.allocator); // nothing runs any more (waitIdle)
  }
  for (auto &allocator : idle_allocators_)
    releaseAllocator(allocator);
}

// gw2 (#204): the allocator counts follow every allocator made and released, with or without the pool
bool
Mtl4Queue::newAllocator(Allocator &allocator) {
  allocator.ref = WMT::newCommandAllocator(device_);
  allocator.bytes = 0;
  if (!allocator.ref)
    return false;
  allocators_.fetch_add(1, std::memory_order_relaxed);
  g_allocators.fetch_add(1, std::memory_order_relaxed);
  return true;
}

void
Mtl4Queue::releaseAllocator(Allocator &allocator) {
  allocators_.fetch_sub(1, std::memory_order_relaxed);
  g_allocators.fetch_sub(1, std::memory_order_relaxed);
  allocator_bytes_.fetch_sub(allocator.bytes, std::memory_order_relaxed);
  g_alloc_held_bytes.fetch_sub(allocator.bytes, std::memory_order_relaxed);
  allocator = {};
}

// gw2 (#204), encode thread, a chunk's first begin(): an idle allocator of the pool, or a new one
Mtl4Queue::Allocator
Mtl4Queue::takeAllocator() {
  {
    std::lock_guard lock(pool_mutex_);
    if (!idle_allocators_.empty()) {
      Allocator allocator = std::move(idle_allocators_.back());
      idle_allocators_.pop_back();
      return allocator;
    }
  }
  Allocator allocator;
  if (!newAllocator(allocator)) {
    // as acquire(): earlier chunks may still be on the GPU and this one can't be encoded
    Logger::err(std::format(
        "Metal 4: newCommandAllocator failed with {} allocators alive (DXMT_MTL4_ALLOCATOR_POOL=1); DXMT can't "
        "continue on Metal 4, aborting",
        allocators()
    ));
    std::abort();
  }
  return allocator;
}

// gw2 (#204), finish thread, retire(): `allocator` was reset after its chunk completed
void
Mtl4Queue::giveBackAllocator(Allocator &allocator) {
  {
    std::lock_guard lock(pool_mutex_);
    if (idle_allocators_.size() < kIdleAllocators) {
      idle_allocators_.push_back(std::move(allocator));
      allocator = {};
      return;
    }
  }
  releaseAllocator(allocator);
}

Mtl4Commit *
Mtl4Queue::acquire() {
  {
    std::lock_guard lock(pool_mutex_);
    if (!free_.empty()) {
      auto *commit = free_.back();
      free_.pop_back();
      return commit;
    }
  }
  auto record = std::make_unique<Mtl4Commit>();
  record->cmdbuf = WMT::newMTL4CommandBuffer(device_);
  if (!record->cmdbuf) {
    // Earlier chunks may still be on the GPU and this one can't be encoded or committed: stop the
    // process rather than commit nothing and wait for it, or free what the GPU still uses.
    Logger::err(std::format(
        "Metal 4: newCommandBuffer failed after {} command buffers; DXMT can't continue on Metal 4, aborting",
        records_.size()
    ));
    std::abort();
  }
  std::lock_guard lock(pool_mutex_);
  records_.push_back(std::move(record));
  return records_.back().get();
}

void
Mtl4Queue::recycle(Mtl4Commit *commit) {
  if (loss() && commit->feedback.error) {
    WMT::Object{commit->feedback.error}.release();
    commit->feedback.error = NULL_OBJECT_HANDLE;
    commit->cmdbuf = WMT::Reference<WMT::MTL4CommandBuffer>{};
    return;
  }
  if (commit->feedback.error)
    WMT::Object{commit->feedback.error}.release();
  commit->feedback = {};
  commit->value = 0;
  std::lock_guard lock(pool_mutex_);
  free_.push_back(commit);
}

Mtl4Commit &
Mtl4Queue::begin(uint64_t seq) {
  auto &s = slot(seq);
  assert(!s.open && "Metal 4: a command buffer of this chunk is still open");
  auto *commit = acquire();
  if (!s.allocator.ref)
    s.allocator = takeAllocator(); // gw2 (#204): with the pool, the chunk's first command buffer
  if (audit_) { // gw2 (#375): the chunk's first command buffer, on a slot or allocator still in use
    if (s.seq != seq) {
      if (!s.commits.empty()) {
        std::string what = "chunk " + std::to_string(seq) + " began on the ring slot and command allocator of a chunk "
                           "that hadn't retired";
        audit_->allocator(what.c_str(), s.seq, unsigned(s.commits.size()), unsigned(s.commits.size()),
                          s.commits.back()->value, event_.signaledValue());
      }
      else if (s.allocator.used)
        audit_->allocator("a chunk began on a command allocator that wasn't reset since its last use", seq, 0, 0, 0, 0);
      s.seq = seq;
    }
    s.allocator.used = true;
  }
  if (loss_)
    s.seq = seq;
  commit->cmdbuf.begin(s.allocator.ref);
  s.open = commit;
  return *commit;
}

DeviceLoss *
Mtl4Queue::enableDeviceLoss(DeviceLoss::Log log, DeviceLoss::Clock::duration grace) {
  assert(!loss_ || loss_->observe_only);
  loss_ = std::make_unique<DeviceLoss>(log, grace);
  loss_->shared.counters = uintptr_t(&residencyTotals);
  loss_->diagnostic = [this] { reportRun(); };
  return loss_.get();
}

void
Mtl4Queue::flightPresent(uint64_t seq, bool on_metal3) {
  if (flight) {
    auto &s = slot(seq);
    flight->record(on_metal3 ? FlightEvent::Present3 : FlightEvent::Present4, seq, s.frame,
                   s.latest ? s.latest->split + 1 : 1);
  }
}

void
Mtl4Queue::noteCommit(uint64_t seq, RunFeedback &fb, uint64_t value) {
  auto &s = slot(seq);
  fb.loss.set(&loss_->shared);
  fb.seq = seq;
  fb.value = value;
  fb.previous = s.latest;
  fb.split = fb.previous ? fb.previous->split + 1 : 1;
  if (!fb.previous) {
    s.baseline = WMTReadTotals(&residencyTotals);
    s.depth = depth_ ? depth_->load(std::memory_order_relaxed) : 0;
  }
  if (!fb.shown) {
    fb.bytes = s.allocator.bytes;
    fb.reset = s.allocator.reset_seq;
  }
  if (flight)
    flight->record(fb.shown ? FlightEvent::Commit3 : FlightEvent::Commit4, seq, s.frame, fb.split);
  __atomic_store_n(&s.latest, &fb, __ATOMIC_RELEASE);
}

void
Mtl4Queue::flightComplete(const RunFeedback &fb, bool failed) {
  if (failed) {
    auto &latch = loss_->shared.diagnostic;
    if (__atomic_load_n(&latch.state, __ATOMIC_ACQUIRE) == 3 &&
        latch.first.seq == fb.seq && latch.first.split == fb.split)
      return;
  }
  flight->complete(!fb.shown, failed, fb.seq, slot(fb.seq).frame, fb.split);
}

void
Mtl4Queue::reportRun() {
  std::call_once(reported_, [&] {
    auto &loss = loss_->shared;
    auto &f = loss.diagnostic.first;
    auto &s = slot(f.seq);
    auto &before = s.baseline;
    auto &after = loss.at_error;
    auto duration = [](double a, double b) {
      return a > 0 && b >= a ? std::format("{:.3f}", (b - a) * 1000) : std::string("unknown");
    };
    auto *last = __atomic_load_n(&s.latest, __ATOMIC_ACQUIRE);
    auto *metal4 = last;
    while (metal4 && metal4->shown)
      metal4 = metal4->previous;
    auto line = std::format(
        "Metal 4: chunk run seq={} frame={} split={} resetBytes={} resetAge={} inFlight={} adds={} removes={} "
        "textureRemoves={} commits={} chunkSet={} allocations={}",
        f.seq, s.frame, f.split, metal4 ? metal4->bytes : 0,
        metal4 && metal4->reset ? std::to_string(f.seq - metal4->reset) : "unknown", s.depth,
        after.adds - before.adds, after.removes - before.removes, after.textures - before.textures,
        after.commits - before.commits, int(metal4 && metal4->used), metal4 ? metal4->allocations : 0);
    for (auto *fb = last; fb; fb = fb->previous) {
      bool fault = fb->split == f.split;
      bool done = __atomic_load_n(&fb->done, __ATOMIC_ACQUIRE);
      double start = fault ? f.start : done ? fb->gpu_start : 0;
      double end = fault ? f.end : done ? fb->gpu_end : 0;
      line += std::format(" cb={} queueMs={} gpuMs={}", fb->split,
                          duration(fault || done ? fb->queued : 0, start), duration(start, end));
    }
    Logger::err(line);
    if (flight)
      flight->complete(!f.present, true, f.seq, s.frame, f.split);
    __atomic_store_n(&loss.diagnostic.state, 3, __ATOMIC_RELEASE);
  });
}

void
Mtl4Queue::commit(uint64_t seq) {
  auto &s = slot(seq);
  auto *commit = s.open;
  if (!commit)
    return;
  s.open = nullptr;
  residencyBeforeCommit(); // gw2 (#29): the device set's pending adds and removes
  // what this chunk's packets named so far; gw2 (#153), with DXMT_MTL4_DEVICE_RESIDENCY=1: an empty
  // set (everything named was in the device's) is neither committed nor used
  const bool all = !mtl4DeviceResidencyRequested();
  const auto count = !all || loss_ ? s.residency.allocationCount() : 0;
  if (all || count) {
    s.residency.commit();
    commit->cmdbuf.useResidencySet(s.residency);
  }
  commit->cmdbuf.end();
  commit->value = ++next_value_;
  s.commits.push_back(commit);
  if (audit_) { // gw2 (#375): what it uses, against the sets it sees
    const bool chunk_set = all || count;
    audit_->beforeCommit(
        seq, unsigned(s.commits.size()), chunk_set ? s.residency.handle : 0, s.extra_set, commit->value, event_.handle
    );
  }
  s.extra_set = 0;
  // gw2 (#382, #384): DXMT_MTL4_SERIALIZE's `split`: it starts after the command buffer committed before
  // it ended (every commit goes through here, one value apart), and it raises the event for the next one
  const bool serial = serial_parts_ & kSerializeSplit;
  if (serial && commit->value > 1 && !removed()) {
    queue_.waitForEvent(serial_event_, commit->value - 1);
    metal4SerialCount(kSerializeSplit);
  }
  WMT::MTL4CommandBuffer cmdbuf = commit->cmdbuf;
  if (loss_) {
    if (removed())
      return;
    commit->feedback.used = all || count;
    commit->feedback.allocations = count;
    noteCommit(seq, commit->feedback, commit->value);
  }
  queue_.commit(&cmdbuf, 1, &commit->feedback, event_, commit->value);
  if (serial && !removed())
    queue_.signalEvent(serial_event_, commit->value);
  committed_value_.store(commit->value, std::memory_order_release);
  if (statsEnabled())
    g_commits.fetch_add(1, std::memory_order_relaxed);
}

// gw2 (#375)
void
Mtl4Queue::useResidencySet(uint64_t seq, WMT::ResidencySet set) {
  auto &s = slot(seq);
  if (!s.open)
    return;
  s.open->cmdbuf.useResidencySet(set);
  s.extra_set = set.handle;
}

// gw2 (#382, #384)
uint32_t
Mtl4Queue::enableSerialize(uint32_t parts) {
  parts &= kSerializeAll;
  if (parts & kSerializeSplit) {
    serial_event_ = device_.newSharedEvent();
    if (!serial_event_.handle)
      parts &= ~uint32_t(kSerializeSplit);
  }
  serial_parts_ = parts;
  if (parts)
    g_serial_parts.store(parts, std::memory_order_relaxed);
  return parts;
}

// gw2 (#384)
Mtl4Queue::RelayWord
Mtl4Queue::relayWord(uint64_t seq, bool take) {
  auto &s = slot(seq);
  if (s.relay_used == s.relay_capacity) {
    const uint32_t pairs = std::max(kRelayWords, 2 * s.relay_capacity);
    WMTBufferInfo info{};
    info.length = 8ull * pairs;
    info.options = WMTResourceOptions(WMTResourceStorageModeShared | WMTResourceHazardTrackingModeUntracked);
    info.memory.set(nullptr);
    auto buffer = device_.newBuffer(info);
    if (!buffer.handle) {
      // the relay goes without its copy: once per queue, so a session's log says `relays` was partial
      if (!relay_failed_) {
        relay_failed_ = true;
        Logger::err(std::format(
            "Metal 4: DXMT_MTL4_SERIALIZE's relays got no buffer for chunk {}'s relay words ({} bytes); that relay "
            "and any others without one go without their copy (only the first is logged)",
            seq, info.length
        ));
      }
      return {};
    }
    s.relay_words.push_back(std::move(buffer));
    s.relay_capacity = pairs;
    s.relay_used = 0;
  }
  RelayWord word{s.relay_words.back(), 8ull * s.relay_used};
  if (take)
    s.relay_used++;
  return word;
}

void
Mtl4Queue::waitForEvent(WMT::Event event, uint64_t value) {
  if (!removed())
    queue_.waitForEvent(event, value);
}

void
Mtl4Queue::signalEvent(WMT::Event event, uint64_t value) {
  if (!removed())
    queue_.signalEvent(event, value);
}

bool
Mtl4Queue::enableMetal3Present() {
  frame_event_ = device_.newSharedEvent();
  shown_event_ = device_.newSharedEvent();
  metal3_present_ = frame_event_ && shown_event_;
  if (metal3_present_)
    g_present_name.store("mtl3", std::memory_order_relaxed);
  return metal3_present_;
}

void
Mtl4Queue::addMetal3Present(uint64_t seq, WMT::CommandBuffer cmdbuf, uint64_t value) {
  auto &s = slot(seq);
  Metal3Present present{WMT::Reference<WMT::CommandBuffer>(cmdbuf), value, {}};
  if (loss_) {
    present.observation = &s.first_present;
    if (!s.metal3.empty()) {
      if (s.more_presents.size() < s.metal3.size())
        s.more_presents.push_back(std::make_unique<RunFeedback>());
      present.observation = s.more_presents[s.metal3.size() - 1].get();
    }
    auto &fb = *present.observation;
    fb = {};
    fb.shown = shown_event_.handle;
    noteCommit(seq, fb, value);
    MTL4ObservePresent(cmdbuf.handle, &fb);
  }
  s.metal3.push_back(std::move(present));
}

// gw2 (#227): a Metal 3 present buffer completed. If it failed, `shown` may never reach its value, and
// every later commit of this queue waits for it: the buffer is complete, nothing of it runs any more,
// so the CPU signals `shown` in its place. Its error itself is reported from the chunk's records.
// gw2 (#316): that CPU set can lower `shown` below a later present's GPU signal, so from then on every
// present that completes raises `shown` to its own value if it is below it (ShownRepair).
void
Mtl4Queue::waitMetal3(const Metal3Present &present) {
  WMT::CommandBuffer cmdbuf = present.cmdbuf;
  if (auto *fb = present.observation) {
    if (!loss_->until(fb->seq, present.value, [&](uint64_t &reached) {
          reached = shown_event_.signaledValue();
          return __atomic_load_n(&fb->done, __ATOMIC_ACQUIRE) && cmdbuf.status() >= WMTCommandBufferStatusCompleted;
        }))
      return;
  } else
    cmdbuf.waitUntilCompleted();
  const bool failed = cmdbuf.status() == WMTCommandBufferStatusError;
  if (flight)
    flightComplete(*present.observation, failed);
  if (failed)
    g_errors.fetch_add(1, std::memory_order_relaxed);
  // gw2 (#316): also for a buffer that succeeded, once the CPU has signalled: its own GPU signal may
  // have been overwritten by the CPU's lower one (ShownRepair)
  if (!shown_repair_.completed(shown_event_, present.value, failed))
    return;
  static std::atomic<uint32_t> s_lines{0};
  if (s_lines.fetch_add(1, std::memory_order_relaxed) < 8)
    Logger::err(
        failed ? std::format(
                     "Metal 4: the Metal 3 present command buffer {} failed before signalling; signalled it from "
                     "the CPU so the Metal 4 queue goes on (DXMT_MTL4_PRESENT=mtl3; only the first 8 are logged)",
                     present.value
                 )
               : std::format(
                     "Metal 4: the shown event was below the completed Metal 3 present {}: a CPU signal for an "
                     "earlier failed present overtook the GPU's; raised it (DXMT_MTL4_PRESENT=mtl3; only the first "
                     "8 are logged)",
                     present.value
                 )
    );
}

bool
Mtl4Queue::waitCompletion(WMT::SharedEvent event, uint64_t seq, uint64_t value) {
  return loss_->wait(seq, value, [&](uint64_t &reached) {
    reached = event.signaledValue();
    return reached >= value || event.waitUntilSignaledValue(value, 10);
  });
}

void
Mtl4Queue::waitCommit(Mtl4Commit *commit, uint64_t seq) {
  if (loss()) {
    if (waitCompletion(event_, seq, commit->value))
      loss_->until(seq, commit->value, [&](uint64_t &reached) {
        if (commit->done())
          return true;
        reached = event_.signaledValue();
        return false;
      });
    return;
  }
  // a GPU fault or hang shows here instead of as a silent stall; Metal 3's waitUntilCompleted
  // blocks the same way, without a line
  static std::atomic<uint32_t> s_slow_lines{0};
  bool slow = false;
  removed();
  while (!event_.waitUntilSignaledValue(commit->value, 1000)) {
    removed();
    if (slow)
      continue;
    slow = true;
    g_slow.fetch_add(1, std::memory_order_relaxed);
    if (s_slow_lines.fetch_add(1, std::memory_order_relaxed) < 8)
      Logger::warn(std::format(
          "Metal 4: chunk {} not complete after 1 s (its command buffer's value {}, the queue event at {}); "
          "still waiting",
          seq, commit->value, event_.signaledValue()
      ));
  }
  // The event runs ahead of this record if a later commit's handler raised it first (two handlers
  // at once): the record's own flag says its feedback is written.
  while (!commit->done()) {
    removed();
    std::this_thread::yield();
  }
}

const std::vector<Mtl4Commit *> &
Mtl4Queue::wait(uint64_t seq) {
  auto &s = slot(seq);
  if (loss() && s.open)
    loss_->cancel(seq);
  // gw2 (#227): the Metal 3 presents first. Each needs only this queue's commits before it, and the
  // commits after it wait for its `shown` (gw2 #271: with DXMT_MTL4_SHOWN_WAIT=write, from the first
  // one that writes the presented texture), which waitMetal3 signals itself after a failure
  for (auto &present : s.metal3)
    waitMetal3(present);
  for (auto *commit : s.commits) {
    waitCommit(commit, seq);
    if (removed())
      break;
    if (flight)
      flightComplete(commit->feedback, commit->feedback.error);
    if (commit->feedback.error)
      g_errors.fetch_add(1, std::memory_order_relaxed);
  }
  if (statsEnabled())
    atomicMax(g_max_buffers, s.commits.size());
  return s.commits;
}

void
Mtl4Queue::retire(uint64_t seq) {
  auto &s = slot(seq);
  if (loss() && (removed() || s.open || std::any_of(s.commits.begin(), s.commits.end(), [](auto *cb) {
        return !cb->value || !cb->done();
      }) || std::any_of(s.metal3.begin(), s.metal3.end(), [](auto &present) {
        return !__atomic_load_n(&present.observation->done, __ATOMIC_ACQUIRE);
      }))) {
    loss_->cancel(seq);
    return;
  }
  // gw2 (#375): the allocator is reset below; every command buffer of the chunk must be done
  if (audit_ && s.allocator.ref) {
    const unsigned buffers = unsigned(s.commits.size());
    for (unsigned i = 0; i < buffers; i++)
      if (!s.commits[i]->done())
        audit_->allocator("the command allocator was reset while a command buffer that took memory from it hadn't completed",
                          seq, i + 1, buffers, s.commits[i]->value, event_.signaledValue());
    if (s.open)
      audit_->allocator("the command allocator was reset under an open command buffer", seq, buffers + 1, buffers + 1, 0,
                        event_.signaledValue());
  }
  for (auto *commit : s.commits)
    recycle(commit);
  s.commits.clear();
  s.latest = nullptr;
  s.metal3.clear(); // gw2 (#227): completed in wait(seq)
  // gw2 (#384): no relay copy of the chunk runs any more; the largest buffer serves the next chunk
  if (s.relay_words.size() > 1)
    s.relay_words.erase(s.relay_words.begin(), s.relay_words.end() - 1);
  s.relay_used = 0;
  // nothing of the chunk runs any more: its allocations may leave (and be freed); gw2 (#153), with
  // DXMT_MTL4_DEVICE_RESIDENCY=1: an empty set stays as it is
  if (!mtl4DeviceResidencyRequested() || s.residency.allocationCount()) {
    s.residency.removeAllAllocations();
    s.residency.commit();
  }
  // gw2 (#204): with the pool, a chunk that began no command buffer has no allocator
  if (!s.allocator.ref)
    return;
  // every command buffer that took memory from it has completed (wait), so it may be reset
  uint64_t bytes = s.allocator.ref.reset();
  s.allocator.used = false; // gw2 (#375)
  if (statsEnabled())
    atomicMax(g_max_alloc_bytes, bytes);
  // its size at this reset replaces its last one in the sums (unsigned wrap-around gives the difference)
  allocator_bytes_.fetch_add(bytes - s.allocator.bytes, std::memory_order_relaxed);
  g_alloc_held_bytes.fetch_add(bytes - s.allocator.bytes, std::memory_order_relaxed);
  s.allocator.bytes = bytes;
  s.allocator.reset_seq = seq;
  // gw2 (#204): reset, so no command buffer uses it any more: back to the pool
  if (allocator_pool_)
    giveBackAllocator(s.allocator);
}

void
Mtl4Queue::waitIdle() {
  if (!event_ || removed())
    return;
  if (loss())
    for (auto &s : slots_)
      if (s.open) {
        loss_->cancel(s.seq);
        return;
      }
  // gw2 (#227): the Metal 3 presents first, in present order (each one's `frame` may come after the
  // `shown` of the one before), so a failed one can't leave the queue waiting for `shown`
  std::vector<const Metal3Present *> presents;
  for (auto &slot : slots_)
    for (auto &present : slot.metal3)
      presents.push_back(&present);
  std::sort(presents.begin(), presents.end(), [](auto *a, auto *b) { return a->value < b->value; });
  for (auto *present : presents)
    waitMetal3(*present);
  if (loss_) {
    for (auto &s : slots_)
      for (auto *commit : s.commits)
        waitCommit(commit, commit->feedback.seq);
    if (last_completion_)
      waitCompletion(completion_, last_seq_, last_completion_);
    return;
  }
  uint64_t last = committed_value_.load(std::memory_order_acquire);
  if (last)
    event_.waitUntilSignaledValue(last, ~0ull);
  for (auto &slot : slots_)
    for (auto *commit : slot.commits)
      while (!commit->done())
        std::this_thread::yield();
}

} // namespace dxmt::gw2
