// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// A very small test harness (the Foundation has no GoogleTest wiring): TEST() cases
/// register themselves, EXPECT_* record failures and continue, ASSERT_* abort the
/// current case. RunAllTests() returns the process exit code.

#ifndef MINISWE_TESTS_TEST_UTIL_H_
#define MINISWE_TESTS_TEST_UTIL_H_

#include <cstdio>
#include <functional>
#include <optional>
#include <sstream>
#include <type_traits>
#include <string>
#include <vector>

namespace miniswe::testing {

struct TestCase {
  const char* name;
  std::function<void()> body;
};

inline std::vector<TestCase>& Registry() {
  static std::vector<TestCase> registry;
  return registry;
}
inline int& FailureCount() {
  static int failures = 0;
  return failures;
}
struct Registrar {
  Registrar(const char* name, std::function<void()> body) {
    Registry().push_back({name, std::move(body)});
  }
};

template <typename T>
std::string Print(const T& value) {
  std::ostringstream out;
  if constexpr (std::is_enum_v<T>) {
    out << static_cast<long long>(value);  // enum classes have no operator<<
  } else {
    out << value;
  }
  return out.str();
}
template <typename T>
std::string Print(const std::optional<T>& value) {
  return value ? Print(*value) : std::string("nullopt");
}
inline std::string Print(bool value) { return value ? "true" : "false"; }
inline std::string Print(const std::nullptr_t&) { return "nullptr"; }

inline void Fail(const char* file, int line, const std::string& message) {
  std::fprintf(stderr, "  FAILED %s:%d: %s\n", file, line, message.c_str());
  ++FailureCount();
}

/// Runs every registered case whose name contains the optional filter argument.
inline int RunAllTests(int argc, char** argv) {
  std::string filter = argc > 1 ? argv[1] : "";
  int run = 0;
  int failed_cases = 0;
  for (const TestCase& test : Registry()) {
    if (!filter.empty() && std::string(test.name).find(filter) == std::string::npos) {
      continue;
    }
    ++run;
    const int before = FailureCount();
    std::fprintf(stderr, "[ RUN  ] %s\n", test.name);
    test.body();
    if (FailureCount() != before) {
      ++failed_cases;
      std::fprintf(stderr, "[ FAIL ] %s\n", test.name);
    } else {
      std::fprintf(stderr, "[  OK  ] %s\n", test.name);
    }
  }
  std::fprintf(stderr, "%d test(s) run, %d failed\n", run, failed_cases);
  return failed_cases == 0 && run > 0 ? 0 : 1;
}

}  // namespace miniswe::testing

#define MINISWE_TEST(name)                                                  \
  static void name();                                                       \
  static ::miniswe::testing::Registrar registrar_##name(#name, &name);      \
  static void name()

#define EXPECT_TRUE(cond)                                                    \
  do {                                                                       \
    if (!(cond)) ::miniswe::testing::Fail(__FILE__, __LINE__, "expected " #cond); \
  } while (0)
#define EXPECT_FALSE(cond) EXPECT_TRUE(!(cond))
#define EXPECT_EQ(a, b)                                                      \
  do {                                                                       \
    const auto va = (a);  /* copies: operands may be views of temporaries */ \
    const auto vb = (b);                                                     \
    if (!(va == vb))                                                         \
      ::miniswe::testing::Fail(__FILE__, __LINE__,                           \
                               std::string(#a " == " #b ": ") +              \
                                   ::miniswe::testing::Print(va) + " vs " +  \
                                   ::miniswe::testing::Print(vb));           \
  } while (0)
#define EXPECT_NE(a, b)                                                      \
  do {                                                                       \
    const auto va = (a);                                                     \
    const auto vb = (b);                                                     \
    if (!(va != vb))                                                         \
      ::miniswe::testing::Fail(__FILE__, __LINE__,                           \
                               std::string(#a " != " #b ": both ") +         \
                                   ::miniswe::testing::Print(va));           \
  } while (0)
#define ASSERT_TRUE(cond)                                                    \
  do {                                                                       \
    if (!(cond)) {                                                           \
      ::miniswe::testing::Fail(__FILE__, __LINE__, "assertion " #cond);      \
      return;                                                                \
    }                                                                        \
  } while (0)

#endif  // MINISWE_TESTS_TEST_UTIL_H_
