#pragma once

#include "winemetal_device_loss.h"
#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <mutex>
#include <thread>

namespace dxmt::gw2 {

class DeviceLoss {
public:
  using Clock = std::chrono::steady_clock;
  using Log = void (*)(const WMTFailure &);
  explicit DeviceLoss(Log log, Clock::duration grace = std::chrono::seconds(5)) : observe_only(!log), log_(log), grace_(grace) {}

  WMTDeviceLoss shared{};
  std::function<void()> diagnostic;
  const bool observe_only;

  bool removed() {
    bool terminal = !observe_only && published(shared.terminal);
    if (published(shared.diagnostic) && diagnostic)
      diagnostic();
    if (!terminal)
      return false;
    if (!logged_.test_and_set()) {
      log_(shared.terminal.first);
      std::lock_guard lock(mutex_);
      for (auto [handle, wake] : latency_)
        wake(handle);
    }
    return true;
  }

  void latency(void *handle, void (*wake)(void *)) {
    std::lock_guard lock(mutex_);
    if (!wake)
      latency_.erase(handle);
    else if (logged_.test())
      wake(handle);
    else
      latency_[handle] = wake;
  }

  void cancel(uint64_t seq) {
    WMTFailure failure{};
    failure.seq = seq;
    failure.code = -1;
    WMTRecordFailure(&shared.terminal, failure);
    removed();
  }

  template <class Poll>
  bool wait(uint64_t seq, uint64_t expected, Poll poll) {
    auto since = Clock::now();
    uint64_t last = 0;
    bool suspect = published(shared.suspect);
    while (!removed()) {
      uint64_t reached = 0;
      if (poll(reached))
        return !removed();
      if (observe_only)
        continue;
      auto now = Clock::now();
      if (reached > last) {
        since = now;
        last = reached;
      }
      if (!suspect && published(shared.suspect)) {
        suspect = true;
        since = now;
      }
      if (now - since >= (suspect ? grace_ : grace_ * 6)) {
        auto failure = suspect ? shared.suspect.first : WMTFailure{};
        failure.timeout = 1;
        failure.seq = seq;
        failure.expected = expected;
        failure.reached = reached;
        WMTRecordFailure(&shared.terminal, failure);
      }
    }
    return false;
  }

  template <class Ready>
  bool until(uint64_t seq, uint64_t expected, Ready ready) {
    return wait(seq, expected, [&](uint64_t &reached) {
      if (ready(reached))
        return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      return false;
    });
  }

  template <class Fence>
  static void waitFence(DeviceLoss *loss, Fence &fence, uint64_t value) {
    if (loss)
      loss->until(0, value, [&](uint64_t &reached) {
        reached = fence.signaledValue();
        return reached >= value;
      });
    else
      fence.wait(value);
  }

private:
  static bool published(const WMTFailureLatch &failure) {
    return __atomic_load_n(&failure.state, __ATOMIC_ACQUIRE) == 2;
  }
  std::atomic_flag logged_{};
  std::mutex mutex_;
  std::map<void *, void (*)(void *)> latency_;
  Log log_;
  Clock::duration grace_;
};

} // namespace dxmt::gw2
