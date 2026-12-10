// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 轻量单元测试框架：注册表 + 断言宏 + CTest 集成。
// 之所以不引入第三方测试库，是为了保证 host 构建与 CI 在离线环境下可复现。
//
// 用法：
//   TEST(Suite, Case) { EXPECT_EQ(1 + 1, 2); }
// 断言失败会记录错误并继续执行；ASSERT_* 会中止当前用例。
// 运行时可传子串过滤用例：mediaflow_unit_tests Coroutine

#include <cmath>
#include <cstdio>
#include <exception>
#include <ostream>
#include <sstream>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace mediaflow::test {

struct TestCase {
  const char* name;
  void (*fn)();
};

inline std::vector<TestCase>& registry() {
  static std::vector<TestCase> cases;
  return cases;
}

class Registrar {
 public:
  Registrar(const char* name, void (*fn)()) { registry().push_back({name, fn}); }
};

struct AbortTest : std::exception {
  explicit AbortTest(std::string message) : message_(std::move(message)) {}

  const char* what() const noexcept override { return message_.c_str(); }

 private:
  std::string message_;
};

template <class T>
concept Streamable = requires(std::ostream& os, const T& value) { os << value; };

template <class T>
std::string describe(const T& value) {
  if constexpr (Streamable<T>) {
    std::ostringstream out;
    out << value;
    return out.str();
  } else if constexpr (std::is_enum_v<T>) {
    return std::to_string(static_cast<std::underlying_type_t<T>>(value));
  } else {
    return "<unprintable>";
  }
}

inline int& failure_count() {
  static int count = 0;
  return count;
}

// 记录一次失败并返回 false，便于宏内联使用。
inline void report_failure(const char* file, int line, const std::string& text,
                           bool fatal) {
  std::string message = std::string(file) + ":" + std::to_string(line) + ": " + text;
  if (fatal) {
    ++failure_count();
    throw AbortTest{message};
  }
  ++failure_count();
  std::fprintf(stderr, "    %s\n", message.c_str());
}

}  // namespace mediaflow::test

#define NG_CONCAT_INNER(a, b) a##b
#define NG_CONCAT(a, b) NG_CONCAT_INNER(a, b)

#define TEST(suite, name)                                                       \
  static void NG_CONCAT(suite, NG_CONCAT(_, name))();                           \
  static const ::mediaflow::test::Registrar NG_CONCAT(                           \
      ng_reg_, NG_CONCAT(suite, NG_CONCAT(_, name))){#suite "." #name,          \
                                                    &NG_CONCAT(suite, NG_CONCAT(_, name))}; \
  static void NG_CONCAT(suite, NG_CONCAT(_, name))()

#define NG_CHECK(condition, text, fatal)                                  \
  do {                                                                    \
    if (!(condition)) {                                                   \
      ::mediaflow::test::report_failure(__FILE__, __LINE__, (text), (fatal)); \
      if (fatal) {                                                        \
        return;                                                           \
      }                                                                   \
    }                                                                     \
  } while (0)

#define EXPECT_TRUE(expr) NG_CHECK((expr), "expected true: " #expr, false)
#define EXPECT_FALSE(expr) NG_CHECK(!(expr), "expected false: " #expr, false)
#define ASSERT_TRUE(expr) NG_CHECK((expr), "expected true: " #expr, true)
#define ASSERT_FALSE(expr) NG_CHECK(!(expr), "expected false: " #expr, true)

#define EXPECT_EQ(lhs, rhs)                                                        \
  do {                                                                             \
    const auto& ng_lhs = (lhs);                                                    \
    const auto& ng_rhs = (rhs);                                                    \
    if (!(ng_lhs == ng_rhs)) {                                                     \
      ::mediaflow::test::report_failure(                                           \
          __FILE__, __LINE__,                                                      \
          std::string("expected " #lhs " == " #rhs ", got ") +                     \
              ::mediaflow::test::describe(ng_lhs) + " vs " +                       \
              ::mediaflow::test::describe(ng_rhs),                                 \
          false);                                                                  \
    }                                                                              \
  } while (0)

#define ASSERT_EQ(lhs, rhs)                                                        \
  do {                                                                             \
    const auto& ng_lhs = (lhs);                                                    \
    const auto& ng_rhs = (rhs);                                                    \
    if (!(ng_lhs == ng_rhs)) {                                                     \
      ::mediaflow::test::report_failure(                                           \
          __FILE__, __LINE__,                                                      \
          std::string("expected " #lhs " == " #rhs ", got ") +                     \
              ::mediaflow::test::describe(ng_lhs) + " vs " +                       \
              ::mediaflow::test::describe(ng_rhs),                                 \
          true);                                                                   \
      return;                                                                      \
    }                                                                              \
  } while (0)

#define EXPECT_NE(lhs, rhs)                                                        \
  do {                                                                             \
    const auto& ng_lhs = (lhs);                                                    \
    const auto& ng_rhs = (rhs);                                                    \
    if (ng_lhs == ng_rhs) {                                                        \
      ::mediaflow::test::report_failure(                                           \
          __FILE__, __LINE__,                                                      \
          std::string("expected " #lhs " != " #rhs ", got ") +                     \
              ::mediaflow::test::describe(ng_lhs),                                 \
          false);                                                                  \
    }                                                                              \
  } while (0)

#define EXPECT_NEAR(lhs, rhs, tolerance)                                           \
  do {                                                                             \
    const double ng_lhs = static_cast<double>(lhs);                                \
    const double ng_rhs = static_cast<double>(rhs);                                \
    const double ng_tol = static_cast<double>(tolerance);                          \
    if (std::fabs(ng_lhs - ng_rhs) > ng_tol) {                                     \
      ::mediaflow::test::report_failure(                                           \
          __FILE__, __LINE__,                                                      \
          std::string("expected |" #lhs " - " #rhs "| <= " #tolerance ", got ") +  \
              ::mediaflow::test::describe(ng_lhs) + " vs " +                       \
              ::mediaflow::test::describe(ng_rhs),                                 \
          false);                                                                  \
    }                                                                              \
  } while (0)
