#include "dxmt_gw2_cmds.hpp"
#include "dxmt_gw2_stats.hpp"
#include <array>
#include <atomic>
#include <format>
#include <string>

namespace dxmt::gw2 {

const char *const kCommitWhyNames[kCommitWhyCount] = {
    "none",     "other", "flush",   "getdata", "map",   "occlusion",  "timestamp", "event",    "staging", "readback",
    "cmdlist",  "present", "fence", "keyedmutex", "idle",
};
const char *const kPassCloseNames[kPassCloseCount] = {
    "other", "render", "compute", "blit",  "targets", "clear",   "resolve",
    "query", "flush",  "present", "state", "upscale", "copy",
};
const char *const kGetDataNames[kGetDataKindCount] = {"event", "occlusion", "timestamp", "disjoint"};
const char *const kEncNames[kEncCount] = {
    "render", "compute", "blit", "clear", "resolve", "present", "upscale", "event", "timestamp",
};
const char *const kRefuseNames[kRefuseCount] = {
    "none", "target", "argbuf", "load", "store", "vfence", "dep", "sync",
};

namespace {

using counter = std::atomic<uint64_t>;

counter g_commit[kCommitWhyCount];
counter g_pass_close[kPassCloseCount];
counter g_getflush[kGetDataKindCount], g_getskip[kGetDataKindCount]; // gw2 (#158)

counter g_draws, g_dispatches, g_tile, g_pso, g_use_resource, g_blit_cmds;
counter g_enc[kEncCount];
counter g_refuse[kRefuseCount];
counter g_load[kAspectCount], g_store[kAspectCount];
counter g_no_stencil_builds, g_no_stencil_passes, g_no_stencil_fallback;
counter g_elided_depth, g_elided_stencil, g_elided_passes, g_no_ds_builds;
counter g_dead_store_color, g_unused_depth, g_unused_stencil; // gw2 (#389)
counter g_depth_passes, g_stencil_passes;                     // gw2 (#389)
counter g_chunks, g_chunk_encoders;
counter g_d24_bias, g_d24_slope; // gw2 (#266): from the immediate context (FrontCounters)
std::atomic<uint32_t> g_chunk_encoders_max{0};

inline void
add(counter &total, uint64_t value) {
  if (value)
    total.fetch_add(value, std::memory_order_relaxed);
}

inline uint64_t
take(counter &total) {
  return total.exchange(0, std::memory_order_relaxed);
}

// Drains every entry once: the fields formatted from the snapshot agree with each other.
template <std::size_t N>
std::array<uint64_t, N>
takeAll(counter (&totals)[N]) {
  std::array<uint64_t, N> out;
  for (unsigned i = 0; i < N; i++)
    out[i] = take(totals[i]);
  return out;
}

// "a:1.0,b:2.5": per frame, entries that are zero left out unless always_shown says otherwise.
template <std::size_t N>
std::string
perFrameList(const std::array<uint64_t, N> &values, const char *const (&names)[N], double frames, unsigned first,
             int always_shown) {
  std::string out;
  for (unsigned i = first; i < N; i++) {
    uint64_t v = values[i];
    if (!v && (int)i != always_shown)
      continue;
    if (!out.empty())
      out += ',';
    out += std::format("{}:{:.1f}", names[i], v / frames);
  }
  return out.empty() ? "none" : out;
}

std::string
cmdsSection(double, uint32_t frames) {
  if (!frames)
    return {};
  double f = frames;
  // cb and cbwhy come from one drain, so a chunk published meanwhile counts in the next window
  auto commit = takeAll(g_commit);
  uint64_t commits = 0;
  for (uint64_t v : commit)
    commits += v;
  std::string out = std::format("cb={:.1f}", commits / f);
  out += " cbwhy=" + perFrameList(commit, kCommitWhyNames, f, (unsigned)CommitWhy::Other, (int)CommitWhy::Other);
  out += " close=" + perFrameList(takeAll(g_pass_close), kPassCloseNames, f, 0, -1);
  out += " getflush=" + perFrameList(takeAll(g_getflush), kGetDataNames, f, 0, -1);
  out += " getskip=" + perFrameList(takeAll(g_getskip), kGetDataNames, f, 0, -1);
  return out;
}

std::string
encodeSection(double, uint32_t frames) {
  if (!frames)
    return {};
  double f = frames;
  std::string out = std::format(
      "draws={:.1f} dispatches={:.1f} tile={:.1f} pso={:.1f} useres={:.1f} blitcmds={:.1f}", take(g_draws) / f,
      take(g_dispatches) / f, take(g_tile) / f, take(g_pso) / f, take(g_use_resource) / f, take(g_blit_cmds) / f
  );
  out += " enc=" + perFrameList(takeAll(g_enc), kEncNames, f, 0, -1);
  uint64_t chunks = take(g_chunks);
  uint64_t chunk_encoders = take(g_chunk_encoders);
  uint32_t chunk_max = g_chunk_encoders_max.exchange(0, std::memory_order_relaxed);
  out += std::format(" perchunk={:.1f}/{}", chunks ? double(chunk_encoders) / chunks : 0.0, chunk_max);
  auto bytes = [&](counter (&totals)[kAspectCount]) {
    uint64_t c = take(totals[0]), d = take(totals[1]), s = take(totals[2]);
    return std::format("color:{:.1f},depth:{:.1f},stencil:{:.1f}", c / 1e6 / f, d / 1e6 / f, s / 1e6 / f);
  };
  out += " loadMB=" + bytes(g_load);
  out += " storeMB=" + bytes(g_store);
  out += " refuse=";
  for (unsigned i = (unsigned)Refuse::Target; i < kRefuseCount; i++)
    out += std::format("{}{}:{:.1f}", i == (unsigned)Refuse::Target ? "" : ",", kRefuseNames[i], take(g_refuse[i]) / f);
  out += std::format(" d24bias={:.1f} d24slope={:.1f}", take(g_d24_bias) / f, take(g_d24_slope) / f);
  out += std::format(
      " deadstoreMB=color:{:.1f} unusedMB=depth:{:.1f},stencil:{:.1f} passes=depth:{:.1f},stencil:{:.1f}",
      take(g_dead_store_color) / 1e6 / f, take(g_unused_depth) / 1e6 / f, take(g_unused_stencil) / 1e6 / f,
      take(g_depth_passes) / f, take(g_stencil_passes) / f
  );
  out += std::format(" elidedMB=depth:{:.1f},stencil:{:.1f} elided_passes={:.1f} no_ds_builds={:.1f}",
                     take(g_elided_depth) / 1e6 / f, take(g_elided_stencil) / 1e6 / f,
                     take(g_elided_passes) / f, take(g_no_ds_builds) / f);
  out += std::format(" no_stencil_passes={:.1f} no_stencil_builds={:.1f} no_stencil_fallback={:.1f}",
                     take(g_no_stencil_passes) / f, take(g_no_stencil_builds) / f, take(g_no_stencil_fallback) / f);
  return out;
}

SectionRegistrar s_cmds("CMDS", &cmdsSection);
SectionRegistrar s_encode("ENCODE", &encodeSection);

} // namespace

std::string
rasterLine(int32_t depth_bias, float slope_scaled_depth_bias, float depth_bias_clamp, uint32_t fill, uint32_t cull) {
  if (depthBiasOf(depth_bias, slope_scaled_depth_bias) == DepthBias::None)
    return {};
  const char *fill_name = fill == 2 ? "wireframe" : fill == 3 ? "solid" : "invalid";
  const char *cull_name = cull == 1 ? "none" : cull == 2 ? "front" : cull == 3 ? "back" : "invalid";
  return std::format(
      "RASTER bias={} slope={} clamp={} fill={} cull={}", depth_bias, slope_scaled_depth_bias, depth_bias_clamp,
      fill_name, cull_name
  );
}

void
getDataPoll(GetDataKind kind, bool flushed) {
  (flushed ? g_getflush : g_getskip)[(unsigned)kind].fetch_add(1, std::memory_order_relaxed);
}

void
FrontCounters::publish() {
  if (!on)
    return; // nothing was counted
  for (unsigned i = 0; i < kCommitWhyCount; i++)
    add(g_commit[i], commit[i]);
  for (unsigned i = 0; i < kPassCloseCount; i++)
    add(g_pass_close[i], pass_close[i]);
  add(g_d24_bias, d24_bias);
  add(g_d24_slope, d24_slope);
  *this = {};
}

void
EncodeCounters::publishChunk() {
  if (!on)
    return; // nothing was counted
  add(g_draws, draws);
  add(g_dispatches, dispatches);
  add(g_tile, tile);
  add(g_pso, pso);
  add(g_use_resource, use_resource);
  add(g_blit_cmds, blit_cmds);
  for (unsigned i = 0; i < kEncCount; i++)
    add(g_enc[i], encoders[i]);
  for (unsigned i = 0; i < kRefuseCount; i++)
    add(g_refuse[i], refuse[i]);
  for (unsigned i = 0; i < kAspectCount; i++) {
    add(g_load[i], load_bytes[i]);
    add(g_store[i], store_bytes[i]);
  }
  add(g_dead_store_color, dead_store_color_bytes);
  add(g_elided_depth, elided_bytes[(unsigned)Aspect::Depth]);
  add(g_elided_stencil, elided_bytes[(unsigned)Aspect::Stencil]);
  add(g_elided_passes, elided_passes);
  add(g_no_stencil_passes, no_stencil_passes);
  add(g_no_stencil_fallback, no_stencil_fallback);
  add(g_unused_depth, unused_depth_bytes);
  add(g_unused_stencil, unused_stencil_bytes);
  add(g_depth_passes, depth_passes);
  add(g_stencil_passes, stencil_passes);
  g_chunks.fetch_add(1, std::memory_order_relaxed);
  add(g_chunk_encoders, chunk_encoders);
  // one producer (the encode thread); the drain resets it to 0
  uint32_t seen = g_chunk_encoders_max.load(std::memory_order_relaxed);
  while (chunk_encoders > seen &&
         !g_chunk_encoders_max.compare_exchange_weak(seen, chunk_encoders, std::memory_order_relaxed)) {
  }
  *this = {};
}

void
noStencilPipelineBuilt() {
  if (statsEnabled())
    g_no_stencil_builds.fetch_add(1, std::memory_order_relaxed);
}

void
noDsPipelineBuilt() {
  if (statsEnabled())
    g_no_ds_builds.fetch_add(1, std::memory_order_relaxed);
}

} // namespace dxmt::gw2
