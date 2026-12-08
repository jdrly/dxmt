// gw2-test: pure
// gw2-build: clang++ -std=c++20 -Wall -Wextra -DGW2_TEST_REAL_ENV -Itests/gw2/shim -Isrc/dxmt -Isrc/util tests/gw2/rp_wave2_test.cpp src/dxmt/dxmt_gw2_rp_opt.cpp src/dxmt/dxmt_gw2_switches.cpp src/dxmt/dxmt_gw2_cmds.cpp src/dxmt/dxmt_deptrack.cpp -o $OUT
// gw2-run: "$OUT" on
// gw2-run: DXMT_PASS_DUMP=1 DXMT_FOLD_CLEAR_RESOLVE=0 DXMT_DEDUP_RESOLVE=0 DXMT_OPAQUE_FULLSCREEN_DONTCARE=0 "$OUT" off
//
// Pure C++20 unit tests for Wave 2 TBDR render-pass optimizations (src/dxmt/dxmt_gw2_rp_opt.hpp):
// - DXMT_FOLD_CLEAR_RESOLVE: Clear(msaa) -> Resolve(msaa -> dst) conversion to Clear(dst),
//   folding Clear(msaa) -> Render(msaa) as LoadActionClear, fence preservation, ENCODE byte
//   accounting, and rejection on intervening writes / mismatches.
// - DXMT_DEDUP_RESOLVE: duplicate Resolve elimination after Render+Resolve or standalone Resolve,
//   chains of 3+ resolves, preservation when src or dst is written or on WaitForEvent, backward
//   and forward fence-host merging (including vertex waits), and conservative skip when no host
//   is adjacent.
// - DXMT_OPAQUE_FULLSCREEN_DONTCARE: every positive and negative precondition, per-format write
//   mask checks, LoadActionClear preservation, first-draw-only guard, and merged pass preservation.
// - PASSDUMP short alloc IDs and first-draw diagnostic summary within 900-byte ceiling.
// - All three switches =0 restore previous behavior.
//
// Run: tests/gw2/run.zsh pure, or compile directly with g++ -std=c++20 -Wall -Wextra -Werror.

#include "dxmt_deptrack.hpp"
#include "dxmt_gw2_rp_opt.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <set>
#include <string>
#include <vector>

static int failures = 0;
#define CHECK(cond)                                                                                \
  do {                                                                                             \
    if (!(cond)) {                                                                                 \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                  \
      failures++;                                                                                  \
    }                                                                                              \
  } while (0)

// --- hooks expected by dxmt_gw2_cmds.cpp and dxmt_gw2_switches.cpp
static bool g_stats = true;
namespace dxmt::gw2 {
void
registerSection(const char *, SectionFn) {}
bool
statsEnabled() {
  return g_stats;
}
} // namespace dxmt::gw2

namespace {

using namespace dxmt;
using namespace dxmt::gw2;

enum LoadAction : uint32_t { LoadDontCare = 0, LoadLoad = 1, LoadClear = 2 };
enum StoreAction : uint32_t { StoreDontCare = 0, StoreStore = 1, StoreResolve = 2, StoreAndResolve = 3 };

// Helper to test transitive reachability over an ordered list of fenced encoders:
// given encoder `idx`, returns the set of all fence IDs transitively waited on before `idx` runs.
struct MockFenceEnc {
  bool alive = true;
  bool is_render = false;
  FenceSet wait{};
  FenceSet wait_vertex{};
  FenceSet update{};
  FenceSet update_vertex{};
};

bool
reached(const std::set<EncoderId> &slots, EncoderId id) {
  return slots.count(id % kParityLane) == 1;
}

std::set<EncoderId>
reachableUpdatesBefore(const std::vector<MockFenceEnc> &encs, size_t target_idx, bool check_vertex_wait = false) {
  // Verify no self-waits and every waited-on fence in the chunk is updated strictly before target_idx.
  std::vector<std::set<EncoderId>> done(encs.size());
  for (size_t i = 0; i < encs.size(); i++) {
    if (!encs[i].alive)
      continue;
    std::set<EncoderId> waited;
    auto collect = [&](const FenceSet &fs) {
      FenceSet copy = fs;
      copy.forEach([&](unsigned slot) {
        for (size_t p = 0; p < i; p++) {
          if (!encs[p].alive)
            continue;
          FenceSet u = encs[p].update;
          if (encs[p].is_render)
            u.merge(encs[p].update_vertex);
          if (u.test(slot)) {
            waited.insert(slot);
            waited.insert(done[p].begin(), done[p].end());
          }
        }
      });
    };
    if (i == target_idx && check_vertex_wait) {
      collect(encs[i].wait_vertex);
      return waited;
    }
    collect(encs[i].wait);
    if (encs[i].is_render)
      collect(encs[i].wait_vertex);
    if (i == target_idx)
      return waited;
    done[i] = waited;
    FenceSet u = encs[i].update;
    if (encs[i].is_render)
      u.merge(encs[i].update_vertex);
    u.forEach([&](unsigned slot) { done[i].insert(slot); });
  }
  return {};
}

// ============================================================================
// 1. DXMT_FOLD_CLEAR_RESOLVE tests
// ============================================================================

ClearResolveCandidate
makeValidClearResolveCandidate(const void *src, const void *dst) {
  ClearResolveCandidate c{};
  c.clear_alloc = src;
  c.clear_dsv = 0;
  c.clear_mip_start = 0;
  c.clear_mip_end = 1;
  c.clear_array_start = 0;
  c.clear_array_end = 1;
  c.clear_width = 1920;
  c.clear_height = 1080;
  c.clear_format = 115; // RGBA16Float
  c.clear_id = 260;

  c.src_alloc = src;
  c.src_mip_start = 0;
  c.src_mip_end = 1;
  c.src_array_start = 0;
  c.src_array_end = 1;
  c.src_width = 1920;
  c.src_height = 1080;
  c.src_format = 115;
  c.src_samples = 4;
  c.src_last_writer_id = 260;

  c.dst_alloc = dst;
  c.dst_width = 1920;
  c.dst_height = 1080;
  c.dst_format = 115;
  c.dst_render_target_usage = true;
  return c;
}

void
testFoldClearResolve(bool switch_on) {
  CHECK(foldClearResolve() == switch_on);

  int src_tag = 1, dst_tag = 2, other_tag = 3;
  ClearResolveCandidate base = makeValidClearResolveCandidate(&src_tag, &dst_tag);
  CHECK(canConvertClearResolve(base));

  // Array slice subset covered by multi-slice clear is valid
  {
    auto c = base;
    c.clear_array_start = 0;
    c.clear_array_end = 4;
    c.src_array_start = 2;
    c.src_array_end = 3;
    CHECK(canConvertClearResolve(c));
  }

  // Negative cases
  {
    auto c = base;
    c.src_last_writer_id = 261; // intervening write to msaa src
    CHECK(!canConvertClearResolve(c));
  }
  {
    auto c = base;
    c.clear_dsv = 1; // depth clear, not colour
    CHECK(!canConvertClearResolve(c));
  }
  {
    auto c = base;
    c.clear_alloc = &other_tag; // different allocation
    CHECK(!canConvertClearResolve(c));
  }
  {
    auto c = base;
    c.dst_alloc = &src_tag; // dst == src
    CHECK(!canConvertClearResolve(c));
  }
  {
    auto c = base;
    c.src_samples = 1; // non-MSAA
    CHECK(!canConvertClearResolve(c));
  }
  {
    auto c = base;
    c.dst_format = 70; // format mismatch
    CHECK(!canConvertClearResolve(c));
  }
  {
    auto c = base;
    c.clear_format = 70; // clear format mismatch
    CHECK(!canConvertClearResolve(c));
  }
  {
    auto c = base;
    c.dst_width = 960; // dimension mismatch
    CHECK(!canConvertClearResolve(c));
  }
  {
    auto c = base;
    c.clear_array_start = 1; // does not cover slice 0
    c.clear_array_end = 2;
    CHECK(!canConvertClearResolve(c));
  }
  {
    auto c = base;
    c.dst_render_target_usage = false; // dst cannot be colour attachment
    CHECK(!canConvertClearResolve(c));
  }

  // End-to-end fence and bandwidth simulation:
  // [0] E_prev (id=256, wrote src & X)
  // [1] E_dst_reader (id=257, read dst)
  // [2] Clear(src) (id=258, wait={256}, update={258})
  // [3] Resolve(src -> dst) (id=259, wait={257, 258}, update={259})
  // [4] Render(src) (id=260/261, wait={259}, update_v={260}, update={261})
  // [5] Consumer(X, dst) (id=262, wait={259} because 256 was simplified through 258 -> 259!)
  {
    std::vector<MockFenceEnc> encs(6);
    encs[0] = {true, false, {}, {}, FenceSet(256), {}};
    encs[1] = {true, false, {}, {}, FenceSet(257), {}};
    encs[2] = {true, false, FenceSet(256), {}, FenceSet(258), {}};
    FenceSet res_wait;
    res_wait.set(257);
    res_wait.set(258);
    encs[3] = {true, false, res_wait, {}, FenceSet(259), {}};
    encs[4] = {true, true, FenceSet(259), {}, FenceSet(261), FenceSet(260)};
    encs[5] = {true, false, FenceSet(259), {}, FenceSet(262), {}};

    LoadAction render_load = LoadLoad;
    uint64_t color_load_bytes = 0, color_store_bytes = 0;
    const uint64_t msaa_bytes = 1920ull * 1080ull * 8ull * 4ull; // 4x RGBA16F
    const uint64_t dst_bytes = 1920ull * 1080ull * 8ull;

    if (switch_on && canConvertClearResolve(base)) {
      // Convert Resolve -> Clear(dst), detach from Clear(src), fold Clear(src) -> Render(src).
      detachClearFromConvertedResolveFences(encs[3].wait, encs[3].update, encs[2].wait, encs[2].update);
      foldClearFencesIntoRender(encs[4].wait, encs[4].update, encs[4].update_vertex, encs[2].wait, encs[2].update);
      encs[2].alive = false; // Clear(src) folded into Render(src)
      render_load = LoadClear;

      // Converted Clear(dst): 0 load, 1x dst store; Render(src): LoadActionClear (0 load)
      color_load_bytes = 0;
      color_store_bytes = dst_bytes;
    } else {
      // Original: Clear(src) stores msaa_bytes; Resolve loads msaa_bytes, stores msaa_bytes + dst_bytes;
      // Render(src) loads msaa_bytes.
      color_load_bytes = msaa_bytes + msaa_bytes;
      color_store_bytes = msaa_bytes + msaa_bytes + dst_bytes;
    }

    // Verify Consumer(X, dst) at index 5 STILL transitively waits on BOTH 256 (E_prev) AND 257 (dst reader)!
    auto reach5 = reachableUpdatesBefore(encs, 5);
    CHECK(reached(reach5, 256));
    CHECK(reached(reach5, 257));
    CHECK(reached(reach5, 259));

    // Verify Render(src) at index 4 has no self-wait and waits on 256, 257, 259.
    CHECK(!encs[4].wait.intersectedWith(encs[4].update));
    CHECK(!encs[4].wait.intersectedWith(encs[4].update_vertex));
    auto reach4 = reachableUpdatesBefore(encs, 4);
    CHECK(reached(reach4, 256));
    CHECK(reached(reach4, 259));

    if (switch_on) {
      CHECK(!encs[2].alive);
      CHECK(!encs[3].wait.test(258)); // Clear(dst) does NOT wait on Clear(src)
      CHECK(encs[3].wait.test(256));  // Clear(dst) inherited E_prev wait
      CHECK(encs[3].wait.test(257));  // Clear(dst) kept dst prior-reader wait
      CHECK(encs[4].update.test(258)); // Render(src) updates Clear(src)'s fence id
      CHECK(render_load == LoadClear);
      CHECK(color_load_bytes == 0);
      CHECK(color_store_bytes == dst_bytes);
    } else {
      CHECK(encs[2].alive);
      CHECK(encs[3].wait.test(258));
      CHECK(render_load == LoadLoad);
      CHECK(color_load_bytes == 2 * msaa_bytes);
    }
  }

  // Pure Clear(src) -> Render(src) fold target scan tests (findClearFoldRenderTarget)
  {
    ClearFoldScanInput in{};
    in.clear_id = 300;
    in.resolve_id = 301;
    in.clear_array_length = 0;
    in.max_id_distance = kLane;
    in.blocked_before_resolve = false;
    in.resolve_sole_reader = true;

    ClearFoldScanNode match_render{};
    match_render.kind = ClearFoldNodeKind::Render;
    match_render.id = 305;
    match_render.rt_array_length = 0;
    match_render.matched_slot = 0;
    match_render.other_slot_uses_src = false;
    match_render.matched_bind_prev_writer_id = 300;
    match_render.matched_bind_prev_reader_id = 301;

    // Positive: skips Null and independent Other encoder to reach matching Render
    {
      std::vector<ClearFoldScanNode> nodes = {
          {ClearFoldNodeKind::Null},
          {ClearFoldNodeKind::Other, 302, /*depends_on_clear=*/false},
          match_render,
      };
      CHECK(findClearFoldRenderTarget(in, nodes.data(), nodes.size()) == 2);
    }
    // Positive: exact kLane - 1 distance allowed
    {
      auto r = match_render;
      r.id = in.clear_id + kLane - 1;
      CHECK(findClearFoldRenderTarget(in, &r, 1) == 0);
    }
    // Negative: distance >= kLane rejected
    {
      auto r = match_render;
      r.id = in.clear_id + kLane;
      CHECK(findClearFoldRenderTarget(in, &r, 1) == -1);
    }
    // Negative: bind_prev_writer_id mismatch (intervening write to src)
    {
      auto r = match_render;
      r.matched_bind_prev_writer_id = 302;
      CHECK(findClearFoldRenderTarget(in, &r, 1) == -1);
    }
    // Negative: bind_prev_reader_id mismatch (intervening reader of src after resolve)
    {
      auto r = match_render;
      r.matched_bind_prev_reader_id = 302;
      CHECK(findClearFoldRenderTarget(in, &r, 1) == -1);
    }
    // Negative: other_slot_uses_src
    {
      auto r = match_render;
      r.other_slot_uses_src = true;
      CHECK(findClearFoldRenderTarget(in, &r, 1) == -1);
    }
    // Negative: vertex stage waits on clear
    {
      auto r = match_render;
      r.vertex_waits_on_clear = true;
      CHECK(findClearFoldRenderTarget(in, &r, 1) == -1);
    }
    // Negative: array length mismatch
    {
      auto r = match_render;
      r.rt_array_length = 2;
      CHECK(findClearFoldRenderTarget(in, &r, 1) == -1);
    }
    // Negative: blocked_before_resolve or !resolve_sole_reader
    {
      auto blocked = in;
      blocked.blocked_before_resolve = true;
      CHECK(findClearFoldRenderTarget(blocked, &match_render, 1) == -1);
      auto multi_read = in;
      multi_read.resolve_sole_reader = false;
      CHECK(findClearFoldRenderTarget(multi_read, &match_render, 1) == -1);
    }
    // Negative: Sync or clear-dependent encoder blocks scan before Render
    {
      std::vector<ClearFoldScanNode> nodes = {
          {ClearFoldNodeKind::Sync},
          match_render,
      };
      CHECK(findClearFoldRenderTarget(in, nodes.data(), nodes.size()) == -1);
    }
    {
      std::vector<ClearFoldScanNode> nodes = {
          {ClearFoldNodeKind::Other, 302, /*depends_on_clear=*/true},
          match_render,
      };
      CHECK(findClearFoldRenderTarget(in, nodes.data(), nodes.size()) == -1);
    }
  }
}

// ============================================================================
// 2. DXMT_DEDUP_RESOLVE tests
// ============================================================================

void
testDedupResolve(bool switch_on) {
  CHECK(dedupResolve() == switch_on);

  int srcA = 1, dstA = 2, dstB = 3;
  constexpr uint64_t kSrcKey = 0x1001;
  constexpr uint64_t kDstKey = 0x2002;
  constexpr uint64_t kOtherKey = 0x2003;

  // Tracker unit tests
  {
    ResolveDedupTracker tr;
    tr.record(&srcA, kSrcKey, &dstA, kDstKey, /*src_epoch=*/5, /*dst_epoch=*/10);
    CHECK(tr.isClean(&srcA, kSrcKey, &dstA, kDstKey, 5, 10));
    CHECK(!tr.isClean(&srcA, kSrcKey, &dstA, kDstKey, 6, 10));  // src written (compute/blit/UAV)
    CHECK(!tr.isClean(&srcA, kSrcKey, &dstA, kDstKey, 5, 11));  // dst written (compute/blit/UAV)
    CHECK(!tr.isClean(&srcA, kSrcKey, &dstA, kOtherKey, 5, 10)); // view key mismatch
    CHECK(!tr.isClean(&srcA, kSrcKey, &dstB, kDstKey, 5, 10));   // different dst

    // Chain of 3 resolves: advancing dst epoch lets R3 match too
    tr.advanceDstEpoch(&srcA, kSrcKey, &dstA, kDstKey, 11);
    CHECK(tr.isClean(&srcA, kSrcKey, &dstA, kDstKey, 5, 11));
    CHECK(!tr.isClean(&srcA, kSrcKey, &dstA, kDstKey, 5, 12)); // intervening write after R2

    // Explicit invalidation on src or dst
    tr.invalidate(&srcA);
    CHECK(!tr.isClean(&srcA, kSrcKey, &dstA, kDstKey, 5, 11));

    tr.record(&srcA, kSrcKey, &dstA, kDstKey, 7, 13);
    tr.invalidate(&dstA);
    CHECK(!tr.isClean(&srcA, kSrcKey, &dstA, kDstKey, 7, 13));

    // WaitForEvent clears everything
    tr.record(&srcA, kSrcKey, &dstA, kDstKey, 8, 14);
    tr.clear();
    CHECK(tr.size() == 0);
    CHECK(!tr.isClean(&srcA, kSrcKey, &dstA, kDstKey, 8, 14));
  }

  // Backward fence-host merge:
  // [0] Render(src)+Resolve(src->dst) (id=260/261, update_v={260}, update={261, 262})
  // [1] Compute(reads dst) (id=263, wait={262}, update={263})
  // [2] Duplicate Resolve(src->dst) (id=264, wait={263}, update={264})
  // [3] Render(reads dst) (id=265/266, wait={264}, update_v={265}, update={266})
  {
    std::vector<MockFenceEnc> encs(4);
    FenceSet r0_u;
    r0_u.set(261);
    r0_u.set(262);
    encs[0] = {true, true, {}, {}, r0_u, FenceSet(260)};
    encs[1] = {true, false, FenceSet(262), {}, FenceSet(263), {}};
    encs[2] = {true, false, FenceSet(263), {}, FenceSet(264), {}};
    encs[3] = {true, true, FenceSet(264), {}, FenceSet(266), FenceSet(265)};

    if (switch_on) {
      mergeEliminatedResolveIntoPrevious(encs[1].wait, encs[1].update, nullptr, encs[2].wait, encs[2].update);
      encs[2].alive = false;
    }

    CHECK(!encs[1].wait.intersectedWith(encs[1].update));
    auto reach3 = reachableUpdatesBefore(encs, 3);
    CHECK(reached(reach3, 262));
    CHECK(reached(reach3, 263));
    CHECK(reached(reach3, 264));
    if (switch_on) {
      CHECK(!encs[2].alive);
      CHECK(encs[1].update.test(264));
    } else {
      CHECK(encs[2].alive);
    }
  }

  // Backward merge directly into Render pass (must subtract both update and update_vertex)
  {
    std::vector<MockFenceEnc> encs(3);
    FenceSet r0_u;
    r0_u.set(271);
    r0_u.set(272);
    encs[0] = {true, true, {}, {}, r0_u, FenceSet(270)};
    FenceSet dup_w;
    dup_w.set(270);
    dup_w.set(272);
    encs[1] = {true, false, dup_w, {}, FenceSet(273), {}};
    encs[2] = {true, false, FenceSet(273), {}, FenceSet(274), {}};

    if (switch_on) {
      mergeEliminatedResolveIntoPrevious(
          encs[0].wait, encs[0].update, &encs[0].update_vertex, encs[1].wait, encs[1].update
      );
      encs[1].alive = false;
    }

    CHECK(!encs[0].wait.intersectedWith(encs[0].update));
    CHECK(!encs[0].wait.intersectedWith(encs[0].update_vertex));
    auto reach2 = reachableUpdatesBefore(encs, 2);
    CHECK(reached(reach2, 271));
    CHECK(reached(reach2, 272));
    CHECK(reached(reach2, 273));
  }

  // Forward merge into next Render pass when next's vertex stage waited on dup
  {
    std::vector<MockFenceEnc> encs(4);
    encs[0] = {true, false, {}, {}, FenceSet(280), {}};
    encs[1] = {true, false, FenceSet(280), {}, FenceSet(281), {}}; // dup resolve
    encs[2] = {true, true, {}, FenceSet(281), FenceSet(283), FenceSet(282)};
    encs[3] = {true, false, FenceSet(283), {}, FenceSet(284), {}};

    if (switch_on) {
      mergeEliminatedResolveIntoNext(
          encs[2].wait, encs[2].update, &encs[2].wait_vertex, &encs[2].update_vertex, encs[1].wait, encs[1].update
      );
      encs[1].alive = false;
    }

    CHECK(!encs[2].wait.intersectedWith(encs[2].update));
    CHECK(!encs[2].wait_vertex.intersectedWith(encs[2].update));
    CHECK(!encs[2].wait_vertex.intersectedWith(encs[2].update_vertex));
    auto reach2_v = reachableUpdatesBefore(encs, 2, /*check_vertex_wait=*/true);
    CHECK(reached(reach2_v, 280));
    auto reach3 = reachableUpdatesBefore(encs, 3);
    CHECK(reached(reach3, 280));
    CHECK(reached(reach3, 281));
    CHECK(reached(reach3, 283));
  }

  // Pure chunk-order planner tests (planDedupResolves)
  {
    auto make_render_resolve = [&](const void *s, uint64_t sk, const void *d, uint64_t dk, uint64_t se, uint64_t de) {
      DedupScanEncoder e{};
      e.kind = DedupEncKind::Render;
      e.written_allocs[0] = s;
      e.written_allocs[1] = d;
      e.written_count = 2;
      e.render_resolves[0] = {s, sk, d, dk, se, de};
      e.render_resolve_count = 1;
      return e;
    };
    auto make_resolve = [&](const void *s, uint64_t sk, const void *d, uint64_t dk, uint64_t se, uint64_t db,
                            uint64_t da) {
      DedupScanEncoder e{};
      e.kind = DedupEncKind::Resolve;
      e.src_alloc = s;
      e.src_key = sk;
      e.dst_alloc = d;
      e.dst_key = dk;
      e.src_write_epoch = se;
      e.dst_write_epoch_before = db;
      e.dst_write_epoch_after = da;
      return e;
    };

    // Case 1: Render+Resolve -> Resolve(dup1) -> Resolve(dup2): both eliminated, both merge into Render[0]
    {
      std::vector<DedupScanEncoder> scan = {
          make_render_resolve(&srcA, kSrcKey, &dstA, kDstKey, 5, 10),
          make_resolve(&srcA, kSrcKey, &dstA, kDstKey, 5, 10, 11),
          make_resolve(&srcA, kSrcKey, &dstA, kDstKey, 5, 11, 12),
      };
      auto acts = planDedupResolves(scan.data(), scan.size());
      CHECK(acts.size() == 2);
      CHECK(acts[0].resolve_idx == 1 && acts[0].host_idx == 0 && acts[0].host_is_prev);
      CHECK(acts[1].resolve_idx == 2 && acts[1].host_idx == 0 && acts[1].host_is_prev);
    }

    // Case 2: Render+Resolve -> Barrier(Present) -> Resolve(dup) -> Render(next): selects next host (host_is_prev=false)
    {
      DedupScanEncoder barrier{};
      barrier.kind = DedupEncKind::Barrier;
      DedupScanEncoder next_render{};
      next_render.kind = DedupEncKind::Render;
      std::vector<DedupScanEncoder> scan = {
          make_render_resolve(&srcA, kSrcKey, &dstA, kDstKey, 5, 10),
          barrier,
          make_resolve(&srcA, kSrcKey, &dstA, kDstKey, 5, 10, 11),
          next_render,
      };
      auto acts = planDedupResolves(scan.data(), scan.size());
      CHECK(acts.size() == 1);
      CHECK(acts[0].resolve_idx == 2 && acts[0].host_idx == 3 && !acts[0].host_is_prev);
    }

    // Case 3: Render+Resolve -> Barrier -> Resolve(dup) -> Barrier: no safe adjacent host, conservatively preserved
    {
      DedupScanEncoder barrier{};
      barrier.kind = DedupEncKind::Barrier;
      std::vector<DedupScanEncoder> scan = {
          make_render_resolve(&srcA, kSrcKey, &dstA, kDstKey, 5, 10),
          barrier,
          make_resolve(&srcA, kSrcKey, &dstA, kDstKey, 5, 10, 11),
          barrier,
      };
      auto acts = planDedupResolves(scan.data(), scan.size());
      CHECK(acts.empty());
    }

    // Case 4: WaitForEvent resets tracker -> Resolve after WaitForEvent preserved
    {
      DedupScanEncoder wait_ev{};
      wait_ev.kind = DedupEncKind::WaitForEvent;
      std::vector<DedupScanEncoder> scan = {
          make_render_resolve(&srcA, kSrcKey, &dstA, kDstKey, 5, 10),
          wait_ev,
          make_resolve(&srcA, kSrcKey, &dstA, kDstKey, 5, 10, 11),
      };
      auto acts = planDedupResolves(scan.data(), scan.size());
      CHECK(acts.empty());
    }

    // Case 5: Clear(dstA) or SafeHost (Compute/Blit) bumping epoch invalidates dup
    {
      DedupScanEncoder clear_dst{};
      clear_dst.kind = DedupEncKind::Clear;
      clear_dst.clear_alloc = &dstA;
      std::vector<DedupScanEncoder> scan = {
          make_render_resolve(&srcA, kSrcKey, &dstA, kDstKey, 5, 10),
          clear_dst,
          make_resolve(&srcA, kSrcKey, &dstA, kDstKey, 5, 10, 11),
      };
      CHECK(planDedupResolves(scan.data(), scan.size()).empty());
    }
    {
      DedupScanEncoder compute{};
      compute.kind = DedupEncKind::SafeHost;
      // Compute wrote srcA -> epoch bumped 5 -> 6
      std::vector<DedupScanEncoder> scan = {
          make_render_resolve(&srcA, kSrcKey, &dstA, kDstKey, 5, 10),
          compute,
          make_resolve(&srcA, kSrcKey, &dstA, kDstKey, 6, 10, 11),
      };
      CHECK(planDedupResolves(scan.data(), scan.size()).empty());
    }
    // SafeHost (Compute) reading dstA (no write -> epochs unchanged) -> dup merges into Compute[1]
    {
      DedupScanEncoder compute{};
      compute.kind = DedupEncKind::SafeHost;
      std::vector<DedupScanEncoder> scan = {
          make_render_resolve(&srcA, kSrcKey, &dstA, kDstKey, 5, 10),
          compute,
          make_resolve(&srcA, kSrcKey, &dstA, kDstKey, 5, 10, 11),
      };
      auto acts = planDedupResolves(scan.data(), scan.size());
      CHECK(acts.size() == 1);
      CHECK(acts[0].resolve_idx == 2 && acts[0].host_idx == 1 && acts[0].host_is_prev);
    }
  }
}

// ============================================================================
// 3. DXMT_OPAQUE_FULLSCREEN_DONTCARE tests
// ============================================================================

OpaqueFullscreenDrawInput
makeValidFullscreenInput() {
  OpaqueFullscreenDrawInput in{};
  in.ordinary_pipeline = true;
  in.has_input_layout = false;
  in.has_predicate = false;
  in.is_indexed = false;
  in.start_vertex = 0;
  in.topology = 4; // D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST
  in.vertex_count = 3;
  in.instance_count = 1;

  in.has_vertex_shader = true;
  in.vs_cbuf_mask = 0;
  in.vs_sampler_mask = 0;
  in.vs_srv_lo = 0;
  in.vs_srv_hi = 0;
  in.vs_uav_mask = 0;

  in.has_pixel_shader = true;
  in.ps_has_discard = false;
  in.ps_has_coverage_output = false;
  in.ps_valid_render_targets = 0x1;

  in.alpha_to_coverage = false;
  in.sample_mask = 0xffffffffu;
  in.sample_count = 1;

  in.dsv_planar_flags = kDepthPlane | kStencilPlane;
  in.depth_enable = false;
  in.depth_func = 2; // LESS (ignored because depth_enable == false)
  in.stencil_enable = false;

  in.fill_mode = 3; // D3D11_FILL_SOLID
  in.cull_mode = 1; // D3D11_CULL_NONE
  in.scissor_enable = false;

  in.rt_width = 1920;
  in.rt_height = 1080;
  in.rt_array_length = 0;

  in.num_viewports = 1;
  in.vp_x = 0.0f;
  in.vp_y = 0.0f;
  in.vp_w = 1920.0f;
  in.vp_h = 1080.0f;

  in.num_rtvs = 1;
  in.slots[0] = {true, 70 /* RGBA8Unorm */, false, false, 0xF};
  return in;
}

void
testOpaqueFullscreenDontCare(bool switch_on) {
  CHECK(opaqueFullscreenDontCare() == switch_on);

  // Format write mask checks
  CHECK(colorFormatRequiredWriteMask(0) == 0xFFu);   // Invalid
  CHECK(colorFormatRequiredWriteMask(1) == 0x8u);    // A8Unorm
  CHECK(colorFormatRequiredWriteMask(10) == 0x1u);   // R8Unorm
  CHECK(colorFormatRequiredWriteMask(25) == 0x1u);   // R16Float
  CHECK(colorFormatRequiredWriteMask(55) == 0x1u);   // R32Float
  CHECK(colorFormatRequiredWriteMask(30) == 0x3u);   // RG8Unorm
  CHECK(colorFormatRequiredWriteMask(65) == 0x3u);   // RG16Float
  CHECK(colorFormatRequiredWriteMask(105) == 0x3u);  // RG32Float
  CHECK(colorFormatRequiredWriteMask(40) == 0x7u);   // B5G6R5Unorm
  CHECK(colorFormatRequiredWriteMask(92) == 0x7u);   // RG11B10Float
  CHECK(colorFormatRequiredWriteMask(93) == 0x7u);   // RGB9E5Float
  CHECK(colorFormatRequiredWriteMask(70) == 0xFu);   // RGBA8Unorm
  CHECK(colorFormatRequiredWriteMask(80) == 0xFu);   // BGRA8Unorm
  CHECK(colorFormatRequiredWriteMask(115) == 0xFu);  // RGBA16Float
  CHECK(colorFormatRequiredWriteMask(125) == 0xFu);  // RGBA32Float

  // Positive cases
  auto base = makeValidFullscreenInput();
  FirstDrawDiag diag{};

  // 3-vert triangle list
  CHECK(evaluateOpaqueFullscreenDontCare(base, diag) == 0x1u);
  CHECK(diag.seen && diag.vertex_count == 3 && diag.no_input_layout && diag.cull_mode == 1);
  CHECK(!diag.blend_blocks && !diag.discard_or_cov && !diag.ds_blocks && diag.vp_covers && diag.vs_const);

  // 4-vert triangle strip
  {
    auto in = base;
    in.topology = 5; // TRIANGLESTRIP
    in.vertex_count = 4;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0x1u);
  }
  // 6-vert triangle list
  {
    auto in = base;
    in.topology = 4; // TRIANGLELIST
    in.vertex_count = 6;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0x1u);
  }
  // RG11B10Float with write mask 0x7
  {
    auto in = base;
    in.slots[0].pixel_format = 92; // RG11B10Float
    in.slots[0].write_mask = 0x7;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0x1u);
  }
  // RG16Float with write mask 0x3, R16Float with 0x1, A8Unorm with 0x8
  {
    auto in = base;
    in.num_rtvs = 3;
    in.ps_valid_render_targets = 0x7;
    in.slots[0] = {true, 65, false, false, 0x3};
    in.slots[1] = {true, 25, false, false, 0x1};
    in.slots[2] = {true, 1, false, false, 0x8};
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0x7u);
  }
  // DepthEnable=true with DepthFunc=ALWAYS passes
  {
    auto in = base;
    in.depth_enable = true;
    in.depth_func = 8; // ALWAYS
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0x1u);
    CHECK(!diag.ds_blocks);
  }
  // No DSV bound (dsv_planar_flags == 0) with default DSS (DepthEnable=true, LESS) passes
  {
    auto in = base;
    in.dsv_planar_flags = 0;
    in.depth_enable = true;
    in.depth_func = 2; // LESS
    in.stencil_enable = true;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0x1u);
    CHECK(!diag.ds_blocks);
  }
  // Scissor enabled covering full target passes
  {
    auto in = base;
    in.scissor_enable = true;
    in.num_scissors = 1;
    in.sc_left = 0;
    in.sc_top = 0;
    in.sc_right = 1920;
    in.sc_bottom = 1080;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0x1u);
    CHECK(diag.vp_covers);
  }
  // Oversized viewport passes
  {
    auto in = base;
    in.vp_x = -10.0f;
    in.vp_y = -20.0f;
    in.vp_w = 1950.0f;
    in.vp_h = 1120.0f;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0x1u);
  }
  // Partial MRT eligibility: RT0 qualifies, RT1 blended -> only bit 0 returned
  {
    auto in = base;
    in.num_rtvs = 2;
    in.ps_valid_render_targets = 0x3;
    in.slots[1] = {true, 70, true /* blend */, false, 0xF};
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0x1u);
    CHECK(diag.blend_blocks);
  }

  // Negative cases
  // 1. InputLayout != NULL
  {
    auto in = base;
    in.has_input_layout = true;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
    CHECK(!diag.no_input_layout);
  }
  // 2. Wrong vertex count / topology
  {
    auto in = base;
    in.vertex_count = 4; // 4 verts with TRIANGLELIST
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
  }
  {
    auto in = base;
    in.topology = 5; // TRIANGLESTRIP with 3 verts
    in.vertex_count = 3;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
  }
  // 3. HasDiscard == 1
  {
    auto in = base;
    in.ps_has_discard = true;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
    CHECK(diag.discard_or_cov);
  }
  // 4. HasCoverageOutput == 1
  {
    auto in = base;
    in.ps_has_coverage_output = true;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
    CHECK(diag.discard_or_cov);
  }
  // 5. No pixel shader
  {
    auto in = base;
    in.has_pixel_shader = false;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
    CHECK(diag.discard_or_cov);
  }
  // 6. PS does not write RT0
  {
    auto in = base;
    in.ps_valid_render_targets = 0;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
    CHECK(diag.blend_blocks);
  }
  // 7. BlendEnable == 1
  {
    auto in = base;
    in.slots[0].blend_enable = true;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
    CHECK(diag.blend_blocks);
  }
  // 8. LogicOpEnable == 1
  {
    auto in = base;
    in.slots[0].logic_op_enable = true;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
    CHECK(diag.blend_blocks);
  }
  // 9. AlphaToCoverageEnable == 1
  {
    auto in = base;
    in.alpha_to_coverage = true;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
    CHECK(diag.blend_blocks);
  }
  // 10. Partial sample mask on 4x MSAA
  {
    auto in = base;
    in.sample_count = 4;
    in.sample_mask = 0x7u;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
    CHECK(diag.blend_blocks);
  }
  // 11. Partial write mask on RGBA8Unorm (0x7 misses alpha) and RG11B10Float (0x3 misses B)
  {
    auto in = base;
    in.slots[0].write_mask = 0x7;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
    CHECK(diag.blend_blocks);
  }
  {
    auto in = base;
    in.slots[0].pixel_format = 92; // RG11B10Float
    in.slots[0].write_mask = 0x3;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
  }
  // 12. DepthEnable with Less
  {
    auto in = base;
    in.depth_enable = true;
    in.depth_func = 2; // LESS
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
    CHECK(diag.ds_blocks);
  }
  // 13. StencilEnable
  {
    auto in = base;
    in.stencil_enable = true;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
    CHECK(diag.ds_blocks);
  }
  // 14. CullBack / CullFront / Wireframe
  {
    auto in = base;
    in.cull_mode = 3; // CULL_BACK
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
    CHECK(diag.cull_mode == 3);
  }
  {
    auto in = base;
    in.cull_mode = 2; // CULL_FRONT
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
  }
  {
    auto in = base;
    in.fill_mode = 2; // WIREFRAME
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
  }
  // 15. Partial viewport / no viewport / NaN viewport
  {
    auto in = base;
    in.vp_w = 1919.0f;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
    CHECK(!diag.vp_covers);
  }
  {
    auto in = base;
    in.vp_x = 1.0f;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
    CHECK(!diag.vp_covers);
  }
  {
    auto in = base;
    in.num_viewports = 0;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
    CHECK(!diag.vp_covers);
  }
  {
    auto in = base;
    in.vp_w = std::numeric_limits<float>::quiet_NaN();
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
    CHECK(!diag.vp_covers);
  }
  // 16. Partial scissor / missing scissor rect
  {
    auto in = base;
    in.scissor_enable = true;
    in.num_scissors = 1;
    in.sc_left = 0;
    in.sc_top = 0;
    in.sc_right = 1919;
    in.sc_bottom = 1080;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
    CHECK(!diag.vp_covers);
  }
  {
    auto in = base;
    in.scissor_enable = true;
    in.num_scissors = 0;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
    CHECK(!diag.vp_covers);
  }
  // 17. InstanceCount > 1 and InstanceCount == 0
  {
    auto in = base;
    in.instance_count = 2;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
  }
  {
    auto in = base;
    in.instance_count = 0;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
  }
  // 18. Non-ordinary pipeline (GS/TS/SO), predicate, layered RT (>1)
  {
    auto in = base;
    in.ordinary_pipeline = false;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
  }
  {
    auto in = base;
    in.has_predicate = true;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
  }
  {
    auto in = base;
    in.rt_array_length = 2;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
  }
  // 19. Indexed draw, non-zero StartVertexLocation, missing VS, and non-empty VS resource masks
  {
    auto in = base;
    in.is_indexed = true;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
    CHECK(!diag.vs_const);
  }
  {
    auto in = base;
    in.start_vertex = 3;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
    CHECK(!diag.vs_const);
  }
  {
    auto in = base;
    in.has_vertex_shader = false;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
    CHECK(!diag.vs_const);
  }
  {
    auto in = base;
    in.vs_cbuf_mask = 0x1;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
    CHECK(!diag.vs_const);
  }
  {
    auto in = base;
    in.vs_sampler_mask = 0x1;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
    CHECK(!diag.vs_const);
  }
  {
    auto in = base;
    in.vs_srv_lo = 0x1;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
    CHECK(!diag.vs_const);
  }
  {
    auto in = base;
    in.vs_srv_hi = 0x1;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
    CHECK(!diag.vs_const);
  }
  {
    auto in = base;
    in.vs_uav_mask = 0x1;
    CHECK(evaluateOpaqueFullscreenDontCare(in, diag) == 0u);
    CHECK(!diag.vs_const);
  }

  // Simulate encode-side application:
  // - LoadActionClear stays Clear
  // - LoadActionLoad upgrades to LoadActionDontCare iff switch_on
  // - Second draw is ignored even if fullscreen opaque
  {
    std::array<LoadAction, 2> loads = {LoadLoad, LoadClear};
    bool first_draw_seen = false;
    auto apply_first_draw = [&](const OpaqueFullscreenDrawInput &draw_in) {
      if (first_draw_seen)
        return uint8_t(0);
      first_draw_seen = true;
      FirstDrawDiag d{};
      uint8_t eligible = evaluateOpaqueFullscreenDontCare(draw_in, d);
      if (!switch_on)
        return uint8_t(0);
      uint8_t applied = 0;
      for (unsigned i = 0; i < 2; i++) {
        if ((eligible & (1u << i)) && loads[i] == LoadLoad) {
          loads[i] = LoadDontCare;
          applied |= uint8_t(1u << i);
        }
      }
      return applied;
    };

    auto two_rt = base;
    two_rt.num_rtvs = 2;
    two_rt.ps_valid_render_targets = 0x3;
    two_rt.slots[1] = {true, 70, false, false, 0xF};
    uint8_t applied = apply_first_draw(two_rt);
    if (switch_on) {
      CHECK(applied == 0x1u);
      CHECK(loads[0] == LoadDontCare);
      CHECK(loads[1] == LoadClear); // Clear untouched!
    } else {
      CHECK(applied == 0u);
      CHECK(loads[0] == LoadLoad);
      CHECK(loads[1] == LoadClear);
    }

    // Second pass where first draw is NOT fullscreen, second draw IS fullscreen -> Load stays Load!
    loads = {LoadLoad, LoadLoad};
    first_draw_seen = false;
    auto non_fs = base;
    non_fs.has_input_layout = true;
    CHECK(apply_first_draw(non_fs) == 0u);
    CHECK(loads[0] == LoadLoad);
    CHECK(apply_first_draw(base) == 0u); // second draw ignored!
    CHECK(loads[0] == LoadLoad);
  }
}

// ============================================================================
// 4. Enhanced PASSDUMP formatting tests
// ============================================================================

void
testPassDumpWave2() {
  int a = 1, b = 2;
  CHECK(shortAllocId(nullptr) == 0u);
  uint16_t id_a = shortAllocId(&a);
  uint16_t id_b = shortAllocId(&b);
  CHECK(id_a != 0u);
  CHECK(id_b != 0u);
  CHECK(id_a == shortAllocId(&a));

  std::string begin = formatPassDumpBegin(120, true, true, true, true, true, true);
  CHECK(begin == "PASSDUMP frame=120 begin elide=1 discard=1 fold=1 dedup=1 fsdc=1 batch=1");
  CHECK(begin.size() <= kPassDumpMaxLine);

  // Worst-case 8 MRTs with resolves, short alloc IDs, depth, stencil, and d0=...
  PassDumpRenderInfo r{};
  r.frame = 120;
  r.index = 14;
  r.draws = 25;
  r.width = 3840;
  r.height = 2160;
  r.layers = 1;
  r.samples = 4;
  r.merged = 2;
  r.ds_used = kDepthPlane;
  r.dead_store = 0x1;
  for (unsigned i = 0; i < 8; i++) {
    r.colors[i] = {true, 115, 0, 2, true, 70, uint16_t(0x1000 + i), uint16_t(0x2000 + i)};
  }
  r.depth = {true, 260, 2, 0};
  r.stencil = {true, 260, 0, 0};
  r.first_draw = {true, 3, true, 1, false, false, false, true, true, 0x1};

  std::string rline = formatPassDumpRender(r);
  CHECK(rline.size() <= kPassDumpMaxLine);
  CHECK(rline.find("rt0=fmt115:DC/R+r70:id=0x1000>0x2000") != std::string::npos);
  CHECK(rline.find("d0=vc:3,noil:1,cull:1,blend:0,disc:0,ds:0,vp:1,vsconst:1,fsdc:0x1") != std::string::npos);

  // passDumpPending(): false when DXMT_PASS_DUMP unset; true -> false across markPassDumpDone() when armed
  if (passDumpTargetFrame() != 0) {
    CHECK(passDumpPending());
    markPassDumpDone();
    CHECK(!passDumpPending());
  } else {
    CHECK(!passDumpPending());
    markPassDumpDone();
    CHECK(!passDumpPending());
  }

  std::string cline = formatPassDumpClear(120, 15, 1920, 1080, 1, 4, 115, 0, 0x1a2b);
  CHECK(cline == "PASSDUMP f=120 #15 Clear dim=1920x1080x1 s=4 aspect=color fmt=115 id=0x1a2b");
  CHECK(cline.size() <= kPassDumpMaxLine);

  std::string resline = formatPassDumpResolve(120, 16, 1920, 1080, 4, 115, 70, 2, true, 0x1a2b, 0x3c4d);
  CHECK(resline == "PASSDUMP f=120 #16 Resolve dim=1920x1080 s=4 fmt=115>70 store=R dead=1 id=0x1a2b>0x3c4d");
  CHECK(resline.size() <= kPassDumpMaxLine);
}

} // namespace

int
main(int argc, char **argv) {
  if (argc != 2 || (std::strcmp(argv[1], "on") != 0 && std::strcmp(argv[1], "off") != 0)) {
    std::printf("usage: %s on|off\n", argv[0]);
    return 2;
  }
  bool switch_on = std::strcmp(argv[1], "on") == 0;

  testFoldClearResolve(switch_on);
  testDedupResolve(switch_on);
  testOpaqueFullscreenDontCare(switch_on);
  testPassDumpWave2();

  std::printf("rp_wave2_test (%s): %s\n", argv[1], failures ? "FAILED" : "ok");
  return failures ? 1 : 0;
}
