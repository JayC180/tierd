// Small header-only helpers: clock, logging, file reading, cpu lists.
#pragma once

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace tierd {

inline uint64_t now_ns() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
}

inline void sleep_ns(uint64_t ns) {
  timespec ts;
  ts.tv_sec = time_t(ns / 1000000000ull);
  ts.tv_nsec = long(ns % 1000000000ull);
  nanosleep(&ts, nullptr);
}

inline void log_msg(const char* level, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  std::fprintf(stderr, "[tierd %s] ", level);
  std::vfprintf(stderr, fmt, ap);
  std::fputc('\n', stderr);
  va_end(ap);
}
#define LOGI(...) ::tierd::log_msg("info", __VA_ARGS__)
#define LOGW(...) ::tierd::log_msg("warn", __VA_ARGS__)
#define LOGE(...) ::tierd::log_msg("error", __VA_ARGS__)

inline bool read_file(const std::string& path, std::string* out) {
  std::ifstream f(path);
  if (!f) return false;
  std::ostringstream ss;
  ss << f.rdbuf();
  *out = ss.str();
  return true;
}

inline std::string trim(const std::string& s) {
  size_t b = 0, e = s.size();
  while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\n' || s[b] == '\r')) ++b;
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\n' || s[e - 1] == '\r')) --e;
  return s.substr(b, e - b);
}

inline std::vector<std::string> split(const std::string& s, char sep) {
  std::vector<std::string> out;
  size_t start = 0;
  while (start <= s.size()) {
    size_t p = s.find(sep, start);
    if (p == std::string::npos) p = s.size();
    out.push_back(s.substr(start, p - start));
    start = p + 1;
  }
  return out;
}

// "0-3,8,10-11" -> {0,1,2,3,8,10,11}. Returns empty on parse error.
inline std::vector<int> parse_cpu_list(const std::string& spec) {
  std::vector<int> cpus;
  for (const std::string& tok : split(trim(spec), ',')) {
    if (tok.empty()) continue;
    int lo = 0, hi = 0;
    if (std::sscanf(tok.c_str(), "%d-%d", &lo, &hi) == 2) {
      if (hi < lo) return {};
      for (int c = lo; c <= hi; ++c) cpus.push_back(c);
    } else if (std::sscanf(tok.c_str(), "%d", &lo) == 1) {
      cpus.push_back(lo);
    } else {
      return {};
    }
  }
  return cpus;
}

}  // namespace tierd
