// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/cancellation.hpp"
#include "mediaflow/core/coroutine/detached.hpp"
#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/coroutine/when_all.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::CancellationSource;
using mediaflow::core::Task;
using mediaflow::core::when_all;

Task<int> add(int lhs, int rhs) { co_return lhs + rhs; }

Task<void> set_flag(bool& flag) {
  flag = true;
  co_return;
}

Task<int> nested_add(int lhs, int rhs) {
  int sum = co_await add(lhs, rhs);
  co_return sum * 2;
}

Task<bool> wait_for_cancel(mediaflow::core::CancellationToken token) {
  co_await token.when_cancelled();
  co_return token.is_cancelled();
}

Task<int> record(int value, std::vector<int>& log) {
  log.push_back(value);
  co_return value * 10;
}

}  // namespace

TEST(CoroutineTask, ReturnsValue) {
  EXPECT_EQ(mediaflow::core::sync_wait(add(2, 3)), 5);
}

TEST(CoroutineTask, IsLazyUntilAwaited) {
  bool flag = false;
  auto task = set_flag(flag);
  EXPECT_FALSE(flag);

  mediaflow::core::sync_wait(std::move(task));
  EXPECT_TRUE(flag);
}

TEST(CoroutineTask, SpawnStartsImmediately) {
  bool flag = false;
  mediaflow::core::spawn(set_flag(flag));
  EXPECT_TRUE(flag);
}

TEST(CoroutineTask, DestroyedWithoutAwaitNeverRuns) {
  bool flag = false;
  {
    auto task = set_flag(flag);
    (void)task;
  }
  EXPECT_FALSE(flag);
}

TEST(CoroutineTask, AwaitsNestedTask) {
  EXPECT_EQ(mediaflow::core::sync_wait(nested_add(4, 5)), 18);
}

TEST(CoroutineTask, CancelledTokenCompletesImmediately) {
  CancellationSource source;
  source.cancel();

  EXPECT_TRUE(mediaflow::core::sync_wait(wait_for_cancel(source.token())));
}

TEST(CoroutineTask, SuspendThenCancelResumesWaiter) {
  CancellationSource source;
  auto task = wait_for_cancel(source.token());
  auto handle = task.release();

  handle.resume();
  EXPECT_FALSE(handle.done());

  source.cancel();
  EXPECT_TRUE(handle.done());
  EXPECT_TRUE(handle.promise().result());

  handle.destroy();
}

TEST(CoroutineTask, WhenAllCollectsResultsInIndexOrder) {
  std::vector<int> log;
  std::vector<Task<int>> tasks;
  tasks.push_back(record(1, log));
  tasks.push_back(record(2, log));
  tasks.push_back(record(3, log));

  std::vector<int> results = mediaflow::core::sync_wait(when_all(std::move(tasks)));

  ASSERT_EQ(results.size(), static_cast<std::size_t>(3));
  EXPECT_EQ(results[0], 10);
  EXPECT_EQ(results[1], 20);
  EXPECT_EQ(results[2], 30);
  EXPECT_EQ(log.size(), static_cast<std::size_t>(3));
}

TEST(CoroutineTask, WhenAllWithEmptyInputCompletesImmediately) {
  std::vector<Task<int>> tasks;
  std::vector<int> results = mediaflow::core::sync_wait(when_all(std::move(tasks)));

  EXPECT_TRUE(results.empty());
}
