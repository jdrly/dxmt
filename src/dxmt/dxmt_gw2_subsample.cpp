#include "dxmt_gw2_subsample.hpp"
#include "dxmt_gw2_stats.hpp"
#include "log/log.hpp"
#include "util_env.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstring>
#include <format>
#include <mutex>
#include <unordered_map>

namespace dxmt::gw2 {

namespace {

using counter = std::atomic<uint64_t>;

struct Sha1Key {
  uint8_t bytes[20]{};
  bool
  operator==(const Sha1Key &other) const {
    return std::memcmp(bytes, other.bytes, sizeof(bytes)) == 0;
  }
};

struct Sha1KeyHash {
  size_t
  operator()(const Sha1Key &k) const noexcept {
    return size_t(subsampleSha1Hash(k.bytes));
  }
};

inline Sha1Key
makeSha1Key(const uint8_t sha1[20]) {
  Sha1Key k;
  std::memcpy(k.bytes, sha1, sizeof(k.bytes));
  return k;
}

counter g_candidates, g_accepted, g_upscaled;
std::atomic<uint64_t> g_swapchain_size{0}; // width << 32 | height

std::mutex g_mutex; // the shader table and the sighting table (creation and cold candidate draws)
std::unordered_map<Sha1Key, DxbcCounts, Sha1KeyHash> g_shaders;
std::array<uint64_t, 64> g_sightings{};
size_t g_sighting_count = 0;
std::atomic<bool> g_sightings_full{false};

inline uint64_t
take(counter &total) {
  return total.exchange(0, std::memory_order_relaxed);
}

std::string
subsampleSection(double, uint32_t frames) {
  uint64_t candidates = take(g_candidates), accepted = take(g_accepted), upscaled = take(g_upscaled);
  if (!frames || subsampleMode() == SubsampleMode::Off)
    return {};
  double f = frames;
  return std::format(
      "mode={} candidates={:.2f} accepted={:.2f} upscaled={:.2f}", subsampleModeName(), candidates / f,
      accepted / f, upscaled / f
  );
}

SectionRegistrar s_subsample("SUBSAMPLE", &subsampleSection);

inline uint32_t
rd32(const uint8_t *p) {
  uint32_t v;
  std::memcpy(&v, p, 4);
  return v;
}

} // namespace

SubsampleMode
subsampleMode() {
  static const SubsampleMode mode = [] {
    auto v = env::getEnvVar("DXMT_SUBSAMPLE_METALFX");
    SubsampleMode m = SubsampleMode::Off;
    if (v == "1")
      m = SubsampleMode::On;
    else if (v == "log")
      m = SubsampleMode::Log;
    else if (!v.empty() && v != "0")
      Logger::warn(std::format("SUBSAMPLE: DXMT_SUBSAMPLE_METALFX={} is not 0, log or 1; off", v));
    if (m == SubsampleMode::Log)
      Logger::info("SUBSAMPLE: capture only (DXMT_SUBSAMPLE_METALFX=log): candidate passes are logged, nothing "
                   "changes");
    else if (m == SubsampleMode::On)
      Logger::info("SUBSAMPLE: on (DXMT_SUBSAMPLE_METALFX=1): an accepted Subsample pass reads a MetalFX "
                   "spatial upscale of its source");
    // gw2 (#386): resolve DXMT_SUBSAMPLE_METALFX_PS here so the first draw never allocates for it
    if (m != SubsampleMode::Off)
      (void)subsamplePsPin();
    return m;
  }();
  return mode;
}

const char *
subsampleModeName() {
  switch (subsampleMode()) {
  case SubsampleMode::Off:
    return "0";
  case SubsampleMode::Log:
    return "log";
  case SubsampleMode::On:
    return "1";
  }
  return "0";
}

const std::string &
subsamplePsPin() {
  static const std::string pin = [] {
    std::string v = env::getEnvVar("DXMT_SUBSAMPLE_METALFX_PS");
    std::transform(v.begin(), v.end(), v.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    if (!v.empty())
      Logger::info(std::format("SUBSAMPLE: only a pass whose pixel shader's SHA-1 starts with {} "
                               "(DXMT_SUBSAMPLE_METALFX_PS)", v));
    return v;
  }();
  return pin;
}

DxbcCounts
scanDxbc(const void *bytecode, size_t length) {
  DxbcCounts c;
  auto *base = static_cast<const uint8_t *>(bytecode);
  if (!base || length < 32 || std::memcmp(base, "DXBC", 4) != 0)
    return c;
  uint32_t chunks = rd32(base + 28);
  if (32 + uint64_t(chunks) * 4 > length)
    return c;
  for (uint32_t i = 0; i < chunks; i++) {
    uint32_t off = rd32(base + 32 + i * 4);
    if (uint64_t(off) + 8 > length)
      return c;
    const uint8_t *chunk = base + off;
    if (std::memcmp(chunk, "SHDR", 4) != 0 && std::memcmp(chunk, "SHEX", 4) != 0)
      continue;
    uint32_t size = rd32(chunk + 4);
    if (uint64_t(off) + 8 + size > length || size < 8)
      return c;
    const uint8_t *data = chunk + 8;
    uint32_t dwords = std::min(rd32(data + 4), size / 4);
    uint32_t pos = 2; // the version and length tokens
    while (pos < dwords) {
      uint32_t token = rd32(data + pos * 4);
      uint32_t opcode = token & 0x7ff;
      uint32_t len = (token >> 24) & 0x7f;
      if (opcode == 53) { // customdata: its length is the next dword
        if (pos + 1 >= dwords)
          return c;
        len = rd32(data + (pos + 1) * 4);
      }
      if (len == 0)
        return c;
      c.total++;
      switch (opcode) {
      case 45: // ld
      case 46: // ld_ms
        c.load++;
        break;
      case 61: // resinfo
        c.resinfo++;
        break;
      case 69: // sample
      case 70: // sample_c
      case 71: // sample_c_lz
      case 72: // sample_l
      case 73: // sample_d
      case 74: // sample_b
      case 109: // gather4
      case 126: // gather4_c
      case 127: // gather4_po
      case 128: // gather4_po_c
        c.sample++;
        break;
      default:
        break;
      }
      pos += len;
    }
    c.parsed = true;
    return c;
  }
  return c;
}

void
formatSha1Hex(const uint8_t sha1[20], char out[41]) {
  static constexpr char kHex[] = "0123456789abcdef";
  for (size_t i = 0; i < 20; i++) {
    out[2 * i] = kHex[sha1[i] >> 4];
    out[2 * i + 1] = kHex[sha1[i] & 0xf];
  }
  out[40] = '\0';
}

uint64_t
subsampleSha1Hash(const uint8_t sha1[20]) {
  uint64_t a = 0, b = 0;
  uint32_t c = 0;
  std::memcpy(&a, sha1, 8);
  std::memcpy(&b, sha1 + 8, 8);
  std::memcpy(&c, sha1 + 16, 4);
  uint64_t h = 1469598103934665603ull;
  h = (h ^ a) * 1099511628211ull;
  h = (h ^ b) * 1099511628211ull;
  h = (h ^ c) * 1099511628211ull;
  return h;
}

bool
subsamplePinMatches(const uint8_t sha1[20], std::string_view pin) {
  if (pin.empty())
    return true;
  if (pin.size() > 40)
    return false;
  char hex[41];
  formatSha1Hex(sha1, hex);
  for (size_t i = 0; i < pin.size(); i++) {
    if (hex[i] != char(std::tolower(static_cast<unsigned char>(pin[i]))))
      return false;
  }
  return true;
}

void
notePixelShader(const uint8_t sha1[20], const void *bytecode, size_t length) {
  auto counts = scanDxbc(bytecode, length);
  auto key = makeSha1Key(sha1);
  std::lock_guard<std::mutex> lock(g_mutex);
  g_shaders.emplace(key, counts);
}

DxbcCounts
pixelShaderCounts(const uint8_t sha1[20]) {
  auto key = makeSha1Key(sha1);
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_shaders.find(key);
  return it == g_shaders.end() ? DxbcCounts{} : it->second;
}

SubsampleShaderInfo
subsampleShaderInfo(const uint8_t sha1[20], std::string_view pin) {
  SubsampleShaderInfo info;
  info.counts = pixelShaderCounts(sha1);
  info.verdict = classifySubsampleShader(info.counts, subsamplePinMatches(sha1, pin));
  info.sha1_hash = subsampleSha1Hash(sha1);
  return info;
}

SubsampleShaderInfo
subsampleShaderInfo(const uint8_t sha1[20]) {
  return subsampleShaderInfo(sha1, subsamplePsPin());
}

void
noteSwapchainSize(uint32_t width, uint32_t height) {
  g_swapchain_size.store(uint64_t(width) << 32 | height, std::memory_order_relaxed);
}

void
swapchainSize(uint32_t &width, uint32_t &height) {
  uint64_t v = g_swapchain_size.load(std::memory_order_relaxed);
  width = uint32_t(v >> 32);
  height = uint32_t(v);
}

bool
subsampleFirstSighting(uint64_t key) {
  if (g_sightings_full.load(std::memory_order_relaxed))
    return false;
  std::lock_guard<std::mutex> lock(g_mutex);
  for (size_t i = 0; i < g_sighting_count; i++) {
    if (g_sightings[i] == key)
      return false;
  }
  if (g_sighting_count >= g_sightings.size()) {
    if (!g_sightings_full.load(std::memory_order_relaxed)) {
      g_sightings_full.store(true, std::memory_order_relaxed);
      Logger::info("SUBSAMPLE: 64 candidate shapes logged; no more candidate lines");
    }
    return false;
  }
  g_sightings[g_sighting_count++] = key;
  return true;
}

void
subsampleCandidate(bool accepted) {
  if (!statsEnabled())
    return;
  g_candidates.fetch_add(1, std::memory_order_relaxed);
  if (accepted)
    g_accepted.fetch_add(1, std::memory_order_relaxed);
}

void
subsampleUpscaled() {
  if (statsEnabled())
    g_upscaled.fetch_add(1, std::memory_order_relaxed);
}

} // namespace dxmt::gw2
