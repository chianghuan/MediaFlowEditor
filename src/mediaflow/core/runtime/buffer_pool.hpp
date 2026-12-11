// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 数据面缓冲的池化存储：通用缓冲句柄（BufferHandle）+ 帧池（FrameBufferPool）。
//
// 设计对应 runtime-frame-graph design D1/D15：
//  - 帧载荷由平台后端通过 BufferTraits 创建（纹理 / CVPixelBuffer / AHardwareBuffer /
//    普通内存），核心层只持有类型擦除指针，不包含任何平台 SDK 头文件。
//  - 句柄采用侵入式原子引用计数；最后一个引用释放时缓冲归还所属池复用，
//    归还可在任意线程发生（帧常在创建它的执行器之外销毁）。
//  - 池保留上限之外的缓冲会被真实销毁，内存峰值有界。

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <utility>

namespace mediaflow::core {

class FrameBufferPool;
class BufferHandle;

namespace detail {

// 池内槽位：一次真实创建对应一个槽位，复用时整体复用（含载荷）。
struct BufferSlot {
  FrameBufferPool* owner = nullptr;
  std::atomic<std::uint32_t> refs{0};
  void* payload = nullptr;
  BufferSlot* next = nullptr;  // 空闲态时串入池的 free list
};

}  // namespace detail

// 通用缓冲句柄：持有对池化缓冲的引用计数所有权。
// 拷贝 = 引用计数 +1；析构 = 引用计数 -1；归零时缓冲归还所属池。
// 载荷类型由创建池的 BufferTraits 约定，经 as<T>() 由知晓类型的后端取用。
class BufferHandle {
 public:
  BufferHandle() noexcept = default;

  BufferHandle(const BufferHandle& other) noexcept;
  BufferHandle& operator=(const BufferHandle& other) noexcept;

  BufferHandle(BufferHandle&& other) noexcept;
  BufferHandle& operator=(BufferHandle&& other) noexcept;

  ~BufferHandle() noexcept;

  bool valid() const noexcept { return slot_ != nullptr; }
  explicit operator bool() const noexcept { return valid(); }

  // 可变访问：仅供生产者在发布（构造 FrameRef）前填充。
  void* data() const noexcept;
  std::size_t size() const noexcept;

  // 类型化访问载荷；T 必须与创建该缓冲的 traits 约定一致。
  template <class T>
  T* as() const noexcept {
    return static_cast<T*>(data());
  }

  void reset() noexcept;

 private:
  friend class FrameBufferPool;

  explicit BufferHandle(detail::BufferSlot* slot) noexcept;

  // 递减引用计数；归零时回调所属池归还槽位。
  void release_current() noexcept;

  detail::BufferSlot* slot_ = nullptr;
};

// 缓冲工厂：由平台后端或测试提供真实存储的创建与销毁。
// create 返回 nullptr 表示创建失败（acquire 将得到无效句柄）。
struct BufferTraits {
  std::function<void*()> create;
  std::function<void(void*)> destroy;
  // 可选：槽位引用归零归还池时触发，用于释放载荷持有的上游引用（如 FrameRef owner），
  // 避免空闲槽位滞留上游池并引发析构序循环。
  std::function<void(void*)> reset;
  // 载荷字节长度；对尺寸不适用（如纹理）的资源可设 0。
  std::size_t payload_size = 0;
};

// 便捷：定长字节数组池的 traits（CPU 侧缓冲）。
BufferTraits byte_buffer_traits(std::size_t bytes);

// 帧池：按资源形态复用缓冲。一个池服务一种载荷形态与尺寸。
class FrameBufferPool {
 public:
  // max_retained：空闲槽位保留上限，超出即销毁，限制峰值内存。
  explicit FrameBufferPool(BufferTraits traits, std::size_t max_retained = 8);
  ~FrameBufferPool();

  FrameBufferPool(const FrameBufferPool&) = delete;
  FrameBufferPool& operator=(const FrameBufferPool&) = delete;

  // 取出一个缓冲：空闲则复用（零堆分配），否则走 traits.create。
  BufferHandle acquire();

  // 统计（测试与诊断用）。
  std::size_t retained_count() const noexcept;    // 池中待复用槽位数
  std::size_t live_count() const noexcept;        // 在外被引用的缓冲数
  std::size_t acquired_count() const noexcept;    // 累计 acquire 次数
  std::size_t fabricated_count() const noexcept;  // 累计真实创建次数
  std::size_t recycled_count() const noexcept;    // 累计归还池次数
  std::size_t destroyed_count() const noexcept;   // 超上限销毁次数

 private:
  friend class BufferHandle;

  // 引用归零后的唯一归还入口；可从任意线程调用。
  void release(detail::BufferSlot& slot) noexcept;

  BufferTraits traits_;
  std::size_t max_retained_;

  mutable std::mutex mutex_;
  detail::BufferSlot* free_head_ = nullptr;  // 空闲槽位单链表
  std::size_t retained_ = 0;

  std::atomic<std::size_t> acquired_{0};
  std::atomic<std::size_t> fabricated_{0};
  std::atomic<std::size_t> recycled_{0};
  std::atomic<std::size_t> destroyed_{0};
  std::atomic<std::size_t> live_{0};
};

}  // namespace mediaflow::core
