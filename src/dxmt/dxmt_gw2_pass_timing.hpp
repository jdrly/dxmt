#pragma once

#include "Metal.hpp"
#include "dxmt_gw2_rp_opt.hpp"
#include "log/log.hpp"

#include <cstdint>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

namespace dxmt::gw2 {

struct PassTimingFrameAccumulator {
  uint64_t frame = 0;
  uint32_t chunks = 0;
  PassTimingChunkSummary totals{};
  std::vector<PassTimingResolvedEntry> entries;

  explicit PassTimingFrameAccumulator(uint64_t f) : frame(f) {}

  ~PassTimingFrameAccumulator() {
    if (chunks == 0)
      return;
    auto top = selectTopPassTimings(entries, kPassTimeTopN);
    for (const auto &e : top)
      Logger::info(formatPassTimeEntry(frame, e, true));
    Logger::info(formatPassTimeEnd(frame, chunks, entries, &totals));
  }

  void
  addChunk(const std::vector<PassTimingResolvedEntry> &chunk_entries, const PassTimingChunkSummary &summary) {
    chunks++;
    totals.valid_count += summary.valid_count;
    totals.total_count += summary.total_count;
    totals.gpu_sum_ms += summary.gpu_sum_ms;
    totals.wall_ms += summary.wall_ms;
    totals.busy_ms += summary.busy_ms;
    totals.v_sum_ms += summary.v_sum_ms;
    totals.f_sum_ms += summary.f_sum_ms;
    totals.vf_ovlp_ms += summary.vf_ovlp_ms;
    entries.insert(entries.end(), chunk_entries.begin(), chunk_entries.end());
  }
};

class PassTimingReadback {
public:
  PassTimingReadback(
      WMT::Device device, WMT::Reference<WMT::CounterSampleBuffer> sample_buffer, uint32_t total_samples,
      const WMTTimestampCalibrationSample &cal_start, uint64_t frame, uint32_t chunk_idx, uint64_t seq_id,
      std::vector<PassTimingEncoderMeta> metas, std::vector<int32_t> slot_to_meta,
      std::shared_ptr<PassTimingFrameAccumulator> accum
  ) :
      device_(device),
      sample_buffer_(std::move(sample_buffer)),
      total_samples_(total_samples),
      cal_start_(toCalPoint(cal_start)),
      frame_(frame),
      chunk_idx_(chunk_idx),
      seq_id_(seq_id),
      metas_(std::move(metas)),
      slot_to_meta_(std::move(slot_to_meta)),
      accum_(std::move(accum)) {}

  ~PassTimingReadback() {
    if (!sample_buffer_ || total_samples_ == 0)
      return;
    WMTTimestampCalibrationSample cal_end_raw = device_.sampleTimestamps();
    double ns_per_tick = computeGpuNsPerTick(cal_start_, toCalPoint(cal_end_raw));
    std::vector<uint64_t> raw(total_samples_, kCounterErrorValue);
    sample_buffer_.resolveCounterRange(0, total_samples_, raw.data(), total_samples_ * sizeof(uint64_t));
    auto resolved = resolvePassTimingEntries(metas_.data(), metas_.size(), raw.data(), raw.size(), ns_per_tick);
    auto summary = summarizePassTimingChunk(resolved);
    Logger::info(formatPassTimeChunk(frame_, chunk_idx_, seq_id_, summary, ns_per_tick));
    for (const auto &e : resolved)
      Logger::info(formatPassTimeEntry(frame_, e, false));
    if (accum_)
      accum_->addChunk(resolved, summary);
  }

  PassTimingReadback(const PassTimingReadback &) = delete;
  PassTimingReadback(PassTimingReadback &&) = delete;

  WMT::CounterSampleBuffer
  sampleBuffer() const {
    return sample_buffer_;
  }

  const PassTimingEncoderMeta *
  slotMeta(unsigned encoder_pos) const {
    if (encoder_pos >= slot_to_meta_.size())
      return nullptr;
    int32_t idx = slot_to_meta_[encoder_pos];
    return idx >= 0 ? &metas_[size_t(idx)] : nullptr;
  }

private:
  static TimestampCalibrationPoint
  toCalPoint(const WMTTimestampCalibrationSample &s) {
    return {s.cpu_timestamp, s.gpu_timestamp, s.host_ns, s.mach_numer, s.mach_denom};
  }

  WMT::Device device_;
  WMT::Reference<WMT::CounterSampleBuffer> sample_buffer_;
  uint32_t total_samples_ = 0;
  TimestampCalibrationPoint cal_start_{};
  uint64_t frame_ = 0;
  uint32_t chunk_idx_ = 0;
  uint64_t seq_id_ = 0;
  std::vector<PassTimingEncoderMeta> metas_;
  std::vector<int32_t> slot_to_meta_;
  std::shared_ptr<PassTimingFrameAccumulator> accum_;
};

template <typename CommandBuffer>
inline auto
timedRenderEncoder(
    CommandBuffer &cmdbuf, WMTRenderPassInfo &info, const PassTimingReadback *timing, unsigned enc_pos
) {
  if constexpr (std::is_same_v<CommandBuffer, WMT::CommandBuffer>) {
    if (timing) {
      if (auto *tm = timing->slotMeta(enc_pos)) {
        WMTRenderSampleBufferAttachmentInfo att{};
        att.sample_buffer = timing->sampleBuffer();
        att.start_of_vertex_sample_index = tm->sample_base;
        att.end_of_vertex_sample_index = tm->sample_base + 1;
        att.start_of_fragment_sample_index = tm->sample_base + 2;
        att.end_of_fragment_sample_index = tm->sample_base + 3;
        return cmdbuf.renderCommandEncoderWithSampleBuffers(info, &att, 1);
      }
    }
  }
  return cmdbuf.renderCommandEncoder(info);
}

template <typename CommandBuffer>
inline auto
timedComputeEncoder(CommandBuffer &cmdbuf, bool concurrent, const PassTimingReadback *timing, unsigned enc_pos) {
  if constexpr (std::is_same_v<CommandBuffer, WMT::CommandBuffer>) {
    if (timing) {
      if (auto *tm = timing->slotMeta(enc_pos)) {
        WMTSampleBufferAttachmentInfo att{};
        att.sample_buffer = timing->sampleBuffer();
        att.start_of_encoder_sample_index = tm->sample_base;
        att.end_of_encoder_sample_index = tm->sample_base + 1;
        return cmdbuf.computeCommandEncoderWithSampleBuffers(concurrent, &att, 1);
      }
    }
  }
  return cmdbuf.computeCommandEncoder(concurrent);
}

template <typename CommandBuffer>
inline auto
timedBlitEncoder(CommandBuffer &cmdbuf, const PassTimingReadback *timing, unsigned enc_pos) {
  if constexpr (std::is_same_v<CommandBuffer, WMT::CommandBuffer>) {
    if (timing) {
      if (auto *tm = timing->slotMeta(enc_pos)) {
        WMTSampleBufferAttachmentInfo att{};
        att.sample_buffer = timing->sampleBuffer();
        att.start_of_encoder_sample_index = tm->sample_base;
        att.end_of_encoder_sample_index = tm->sample_base + 1;
        return cmdbuf.blitCommandEncoderWithSampleBuffers(&att, 1);
      }
    }
  }
  return cmdbuf.blitCommandEncoder();
}

} // namespace dxmt::gw2
