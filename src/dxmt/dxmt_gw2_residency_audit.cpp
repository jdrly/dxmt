#include "dxmt_gw2_residency_audit.hpp"
#include "dxmt_gw2_mtl4_queue.hpp"
#include "dxmt_gw2_stats.hpp"
#include "dxmt_gw2_switches.hpp"
#include "log/log.hpp"
#include <algorithm>
#include <chrono>
#include <deque>
#include <format>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace dxmt::gw2 {

std::atomic<bool> g_residency_audit{false};

namespace {

sw::Switch<bool> kAudit{"DXMT_MTL4_RESIDENCY_AUDIT", false, sw::legacy::exactlyOne};

constexpr uint64_t kNone = ~0ull;
constexpr uint32_t kLines = 20;          // AUDIT: lines per process
constexpr uint32_t kRecords = 32 * 1024; // notes per command buffer (1 MB); more count in dropped

enum class Violation : unsigned { NoSet, Removed, Released, Early, Reuse, Allocator, Count };
constexpr const char *kViolationNames[] = {"noset", "removed", "released", "early", "reuse", "allocator"};

// What happened to one Metal handle. Under g_registry.mutex.
struct Entry {
  uint64_t created_frame = kNone; // its first add to the device's set
  uint64_t first_frame = kNone;   // the first commit that used it
  uint64_t add_frame = kNone, remove_frame = kNone;
  uint64_t remove_clock = 0;  // the event clock at its last remove from the device's set (0: none)
  uint64_t release_clock = 0; // at DXMT's free (0: not freed)
  uint64_t release_frame = kNone;
  bool in_device = false;
  // the last commit that used it
  uint64_t value = 0;      // its queue event value (0: none yet)
  obj_handle_t event = 0;  // that queue's event
  uint64_t seq = 0, frame = 0;
  uint64_t bytes = 0;
  uint32_t format = 0, usage = 0, encoder = 0;
  uint8_t ref = 0, kind = 0, encoder_kind = 0;
  uint16_t buffer = 0;
  bool claimed = false;       // that commit left it to another set (the device's)
  uint64_t claimed_value = 0;    // the last commit that left it to the device's set (0: none)
  obj_handle_t claimed_event = 0; // that commit's queue event
  bool early_logged = false;  // its removal was reported early; its free isn't again
  uint64_t reuse_clock = 0;   // the event clock when a ring, rename queue or Map page handed it out again
  const char *reuse_kind = "";
  uint64_t reuse_frame = kNone;
};

struct Registry {
  std::mutex mutex;
  std::unordered_map<obj_handle_t, Entry> entries;
  std::deque<obj_handle_t> released; // freed handles, dropped after the next commit's check
};

Registry &
registry() {
  static Registry *r = new Registry(); // never destroyed: frees can come while statics go
  return *r;
}

std::atomic<uint64_t> g_clock{0};      // event clock: device-set changes, frees, encoders
std::atomic<uint64_t> g_frame{0};      // the encode thread's last chunk's frame
std::atomic<uint32_t> g_lines{0};

// AUDIT window totals
std::atomic<uint64_t> g_commits{0}, g_refs{0}, g_unique{0}, g_dropped{0}, g_ns{0}, g_max_ns{0};
std::atomic<uint64_t> g_violations[(unsigned)Violation::Count];

const char *
refName(uint8_t ref) {
  switch (ref) {
  case WMTMtl4AuditColor:
    return "color attachment";
  case WMTMtl4AuditResolve:
    return "resolve attachment";
  case WMTMtl4AuditDepth:
    return "depth attachment";
  case WMTMtl4AuditStencil:
    return "stencil attachment";
  case WMTMtl4AuditVisibility:
    return "visibility buffer";
  case WMTMtl4AuditBuffer:
    return "bound buffer";
  case WMTMtl4AuditTexture:
    return "bound texture";
  case WMTMtl4AuditIndex:
    return "index buffer";
  case WMTMtl4AuditIndirect:
    return "indirect buffer";
  case WMTMtl4AuditPipeline:
    return "pipeline";
  case WMTMtl4AuditBytes:
    return "bytes arena";
  case WMTMtl4AuditResource:
    return "argument buffer entry";
  case WMTMtl4AuditBlit:
    return "blit operand";
  case WMTMtl4AuditObject:
    return "indirect command buffer";
  default:
    return "reference";
  }
}

const char *
kindName(uint8_t kind) {
  switch (kind) {
  case WMTMtl4AuditKindBuffer:
    return "buffer";
  case WMTMtl4AuditKindTexture:
    return "texture";
  case WMTMtl4AuditKindHeap:
    return "heap";
  default:
    return "object";
  }
}

const char *
encoderName(uint8_t kind) {
  return kind == 0 ? "render" : kind == 1 ? "compute" : "blit";
}

std::string
frameText(uint64_t frame) {
  return frame == kNone ? std::string("-") : std::to_string(frame);
}

void
count(Violation v) {
  g_violations[(unsigned)v].fetch_add(1, std::memory_order_relaxed);
}

void
line(Violation v, const std::string &text) {
  count(v);
  uint32_t n = g_lines.fetch_add(1, std::memory_order_relaxed);
  if (n < kLines)
    Logger::err(std::format("AUDIT: {}{}", text, n + 1 == kLines ? " (the 20th AUDIT line: later ones only count in the AUDIT section)" : ""));
}

// the allocation part of a line: `record` (what a commit noted), `e` (its history before that
// commit), `chunk_frame` (the frame whose chunk's set the replay added it to, unless claimed)
std::string
allocationText(obj_handle_t root, const Entry &e, const WMTMtl4AuditRecord &record, bool claimed, uint64_t chunk_frame) {
  std::string created = e.created_frame != kNone ? std::format("created in frame {}", e.created_frame)
                        : e.first_frame != kNone ? std::format("created before frame {} (first used then)", e.first_frame)
                                                 : std::string("created in frame -");
  return std::format(
      "{} {:#x} ({}{}, {} bytes, format {}, usage {:#x}), {}, last added to the device's set in frame {}, last "
      "removed from it in frame {}{}",
      refName(record.ref), root, kindName(record.kind), claimed ? ", left to another set" : "", record.bytes,
      record.format, record.usage, created, frameText(e.add_frame), frameText(e.remove_frame),
      claimed ? std::string() : std::format(", added to the chunk's set in frame {}", chunk_frame)
  );
}

std::string
auditSection(double, uint32_t) {
  if (!residencyAuditOn())
    return {};
  uint64_t commits = g_commits.exchange(0, std::memory_order_relaxed);
  uint64_t ns = g_ns.exchange(0, std::memory_order_relaxed);
  std::string text = std::format(
      "commits={} refs={} unique={}", commits, g_refs.exchange(0, std::memory_order_relaxed),
      g_unique.exchange(0, std::memory_order_relaxed)
  );
  for (unsigned i = 0; i < (unsigned)Violation::Count; i++)
    text += std::format(" {}={}", kViolationNames[i], g_violations[i].exchange(0, std::memory_order_relaxed));
  text += std::format(
      " dropped={} us={:.1f} max={:.1f}", g_dropped.exchange(0, std::memory_order_relaxed),
      commits ? ns / 1e3 / commits : 0.0, g_max_ns.exchange(0, std::memory_order_relaxed) / 1e3
  );
  return text;
}

SectionRegistrar s_audit("AUDIT", &auditSection);

// The text of an early violation if commit `value` (of e.event) hasn't completed, else empty. Under
// the registry's lock, so the queue's audit can't let the event go meanwhile (~ResidencyAudit).
std::string
pendingText(const char *what, obj_handle_t handle, const Entry &e, uint64_t value, obj_handle_t event) {
  if (!value || !event)
    return {};
  uint64_t reached = WMT::SharedEvent{event}.signaledValue();
  if (reached >= value)
    return {};
  WMTMtl4AuditRecord record{};
  record.bytes = e.bytes;
  record.format = e.format;
  record.usage = e.usage;
  record.ref = e.ref;
  record.kind = e.kind;
  return std::format(
      "{} while a commit that uses it may still run: {}; committed at {}, the queue's event at {}; last used by {} "
      "encoder {} in command buffer {} of chunk {} (frame {}); now frame {}",
      what, allocationText(handle, e, record, e.claimed, e.frame), value, reached, encoderName(e.encoder_kind),
      e.encoder, e.buffer, e.seq, e.frame, g_frame.load(std::memory_order_relaxed)
  );
}

class ResidencyAudit final : public Mtl4Audit {
public:
  explicit ResidencyAudit(obj_handle_t device_set) : device_set_(device_set), records_(kRecords) {
    log_.records.set(records_.data());
    log_.capacity = kRecords;
  }

  // the queue goes, and its event with it: no later free or remove may ask that event
  ~ResidencyAudit() override {
    if (!event_)
      return;
    auto &r = registry();
    std::lock_guard lock(r.mutex);
    for (auto &[handle, e] : r.entries) {
      if (e.event == event_) {
        e.event = 0;
        e.value = 0;
      }
      if (e.claimed_event == event_) {
        e.claimed_event = 0;
        e.claimed_value = 0;
      }
    }
  }

  WMTMtl4AuditLog *
  log() override {
    return &log_;
  }

  void
  encoder(uint64_t seq, uint64_t frame, unsigned kind) override {
    if (seq != seq_) {
      seq_ = seq;
      encoders_.clear();
      encoder_count_ = 0;
    }
    frame_ = frame;
    g_frame.store(frame, std::memory_order_relaxed);
    // the limit is on distinct allocations: past half of it, repeats merge before the next encoder
    if (log_.count > log_.capacity / 2) {
      uint32_t before = std::min(log_.count, log_.capacity);
      log_.count = merge();
      noted_ += before - log_.count; // for refs=
    }
    log_.encoder = uint32_t(encoders_.size());
    encoders_.push_back({g_clock.fetch_add(1, std::memory_order_relaxed) + 1, uint8_t(kind), encoder_count_++});
  }

  void
  epoch() override {
    if (encoders_.empty())
      return;
    EncoderInfo info = encoders_.back();
    info.clock = g_clock.fetch_add(1, std::memory_order_relaxed) + 1;
    log_.encoder = uint32_t(encoders_.size());
    encoders_.push_back(info);
  }

  void beforeCommit(
      uint64_t seq, unsigned buffer, obj_handle_t chunk_set, obj_handle_t extra_set, uint64_t value,
      obj_handle_t event
  ) override;

  void
  allocator(const char *what, uint64_t seq, unsigned buffer, unsigned buffers, uint64_t value, uint64_t reached)
      override {
    line(
        Violation::Allocator,
        buffers ? std::format(
                      "{}: chunk {}, command buffer {} of {}, committed at {}, the queue's event at {}; frame {}", what,
                      seq, buffer, buffers, value, reached, g_frame.load(std::memory_order_relaxed)
                  )
                : std::format("{}: chunk {}; frame {}", what, seq, g_frame.load(std::memory_order_relaxed))
    );
  }

private:
  // one record per allocation, its first note (the earliest encoder); returns how many remain
  uint32_t
  merge() {
    uint32_t n = std::min(log_.count, log_.capacity);
    auto *records = records_.data();
    std::stable_sort(records, records + n, [](auto &a, auto &b) { return a.root < b.root; });
    uint32_t m = 0;
    for (uint32_t i = 0; i < n; i++) {
      if (!m || records[m - 1].root != records[i].root)
        records[m++] = records[i];
      else if (!(records[i].flags & WMT_MTL4_AUDIT_CLAIMED)) // a later note put it into the chunk's set
        records[m - 1].flags &= ~WMT_MTL4_AUDIT_CLAIMED;
    }
    return m;
  }

  // an encoder from its start, or from a bytes-arena refill on (epoch): a note's clock is its entry's
  struct EncoderInfo {
    uint64_t clock; // the event clock when it began, or when its arena was refilled
    uint8_t kind;
    uint32_t index; // the encoder's number in the chunk
  };

  EncoderInfo
  encoderInfo(uint32_t index) const {
    return index < encoders_.size() ? encoders_[index] : EncoderInfo{0, 0, 0};
  }

  obj_handle_t device_set_;
  obj_handle_t event_ = 0; // the queue's event, once it committed
  uint32_t noted_ = 0;     // notes of the open command buffer merged away before its commit
  std::vector<WMTMtl4AuditRecord> records_;
  WMTMtl4AuditLog log_{};
  // encode thread: chunk seq_'s encoders so far
  uint64_t seq_ = 0, frame_ = 0;
  std::vector<EncoderInfo> encoders_; // indexed by WMTMtl4AuditRecord::encoder
  uint32_t encoder_count_ = 0;
  struct Found {
    Violation violation;
    uint32_t index; // into records_
    Entry entry;
  };
  std::vector<Found> found_;
};

void
ResidencyAudit::beforeCommit(
    uint64_t seq, unsigned buffer, obj_handle_t chunk_set, obj_handle_t extra_set, uint64_t value, obj_handle_t event
) {
  auto start = std::chrono::steady_clock::now();
  event_ = event;
  uint32_t n = noted_ + std::min(log_.count, log_.capacity);
  auto *records = records_.data();
  uint32_t m = merge();
  found_.clear();
  auto &r = registry();
  {
    // freed by DXMT after it was encoded: Metal isn't asked about it (the handle may dangle)
    std::lock_guard lock(r.mutex);
    for (uint32_t i = 0; i < m; i++) {
      auto it = r.entries.find(records[i].root);
      if (it != r.entries.end() && it->second.release_clock > encoderInfo(records[i].encoder).clock) {
        records[i].flags |= WMT_MTL4_AUDIT_SKIP;
        found_.push_back({Violation::Released, i, it->second});
        if (found_.back().entry.first_frame == kNone) // its first use is this commit
          found_.back().entry.first_frame = frame_;
      }
    }
  }
  // the chunk's set first: an allocation it holds doesn't rely on the device's (the sets' bit is the
  // first that holds it)
  const obj_handle_t sets[3] = {chunk_set, extra_set, device_set_};
  MTL4Audit_check(sets, 3, records, m);
  {
    std::lock_guard lock(r.mutex);
    for (uint32_t i = 0; i < m; i++) {
      auto &record = records[i];
      auto &e = r.entries[record.root];
      auto info = encoderInfo(record.encoder);
      if (e.first_frame == kNone)
        e.first_frame = frame_;
      if (!(record.flags & WMT_MTL4_AUDIT_SKIP) && !record.sets)
        found_.push_back({e.remove_clock > info.clock ? Violation::Removed : Violation::NoSet, i, e});
      // handed out again for new contents after it was encoded, before this commit
      if (e.reuse_clock > info.clock)
        found_.push_back({Violation::Reuse, i, e});
      e.value = value;
      e.event = event;
      e.seq = seq;
      e.frame = frame_;
      e.bytes = record.bytes;
      e.format = record.format;
      e.usage = record.usage;
      e.ref = record.ref;
      e.kind = record.kind;
      e.encoder = info.index;
      e.encoder_kind = info.kind;
      e.buffer = uint16_t(buffer);
      e.claimed = record.flags & WMT_MTL4_AUDIT_CLAIMED;
      // relies on the device's set: only it held the allocation (Metal's answer, not the flag)
      if (record.sets == 4) {
        e.claimed_value = value;
        e.claimed_event = event;
      }
    }
    // a handle freed before this check can't be "freed after it was encoded" for a later command
    // buffer: its encoders begin after this commit
    while (!r.released.empty()) {
      auto it = r.entries.find(r.released.front());
      if (it != r.entries.end() && it->second.release_clock)
        r.entries.erase(it);
      r.released.pop_front();
    }
  }
  for (auto &f : found_) {
    auto &record = records[f.index];
    auto info = encoderInfo(record.encoder);
    std::string reuse = std::format("reuse ({}): handed out again for new contents after it was encoded, before "
                                    "the commit", f.entry.reuse_kind);
    const char *what = f.violation == Violation::Released ? "freed by DXMT after it was encoded"
                       : f.violation == Violation::Removed
                           ? "in no residency set at the commit: it left the device's set after it was encoded"
                       : f.violation == Violation::Reuse ? reuse.c_str()
                                                         : "in no residency set at the commit";
    std::string when = f.violation == Violation::Released ? std::format(", freed in frame {}", frameText(f.entry.release_frame))
                       : f.violation == Violation::Reuse  ? std::format(", handed out in frame {}", frameText(f.entry.reuse_frame))
                                                          : std::string();
    line(
        f.violation,
        std::format(
            "{}: {}{}; {} encoder {} of chunk {}, command buffer {}, frame {}", what,
            allocationText(record.root, f.entry, record, record.flags & WMT_MTL4_AUDIT_CLAIMED, frame_), when,
            encoderName(info.kind), info.index, seq, buffer, frame_
        )
    );
  }
  if (statsEnabled()) {
    g_commits.fetch_add(1, std::memory_order_relaxed);
    g_refs.fetch_add(n, std::memory_order_relaxed);
    g_unique.fetch_add(m, std::memory_order_relaxed);
    g_dropped.fetch_add(log_.dropped, std::memory_order_relaxed);
    uint64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
    g_ns.fetch_add(ns, std::memory_order_relaxed);
    uint64_t seen = g_max_ns.load(std::memory_order_relaxed);
    while (ns > seen && !g_max_ns.compare_exchange_weak(seen, ns, std::memory_order_relaxed))
      ;
  }
  log_.count = 0;
  log_.dropped = 0;
  noted_ = 0;
}

} // namespace

bool
residencyAuditRequested() {
  static const bool on = kAudit();
  return on;
}

std::unique_ptr<Mtl4Audit>
newResidencyAudit(obj_handle_t device_set) {
  g_residency_audit.store(true, std::memory_order_relaxed);
  Logger::warn(
      "Metal 4: residency audit on (DXMT_MTL4_RESIDENCY_AUDIT=1): every commit checks what its command buffer uses "
      "against the residency sets it sees; the first 20 violations log an AUDIT: line, the AUDIT section counts them"
  );
  return std::make_unique<ResidencyAudit>(device_set);
}

void
residencyAuditDeviceSetSlow(const obj_handle_t *handles, uint32_t count, bool added) {
  uint64_t frame = g_frame.load(std::memory_order_relaxed);
  auto &r = registry();
  std::string early[2];
  {
    std::lock_guard lock(r.mutex);
    for (uint32_t i = 0; i < count && i < 2; i++) {
      if (!handles[i])
        continue;
      uint64_t clock = g_clock.fetch_add(1, std::memory_order_relaxed) + 1;
      auto &e = r.entries[handles[i]];
      if (added) {
        if (e.release_clock) // a new object at a freed one's address
          e = Entry{};
        if (e.created_frame == kNone)
          e.created_frame = frame;
        e.add_frame = frame;
        e.in_device = true;
      } else {
        e.remove_frame = frame;
        e.remove_clock = clock;
        e.in_device = false;
        // only a commit that left it to the device's set needs it there; the replay put it into the
        // chunk's set for the others
        early[i] = pendingText("left the device's residency set", handles[i], e, e.claimed_value, e.claimed_event);
        e.early_logged = !early[i].empty();
      }
    }
  }
  for (auto &text : early)
    if (!text.empty())
      line(Violation::Early, text);
}

void
residencyAuditReusedSlow(const char *kind, const obj_handle_t *handles, uint32_t count) {
  uint64_t frame = g_frame.load(std::memory_order_relaxed);
  auto &r = registry();
  std::string text[2];
  {
    std::lock_guard lock(r.mutex);
    for (uint32_t i = 0; i < count && i < 2; i++) {
      if (!handles[i])
        continue;
      // a commit that used it may still run; one encoded and not committed yet sees it at its commit
      auto &e = r.entries[handles[i]];
      text[i] = pendingText(std::format("reuse ({}): handed out again for new contents", kind).c_str(), handles[i], e,
                            e.value, e.event);
      e.reuse_clock = g_clock.fetch_add(1, std::memory_order_relaxed) + 1;
      e.reuse_kind = kind;
      e.reuse_frame = frame;
    }
  }
  for (auto &t : text)
    if (!t.empty())
      line(Violation::Reuse, t);
}

void
residencyAuditFreedSlow(const obj_handle_t *handles, uint32_t count) {
  uint64_t frame = g_frame.load(std::memory_order_relaxed);
  auto &r = registry();
  std::string early[2];
  {
    std::lock_guard lock(r.mutex);
    for (uint32_t i = 0; i < count && i < 2; i++) {
      if (!handles[i])
        continue;
      auto &e = r.entries[handles[i]];
      e.release_clock = g_clock.fetch_add(1, std::memory_order_relaxed) + 1;
      e.release_frame = frame;
      r.released.push_back(handles[i]);
      // any commit that used it needs it alive; once per allocation (its removal may have said so)
      if (!e.early_logged)
        early[i] = pendingText("freed by DXMT", handles[i], e, e.value, e.event);
    }
  }
  for (auto &text : early)
    if (!text.empty())
      line(Violation::Early, text);
}

} // namespace dxmt::gw2
