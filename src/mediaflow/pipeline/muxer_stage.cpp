// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/pipeline/muxer_stage.hpp"

#include <utility>

namespace mediaflow::pipeline {

namespace {

using core::StageError;
using core::VideoResult;
using core::StageStatus;

}  // namespace

MuxerStage::MuxerStage(std::string_view name, core::Executor& executor, hal::IMuxer& muxer)
    : core::VideoStage(name, executor), muxer_(muxer) {}

core::Status MuxerStage::finish() {
  if (finished_) {
    return {};
  }
  const core::Status status = muxer_.write_trailer();
  finished_ = status.ok();
  return status;
}

core::Task<VideoResult> MuxerStage::on_execute(const core::VideoToken& token) {
  if (inputs().size() != 1) {
    co_return VideoResult::failed(StageError::invalid_flow);
  }
  if (token.cancelled()) {
    co_return VideoResult::cancelled();
  }

  VideoResult upstream = co_await execute_input(0, token);
  if (upstream.status != StageStatus::ok) {
    co_return upstream;
  }
  if (!upstream.frame.valid()) {
    co_return VideoResult::missing();
  }

  const auto* payload = upstream.frame.as<EncodedPacketFrame>();
  if (payload == nullptr) {
    co_return VideoResult::failed(StageError::invalid_flow);
  }
  if (!muxer_.submit_packet(payload->packet).ok()) {
    co_return VideoResult::failed(StageError::execution_failed);
  }
  ++submitted_;

  co_return VideoResult::success(std::move(upstream.frame));
}

}  // namespace mediaflow::pipeline
