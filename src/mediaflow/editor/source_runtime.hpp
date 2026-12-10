// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 按 SourceId 管理唯一容器读取器（design D3）。
//
// 约束：
// 1. 同一播放会话内，同一 SourceId 只对应一个读取器和一条文件读取位置；
//    多条轨道引用同一素材时复用同一个 SourceRuntime。
// 2. 本头不暴露 libav 类型：生产实现由 ffmpeg::MultiStreamReader 适配注入，
//    测试可注入计数/可控读取器。
// 3. 生命周期：Registry 必须先于所有消费者阶段销毁。VideoFlow::shutdown 先拆阶段
//    并收束预读 IO，再关闭 Source。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>

#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/request.hpp"
#include "mediaflow/editor/source_gate.hpp"
#include "mediaflow/ffmpeg/encoded_packet.hpp"
#include "mediaflow/ffmpeg/multi_stream_reader.hpp"

namespace mediaflow::editor {

// 容器读取器契约：物理读取与定位的串行事务由后续 SourceGate 编排（design D4），
// 本接口只描述读取器能力，便于测试注入可控实现。
class SourceReader {
 public:
  virtual ~SourceReader() = default;

  virtual core::Expected<ffmpeg::ContainerInfo> open(const std::string& path) = 0;
  virtual void close() noexcept = 0;
  virtual const ffmpeg::ContainerInfo& info() const noexcept = 0;

  // 取指定类别的下一个压缩包；读完返回 container_eof。
  virtual core::Task<core::Expected<ffmpeg::EncodedPacket>> next_packet(
      ffmpeg::StreamKind kind) = 0;
  // 定位到不晚于 timeline_ts 的关键帧。
  virtual core::Status seek(std::chrono::nanoseconds timeline_ts) = 0;
  // 丢弃尚未消费的包，下一包从当前位置继续。
  virtual core::Status flush() = 0;
  // seek/flush 后递增，用于识别旧一代的包。
  virtual std::uint64_t epoch() const noexcept = 0;
  // 打断在途阻塞读：置位后阻塞中的容器读立即以 cancelled 返回（design D4）。
  virtual void abort_reads(bool abort) noexcept = 0;
};

// 单个 Source 的读取实例：独占读取器并记录打开状态。
class SourceRuntime {
 public:
  SourceRuntime(core::SourceId id, std::string path, std::unique_ptr<SourceReader> reader);
  ~SourceRuntime();

  SourceRuntime(const SourceRuntime&) = delete;
  SourceRuntime& operator=(const SourceRuntime&) = delete;

  core::SourceId id() const noexcept { return id_; }
  const std::string& path() const noexcept { return path_; }
  bool is_open() const noexcept { return open_; }

  // 打开读取器；已打开时直接返回成功。失败保持未打开状态。
  core::Status open();
  void close() noexcept;

  // 容器元信息；仅在打开成功后有意义。
  const ffmpeg::ContainerInfo& info() const noexcept { return reader_->info(); }

  SourceReader& reader() noexcept { return *reader_; }

  // 该 Source 唯一的串行事务门控：所有消费者共用同一条物理读取位置。
  SourceGate& gate() noexcept { return gate_; }

 private:
  core::SourceId id_;
  std::string path_;
  std::unique_ptr<SourceReader> reader_;
  SourceGate gate_;
  bool open_ = false;
};

// 打开一个 Source 时的会话需求：订阅哪些流、允许多少缓冲。
struct SourceOpenOptions {
  // 订阅的流类别掩码（1 << StreamKind）。未订阅的流在容器层丢弃。
  std::uint32_t kinds = 0x0FU;
  // 读取器队列硬上限；超限时读取返回 not_ready 并由上游背压。
  std::size_t memory_budget = 64U * 1024U * 1024U;
};

// 读取器工厂：空工厂使用 ffmpeg::MultiStreamReader 的生产适配实现。
using SourceReaderFactory =
    std::function<std::unique_ptr<SourceReader>(const SourceOpenOptions& options)>;

struct SourceRuntimeStats {
  std::uint64_t opens = 0;
  std::uint64_t closes = 0;
};

class SourceRuntimeRegistry {
 public:
  explicit SourceRuntimeRegistry(SourceReaderFactory factory = {});
  ~SourceRuntimeRegistry();

  SourceRuntimeRegistry(const SourceRuntimeRegistry&) = delete;
  SourceRuntimeRegistry& operator=(const SourceRuntimeRegistry&) = delete;

  // 按 SourceId 打开或复用唯一 SourceRuntime；失败不留下半初始化条目。
  // 已打开时直接返回既有实例，options 只对首次打开生效。
  core::Expected<SourceRuntime*> acquire(core::SourceId id, const std::string& path,
                                         const SourceOpenOptions& options = {});

  SourceRuntime* find(core::SourceId id) noexcept;
  const SourceRuntime* find(core::SourceId id) const noexcept;

  // 关闭并移除指定 Source；不存在时为空操作。
  void close(core::SourceId id) noexcept;
  void close_all() noexcept;

  std::size_t size() const noexcept { return runtimes_.size(); }
  const SourceRuntimeStats& stats() const noexcept { return stats_; }

 private:
  SourceReaderFactory factory_;
  // 节点地址稳定：TrackRuntime 持有指向 SourceRuntime 的引用。
  std::map<core::SourceId, std::unique_ptr<SourceRuntime>> runtimes_;
  SourceRuntimeStats stats_;
};

}  // namespace mediaflow::editor
