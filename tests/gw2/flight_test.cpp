// gw2-test: pure
// gw2-build: clang -std=gnu2x -O2 -DDXMT_NATIVE=1 -Isrc/nativemetal -Isrc/winemetal -c src/winemetal/winemetal_thunks.c -o ${OUT}.o
// gw2-build: clang -std=gnu2x -O2 -c src/winemetal/unix/flight.c -o ${OUT}.flight.o
// gw2-build: clang++ -std=c++20 -O2 -pthread -Isrc/winemetal -Isrc/dxmt tests/gw2/flight_test.cpp ${OUT}.o ${OUT}.flight.o -o $OUT
// gw2-run: "$OUT" "$T/wrap.flight"

#include "dxmt_gw2_flight.hpp"
#include "winemetal_call_numbers.h"
#include <atomic>
#include <cassert>
#include <chrono>
#include <thread>
#include <sstream>

using namespace dxmt::gw2;
extern "C" int _WMTFlight(void *);

extern "C" int
wmt_native_dispatch(WMTCall call, void *p) {
  assert(call == WMTCall_WMTFlight);
  return _WMTFlight(p);
}

int main(int, char **argv) {
  const char *path = argv[1];
  Flight recorder(path);
  std::atomic_int ready{}, stopped{};
  constexpr int end = 100000;
  auto writer = [&](uint64_t id) {
    ++ready;
    while (ready < 3)
      std::this_thread::yield();
    for (int i = 1; i <= end; ++i)
      recorder.record(FlightEvent::Commit4, i, id, i + id);
    ++stopped;
  };
  std::thread a(writer, 1), b(writer, 2);
  std::vector<WMTFlightRow> rows(WMTFlightCapacity * WMTFlightThreads);
  WMTFlightRequest request{};
  request.rows.set(rows.data());
  ++ready;
  do {
    WMTFlight(&request);
    for (unsigned i = 0; i < request.count; ++i)
      assert(rows[i].seq + rows[i].frame == rows[i].buffer);
  } while (stopped < 2);
  a.join();
  b.join();
  assert(!std::ifstream(path));
  recorder.retirement(55, true);
  recorder.retirement(56, false);
  std::ifstream in(path);
  std::string line;
  std::getline(in, line);
  assert(line == "reason=retirement");
  uint64_t previous = 0;
  unsigned next[] = {0, end - WMTFlightCapacity + 1, end - WMTFlightCapacity + 1};
  bool recovery = false;
  while (std::getline(in, line)) {
    std::istringstream input(line);
    uint64_t ns;
    assert(input >> ns && ns >= previous);
    previous = ns;
    if (line.find("RetireRecovered seq=55") != std::string::npos) {
      recovery = true;
      continue;
    }
    auto frame = std::stoul(line.substr(line.find("frame=") + 6));
    assert(frame == 1 || frame == 2);
    assert(std::stoul(line.substr(line.find("seq=") + 4)) == next[frame]++);
  }
  assert(recovery && next[1] == end + 1 && next[2] == end + 1);
  std::remove(path);

  auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < end; ++i)
    recorder.record(FlightEvent::Commit3, i, 1, 1);
  auto ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start);
  std::printf("RESULT flight %.1f ns/record (%d native calls)\n", ns.count() / end, end);
}
