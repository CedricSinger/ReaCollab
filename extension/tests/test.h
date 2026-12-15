#pragma once

// Minimal self-registering test harness.

#include <functional>
#include <iostream>
#include <string>
#include <vector>

namespace rctest {

struct TestCase {
  const char* name;
  std::function<void()> fn;
};

inline std::vector<TestCase>& Registry() {
  static std::vector<TestCase> tests;
  return tests;
}

inline int& Failures() {
  static int failures = 0;
  return failures;
}

struct Registrar {
  Registrar(const char* name, std::function<void()> fn) {
    Registry().push_back({name, std::move(fn)});
  }
};

}  // namespace rctest

#define RC_CONCAT_INNER(a, b) a##b
#define RC_CONCAT(a, b) RC_CONCAT_INNER(a, b)

#define TEST_CASE(name)                                                        \
  static void RC_CONCAT(rc_test_fn_, __LINE__)();                              \
  static ::rctest::Registrar RC_CONCAT(rc_test_reg_, __LINE__)(                \
      name, &RC_CONCAT(rc_test_fn_, __LINE__));                                \
  static void RC_CONCAT(rc_test_fn_, __LINE__)()

#define CHECK(expr)                                                            \
  do {                                                                         \
    if (!(expr)) {                                                             \
      std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #expr     \
                << "\n";                                                       \
      ++::rctest::Failures();                                                  \
    }                                                                          \
  } while (0)
