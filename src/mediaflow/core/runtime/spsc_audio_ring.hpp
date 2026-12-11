// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 无锁单生产者单消费者（SPSC）交错 float32 音频环形缓冲。
//
// 线程契约：
// - 生产者（AudioPipeline 预渲染线程）：仅调用 write()；
// - 消费者（IAudioOutput 硬件设备回调线程）：仅调用 read_or_silence()，
//   严格无锁、无堆分配、无阻塞等待；
// - 控制面（stop / seek barrier 期间，确保生产者已停顿且设备未读或 epoch 隔离）：
//   调用 set_epoch() / reset()。

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace mediaflow::core {

class SpscAudioRingBuffer {
 public:
  // capacity_frames 为最多可缓冲的帧数（每帧包含 channel_count 个 float 样本）。
  SpscAudioRingBuffer(std::size_t capacity_frames, std::uint32_t channel_count);

  SpscAudioRingBuffer(const SpscAudioRingBuffer&) = delete;
  SpscAudioRingBuffer& operator=(const SpscAudioRingBuffer&) = delete;

  // 生产者写入交错 float32 样本；仅当 epoch 与当前有效代次一致时写入。
  // 返回实际写入的帧数（空间不足时返回部分写入帧数，绝不阻塞）。
  std::size_t write(std::span<const float> interleaved_in, std::uint64_t epoch) noexcept;

  // 设备回调线程读取交错 float32 样本填满 interleaved_out：
  // - 回调期间若缓冲不足（欠载）或正在重置，尾部不足部分填 0.0f 并递增 underruns；
  // - 实际从缓冲读出的有效非静音帧数累加到 played_frames，供 AudioMediaClock 推算时间。
  // 返回本次从环缓实际消费的有效帧数（其余已填静音）。
  std::size_t read_or_silence(std::span<float> interleaved_out) noexcept;

  // 控制面发布新代次并清空缓冲（先抬 epoch 使回调填静音，再复位读写指针）。
  // 需在生产者已停顿后调用（或仅改变 epoch 立即令旧样本失效）。
  void set_epoch(std::uint64_t epoch) noexcept;
  void reset(std::uint64_t epoch) noexcept;

  std::size_t capacity_frames() const noexcept { return capacity_frames_; }
  std::uint32_t channel_count() const noexcept { return channel_count_; }
  std::size_t readable_frames() const noexcept;
  std::size_t writable_frames() const noexcept;

  std::uint64_t epoch() const noexcept { return epoch_.load(std::memory_order_acquire); }
  std::uint64_t played_frames() const noexcept {
    return played_frames_.load(std::memory_order_acquire);
  }
  std::uint64_t underruns() const noexcept { return underruns_.load(std::memory_order_acquire); }
  std::uint64_t callback_count() const noexcept {
    return callbacks_.load(std::memory_order_acquire);
  }

 private:
  std::size_t capacity_frames_ = 0;
  std::uint32_t channel_count_ = 0;
  std::vector<float> storage_;

  // 使用单调递增的绝对帧序号（不回绕取模存状态），彻底消除满/空歧义。
  std::atomic<std::uint64_t> read_pos_{0};
  std::atomic<std::uint64_t> write_pos_{0};
  std::atomic<std::uint64_t> epoch_{0};
  std::atomic<bool> resetting_{false};

  std::atomic<std::uint64_t> played_frames_{0};
  std::atomic<std::uint64_t> underruns_{0};
  std::atomic<std::uint64_t> callbacks_{0};
};

}  // namespace mediaflow::core
