// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 导出输出阶段（design D5/D13）。
//
// 导出窗口由准入容量决定：同一窗口内的 token 完成顺序可能乱序。汇点按
// token.context.id 递增提交，只有连续前缀全部到齐才写出，因此对提交端可见的时间戳
// 严格递增；未提交帧的数量不超过窗口深度 D，不需要额外的全帧重排缓冲。
//
// epoch 在单次导出行内必须保持不变：任何不同的 epoch 都视为另一次运行的
// token，直接丢弃，不清队列也不重置基线。
//
// 断点续导由显式 resume 完成：检查点 = 下一个待提交 id + 已提交的最后时间戳。
// abort 只丢弃未提交窗口（它们会被重新渲染），保留检查点；恢复时用 resume
// 续上序号与时间戳下界，保证跨运行严格递增。abort/resume 都必须在汇点所属
// 执行器上调用。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string_view>

#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/runtime/frame_output.hpp"
#include "mediaflow/core/runtime/video_stage.hpp"

namespace mediaflow::core {

class ExportSinkStage final : public VideoStage {
 public:
  // CFR 导出时，无帧的 token（missing / no_material / end_of_stream）用它合成一张
  // 透明帧，保证输出帧数与时间线时长严格一致。未设置时无帧 token 原样返回。
  using TransparentFrameFactory = std::function<FrameRef()>;

  ExportSinkStage(std::string_view name, Executor& executor, IFrameCommitter& committer,
                  TokenId first_token_id = 0,
                  std::chrono::nanoseconds last_committed_ts = std::chrono::nanoseconds::zero(),
                  bool has_committed = false,
                  TransparentFrameFactory transparent_frame = {});

  std::size_t committed() const noexcept { return committed_; }
  std::size_t pending() const noexcept { return pending_.size(); }
  bool aborted() const noexcept { return aborted_; }

  // 检查点：下一个待提交 id、已提交的最后时间戳。可在 abort 之后读取并持久化。
  TokenId next_token_id() const noexcept { return next_id_; }
  std::chrono::nanoseconds last_committed_ts() const noexcept { return last_committed_ts_; }
  bool has_committed() const noexcept { return has_committed_; }

  // 中止导出：丢弃全部待提交帧，后续 token 一律返回 cancelled。保留检查点。
  // 必须在汇点所属执行器上调用（与 on_execute 串行），避免与 pending_ 竞争。
  void abort() noexcept;

  // 从检查点继续：清空 pending、解除 abort，并接续序号与时间戳下界。
  // 恢复后首个 token 的 timeline_ts 必须严格大于 last_committed_ts。
  void resume(TokenId next_token_id, std::chrono::nanoseconds last_committed_ts,
              bool has_committed = true) noexcept;

  // 直接消费已算出的上游帧结果（供 RenderPlan 直线管线使用，不依赖 BasicFlow / inputs_）。
  Task<VideoResult> consume(const VideoToken& token, VideoResult upstream);

 protected:
  Task<VideoResult> on_execute(const VideoToken& token) override;

 private:
  struct PendingFrame {
    VideoToken token;
    FrameRef frame;
  };

  // 提交所有已到齐的连续前缀；返回首个错误。
  Status commit_ready();
  VideoResult consume_on_executor(const VideoToken& token, VideoResult upstream);

  IFrameCommitter& committer_;
  TransparentFrameFactory transparent_frame_;
  std::map<TokenId, PendingFrame> pending_;
  TokenId next_id_ = 0;
  std::chrono::nanoseconds last_committed_ts_{0};
  bool has_committed_ = false;
  std::uint64_t epoch_ = 0;
  bool epoch_initialized_ = false;
  bool aborted_ = false;
  std::size_t committed_ = 0;
};

}  // namespace mediaflow::core
