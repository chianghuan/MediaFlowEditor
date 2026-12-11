// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/runtime/buffer_pool.hpp"

#include <cstdlib>
#include <new>

namespace mediaflow::core {

namespace {

void* allocate_uninitialized(std::size_t bytes) {
  if (bytes == 0) {
    bytes = 1;
  }
  if (void* memory = std::malloc(bytes)) {
    return memory;
  }
  throw std::bad_alloc();
}

}  // namespace

BufferTraits byte_buffer_traits(std::size_t bytes) {
  BufferTraits traits;
  traits.payload_size = bytes;
  traits.create = [bytes] { return allocate_uninitialized(bytes); };
  traits.destroy = [](void* memory) { std::free(memory); };
  return traits;
}

BufferHandle::BufferHandle(detail::BufferSlot* slot) noexcept : slot_(slot) {
  if (slot_ != nullptr) {
    // 取得一个新引用：空闲槽位 refs==0，抬到 1；与拷贝路径共用同一条加法路径。
    slot_->refs.fetch_add(1, std::memory_order_relaxed);
  }
}

BufferHandle::BufferHandle(const BufferHandle& other) noexcept : slot_(other.slot_) {
  if (slot_ != nullptr) {
    slot_->refs.fetch_add(1, std::memory_order_relaxed);
  }
}

BufferHandle& BufferHandle::operator=(const BufferHandle& other) noexcept {
  if (this != &other) {
    if (other.slot_ != nullptr) {
      other.slot_->refs.fetch_add(1, std::memory_order_relaxed);
    }
    release_current();
    slot_ = other.slot_;
  }
  return *this;
}

BufferHandle::BufferHandle(BufferHandle&& other) noexcept
    : slot_(std::exchange(other.slot_, nullptr)) {}

BufferHandle& BufferHandle::operator=(BufferHandle&& other) noexcept {
  if (this != &other) {
    release_current();
    slot_ = std::exchange(other.slot_, nullptr);
  }
  return *this;
}

BufferHandle::~BufferHandle() noexcept {
  release_current();
}

void* BufferHandle::data() const noexcept {
  return slot_ != nullptr ? slot_->payload : nullptr;
}

std::size_t BufferHandle::size() const noexcept {
  return slot_ != nullptr && slot_->owner != nullptr ? slot_->owner->traits_.payload_size : 0;
}

void BufferHandle::reset() noexcept {
  release_current();
}

void BufferHandle::release_current() noexcept {
  detail::BufferSlot* slot = std::exchange(slot_, nullptr);
  if (slot == nullptr) {
    return;
  }
  // acq_rel：释放侧保证先前的载荷写入对下一个复用者可见。
  if (slot->refs.fetch_sub(1, std::memory_order_acq_rel) == 1 && slot->owner != nullptr) {
    slot->owner->release(*slot);
  }
}

FrameBufferPool::FrameBufferPool(BufferTraits traits, std::size_t max_retained)
    : traits_(std::move(traits)), max_retained_(max_retained) {}

FrameBufferPool::~FrameBufferPool() {
  // 池析构时必须已无在外引用；销毁全部空闲槽位与其载荷。
  detail::BufferSlot* slot = free_head_;
  while (slot != nullptr) {
    detail::BufferSlot* next = slot->next;
    if (slot->payload != nullptr && traits_.destroy) {
      traits_.destroy(slot->payload);
    }
    std::free(slot);
    slot = next;
  }
  free_head_ = nullptr;
}

BufferHandle FrameBufferPool::acquire() {
  acquired_.fetch_add(1, std::memory_order_relaxed);

  detail::BufferSlot* slot = nullptr;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (free_head_ != nullptr) {
      slot = free_head_;
      free_head_ = slot->next;
      slot->next = nullptr;
      --retained_;
    }
  }

  if (slot != nullptr) {
    // 命中池：零堆分配。释放侧 fetch_sub==1 已保证此槽位无其他引用（refs==0），
    // 由句柄构造抬回 1。锁序保证载荷写入对复用者可见。
    live_.fetch_add(1, std::memory_order_relaxed);
    return BufferHandle(slot);
  }

  // 未命中：真实创建载荷与槽位（慢路径）。
  void* payload = traits_.create ? traits_.create() : nullptr;
  if (payload == nullptr) {
    return BufferHandle();  // 创建失败：返回无效句柄，不分配槽位
  }

  auto* slot_memory = static_cast<detail::BufferSlot*>(allocate_uninitialized(sizeof(detail::BufferSlot)));
  slot = new (slot_memory) detail::BufferSlot{};
  slot->owner = this;
  slot->payload = payload;

  fabricated_.fetch_add(1, std::memory_order_relaxed);
  live_.fetch_add(1, std::memory_order_relaxed);
  return BufferHandle(slot);
}

void FrameBufferPool::release(detail::BufferSlot& slot) noexcept {
  recycled_.fetch_add(1, std::memory_order_relaxed);
  live_.fetch_sub(1, std::memory_order_relaxed);

  // 归还前在锁外清理载荷持有的上游引用，防止空闲槽位滞留内存或反向钉住上游帧池。
  if (slot.payload != nullptr && traits_.reset) {
    traits_.reset(slot.payload);
  }

  bool retained = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (retained_ < max_retained_) {
      slot.next = free_head_;
      free_head_ = &slot;
      ++retained_;
      retained = true;
    }
  }

  if (!retained) {
    // 超出保留上限：真实销毁载荷与槽位，内存峰值有界。
    destroyed_.fetch_add(1, std::memory_order_relaxed);
    if (slot.payload != nullptr && traits_.destroy) {
      traits_.destroy(slot.payload);
      slot.payload = nullptr;
    }
    std::free(&slot);
  }
}

std::size_t FrameBufferPool::retained_count() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return retained_;
}

std::size_t FrameBufferPool::live_count() const noexcept {
  return live_.load(std::memory_order_relaxed);
}

std::size_t FrameBufferPool::acquired_count() const noexcept {
  return acquired_.load(std::memory_order_relaxed);
}

std::size_t FrameBufferPool::fabricated_count() const noexcept {
  return fabricated_.load(std::memory_order_relaxed);
}

std::size_t FrameBufferPool::recycled_count() const noexcept {
  return recycled_.load(std::memory_order_relaxed);
}

std::size_t FrameBufferPool::destroyed_count() const noexcept {
  return destroyed_.load(std::memory_order_relaxed);
}

}  // namespace mediaflow::core
