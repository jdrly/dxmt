// gw2-test: pure
// gw2-build: clang++ -std=c++20 -Wall -Wextra -DGW2_TEST_REAL_ENV -Itests/gw2/shim -Isrc/dxmt -Isrc/util tests/gw2/rp_timing_test.cpp src/dxmt/dxmt_gw2_rp_opt.cpp src/dxmt/dxmt_gw2_switches.cpp -o $OUT
// gw2-run: "$OUT" default
// gw2-run: DXMT_PASS_TIMING=1 "$OUT" on

#include "dxmt_gw2_rp_opt.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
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

namespace {

using namespace dxmt::gw2;

bool
near(double a, double b, double eps = 1e-4) {
  return std::abs(a - b) <= eps;
}

void
testShaderHashesAndTrackers() {
  CHECK(!makeShaderShortHash(nullptr).valid);
  CHECK(formatShortSha1(ShaderShortHash{}).empty());

  const uint8_t d1[20] = {0xab, 0xcd, 0x12, 0x34, 0xef, 0x56, 0x78, 0x90};
  const uint8_t d2[20] = {0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef};
  const uint8_t d3[20] = {0xfe, 0xdc, 0xba, 0x98, 0x76, 0x54, 0x32, 0x10};
  auto h1 = makeShaderShortHash(d1);
  auto h2 = makeShaderShortHash(d2);
  auto h3 = makeShaderShortHash(d3);
  CHECK(h1.valid);
  CHECK(formatShortSha1(h1) == "abcd1234ef56");
  CHECK(formatShortSha1(h2) == "0123456789ab");
  CHECK(formatShortSha1(h3) == "fedcba987654");

  RenderShaderTracker r0;
  r0.record(h1, h2);
  r0.record(h1, h3);
  r0.record(h1, h3);
  CHECK(r0.first_vs == h1 && r0.first_ps == h2);
  auto dom0 = r0.dominant();
  CHECK(dom0.vs == h1 && dom0.ps == h3 && dom0.draws == 2);

  RenderShaderTracker r1;
  r1.record(h1, h2, 2);
  r0.mergeFrom(r1);
  CHECK(r0.first_vs == h1 && r0.first_ps == h2);
  auto dom_merged = r0.dominant();
  CHECK(dom_merged.vs == h1 && dom_merged.ps == h2 && dom_merged.draws == 3);

  RenderShaderTracker tie;
  tie.record(h1, h2, 2);
  tie.record(h2, h3, 2);
  CHECK(tie.dominant().ps == h2);

  RenderShaderTracker capped;
  for (uint32_t i = 0; i < 80; i++) {
    uint8_t buf[20]{};
    buf[0] = uint8_t(i & 0xff);
    buf[1] = uint8_t((i >> 8) & 0xff);
    capped.record(h1, makeShaderShortHash(buf));
  }
  CHECK(capped.pairs.size() == RenderShaderTracker::kMaxTrackedPairs);
  capped.record(h1, capped.pairs[5].ps, 10);
  CHECK(capped.dominant().ps == capped.pairs[5].ps && capped.dominant().draws == 11);

  ComputeShaderTracker c0;
  c0.record(h1, 2);
  ComputeShaderTracker c1;
  c1.record(h2, 5);
  c0.mergeFrom(c1);
  CHECK(c0.first_cs == h1);
  CHECK(c0.dominant().cs == h2 && c0.dominant().dispatches == 5);
}

void
testCalibration() {
  TimestampCalibrationPoint ns_a{1'000'000'000ull, 2'000'000'000ull, 1'000'000'000ull, 125, 3};
  TimestampCalibrationPoint ns_b{1'010'000'000ull, 2'010'000'000ull, 1'010'000'000ull, 125, 3};
  CHECK(near(computeGpuNsPerTick(ns_a, ns_b), 1.0, 1e-6));

  TimestampCalibrationPoint apple_ns_a{1'000'000'000ull, 1'000'000ull, 1'000'000'000ull, 125, 3};
  TimestampCalibrationPoint apple_ns_b{1'010'000'000ull, 1'240'000ull, 1'010'000'000ull, 125, 3};
  CHECK(near(computeGpuNsPerTick(apple_ns_a, apple_ns_b), 125.0 / 3.0, 1e-4));

  TimestampCalibrationPoint apple_mach_a{1'000'000ull, 1'000'000ull, 1'000'000'000ull, 125, 3};
  TimestampCalibrationPoint apple_mach_b{1'240'000ull, 1'240'000ull, 1'010'000'000ull, 125, 3};
  CHECK(near(computeGpuNsPerTick(apple_mach_a, apple_mach_b), 125.0 / 3.0, 1e-4));

  TimestampCalibrationPoint no_cpu_a{0, 100'000ull, 5'000'000'000ull, 125, 3};
  TimestampCalibrationPoint no_cpu_b{0, 340'000ull, 5'010'000'000ull, 125, 3};
  CHECK(near(computeGpuNsPerTick(no_cpu_a, no_cpu_b), 125.0 / 3.0, 1e-4));

  TimestampCalibrationPoint bad_gpu_a{100, 500, 100, 1, 1};
  TimestampCalibrationPoint bad_gpu_b{200, 500, 200, 1, 1};
  CHECK(near(computeGpuNsPerTick(bad_gpu_a, bad_gpu_b), 1.0, 1e-6));
}

void
testTimingDeltas() {
  auto seq = computeRenderTimingDelta(1000, 2000, 2000, 5000);
  CHECK(seq.valid && seq.v_valid && seq.f_valid);
  CHECK(seq.v_ticks == 1000 && seq.f_ticks == 3000 && seq.gpu_ticks == 4000);

  auto gap = computeRenderTimingDelta(1000, 2000, 9000, 12000);
  CHECK(gap.valid && gap.v_valid && gap.f_valid);
  CHECK(gap.v_ticks == 1000 && gap.f_ticks == 3000 && gap.gpu_ticks == 4000);

  auto overlap = computeRenderTimingDelta(1000, 3000, 2000, 5000);
  CHECK(overlap.valid && overlap.v_valid && overlap.f_valid);
  CHECK(overlap.v_ticks == 2000 && overlap.f_ticks == 3000 && overlap.gpu_ticks == 4000);

  auto frag_only = computeRenderTimingDelta(kCounterErrorValue, kCounterErrorValue, 4000, 6500);
  CHECK(frag_only.valid && !frag_only.v_valid && frag_only.f_valid);
  CHECK(frag_only.v_ticks == 0 && frag_only.f_ticks == 2500 && frag_only.gpu_ticks == 2500);

  auto vert_only = computeRenderTimingDelta(4000, 5200, kCounterErrorValue, 7000);
  CHECK(vert_only.valid && vert_only.v_valid && !vert_only.f_valid);
  CHECK(vert_only.v_ticks == 1200 && vert_only.f_ticks == 0 && vert_only.gpu_ticks == 1200);

  auto both_bad = computeRenderTimingDelta(kCounterErrorValue, 100, 500, 400);
  CHECK(!both_bad.valid && !both_bad.v_valid && !both_bad.f_valid && both_bad.gpu_ticks == 0);

  auto zero_vert = computeRenderTimingDelta(0, 0, 4000, 6500);
  CHECK(zero_vert.valid && !zero_vert.v_valid && zero_vert.f_valid && zero_vert.gpu_ticks == 2500);
  auto zero_start = computeRenderTimingDelta(0, 5000, 0, 0);
  CHECK(!zero_start.valid && !zero_start.v_valid && !zero_start.f_valid);

  auto enc_ok = computeEncoderTimingDelta(100, 450);
  CHECK(enc_ok.valid && enc_ok.gpu_ticks == 350);

  auto enc_zero = computeEncoderTimingDelta(100, 100);
  CHECK(enc_zero.valid && enc_zero.gpu_ticks == 0);

  auto enc_zero_sample = computeEncoderTimingDelta(0, 100);
  CHECK(!enc_zero_sample.valid);

  auto enc_err = computeEncoderTimingDelta(kCounterErrorValue, 100);
  CHECK(!enc_err.valid);

  auto enc_back = computeEncoderTimingDelta(200, 100);
  CHECK(!enc_back.valid);
}

void
testResolveTopAndFormatting() {
  const uint8_t vs_raw[20] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
  const uint8_t ps_raw[20] = {0xab, 0xcd, 0x12, 0x34, 0xef, 0x56};
  const uint8_t cs_raw[20] = {0xde, 0xad, 0xbe, 0xef, 0x00, 0x01};
  auto vs = makeShaderShortHash(vs_raw);
  auto ps = makeShaderShortHash(ps_raw);
  auto cs = makeShaderShortHash(cs_raw);

  std::vector<PassTimingEncoderMeta> metas;
  std::vector<uint64_t> raw;
  auto push_render = [&](uint32_t idx, uint64_t vs0, uint64_t ve0, uint64_t fs0, uint64_t fe0, uint32_t draws) {
    PassTimingEncoderMeta m{};
    m.kind = PassTimingKind::Render;
    m.index = idx;
    m.sample_base = uint32_t(raw.size());
    m.sample_count = 4;
    m.ops = draws;
    m.width = 3840;
    m.height = 2160;
    m.samples = 1;
    m.pso_count = 4;
    m.vs_sha1 = vs;
    m.ps_sha1 = ps;
    metas.push_back(m);
    raw.insert(raw.end(), {vs0, ve0, fs0, fe0});
  };
  auto push_simple = [&](PassTimingKind kind, uint32_t idx, uint64_t s0, uint64_t e0, uint32_t ops) {
    PassTimingEncoderMeta m{};
    m.kind = kind;
    m.index = idx;
    m.sample_base = uint32_t(raw.size());
    m.sample_count = (kind == PassTimingKind::Clear || kind == PassTimingKind::Resolve) ? 4u : 2u;
    m.ops = ops;
    m.width = 1920;
    m.height = 1080;
    m.samples = kind == PassTimingKind::Resolve ? 4u : 1u;
    if (kind == PassTimingKind::Compute) {
      m.pso_count = 2;
      m.cs_sha1 = cs;
    }
    metas.push_back(m);
    if (m.sample_count == 4)
      raw.insert(raw.end(), {kCounterErrorValue, kCounterErrorValue, s0, e0});
    else
      raw.insert(raw.end(), {s0, e0});
  };

  push_render(233, 1'000'000, 2'100'000, 3'000'000, 10'320'000, 575);
  push_simple(PassTimingKind::Compute, 10, 20'000'000, 22'500'000, 8);
  push_simple(PassTimingKind::Blit, 11, 23'000'000, 23'500'000, 3);
  push_simple(PassTimingKind::Clear, 12, 24'000'000, 24'250'000, 0);
  push_simple(PassTimingKind::Resolve, 13, 25'000'000, 25'750'000, 0);
  push_render(14, kCounterErrorValue, kCounterErrorValue, kCounterErrorValue, kCounterErrorValue, 1);

  for (uint32_t i = 0; i < 16; i++)
    push_simple(PassTimingKind::Compute, 100 + i, 30'000'000, 30'000'000 + uint64_t(i + 1) * 100'000, 1);

  auto resolved = resolvePassTimingEntries(metas.data(), metas.size(), raw.data(), raw.size(), 1.0);
  CHECK(resolved.size() == metas.size());
  CHECK(resolved[0].valid && near(resolved[0].v_ms, 1.10) && near(resolved[0].f_ms, 7.32) &&
        near(resolved[0].gpu_ms, 8.42));
  CHECK(near(resolved[0].v_start_ms, 0.00) && near(resolved[0].v_end_ms, 1.10));
  CHECK(near(resolved[0].f_start_ms, 2.00) && near(resolved[0].f_end_ms, 9.32));
  CHECK(resolved[1].valid && resolved[1].e_valid && near(resolved[1].gpu_ms, 2.50));
  CHECK(near(resolved[1].e_start_ms, 19.00) && near(resolved[1].e_end_ms, 21.50));
  CHECK(resolved[2].valid && resolved[2].e_valid && near(resolved[2].gpu_ms, 0.50));
  CHECK(near(resolved[2].e_start_ms, 22.00) && near(resolved[2].e_end_ms, 22.50));
  CHECK(resolved[3].valid && !resolved[3].v_valid && resolved[3].f_valid && near(resolved[3].gpu_ms, 0.25));
  CHECK(near(resolved[3].f_start_ms, 23.00) && near(resolved[3].f_end_ms, 23.25));
  CHECK(resolved[4].valid && !resolved[4].v_valid && resolved[4].f_valid && near(resolved[4].gpu_ms, 0.75));
  CHECK(near(resolved[4].f_start_ms, 24.00) && near(resolved[4].f_end_ms, 24.75));
  CHECK(!resolved[5].valid && !resolved[5].v_valid && !resolved[5].f_valid && !resolved[5].e_valid);

  auto top = selectTopPassTimings(resolved, kPassTimeTopN);
  CHECK(top.size() == kPassTimeTopN);
  CHECK(top[0].meta.index == 233 && near(top[0].gpu_ms, 8.42));
  CHECK(top[1].meta.index == 10 && near(top[1].gpu_ms, 2.50));
  for (size_t i = 1; i < top.size(); i++) {
    CHECK(top[i].valid);
    CHECK(top[i - 1].gpu_ms >= top[i].gpu_ms);
    if (top[i - 1].gpu_ms == top[i].gpu_ms)
      CHECK(top[i - 1].meta.index < top[i].meta.index);
  }

  std::string top0 = formatPassTimeEntry(120, top[0], true);
  CHECK(top0 == "PASSTIME top #233 Render gpu=8.42ms (v=1.10ms f=7.32ms) vt=[0.00..1.10] ft=[2.00..9.32] draws=575 dim=3840x2160 s=1 merged=0 psos=4 vs=112233445566 ps=abcd1234ef56");
  CHECK(top0.size() <= kPassDumpMaxLine);

  std::string enc0 = formatPassTimeEntry(120, resolved[0], false);
  CHECK(enc0 == "PASSTIME f=120 #233 Render gpu=8.42ms (v=1.10ms f=7.32ms) vt=[0.00..1.10] ft=[2.00..9.32] draws=575 dim=3840x2160 s=1 merged=0 psos=4 vs=112233445566 ps=abcd1234ef56");

  std::string comp1 = formatPassTimeEntry(120, resolved[1], false);
  CHECK(comp1 == "PASSTIME f=120 #10 Compute gpu=2.50ms et=[19.00..21.50] dispatches=8 merged=0 psos=2 cs=deadbeef0001");

  std::string blit2 = formatPassTimeEntry(120, resolved[2], false);
  CHECK(blit2 == "PASSTIME f=120 #11 Blit gpu=0.50ms et=[22.00..22.50] cmds=3 merged=0");

  std::string clear3 = formatPassTimeEntry(120, resolved[3], false);
  CHECK(clear3 == "PASSTIME f=120 #12 Clear gpu=0.25ms (v=n/a f=0.25ms) ft=[23.00..23.25] dim=1920x1080 s=1");

  std::string resolve4 = formatPassTimeEntry(120, resolved[4], false);
  CHECK(resolve4 == "PASSTIME f=120 #13 Resolve gpu=0.75ms (v=n/a f=0.75ms) ft=[24.00..24.75] dim=1920x1080 s=4");

  std::string bad5 = formatPassTimeEntry(120, resolved[5], false);
  CHECK(bad5.find("PASSTIME f=120 #14 Render gpu=n/a (v=n/a f=n/a) draws=") == 0);

  auto summary = summarizePassTimingChunk(resolved);
  CHECK(summary.valid_count == 21 && summary.total_count == 22);
  CHECK(near(summary.gpu_sum_ms, 26.02));
  CHECK(near(summary.wall_ms, 30.60));
  CHECK(near(summary.busy_ms, 14.02));
  CHECK(near(summary.v_sum_ms, 1.10));
  CHECK(near(summary.f_sum_ms, 8.32));
  CHECK(near(summary.vf_ovlp_ms, 0.0));

  std::string chunk_hdr = formatPassTimeChunk(120, 0, 77, summary, 41.6667);
  CHECK(chunk_hdr == "PASSTIME frame=120 chunk=0 seq=77 encoders=21/22 gpu_sum=26.02ms wall=30.60ms busy=14.02ms v_sum=1.10ms f_sum=8.32ms vf_ovlp=0.00ms scale=41.6667ns/t");
  CHECK(chunk_hdr.size() <= kPassDumpMaxLine);

  std::string end_line = formatPassTimeEnd(120, 2, resolved, &summary);
  CHECK(end_line == "PASSTIME frame=120 end encoders=21/22 chunks=2 gpu_sum=26.02ms wall=30.60ms busy=14.02ms v_sum=1.10ms f_sum=8.32ms vf_ovlp=0.00ms render=8.42ms compute=16.10ms blit=0.50ms clear=0.25ms resolve=0.75ms");
  CHECK(end_line.size() <= kPassDumpMaxLine);

  std::string begin_off = formatPassDumpBegin(120, true, true, true, true, true, true, false);
  CHECK(begin_off == "PASSDUMP frame=120 begin elide=1 discard=1 fold=1 dedup=1 fsdc=1 batch=1");
  std::string begin_on = formatPassDumpBegin(120, true, true, true, true, true, true, true);
  CHECK(begin_on == "PASSDUMP frame=120 begin elide=1 discard=1 fold=1 dedup=1 fsdc=1 batch=1 timing=1");

  PassDumpRenderInfo rinfo{};
  rinfo.frame = 120;
  rinfo.index = 233;
  rinfo.draws = 575;
  rinfo.width = 3840;
  rinfo.height = 2160;
  rinfo.pso_count = 4;
  rinfo.vs_sha1 = vs;
  rinfo.ps_sha1 = ps;
  std::string rdump = formatPassDumpRender(rinfo);
  CHECK(rdump.find(" psos=4 vs=112233445566 ps=abcd1234ef56") != std::string::npos);
  CHECK(rdump.size() <= kPassDumpMaxLine);

  std::string cdump = formatPassDumpCompute(120, 10, 8, 1, 2, cs);
  CHECK(cdump == "PASSDUMP f=120 #10 Compute dispatches=8 merged=1 psos=2 cs=deadbeef0001");
  CHECK(cdump.size() <= kPassDumpMaxLine);
}

void
testRenderGeomStatsAndFormatting() {
  RenderGeomStats empty{};
  std::string s_empty;
  appendRenderGeomStats(s_empty, empty);
  CHECK(s_empty.empty());

  RenderGeomStats g{};
  g.recordDirectDraw(3000, 1);
  g.recordDirectDraw(1024, 64);
  g.recordDirectDraw(600, 12);
  g.recordIndirectDraw();
  g.recordIndirectDraw();
  g.recordOtherDraw();
  g.recordBarrier();
  g.recordBarrier();
  g.recordBarrier();
  CHECK(g.draws == 6);
  CHECK(g.verts == 3000ull + 65536ull + 7200ull);
  CHECK(g.inst == 77ull);
  CHECK(g.max_inst == 64u);
  CHECK(g.ind == 2u);
  CHECK(g.maxv == 65536ull);
  CHECK(g.maxv_vc == 1024ull);
  CHECK(g.maxv_ic == 64u);
  CHECK(g.bar == 3u);

  std::string formatted;
  appendRenderGeomStats(formatted, g);
  CHECK(formatted == " verts=75736 inst=77 max_inst=64 ind=2 maxv=65536(1024x64) bar=3");

  RenderGeomStats ind_only{};
  ind_only.recordIndirectDraw();
  ind_only.recordIndirectDraw();
  std::string s_ind;
  appendRenderGeomStats(s_ind, ind_only);
  CHECK(s_ind == " verts=0 ind=2");

  RenderGeomStats bar_only{};
  bar_only.recordBarrier();
  std::string s_bar;
  appendRenderGeomStats(s_bar, bar_only);
  CHECK(s_bar == " bar=1");

  PassDumpRenderInfo rinfo{};
  rinfo.frame = 120;
  rinfo.index = 42;
  rinfo.draws = g.draws;
  rinfo.width = 2560;
  rinfo.height = 1440;
  rinfo.geom = g;
  rinfo.pso_count = 3;
  std::string rdump = formatPassDumpRender(rinfo);
  CHECK(rdump.find(" verts=75736 inst=77 max_inst=64 ind=2 maxv=65536(1024x64) bar=3 psos=3") != std::string::npos);
  CHECK(rdump.size() <= kPassDumpMaxLine);

  PassTimingEncoderMeta m{};
  m.kind = PassTimingKind::Render;
  m.index = 42;
  m.sample_base = 0;
  m.sample_count = 4;
  m.ops = g.draws;
  m.width = 2560;
  m.height = 1440;
  m.samples = 1;
  m.pso_count = 3;
  m.geom = g;
  const uint64_t raw[4] = {10'000'000, 21'220'000, 21'220'000, 21'600'000};
  auto resolved = resolvePassTimingEntries(&m, 1, raw, 4, 1.0);
  CHECK(resolved.size() == 1);
  std::string top_line = formatPassTimeEntry(120, resolved[0], true);
  CHECK(
      top_line ==
      "PASSTIME top #42 Render gpu=11.60ms (v=11.22ms f=0.38ms) vt=[0.00..11.22] ft=[11.22..11.60] "
      "draws=6 dim=2560x1440 s=1 merged=0 verts=75736 inst=77 max_inst=64 ind=2 maxv=65536(1024x64) bar=3 psos=3"
  );
  CHECK(top_line.size() <= kPassDumpMaxLine);
}

void
testChunkTimelineAndOverlap() {
  std::vector<PassTimingEncoderMeta> metas;
  std::vector<uint64_t> raw;

  PassTimingEncoderMeta invalid_first{};
  invalid_first.kind = PassTimingKind::Render;
  invalid_first.index = 0;
  invalid_first.sample_base = 0;
  invalid_first.sample_count = 4;
  metas.push_back(invalid_first);
  raw.insert(raw.end(), {kCounterErrorValue, kCounterErrorValue, kCounterErrorValue, kCounterErrorValue});

  PassTimingEncoderMeta r0{};
  r0.kind = PassTimingKind::Render;
  r0.index = 1;
  r0.sample_base = 4;
  r0.sample_count = 4;
  r0.ops = 100;
  r0.width = 1920;
  r0.height = 1080;
  metas.push_back(r0);
  raw.insert(raw.end(), {5'000'000, 8'000'000, 7'000'000, 10'000'000});

  PassTimingEncoderMeta r1{};
  r1.kind = PassTimingKind::Render;
  r1.index = 2;
  r1.sample_base = 8;
  r1.sample_count = 4;
  r1.ops = 200;
  r1.width = 1920;
  r1.height = 1080;
  metas.push_back(r1);
  raw.insert(raw.end(), {7'500'000, 11'000'000, 9'000'000, 13'000'000});

  PassTimingEncoderMeta c0{};
  c0.kind = PassTimingKind::Compute;
  c0.index = 3;
  c0.sample_base = 12;
  c0.sample_count = 2;
  c0.ops = 4;
  metas.push_back(c0);
  raw.insert(raw.end(), {15'000'000, 17'000'000});

  auto resolved = resolvePassTimingEntries(metas.data(), metas.size(), raw.data(), raw.size(), 1.0);
  CHECK(resolved.size() == 4);
  CHECK(!resolved[0].valid);
  CHECK(near(resolved[1].v_start_ms, 0.0) && near(resolved[1].v_end_ms, 3.0));
  CHECK(near(resolved[1].f_start_ms, 2.0) && near(resolved[1].f_end_ms, 5.0));
  CHECK(near(resolved[1].gpu_ms, 5.0));
  CHECK(near(resolved[2].v_start_ms, 2.5) && near(resolved[2].v_end_ms, 6.0));
  CHECK(near(resolved[2].f_start_ms, 4.0) && near(resolved[2].f_end_ms, 8.0));
  CHECK(near(resolved[2].gpu_ms, 5.5));
  CHECK(resolved[3].e_valid && near(resolved[3].e_start_ms, 10.0) && near(resolved[3].e_end_ms, 12.0));
  CHECK(near(resolved[3].gpu_ms, 2.0));

  auto s = summarizePassTimingChunk(resolved);
  CHECK(s.valid_count == 3 && s.total_count == 4);
  CHECK(near(s.gpu_sum_ms, 12.5));
  CHECK(near(s.wall_ms, 12.0));
  CHECK(near(s.busy_ms, 10.0));
  CHECK(near(s.v_sum_ms, 6.5));
  CHECK(near(s.f_sum_ms, 7.0));
  CHECK(near(s.vf_ovlp_ms, 4.0));

  PassTimingEncoderMeta all_bad_meta = invalid_first;
  const uint64_t all_bad_raw[4] = {0, 0, kCounterErrorValue, kCounterErrorValue};
  auto bad_res = resolvePassTimingEntries(&all_bad_meta, 1, all_bad_raw, 4, 1.0);
  auto bad_sum = summarizePassTimingChunk(bad_res);
  CHECK(bad_sum.valid_count == 0 && bad_sum.total_count == 1);
  CHECK(near(bad_sum.wall_ms, 0.0) && near(bad_sum.busy_ms, 0.0) && near(bad_sum.vf_ovlp_ms, 0.0));
}

} // namespace

int
main(int argc, char **argv) {
  const std::string mode = argc > 1 ? argv[1] : "default";
  if (mode == "on") {
    CHECK(passTimingEnabled() == true);
  } else {
    CHECK(passTimingEnabled() == false);
  }

  testShaderHashesAndTrackers();
  testCalibration();
  testTimingDeltas();
  testResolveTopAndFormatting();
  testRenderGeomStatsAndFormatting();
  testChunkTimelineAndOverlap();

  if (failures) {
    std::printf("rp_timing_test (%s): %d failure(s)\n", mode.c_str(), failures);
    return 1;
  }
  std::printf("rp_timing_test (%s): ok\n", mode.c_str());
  return 0;
}
