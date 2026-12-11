// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 容器读取契约（design: IO 与解码并行 · 时间戳展开与不连续）。
//
// 约束：
// 1. 本接口是「阻塞式」容器读取：具体实现由装配层用 ffmpeg::MediaStreamReader
//    适配，不包含任何 libav 头。所有调用都必须固定在同一个 IO 执行器（strand）上，
//    因为 FFmpeg 的 AVFormatContext 不是线程安全的。
// 2. 输出包按解码顺序（dts），时间戳已由容器层展开为 0 起单调纳秒。
// 3. 读到文件末尾返回 container_eof，属于正常结束而非失败。
// 4. 网络源（WiFi 点对点）上单次读取可能阻塞很久，实现必须支持中断，
//    否则 seek 无法抢占一个卡住的读（见 design 的待办风险项）。

#include <chrono>
#include <cstdint>

#include "mediaflow/core/error.hpp"
#include "mediaflow/hal/encoded_packet.hpp"

namespace mediaflow::pipeline {

// 读取器输出：压缩包 + 连续段标记。
struct SourcePacket {
  hal::EncodedPacket packet;
  // 该包开启新的连续段（时间戳跳变、直播源重启等）。
  bool discontinuity = false;
};

// 一次读取事务的调用方标识：谁在读、属于哪一代。
// 共享 Source 时，门控据此拒绝旧代次事务，并按消费者隔离逻辑游标（design D4）。
struct SourceReadContext {
  std::uint64_t consumer = 0;
  std::uint64_t epoch = 0;
};

class IEncodedPacketSource {
 public:
  virtual ~IEncodedPacketSource() = default;

  // 取下一个包（解码顺序）；读完返回 container_eof。
  // 预算触顶等暂时无法前进的情况返回 not_ready，由调用方背压等待。
  virtual core::Expected<SourcePacket> next(const SourceReadContext& context,
                                            hal::StreamKind kind) = 0;

  // 定位到不晚于 timeline_ts 的关键帧；成功后读取位置进入新段。
  virtual core::Status seek(const SourceReadContext& context,
                            std::chrono::nanoseconds timeline_ts) = 0;

  // 丢弃源侧尚未消费的包，下一包从当前位置继续。
  virtual core::Status flush(const SourceReadContext& context) = 0;
};

}  // namespace mediaflow::pipeline
