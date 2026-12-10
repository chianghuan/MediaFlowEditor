// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/pipeline/upload_stage.hpp"

#include <utility>

namespace mediaflow::pipeline {

namespace {

using core::StageError;
using core::VideoResult;

}  // namespace

UploadStage::UploadStage(std::string_view name, core::Executor& executor,
                         hal::IGpuContext& context, UploadConfig config)
    : core::VideoStage(name, executor), context_(context), config_(config) {}

core::Task<VideoResult> UploadStage::on_execute(const core::VideoToken& token) {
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

  // 零拷贝：导入描述直接引用解码载荷，不在此处创建或复制字节缓冲。
  hal::ExternalTexture external;
  external.native_handle = upstream.frame.payload();
  external.kind = config_.input_kind;
  external.format = config_.texture.format;
  external.width = config_.texture.width;
  external.height = config_.texture.height;
  external.color = config_.color;
  external.owner = upstream.frame;

  core::Expected<hal::ImportedTexture> imported = context_.import_texture(external);
  if (!imported) {
    // 平台不支持导入时显式失败；CPU 上传由后端对 cpu_buffer 形态负责。
    co_return VideoResult::failed(StageError::execution_failed);
  }

  co_return VideoResult::success(std::move(imported.value().frame));
}

}  // namespace mediaflow::pipeline
