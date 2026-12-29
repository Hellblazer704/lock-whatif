// A test is a function registered with TEST; CHECK reports and carries on.
#pragma once

#include <cstdio>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

namespace testing {
struct Case {
  const char* name;
  std::function<void()> run;
};
inline std::vector<Case>& cases() {
  static std::vector<Case> all;
  return all;
}
inline int& failures() {
  static int n = 0;
  return n;
}
struct Register {
  Register(const char* name, std::function<void()> f) { cases().push_back({name, std::move(f)}); }
};
inline void fail(const char* file, int line, const std::string& what) {
  ++failures();
  std::printf("  %s:%d: %s\n", file, line, what.c_str());
}
inline int run_all() {
  int bad = 0;
  for (const Case& c : cases()) {
    const int before = failures();
    try {
      c.run();
    } catch (const std::exception& e) {
      fail(c.name, 0, std::string("unexpected exception: ") + e.what());
    }
    const bool ok = failures() == before;
    bad += !ok;
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", c.name);
  }
  std::printf("%zu tests, %d failed\n", cases().size(), bad);
  return bad == 0 && !cases().empty() ? 0 : 1;
}
}  // namespace testing

#define TEST(name)                                                  \
  static void test_##name();                                        \
  static const testing::Register register_##name(#name, test_##name); \
  static void test_##name()
#define CHECK(x) \
  do { if (!(x)) testing::fail(__FILE__, __LINE__, "CHECK(" #x ")"); } while (0)
#define CHECK_NEAR(a, b, tolerance)                                                       \
  do {                                                                                    \
    const double va = static_cast<double>(a), vb = static_cast<double>(b);                \
    if (!(va - vb <= (tolerance) && vb - va <= (tolerance))) {                            \
      std::ostringstream o;                                                               \
      o << #a " = " << va << ", expected " << vb << " +- " << (tolerance);                \
      testing::fail(__FILE__, __LINE__, o.str());                                         \
    }                                                                                     \
  } while (0)
#define CHECK_THROWS(expr)                                                                \
  do {                                                                                    \
    bool threw = false;                                                                   \
    try { (void)(expr); } catch (const std::exception&) { threw = true; }                 \
    if (!threw) testing::fail(__FILE__, __LINE__, #expr " did not throw");                \
  } while (0)
