// gw2-test: pure
// gw2-build: clang++ -std=c++20 -Wall -Wextra -DGW2_TEST_REAL_ENV -Itests/gw2/shim -Isrc/dxmt -Isrc/util tests/gw2/rp_wave3_test.cpp src/dxmt/dxmt_gw2_rp_opt.cpp src/dxmt/dxmt_gw2_switches.cpp src/dxmt/dxmt_gw2_cmds.cpp src/dxmt/dxmt_deptrack.cpp -o $OUT
// gw2-run: "$OUT" on
// gw2-run: DXMT_BATCH_BLIT_COMPUTE=0 DXMT_ELIDE_DEAD_STORE=0 "$OUT" off

#include "dxmt_deptrack.hpp"
#include "dxmt_gw2_rp_opt.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <format>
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

static bool g_stats = true;
namespace dxmt::gw2 {
static SectionFn g_encode = nullptr;
void
registerSection(const char *name, SectionFn fn) {
  if (std::string(name) == "ENCODE")
    g_encode = fn;
}
bool
statsEnabled() {
  return g_stats;
}
} // namespace dxmt::gw2

namespace {

using namespace dxmt;
using namespace dxmt::gw2;

enum MockComputeCmdType : uint16_t {
  CmdNop = 0,
  CmdDispatch = 1,
  CmdDispatchIndirect = 2,
  CmdSetPSO = 3,
  CmdSetBuffer = 4,
  CmdSetBufferOffset = 5,
  CmdUseResource = 6,
  CmdSetBytes = 7,
  CmdSetTexture = 8,
  CmdDispatchThreads = 9,
  CmdWaitForFence = 10,
  CmdUpdateFence = 11,
  CmdMemoryBarrier = 12,
  CmdExecuteCommandsInBuffer = 13,
};

struct MockComputeCmd {
  uint16_t type = CmdNop;
  struct {
    const MockComputeCmd *ptr = nullptr;
  } next{};
};

BatchComputeCmdKind
classifyMockComputeCmd(uint16_t type) {
  switch (type) {
  case CmdSetPSO:
    return BatchComputeCmdKind::SetPSO;
  case CmdDispatch:
  case CmdDispatchIndirect:
  case CmdDispatchThreads:
    return BatchComputeCmdKind::Dispatch;
  case CmdSetBuffer:
  case CmdSetBytes:
  case CmdSetTexture:
  case CmdUpdateFence:
  case CmdWaitForFence:
  case CmdExecuteCommandsInBuffer:
    return BatchComputeCmdKind::Disallowed;
  default:
    return BatchComputeCmdKind::Other;
  }
}

bool
checkComputeListFusible(const std::vector<uint16_t> &types) {
  if (types.empty())
    return isComputeCommandListFusible(static_cast<const MockComputeCmd *>(nullptr), classifyMockComputeCmd);
  std::vector<MockComputeCmd> nodes(types.size());
  for (size_t i = 0; i < types.size(); i++) {
    nodes[i].type = types[i];
    if (i + 1 < types.size())
      nodes[i].next.ptr = &nodes[i + 1];
  }
  return isComputeCommandListFusible(nodes.data(), classifyMockComputeCmd);
}

void
testComputeCommandListFusibility() {
  CHECK(checkComputeListFusible({CmdSetPSO, CmdSetBufferOffset, CmdSetBufferOffset, CmdUseResource, CmdDispatch}));
  CHECK(checkComputeListFusible({CmdSetPSO, CmdSetBufferOffset, CmdMemoryBarrier, CmdDispatchIndirect}));
  CHECK(!checkComputeListFusible({CmdSetPSO, CmdSetBuffer, CmdSetBytes, CmdDispatchThreads}));
  CHECK(!checkComputeListFusible({CmdSetPSO, CmdSetTexture, CmdSetBytes, CmdDispatchThreads}));
  CHECK(!checkComputeListFusible({CmdSetPSO, CmdSetBytes, CmdDispatch}));
  CHECK(!checkComputeListFusible({CmdSetPSO, CmdExecuteCommandsInBuffer, CmdDispatch}));
  CHECK(!checkComputeListFusible({CmdSetBufferOffset, CmdDispatch}));
  CHECK(!checkComputeListFusible({CmdDispatch, CmdSetPSO}));
  CHECK(!checkComputeListFusible({}));
  CHECK(!checkComputeListFusible({CmdNop}));
  CHECK(!checkComputeListFusible({CmdSetPSO, CmdSetBufferOffset}));
}

struct MockBatchEnc {
  BatchEncKind kind = BatchEncKind::Barrier;
  uint64_t id = 0;
  bool is_barrier = false;
  bool compute_fusible = true;
  uint64_t argbuf_handle = 0x1000;
  bool argbuf_resident = true;
  FenceSet fence_wait{};
  FenceSet fence_update{};
  std::vector<uint32_t> cmds;
  uint16_t merged_count = 0;
};

std::vector<BatchFuseAction>
applyBatchPlan(std::vector<MockBatchEnc> &encs, uint64_t max_span = kBatchMaxFenceIdSpan) {
  std::vector<BatchScanEncoder<FenceSet>> scan(encs.size());
  for (size_t i = 0; i < encs.size(); i++) {
    scan[i].kind = encs[i].kind;
    scan[i].id = encs[i].id;
    scan[i].is_barrier = encs[i].is_barrier;
    scan[i].compute_fusible = encs[i].compute_fusible;
    scan[i].argbuf_handle = encs[i].argbuf_handle;
    scan[i].argbuf_resident = encs[i].argbuf_resident;
    scan[i].fence_wait = encs[i].fence_wait;
    scan[i].fence_update = encs[i].fence_update;
  }
  auto actions = planBatchBlitCompute(scan.data(), scan.size(), max_span);
  for (const auto &act : actions) {
    auto &dst = encs[act.dst_idx];
    auto &src = encs[act.src_idx];
    CHECK(act.dst_idx < act.src_idx);
    CHECK(dst.kind == (act.is_compute ? BatchEncKind::Compute : BatchEncKind::Blit));
    CHECK(src.kind == dst.kind);
    dst.cmds.insert(dst.cmds.end(), src.cmds.begin(), src.cmds.end());
    src.cmds.clear();
    dst.fence_update.merge(src.fence_update);
    dst.fence_wait.merge(src.fence_wait);
    dst.fence_wait.subtract(dst.fence_update);
    dst.merged_count += uint16_t(1 + src.merged_count);
    src.kind = BatchEncKind::Null;
  }
  return actions;
}

size_t
countAlive(const std::vector<MockBatchEnc> &encs) {
  size_t n = 0;
  for (const auto &e : encs)
    if (e.kind != BatchEncKind::Null)
      n++;
  return n;
}

std::set<EncoderId>
reachableBefore(const std::vector<MockBatchEnc> &encs, size_t target_idx, const std::set<EncoderId> &external_pre = {}) {
  std::vector<std::set<EncoderId>> done(encs.size());
  for (size_t i = 0; i < encs.size(); i++) {
    if (encs[i].kind == BatchEncKind::Null)
      continue;
    CHECK(!encs[i].fence_wait.intersectedWith(encs[i].fence_update));
    std::set<EncoderId> waited;
    FenceSet wcopy = encs[i].fence_wait;
    wcopy.forEach([&](unsigned slot) {
      bool found = false;
      for (size_t p = i; p-- > 0;) {
        if (encs[p].kind == BatchEncKind::Null)
          continue;
        if (encs[p].fence_update.test(slot)) {
          waited.insert(slot);
          waited.insert(done[p].begin(), done[p].end());
          found = true;
          break;
        }
      }
      if (!found && external_pre.count(slot)) {
        waited.insert(slot);
        found = true;
      }
      CHECK(found);
    });
    if (i == target_idx)
      return waited;
    done[i] = waited;
    FenceSet ucopy = encs[i].fence_update;
    ucopy.forEach([&](unsigned slot) { done[i].insert(slot); });
  }
  return {};
}

bool
reached(const std::set<EncoderId> &slots, EncoderId id) {
  return slots.count(id % kParityLane) == 1;
}

void
testBatchBlitCompute(bool switch_on) {
  CHECK(batchBlitCompute() == switch_on);
  testComputeCommandListFusibility();

  {
    std::vector<MockBatchEnc> encs;
    encs.reserve(201);
    EncoderId next_id = kParityLane;
    for (uint32_t p = 0; p < 100; p++) {
      EncoderId bid = next_id++;
      EncoderId cid = next_id++;
      MockBatchEnc b{};
      b.kind = BatchEncKind::Blit;
      b.id = bid;
      b.fence_update = FenceSet(bid);
      b.cmds = {p};
      encs.push_back(b);

      MockBatchEnc c{};
      c.kind = BatchEncKind::Compute;
      c.id = cid;
      c.fence_wait = FenceSet(bid);
      c.fence_update = FenceSet(cid);
      c.cmds = {1000u + p};
      encs.push_back(c);
    }
    MockBatchEnc tail{};
    tail.kind = BatchEncKind::Barrier;
    tail.id = next_id++;
    tail.is_barrier = true;
    for (uint32_t p = 0; p < 100; p++)
      tail.fence_wait.set(kParityLane + 2 * p + 1);
    tail.fence_update = FenceSet(tail.id);
    encs.push_back(tail);

    if (switch_on) {
      auto acts = applyBatchPlan(encs);
      CHECK(acts.size() == 198);
      CHECK(countAlive(encs) == 3);
      CHECK(encs[0].kind == BatchEncKind::Blit);
      CHECK(encs[0].merged_count == 99);
      CHECK(encs[0].cmds.size() == 100);
      CHECK(encs[1].kind == BatchEncKind::Compute);
      CHECK(encs[1].merged_count == 99);
      CHECK(encs[1].cmds.size() == 100);
      for (uint32_t p = 0; p < 100; p++) {
        CHECK(encs[0].cmds[p] == p);
        CHECK(encs[1].cmds[p] == 1000u + p);
      }
    } else {
      CHECK(countAlive(encs) == 201);
    }
    auto r_tail = reachableBefore(encs, 200);
    for (uint32_t p = 0; p < 100; p++) {
      CHECK(reached(r_tail, kParityLane + 2 * p));
      CHECK(reached(r_tail, kParityLane + 2 * p + 1));
    }
  }

  {
    std::vector<MockBatchEnc> encs(4);
    encs[0] = {BatchEncKind::Blit, 256, false, true, 0x1000, true, {}, FenceSet(256), {1}};
    encs[1] = {BatchEncKind::Compute, 257, false, true, 0x1000, true, FenceSet(256), FenceSet(257), {2}};
    encs[2] = {BatchEncKind::Blit, 258, false, true, 0x1000, true, FenceSet(257), FenceSet(258), {3}};
    encs[3] = {BatchEncKind::Compute, 259, false, true, 0x1000, true, FenceSet(258), FenceSet(259), {4}};

    auto acts = applyBatchPlan(encs);
    CHECK(acts.empty());
    CHECK(countAlive(encs) == 4);
    auto r3 = reachableBefore(encs, 3);
    CHECK(reached(r3, 256) && reached(r3, 257) && reached(r3, 258));
  }

  {
    std::vector<MockBatchEnc> encs(3);
    encs[0] = {BatchEncKind::Blit, 260, false, true, 0x1000, true, {}, FenceSet(260), {1}};
    encs[1] = {BatchEncKind::Compute, 261, false, true, 0x1000, true, {}, FenceSet(261), {2}};
    encs[2] = {BatchEncKind::Blit, 262, false, true, 0x1000, true, FenceSet(261), FenceSet(262), {3}};

    auto acts = applyBatchPlan(encs);
    CHECK(acts.empty());
    CHECK(countAlive(encs) == 3);
  }

  {
    std::vector<MockBatchEnc> encs(3);
    encs[0] = {BatchEncKind::Blit, 270, false, true, 0x1000, true, {}, FenceSet(270), {1}};
    encs[1] = {BatchEncKind::Compute, 271, false, true, 0x1000, true, {}, FenceSet(271), {2}};
    encs[2] = {BatchEncKind::Blit, 272, false, true, 0x1000, true, FenceSet(270), FenceSet(272), {3}};

    auto acts = applyBatchPlan(encs);
    CHECK(acts.empty());
    CHECK(countAlive(encs) == 3);
  }

  {
    std::vector<MockBatchEnc> encs(3);
    encs[0] = {BatchEncKind::Blit, 280, false, true, 0x1000, true, {}, FenceSet(280), {1}};
    encs[1] = {BatchEncKind::Compute, 281, false, true, 0x1000, true, FenceSet(280), FenceSet(281), {2}};
    encs[2] = {BatchEncKind::Compute, 282, false, true, 0x1000, true, FenceSet(281), FenceSet(282), {3}};

    auto acts = applyBatchPlan(encs);
    CHECK(acts.empty());
    CHECK(countAlive(encs) == 3);
  }

  {
    std::vector<MockBatchEnc> encs(4);
    encs[0] = {BatchEncKind::Blit, 290, false, true, 0x1000, true, {}, FenceSet(290), {1}};
    encs[1] = {BatchEncKind::Compute, 291, false, true, 0x1000, true, FenceSet(290), FenceSet(291), {2}};
    encs[2] = {BatchEncKind::Blit, 292, false, true, 0x1000, true, {}, FenceSet(292), {3}};
    encs[3] = {BatchEncKind::Blit, 293, false, true, 0x1000, true, FenceSet(292), FenceSet(293), {4}};

    auto acts = applyBatchPlan(encs);
    CHECK(acts.size() == 1);
    CHECK(acts[0].src_idx == 2 && acts[0].dst_idx == 0 && !acts[0].is_compute);
    CHECK(encs[0].fence_update.test(290) && encs[0].fence_update.test(292));
    CHECK(encs[3].kind == BatchEncKind::Blit);
    auto r3 = reachableBefore(encs, 3);
    CHECK(reached(r3, 292));
  }

  {
    std::vector<MockBatchEnc> encs(6);
    encs[0] = {BatchEncKind::Blit, 300, false, true, 0x1000, true, {}, FenceSet(300), {1}};
    encs[1] = {BatchEncKind::Compute, 301, false, true, 0x1000, true, FenceSet(300), FenceSet(301), {2}};
    encs[2] = {BatchEncKind::Blit, 302, false, true, 0x1000, true, FenceSet(301), FenceSet(302), {3}};
    encs[3] = {BatchEncKind::Compute, 303, false, true, 0x1000, true, FenceSet(302), FenceSet(303), {4}};
    encs[4] = {BatchEncKind::Blit, 304, false, true, 0x1000, true, FenceSet(250), FenceSet(304), {5}};
    encs[5] = {BatchEncKind::Compute, 305, false, true, 0x1000, true, FenceSet(304), FenceSet(305), {6}};

    auto acts = applyBatchPlan(encs);
    CHECK(acts.size() == 2);
    CHECK(acts[0].src_idx == 4 && acts[0].dst_idx == 0 && !acts[0].is_compute);
    CHECK(acts[1].src_idx == 5 && acts[1].dst_idx == 1 && acts[1].is_compute);
    CHECK(countAlive(encs) == 4);
    CHECK(encs[0].fence_wait.test(250));
    std::set<EncoderId> ext = {250};
    auto r1 = reachableBefore(encs, 1, ext);
    CHECK(reached(r1, 250) && reached(r1, 300) && reached(r1, 304));
    auto r3 = reachableBefore(encs, 3, ext);
    CHECK(reached(r3, 250) && reached(r3, 300) && reached(r3, 301) && reached(r3, 302));
  }

  {
    std::vector<MockBatchEnc> encs(6);
    encs[0] = {BatchEncKind::Compute, 310, false, true, 0xA, true, {}, FenceSet(310), {0}};
    encs[1] = {BatchEncKind::Compute, 311, false, true, 0xB, true, {}, FenceSet(311), {1}};
    encs[2] = {BatchEncKind::Compute, 312, false, true, 0xB, false, {}, FenceSet(312), {2}};
    encs[3] = {BatchEncKind::Compute, 313, false, true, 0xB, true, {}, FenceSet(313), {3}};
    encs[4] = {BatchEncKind::Compute, 314, false, false, 0xA, true, {}, FenceSet(314), {4}};
    encs[5] = {BatchEncKind::Compute, 315, false, true, 0xA, true, {}, FenceSet(315), {5}};

    auto acts = applyBatchPlan(encs);
    CHECK(acts.size() == 2);
    CHECK(acts[0].src_idx == 3 && acts[0].dst_idx == 1 && acts[0].is_compute);
    CHECK(acts[1].src_idx == 5 && acts[1].dst_idx == 0 && acts[1].is_compute);
    CHECK(encs[0].cmds == (std::vector<uint32_t>{0, 5}));
    CHECK(encs[1].cmds == (std::vector<uint32_t>{1, 3}));
    CHECK(encs[2].kind == BatchEncKind::Compute && encs[2].cmds == (std::vector<uint32_t>{2}));
    CHECK(encs[4].kind == BatchEncKind::Compute && encs[4].cmds == (std::vector<uint32_t>{4}));
  }

  {
    std::vector<MockBatchEnc> encs(9);
    encs[0] = {BatchEncKind::Blit, 320, false, true, 0x1000, true, {}, FenceSet(320), {0}};
    encs[1] = {BatchEncKind::Null, 321, false, true, 0, false, {}, {}, {}};
    encs[2] = {BatchEncKind::Blit, 322, false, true, 0x1000, true, {}, FenceSet(322), {2}};
    encs[3] = {BatchEncKind::Blit, 323, true, true, 0x1000, true, {}, FenceSet(323), {3}};
    encs[4] = {BatchEncKind::Blit, 324, false, true, 0x1000, true, {}, FenceSet(324), {4}};
    encs[5] = {BatchEncKind::Barrier, 325, true, true, 0, false, {}, FenceSet(325), {5}};
    encs[6] = {BatchEncKind::Compute, 326, false, true, 0x1000, true, {}, FenceSet(326), {6}};
    encs[7] = {BatchEncKind::Compute, 327, true, true, 0x1000, true, {}, FenceSet(327), {7}};
    encs[8] = {BatchEncKind::Compute, 328, false, true, 0x1000, true, {}, FenceSet(328), {8}};

    auto acts = applyBatchPlan(encs);
    CHECK(acts.size() == 1);
    CHECK(acts[0].src_idx == 2 && acts[0].dst_idx == 0 && !acts[0].is_compute);
    CHECK(encs[3].kind == BatchEncKind::Blit && encs[3].merged_count == 0);
    CHECK(encs[4].kind == BatchEncKind::Blit && encs[4].merged_count == 0);
    CHECK(encs[6].kind == BatchEncKind::Compute && encs[6].merged_count == 0);
    CHECK(encs[7].kind == BatchEncKind::Compute && encs[7].merged_count == 0);
    CHECK(encs[8].kind == BatchEncKind::Compute && encs[8].merged_count == 0);
  }

  {
    std::vector<MockBatchEnc> ok_span(2);
    ok_span[0] = {BatchEncKind::Blit, 256, false, true, 0x1000, true, {}, FenceSet(256), {1}};
    ok_span[1] = {BatchEncKind::Blit, 256 + 254, false, true, 0x1000, true, {}, FenceSet(256 + 254), {2}};
    CHECK(applyBatchPlan(ok_span).size() == 1);

    std::vector<MockBatchEnc> eq255(2);
    eq255[0] = {BatchEncKind::Blit, 256, false, true, 0x1000, true, {}, FenceSet(256), {1}};
    eq255[1] = {BatchEncKind::Blit, 256 + 255, false, true, 0x1000, true, {}, FenceSet(256 + 255), {2}};
    CHECK(applyBatchPlan(eq255).empty());

    std::vector<MockBatchEnc> eq256(2);
    eq256[0] = {BatchEncKind::Compute, 256, false, true, 0x1000, true, {}, FenceSet(256), {1}};
    eq256[1] = {BatchEncKind::Compute, 256 + 256, false, true, 0x1000, true, {}, FenceSet(256 + 256), {2}};
    CHECK(applyBatchPlan(eq256).empty());

    std::vector<MockBatchEnc> big;
    big.reserve(260);
    EncoderId nid = 256;
    for (uint32_t p = 0; p < 130; p++) {
      EncoderId bid = nid++;
      EncoderId cid = nid++;
      big.push_back({BatchEncKind::Blit, bid, false, true, 0x1000, true, {}, FenceSet(bid), {p}});
      big.push_back({BatchEncKind::Compute, cid, false, true, 0x1000, true, FenceSet(bid), FenceSet(cid), {p}});
    }
    auto acts = applyBatchPlan(big);
    CHECK(acts.size() == 256);
    CHECK(countAlive(big) == 4);
    CHECK(big[0].kind == BatchEncKind::Blit && big[0].cmds.size() == 128);
    CHECK(big[1].kind == BatchEncKind::Compute && big[1].cmds.size() == 128);
    CHECK(big[256].kind == BatchEncKind::Blit && big[256].cmds.size() == 2);
    CHECK(big[257].kind == BatchEncKind::Compute && big[257].cmds.size() == 2);
  }
}

enum class LoadAct : uint32_t { DontCare = 0, Load = 1, Clear = 2 };
enum class StoreAct : uint32_t { DontCare = 0, Store = 1, Resolve = 2, StoreAndResolve = 3 };

struct FakeDsView {
  uint32_t depth_bpp = 4;
  uint32_t stencil_bpp = 1;
  uint32_t samples = 1;
};

struct FakeDsViewRef {
  const FakeDsView *p = nullptr;
  const FakeDsView *ptr() const { return p; }
  explicit operator bool() const { return p != nullptr; }
  bool operator==(const FakeDsViewRef &o) const { return p == o.p; }
  bool operator!=(const FakeDsViewRef &o) const { return p != o.p; }
};

struct FakeDsAttachment {
  FakeDsViewRef attachment;
  LoadAct load_action = LoadAct::Load;
  StoreAct store_action = StoreAct::Store;
  uint16_t level = 0;
  uint16_t slice = 0;
  uint32_t depth_plane = 0;
};

struct FakeRenderEnc {
  uint8_t dsv_planar_flags = 0;
  uint8_t dsv_readonly_flags = 0;
  uint32_t render_target_width = 1000;
  uint32_t render_target_height = 1000;
  uint16_t render_target_array_length = 0;
  FakeDsAttachment depth{};
  FakeDsAttachment stencil{};
  FenceSet fence_wait{};
  FenceSet fence_wait_vertex{};
  FenceSet fence_update{};
  FenceSet fence_update_vertex{};
  uint8_t gw2_ds_used = 0;
  uint8_t gw2_dead_ds_store = 0;
};

std::string
extractField(const std::string &line, const std::string &key) {
  std::string needle = key + "=";
  size_t pos = line.find(needle);
  if (pos == std::string::npos)
    return {};
  pos += needle.size();
  size_t end = line.find(' ', pos);
  return end == std::string::npos ? line.substr(pos) : line.substr(pos, end - pos);
}

void
testDeadDepthStencilStore(bool switch_on) {
  CHECK(elideDeadStore() == switch_on);

  FakeDsView ds1{4, 1, 1}, ds2{4, 1, 1};
  auto is_store = [](StoreAct s) { return s == StoreAct::Store; };
  auto is_clear = [](LoadAct l) { return l == LoadAct::Clear; };

  auto make_pair = [&]() {
    FakeRenderEnc r0{}, r1{};
    r0.dsv_planar_flags = kDepthPlane | kStencilPlane;
    r0.dsv_readonly_flags = 0;
    r0.depth = {{&ds1}, LoadAct::Clear, StoreAct::Store, 0, 0, 0};
    r0.stencil = {{&ds1}, LoadAct::Clear, StoreAct::Store, 0, 0, 0};
    r0.fence_update = FenceSet(260);
    r0.fence_update_vertex = FenceSet(259);

    r1.dsv_planar_flags = kDepthPlane | kStencilPlane;
    r1.dsv_readonly_flags = 0;
    r1.depth = {{&ds1}, LoadAct::Clear, StoreAct::Store, 0, 0, 0};
    r1.stencil = {{&ds1}, LoadAct::Clear, StoreAct::Store, 0, 0, 0};
    r1.fence_wait = FenceSet(260);
    r1.fence_update = FenceSet(262);
    r1.fence_update_vertex = FenceSet(261);
    return std::pair{r0, r1};
  };

  {
    auto [r0, r1] = make_pair();
    uint8_t m = markDeadDepthStencilStoreByRender(&r0, &r1, is_store, is_clear);
    CHECK(m == (kDepthPlane | kStencilPlane));
    CHECK(r0.gw2_dead_ds_store == (kDepthPlane | kStencilPlane));
  }

  {
    auto [r0, r1] = make_pair();
    r1.stencil.load_action = LoadAct::Load;
    uint8_t m = markDeadDepthStencilStoreByRender(&r0, &r1, is_store, is_clear);
    CHECK(m == kDepthPlane);
    CHECK(r0.gw2_dead_ds_store == kDepthPlane);
  }

  {
    auto [r0, r1] = make_pair();
    r1.depth.load_action = LoadAct::Load;
    uint8_t m = markDeadDepthStencilStoreByRender(&r0, &r1, is_store, is_clear);
    CHECK(m == kStencilPlane);
    CHECK(r0.gw2_dead_ds_store == kStencilPlane);
  }

  {
    auto [r0, r1] = make_pair();
    r0.dsv_planar_flags = kDepthPlane;
    r1.dsv_planar_flags = kDepthPlane;
    r0.stencil.attachment = {};
    r1.stencil.attachment = {};
    uint8_t m = markDeadDepthStencilStoreByRender(&r0, &r1, is_store, is_clear);
    CHECK(m == kDepthPlane);
  }

  {
    auto [r0, r1] = make_pair();
    r0.dsv_readonly_flags = kDepthPlane;
    uint8_t m = markDeadDepthStencilStoreByRender(&r0, &r1, is_store, is_clear);
    CHECK(m == kStencilPlane);
  }

  {
    auto [r0, r1] = make_pair();
    r1.dsv_readonly_flags = kStencilPlane;
    uint8_t m = markDeadDepthStencilStoreByRender(&r0, &r1, is_store, is_clear);
    CHECK(m == kDepthPlane);
  }

  {
    auto [r0, r1] = make_pair();
    r1.depth.attachment = {&ds2};
    r1.stencil.attachment = {&ds2};
    CHECK(markDeadDepthStencilStoreByRender(&r0, &r1, is_store, is_clear) == 0);
  }

  {
    auto [r0, r1] = make_pair();
    r1.depth.depth_plane = 1;
    r1.stencil.depth_plane = 1;
    CHECK(markDeadDepthStencilStoreByRender(&r0, &r1, is_store, is_clear) == 0);
  }

  {
    auto [r0, r1] = make_pair();
    r1.depth.level = 1;
    r1.stencil.level = 1;
    CHECK(markDeadDepthStencilStoreByRender(&r0, &r1, is_store, is_clear) == 0);
  }

  {
    auto [r0, r1] = make_pair();
    r1.depth.slice = 2;
    r1.stencil.slice = 2;
    CHECK(markDeadDepthStencilStoreByRender(&r0, &r1, is_store, is_clear) == 0);
  }

  {
    auto [r0, r1] = make_pair();
    r1.render_target_array_length = 2;
    CHECK(markDeadDepthStencilStoreByRender(&r0, &r1, is_store, is_clear) == 0);
  }

  {
    auto [r0, r1] = make_pair();
    r1.render_target_width = 500;
    CHECK(markDeadDepthStencilStoreByRender(&r0, &r1, is_store, is_clear) == 0);
  }
  {
    auto [r0, r1] = make_pair();
    r1.render_target_height = 500;
    CHECK(markDeadDepthStencilStoreByRender(&r0, &r1, is_store, is_clear) == 0);
  }

  {
    auto [r0, r1] = make_pair();
    r1.fence_wait_vertex = FenceSet(260);
    CHECK(markDeadDepthStencilStoreByRender(&r0, &r1, is_store, is_clear) == 0);
  }

  {
    auto [r0, r1] = make_pair();
    r0.depth.store_action = StoreAct::DontCare;
    r1.stencil.load_action = LoadAct::DontCare;
    CHECK(markDeadDepthStencilStoreByRender(&r0, &r1, is_store, is_clear) == 0);
  }

  auto run_chunk = [&](bool with_intervening_reader) {
    struct SimEnc {
      enum Kind { Null, Render, Clear, Compute } kind = Null;
      FakeRenderEnc r{};
      uint32_t clear_dsv = 0;
      FakeDsViewRef clear_att{};
      FenceSet wait{};
      FenceSet update{};
    };
    std::vector<SimEnc> encs;
    {
      SimEnc e{};
      e.kind = SimEnc::Render;
      e.r.dsv_planar_flags = kDepthPlane | kStencilPlane;
      e.r.depth = {{&ds1}, LoadAct::Load, StoreAct::Store, 0, 0, 0};
      e.r.stencil = {{&ds1}, LoadAct::Load, StoreAct::Store, 0, 0, 0};
      e.r.fence_update = FenceSet(260);
      e.r.fence_update_vertex = FenceSet(259);
      e.r.gw2_ds_used = kDepthPlane;
      encs.push_back(e);
    }
    if (with_intervening_reader) {
      SimEnc e{};
      e.kind = SimEnc::Compute;
      e.wait = FenceSet(260);
      e.update = FenceSet(261);
      encs.push_back(e);
    }
    {
      SimEnc e{};
      e.kind = SimEnc::Clear;
      e.clear_dsv = kDepthPlane | kStencilPlane;
      e.clear_att = {&ds1};
      e.wait = FenceSet(with_intervening_reader ? 261 : 260);
      e.update = FenceSet(262);
      encs.push_back(e);
    }
    {
      SimEnc e{};
      e.kind = SimEnc::Render;
      e.r.dsv_planar_flags = kDepthPlane | kStencilPlane;
      e.r.depth = {{&ds1}, LoadAct::Load, StoreAct::Store, 0, 0, 0};
      e.r.stencil = {{&ds1}, LoadAct::Load, StoreAct::Store, 0, 0, 0};
      e.r.fence_wait = FenceSet(262);
      e.r.fence_update = FenceSet(264);
      e.r.fence_update_vertex = FenceSet(263);
      e.r.gw2_ds_used = kDepthPlane | kStencilPlane;
      encs.push_back(e);
    }

    auto hasDep = [](const SimEnc &latter, const SimEnc &former) {
      FenceSet wf = former.kind == SimEnc::Render ? former.r.fence_wait.unionOf(former.r.fence_wait_vertex) : former.wait;
      FenceSet uf = former.kind == SimEnc::Render ? former.r.fence_update.unionOf(former.r.fence_update_vertex) : former.update;
      FenceSet wl = latter.kind == SimEnc::Render ? latter.r.fence_wait.unionOf(latter.r.fence_wait_vertex) : latter.wait;
      FenceSet ul = latter.kind == SimEnc::Render ? latter.r.fence_update.unionOf(latter.r.fence_update_vertex) : latter.update;
      return uf.intersectedWith(wl) || ul.intersectedWith(wf);
    };

    for (size_t j = encs.size() - 1; j-- > 0;) {
      if (encs[j].kind != SimEnc::Clear && encs[j].kind != SimEnc::Render)
        continue;
      for (size_t i = j + 1; i < encs.size(); i++) {
        if (encs[i].kind == SimEnc::Null)
          continue;
        if (encs[j].kind == SimEnc::Clear && encs[i].kind == SimEnc::Render) {
          if ((encs[j].clear_dsv & 1) && encs[i].r.depth.attachment == encs[j].clear_att) {
            encs[i].r.depth.load_action = LoadAct::Clear;
            encs[j].clear_dsv &= ~1u;
          }
          if ((encs[j].clear_dsv & 2) && encs[i].r.stencil.attachment == encs[j].clear_att) {
            encs[i].r.stencil.load_action = LoadAct::Clear;
            encs[j].clear_dsv &= ~2u;
          }
          if (encs[j].clear_dsv == 0) {
            encs[i].r.fence_update.merge(encs[j].update);
            encs[i].r.fence_wait.merge(encs[j].wait);
            encs[i].r.fence_wait.subtract(encs[j].update);
            encs[j].kind = SimEnc::Null;
            break;
          }
        }
        if (encs[j].kind == SimEnc::Render && encs[i].kind == SimEnc::Render) {
          markDeadDepthStencilStoreByRender(&encs[j].r, &encs[i].r, is_store, is_clear);
        }
        if (hasDep(encs[i], encs[j]))
          break;
      }
    }

    if (switch_on) {
      for (auto &e : encs) {
        if (e.kind != SimEnc::Render)
          continue;
        if ((e.r.gw2_dead_ds_store & kDepthPlane) && e.r.depth.store_action == StoreAct::Store)
          e.r.depth.store_action = StoreAct::DontCare;
        if ((e.r.gw2_dead_ds_store & kStencilPlane) && e.r.stencil.store_action == StoreAct::Store)
          e.r.stencil.store_action = StoreAct::DontCare;
      }
    }

    EncodeCounters enc_cnt{};
    for (const auto &e : encs) {
      if (e.kind != SimEnc::Render)
        continue;
      uint64_t area = uint64_t(e.r.render_target_width) * e.r.render_target_height;
      enc_cnt.countDepthStencilPlane(
          Aspect::Depth, area * 4, e.r.depth.load_action == LoadAct::Load, e.r.depth.store_action == StoreAct::Store,
          e.r.depth.load_action == LoadAct::Clear, (e.r.gw2_ds_used & kDepthPlane) != 0
      );
      enc_cnt.countDepthStencilPlane(
          Aspect::Stencil, area * 1, e.r.stencil.load_action == LoadAct::Load,
          e.r.stencil.store_action == StoreAct::Store, e.r.stencil.load_action == LoadAct::Clear,
          (e.r.gw2_ds_used & kStencilPlane) != 0
      );
    }
    enc_cnt.publishChunk();
    std::string line = g_encode(1.0, 1);

    if (with_intervening_reader) {
      CHECK(encs[0].r.gw2_dead_ds_store == 0);
      CHECK(encs[0].r.depth.store_action == StoreAct::Store);
      CHECK(encs[0].r.stencil.store_action == StoreAct::Store);
      CHECK(extractField(line, "storeMB") == "color:0.0,depth:8.0,stencil:2.0");
      CHECK(extractField(line, "unusedMB") == "depth:0.0,stencil:2.0");
    } else {
      CHECK(encs[0].r.gw2_dead_ds_store == (kDepthPlane | kStencilPlane));
      if (switch_on) {
        CHECK(encs[0].r.depth.store_action == StoreAct::DontCare);
        CHECK(encs[0].r.stencil.store_action == StoreAct::DontCare);
        CHECK(extractField(line, "storeMB") == "color:0.0,depth:4.0,stencil:1.0");
        CHECK(extractField(line, "unusedMB") == "depth:0.0,stencil:1.0");
      } else {
        CHECK(encs[0].r.depth.store_action == StoreAct::Store);
        CHECK(encs[0].r.stencil.store_action == StoreAct::Store);
        CHECK(extractField(line, "storeMB") == "color:0.0,depth:8.0,stencil:2.0");
        CHECK(extractField(line, "unusedMB") == "depth:0.0,stencil:2.0");
      }
    }
    CHECK(extractField(line, "deadstoreMB") == "color:0.0");
  };

  run_chunk(false);
  run_chunk(true);
}

void
testPassDumpWave3(bool switch_on) {
  std::string begin = formatPassDumpBegin(120, switch_on, true, true, true, true, switch_on);
  std::string expected =
      std::format("PASSDUMP frame=120 begin elide={} discard=1 fold=1 dedup=1 fsdc=1 batch={}", int(switch_on), int(switch_on));
  CHECK(begin == expected);
  CHECK(begin.size() <= kPassDumpMaxLine);

  std::string blit = formatPassDumpSimple(120, 3, "Blit", std::format("cmds={} merged={}", 100, 99));
  CHECK(blit == "PASSDUMP f=120 #3 Blit cmds=100 merged=99");
  CHECK(blit.size() <= kPassDumpMaxLine);

  std::string comp = formatPassDumpSimple(120, 4, "Compute", std::format("dispatches={} merged={}", 100, 99));
  CHECK(comp == "PASSDUMP f=120 #4 Compute dispatches=100 merged=99");
  CHECK(comp.size() <= kPassDumpMaxLine);
}

} // namespace

int
main(int argc, char **argv) {
  if (argc != 2 || (std::strcmp(argv[1], "on") != 0 && std::strcmp(argv[1], "off") != 0)) {
    std::printf("usage: %s on|off\n", argv[0]);
    return 2;
  }
  bool switch_on = std::strcmp(argv[1], "on") == 0;

  testBatchBlitCompute(switch_on);
  testDeadDepthStencilStore(switch_on);
  testPassDumpWave3(switch_on);

  std::printf("rp_wave3_test (%s): %s\n", argv[1], failures ? "FAILED" : "ok");
  return failures ? 1 : 0;
}
