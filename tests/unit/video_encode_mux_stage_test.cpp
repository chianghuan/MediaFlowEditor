// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/core/runtime/video_flow.hpp"
#include "mediaflow/hal/mock/mock_muxer.hpp"
#include "mediaflow/hal/mock/mock_video_encoder.hpp"
#include "mediaflow/pipeline/muxer_stage.hpp"
#include "mediaflow/pipeline/video_encode_stage.hpp"
#include "support/test_framework.hpp"

namespace {

namespace core = mediaflow::core;
namespace hal = mediaflow::hal;

using mediaflow::pipeline::EncodedPacketFrame;
using mediaflow::pipeline::MuxerStage;
using mediaflow::pipeline::VideoEncodeConfig;
using mediaflow::pipeline::VideoEncodeStage;

// 编码器只要求帧有效；这里用最小的自有缓冲充当「已合成帧」。
class FrameSourceStage final : public core::VideoStage {
 public:
  explicit FrameSourceStage(core::Executor& executor)
      : core::VideoStage("frame-source", executor), pool_(core::byte_buffer_traits(4)) {}

 protected:
  core::Task<core::VideoResult> on_execute(const core::VideoToken& /*token*/) override {
    core::BufferHandle handle = pool_.acquire();
    if (!handle.valid()) {
      co_return core::VideoResult::failed(core::StageError::execution_failed);
    }
    co_return core::VideoResult::success(core::FrameRef(std::move(handle)));
  }

 private:
  core::FrameBufferPool pool_;
};

VideoEncodeConfig encoder_config(std::uint32_t width, std::uint32_t height) {
  VideoEncodeConfig config;
  config.encoder.codec = hal::VideoCodec::h264;
  config.encoder.width = width;
  config.encoder.height = height;
  config.encoder.fps_numerator = 30;
  config.encoder.fps_denominator = 1;
  return config;
}

struct ExportGraph {
  core::VideoFlow flow;
  VideoEncodeStage* encode = nullptr;
  MuxerStage* mux_stage = nullptr;
  bool built = false;
};

ExportGraph build_export_graph(core::InlineExecutor& executor, hal::IVideoEncoder& encoder,
                               hal::IMuxer& muxer, VideoEncodeConfig config) {
  core::VideoFlowBuilder builder;
  auto& source = builder.add_stage<FrameSourceStage>(executor);
  auto& encode = builder.add_stage<VideoEncodeStage>("encode", executor, encoder, config);
  auto& mux_stage = builder.add_stage<MuxerStage>("mux", executor, muxer);
  const bool wired = builder.connect(source, encode) == core::FlowError::none &&
                     builder.connect(encode, mux_stage) == core::FlowError::none &&
                     builder.set_output(mux_stage) == core::FlowError::none;
  core::VideoFlowBuildResult built = builder.build();

  ExportGraph graph;
  graph.built = wired && built.ok();
  if (graph.built) {
    graph.flow = std::move(built.flow);
    graph.encode = &encode;
    graph.mux_stage = &mux_stage;
  }
  return graph;
}

}  // namespace

TEST(VideoEncodeStage, ReportsStreamParamsForAssemblyLayer) {
  core::InlineExecutor executor;
  hal::MockVideoEncoder encoder;
  VideoEncodeStage encode("encode", executor, encoder, encoder_config(64, 64));

  EXPECT_FALSE(encode.prepared());
  ASSERT_TRUE(encode.prepare().ok());
  EXPECT_TRUE(encode.prepared());
  EXPECT_EQ(encode.stream_params().codec, hal::VideoCodec::h264);
  EXPECT_EQ(encode.stream_params().width, static_cast<std::uint32_t>(64));
  EXPECT_EQ(encode.stream_params().frame_duration, std::chrono::nanoseconds(33'333'333));
}

TEST(VideoEncodeStage, RejectsUnsupportedConfiguration) {
  core::InlineExecutor executor;
  hal::MockVideoEncoder encoder;
  hal::MockMuxer muxer;

  ExportGraph graph = build_export_graph(executor, encoder, muxer, encoder_config(0, 0));
  ASSERT_TRUE(graph.built);
  EXPECT_FALSE(graph.encode->prepare().ok());
  EXPECT_FALSE(graph.encode->prepared());

  core::VideoToken token;
  token.context.id = 1;
  const core::VideoResult result = core::sync_wait(graph.flow.execute(token));
  EXPECT_EQ(result.status, core::StageStatus::failed);
}

TEST(MuxerStage, SubmitsPacketsInOrderWithCorrectDuration) {
  core::InlineExecutor executor;
  hal::MockVideoEncoder encoder;
  hal::MockMuxer muxer;

  ExportGraph graph =
      build_export_graph(executor, encoder, muxer, encoder_config(64, 64));
  ASSERT_TRUE(graph.built);
  ASSERT_TRUE(graph.encode->prepare().ok());

  const hal::VideoStreamParams stream = graph.encode->stream_params();
  const std::array<hal::StreamParams, 1> streams{hal::StreamParams{hal::StreamKind::video, stream, {}}};
  ASSERT_TRUE(muxer.open("out.mp4", "mp4", streams).ok());
  ASSERT_TRUE(muxer.write_header().ok());

  const std::size_t frame_count = 5;
  for (std::size_t index = 0; index < frame_count; ++index) {
    core::VideoToken token;
    token.context.id = index;
    token.timeline_ts = stream.frame_duration * static_cast<std::int64_t>(index);

    const core::VideoResult result = core::sync_wait(graph.flow.execute(token));
    ASSERT_EQ(result.status, core::StageStatus::ok);
    ASSERT_TRUE(result.frame.valid());
    const auto* payload = result.frame.as<EncodedPacketFrame>();
    ASSERT_TRUE(payload != nullptr);
    EXPECT_EQ(payload->packet.pts, token.timeline_ts);
  }

  EXPECT_EQ(encoder.submitted_count(), frame_count);
  EXPECT_EQ(graph.encode->submitted(), frame_count);
  EXPECT_EQ(graph.encode->emitted(), frame_count);
  EXPECT_EQ(graph.mux_stage->submitted(), frame_count);
  EXPECT_EQ(muxer.packet_count(0), frame_count);

  // 时长 = 最后一包 pts + 一个帧时长。
  EXPECT_EQ(muxer.last_pts(0),
            stream.frame_duration * static_cast<std::int64_t>(frame_count - 1));
  EXPECT_EQ(muxer.last_pts(0) + stream.frame_duration,
            stream.frame_duration * static_cast<std::int64_t>(frame_count));

  EXPECT_FALSE(muxer.trailer_written());
  EXPECT_TRUE(graph.mux_stage->finish().ok());
  EXPECT_TRUE(muxer.trailer_written());
  // 幂等：重复 finish 不再写 trailer，也不报错。
  EXPECT_TRUE(graph.mux_stage->finish().ok());
}

TEST(MuxerStage, FailsWhenPacketTimestampsAreNotIncreasing) {
  core::InlineExecutor executor;
  hal::MockVideoEncoder encoder;
  hal::MockMuxer muxer;

  ExportGraph graph =
      build_export_graph(executor, encoder, muxer, encoder_config(64, 64));
  ASSERT_TRUE(graph.built);
  ASSERT_TRUE(graph.encode->prepare().ok());

  const hal::VideoStreamParams stream = graph.encode->stream_params();
  const std::array<hal::StreamParams, 1> streams{hal::StreamParams{hal::StreamKind::video, stream, {}}};
  ASSERT_TRUE(muxer.open("out.mp4", "mp4", streams).ok());
  ASSERT_TRUE(muxer.write_header().ok());

  core::VideoToken first;
  first.context.id = 1;
  first.timeline_ts = std::chrono::nanoseconds::zero();
  ASSERT_EQ(core::sync_wait(graph.flow.execute(first)).status, core::StageStatus::ok);

  // 重复时间戳违反每流严格递增，封装器结构性拒绝。
  core::VideoToken duplicate = first;
  duplicate.context.id = 2;
  const core::VideoResult result = core::sync_wait(graph.flow.execute(duplicate));
  EXPECT_EQ(result.status, core::StageStatus::failed);
  EXPECT_EQ(muxer.packet_count(0), static_cast<std::size_t>(1));
}
