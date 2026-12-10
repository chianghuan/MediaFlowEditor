// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <utility>

#include "mediaflow/core/coroutine/detached.hpp"
#include "mediaflow/core/coroutine/frame_allocator.hpp"
#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/executor/local_serial_queue.hpp"
#include "support/test_framework.hpp"

// 全局替换 operator new/delete 以便统计堆分配次数。
// 只在计数窗口内累加，行为与默认实现一致（malloc/free）。
namespace {

std::atomic<bool> g_counting{false};
std::atomic<std::size_t> g_heap_allocations{0};

void begin_counting() {
  g_heap_allocations.store(0, std::memory_order_relaxed);
  g_counting.store(true, std::memory_order_relaxed);
}

std::size_t end_counting() {
  g_counting.store(false, std::memory_order_relaxed);
  return g_heap_allocations.load(std::memory_order_relaxed);
}

void* counted_allocate(std::size_t size) {
  if (g_counting.load(std::memory_order_relaxed)) {
    g_heap_allocations.fetch_add(1, std::memory_order_relaxed);
  }
  void* memory = std::malloc(size);
  if (memory == nullptr) {
    throw std::bad_alloc();
  }
  return memory;
}

}  // namespace

void* operator new(std::size_t size) {
  return counted_allocate(size);
}

void operator delete(void* memory) noexcept {
  std::free(memory);
}

void operator delete(void* memory, std::size_t) noexcept {
  std::free(memory);
}

void* operator new[](std::size_t size) {
  return counted_allocate(size);
}

void operator delete[](void* memory) noexcept {
  std::free(memory);
}

void operator delete[](void* memory, std::size_t) noexcept {
  std::free(memory);
}

namespace {

using mediaflow::core::CoroutineFramePool;
using mediaflow::core::FramePoolScope;
using mediaflow::core::Task;
using mediaflow::core::sync_wait;
using mediaflow::core::detail::SpawnedCoroutine;

Task<int> leaf(int value) {
  co_return value * 2;
}

Task<int> chained(int value) {
  const int inner = co_await leaf(value);
  co_return inner + 1;
}

SpawnedCoroutine spawned_noop() {
  co_return;
}

}  // namespace

TEST(FrameAllocator, SteadyStateHasNoHeapAllocations) {
  CoroutineFramePool pool;

  // 预热：让池与内部空闲链表完成首次分配。
  for (int round = 0; round < 16; ++round) {
    FramePoolScope scope(pool);
    auto task = chained(round);
    EXPECT_EQ(sync_wait(std::move(task)), round * 2 + 1);
  }

  const std::size_t heap_before = pool.heap_allocation_count();

  begin_counting();
  for (int round = 0; round < 64; ++round) {
    FramePoolScope scope(pool);
    auto task = chained(round);
    EXPECT_EQ(sync_wait(std::move(task)), round * 2 + 1);
  }
  const std::size_t measured = end_counting();

  EXPECT_EQ(measured, static_cast<std::size_t>(0));
  EXPECT_EQ(pool.heap_allocation_count(), heap_before);
  EXPECT_TRUE(pool.pooled_allocation_count() >= static_cast<std::size_t>(64));
}

TEST(FrameAllocator, SpawnedRunnerFramesArePooled) {
  CoroutineFramePool pool;

  for (int round = 0; round < 16; ++round) {
    FramePoolScope scope(pool);
    spawned_noop();
  }

  begin_counting();
  for (int round = 0; round < 64; ++round) {
    FramePoolScope scope(pool);
    spawned_noop();
  }
  EXPECT_EQ(end_counting(), static_cast<std::size_t>(0));
}

TEST(FrameAllocator, FallsBackToHeapWithoutScope) {
  begin_counting();
  auto task = leaf(3);
  EXPECT_EQ(sync_wait(std::move(task)), 6);
  EXPECT_TRUE(end_counting() >= static_cast<std::size_t>(1));
}

TEST(FrameAllocator, FramesCanBeDestroyedOnAnotherThread) {
  CoroutineFramePool pool;
  mediaflow::core::LocalSerialQueue worker;

  {
    FramePoolScope scope(pool);
    auto task = leaf(5);
    auto frame = task.release();

    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;

    worker.dispatch([&] {
      frame.resume();
      frame.destroy();
      std::lock_guard<std::mutex> lock(mutex);
      done = true;
      cv.notify_all();
    });

    std::unique_lock<std::mutex> lock(mutex);
    EXPECT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return done; }));
  }

  // 帧由 worker 线程归还，仍应进入池中而不是漏掉。
  EXPECT_TRUE(pool.retained_block_count() >= static_cast<std::size_t>(1));
}
