#include "dxmt_gw2_map.hpp"
#include "dxmt_gw2_readback.hpp"
#include "dxmt_gw2_stats.hpp"
#include "dxmt_gw2_switches.hpp"
#include "util_env.hpp"
#include <algorithm>
#include <atomic>
#include <format>
#include <string>
#include <type_traits>

namespace dxmt::gw2 {

const char *const kMapKindNames[kMapKindCount] = {
    "other", "cb", "vb", "ib", "buf", "dcb", "dvb", "dib", "dbuf", "tex", "lintex", "staging",
};
const char *const kMapOpNames[kMapOpCount] = {
    "read", "write", "readwrite", "discard", "nooverwrite", "invalid", "unmap", "copy",
};

bool
mapFast() {
  static const bool on = env::getEnvVar("DXMT_MAP_FAST") != "0";
  return on;
}

MapKind
bufferMapKind(uint32_t usage, uint32_t bind_flags) {
  // D3D11_BIND_VERTEX_BUFFER = 1, INDEX_BUFFER = 2, CONSTANT_BUFFER = 4; D3D11_USAGE_DYNAMIC = 2
  unsigned base = usage == 2 ? (unsigned)MapKind::Cb : (unsigned)MapKind::DefCb;
  if (bind_flags & 4)
    return MapKind(base);
  if (bind_flags & 1)
    return MapKind(base + 1);
  if (bind_flags & 2)
    return MapKind(base + 2);
  return MapKind(base + 3);
}

ReadbackLog readbacks;

std::string
ReadbackLog::drain(int64_t now) {
  if (state_.load(std::memory_order_acquire) != Ready || now < next_)
    return {};
  const auto &e = event_;
  const auto &src = e.copy.source;
  constexpr const char *kinds[] = {"unknown", "buf", "tex1d", "tex2d", "tex3d"};
  auto kind = src.kind < std::size(kinds) ? kinds[src.kind] : kinds[0];
  auto line = std::format(
      "frame={} kind={} format={} size={}x{}x{} bytes={} seq={} map={} flags={} coherent={} required={} "
      "flush={} wait.ms={:.3f} age.frames={} age.ms={:.3f}",
      e.frame, kind, src.format, src.width, src.height, src.depth, src.bytes, e.copy.seq,
      kMapOpNames[unsigned(mapOp(e.type))], e.flags, e.coherent, e.required, e.flushed ? "map" : "none",
      e.wait_ns / 1e6, e.frame - e.copy.frame, std::max<int64_t>(0, e.map_ns - e.copy.time) / 1e6
  );
  next_ = now + 2'000'000'000;
  state_.store(++emitted_ == 128 ? Done : Empty, std::memory_order_release);
  return line;
}

namespace {

std::string
readbackSection(double, uint32_t) {
  return statsEnabled() ? readbacks.drain(nowNs()) : std::string{};
}

SectionRegistrar s_readback("READBACK", &readbackSection);

using counter = std::atomic<uint64_t>;

counter g_calls[kMapKindCount][kMapOpCount];
std::atomic<int64_t> g_ns[kMapKindCount][kMapOpCount]; // gw2 (#150): signed, as ApiTotals::ns
counter g_renames, g_created, g_grown, g_dropped;
counter g_seq; // gw2 (#251): the immediate context's current sequence id at its last chunk

template <typename T>
inline void
add(std::atomic<T> &total, std::type_identity_t<T> value) {
  if (value)
    total.fetch_add(value, std::memory_order_relaxed);
}

template <typename T>
inline T
take(std::atomic<T> &total) {
  return total.exchange(0, std::memory_order_relaxed);
}

std::string
mapSection(double, uint32_t frames) {
  if (!frames)
    return {};
  double f = frames;
  uint64_t calls[kMapKindCount][kMapOpCount], total_calls = 0;
  int64_t ns[kMapKindCount][kMapOpCount], total_ns = 0;
  for (unsigned k = 0; k < kMapKindCount; k++) {
    for (unsigned o = 0; o < kMapOpCount; o++) {
      calls[k][o] = take(g_calls[k][o]);
      ns[k][o] = take(g_ns[k][o]);
      // gw2 (#390): copy is part of an UpdateSubresource already counted as op + unmap
      if (o != (unsigned)MapOp::Copy)
        total_calls += calls[k][o];
      total_ns += ns[k][o];
    }
  }
  std::string out = std::format(
      "fast={} calls={:.1f} ms={:.2f} renames={:.1f} created={:.1f} grown={} dropped={}", int(mapFast()),
      total_calls / f, total_ns / 1e6 / f, take(g_renames) / f, take(g_created) / f, take(g_grown), take(g_dropped)
  );
  // gw2 (#251): what the rename queues held at the last walk, and how old their oldest page was
  RenameQueues queued = renameQueues();
  out += std::format(" queued={} queued.mb={:.1f} queued.age={}", queued.pages, queued.bytes / 1e6, queued.age);
  // gw2 (#265): what DXMT_RENAME_TRIM's sweeps released in the window; switched off, the line is as before
  if (renameTrimAge())
    out += std::format(" swept={} swept.mb={:.1f}", queued.swept, queued.swept_bytes / 1e6);
  // per frame: calls/ms of every bucket that had a call, in kind then op order
  for (unsigned k = 0; k < kMapKindCount; k++) {
    for (unsigned o = 0; o < kMapOpCount; o++) {
      if (!calls[k][o])
        continue;
      out += std::format(
          " {}.{}={:.1f}/{:.3f}", kMapKindNames[k], kMapOpNames[o], calls[k][o] / f, ns[k][o] / 1e6 / f
      );
    }
  }
  return out;
}

SectionRegistrar s_map("MAP", &mapSection);

} // namespace

uint64_t
mapSeqId() {
  return g_seq.load(std::memory_order_relaxed);
}

void
MapCounters::publish(uint64_t current_seq_id) {
  g_seq.store(current_seq_id, std::memory_order_relaxed); // gw2 (#251)
  if (!dirty)
    return; // nothing was counted (or DXMT_STATS=0)
  for (unsigned k = 0; k < kMapKindCount; k++) {
    for (unsigned o = 0; o < kMapOpCount; o++) {
      add(g_calls[k][o], calls[k][o]);
      add(g_ns[k][o], ns[k][o]);
    }
  }
  add(g_renames, renames);
  add(g_created, created);
  add(g_grown, grown);
  add(g_dropped, dropped);
  *this = {};
}

} // namespace dxmt::gw2
