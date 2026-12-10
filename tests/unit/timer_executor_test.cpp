// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/executor/serial_executor.hpp"
#include "mediaflow/core/executor/thread_pool_executor.hpp"
#include "mediaflow/core/executor/timer_executor.hpp"
#include "support/coroutine_test_support.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::schedule_on;
using mediaflow::core::SerialExecutor;
using mediaflow::core::Task;
using mediaflow::core::ThreadPoolExecutor;
using mediaflow::core::TimerExecutor;

struct FireLog {
  mutable std::mutex mutex;
  std::condition_variable cv;
  std::vector<int> order;
  std::atomic<bool> fired_on_base{false};

  bool wait_for_count(std::size_t expected, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex);
    return cv.wait_for(lock, timeout, [this, expected] { return order.size() == expected; });
  }

  std::size_t count() const {
    std::lock_guard<std::mutex> lock(mutex);
    return order.size();
  }
};

Task<void> fire_probe(std::shared_ptr<FireLog> log, int index, ThreadPoolExecutor& base) {
  {
    std::lock_guard<std::mutex> lock(log->mutex);
    log->order.push_back(index);
    if (base.is_current()) {
      log->fired_on_base.store(true);
    }
  }
  log->cv.notify_all();
  co_return;
}

Task<bool> sleeps_on_strand(SerialExecutor& strand, TimerExecutor& timer) {
  co_await schedule_on(strand);
  co_await timer.sleep_for(std::chrono::milliseconds(10));
  co_return strand.is_current();
}

}  // namespace

TEST(TimerExecutor, FiresAfterDelayOnBaseExecutor) {
  ThreadPoolExecutor pool(2);
  TimerExecutor timer(pool);
  auto log = std::make_shared<FireLog>();

  const auto start = std::chrono::steady_clock::now();
  auto task = fire_probe(log, 0, pool);
  auto frame = task.release();
  auto handle = timer.post_after(std::chrono::milliseconds(20), frame);

  EXPECT_TRUE(log->wait_for_count(1, std::chrono::milliseconds(2000)));
  const auto elapsed = std::chrono::steady_clock::now() - start;

  EXPECT_TRUE(elapsed >= std::chrono::milliseconds(20));
  EXPECT_TRUE(log->fired_on_base.load());
  EXPECT_TRUE(handle.valid());

  frame.destroy();
}

TEST(TimerExecutor, CancelledTimerNeverFires) {
  ThreadPoolExecutor pool(2);
  TimerExecutor timer(pool);
  auto log = std::make_shared<FireLog>();

  auto task = fire_probe(log, 0, pool);
  auto frame = task.release();
  auto handle = timer.post_after(std::chrono::milliseconds(15), frame);
  handle.cancel();

  std::this_thread::sleep_for(std::chrono::milliseconds(80));

  EXPECT_EQ(log->count(), static_cast<std::size_t>(0));
  EXPECT_FALSE(handle.valid());

  frame.destroy();
}

TEST(TimerExecutor, FiresInDeadlineOrder) {
  ThreadPoolExecutor pool(2);
  TimerExecutor timer(pool);
  auto log = std::make_shared<FireLog>();

  std::vector<Task<void>::handle_type> frames;
  std::vector<TimerExecutor::Handle> handles;
  const int delays[] = {60, 20, 40};
  for (int index = 0; index < 3; ++index) {
    auto task = fire_probe(log, index, pool);
    frames.push_back(task.release());
    handles.push_back(timer.post_after(std::chrono::milliseconds(delays[index]), frames.back()));
  }

  EXPECT_TRUE(log->wait_for_count(3, std::chrono::milliseconds(3000)));
  ASSERT_EQ(log->order.size(), static_cast<std::size_t>(3));
  EXPECT_EQ(log->order[0], 1);
  EXPECT_EQ(log->order[1], 2);
  EXPECT_EQ(log->order[2], 0);

  for (const auto& frame : frames) {
    frame.destroy();
  }
}

TEST(TimerExecutor, SleepResumesOnOwnerStrand) {
  ThreadPoolExecutor pool(2);
  SerialExecutor strand(pool);
  TimerExecutor timer(strand);

  EXPECT_TRUE(mediaflow::test::wait_on(strand, sleeps_on_strand(strand, timer)));
}
