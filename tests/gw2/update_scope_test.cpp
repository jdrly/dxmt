// gw2-test: pure
// gw2-build: clang++ -std=c++20 -DGW2_TEST_REAL_ENV -Itests/gw2/shim -Isrc/dxmt tests/gw2/update_scope_test.cpp src/dxmt/dxmt_gw2_stats.cpp src/dxmt/dxmt_gw2_map.cpp src/dxmt/dxmt_gw2_switches.cpp -o $OUT
// gw2-run: DXMT_STATS=1 "$OUT" on
// gw2-run: DXMT_STATS=0 "$OUT" off
//
// gw2 (#145): host-side test of gw2::UpdateScope, the counting of an UpdateSubresource that the
// immediate context handles in one call, without its Map and Unmap. MAP and PACE must count what the
// two calls' MapScopes and ApiScopes counted (the issue's acceptance: dcb.discard and dcb.unmap keep
// their counts whichever way the update is made), and both lines must take the one timed interval.
// gw2 (#150): a Map's MapScope takes its ApiScope's interval (two clock reads a timed call), and the
// clock's floor makes an empty interval read 0 on average. Simulated Win32 threads (shim/windows.h).
// gw2 (#390): a blocking staging Map is timed every time at scale 1 alongside 1,000 fast-path maps
// in the same frame; UpdateScope::beginCopy times the copy phase into dcb.copy and PACE's map
// without inflating MAP calls=; Api::Set samples 1 in 64.
// Run it on the Mac:
//
//   clang++ -std=c++20 -Itests/gw2/shim -Isrc/dxmt tests/gw2/update_scope_test.cpp \
//     src/dxmt/dxmt_gw2_stats.cpp src/dxmt/dxmt_gw2_map.cpp src/dxmt/dxmt_gw2_switches.cpp -o /tmp/update_scope_test && /tmp/update_scope_test

#include "dxmt_gw2_map.hpp"
#include "dxmt_gw2_readback.hpp"
#include "log/log.hpp"
#include <windows.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

namespace dxmt::gw2 {
// Stubs for dxmt_dynamic.cpp symbols referenced by dxmt_gw2_map.cpp's MAP section.
RenameQueues
renameQueues() {
  return {};
}
uint32_t
renameTrimAge() {
  return 0;
}
} // namespace dxmt::gw2

using namespace dxmt::gw2;

static int failures = 0;
#define CHECK(cond)                                                                                \
  do {                                                                                             \
    if (!(cond)) {                                                                                 \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                  \
      failures++;                                                                                  \
    }                                                                                              \
  } while (0)

constexpr unsigned kDefCb = (unsigned)MapKind::DefCb;
constexpr unsigned kCb = (unsigned)MapKind::Cb;
constexpr unsigned kStaging = (unsigned)MapKind::Staging;
constexpr unsigned kRead = (unsigned)MapOp::Read;
constexpr unsigned kDiscard = (unsigned)MapOp::Discard;
constexpr unsigned kNoOverwrite = (unsigned)MapOp::NoOverwrite;
constexpr unsigned kUnmap = (unsigned)MapOp::Unmap;
constexpr unsigned kCopy = (unsigned)MapOp::Copy;
constexpr unsigned kMap = (unsigned)Api::Map;
constexpr unsigned kSet = (unsigned)Api::Set;

static uint32_t
peekDraw(const ApiThread &t) {
  uint32_t x = t.sample_state;
  if (!x)
    x = (t.tid.load(std::memory_order_relaxed) * 2654435761u) | 1u;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  return x;
}

// The nested path, which the base context's UpdateSubresource1 still takes: Map, then Unmap, each with
// its own ApiScope and MapScope (d3d11_context_impl.cpp).
static void
nestedUpdate(MapCounters &c, ApiThreadCache &cache, MapOp op) {
  {
    ApiScope api(Api::Map, true, &cache);
    MapScope map(c, MapKind::DefCb, op, api);
  }
  {
    ApiScope api(Api::Map, true, &cache);
    MapScope map(c, MapKind::DefCb, MapOp::Unmap, api);
  }
}

static void
spinNs(int64_t ns) {
  int64_t t0 = nowNs();
  while (nowNs() - t0 < ns) {
  }
}

static void
testReadback(bool on) {
  struct Resource {
    StagingCopy gw2_copy;
  } dst{};
  struct Queue {
    uint64_t CurrentSeqId() { return 73; }
    uint64_t CurrentFrameSeq() { return 12; }
  };
  struct Context {
    Queue cmd_queue;
  } context;
  ApiThreadCache cache;
  CHECK(cache.stats() == on);
  struct Texture {
    unsigned descriptions = 0;
    void GetType(unsigned *kind) {
      ++descriptions;
      *kind = 3;
    }
  } texture;
  struct {
    Texture *pSrc;
    struct { unsigned Format; } Src;
    struct { unsigned BytesPerTexel; } DstFormat;
    struct { uint64_t width, height, depth; } SrcSize;
  } cmd{&texture, {28}, {4}, {16, 8, 1}};
  auto reads = fake::qpc_reads;
  recordCopy(cache.stats(), context, dst, [&] {
    return CopySource::texture<unsigned>(cmd, false);
  });
  CHECK(texture.descriptions == unsigned(on));
  CHECK(fake::qpc_reads - reads == unsigned(on));
  if (!on) {
    CHECK(dst.gw2_copy.seq == 0);
    return;
  }
  Readback event{dst.gw2_copy, 15, 70, 73, 1, 0, dst.gw2_copy.time + 1'250'000, 49'125'000, true};
  cmd.SrcSize = {7, 3, 1};
  cmd.DstFormat.BytesPerTexel = 8;
  CHECK(CopySource::texture<unsigned>(cmd, true).bytes == 16);
  DeferredCopies deferred;
  Resource first{}, last{};
  std::vector<Resource *> writes(DeferredCopies::capacity + 1, &last);
  writes.front() = &first;
  for (auto &source : deferred.sources)
    source = CopySource::buffer(16);
  deferred.sources[0] = CopySource::buffer(64);
  reads = fake::qpc_reads;
  deferred.replay(writes, context.cmd_queue, 91);
  CHECK(fake::qpc_reads == reads + 1);
  CHECK(first.gw2_copy.source.kind == 0 && first.gw2_copy.seq == 91);
  CHECK(last.gw2_copy.source.bytes == 64 && last.gw2_copy.frame == 12);
  CHECK(last.gw2_copy.time == first.gw2_copy.time);

  ReadbackLog log;
  log.record(event);
  event.copy.source = CopySource::buffer(32);
  event.flushed = false;
  log.record(event);
  CHECK(log.drain(0) == "frame=15 kind=tex2d format=28 size=16x8x1 bytes=512 seq=73 map=read flags=0 "
                        "coherent=70 required=73 flush=map wait.ms=49.125 age.frames=3 age.ms=1.250");
  for (int i = 1; i <= 128; ++i) {
    log.record(event);
    int64_t now = i * 2'000'000'000LL;
    CHECK(log.drain(now - 1).empty());
    auto line = log.drain(now);
    CHECK(line.empty() == (i == 128));
    if (i < 128) {
      CHECK(line.find("kind=buf format=0 size=32x1x1 bytes=32") != std::string::npos);
      CHECK(line.find("flush=none") != std::string::npos);
    }
  }
}

int
main(int argc, char **argv) {
  bool on = argc == 1 || std::strcmp(argv[1], "on") == 0;
  testReadback(on);
  if (!on)
    return failures != 0;
  fake::tid = 7; // never presents: PACE's calls and time go to the other threads' pool
  CHECK(statsEnabled());

  // Counts: the same buckets, and two PACE map calls an update, either way.
  {
    ApiThreadCache cache_a, cache_b;
    MapCounters nested, one;
    otherDrain();
    for (int i = 0; i < 1000; i++)
      nestedUpdate(nested, cache_a, i % 4 ? MapOp::Discard : MapOp::NoOverwrite);
    uint64_t nested_pace = otherDrain().calls[(unsigned)Api::Map];
    for (int i = 0; i < 1000; i++) {
      UpdateScope u(one, MapKind::DefCb, i % 4 ? MapOp::Discard : MapOp::NoOverwrite, cache_b);
    }
    uint64_t one_pace = otherDrain().calls[(unsigned)Api::Map];
    CHECK(std::memcmp(nested.calls, one.calls, sizeof(one.calls)) == 0);
    CHECK(one.calls[kDefCb][kDiscard] == 750);
    CHECK(one.calls[kDefCb][kNoOverwrite] == 250);
    CHECK(one.calls[kDefCb][kUnmap] == 1000);
    CHECK(nested_pace == 2000);
    CHECK(one_pace == 2000);
    CHECK(one.dirty);
    CHECK(one.ns[kDefCb][kUnmap] == 0); // the time goes on the Map's bucket
  }

  // Inside another entry point's scope, PACE leaves the update to the outer scope, as a nested
  // ApiScope does; MAP still counts it.
  {
    ApiThreadCache cache;
    MapCounters one;
    otherDrain();
    {
      ApiScope outer(Api::Flush, false, &cache);
      UpdateScope u(one, MapKind::DefCb, MapOp::Discard, cache);
    }
    ApiTotals t = otherDrain();
    CHECK(t.calls[(unsigned)Api::Map] == 0);
    CHECK(t.calls[(unsigned)Api::Flush] == 1);
    CHECK(one.calls[kDefCb][kDiscard] == 1);
    CHECK(one.calls[kDefCb][kUnmap] == 1);
    CHECK(apiThread().depth == 0);
  }

  // Time: 1 in 64 timed and scaled by 64 (#150); MAP and PACE take the same interval. Each timed
  // update is checked against the same clock, read right before and after it (#239): its interval,
  // less the floor, lies inside that bracket and holds the spin. A pause on the runner only widens
  // the bracket, so it can't fail this. Against the loop's wall time it could: a pause inside a timed
  // update counts 64 times in the estimate and once in the wall time. A scale applied twice or not at
  // all puts the timed updates outside (all 61 when I tried both; a pause can let one of them in).
  {
    ApiThreadCache cache;
    MapCounters one;
    otherDrain();
    constexpr int kUpdates = 4096;
    constexpr int64_t kSpin = 2000, kScale = 64;
    int64_t floor_ns = clockFloorNs();
    int timed = 0, outside = 0;
    for (int i = 0; i < kUpdates; i++) {
      int64_t before = one.ns[kDefCb][kDiscard], b0 = nowNs();
      {
        UpdateScope u(one, MapKind::DefCb, MapOp::Discard, cache);
        spinNs(kSpin);
      }
      int64_t bracket = nowNs() - b0, ns = one.ns[kDefCb][kDiscard] - before;
      if (ns) {
        timed++;
        outside += ns < kScale * (kSpin - floor_ns) || ns > kScale * bracket;
      }
    }
    int64_t pace_ns = otherDrain().ns[kMap];
    int64_t map_ns = one.ns[kDefCb][kDiscard];
    CHECK(pace_ns == map_ns);
    CHECK(outside == 0);
    CHECK(timed > kUpdates / kScale / 2 && timed < kUpdates / kScale * 2); // the thread's draws: the same every run
    std::printf("timed estimate %.2f ms: %d of %d updates timed, %d outside their bracket\n", map_ns / 1e6, timed,
                kUpdates, outside);
  }

  // gw2 (#150): the clock's floor is its own cost, and sinceNs takes it off once. The interval's end,
  // put back together from what sinceNs returned, lies between its start and a read taken right
  // after. That holds exactly on any machine. Without the floor taken off, or with it taken off
  // twice, it lands a floor past one end, which an empty interval of 0 or one clock step (100 ns)
  // misses most of the time.
  {
    int64_t floor_ns = clockFloorNs();
    CHECK(floor_ns > 0 && floor_ns < 1000);
    int outside = 0;
    for (int i = 0; i < 1000; i++) {
      int64_t t0 = nowNs();
      int64_t t1 = sinceNs(t0) + t0 + floor_ns;
      int64_t after = nowNs();
      outside += t1 < t0 || t1 > after;
    }
    CHECK(outside == 0);

    // On the real clock an empty interval reads 0 on average, but only while the clock costs what it
    // did when the floor was measured. On GitHub's virtual machines that cost moves by tens of ns
    // between the two (#179), so this bound only catches a floor that is wildly off. The median of 9
    // groups' means, so a preempted group doesn't count.
    double mean[9];
    for (auto &m : mean) {
      int64_t sum = 0;
      for (int i = 0; i < 1000; i++) {
        int64_t t0 = nowNs();
        sum += sinceNs(t0);
      }
      m = sum / 1000.0;
    }
    std::nth_element(mean, mean + 4, mean + 9);
    CHECK(std::fabs(mean[4]) < 1000);
    std::printf("clock floor %lld ns, empty interval %.2f ns, %d of 1000 outside\n", (long long)floor_ns, mean[4],
                outside);
  }

  // gw2 (#150): a buffer's Map, sampled 1 in 64: MAP takes the ApiScope's interval, so both lines read
  // the same time and a timed call reads the clock twice. Before, PACE and MAP each timed 1 in 16 with
  // their own two reads: kCalls / 4 reads.
  {
    ApiThreadCache cache;
    MapCounters c;
    otherDrain();
    clockFloorNs();
    constexpr int kCalls = 64 * 256;
    uint64_t reads0 = fake::qpc_reads;
    for (int i = 0; i < kCalls; i++) {
      ApiScope api(Api::Map, true, &cache);
      MapScope map(c, MapKind::DefCb, MapOp::Discard, api);
    }
    uint64_t reads = fake::qpc_reads - reads0;
    ApiTotals t = otherDrain();
    CHECK(t.calls[kMap] == kCalls);
    CHECK(c.calls[kDefCb][kDiscard] == kCalls);
    CHECK(t.ns[kMap] == c.ns[kDefCb][kDiscard]);
    CHECK(reads % 2 == 0);
    CHECK(reads > kCalls / 64 && reads < kCalls / 16); // about 2 x 256
    std::printf("buffer maps: %d calls, %llu clock reads\n", kCalls, (unsigned long long)reads);
  }

  // A texture's Map is timed on every call, at scale 1: on the ApiScope's interval when it times the
  // call, else on MAP's own. Two reads a call either way, and the total stays within the wall time
  // (the ApiScope's scale, 64, on its timed calls would double it).
  {
    ApiThreadCache cache;
    MapCounters c;
    otherDrain();
    constexpr int kCalls = 1024;
    uint64_t reads0 = fake::qpc_reads;
    for (int i = 0; i < kCalls; i++) {
      ApiScope api(Api::Map, true, &cache);
      MapScope map(c, MapKind::Tex, MapOp::Write, api);
    }
    CHECK(fake::qpc_reads - reads0 == 2 * kCalls);
    MapCounters spun;
    int64_t t0 = nowNs();
    for (int i = 0; i < kCalls; i++) {
      ApiScope api(Api::Map, true, &cache);
      MapScope map(spun, MapKind::Tex, MapOp::Write, api);
      spinNs(1000);
    }
    int64_t wall = nowNs() - t0;
    int64_t ns = spun.ns[(unsigned)MapKind::Tex][(unsigned)MapOp::Write];
    CHECK(ns > 0.8 * kCalls * 1000 && ns <= wall);
    otherDrain();
  }

  // gw2 (#390): one blocking staging Map (unscaled) and 1,000 fast-path buffer maps (sampled 1 in
  // 64, scaled) in the same presenting-thread frame. Tested twice: once positioned so the staging
  // Map's draw WOULD have been sampled (would have multiplied 30 ms by 64 = 1,920 ms before #390),
  // and once on an unsampled draw (would have dropped the 30 ms wait before #390).
  {
    fake::tid = 42;
    takeThreadInterval(); // mark this thread as the presenting thread
    ApiThreadCache cache;
    ApiThread &t = cache.get();
    constexpr int kFastBefore = 500, kFastAfter = 500;
    constexpr int kWaitMs = 30;
    for (bool want_sample_hit : {true, false}) {
      // Advance sample_state so that after kFastBefore fast-path draws, the next draw would
      // match want_sample_hit if staging Map drew from the sampler.
      for (int tries = 0; tries < 10000; tries++) {
        ApiThread probe;
        probe.tid.store(t.tid.load(std::memory_order_relaxed), std::memory_order_relaxed);
        probe.sample_state = t.sample_state;
        for (int i = 0; i < kFastBefore; i++)
          probe.draw();
        if (((peekDraw(probe) >> (32 - sampleBits(Api::Map))) == 0) == want_sample_hit)
          break;
        t.draw();
      }

      MapCounters c;
      takeThreadInterval();
      int64_t real_ns = 0;
      {
        int64_t t0 = nowNs();
        for (int i = 0; i < kFastBefore; i++) {
          ApiScope api(Api::Map, true, &cache);
          MapScope map(c, MapKind::Cb, MapOp::Discard, api);
        }
        real_ns += nowNs() - t0;
      }
      uint64_t staging_reads0 = fake::qpc_reads;
      int64_t staging_t0 = nowNs();
      {
        // Non-fast-path (staging): Map passes sampled=false since #390.
        ApiScope api(Api::Map, false, &cache);
        MapScope map(c, MapKind::Staging, MapOp::Read, api);
        std::this_thread::sleep_for(std::chrono::milliseconds(kWaitMs));
      }
      int64_t staging_wall = nowNs() - staging_t0;
      uint64_t staging_reads = fake::qpc_reads - staging_reads0 - 2; // minus staging_t0 and staging_wall reads
      real_ns += staging_wall;
      {
        int64_t t0 = nowNs();
        for (int i = 0; i < kFastAfter; i++) {
          ApiScope api(Api::Map, true, &cache);
          MapScope map(c, MapKind::Cb, MapOp::Discard, api);
        }
        real_ns += nowNs() - t0;
      }

      ThreadInterval iv = takeThreadInterval();
      int64_t pace_map_ns = iv.api.ns[kMap];
      int64_t staging_ns = c.ns[kStaging][kRead];
      int64_t fast_ns = c.ns[kCb][kDiscard];
      CHECK(iv.api.calls[kMap] == kFastBefore + 1 + kFastAfter);
      CHECK(c.calls[kStaging][kRead] == 1);
      CHECK(c.calls[kCb][kDiscard] == kFastBefore + kFastAfter);
      CHECK(staging_reads == 2); // shared between ApiScope and MapScope
      CHECK(pace_map_ns == staging_ns + fast_ns);
      CHECK(staging_ns >= int64_t(0.9 * kWaitMs * 1'000'000) && staging_ns <= staging_wall);
      double err = std::fabs(double(pace_map_ns - real_ns)) / double(real_ns);
      CHECK(err <= 0.10);
      std::printf("staging+1000 fast (hit=%d): map=%.2f ms, real=%.2f ms (err=%.1f%%)\n", int(want_sample_hit),
                  pace_map_ns / 1e6, real_ns / 1e6, err * 100.0);
    }
  }

  // gw2 (#390): UpdateScope::beginCopy() separates map time (dcb.discard) and copy time (dcb.copy)
  // on one 1-in-64 draw (3 clock reads per timed update), adds both to PACE's map, and keeps MAP
  // calls= at 2 per update (discard + unmap, not copy).
  {
    fake::tid = 7;
    ApiThreadCache cache;
    MapCounters c;
    otherDrain();
    for (int i = 0; i < 1000; i++) {
      UpdateScope u(c, MapKind::DefCb, i % 4 ? MapOp::Discard : MapOp::NoOverwrite, cache);
      u.beginCopy();
    }
    ApiTotals pace = otherDrain();
    CHECK(pace.calls[kMap] == 2000);
    CHECK(c.calls[kDefCb][kDiscard] == 750);
    CHECK(c.calls[kDefCb][kNoOverwrite] == 250);
    CHECK(c.calls[kDefCb][kUnmap] == 1000);
    CHECK(c.calls[kDefCb][kCopy] == 1000);
    CHECK(c.ns[kDefCb][kUnmap] == 0);

    // Format the MAP section: calls= stays 200.0 (not 300.0), and dcb.copy= is present.
    static std::string map_line;
    map_line.clear();
    dxmt::Logger::on_info = [](const std::string &s) {
      if (s.starts_with("MAP "))
        map_line = s;
    };
    c.publish(1);
    emitSections(2000.0, 10);
    dxmt::Logger::on_info = nullptr;
    CHECK(map_line.find("calls=200.0 ") != std::string::npos);
    CHECK(map_line.find("dcb.discard=75.0/") != std::string::npos);
    CHECK(map_line.find("dcb.nooverwrite=25.0/") != std::string::npos);
    CHECK(map_line.find("dcb.unmap=100.0/") != std::string::npos);
    CHECK(map_line.find("dcb.copy=100.0/") != std::string::npos);

    // Separate map and copy timing brackets, 3 clock reads per timed update, PACE == map + copy.
    MapCounters timed_c;
    otherDrain();
    constexpr int kUpdates = 4096;
    constexpr int64_t kMapSpin = 1000, kCopySpin = 3000, kScale = 64;
    int64_t floor_ns = clockFloorNs();
    int timed = 0, map_outside = 0, copy_outside = 0;
    uint64_t scope_reads = 0;
    for (int i = 0; i < kUpdates; i++) {
      int64_t m_before = timed_c.ns[kDefCb][kDiscard], c_before = timed_c.ns[kDefCb][kCopy];
      int64_t b0 = nowNs();
      int64_t mid0 = 0, mid1 = 0;
      uint64_t r0 = fake::qpc_reads;
      uint64_t spin_reads = 0;
      {
        UpdateScope u(timed_c, MapKind::DefCb, MapOp::Discard, cache);
        uint64_t sr0 = fake::qpc_reads;
        spinNs(kMapSpin);
        spin_reads += fake::qpc_reads - sr0;
        mid0 = nowNs();
        spin_reads++;
        u.beginCopy();
        mid1 = nowNs();
        spin_reads++;
        sr0 = fake::qpc_reads;
        spinNs(kCopySpin);
        spin_reads += fake::qpc_reads - sr0;
      }
      scope_reads += (fake::qpc_reads - r0) - spin_reads;
      int64_t b1 = nowNs();
      int64_t dm = timed_c.ns[kDefCb][kDiscard] - m_before;
      int64_t dc = timed_c.ns[kDefCb][kCopy] - c_before;
      if (dm || dc) {
        timed++;
        map_outside += dm < kScale * (kMapSpin - floor_ns) || dm > kScale * (mid1 - b0);
        copy_outside += dc < kScale * (kCopySpin - floor_ns) || dc > kScale * (b1 - mid0);
      }
    }
    int64_t pace_ns = otherDrain().ns[kMap];
    int64_t map_ns = timed_c.ns[kDefCb][kDiscard];
    int64_t copy_ns = timed_c.ns[kDefCb][kCopy];
    CHECK(pace_ns == map_ns + copy_ns);
    CHECK(map_outside == 0);
    CHECK(copy_outside == 0);
    CHECK(timed > kUpdates / kScale / 2 && timed < kUpdates / kScale * 2);
    CHECK(scope_reads == uint64_t(3 * timed));
    std::printf("update+copy: %d of %d timed, map=%.2f ms, copy=%.2f ms, reads=%llu\n", timed, kUpdates,
                map_ns / 1e6, copy_ns / 1e6, (unsigned long long)scope_reads);

    // Nested inside another ApiScope: MAP counts discard/unmap/copy, PACE leaves it to outer.
    MapCounters nested_c;
    otherDrain();
    {
      ApiScope outer(Api::Flush, false, &cache);
      UpdateScope u(nested_c, MapKind::DefCb, MapOp::Discard, cache);
      u.beginCopy();
    }
    ApiTotals nt = otherDrain();
    CHECK(nt.calls[kMap] == 0);
    CHECK(nt.calls[(unsigned)Api::Flush] == 1);
    CHECK(nested_c.calls[kDefCb][kDiscard] == 1);
    CHECK(nested_c.calls[kDefCb][kUnmap] == 1);
    CHECK(nested_c.calls[kDefCb][kCopy] == 1);
  }

  // gw2 (#390): Api::Set (SRV and sampler setters) samples 1 in 64 and scales by 64.
  {
    CHECK(sampleBits(Api::Set) == 6);
    CHECK(std::strcmp(kApiNames[kSet], "set") == 0);
    fake::tid = 42;
    takeThreadInterval();
    ApiThreadCache cache;
    constexpr int kCalls = 4096;
    constexpr int64_t kSpin = 2000, kScale = 64;
    int64_t floor_ns = clockFloorNs();
    int timed = 0, outside = 0;
    uint64_t scope_reads = 0;
    int64_t prev_ns = 0;
    for (int i = 0; i < kCalls; i++) {
      int64_t b0 = nowNs();
      uint64_t r0 = fake::qpc_reads, spin_reads = 0;
      {
        ApiScope api(Api::Set, true, &cache);
        uint64_t sr0 = fake::qpc_reads;
        spinNs(kSpin);
        spin_reads = fake::qpc_reads - sr0;
      }
      scope_reads += (fake::qpc_reads - r0) - spin_reads;
      int64_t bracket = nowNs() - b0;
      int64_t cur_ns = cache.get().interval.api.ns[kSet];
      int64_t delta = cur_ns - prev_ns;
      prev_ns = cur_ns;
      if (delta) {
        timed++;
        outside += delta < kScale * (kSpin - floor_ns) || delta > kScale * bracket;
      }
    }
    ThreadInterval iv = takeThreadInterval();
    CHECK(iv.api.calls[kSet] == kCalls);
    CHECK(iv.api.calls[kMap] == 0);
    CHECK(outside == 0);
    CHECK(timed > kCalls / kScale / 2 && timed < kCalls / kScale * 2);
    CHECK(scope_reads == uint64_t(2 * timed));
    std::printf("set: %d of %d timed, %.2f ms, reads=%llu\n", timed, kCalls, iv.api.ns[kSet] / 1e6,
                (unsigned long long)scope_reads);
  }

  if (failures) {
    std::printf("%d failure(s)\n", failures);
    return 1;
  }
  std::printf("update_scope_test: ok\n");
  return 0;
}
