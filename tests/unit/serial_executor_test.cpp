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

#include "mediaflow/core/coroutine/detached.hpp"
#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/coroutine/when_all.hpp"
#include "mediaflow/core/executor/serial_executor.hpp"
#include "mediaflow/core/executor/thread_pool_executor.hpp"
#include "support/coroutine_test_support.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::await_on;
using mediaflow::core::dispatch_on;
using mediaflow::core::schedule_on;
using mediaflow::core::SerialExecutor;
using mediaflow::core::Task;
using mediaflow::core::ThreadPoolExecutor;
using mediaflow::core::when_all_on;

// 记录执行顺序与并发峰值：用来验证 strand 的串行性与 FIFO 顺序。
struct Observations {
  std::mutex mutex;
  std::condition_variable cv;
  std::vector<int> order;
  std::atomic<int> in_flight{0};
  std::atomic<int> max_in_flight{0};

  void record(int index) {
    const int current = in_flight.fetch_add(1, std::memory_order_acq_rel) + 1;
    int observed = max_in_flight.load(std::memory_order_relaxed);
    while (current > observed &&
           !max_in_flight.compare_exchange_weak(observed, current, std::memory_order_relaxed)) {
    }

    {
      std::lock_guard<std::mutex> lock(mutex);
      order.push_back(index);
    }
    // 让"若真并发则必然重叠"的窗口足够宽。
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    in_flight.fetch_sub(1, std::memory_order_acq_rel);
    cv.notify_all();
  }

  bool wait_for_count(std::size_t expected, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex);
    return cv.wait_for(lock, timeout, [this, expected] { return order.size() == expected; });
  }
};

Task<void> tracked_work(std::shared_ptr<Observations> observations, int index) {
  observations->record(index);
  co_return;
}

Task<void> post_tracked_work(SerialExecutor& strand, std::shared_ptr<Observations> observations,
                             int count) {
  // 每个任务自己向 strand 投递下一个任务，确保投递顺序就是执行顺序。
  for (int index = 0; index < count; ++index) {
    dispatch_on(strand, tracked_work(observations, index));
  }
  co_return;
}

Task<int> compute_on_pool(ThreadPoolExecutor& pool) {
  co_await schedule_on(pool);
  co_return 42;
}

Task<bool> awaits_child_on_strand(SerialExecutor& strand, ThreadPoolExecutor& pool) {
  co_await schedule_on(strand);
  const int value = co_await await_on(strand, compute_on_pool(pool));
  co_return strand.is_current() && value == 42;
}

Task<int> value_on_pool(ThreadPoolExecutor& pool, int value) {
  co_await schedule_on(pool);
  co_return value;
}

Task<bool> joins_on_strand(SerialExecutor& strand, ThreadPoolExecutor& pool) {
  co_await schedule_on(strand);

  std::vector<Task<int>> tasks;
  tasks.push_back(value_on_pool(pool, 1));
  tasks.push_back(value_on_pool(pool, 2));
  tasks.push_back(value_on_pool(pool, 3));

  const std::vector<int> values = co_await when_all_on(strand, std::move(tasks));
  co_return strand.is_current() && values.size() == 3 && values[0] == 1 && values[2] == 3;
}

}  // namespace

TEST(SerialExecutor, PreservesOrderAndNeverOverlaps) {
  auto observations = std::make_shared<Observations>();
  const std::size_t frames_before = mediaflow::core::detail::live_coroutine_frames();
  {
    ThreadPoolExecutor pool(4);
    SerialExecutor strand(pool);

    for (int index = 0; index < 8; ++index) {
      strand.post(tracked_work(observations, index).to_dispatch().handle);
    }

    EXPECT_TRUE(observations->wait_for_count(8, std::chrono::seconds(5)));
    EXPECT_EQ(observations->max_in_flight.load(std::memory_order_relaxed), 1);
    ASSERT_EQ(observations->order.size(), static_cast<std::size_t>(8));
    for (std::size_t index = 0; index < observations->order.size(); ++index) {
      EXPECT_EQ(observations->order[index], static_cast<int>(index));
    }
  }
  // 池已排空并 join，任务帧与 to_dispatch 驱动帧都应完成自毁。
  EXPECT_EQ(mediaflow::core::detail::live_coroutine_frames(), frames_before);
}

TEST(SerialExecutor, StrandsSharePoolIndependently) {
  ThreadPoolExecutor pool(4);
  SerialExecutor first(pool);
  SerialExecutor second(pool);
  auto first_observations = std::make_shared<Observations>();
  auto second_observations = std::make_shared<Observations>();

  mediaflow::test::wait_on(first, post_tracked_work(first, first_observations, 4));
  mediaflow::test::wait_on(second, post_tracked_work(second, second_observations, 4));

  EXPECT_TRUE(first_observations->wait_for_count(4, std::chrono::seconds(5)));
  EXPECT_TRUE(second_observations->wait_for_count(4, std::chrono::seconds(5)));
  EXPECT_EQ(first_observations->max_in_flight.load(std::memory_order_relaxed), 1);
  EXPECT_EQ(second_observations->max_in_flight.load(std::memory_order_relaxed), 1);
  for (int index = 0; index < 4; ++index) {
    const auto position = static_cast<std::size_t>(index);
    ASSERT_TRUE(position < first_observations->order.size());
    ASSERT_TRUE(position < second_observations->order.size());
    EXPECT_EQ(first_observations->order[position], index);
    EXPECT_EQ(second_observations->order[position], index);
  }
}

TEST(SerialExecutor, TaskResumesOnOwnerStrand) {
  ThreadPoolExecutor pool(2);
  SerialExecutor strand(pool);

  EXPECT_TRUE(mediaflow::test::wait_on(strand, awaits_child_on_strand(strand, pool)));
}

TEST(SerialExecutor, WhenAllJoinsBackToStrand) {
  ThreadPoolExecutor pool(2);
  SerialExecutor strand(pool);

  EXPECT_TRUE(mediaflow::test::wait_on(strand, joins_on_strand(strand, pool)));
}
