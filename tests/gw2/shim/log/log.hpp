#pragma once
#include <cstdio>
#include <sstream>
#include <string>
namespace dxmt {
struct Logger {
  static inline void (*on_info)(const std::string &) = nullptr;
  static void info(const std::string &s) {
    if (on_info)
      on_info(s);
  }
  static void warn(const std::string &) {}
  static inline void (*on_error)(const std::string &) = nullptr;
  static void err(const std::string &s) {
    if (on_error)
      on_error(s);
    fprintf(stderr, "%s\n", s.c_str());
  }
};
namespace str {
template <typename... T>
std::string
format(const T &...args) {
  std::ostringstream s;
  (s << ... << args);
  return s.str();
}
} // namespace str
} // namespace dxmt
#define WARN(...) dxmt::Logger::warn(dxmt::str::format(__VA_ARGS__))
