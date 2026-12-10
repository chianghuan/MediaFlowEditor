// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 按 token 池化的协程帧分配器。
//
// 用法：在一个 token 的处理作用域内构造 FramePoolScope，
// 作用域内创建的协程帧从 pool 取用；帧销毁时归还 pool 复用，
// 因此稳态下不再触发堆分配（design D15）。
//
// 线程模型：允许跨线程归还（每个 size class 内部加锁），
// 所以"在 A 执行器创建、在 B 执行器销毁"的帧也能安全回收。

#include <atomic>
#include <cstddef>
#include <mutex>

namespace mediaflow::core {

class CoroutineFramePool {
 public:
  static constexpr std::size_t kMinBlockSize = 256;
  static constexpr std::size_t kMaxBlockSize = 4096;
  static constexpr std::size_t kClassCount = 5;  // 256 / 512 / 1024 / 2048 / 4096
  static constexpr std::size_t kMaxRetainedPerClass = 64;

  explicit CoroutineFramePool(std::size_t max_blocks_per_class = 64) noexcept;

  ~CoroutineFramePool();

  CoroutineFramePool(const CoroutineFramePool&) = delete;
  CoroutineFramePool& operator=(const CoroutineFramePool&) = delete;

  // 内部接口：由 coroutine frame 的 operator new/delete 调用。
  void* allocate(std::size_t frame_size);
  void deallocate(void* block) noexcept;

  // 统计（测试与诊断用）：真实走堆的次数 / 命中池的次数。
  std::size_t heap_allocation_count() const noexcept {
    return heap_allocations_.load(std::memory_order_relaxed);
  }

  std::size_t pooled_allocation_count() const noexcept {
    return pooled_allocations_.load(std::memory_order_relaxed);
  }

  // 当前池中保留的块数。
  std::size_t retained_block_count() const;

 private:
  struct SizeClass {
    mutable std::mutex mutex;
    void* blocks[kMaxRetainedPerClass]{};
    std::size_t count = 0;
  };

  static std::size_t class_index(std::size_t block_size) noexcept;

  SizeClass classes_[kClassCount];
  std::size_t max_blocks_per_class_;
  std::atomic<std::size_t> heap_allocations_{0};
  std::atomic<std::size_t> pooled_allocations_{0};
};

// 在作用域内绑定当前线程的帧分配池。
class FramePoolScope {
 public:
  explicit FramePoolScope(CoroutineFramePool& pool) noexcept;
  ~FramePoolScope();

  FramePoolScope(const FramePoolScope&) = delete;
  FramePoolScope& operator=(const FramePoolScope&) = delete;

 private:
  CoroutineFramePool* previous_;
};

namespace detail {

// 无池时回退到全局分配；两种情况都带内部头，释放路径统一。
void* allocate_coroutine_frame(std::size_t frame_size);

void deallocate_coroutine_frame(void* block) noexcept;

// 诊断用：当前通过上述分配器创建、尚未销毁的协程帧数。
std::size_t live_coroutine_frames() noexcept;

}  // namespace detail

}  // namespace mediaflow::core
