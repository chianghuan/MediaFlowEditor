// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/pipeline/video_encode_stage.hpp"

#include <cstddef>
#include <utility>

namespace mediaflow::pipeline {

namespace {

using core::StageError;
using core::VideoResult;
using core::StageStatus;

// 压缩包载荷的自有分配：data/owner 由 EncodedPacket 内部管理，结构体本身很小。
core::BufferTraits packet_traits() {
  core::BufferTraits traits;
  traits.create = []() -> void* { return new EncodedPacketFrame{}; };
  traits.destroy = [](void* payload) { delete static_cast<EncodedPacketFrame*>(payload); };
  traits.payload_size = 0;
  return traits;
}

// 编码器内部仍在攒帧：本 token 无包可发，属于正常背压而非失败。
bool not_ready(core::ErrorCode error) noexcept {
  return error == core::ErrorCode::not_ready || error == core::ErrorCode::invalid_argument;
}

}  // namespace

VideoEncodeStage::VideoEncodeStage(std::string_view name, core::Executor& executor,
                                   hal::IVideoEncoder& encoder, VideoEncodeConfig config)
    : core::VideoStage(name, executor),
      encoder_(encoder),
      config_(config),
      packet_pool_(packet_traits()) {}

core::Status VideoEncodeStage::prepare() {
  const core::Status configured = encoder_.configure(config_.encoder);
  if (!configured.ok()) {
    prepared_ = false;
    return configured;
  }
  stream_params_ = encoder_.stream_params();
  prepared_ = true;
  return {};
}

core::Task<VideoResult> VideoEncodeStage::on_execute(const core::VideoToken& token) {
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
  if (token.cancelled()) {
    co_return VideoResult::cancelled();
  }

  if (!prepared_ && !prepare().ok()) {
    co_return VideoResult::failed(StageError::execution_failed);
  }

  if (!encoder_.submit_frame(upstream.frame, token.timeline_ts).ok()) {
    co_return VideoResult::failed(StageError::execution_failed);
  }
  ++submitted_;

  core::Expected<hal::EncodedPacket> packet = co_await encoder_.retrieve_packet();
  if (!packet) {
    co_return not_ready(packet.error()) ? VideoResult::missing()
                                        : VideoResult::failed(StageError::execution_failed);
  }

  core::BufferHandle handle = packet_pool_.acquire();
  if (!handle.valid()) {
    co_return VideoResult::failed(StageError::execution_failed);
  }
  auto* payload = handle.as<EncodedPacketFrame>();
  if (payload == nullptr) {
    co_return VideoResult::failed(StageError::execution_failed);
  }
  payload->packet = std::move(packet.value());
  ++emitted_;

  co_return VideoResult::success(core::FrameRef(std::move(handle)));
}

}  // namespace mediaflow::pipeline
