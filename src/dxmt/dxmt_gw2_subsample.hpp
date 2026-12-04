#pragma once

// gw2 (#56): MetalFX for GW2's Subsample 3D pass (DXMT_SUBSAMPLE_METALFX), logged as the SUBSAMPLE
// section (see dxmt_gw2_stats.hpp).
//
// With Render Sampling: Subsample, GW2 renders the 3D scene below the backbuffer's size, then a
// full-screen draw samples it into a target of the swapchain's size; the UI is drawn on top after it.
// The front end (D3D11 Draw and DrawIndexed) recognises that draw (a candidate: a full-screen draw
// whose pixel shader reads a 2D SRV smaller than the target by a fixed ratio) and, with =1, has
// MetalFX spatial upscale that SRV into a private texture of the target's size, which the draw then
// samples in place of the game's SRV. The game's own pixel shader still runs: only its input is
// sharper. =log only logs the candidates' shapes.

#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace dxmt::gw2 {

enum class SubsampleMode { Off, Log, On };

// DXMT_SUBSAMPLE_METALFX: unset or 0 off, `log` capture only, `1` upscale. Resolved and logged once.
SubsampleMode subsampleMode();
// "0", "log" or "1", for the startup line
const char *subsampleModeName();
// DXMT_SUBSAMPLE_METALFX_PS: a lower-case hex prefix of the pixel shader's SHA-1 the pass must have
// (empty: any)
const std::string &subsamplePsPin();

// Instruction counts of a pixel shader's DXBC (SHDR/SHEX chunk), taken at creation while the mode
// isn't Off. `load` is ld and ld_ms: a texel fetch at integer coordinates, which would read the wrong
// texels from a larger texture.
struct DxbcCounts {
  bool parsed = false;
  uint32_t sample = 0;  // sample, sample_c, sample_c_lz, sample_l, sample_d, sample_b, gather4*
  uint32_t load = 0;    // ld, ld_ms
  uint32_t resinfo = 0; // resinfo
  uint32_t total = 0;   // instructions, declarations included
};
DxbcCounts scanDxbc(const void *bytecode, size_t length);

// Format a 20-byte SHA-1 digest as 40 lower-case hex characters (NUL-terminated).
void formatSha1Hex(const uint8_t sha1[20], char out[41]);
uint64_t subsampleSha1Hash(const uint8_t sha1[20]);
// True when pin is empty or the shader's lower-case hex SHA-1 starts with pin.
bool subsamplePinMatches(const uint8_t sha1[20], std::string_view pin);

// gw2 (#386): per-shader eligibility verdict derived solely from DXBC counts and DXMT_SUBSAMPLE_METALFX_PS.
enum class SubsampleShaderVerdict : uint8_t {
  Eligible = 0,
  RejectedPin,
  RejectedUnparsed,
  RejectedLoad,
};

struct SubsampleShaderInfo {
  DxbcCounts counts{};
  SubsampleShaderVerdict verdict = SubsampleShaderVerdict::RejectedUnparsed;
  uint64_t sha1_hash = 0;

  bool
  eligible() const {
    return verdict == SubsampleShaderVerdict::Eligible;
  }
};

inline SubsampleShaderVerdict
classifySubsampleShader(const DxbcCounts &counts, bool pin_ok) {
  if (!pin_ok)
    return SubsampleShaderVerdict::RejectedPin;
  if (!counts.parsed)
    return SubsampleShaderVerdict::RejectedUnparsed;
  if (counts.load)
    return SubsampleShaderVerdict::RejectedLoad;
  return SubsampleShaderVerdict::Eligible;
}

inline const char *
subsampleShaderRejectReason(SubsampleShaderVerdict verdict) {
  switch (verdict) {
  case SubsampleShaderVerdict::Eligible:
    return nullptr;
  case SubsampleShaderVerdict::RejectedPin:
    return "pin";
  case SubsampleShaderVerdict::RejectedUnparsed:
    return "ps_unparsed";
  case SubsampleShaderVerdict::RejectedLoad:
    return "ps_load";
  }
  return "ps_unparsed";
}

// In On mode (=1), a shader that cannot pass the DXBC or pin check can be rejected before scanning SRVs.
// Log mode (=log) keeps scanning so every candidate shape is still captured and counted.
inline bool
subsampleCanFastRejectShader(SubsampleMode mode, SubsampleShaderVerdict verdict) {
  return mode == SubsampleMode::On && verdict != SubsampleShaderVerdict::Eligible;
}

// keyed by the shader's 20-byte SHA-1 digest, as the pipeline cache stores it
void notePixelShader(const uint8_t sha1[20], const void *bytecode, size_t length);
DxbcCounts pixelShaderCounts(const uint8_t sha1[20]);
SubsampleShaderInfo subsampleShaderInfo(const uint8_t sha1[20]);
SubsampleShaderInfo subsampleShaderInfo(const uint8_t sha1[20], std::string_view pin);

// gw2 (#386): fixed-size per-context cache (32 sets x 2 ways) of pixel shader verdicts, keyed by
// the device-lifetime ManagedShader pointer. Zero heap allocations and no mutex on a hit.
class SubsampleShaderCache {
public:
  static constexpr size_t kSets = 32;

  template <typename Lookup>
  const SubsampleShaderInfo &
  get(const void *shader, Lookup &&lookup) {
    assert(shader != nullptr);
    Set &s = sets_[hashPtr(shader) & (kSets - 1)];
    if (s.ways[0].shader == shader)
      return s.ways[0].info;
    if (s.ways[1].shader == shader)
      return s.ways[1].info;
    Entry &e = s.ways[s.next];
    s.next ^= 1;
    e.shader = shader;
    e.info = lookup();
    return e.info;
  }

  void
  clear() {
    sets_ = {};
  }

private:
  struct Entry {
    const void *shader = nullptr;
    SubsampleShaderInfo info{};
  };
  struct Set {
    Entry ways[2]{};
    uint8_t next = 0;
  };

  static size_t
  hashPtr(const void *p) {
    uint64_t v = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p));
    v ^= v >> 16;
    v *= 0x9e3779b97f4a7c15ull;
    v ^= v >> 32;
    return size_t(v);
  }

  std::array<Set, kSets> sets_{};
};

// gw2 (#386): result of scanning a draw's bound declared 2D SRVs without heap allocation.
struct SubsampleSrvScan {
  int first_small_slot = -1;
  uint32_t first_small_w = 0;
  uint32_t first_small_h = 0;
  uint32_t smaller = 0;
  uint32_t fullsize = 0;

  bool
  hasCandidate() const {
    return first_small_slot >= 0;
  }
};

// Visit only the set bits of a 128-bit SRV slot mask (lo: t0-t63, hi: t64-t127) in ascending order.
template <typename Visit>
inline void
forEachSrvSlot(uint64_t lo, uint64_t hi, Visit &&visit) {
  while (lo) {
    unsigned bit = unsigned(std::countr_zero(lo));
    lo &= lo - 1;
    visit(bit);
  }
  while (hi) {
    unsigned bit = unsigned(std::countr_zero(hi));
    hi &= hi - 1;
    visit(64u + bit);
  }
}

// Scan bound declared 2D SRVs (active_lo/active_hi = shader mask & bound mask) in ascending slot order.
// read_2d_size(unsigned slot, uint32_t &w, uint32_t &h) returns true when slot holds a 2D texture SRV.
template <typename Read2DSize>
inline SubsampleSrvScan
scanSubsampleSrvs(
    uint64_t active_lo, uint64_t active_hi, uint32_t out_w, uint32_t out_h, Read2DSize &&read_2d_size
) {
  SubsampleSrvScan res;
  forEachSrvSlot(active_lo, active_hi, [&](unsigned slot) {
    uint32_t w = 0, h = 0;
    if (!read_2d_size(slot, w, h))
      return;
    if (w >= out_w && h >= out_h) {
      res.fullsize++;
    } else if (uint64_t(w) * 5 <= uint64_t(out_w) * 4 && uint64_t(h) * 5 <= uint64_t(out_h) * 4) {
      res.smaller++;
      if (res.first_small_slot < 0) {
        res.first_small_slot = int(slot);
        res.first_small_w = w;
        res.first_small_h = h;
      }
    }
  });
  return res;
}

// The size of the swapchain's buffers, set at each ResizeBuffers (0x0 before the first)
void noteSwapchainSize(uint32_t width, uint32_t height);
void swapchainSize(uint32_t &width, uint32_t &height);

// True the first time this candidate key is seen (at most 64 keys, then false with one line saying so)
bool subsampleFirstSighting(uint64_t key);

// SUBSAMPLE's window counts (the render thread, relaxed atomics)
void subsampleCandidate(bool accepted);
void subsampleUpscaled();

} // namespace dxmt::gw2
