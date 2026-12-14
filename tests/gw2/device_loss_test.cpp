// gw2-test: pure
// gw2-build: clang -std=gnu2x -DDXMT_NATIVE=1 -Isrc/nativemetal -Isrc/winemetal -c src/winemetal/winemetal_thunks.c -o ${OUT}.o
// gw2-build: clang++ -std=c++20 -O1 -pthread -Itests/gw2/shim -Isrc/util -Isrc/winemetal -Isrc/dxmt tests/gw2/device_loss_test.cpp src/dxmt/dxmt_gw2_submission.cpp src/dxmt/dxmt_gw2_mtl4_queue.cpp ${OUT}.o -o $OUT

#include "dxmt_gw2_mtl4_queue.hpp"
#include "dxmt_gw2_submission.hpp"
#include "dxmt_gw2_stats.hpp"
#include "winemetal_thunks.h"
#include "util_cpu_fence.hpp"
#include <cassert>
#include <thread>

using namespace dxmt;
using namespace std::chrono_literals;

namespace dxmt::gw2 {
void registerSection(const char *, SectionFn) {}
bool statsEnabled() { return false; }
void residencyBeforeCommit() {}
bool mtl4DeviceResidencyRequested() { return false; }
}

static uint64_t handles, resets, clears;
static std::atomic<uint64_t> completion, feedback, logs, wakes;
static WMTMtl4CommitFeedback *present;
static WMTCommandBufferStatus status;
static uint64_t commits, blocking;

extern "C" int
wmt_native_dispatch(WMTCall call, void *p) {
  switch (call) {
  case WMTCall_MTLDevice_newMTL4CommandQueue:
  case WMTCall_MTLDevice_newSharedEvent:
  case WMTCall_MTLDevice_newCommandAllocator:
  case WMTCall_MTLDevice_newMTL4CommandBuffer:
    static_cast<unixcall_generic_obj_obj_ret *>(p)->ret = ++handles;
    break;
  case WMTCall_MTLDevice_newResidencySet:
    static_cast<unixcall_mtldevice_newresidencyset *>(p)->ret_set = ++handles;
    break;
  case WMTCall_MTLDevice_newArgumentTable:
    static_cast<unixcall_mtl4_new_argtable *>(p)->ret = ++handles;
    break;
  case WMTCall_MTLSharedEvent_signaledValue: {
    auto &a = *static_cast<unixcall_generic_obj_uint64_ret *>(p);
    a.ret = a.handle == 999 ? completion.load() : feedback.load();
    break;
  }
  case WMTCall_MTLSharedEvent_waitUntilSignaledValue: {
    auto &a = *static_cast<unixcall_mtlsharedevent_waituntilsignaledvalue *>(p);
    a.ret_timeout = (a.event == 999 ? completion : feedback) >= a.value;
    if (!a.ret_timeout)
      std::this_thread::sleep_for(1ms);
    break;
  }
  case WMTCall_MTL4ObservePresent:
    present = static_cast<WMTMtl4CommitFeedback *>(static_cast<unixcall_generic_obj_ptr_noret *>(p)->arg.ptr);
    break;
  case WMTCall_MTLCommandBuffer_status:
    static_cast<unixcall_generic_obj_uint64_ret *>(p)->ret = status;
    break;
  case WMTCall_MTLCommandBuffer_waitUntilCompleted: blocking++; break;
  case WMTCall_MTL4CommandQueue_commit: commits++; break;
  case WMTCall_MTL4CommandAllocator_reset: resets++; break;
  case WMTCall_MTLResidencySet_removeAllAllocations: clears++; break;
  default: break;
  }
  return 0;
}

static void
finish(WMTMtl4CommitFeedback &fb, int code = 0, bool victim = false, bool ignored = false) {
  if (code) {
    WMTFailure failure{code, fb.seq, fb.split, fb.value, feedback.load(), 10, 11, !!fb.shown, 0, 0, ignored};
    WMTReportFailure(static_cast<WMTDeviceLoss *>(fb.loss.ptr), failure, victim, false);
    fb.error = 42;
  }
  auto value = fb.value;
  auto shown = fb.shown;
  __atomic_store_n(&fb.done, 1, __ATOMIC_RELEASE);
  if (!shown && feedback < value)
    feedback = value;
}

struct Fixture {
  gw2::Mtl4Queue *queue = new gw2::Mtl4Queue(WMT::Device{1}, 2);
  Metal4Submission sub{std::unique_ptr<gw2::Mtl4Queue>(queue), WMT::SharedEvent{999}};

  explicit Fixture(bool enabled = true) {
    feedback = completion = logs = wakes = 0;
    commits = resets = clears = blocking = 0;
    present = nullptr;
    status = WMTCommandBufferStatusCommitted;
    if (enabled)
      queue->enableDeviceLoss([](const WMTFailure &) { logs++; }, 100ms);
  }

  WMTMtl4CommitFeedback &submit(uint64_t seq = 1) {
    auto &cb = queue->begin(seq);
    sub.commit(seq);
    if (!queue->loss())
      cb.feedback.value = cb.value;
    return cb.feedback;
  }
};

static void
splitFault(unsigned split) {
  WMTMtl4CommitFeedback *late;
  {
    Fixture f;
    auto &q = *f.queue;
    assert(q.enableMetal3Present());
    auto &first = f.submit();
    auto &last = f.submit();
    q.addMetal3Present(1, WMT::CommandBuffer{20}, 9);
    auto &loss = *q.loss();
    loss.latency(&q, [](void *) { wakes++; });
    CpuFence coherent, latency;
    std::thread map([&] { gw2::DeviceLoss::waitFence(&loss, coherent, 1); });
    std::thread producer([&] { gw2::DeviceLoss::waitFence(&loss, latency, 1); });
    std::thread gpu([&] {
      std::this_thread::sleep_for(10ms);
      finish(last, split == 2 ? 2 : 0);
      if (split == 1)
        finish(first, 2);
    });
    assert(!f.sub.wait(1, 1, false));
    gpu.join();
    map.join();
    producer.join();
    assert(!coherent.signaledValue() && !latency.signaledValue() && wakes == 1);
    assert(!blocking && !f.sub.drain() && !f.sub.retireWaited(1));
    q.retire(1);
    f.submit(2);
    assert(!resets && !clears && commits == 2);
    late = present;
    auto &reason = loss.shared.terminal.first;
    assert(reason.code == 2 && reason.seq == 1 && reason.split == split);
    assert(reason.start == 10 && reason.end == 11 && reason.expected == split);
    if (split == 2)
      finish(first, 4);
    assert(q.removed() && logs == 1 && reason.code == 2);
  }
  finish(*late, 4, false, true);
  assert(static_cast<WMTDeviceLoss *>(late->loss.ptr)->terminal.first.code == 2);
}

int main() {
  auto start = std::chrono::steady_clock::now();
  splitFault(1);
  splitFault(2);
  {
    Fixture f;
    auto &first = f.submit();
    finish(f.submit(), 1, true);
    completion = 1;
    assert(!f.sub.wait(1, 1, false));
    assert(f.queue->loss()->shared.terminal.first.timeout && !resets && !clears);
    finish(first);
    assert(!f.sub.drain());
  }
  {
    Fixture f;
    auto &pending = f.submit();
    assert(f.queue->enableMetal3Present());
    f.queue->addMetal3Present(1, WMT::CommandBuffer{20}, 9);
    status = WMTCommandBufferStatusError;
    finish(*present, 4, false, true);
    assert(!f.sub.wait(1, 1, false));
    auto &reason = f.queue->loss()->shared.terminal.first;
    assert(reason.present && reason.ignored && reason.expected == 9 && !reason.timeout);
    finish(pending);
    assert(!f.sub.drain() && !blocking && !resets && !clears);
  }
  {
    Fixture f;
    finish(f.submit(), 1, true);
    assert(!f.sub.wait(1, 1, false));
    auto &reason = f.queue->loss()->shared.terminal.first;
    assert(reason.timeout && reason.code == 1 && reason.reached == 0);
    assert(!f.sub.drain() && logs == 1 && !resets && !clears);
  }
  for (bool drain : {false, true}) {
    Fixture f;
    f.queue->trackCompletion(WMT::SharedEvent{999}, 1, 1);
    if (drain)
      assert(!f.sub.drain());
    else
      assert(!f.sub.wait(1, 1, false));
    assert(f.queue->removed() && logs == 1 && !resets && !clears);
  }
  {
    Fixture f;
    f.queue->begin(1);
    f.queue->retire(1);
    assert(f.queue->current(1) && !f.sub.drain() && !resets && !clears);
  }
  {
    Fixture f;
    auto &cb = f.submit();
    finish(cb, 1, true);
    assert(f.queue->enableMetal3Present());
    f.queue->addMetal3Present(1, WMT::CommandBuffer{20}, 1);
    status = WMTCommandBufferStatusError;
    finish(*present, 1);
    completion = 1;
    auto result = f.sub.wait(1, 1, false);
    assert(result && f.sub.retire(std::move(*result)));
    assert(resets == 1 && clears == 1 && !logs && !blocking);
    auto &next = f.submit(2);
    assert(&next != &cb);
    finish(next, 1, false, true);
    assert(!f.sub.wait(2, 2, false) && logs == 1);
  }
  {
    Fixture f;
    finish(f.submit());
    std::thread slow([] {
      std::this_thread::sleep_for(120ms);
      completion = 1;
    });
    auto result = f.sub.wait(1, 1, false);
    slow.join();
    assert(result && f.sub.retire(std::move(*result)) && !logs);
    assert(resets == 1 && clears == 1 && f.sub.drain());
  }
  {
    Fixture off(false);
    auto &cb = off.submit();
    finish(cb, 2);
    completion = 1;
    auto result = off.sub.wait(1, 1, false);
    assert(result && result->records()[0].error && off.sub.retire(std::move(*result)));
    assert(!off.queue->removed() && !logs && resets == 1 && clears == 1);
    auto &next = off.submit(2);
    assert(&next == &cb);
    finish(next);
  }
  assert(std::chrono::steady_clock::now() - start < 10s);
}
