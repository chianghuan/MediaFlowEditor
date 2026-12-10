// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "support/test_framework.hpp"

#include <cstring>

namespace {

bool matches_filter(const char* name, const char* filter) {
  return filter == nullptr || filter[0] == '\0' || std::strstr(name, filter) != nullptr;
}

}  // namespace

int main(int argc, char** argv) {
  const char* filter = (argc > 1) ? argv[1] : nullptr;
  int executed = 0;
  int failed = 0;

  for (const auto& test_case : mediaflow::test::registry()) {
    if (!matches_filter(test_case.name, filter)) {
      continue;
    }
    ++executed;
    std::printf("[ RUN      ] %s\n", test_case.name);
    const int failures_before = mediaflow::test::failure_count();
    try {
      test_case.fn();
    } catch (const mediaflow::test::AbortTest& abort) {
      // report_failure 已计入失败次数，这里只输出信息。
      std::fprintf(stderr, "    %s\n", abort.what());
    } catch (const std::exception& error) {
      std::fprintf(stderr, "    unexpected exception: %s\n", error.what());
      ++mediaflow::test::failure_count();
    }
    if (mediaflow::test::failure_count() != failures_before) {
      ++failed;
      std::printf("[  FAILED  ] %s\n", test_case.name);
    } else {
      std::printf("[       OK ] %s\n", test_case.name);
    }
  }

  std::printf("[==========] %d test(s) ran, %d failed\n", executed, failed);
  if (executed == 0) {
    std::fprintf(stderr, "没有用例匹配过滤器: %s\n", filter);
    return 2;
  }
  return failed == 0 ? 0 : 1;
}
