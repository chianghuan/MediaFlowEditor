// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "mediaflow/core/coroutine/callback_awaiter.hpp"
#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/executor/callback_queue.hpp"
#include "mediaflow/core/executor/local_serial_queue.hpp"
#include "mediaflow/core/executor/platform_queue_executor.hpp"
#include "mediaflow/core/executor/serial_executor.hpp"
#include "mediaflow/core/executor/thread_pool_executor.hpp"
#include "support/coroutine_test_support.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::CallbackAwaiter;
using mediaflow::core::CallbackQueue;
using mediaflow::core::LocalSerialQueue;
using mediaflow::core::PlatformQueueExecutor;
using mediaflow::core::schedule_on;
using mediaflow::core::SerialExecutor;
using mediaflow::core::Task;
using mediaflow::core::ThreadPoolExecutor;

Task<std::thread::id> probe_on_platform(PlatformQueueExecutor& platform, bool& on_queue) {
  co_await schedule_on(platform);
  on_queue = platform.is_current();
  co_return std::this_thread::get_id();
}

// 模拟节点协程：在 strand 上提交平台异步操作，回调在平台队列上到达，
// 但协程必须回到 strand 才能继续（状态归属要求）。
Task<bool> stage_awaits_platform_callback(SerialExecutor& strand, CallbackQueue& queue,
                                         PlatformQueueExecutor& platform) {
  co_await schedule_on(strand);

  CallbackAwaiter callback{&strand};
  bool callback_ran_on_platform = false;

  queue.dispatch([&callback, &callback_ran_on_platform, &platform] {
    callback_ran_on_platform = platform.is_current();
    callback.complete();
  });

  co_await callback;

  co_return callback_ran_on_platform && strand.is_current() && !platform.is_current();
}

struct OrderLog {
  std::mutex mutex;
  std::condition_variable cv;
  std::vector<int> order;
  bool inside_callback = false;
  bool reentered = false;

  bool wait_for_count(std::size_t expected, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex);
    return cv.wait_for(lock, timeout, [this, expected] { return order.size() == expected; });
  }
};

}  // namespace

TEST(PlatformQueueExecutor, RunsPostedWorkOnQueueThread) {
  LocalSerialQueue queue;
  PlatformQueueExecutor platform(queue);
  bool on_queue = false;

  const std::thread::id id = mediaflow::test::wait_on(platform, probe_on_platform(platform, on_queue));

  EXPECT_TRUE(on_queue);
  EXPECT_TRUE(id != std::this_thread::get_id());
  EXPECT_FALSE(platform.is_current());
}

TEST(PlatformQueueExecutor, CallbackResumesOnStageExecutor) {
  ThreadPoolExecutor pool(2);
  SerialExecutor strand(pool);
  LocalSerialQueue queue;
  PlatformQueueExecutor platform(queue);

  EXPECT_TRUE(mediaflow::test::wait_on(
      strand, stage_awaits_platform_callback(strand, queue, platform)));
}

TEST(LocalSerialQueue, ExecutesInOrderWithoutReentrancy) {
  LocalSerialQueue queue;
  auto log = std::make_shared<OrderLog>();

  for (int index = 0; index < 8; ++index) {
    queue.dispatch([log, index, &queue] {
      {
        std::lock_guard<std::mutex> lock(log->mutex);
        log->order.push_back(index);
        log->inside_callback = true;
      }
      log->cv.notify_all();

      if (index == 0) {
        // 回调内再次投递：必须排队到本轮之后，不能递归执行。
        queue.dispatch([log] {
          std::lock_guard<std::mutex> lock(log->mutex);
          log->reentered = log->inside_callback;
        });
      }

      {
        std::lock_guard<std::mutex> lock(log->mutex);
        log->inside_callback = false;
      }
    });
  }

  EXPECT_TRUE(log->wait_for_count(8, std::chrono::seconds(5)));
  ASSERT_EQ(log->order.size(), static_cast<std::size_t>(8));
  for (std::size_t index = 0; index < log->order.size(); ++index) {
    EXPECT_EQ(log->order[index], static_cast<int>(index));
  }

  // 等内部投递的回调也执行完，确认没有重入。
  for (int attempt = 0; attempt < 100 && queue.pending() > 0; ++attempt) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(5));

  std::lock_guard<std::mutex> lock(log->mutex);
  EXPECT_FALSE(log->reentered);
}

TEST(PlatformQueueExecutor, CallbackBeforeSuspendDoesNotHang) {
  LocalSerialQueue queue;
  PlatformQueueExecutor platform(queue);
  CallbackAwaiter callback{nullptr};

  callback.complete();  // 先完成，再 co_await

  bool reached_after_await = false;
  Task<bool> waiter = [](CallbackAwaiter& awaiter, bool& reached) -> Task<bool> {
    co_await awaiter;
    reached = true;
    co_return true;
  }(callback, reached_after_await);

  EXPECT_TRUE(mediaflow::test::wait_on(platform, std::move(waiter)));
  EXPECT_TRUE(reached_after_await);
}
