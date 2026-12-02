#pragma once

// gw2 (#384): DXMT_MTL4_SERIALIZE's parts. #382's `1` ordered every Metal 4 pass after the one before
// it in three ways at once, and the tester's M2 ran clean with it. Each part orders one class, so a
// session per part tells which class the hang needs:
//
// - barriers: every encoder begins with a queue barrier from all stages to all stages, device
//   visibility (a cache flush);
// - exec:     the same barrier without the flush (MTL4VisibilityOptionNone); `barriers` wins if both;
// - split:    every command buffer waits at the queue for the one committed before it;
// - present:  with DXMT_MTL4_PRESENT=mtl3, the next frame waits for each Metal 3 present right after
//             it, as DXMT_MTL4_SHOWN_WAIT=next does;
// - relays:   an encoder that only waits on fences and updates others (the present's relay, MetalFX's
//             begin and end, a skipped pass) copies 4 bytes between its waits and its update, so its
//             update has blit work behind the waits;
// - stages:   a render pass waits on every fence before all its stages and updates every fence after
//             all of them (today: pre-raster or fragment, as the trackers filed the access).
//
// Grammar: `1` is barriers,split,present (#382's switch). Otherwise a comma-separated list of the
// names, exactly as written here, in any order. Unset, empty or `0`: off. Anything else (an unknown
// name, a space, an empty item) is invalid and off, and the device logs an error.
//
// Pure C++: tests/gw2/switches_test.cpp builds it natively.

#include <cstdint>
#include <string>

namespace dxmt::gw2 {

enum SerializePart : uint32_t {
  kSerializeBarriers = 1u << 0,
  kSerializeExec = 1u << 1,
  kSerializeSplit = 1u << 2,
  kSerializePresent = 1u << 3,
  kSerializeRelays = 1u << 4,
  kSerializeStages = 1u << 5,
  kSerializeAll = (1u << 6) - 1,
  kSerializeOne = kSerializeBarriers | kSerializeSplit | kSerializePresent, // `1`
  kSerializeInvalid = 1u << 31, // the value didn't parse; no part is on
};

struct SerializePartName {
  SerializePart part;
  const char *name;
};
inline constexpr SerializePartName kSerializePartNames[] = {
    {kSerializeBarriers, "barriers"}, {kSerializeExec, "exec"},     {kSerializeSplit, "split"},
    {kSerializePresent, "present"},   {kSerializeRelays, "relays"}, {kSerializeStages, "stages"},
};

// DXMT_MTL4_SERIALIZE's grammar (dxmt_gw2_metal4.cpp declares the switch)
inline uint32_t
mtl4SerializeGrammar(const std::string &raw, const uint32_t &fallback) {
  if (raw.empty() || raw == "0")
    return fallback;
  if (raw == "1")
    return kSerializeOne;
  uint32_t parts = 0;
  size_t start = 0;
  while (true) {
    size_t end = raw.find(',', start);
    std::string item = raw.substr(start, end == std::string::npos ? std::string::npos : end - start);
    uint32_t part = 0;
    for (auto &entry : kSerializePartNames)
      if (item == entry.name)
        part = entry.part;
    if (!part)
      return kSerializeInvalid;
    parts |= part;
    if (end == std::string::npos)
      return parts;
    start = end + 1;
  }
}

// the parts that are on, by name in kSerializePartNames' order, comma-separated; "" for none
inline std::string
serializePartNames(uint32_t parts) {
  std::string names;
  for (auto &entry : kSerializePartNames)
    if (parts & entry.part)
      names += std::string(names.empty() ? "" : ",") + entry.name;
  return names;
}

// DXMT_MTL4_SHOWN_WAIT=write in effect: asked for (`write`), with DXMT_MTL4_PRESENT=mtl3, and not
// turned into `next` by the `present` part
inline bool
shownWaitWriteInEffect(bool write, bool mtl3, uint32_t parts) {
  return write && mtl3 && !(parts & kSerializePresent);
}

// the device's line when parts are on (`mtl3`: DXMT_MTL4_PRESENT=mtl3 on this device)
inline std::string
serializeLine(uint32_t parts, bool mtl3) {
  std::string what;
  auto add = [&](const char *clause) { what += std::string(what.empty() ? "" : "; ") + clause; };
  if (parts & kSerializeBarriers)
    add("every encoder begins with a queue barrier after all earlier work, caches flushed");
  else if (parts & kSerializeExec)
    add("every encoder begins with a queue barrier after all earlier work, caches not flushed");
  if (parts & kSerializeSplit)
    add("every command buffer waits for the one committed before it");
  if (parts & kSerializePresent)
    add(mtl3 ? "the next frame waits for each Metal 3 present right after it, as with DXMT_MTL4_SHOWN_WAIT=next"
             : "present orders nothing here (DXMT_MTL4_PRESENT isn't mtl3)");
  if (parts & kSerializeRelays)
    add("an encoder with only fence waits and updates copies 4 bytes before its update");
  if (parts & kSerializeStages)
    add("render passes wait on fences before all their stages and update them after all of them");
  return "Metal 4: " + what + " (DXMT_MTL4_SERIALIZE=" + serializePartNames(parts) + ", a diagnostic)";
}

} // namespace dxmt::gw2
