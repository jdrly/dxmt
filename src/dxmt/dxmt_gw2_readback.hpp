#pragma once

#include "dxmt_gw2_stats.hpp"
#include <atomic>
#include <cstdint>

namespace dxmt::gw2 {

struct CopySource {
  uint32_t kind, format, width, height, depth;
  uint64_t bytes;

  static CopySource
  buffer(uint32_t size) {
    return {1, 0, size, 1, 1, size};
  }

  template <typename Dimension, typename Command>
  static CopySource
  texture(const Command &cmd, bool compressed) {
    Dimension kind;
    cmd.pSrc->GetType(&kind);
    auto size = cmd.SrcSize;
    uint64_t block = compressed ? 4 : 1;
    auto bytes = ((size.width + block - 1) / block) * ((size.height + block - 1) / block) *
                 size.depth * cmd.DstFormat.BytesPerTexel;
    return {uint32_t(kind), uint32_t(cmd.Src.Format), uint32_t(size.width), uint32_t(size.height),
            uint32_t(size.depth), bytes};
  }
};

struct StagingCopy {
  CopySource source;
  uint64_t seq, frame;
  int64_t time;
};

struct DeferredCopies {
  static constexpr unsigned capacity = 32;
  CopySource sources[capacity];

  template <typename List, typename Queue>
  void
  replay(const List &writes, Queue &queue, uint64_t seq) const {
    if (writes.empty())
      return;
    auto time = nowNs();
    auto frame = queue.CurrentFrameSeq();
    for (size_t i = 0; i < writes.size(); ++i) {
      auto source = writes.size() - i > capacity ? CopySource{} : sources[i % capacity];
      writes[i]->gw2_copy = {source, seq, frame, time};
    }
  }
};

template <typename Context, typename Resource, typename Describe>
void
recordCopy(bool enabled, Context &context, Resource &dst, Describe describe) {
  if (!enabled)
    return;
  if constexpr (requires { context.current_cmdlist; }) {
    auto &list = *context.current_cmdlist.ptr();
    list.gw2_copies.sources[list.written_staging_resources.size() % DeferredCopies::capacity] = describe();
  } else {
    auto &queue = context.cmd_queue;
    dst.gw2_copy = {describe(), queue.CurrentSeqId(), queue.CurrentFrameSeq(), nowNs()};
  }
}

struct Readback {
  StagingCopy copy;
  uint64_t frame, coherent, required;
  uint32_t type, flags;
  int64_t map_ns, wait_ns;
  bool flushed;
};

class ReadbackLog {
public:
  void
  record(const Readback &event) {
    State expected = Empty;
    if (state_.compare_exchange_strong(expected, Writing, std::memory_order_acquire)) {
      event_ = event;
      state_.store(Ready, std::memory_order_release);
    }
  }

  std::string drain(int64_t now);

private:
  enum State : uint32_t { Empty, Writing, Ready, Done };
  std::atomic<State> state_{Empty};
  Readback event_;
  int64_t next_ = 0;
  unsigned emitted_ = 0;
};

extern ReadbackLog readbacks;

} // namespace dxmt::gw2
