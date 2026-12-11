// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 异步包预读（design: IO 与解码并行）。
//
// 背景：网络文件源（WiFi 近场点对点）单次容器读取可达数十毫秒。若解码线程同步取包，
// 硬件解码单元会在等 IO 时完全空转。因此容器读取固定在独立 IO 执行器上执行，
// 解码线程只从有界缓存取包；取空时才让出协程等待，取到即继续解码——IO 与解码重叠。
//
// 契约：
// 1. 所有 IEncodedPacketSource 调用只发生在 io_executor 上（必须是串行 strand）；
//    缓存只在锁内访问，跨线程交接走 CallbackAwaiter。
// 2. 缓存按解码顺序 FIFO，容量由 capacity 限定，构成内存上界与背压。
// 3. seek/flush 递增代次号：此前发出的在途读结果一律作废；seek 期间不再补充预读，
//    完成后从新位置重新填满缓存。
// 4. 单消费者：一个预读器只服务一个 ClipDemuxer（对应一个解码会话）。
// 5. 生命周期：预读器与其 source、执行器必须由装配层保证先后销毁；析构只置停止标志，
//    不等待在途读（避免在 IO 线程上析构时自锁）。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>

#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/core/executor/executor.hpp"
#include "mediaflow/core/runtime/cancel_view.hpp"
#include "mediaflow/pipeline/packet_source.hpp"

namespace mediaflow::pipeline {

class PacketPrefetcher {
 public:
  struct Config {
    hal::StreamKind kind = hal::StreamKind::video;
    // 缓存包数上界；同时也是预读深度与内存上界。
    std::size_t capacity = 8;
    // 读取事务上下文（消费者 + 代次）；代次由 set_epoch 更新。
    SourceReadContext context{};
  };

  PacketPrefetcher(IEncodedPacketSource& source, core::Executor& io_executor,
                   core::Executor& consumer_executor, Config config);
  ~PacketPrefetcher();

  PacketPrefetcher(const PacketPrefetcher&) = delete;
  PacketPrefetcher& operator=(const PacketPrefetcher&) = delete;

  // 取下一包（解码顺序）。缓存为空时挂起协程，恢复发生在 consumer_executor 上。
  // 可选传入 CancelView 与 token 代次，便于在入口与唤醒检查点及时响应硬取消。
  core::Task<core::Expected<SourcePacket>> next(core::CancelView cancel = {},
                                                std::uint64_t cancel_epoch = 0);

  // 作废在途读、清空缓存，并在 IO 执行器上定位。
  core::Task<core::Status> seek(std::chrono::nanoseconds timeline_ts);

  // 作废在途读、清空缓存，并在 IO 执行器上丢弃源侧未消费的包。
  core::Task<core::Status> flush();

  // 更新读取代次：旧代次的在途读与缓存一律作废（design D4 双重校验）。
  void set_epoch(std::uint64_t epoch);

  // 同 GOP 前向续解：将读取代次推进至新 epoch，解除打断并保留尚未消费的预读缓存。
  void continue_epoch(std::uint64_t epoch);

  // 当前预读器是否保持流连续（无丢包、无 EOF、无错误、无在途 IO），可安全前向续解。
  bool can_continue() const noexcept;

  // barrier 已物理定位后重新武装：清掉旧代次的耗尽/错误状态并补位，
  // 不调用 source（定位由 SourceGate 完成）。
  void restart();

  // 主动打断预读并立即唤醒挂起在 next() 上的消费端协程（使其返回 cancelled）。
  // preserve_cache=true 时仅停止新预读并唤醒等待者，保留已缓存的未消费包供同 GOP 续解判断。
  void abort(bool preserve_cache = false) noexcept;

  // 解除由 abort() 置位的打断状态（供新代次恢复时使用）。
  void clear_abort() noexcept;

  std::size_t cached() const noexcept;
  std::size_t in_flight() const noexcept;

 private:
  struct State;

  // 保证缓存里尽量有 capacity 个包（不持有锁调用）。
  static void arm(const std::shared_ptr<State>& state);

  // 一次容器读；在 IO 执行器上运行，完成后写入缓存并唤醒等待者。
  // 请求时捕获 generation/context，完成时再次校验代次，旧事务不得重新入队。
  static core::Task<void> read_once(std::shared_ptr<State> state, std::uint64_t generation,
                                    SourceReadContext context);

  std::shared_ptr<State> state_;
};

}  // namespace mediaflow::pipeline
