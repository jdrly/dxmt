#pragma once

#include "winemetal.h"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <vector>

namespace dxmt::gw2 {

enum class FlightEvent : uint64_t {
  Commit3, Commit4, Present3, Present4, Completed3, Completed4, Error3, Error4, Refused, Recovery
};

class Flight {
public:
  explicit Flight(std::filesystem::path path) : path_(std::move(path)) {}

  void record(FlightEvent event, uint64_t seq, uint64_t frame, uint64_t buffer) {
    WMTFlightRequest request{{0, 0, seq, frame, buffer, uint64_t(event)}, {}, 0};
    WMTFlight(&request);
  }

  void complete(bool metal4, bool failed, uint64_t seq, uint64_t frame, uint64_t buffer) {
    using enum FlightEvent;
    record(failed ? (metal4 ? Error4 : Error3) : (metal4 ? Completed4 : Completed3), seq, frame, buffer);
    if (failed)
      dump(false);
  }

  void retirement(uint64_t seq, bool recovery) {
    record(recovery ? FlightEvent::Recovery : FlightEvent::Refused, seq, 0, 0);
    dump(true);
  }

private:
  void dump(bool retirement) {
    static constexpr const char *names[] = {
        "commit3", "commit4", "present3", "present4", "completed3", "completed4", "error3", "error4",
        "RetirementRefused", "RetireRecovered"};
    std::lock_guard lock(mutex_);
    if (path_.empty() || dumped_[retirement])
      return;
    dumped_[retirement] = true;
    std::vector<WMTFlightRow> rows(WMTFlightThreads * WMTFlightCapacity);
    WMTFlightRequest request{};
    request.rows.set(rows.data());
    WMTFlight(&request);
    rows.resize(request.count);
    std::stable_sort(rows.begin(), rows.end(), [](auto &a, auto &b) { return a.time_ns < b.time_ns; });
    std::ofstream out(path_, std::ios::app);
    out << "reason=" << (retirement ? "retirement" : "command-buffer") << '\n';
    for (auto &row : rows)
      out << row.time_ns << " thread=" << row.thread << ' ' << names[row.event] << " seq=" << row.seq
          << " frame=" << row.frame << " cb=" << row.buffer << '\n';
  }

  std::filesystem::path path_;
  std::mutex mutex_;
  bool dumped_[2]{};
};

inline Flight *flight;

}
