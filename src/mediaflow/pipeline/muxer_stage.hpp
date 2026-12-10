// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// MuxerStage：把编码包按到达顺序提交给封装器（D-D / D13）。
//
// 所有权：封装器实例由导出装配层持有，本阶段只引用。装配层负责
// open / write_header / write_trailer（但可选调用 finish() 写 trailer）。
//
// 有序性：本阶段不重排、不缓存；同流 pts 必须递增由封装器结构性校验，
// 违反时映射为阶段失败（显式失败，不静默跳过）。

#include <cstddef>
#include <string_view>

#include "mediaflow/core/runtime/video_stage.hpp"
#include "mediaflow/hal/muxer.hpp"
#include "mediaflow/pipeline/video_encode_stage.hpp"

namespace mediaflow::pipeline {

class MuxerStage final : public core::VideoStage {
 public:
  MuxerStage(std::string_view name, core::Executor& executor, hal::IMuxer& muxer);
  ~MuxerStage() override = default;

  MuxerStage(const MuxerStage&) = delete;
  MuxerStage& operator=(const MuxerStage&) = delete;

  // 写 trailer；幂等。装配层也可自行调用 write_trailer，二者取其一。
  core::Status finish();
  std::size_t submitted() const noexcept { return submitted_; }

 protected:
  core::Task<core::VideoResult> on_execute(const core::VideoToken& token) override;

 private:
  hal::IMuxer& muxer_;
  std::size_t submitted_ = 0;
  bool finished_ = false;
};

}  // namespace mediaflow::pipeline
