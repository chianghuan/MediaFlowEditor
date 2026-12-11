// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/pipeline/gpu_color_convert_stage.hpp"

#include <utility>

namespace mediaflow::pipeline {

namespace {

using core::ErrorCode;
using core::StageError;
using core::VideoResult;

}  // namespace

GpuColorConvertStage::GpuColorConvertStage(std::string_view name, core::Executor& executor,
                                           hal::IGpuColorProcessor& processor,
                                           GpuColorConvertConfig config)
    : core::VideoStage(name, executor), processor_(processor), config_(config) {}

core::Task<VideoResult> GpuColorConvertStage::on_execute(const core::VideoToken& token) {
  if (inputs().size() != 1) {
    co_return VideoResult::failed(StageError::invalid_flow);
  }
  if (token.cancelled()) {
    co_return VideoResult::cancelled();
  }

  VideoResult upstream = co_await execute_input(0, token);
  if (upstream.status != core::StageStatus::ok) {
    co_return upstream;
  }
  if (!upstream.frame.valid()) {
    co_return VideoResult::missing();
  }
  if (token.cancelled()) {
    co_return VideoResult::cancelled();
  }
  if (token.expired_for_playback()) {
    co_return VideoResult::skipped();
  }

  hal::GpuColorConvertRequest request;
  request.input = std::move(upstream.frame);
  request.output_width = config_.output_width;
  request.output_height = config_.output_height;
  request.output_format = config_.output_format;
  request.output_color = config_.output_color;
  request.rotation_cw = config_.rotation_cw;
  request.flip_horizontal = config_.flip_horizontal;

  core::Expected<hal::RenderResult> converted = co_await processor_.convert(request, token);
  if (!converted) {
    if (converted.error() == ErrorCode::cancelled || token.cancelled()) {
      co_return VideoResult::cancelled();
    }
    co_return VideoResult::failed(StageError::execution_failed);
  }
  if (token.cancelled()) {
    co_return VideoResult::cancelled();
  }
  co_return VideoResult::success(std::move(converted.value().frame));
}

}  // namespace mediaflow::pipeline
