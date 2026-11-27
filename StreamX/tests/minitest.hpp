// Tiny unit-test framework (no downloads needed). Usage:
//   TEST(name) { CHECK(cond); CHECK_EQ(a, b); }   ...   MINITEST_MAIN
#pragma once
#include <functional>
#include <iostream>
#include <string>
#include <vector>

namespace minitest {
struct Case { std::string name; std::function<void()> fn; };
inline std::vector<Case>& registry() { static std::vector<Case> r; return r; }
inline int& failures() { static int f = 0; return f; }
struct Reg { Reg(const char* n, std::function<void()> f) { registry().push_back({n, std::move(f)}); } };
}  // namespace minitest

#define TEST(name) \
  static void test_##name(); \
  static minitest::Reg reg_##name(#name, test_##name); \
  static void test_##name()

#define CHECK(cond) do { if (!(cond)) { ++minitest::failures(); \
  std::cerr << "  FAIL " << __FILE__ << ":" << __LINE__ << "  CHECK(" #cond ")\n"; } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (!(_a == _b)) { ++minitest::failures(); \
  std::cerr << "  FAIL " << __FILE__ << ":" << __LINE__ << "  " #a " == " #b "   (" << _a << " vs " << _b << ")\n"; } } while (0)

#define MINITEST_MAIN \
  int main() { \
    int bad = 0; \
    for (auto& c : minitest::registry()) { \
      int before = minitest::failures(); \
      c.fn(); \
      bool ok = minitest::failures() == before; \
      std::cout << (ok ? "[ ok ] " : "[FAIL] ") << c.name << "\n"; \
      if (!ok) ++bad; \
    } \
    std::cout << (minitest::registry().size() - bad) << "/" << minitest::registry().size() << " passed\n"; \
    return bad ? 1 : 0; \
  }
