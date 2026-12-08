#pragma once

#include "Metal.hpp"
#include "dxmt_gw2_commit_record.hpp"
#include "dxmt_gw2_mtl4_queue.hpp"
#include "dxmt_gw2_pass_timing.hpp" // gw2 (sl-on-mac)
#include "dxmt_gw2_present_fences.hpp" // gw2 (#353)
#include "dxmt_gw2_timestamp.hpp"
#include "dxmt_gw2_stats.hpp"
#include "rc/util_rc_ptr.hpp"
#include "wsi_platform.hpp"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <memory>
#include <vector>

namespace dxmt {
class VisibilityResultOffsetBumpState {
public:
  void
  beginEncoder() {
    assert(!within_encoder);
    assert(!current_data_is_dirty);
    assert(!~previous_offset);
    within_encoder = true;
  }

  bool
  tryGetNextWriteOffset(bool has_active_occlusion_queries, uint64_t &offset) {
    assert(within_encoder);
    offset = getNextWriteOffset(has_active_occlusion_queries);
    if (offset == previous_offset) {
      return false;
    }
    previous_offset = offset;
    return true;
  }

  uint64_t
  getNextReadOffset() {
    if (within_encoder) {
      if (current_data_is_dirty) {
        current_data_is_dirty = false;
        return ++next_offset;
      }
    }
    assert(!current_data_is_dirty);
    return next_offset;
  }

  void
  endEncoder() {
    assert(within_encoder);
    within_encoder = false;
    previous_offset = ~0uLL;
    if (current_data_is_dirty) {
      next_offset++;
      current_data_is_dirty = false;
    }
  }

  uint64_t
  reset() {
    assert(!within_encoder && "encoder still active");
    assert(!current_data_is_dirty && "encoder still active");
    auto ret = next_offset;
    next_offset = 0;
    return ret;
  }

private:
  uint64_t
  getNextWriteOffset(bool has_active_occlusion_queries) {
    if (has_active_occlusion_queries) {
      current_data_is_dirty = true;
      return next_offset;
    }
    return ~0uLL;
  };

  bool within_encoder = false;
  bool current_data_is_dirty = false;
  uint64_t previous_offset = ~0uLL;
  uint64_t next_offset = 0;
};

class VisibilityResultQuery {
public:
  void
  incRef() {
    refcount_.fetch_add(1u, std::memory_order_acquire);
  }
  void
  decRef() {
    if (refcount_.fetch_sub(1u, std::memory_order_release) == 1u)
      delete this;
  }

  void
  begin(uint64_t seqId, unsigned offset) {
    accumulated_value_ = 0;
    seq_id_begin = seqId;
    occlusion_counter_begin = offset;
    seq_id_end = ~0uLL;
    occlusion_counter_end = ~0uLL;
  }

  void
  end(uint64_t seqId, unsigned offset) {
    seq_id_end = seqId;
    occlusion_counter_end = offset;
    if (seq_id_begin == seq_id_end && occlusion_counter_begin == occlusion_counter_end) {
      seq_id_issued = seq_id_end;
    }
  }

  uint64_t queryEndAt() {
    return seq_id_end;
  };

  void
  issue(uint64_t seqId, uint64_t const *readbackBuffer, unsigned numResults) {
    assert(seqId >= seq_id_begin);
    assert(seqId <= seq_id_end);
    uint64_t const *start = seqId == seq_id_begin ? readbackBuffer + occlusion_counter_begin : readbackBuffer;
    uint64_t const *end = seqId == seq_id_end ? readbackBuffer + occlusion_counter_end : readbackBuffer + numResults;
    assert(start <= end);
    while (start != end) {
      accumulated_value_ += *start;
      start++;
    }
    seq_id_issued = seqId;
  }

  bool
  getValue(uint64_t *value) {
    if (seq_id_end <= seq_id_issued) {
      *value = accumulated_value_;
      return true;
    }
    return false;
  }

  void
  reset() {
    accumulated_value_ = 0;
    seq_id_begin = ~0uLL;
    occlusion_counter_begin = ~0uLL;
    seq_id_end = ~0uLL;
    occlusion_counter_end = ~0uLL;
    seq_id_issued = 0;
  };

private:
  uint64_t accumulated_value_ = 0;
  uint64_t seq_id_begin = ~0uLL;
  uint64_t occlusion_counter_begin = ~0uLL;
  uint64_t seq_id_end = ~0uLL;
  uint64_t occlusion_counter_end = ~0uLL;
  uint64_t seq_id_issued = 0;
  std::atomic<uint32_t> refcount_ = {0u};
};

class VisibilityResultReadback {
public:
  VisibilityResultReadback(
      WMT::Device device, uint64_t seq_id, uint64_t num_results, std::vector<Rc<VisibilityResultQuery>> &queries
  ) :
      seq_id(seq_id),
      num_results(num_results),
      queries(queries) {
        visibility_result_heap_info.options = WMTResourceHazardTrackingModeUntracked;
        visibility_result_heap_info.memory.set(nullptr);
#ifdef __i386__
        visibility_result_heap_info.memory.set(wsi::aligned_malloc(num_results * sizeof(uint64_t), DXMT_PAGE_SIZE));
#endif
        visibility_result_heap_info.length = num_results * sizeof(uint64_t);
        visibility_result_heap = device.newBuffer(visibility_result_heap_info);
      }
  ~VisibilityResultReadback() {
    for (auto query : queries) {
      query->issue(seq_id, (uint64_t *)visibility_result_heap_info.memory.get(), num_results);
    }
#ifdef __i386__
    wsi::aligned_free(visibility_result_heap_info.memory.get());
#endif
  }

  VisibilityResultReadback(const VisibilityResultReadback &) = delete;
  VisibilityResultReadback(VisibilityResultReadback &&) = delete;

  uint64_t seq_id;
  uint64_t num_results;
  std::vector<Rc<VisibilityResultQuery>> queries;
  WMTBufferInfo visibility_result_heap_info;
  WMT::Reference<WMT::Buffer> visibility_result_heap;
};

/**
 * TODO: rename the whole file to dxmt_query.hpp
 */

class TimestampQuery {
public:
  void
  incRef() {
    refcount_.fetch_add(1u, std::memory_order_acquire);
  }
  void
  decRef() {
    if (refcount_.fetch_sub(1u, std::memory_order_release) == 1u)
      delete this;
  }

  bool
  getValue(uint64_t *value) {
    if (cached_value_ == ~0ull)
      return false;

    *value = cached_value_;
    return true;
  }

  void
  issue(uint64_t sampled_data) {
    cached_value_ = sampled_data;
  }

private:
  uint64_t cached_value_ = ~0ull;
  std::atomic<uint32_t> refcount_ = {0u};
};

using TimestampQueryList = std::vector<std::pair<Rc<TimestampQuery>, uint64_t>>;

class TimestampReadbackSBuf {
public:
  TimestampReadbackSBuf(
      WMT::Device device, WMT::CommandBuffer cmdbuf, uint64_t num_samples, TimestampQueryList &&queries,
      uint64_t /* frame, gw2 (#24): TimestampReadbackCBuf's */
  ) :
      queries_(std::move(queries)),
      num_samples_(num_samples) {
    sample_buffer_ = device.newCounterSampleBuffer(num_samples, true);
  }

  ~TimestampReadbackSBuf() {
    // TODO: small_vector opt
    std::vector<uint64_t> results(num_samples_);
    sample_buffer_.resolveCounterRange(0, num_samples_, results.data(), num_samples_ * sizeof(uint64_t));
    for (const auto &[query, sample_index] : queries_) {
      query->issue(results[sample_index]);
    }
  }

  TimestampReadbackSBuf(const TimestampReadbackSBuf &) = delete;
  TimestampReadbackSBuf(TimestampReadbackSBuf &&) = delete;

  WMT::CounterSampleBuffer
  sampleBuffer() {
    return sample_buffer_;
  };

private:
  TimestampQueryList queries_;
  WMT::Reference<WMT::CounterSampleBuffer> sample_buffer_;
  uint64_t num_samples_;
};

class TimestampReadbackCBuf {
public:
  TimestampReadbackCBuf(
      WMT::Device device, WMT::CommandBuffer cmdbuf, uint64_t num_samples, TimestampQueryList &&queries,
      uint64_t frame
  ) :
      queries_(std::move(queries)),
      num_samples_(num_samples),
      cmdbuf_(cmdbuf),
      frame_(frame) {}

  // gw2 (#32): Metal 4: the value is the commit's GPU end from its feedback, which the finish thread
  // has waited for before the chunk's readbacks go
  TimestampReadbackCBuf(
      WMT::Device device, const gw2::Mtl4Commit *commit, uint64_t num_samples, TimestampQueryList &&queries,
      uint64_t frame
  ) :
      queries_(std::move(queries)),
      num_samples_(num_samples),
      mtl4_(commit),
      frame_(frame) {}

  ~TimestampReadbackCBuf() {
    // TODO: small_vector opt
    std::vector<uint64_t> results(num_samples_);
    /**
    There is no implicit relationship between `gpuEndTime` and order of commit, but we still want a later issued query
    to return a timestamp greater or equal to previous ones, so check and use maximum.

    `thread_local` makes sense because this destructor is only called on 1. finishing thread 2. (abnormal) device
    destruction
    */
    // gw2 (#24): the thread_local is shared with TimestampEstimateReadback
    uint64_t &latest_ts_on_finish_thread = gw2::timestampLatest();
    latest_ts_on_finish_thread =
        std::max(mtl4_ ? mtl4_->gpuEndNs() : cmdbuf_.gpuEndTime(), latest_ts_on_finish_thread); // gw2 (#32)
    std::fill(results.begin(), results.end(), latest_ts_on_finish_thread);
    for (const auto &[query, sample_index] : queries_) {
      query->issue(results[sample_index]);
    }
    // gw2 (#24): TIMESTAMP's tsspan, for the A/B against estimate
    if (gw2::statsEnabled()) {
      for (const auto &[query, sample_index] : queries_)
        gw2::timestampResolved(frame_, results[sample_index], false);
    }
  }

  TimestampReadbackCBuf(const TimestampReadbackCBuf &) = delete;
  TimestampReadbackCBuf(TimestampReadbackCBuf &&) = delete;

  WMT::CounterSampleBuffer
  sampleBuffer() {
    return {};
  };

private:
  TimestampQueryList queries_;
  uint64_t num_samples_;
  WMT::CommandBuffer cmdbuf_;
  const gw2::Mtl4Commit *mtl4_ = nullptr; // gw2 (#32)
  uint64_t frame_;
};

/**
gw2 (#24): DXMT_TIMESTAMP_MODE estimate. The queries were marked inside the chunk
without a pass split, each at its position: 2 x the encoders closed before it, + 1 if it fell inside an
open one. A query reads its command buffer's GPU start + (end - start) x its share of the buffer's
positions, as if every encoder took the same GPU time. The present split gives the chunk a second
buffer (split()); a query at the split point reads the earlier buffer's end. As TimestampReadbackCBuf,
a value is never below one handed out before it, so the values stay monotonic.

Runs on the finish thread after the chunk's last buffer completed (or at the device's destruction).
It holds a reference to each buffer; one the present split committed earlier is waited for, as the
GPU line does.
*/
class TimestampEstimateReadback {
public:
  TimestampEstimateReadback(WMT::CommandBuffer cmdbuf, uint64_t positions, TimestampQueryList &&queries, uint64_t frame) :
      queries_(std::move(queries)),
      positions_(positions),
      frame_(frame) {
    segments_.push_back(Segment{WMT::Reference<WMT::CommandBuffer>(cmdbuf), 0});
  }

  // gw2 (#32): Metal 4: the times come from the commits' feedback
  TimestampEstimateReadback(const gw2::Mtl4Commit *commit, uint64_t positions, TimestampQueryList &&queries,
                            uint64_t frame) :
      queries_(std::move(queries)),
      positions_(positions),
      frame_(frame) {
    segments_.push_back(Segment{{}, 0, commit});
  }

  ~TimestampEstimateReadback() {
    uint64_t &latest = gw2::timestampLatest();
    bool stats = gw2::statsEnabled();
    size_t s = 0;
    for (const auto &[query, position] : queries_) {
      // the first buffer whose positions reach this query's (positions don't decrease)
      while (s + 1 < segments_.size() && segments_[s + 1].begin < position)
        s++;
      auto &segment = segments_[s];
      segment.resolve();
      uint64_t begin = segment.begin;
      uint64_t end = s + 1 < segments_.size() ? segments_[s + 1].begin : positions_;
      uint64_t value = segment.gpu_end;
      if (segment.gpu_start && segment.gpu_end > segment.gpu_start && end > begin)
        value = segment.gpu_start +
                (segment.gpu_end - segment.gpu_start) * (std::min(position, end) - begin) / (end - begin);
      bool clamped = value < latest;
      latest = std::max(value, latest);
      query->issue(latest);
      if (stats)
        gw2::timestampResolved(frame_, latest, clamped);
    }
  }

  // The present split: the chunk's encoders from `position` (2 x the encoder index) on go to `cmdbuf`.
  void
  split(WMT::CommandBuffer cmdbuf, uint64_t position) {
    segments_.push_back(Segment{WMT::Reference<WMT::CommandBuffer>(cmdbuf), position});
  }
  // gw2 (#32): the same on Metal 4, the next commit of the chunk
  void
  split(const gw2::Mtl4Commit *commit, uint64_t position) {
    segments_.push_back(Segment{{}, position, commit});
  }

  TimestampEstimateReadback(const TimestampEstimateReadback &) = delete;
  TimestampEstimateReadback(TimestampEstimateReadback &&) = delete;

private:
  struct Segment {
    WMT::Reference<WMT::CommandBuffer> cmdbuf;
    uint64_t begin;
    const gw2::Mtl4Commit *mtl4 = nullptr; // gw2 (#32): Metal 4, instead of cmdbuf
    uint64_t gpu_start = 0;
    uint64_t gpu_end = 0;
    bool resolved = false;

    void
    resolve() {
      if (resolved)
        return;
      if (mtl4) { // gw2 (#32): written before the finish thread let the readbacks go
        gpu_start = mtl4->gpuStartNs();
        gpu_end = mtl4->gpuEndNs();
        resolved = true;
        return;
      }
      auto status = cmdbuf.status();
      if (status >= WMTCommandBufferStatusCommitted && status <= WMTCommandBufferStatusScheduled)
        cmdbuf.waitUntilCompleted();
      gpu_start = cmdbuf.gpuStartTime();
      gpu_end = cmdbuf.gpuEndTime();
      resolved = true;
    }
  };

  TimestampQueryList queries_; // the second member is the query's position
  std::vector<Segment> segments_;
  uint64_t positions_;
  uint64_t frame_;
};

// compile-time: choose a timestamp impl: SBuf (sample buffer) or CBuf (command buffer `gpuEndTime`)
using TimestampReadback = TimestampReadbackCBuf;

class TimestampQueryState {
public:
  TimestampQueryState(WMT::Device device) : device_(device) {}

  uint64_t
  addQuery(TimestampQuery *query) {
    queries_.push_back({query, num_samples_});
    return num_samples_++;
  }

  void
  coalesceQuery(TimestampQuery *query) {
    assert(num_samples_);
    queries_.push_back({query, num_samples_ - 1});
  }

  std::unique_ptr<TimestampReadback>
  flush(WMT::CommandBuffer cmdbuf, uint64_t frame) {
    if (num_samples_ == 0)
      return {};

    auto ret = std::make_unique<TimestampReadback>(device_, cmdbuf, num_samples_, std::move(queries_), frame);
    num_samples_ = 0;
    queries_ = {};
    return ret;
  }

  // gw2 (#32): the same for a Metal 4 chunk, reading `commit`'s feedback
  std::unique_ptr<TimestampReadback>
  flush(const gw2::Mtl4Commit *commit, uint64_t frame) {
    if (num_samples_ == 0)
      return {};

    auto ret = std::make_unique<TimestampReadback>(device_, commit, num_samples_, std::move(queries_), frame);
    num_samples_ = 0;
    queries_ = {};
    return ret;
  }

  // gw2 (#32): queries waiting for the chunk's flush (either kind)
  bool
  pending() const {
    return num_samples_ != 0 || !estimated_.empty();
  }

  // gw2 (#24): a query marked without an encoder of its own (DXMT_TIMESTAMP_MODE estimate)
  void
  markQuery(TimestampQuery *query, uint64_t position) {
    estimated_.push_back({query, position});
  }

  // gw2 (#24): `positions`: 2 x the chunk's encoders
  std::unique_ptr<TimestampEstimateReadback>
  flushEstimated(WMT::CommandBuffer cmdbuf, uint64_t positions, uint64_t frame) {
    if (estimated_.empty())
      return {};

    auto ret = std::make_unique<TimestampEstimateReadback>(cmdbuf, positions, std::move(estimated_), frame);
    estimated_ = {};
    return ret;
  }

  // gw2 (#32): the same for a Metal 4 chunk's first commit
  std::unique_ptr<TimestampEstimateReadback>
  flushEstimated(const gw2::Mtl4Commit *commit, uint64_t positions, uint64_t frame) {
    if (estimated_.empty())
      return {};

    auto ret = std::make_unique<TimestampEstimateReadback>(commit, positions, std::move(estimated_), frame);
    estimated_ = {};
    return ret;
  }

private:
  uint64_t num_samples_ = 0;
  TimestampQueryList queries_;
  TimestampQueryList estimated_; // gw2 (#24)
  WMT::Device device_;
};

struct QueryReadbacks {
  std::unique_ptr<VisibilityResultReadback> visibility;
  std::unique_ptr<TimestampReadback> timestamp;
  std::unique_ptr<TimestampEstimateReadback> timestamp_estimate; // gw2 (#24)
  // gw2 (#224): the record of the chunk's present pass (gw2::presentPassRecord), with DXMT_STATS only
  uint32_t present_commit = gw2::kNoPresentCommit;
  gw2::PresentFenceChunk present_fences; // gw2 (#353): Metal 4: for the line at a device error
  std::unique_ptr<gw2::PassTimingReadback> pass_timing; // gw2 (sl-on-mac): DXMT_PASS_TIMING
};

} // namespace dxmt
