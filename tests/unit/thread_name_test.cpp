// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <string>

#if defined(_WIN32)
#include <windows.h>

#include <cstring>
#elif defined(__APPLE__)
#include <pthread.h>
#elif defined(__linux__)
#include <sys/prctl.h>
#endif

#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/executor/local_serial_queue.hpp"
#include "mediaflow/core/executor/thread_pool_executor.hpp"
#include "support/coroutine_test_support.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::LocalSerialQueue;
using mediaflow::core::Task;
using mediaflow::core::ThreadPoolExecutor;

using ThreadName = std::optional<std::string>;

ThreadName current_os_thread_name() {
#if defined(_WIN32)
  using GetThreadDescriptionFunction = HRESULT(WINAPI*)(HANDLE, PWSTR*);
  static const auto get_description = [] {
    const FARPROC address =
        GetProcAddress(GetModuleHandleW(L"Kernel32.dll"), "GetThreadDescription");
    GetThreadDescriptionFunction function = nullptr;
    static_assert(sizeof(function) == sizeof(address));
    if (address != nullptr) {
      std::memcpy(&function, &address, sizeof(function));
    }
    return function;
  }();
  if (get_description == nullptr) {
    return std::nullopt;
  }

  PWSTR description = nullptr;
  if (FAILED(get_description(GetCurrentThread(), &description)) || description == nullptr) {
    return std::nullopt;
  }

  std::string result;
  for (const wchar_t* cursor = description; *cursor != L'\0'; ++cursor) {
    result.push_back(static_cast<char>(*cursor));
  }
  LocalFree(description);
  return result;
#elif defined(__APPLE__)
  char buffer[64]{};
  if (pthread_getname_np(pthread_self(), buffer, sizeof(buffer)) != 0) {
    return std::nullopt;
  }
  return std::string(buffer);
#elif defined(__linux__)
  char buffer[16]{};
  if (prctl(PR_GET_NAME, buffer, 0, 0, 0) != 0) {
    return std::nullopt;
  }
  return std::string(buffer);
#else
  return std::nullopt;
#endif
}

Task<ThreadName> read_pool_thread_name(ThreadPoolExecutor& pool) {
  co_await mediaflow::core::schedule_on(pool);
  co_return current_os_thread_name();
}

}  // namespace

TEST(ThreadName, DedicatedPoolThreadUsesStageName) {
  ThreadPoolExecutor pool(1, std::string("demuxerThread"));

  const ThreadName name = mediaflow::test::wait_on(pool, read_pool_thread_name(pool));

  if (!name.has_value()) {
    return;  // 旧 Windows 或未知平台没有读取 API，设置端已安全降级。
  }
  EXPECT_EQ(*name, std::string("demuxerThread"));
}

TEST(ThreadName, LocalQueueUsesConfiguredName) {
  std::mutex mutex;
  std::condition_variable cv;
  ThreadName name;
  bool done = false;
  LocalSerialQueue queue("encoderThread");

  queue.dispatch([&] {
    const ThreadName current_name = current_os_thread_name();
    {
      std::lock_guard<std::mutex> lock(mutex);
      name = current_name;
      done = true;
    }
    cv.notify_one();
  });

  std::unique_lock<std::mutex> lock(mutex);
  ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&done] { return done; }));
  if (!name.has_value()) {
    return;
  }
  EXPECT_EQ(*name, std::string("encoderThread"));
}
