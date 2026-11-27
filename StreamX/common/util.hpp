// Small shared helpers (time, strings).
#pragma once
#include <algorithm>
#include <cctype>
#include <chrono>
#include <string>
#include <vector>

using Clock = std::chrono::steady_clock;

inline double now_ms() {
  return std::chrono::duration<double, std::milli>(Clock::now().time_since_epoch()).count();
}
inline double secs(Clock::duration d) { return std::chrono::duration<double>(d).count(); }
inline double ms_between(Clock::time_point a, Clock::time_point b) {
  return std::chrono::duration<double, std::milli>(b - a).count();
}
inline std::string lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
  return s;
}
inline std::string trim(const std::string& s) {
  size_t a = s.find_first_not_of(" \t\r\n");
  if (a == std::string::npos) return "";
  size_t b = s.find_last_not_of(" \t\r\n");
  return s.substr(a, b - a + 1);
}
inline std::vector<std::string> split(const std::string& s, char sep) {
  std::vector<std::string> out;
  size_t pos = 0;
  while (true) {
    size_t p = s.find(sep, pos);
    if (p == std::string::npos) { out.push_back(s.substr(pos)); break; }
    out.push_back(s.substr(pos, p - pos));
    pos = p + 1;
  }
  return out;
}
