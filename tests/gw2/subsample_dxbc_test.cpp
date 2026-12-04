// gw2-test: pure
// gw2-build: clang++ -std=c++20 -DGW2_TEST_REAL_ENV -Itests/gw2/shim -Isrc/dxmt tests/gw2/subsample_dxbc_test.cpp src/dxmt/dxmt_gw2_subsample.cpp src/dxmt/dxmt_gw2_stats.cpp src/dxmt/dxmt_gw2_switches.cpp -o $OUT
//
// gw2 (#56): host-side test of the Subsample detector's DXBC scan (gw2::scanDxbc). Not part of the
// DLL build; run it on the Mac:
//
//   clang++ -std=c++20 -DGW2_TEST_REAL_ENV -Itests/gw2/shim -Isrc/dxmt tests/gw2/subsample_dxbc_test.cpp \
//     src/dxmt/dxmt_gw2_subsample.cpp src/dxmt/dxmt_gw2_stats.cpp src/dxmt/dxmt_gw2_switches.cpp -o /tmp/subsample_dxbc_test \
//     && /tmp/subsample_dxbc_test [<dir of .dxbc files>]
//
// 1. Hand-built containers: a copy shader (one sample), a texel-load shader (ld), a customdata block
//    (its length in the next dword), an SHDR chunk among other chunks, and broken input (no magic,
//    truncated, a zero-length instruction) that must come back unparsed without reading past the end.
// 2. With a directory (GW2's shaders extracted from Gw2-64.exe, named by DXMT's SHA-1): every file
//    must parse; the pixel shaders are summarised, and the small sample-only ones (the kind of shader
//    a Subsample stretch would be) are listed.

#include "dxmt_gw2_subsample.hpp"
#include <array>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <new>
#include <string>
#include <vector>

using namespace dxmt::gw2;

static std::atomic<bool> g_count_allocs{false};
static std::atomic<uint64_t> g_alloc_count{0};

[[gnu::noinline]] void *
operator new(size_t n) {
  if (g_count_allocs.load(std::memory_order_relaxed))
    g_alloc_count.fetch_add(1, std::memory_order_relaxed);
  void *p = std::malloc(n ? n : 1);
  if (!p)
    throw std::bad_alloc();
  return p;
}

[[gnu::noinline]] void *
operator new[](size_t n) {
  return ::operator new(n);
}

[[gnu::noinline]] void
operator delete(void *p) noexcept {
  std::free(p);
}

[[gnu::noinline]] void
operator delete(void *p, size_t) noexcept {
  ::operator delete(p);
}

[[gnu::noinline]] void
operator delete[](void *p) noexcept {
  ::operator delete(p);
}

[[gnu::noinline]] void
operator delete[](void *p, size_t) noexcept {
  ::operator delete(p);
}

static int failures = 0;
#define CHECK(cond)                                                                                \
  do {                                                                                             \
    if (!(cond)) {                                                                                 \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                  \
      failures++;                                                                                  \
    }                                                                                              \
  } while (0)

static void
put32(std::vector<uint8_t> &v, uint32_t x) {
  for (int i = 0; i < 4; i++)
    v.push_back(uint8_t(x >> (8 * i)));
}

static uint32_t
tok(uint32_t opcode, uint32_t len) {
  return opcode | (len << 24);
}

// a container of chunks: {fourcc, dwords}
static std::vector<uint8_t>
container(const std::vector<std::pair<const char *, std::vector<uint32_t>>> &chunks) {
  std::vector<uint8_t> v = {'D', 'X', 'B', 'C'};
  v.resize(20, 0); // checksum
  put32(v, 1);     // version
  size_t size_at = v.size();
  put32(v, 0);     // total size, below
  put32(v, uint32_t(chunks.size()));
  size_t offsets_at = v.size();
  for (size_t i = 0; i < chunks.size(); i++)
    put32(v, 0);
  for (size_t i = 0; i < chunks.size(); i++) {
    uint32_t off = uint32_t(v.size());
    std::memcpy(&v[offsets_at + i * 4], &off, 4);
    v.insert(v.end(), chunks[i].first, chunks[i].first + 4);
    put32(v, uint32_t(chunks[i].second.size() * 4));
    for (auto d : chunks[i].second)
      put32(v, d);
  }
  uint32_t total = uint32_t(v.size());
  std::memcpy(&v[size_at], &total, 4);
  return v;
}

// a program: version token (ps_5_0), length, then the instructions
static std::vector<uint32_t>
program(std::vector<uint32_t> body) {
  std::vector<uint32_t> p = {0x00000050u, uint32_t(body.size() + 2)};
  p.insert(p.end(), body.begin(), body.end());
  return p;
}

static std::vector<uint32_t>
filler(uint32_t opcode, uint32_t len) {
  std::vector<uint32_t> v = {tok(opcode, len)};
  v.resize(len, 0x00100000u); // operand tokens (contents don't matter to the scan)
  return v;
}

static std::vector<uint32_t>
cat(std::initializer_list<std::vector<uint32_t>> parts) {
  std::vector<uint32_t> v;
  for (auto &p : parts)
    v.insert(v.end(), p.begin(), p.end());
  return v;
}

static void
synthetic() {
  // dcl_globalFlags, dcl_sampler, dcl_resource_texture2d, dcl_input_ps, dcl_output, sample, ret
  auto copy = program(cat({filler(106, 1), filler(90, 3), filler(88, 4), filler(98, 3), filler(101, 3),
                           filler(69, 9), filler(62, 1)}));
  auto c = scanDxbc(container({{"RDEF", {1, 2, 3}}, {"ISGN", {4}}, {"SHEX", copy}}).data(),
                    container({{"RDEF", {1, 2, 3}}, {"ISGN", {4}}, {"SHEX", copy}}).size());
  CHECK(c.parsed && c.sample == 1 && c.load == 0 && c.resinfo == 0 && c.total == 7);

  auto load = program(cat({filler(88, 4), filler(45, 8), filler(61, 6), filler(46, 9), filler(62, 1)}));
  auto blob = container({{"SHDR", load}});
  c = scanDxbc(blob.data(), blob.size());
  CHECK(c.parsed && c.sample == 0 && c.load == 2 && c.resinfo == 1 && c.total == 5);

  // customdata (opcode 53): its length is the next dword (here 5: token, length, 3 data dwords)
  auto custom = program(cat({{tok(53, 0), 5, 0xdeadbeef, 0x2d00002d, 0x45000045}, filler(72, 10),
                             filler(109, 8), filler(62, 1)}));
  blob = container({{"SHEX", custom}});
  c = scanDxbc(blob.data(), blob.size());
  CHECK(c.parsed && c.sample == 2 && c.load == 0 && c.total == 4);

  // broken input
  c = scanDxbc(nullptr, 0);
  CHECK(!c.parsed);
  std::vector<uint8_t> junk(64, 0x41);
  c = scanDxbc(junk.data(), junk.size());
  CHECK(!c.parsed);
  blob = container({{"SHEX", copy}});
  c = scanDxbc(blob.data(), blob.size() - 12); // the chunk runs past the end
  CHECK(!c.parsed);
  auto zero = program({tok(54, 0), 0, 0});
  blob = container({{"SHEX", zero}});
  c = scanDxbc(blob.data(), blob.size());
  CHECK(!c.parsed);
  blob = container({{"RDEF", {1}}});
  c = scanDxbc(blob.data(), blob.size()); // no program chunk
  CHECK(!c.parsed);
}

static void
srvBitmaskScan() {
  // Empty mask: zero visits, no candidate.
  unsigned visits = 0;
  auto empty = scanSubsampleSrvs(0, 0, 3840, 2160, [&](unsigned, uint32_t &, uint32_t &) {
    visits++;
    return false;
  });
  CHECK(visits == 0 && !empty.hasCandidate() && empty.smaller == 0 && empty.fullsize == 0);

  // Sparse mask across both 64-bit words: visits only set bits in strictly ascending order.
  const uint64_t lo = (uint64_t(1) << 0) | (uint64_t(1) << 7) | (uint64_t(1) << 63);
  const uint64_t hi = (uint64_t(1) << 0) | (uint64_t(1) << 36) | (uint64_t(1) << 63); // slots 64, 100, 127
  std::vector<unsigned> seen;
  forEachSrvSlot(lo, hi, [&](unsigned slot) { seen.push_back(slot); });
  CHECK(seen.size() == 6);
  CHECK(seen[0] == 0 && seen[1] == 7 && seen[2] == 63 && seen[3] == 64 && seen[4] == 100 && seen[5] == 127);

  // Classification against a brute-force 0..127 reference.
  struct FakeSrv {
    bool is_2d = false;
    uint32_t w = 0, h = 0;
  };
  std::array<FakeSrv, 128> slots{};
  slots[0] = {false, 512, 512};     // non-2D texture (ignored)
  slots[7] = {true, 3200, 1800};    // between 0.8x and 1.0x of 3840x2160: neither fullsize nor smaller
  slots[12] = {true, 1920, 1080};   // smaller, but NOT in shader mask (must not be visited)
  slots[63] = {true, 3840, 2160};   // fullsize
  slots[64] = {true, 1920, 1080};   // first smaller (2x)
  slots[100] = {true, 960, 540};    // second smaller (4x)
  slots[127] = {true, 3840, 2160};  // second fullsize

  visits = 0;
  auto res = scanSubsampleSrvs(lo, hi, 3840, 2160, [&](unsigned slot, uint32_t &w, uint32_t &h) {
    visits++;
    if (!slots[slot].is_2d)
      return false;
    w = slots[slot].w;
    h = slots[slot].h;
    return true;
  });
  CHECK(visits == 6);
  CHECK(res.hasCandidate());
  CHECK(res.first_small_slot == 64 && res.first_small_w == 1920 && res.first_small_h == 1080);
  CHECK(res.smaller == 2 && res.fullsize == 2);

  // Exact 1.25x boundary (4/5 = 0.8): 800x600 vs 1000x750 is smaller; 801x600 is not.
  auto boundary_ok = scanSubsampleSrvs(1ull << 3, 0, 1000, 750, [&](unsigned slot, uint32_t &w, uint32_t &h) {
    CHECK(slot == 3);
    w = 800;
    h = 600;
    return true;
  });
  CHECK(boundary_ok.hasCandidate() && boundary_ok.first_small_slot == 3 && boundary_ok.smaller == 1);

  auto boundary_miss = scanSubsampleSrvs(1ull << 3, 0, 1000, 750, [&](unsigned, uint32_t &w, uint32_t &h) {
    w = 801;
    h = 600;
    return true;
  });
  CHECK(!boundary_miss.hasCandidate() && boundary_miss.smaller == 0 && boundary_miss.fullsize == 0);

  // Parity against brute-force 0..127 scan across varied lo/hi masks and bound masks.
  uint64_t rng = 0x3860001ull;
  auto next_u64 = [&] {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
  };
  for (int round = 0; round < 64; round++) {
    uint64_t shader_lo = next_u64() & next_u64(); // sparse
    uint64_t shader_hi = next_u64() & next_u64();
    uint64_t bound_lo = next_u64();
    uint64_t bound_hi = next_u64();
    std::array<FakeSrv, 128> rand_slots{};
    for (unsigned s = 0; s < 128; s++) {
      uint64_t r = next_u64() % 5;
      if (r == 0)
        rand_slots[s] = {false, 512, 512};
      else if (r == 1)
        rand_slots[s] = {true, 3840, 2160};
      else if (r == 2)
        rand_slots[s] = {true, 1920, 1080};
      else if (r == 3)
        rand_slots[s] = {true, 3500, 2000};
      else
        rand_slots[s] = {true, 960, 540};
    }

    // Brute-force reference
    int ref_small = -1;
    uint32_t ref_w = 0, ref_h = 0, ref_smaller = 0, ref_full = 0;
    for (unsigned s = 0; s < 128; s++) {
      uint64_t sm = s < 64 ? shader_lo : shader_hi;
      uint64_t bm = s < 64 ? bound_lo : bound_hi;
      if (!((sm & bm) & (uint64_t(1) << (s & 63))))
        continue;
      if (!rand_slots[s].is_2d)
        continue;
      uint32_t w = rand_slots[s].w, h = rand_slots[s].h;
      if (w >= 3840 && h >= 2160)
        ref_full++;
      else if (uint64_t(w) * 5 <= uint64_t(3840) * 4 && uint64_t(h) * 5 <= uint64_t(2160) * 4) {
        ref_smaller++;
        if (ref_small < 0) {
          ref_small = int(s);
          ref_w = w;
          ref_h = h;
        }
      }
    }

    unsigned fast_visits = 0;
    auto got = scanSubsampleSrvs(
        shader_lo & bound_lo, shader_hi & bound_hi, 3840, 2160,
        [&](unsigned s, uint32_t &w, uint32_t &h) {
          fast_visits++;
          if (!rand_slots[s].is_2d)
            return false;
          w = rand_slots[s].w;
          h = rand_slots[s].h;
          return true;
        }
    );
    unsigned expected_visits =
        unsigned(std::popcount(shader_lo & bound_lo) + std::popcount(shader_hi & bound_hi));
    CHECK(fast_visits == expected_visits);
    CHECK(got.first_small_slot == ref_small);
    CHECK(got.first_small_w == ref_w && got.first_small_h == ref_h);
    CHECK(got.smaller == ref_smaller && got.fullsize == ref_full);
  }
}

static void
shaderVerdictAndCache() {
  // Build one eligible sample-only pixel shader and one disqualified ld pixel shader.
  auto copy = program(cat({filler(106, 1), filler(90, 3), filler(88, 4), filler(69, 9), filler(62, 1)}));
  auto copy_blob = container({{"SHEX", copy}});
  auto load = program(cat({filler(88, 4), filler(45, 8), filler(62, 1)}));
  auto load_blob = container({{"SHDR", load}});

  const uint8_t sha_ok[20] = {0xab, 0xcd, 0xef, 0x01, 0x23, 0x45, 0x67, 0x89, 0x10, 0x20,
                              0x30, 0x40, 0x50, 0x60, 0x70, 0x80, 0x90, 0xa0, 0xb0, 0xc0};
  const uint8_t sha_ld[20] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa,
                              0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x00, 0x12, 0x34, 0x56, 0x78};
  const uint8_t sha_unknown[20] = {0xff, 0xee, 0xdd, 0xcc, 0xbb, 0xaa, 0x99, 0x88, 0x77, 0x66,
                                   0x55, 0x44, 0x33, 0x22, 0x11, 0x00, 0xde, 0xad, 0xbe, 0xef};

  char hex[41];
  formatSha1Hex(sha_ok, hex);
  CHECK(std::strcmp(hex, "abcdef0123456789102030405060708090a0b0c0") == 0);
  CHECK(subsamplePinMatches(sha_ok, ""));
  CHECK(subsamplePinMatches(sha_ok, "abcde"));
  CHECK(subsamplePinMatches(sha_ok, "ABCDE"));
  CHECK(!subsamplePinMatches(sha_ok, "abcdf"));
  CHECK(!subsamplePinMatches(sha_ok, "abcdef0123456789102030405060708090a0b0c00")); // 41 chars

  notePixelShader(sha_ok, copy_blob.data(), copy_blob.size());
  notePixelShader(sha_ld, load_blob.data(), load_blob.size());

  // Eligible shader: never fast-rejected in On or Log.
  auto info_ok = subsampleShaderInfo(sha_ok, "");
  CHECK(info_ok.eligible() && info_ok.verdict == SubsampleShaderVerdict::Eligible);
  CHECK(subsampleShaderRejectReason(info_ok.verdict) == nullptr);
  CHECK(!subsampleCanFastRejectShader(SubsampleMode::On, info_ok.verdict));
  CHECK(!subsampleCanFastRejectShader(SubsampleMode::Log, info_ok.verdict));

  // Shader with ld: fast-rejected in On mode, NOT fast-rejected in Log capture mode.
  auto info_ld = subsampleShaderInfo(sha_ld, "");
  CHECK(!info_ld.eligible() && info_ld.verdict == SubsampleShaderVerdict::RejectedLoad);
  CHECK(std::strcmp(subsampleShaderRejectReason(info_ld.verdict), "ps_load") == 0);
  CHECK(subsampleCanFastRejectShader(SubsampleMode::On, info_ld.verdict));
  CHECK(!subsampleCanFastRejectShader(SubsampleMode::Log, info_ld.verdict));

  // Unknown/unparsed shader: fast-rejected in On mode, NOT in Log mode.
  auto info_unk = subsampleShaderInfo(sha_unknown, "");
  CHECK(!info_unk.eligible() && info_unk.verdict == SubsampleShaderVerdict::RejectedUnparsed);
  CHECK(std::strcmp(subsampleShaderRejectReason(info_unk.verdict), "ps_unparsed") == 0);
  CHECK(subsampleCanFastRejectShader(SubsampleMode::On, info_unk.verdict));
  CHECK(!subsampleCanFastRejectShader(SubsampleMode::Log, info_unk.verdict));

  // Pin mismatch takes precedence over ps_unparsed and ps_load.
  auto info_pin = subsampleShaderInfo(sha_ld, "abcd");
  CHECK(info_pin.verdict == SubsampleShaderVerdict::RejectedPin);
  CHECK(std::strcmp(subsampleShaderRejectReason(info_pin.verdict), "pin") == 0);
  CHECK(subsampleCanFastRejectShader(SubsampleMode::On, info_pin.verdict));
  CHECK(!subsampleCanFastRejectShader(SubsampleMode::Log, info_pin.verdict));
  auto info_pin_ok = subsampleShaderInfo(sha_ok, "abcd");
  CHECK(info_pin_ok.eligible());

  // Per-context cache: avoids re-querying on hits, handles alternating shaders without thrashing.
  SubsampleShaderCache cache;
  int dummy_a = 0, dummy_b = 0;
  unsigned lookups = 0;
  auto fetch_ok = [&] {
    lookups++;
    return subsampleShaderInfo(sha_ok, "");
  };
  auto fetch_ld = [&] {
    lookups++;
    return subsampleShaderInfo(sha_ld, "");
  };
  CHECK(cache.get(&dummy_a, fetch_ok).eligible());
  CHECK(!cache.get(&dummy_b, fetch_ld).eligible());
  CHECK(lookups == 2);
  for (int i = 0; i < 16; i++) {
    CHECK(cache.get(&dummy_a, fetch_ok).eligible());
    CHECK(!cache.get(&dummy_b, fetch_ld).eligible());
  }
  CHECK(lookups == 2);
  cache.clear();
  CHECK(cache.get(&dummy_a, fetch_ok).eligible());
  CHECK(lookups == 3);

  // Sighting cap (64 distinct shapes): first 64 distinct keys allocate nothing inside subsampleFirstSighting.
  g_alloc_count.store(0, std::memory_order_relaxed);
  g_count_allocs.store(true, std::memory_order_relaxed);
  for (uint64_t k = 1; k <= 64; k++)
    CHECK(subsampleFirstSighting(k));
  // Duplicate keys before a 65th distinct key still return false without allocating.
  CHECK(!subsampleFirstSighting(1));
  CHECK(!subsampleFirstSighting(64));
  g_count_allocs.store(false, std::memory_order_relaxed);
  CHECK(g_alloc_count.load(std::memory_order_relaxed) == 0);
  // 65th distinct key trips the one-time cap log.
  CHECK(!subsampleFirstSighting(65));
  CHECK(!subsampleFirstSighting(66));

  // Eagerly resolve DXMT_SUBSAMPLE_METALFX and DXMT_SUBSAMPLE_METALFX_PS (>24 chars to exceed SSO)
  // before any draw (as context creation does), then confirm cold 1-arg lookups allocate nothing.
  setenv("DXMT_SUBSAMPLE_METALFX", "1", 1);
  setenv("DXMT_SUBSAMPLE_METALFX_PS", "abcdef01234567891020304050", 1);
  CHECK(subsampleMode() == SubsampleMode::On);

  // Confirm our operator new hook observes container heap allocations even under -O2.
  g_alloc_count.store(0, std::memory_order_relaxed);
  g_count_allocs.store(true, std::memory_order_relaxed);
  {
    std::vector<uint8_t> probe(64, 1);
    volatile uint8_t *vp = probe.data();
    CHECK(*vp == 1);
  }
  g_count_allocs.store(false, std::memory_order_relaxed);
  CHECK(g_alloc_count.load(std::memory_order_relaxed) >= 1);

  // Measure heap allocations across both cold 1-arg shader lookups (pin-mismatched and eligible)
  // and the steady-state Native Render Sampling hot path (cached verdicts, fast-reject, bitmask
  // SRV scan, and already-seen / post-cap sighting checks).
  cache.clear();
  g_alloc_count.store(0, std::memory_order_relaxed);
  g_count_allocs.store(true, std::memory_order_relaxed);
  {
    // Cold first lookup with 1-arg subsampleShaderInfo (uses eagerly initialized DXMT_SUBSAMPLE_METALFX_PS).
    const auto &cold_pin = cache.get(&dummy_b, [&] { return subsampleShaderInfo(sha_ld); });
    CHECK(cold_pin.verdict == SubsampleShaderVerdict::RejectedPin);
    CHECK(subsampleCanFastRejectShader(SubsampleMode::On, cold_pin.verdict));

    const auto &cold_ok = cache.get(&dummy_a, [&] { return subsampleShaderInfo(sha_ok); });
    CHECK(cold_ok.eligible());
    CHECK(!subsampleCanFastRejectShader(SubsampleMode::On, cold_ok.verdict));
  }
  for (int i = 0; i < 300; i++) {
    const auto &ld_cached = cache.get(&dummy_b, [&] { return subsampleShaderInfo(sha_ld); });
    CHECK(subsampleCanFastRejectShader(SubsampleMode::On, ld_cached.verdict));

    const auto &ok_cached = cache.get(&dummy_a, [&] { return subsampleShaderInfo(sha_ok); });
    CHECK(!subsampleCanFastRejectShader(SubsampleMode::On, ok_cached.verdict));
    auto scan = scanSubsampleSrvs(
        (uint64_t(1) << 0) | (uint64_t(1) << 2), 0, 3840, 2160,
        [](unsigned slot, uint32_t &w, uint32_t &h) {
          w = slot == 0 ? 3840 : 64;
          h = slot == 0 ? 2160 : 64;
          return true;
        }
    );
    CHECK(scan.hasCandidate() && scan.fullsize == 1 && scan.smaller == 1);
    CHECK(!subsampleFirstSighting(1));
  }
  g_count_allocs.store(false, std::memory_order_relaxed);
  CHECK(g_alloc_count.load(std::memory_order_relaxed) == 0);
}

static void
directory(const char *dir) {
  DIR *d = opendir(dir);
  if (!d) {
    std::printf("can't open %s\n", dir);
    failures++;
    return;
  }
  unsigned files = 0, unparsed = 0, ps = 0, ps_load = 0, ps_resinfo = 0;
  struct Small {
    std::string name;
    DxbcCounts c;
  };
  std::vector<Small> small;
  while (auto *e = readdir(d)) {
    std::string name = e->d_name;
    if (name.size() < 6 || name.substr(name.size() - 5) != ".dxbc")
      continue;
    std::string path = std::string(dir) + "/" + name;
    FILE *f = std::fopen(path.c_str(), "rb");
    if (!f)
      continue;
    std::vector<uint8_t> data;
    uint8_t buf[65536];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0)
      data.insert(data.end(), buf, buf + n);
    std::fclose(f);
    files++;
    auto c = scanDxbc(data.data(), data.size());
    if (!c.parsed) {
      unparsed++;
      std::printf("unparsed: %s\n", name.c_str());
      continue;
    }
    // the program type: the version token's high word (0 = pixel shader), found as the scan does
    uint32_t type = 0xffff;
    uint32_t chunks;
    std::memcpy(&chunks, &data[28], 4);
    for (uint32_t i = 0; i < chunks; i++) {
      uint32_t off;
      std::memcpy(&off, &data[32 + i * 4], 4);
      if (!std::memcmp(&data[off], "SHDR", 4) || !std::memcmp(&data[off], "SHEX", 4)) {
        uint32_t version;
        std::memcpy(&version, &data[off + 8], 4);
        type = version >> 16;
        break;
      }
    }
    if (type != 0)
      continue;
    ps++;
    ps_load += c.load ? 1 : 0;
    ps_resinfo += c.resinfo ? 1 : 0;
    if (c.sample >= 1 && c.sample <= 2 && !c.load && c.total <= 16)
      small.push_back({name.substr(0, name.size() - 5), c});
  }
  closedir(d);
  std::printf("%s: %u files, %u unparsed; %u pixel shaders, %u with ld/ld_ms, %u with resinfo\n", dir, files,
              unparsed, ps, ps_load, ps_resinfo);
  std::printf("small sample-only pixel shaders (1-2 samples, no ld, <= 16 instructions): %zu\n", small.size());
  for (auto &s : small)
    std::printf("  %s sample=%u resinfo=%u instr=%u\n", s.name.c_str(), s.c.sample, s.c.resinfo, s.c.total);
  CHECK(unparsed == 0);
}

int
main(int argc, char **argv) {
  synthetic();
  srvBitmaskScan();
  shaderVerdictAndCache();
  if (argc > 1)
    directory(argv[1]);
  std::printf(failures ? "FAILED: %d\n" : "OK\n", failures);
  return failures ? 1 : 0;
}
