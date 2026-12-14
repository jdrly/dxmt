// gw2-test: pure
// gw2-build: clang -std=gnu2x -DDXMT_NATIVE=1 -Isrc/nativemetal -Isrc/winemetal -c src/winemetal/winemetal_thunks.c -o ${OUT}.o
// gw2-build: clang -std=gnu2x -O2 -c src/winemetal/unix/flight.c -o ${OUT}.flight.o
// gw2-build: clang++ -std=c++20 -O1 -pthread -Itests/gw2/shim -Isrc/util -Isrc/winemetal -Isrc/dxmt tests/gw2/device_loss_test.cpp src/dxmt/dxmt_gw2_submission.cpp src/dxmt/dxmt_gw2_mtl4_queue.cpp ${OUT}.o ${OUT}.flight.o -o $OUT
// gw2-run: "$OUT" "$T/device-loss.flight"

#include "dxmt_gw2_mtl4_queue.hpp"
#include "dxmt_gw2_submission.hpp"
#include "dxmt_gw2_stats.hpp"
#include "winemetal_thunks.h"
#include "util_cpu_fence.hpp"
#include <cassert>
#include <thread>
#include "log/log.hpp"
#include "dxmt_gw2_residency.hpp"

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
static uint64_t commits, blocking, calls;
static std::string line;
extern "C" int _WMTFlight(void *);

extern "C" int
wmt_native_dispatch(WMTCall call, void *p) {
  switch (call) {
  case WMTCall_WMTFlight:
    ++calls;
    return _WMTFlight(p);
  case WMTCall_MTLResidencySet_allocationCount:
    static_cast<unixcall_generic_obj_uint64_ret *>(p)->ret = 7;
    break;
  case WMTCall_MTLCommandBuffer_error:
    static_cast<unixcall_generic_obj_obj_ret *>(p)->ret = 42;
    break;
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
  case WMTCall_MTL4CommandAllocator_reset:
    ++resets;
    static_cast<unixcall_generic_obj_uint64_ret *>(p)->ret = 512;
    break;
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

static std::string readDump(const char *path) {
  std::ifstream in(path);
  return {std::istreambuf_iterator<char>(in), {}};
}

static void errors(const char *path) {
  assert(!calls);
  gw2::Flight m4(path);
  gw2::flight = &m4;
  Logger::on_error = [](auto &message) {
    if (message.starts_with("Metal 4: chunk run")) {
      assert(line.empty());
      line = message;
    }
  };
  {
    Fixture f;
    finish(f.submit());
    completion = 1;
    auto completed = f.sub.wait(1, 1, false);
    assert(completed && f.sub.retire(std::move(*completed)));
    std::atomic_uint64_t depth{4};
    f.queue->setDepth(&depth);
    f.queue->setFrame(3, 18);
    gw2::residencyTotals = {12, 12, 9, 6};
    auto &first = f.submit(3);
    first.queued = 9.5;
    auto &last = f.submit(3);
    assert(!std::ifstream(path));
    gw2::residencyTotals = {16, 15, 11, 7};
    finish(first, 2);
    gw2::residencyTotals = {};
    assert(!f.sub.wait(3, 3, false));
    assert(line.find("seq=3 frame=18 split=1 resetBytes=512 resetAge=2 inFlight=4 adds=4 removes=3 "
                     "textureRemoves=2 commits=1 chunkSet=1 allocations=7") != std::string::npos);
    assert(line.find("cb=1 queueMs=500.000 gpuMs=1000.000") != std::string::npos);
    assert(line.find("cb=2 queueMs=unknown gpuMs=unknown") != std::string::npos);
    finish(last, 2);
    assert(f.queue->removed());
    auto text = readDump(path);
    assert(text.find("commit4 seq=3 frame=18 cb=1") != std::string::npos &&
         text.find("error4 seq=3 frame=18 cb=1") != std::string::npos);
  }
  Logger::on_error = nullptr;
  {
    Fixture watch(false);
    assert(!watch.queue->loss());
    auto &cb = watch.submit();
    finish(cb, 2);
    completion = 1;
    auto completed = watch.sub.wait(1, 1, false);
    assert(completed && watch.sub.retire(std::move(*completed)) && !watch.queue->removed());
    assert(resets == 1 && !logs);
    m4.retirement(1, false);
    auto text = readDump(path);
    assert(text.find("reason=command-buffer") == text.rfind("reason=command-buffer"));
    auto later = text.substr(text.find("reason=retirement"));
    auto error = later.find("error4 seq=1 ");
    assert(error != std::string::npos && error == later.rfind("error4 seq=1 "));
    assert(text.find("RetirementRefused seq=1") != std::string::npos);
  }
  std::remove(path);
  gw2::Flight m3(path);
  gw2::flight = &m3;
  Metal3Submission sub(2, {[] { return WMT::CommandBuffer{1}; }, [] {},
                           [](uint64_t) { return std::span<WMT::Reference<WMT::CommandBuffer>>{}; },
                           [] { return false; }, {}});
  sub.flightFrame(20);
  sub.begin(8);
  sub.flightPresent(8);
  sub.commit(8);
  status = WMTCommandBufferStatusError;
  assert(sub.wait(8, 0, false));
  auto text = readDump(path);
  assert(text.find("present3 seq=8 frame=20 cb=1") != std::string::npos &&
         text.find("commit3 seq=8 frame=20 cb=1") != std::string::npos);
  assert(text.find("error3 seq=8 frame=20 cb=1") != std::string::npos);
  std::remove(path);
  gw2::flight = nullptr;
}

int main(int, char **argv) {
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
  errors(argv[1]);
  assert(std::chrono::steady_clock::now() - start < 10s);
}
