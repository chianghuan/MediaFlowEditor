// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/coroutine/frame_allocator.hpp"

#include <new>

namespace mediaflow::core {

namespace {

// 每个块前面的内部头：记录来源池与块大小，使释放路径无需额外元数据。
struct BlockHeader {
  CoroutineFramePool* pool = nullptr;
  std::size_t block_size = 0;
};

thread_local CoroutineFramePool* current_pool = nullptr;
std::atomic<std::size_t> g_live_coroutine_frames{0};

std::size_t round_up_block(std::size_t needed) noexcept {
  std::size_t size = CoroutineFramePool::kMinBlockSize;
  while (size < needed && size < CoroutineFramePool::kMaxBlockSize) {
    size *= 2;
  }
  return size;
}

}  // namespace

CoroutineFramePool::CoroutineFramePool(std::size_t max_blocks_per_class) noexcept
    : max_blocks_per_class_(max_blocks_per_class < kMaxRetainedPerClass
                                ? max_blocks_per_class
                                : kMaxRetainedPerClass) {}

CoroutineFramePool::~CoroutineFramePool() {
  for (SizeClass& size_class : classes_) {
    std::lock_guard<std::mutex> lock(size_class.mutex);
    for (std::size_t index = 0; index < size_class.count; ++index) {
      ::operator delete(size_class.blocks[index]);
    }
    size_class.count = 0;
  }
}

std::size_t CoroutineFramePool::class_index(std::size_t block_size) noexcept {
  if (block_size < kMinBlockSize || block_size > kMaxBlockSize) {
    return kClassCount;
  }
  std::size_t index = 0;
  std::size_t size = kMinBlockSize;
  while (size < block_size) {
    size *= 2;
    ++index;
  }
  return index < kClassCount ? index : kClassCount;
}

void* CoroutineFramePool::allocate(std::size_t frame_size) {
  const std::size_t needed = sizeof(BlockHeader) + frame_size;
  const std::size_t block_size = round_up_block(needed);
  const std::size_t index = class_index(block_size);

  if (index < kClassCount) {
    SizeClass& size_class = classes_[index];
    void* block = nullptr;
    {
      std::lock_guard<std::mutex> lock(size_class.mutex);
      if (size_class.count > 0) {
        --size_class.count;
        block = size_class.blocks[size_class.count];
      }
    }
    if (block != nullptr) {
      auto* header = static_cast<BlockHeader*>(block);
      header->pool = this;
      header->block_size = block_size;
      pooled_allocations_.fetch_add(1, std::memory_order_relaxed);
      return static_cast<char*>(block) + sizeof(BlockHeader);
    }
  }

  void* block = ::operator new(block_size);
  auto* header = static_cast<BlockHeader*>(block);
  header->pool = this;
  header->block_size = block_size;
  heap_allocations_.fetch_add(1, std::memory_order_relaxed);
  return static_cast<char*>(block) + sizeof(BlockHeader);
}

void CoroutineFramePool::deallocate(void* block) noexcept {
  if (block == nullptr) {
    return;
  }

  auto* header = static_cast<BlockHeader*>(block);
  const std::size_t index = class_index(header->block_size);
  if (index < kClassCount) {
    SizeClass& size_class = classes_[index];
    {
      std::lock_guard<std::mutex> lock(size_class.mutex);
      if (size_class.count < max_blocks_per_class_) {
        size_class.blocks[size_class.count] = block;
        ++size_class.count;
        return;
      }
    }
  }
  ::operator delete(block);
}

std::size_t CoroutineFramePool::retained_block_count() const {
  std::size_t total = 0;
  for (const SizeClass& size_class : classes_) {
    std::lock_guard<std::mutex> lock(size_class.mutex);
    total += size_class.count;
  }
  return total;
}

FramePoolScope::FramePoolScope(CoroutineFramePool& pool) noexcept : previous_(current_pool) {
  current_pool = &pool;
}

FramePoolScope::~FramePoolScope() {
  current_pool = previous_;
}

namespace detail {

void* allocate_coroutine_frame(std::size_t frame_size) {
  void* frame = nullptr;
  if (CoroutineFramePool* pool = current_pool) {
    frame = pool->allocate(frame_size);
  } else {
    // 无池：仍然带头分配，释放路径统一。
    const std::size_t block_size = sizeof(BlockHeader) + frame_size;
    void* block = ::operator new(block_size);
    auto* header = static_cast<BlockHeader*>(block);
    header->pool = nullptr;
    header->block_size = block_size;
    frame = static_cast<char*>(block) + sizeof(BlockHeader);
  }

  g_live_coroutine_frames.fetch_add(1, std::memory_order_relaxed);
  return frame;
}

void deallocate_coroutine_frame(void* frame) noexcept {
  if (frame == nullptr) {
    return;
  }
  g_live_coroutine_frames.fetch_sub(1, std::memory_order_relaxed);
  auto* block = static_cast<void*>(static_cast<char*>(frame) - sizeof(BlockHeader));
  auto* header = static_cast<BlockHeader*>(block);
  if (CoroutineFramePool* pool = header->pool) {
    pool->deallocate(block);
    return;
  }
  ::operator delete(block);
}

std::size_t live_coroutine_frames() noexcept {
  return g_live_coroutine_frames.load(std::memory_order_relaxed);
}

}  // namespace detail

}  // namespace mediaflow::core
