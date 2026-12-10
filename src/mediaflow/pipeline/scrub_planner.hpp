// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// scrub 解码策略：在「顺序续解」与「跳关键帧」之间选择，并给出逐帧停止判据。
//
// 本组件不接触解码器、容器与线程：输入是 token（携带实时取消视图与 scrub 提示）、
// 源时间目标、关键帧索引，以及已解出帧的 PTS；输出是本次 token 的解码计划与每帧
// 之后的动作。ScrubDecodeStage 在 demux / decoder 接口定型后只负责执行计划，
// 因此策略可以先单独验证，不需要真解码器。
//
// 规则（docs/scrub.md §5）：
// 1. 慢速不 flush：目标在当前位置前方时，若与当前位置同属一个 GOP（seek 也必须从
//    同一关键帧解起，续解严格更便宜）或距离不超过 max_forward_frames，则继续顺序
//    解码；索引缺失无法判断 GOP 时退回距离判据。
// 2. 跳关键帧：accuracy=keyframe、方向后退，或跨 GOP 且距离超过
//    max_forward_frames 时 flush，并从目标前最近的关键帧
//    重新提交。keyframe 精度解出第一帧即收尾；exact 精度（含后退）继续前向解到目标，
//    不因 mode=keyframe 就把后退请求静默降级成关键帧精度；
// 3. 落点取 at_or_before：当前帧越过目标时返回上一帧，而不是把落点偏后一帧；
//    只有起点本身已越过目标（目标早于首个关键帧、索引缺失）时才只能返回当前帧；
// 4. 精度可降级：exact 允许在 max_decode_frames 内解到目标；预算用尽仍未命中时返回
//    当前帧，并通过 budget_exhausted 与命中目标区分，由调用方标记 accuracy_degraded。
//
// supersede（软过期）不产生新计划：调用方在每帧后按 verdict 返回当前帧，即
// docs/scrub.md §7.4 的「返回已解出的最佳帧」。硬取消不返回任何帧。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "mediaflow/core/runtime/keyframe_index.hpp"
#include "mediaflow/core/runtime/video_token.hpp"

namespace mediaflow::pipeline {

using core::Keyframe;
using core::KeyframeIndex;
using core::VideoToken;

struct ScrubDecodeConfig {
  // 跨 GOP 时顺序续解可接受的最大前向帧数；同 GOP 内不受此限。
  std::size_t max_forward_frames = 12;
  // 单个 token 的解码上限，避免长 GOP 或缺失索引时占死解码器。
  std::size_t max_decode_frames = 120;
  // 用于把时间距离折算成帧数的估计值；非正数按 1ns 处理。
  std::chrono::nanoseconds frame_duration{33'333'333};
};

enum class ScrubSeekMode {
  sequential,  // 不 flush，从当前解码位置继续
  keyframe,    // flush 后从关键帧重新提交
};

struct ScrubPlan {
  ScrubSeekMode mode = ScrubSeekMode::sequential;
  // 跳关键帧必须 reset 解码器；顺序续解不得 flush。
  bool flush = false;
  // 解码起点：顺序模式为当前解码位置，关键帧模式为关键帧 PTS。
  std::chrono::nanoseconds start_pts{0};
  std::chrono::nanoseconds target{0};
  // 本次 token 允许解出的帧数上限，至少为 1。
  std::size_t frame_budget = 1;
  // 请求的精度无法满足（索引缺失或落点会越过目标）。
  bool accuracy_degraded = false;
};

enum class ScrubVerdict {
  keep_decoding,             // 尚未命中目标，继续提交后续包
  stop_and_return,           // 当前帧即落点：命中目标、关键帧精度首帧，或起点已越过目标
  stop_and_return_previous,  // 当前帧越过目标：丢弃当前帧，返回本次解码会话的上一帧
  budget_exhausted,          // 预算用尽仍未命中：返回当前帧，调用方需标记精度降级
  cancelled,                 // 硬取消：不返回帧
};

class ScrubPlanner {
 public:
  explicit ScrubPlanner(ScrubDecodeConfig config = {});

  // 生成本次 token 的解码计划。position() 为空表示尚无历史位置，需要跳转。
  ScrubPlan plan(const VideoToken& token, std::chrono::nanoseconds target,
                 const KeyframeIndex& index) const;

  // 每解出一帧调用一次。decoded_frames 是按本次计划已解出的帧数（含当前帧，从 1 起）。
  //
  // stop_and_return_previous 要求执行器保留上一帧：flush=false 时上一帧是续解前已产出
  // 的帧，flush=true 时上一帧是本次会话的前一帧。首帧不会给出该 verdict——首帧越过
  // 目标只可能是起点已越过目标，此时返回当前帧。
  ScrubVerdict on_frame(const VideoToken& token, const ScrubPlan& plan,
                        std::chrono::nanoseconds decoded_pts,
                        std::size_t decoded_frames) const noexcept;

  // 记录解码器当前产出的最后一帧，供下一个 token 判断能否顺序续解。
  void mark_decoded(std::chrono::nanoseconds pts) noexcept;

  std::optional<std::chrono::nanoseconds> position() const noexcept { return position_; }

  // seek / flush 后调用：下次计划必须重新跳转。
  void reset() noexcept;

 private:
  std::size_t frames_to_cover(std::chrono::nanoseconds span) const noexcept;

  ScrubDecodeConfig config_;
  std::optional<std::chrono::nanoseconds> position_;
};

}  // namespace mediaflow::pipeline
