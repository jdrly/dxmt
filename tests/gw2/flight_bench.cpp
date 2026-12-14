#include "winemetal.h"
#include <windows.h>
#include <chrono>
#include <cstdio>

int main() {
  auto bridge = LoadLibraryA("winemetal.dll");
  auto record = reinterpret_cast<decltype(&WMTFlight)>(GetProcAddress(bridge, "WMTFlight"));
  if (!record) {
    std::fprintf(stderr, "I need this build's winemetal.dll and winemetal.so in the engine's DXMT tree\n");
    return 1;
  }
  constexpr unsigned calls = 1000000;
  WMTFlightRequest request{};
  record(&request);
  auto start = std::chrono::steady_clock::now();
  for (unsigned i = 0; i < calls; ++i) {
    WMTFlightRequest commit{{0, 0, i, 1, 1, 0}, {}, 0};
    record(&commit);
  }
  auto ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start);
  static WMTFlightRow rows[WMTFlightCapacity * WMTFlightThreads];
  request.rows.set(rows);
  record(&request);
  if (request.count != WMTFlightCapacity)
    return 2;
  std::printf("RESULT flight %.1f ns/record (%u PE calls)\n", ns.count() / calls, calls);
}
