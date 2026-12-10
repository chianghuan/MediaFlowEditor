// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <algorithm>
#include <chrono>
#include <coroutine>
#include <cstdint>
#include <deque>
#include <memory>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/executor/serial_executor.hpp"
#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/core/runtime/video_token.hpp"
#include "mediaflow/core/runtime/video_stage.hpp"
#include "mediaflow/pipeline/demux_stage.hpp"
#include "mediaflow/pipeline/video_decode_stage.hpp"
#include "support/test_framework.hpp"

namespace {

namespace core = mediaflow::core;
namespace hal = mediaflow::hal;

using mediaflow::core::ErrorCode;
using mediaflow::hal::EncodedPacket;
using mediaflow::hal::StreamKind;
using mediaflow::pipeline::DemuxRange;
using mediaflow::pipeline::DemuxStage;
using mediaflow::pipeline::IEncodedPacketSource;
using mediaflow::pipeline::SourcePacket;
using mediaflow::pipeline::SourceReadContext;
using mediaflow::pipeline::VideoDecodeConfig;
using mediaflow::pipeline::VideoDecodeStage;

std::chrono::nanoseconds ms(std::int64_t value) {
  return std::chrono::milliseconds(value);
}

SourcePacket make_packet(std::int64_t pts_ms, bool discontinuity = false) {
  EncodedPacket encoded;
  encoded.pts = ms(pts_ms);
  encoded.dts = encoded.pts;
  encoded.kind = StreamKind::video;
  return SourcePacket{encoded, discontinuity};
}

class FakeSource final : public IEncodedPacketSource {
 public:
  std::vector<SourcePacket> packets;
  int seek_calls = 0;
  int flush_calls = 0;
  // 模拟真实容器的关键帧定位：seek 只保证落在目标之前，读取仍要顺序补齐。
  bool seek_to_start = false;
  // 可选关键帧位置；非空时 seek 落到目标前最近关键帧（模拟 BACKWARD seek）。
  std::vector<std::chrono::nanoseconds> keyframes;

  core::Expected<SourcePacket> next(const SourceReadContext& /*context*/,
                                    StreamKind /*kind*/) override {
    if (index_ >= packets.size()) {
      return ErrorCode::container_eof;
    }
    return packets[index_++];
  }

  core::Status seek(const SourceReadContext& /*context*/,
                    std::chrono::nanoseconds timeline_ts) override {
    ++seek_calls;
    index_ = 0;
    if (seek_to_start) {
      return {};
    }
    if (!keyframes.empty()) {
      bool found = false;
      std::chrono::nanoseconds keyframe{0};
      for (const auto candidate : keyframes) {
        if (candidate <= timeline_ts && (!found || candidate > keyframe)) {
          keyframe = candidate;
          found = true;
        }
      }
      if (found) {
        while (index_ < packets.size() && packets[index_].packet.pts < keyframe) {
          ++index_;
        }
      }
      return {};
    }
    while (index_ < packets.size() && packets[index_].packet.pts < timeline_ts) {
      ++index_;
    }
    return {};
  }

  core::Status flush(const SourceReadContext& /*context*/) override {
    ++flush_calls;
    return {};
  }

 private:
  std::size_t index_ = 0;
};

// 记录调用次数、按提交顺序产帧的假解码器：实例由阶段持有，不能逐帧重建。
class FakeDecoder final : public hal::IVideoDecoder {
 public:
  int configure_calls = 0;
  int flush_calls = 0;
  int submit_calls = 0;
  bool fail_retrieve = false;

  hal::DecoderCapabilities query_capabilities() const noexcept override { return {}; }

  core::Status configure(const hal::DecoderConfig& /*config*/) override {
    ++configure_calls;
    return {};
  }

  core::Status submit_packet(const EncodedPacket& packet) override {
    ++submit_calls;
    pending_.push_back(packet);
    return {};
  }

  core::Task<core::Expected<hal::DecodedFrame>> retrieve(
      const core::VideoToken& /*token*/) override {
    if (fail_retrieve) {
      // 失败的解码会消费掉在途包，避免留下脏状态。
      if (!pending_.empty()) {
        pending_.pop_front();
      }
      co_return ErrorCode::decode_failed;
    }
    if (pending_.empty()) {
      co_return ErrorCode::not_ready;
    }

    const EncodedPacket packet = pending_.front();
    pending_.pop_front();

    core::BufferHandle handle = pool_.acquire();
    if (!handle.valid()) {
      co_return ErrorCode::decode_failed;
    }
    auto* stamp = handle.as<std::int64_t>();
    if (stamp == nullptr) {
      co_return ErrorCode::decode_failed;
    }
    *stamp = packet.pts.count();

    hal::DecodedFrame decoded;
    decoded.frame = core::FrameRef(std::move(handle));
    decoded.pts = packet.pts;
    co_return decoded;
  }

  core::Status flush() override {
    ++flush_calls;
    pending_.clear();
    return {};
  }

  std::chrono::nanoseconds latency() const noexcept override { return ms(1); }

 private:
  std::deque<EncodedPacket> pending_;
  core::FrameBufferPool pool_{core::byte_buffer_traits(sizeof(std::int64_t))};
};

core::VideoToken make_token(std::uint64_t epoch, std::int64_t pts_ms, core::TokenId id = 1) {
  core::VideoToken token;
  token.context.id = id;
  token.context.epoch = epoch;
  token.timeline_ts = ms(pts_ms);
  return token;
}

std::int64_t stamp_of(const core::VideoResult& result) {
  const auto* stamp = result.frame.as<std::int64_t>();
  return stamp == nullptr ? -1 : *stamp;
}

}  // namespace

TEST(VideoDecodeStage, ReusesDecoderAcross300Frames) {
  FakeSource source;
  for (int index = 0; index < 300; ++index) {
    source.packets.push_back(make_packet(index * 33));
  }

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  DemuxStage demux(source, io, consumer,
                   DemuxStage::Config{StreamKind::video, 0, DemuxRange{}, 4});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  VideoDecodeConfig config;
  config.decoder.width = 64;
  config.decoder.height = 48;

  VideoDecodeStage stage("decode", executor, std::move(owned), demux, config);

  for (int index = 0; index < 300; ++index) {
    const core::VideoResult result =
        core::sync_wait(stage.execute(make_token(1, index * 33, static_cast<core::TokenId>(index + 1))));
    ASSERT_EQ(result.status, core::StageStatus::ok);
    ASSERT_TRUE(result.frame.valid());
    EXPECT_EQ(stamp_of(result), ms(index * 33).count());
  }

  EXPECT_EQ(decoder->configure_calls, 1);
  EXPECT_EQ(decoder->flush_calls, 0);
  EXPECT_EQ(decoder->submit_calls, 300);
  EXPECT_TRUE(&stage.decoder() == decoder);
}

TEST(VideoDecodeStage, EpochChangeFlushesAndContinuesFromSeek) {
  FakeSource source;
  source.packets = {make_packet(0), make_packet(33), make_packet(66)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  DemuxStage demux(source, io, consumer,
                   DemuxStage::Config{StreamKind::video, 0, DemuxRange{}, 4});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  VideoDecodeConfig config;
  VideoDecodeStage stage("decode", executor, std::move(owned), demux, config);

  const core::VideoResult first = core::sync_wait(stage.execute(make_token(1, 0)));
  ASSERT_EQ(first.status, core::StageStatus::ok);
  EXPECT_EQ(stamp_of(first), ms(0).count());

  const core::VideoResult second = core::sync_wait(stage.execute(make_token(1, 33, 2)));
  ASSERT_EQ(second.status, core::StageStatus::ok);
  EXPECT_EQ(stamp_of(second), ms(33).count());
  EXPECT_EQ(decoder->flush_calls, 0);

  // 代次变化：先 flush，再按新目标重新定位。
  const core::VideoResult third = core::sync_wait(stage.execute(make_token(2, 66, 3)));
  ASSERT_EQ(third.status, core::StageStatus::ok);
  EXPECT_EQ(stamp_of(third), ms(66).count());
  EXPECT_EQ(decoder->flush_calls, 1);
  EXPECT_EQ(decoder->configure_calls, 1);
  EXPECT_EQ(source.seek_calls, 2);
}

TEST(VideoDecodeStage, EpochChangeAfterBarrierPositioningSkipsSourceSeek) {
  FakeSource source;
  source.packets = {make_packet(0), make_packet(33), make_packet(66), make_packet(99)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  DemuxStage demux(source, io, consumer,
                   DemuxStage::Config{StreamKind::video, 0, DemuxRange{}, 4});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  VideoDecodeConfig config;
  VideoDecodeStage stage("decode", executor, std::move(owned), demux, config);

  const core::VideoResult first = core::sync_wait(stage.execute(make_token(1, 0)));
  ASSERT_EQ(first.status, core::StageStatus::ok);
  EXPECT_EQ(source.seek_calls, 1);

  // 模拟 barrier：Source 只定位一次，随后各消费者只做本地 reset。
  ASSERT_TRUE(source.seek(SourceReadContext{1, 2}, ms(66)).ok());
  const int seeks_after_position = source.seek_calls;
  demux.reset_after_reposition(2, ms(66));

  const core::VideoResult second = core::sync_wait(stage.execute(make_token(2, 66, 2)));
  ASSERT_EQ(second.status, core::StageStatus::ok);
  EXPECT_EQ(stamp_of(second), ms(66).count());
  EXPECT_EQ(decoder->flush_calls, 1);
  // 代次切换不再重复操作 reader。
  EXPECT_EQ(source.seek_calls, seeks_after_position);
}

TEST(VideoDecodeStage, ConsecutiveEpochChangesLeaveNoResidue) {
  FakeSource source;
  source.packets = {make_packet(0), make_packet(33), make_packet(66), make_packet(99)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  DemuxStage demux(source, io, consumer,
                   DemuxStage::Config{StreamKind::video, 0, DemuxRange{}, 4});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  VideoDecodeConfig config;
  VideoDecodeStage stage("decode", executor, std::move(owned), demux, config);

  ASSERT_EQ(core::sync_wait(stage.execute(make_token(1, 0))).status, core::StageStatus::ok);
  const core::VideoResult forward = core::sync_wait(stage.execute(make_token(2, 66, 2)));
  ASSERT_EQ(forward.status, core::StageStatus::ok);
  EXPECT_EQ(stamp_of(forward), ms(66).count());

  // 连续反向 seek：必须清掉上一代次的重排缓冲，重新从 33ms 解起。
  const core::VideoResult backward = core::sync_wait(stage.execute(make_token(3, 33, 3)));
  ASSERT_EQ(backward.status, core::StageStatus::ok);
  EXPECT_EQ(stamp_of(backward), ms(33).count());
  EXPECT_EQ(decoder->flush_calls, 2);
  EXPECT_EQ(source.seek_calls, 3);
}

TEST(VideoDecodeStage, DiscontinuityFlushesDecoder) {
  FakeSource source;
  source.packets = {make_packet(0), make_packet(33, true), make_packet(66)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  DemuxStage demux(source, io, consumer,
                   DemuxStage::Config{StreamKind::video, 0, DemuxRange{}, 4});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  VideoDecodeConfig config;
  VideoDecodeStage stage("decode", executor, std::move(owned), demux, config);

  const core::VideoResult first = core::sync_wait(stage.execute(make_token(1, 0)));
  ASSERT_EQ(first.status, core::StageStatus::ok);

  const core::VideoResult second = core::sync_wait(stage.execute(make_token(1, 33, 2)));
  ASSERT_EQ(second.status, core::StageStatus::ok);
  EXPECT_EQ(stamp_of(second), ms(33).count());
  EXPECT_EQ(decoder->flush_calls, 1);
  EXPECT_EQ(decoder->configure_calls, 1);
}

TEST(VideoDecodeStage, DecodeFailureMapsToFailedAndKeepsDecoder) {
  FakeSource source;
  source.packets = {make_packet(0), make_packet(33), make_packet(66)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  DemuxStage demux(source, io, consumer,
                   DemuxStage::Config{StreamKind::video, 0, DemuxRange{}, 4});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();
  decoder->fail_retrieve = true;

  core::InlineExecutor executor;
  VideoDecodeConfig config;
  VideoDecodeStage stage("decode", executor, std::move(owned), demux, config);

  const core::VideoResult failed = core::sync_wait(stage.execute(make_token(1, 0)));
  EXPECT_EQ(failed.status, core::StageStatus::failed);
  EXPECT_EQ(failed.error, core::StageError::execution_failed);
  EXPECT_TRUE(&stage.decoder() == decoder);

  // 失败不销毁解码器：下一次代次切换后仍可继续出帧。
  decoder->fail_retrieve = false;
  const core::VideoResult recovered = core::sync_wait(stage.execute(make_token(2, 33, 2)));
  ASSERT_EQ(recovered.status, core::StageStatus::ok);
  EXPECT_EQ(stamp_of(recovered), ms(33).count());
  EXPECT_EQ(decoder->configure_calls, 1);
  EXPECT_EQ(decoder->flush_calls, 1);
}

TEST(VideoDecodeStage, MissingWhenNoFrameAtOrBeforeTarget) {
  FakeSource source;
  source.packets = {make_packet(1000)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  DemuxStage demux(source, io, consumer,
                   DemuxStage::Config{StreamKind::video, 0, DemuxRange{}, 4});
  auto owned = std::make_unique<FakeDecoder>();

  core::InlineExecutor executor;
  VideoDecodeConfig config;
  VideoDecodeStage stage("decode", executor, std::move(owned), demux, config);

  const core::VideoResult result = core::sync_wait(stage.execute(make_token(1, 0)));
  EXPECT_EQ(result.status, core::StageStatus::missing);
}

namespace {

core::ClipRequest make_request(std::int64_t source_ts_ms, std::int64_t source_in_ms,
                               std::int64_t source_out_ms, bool reversed = false) {
  core::ClipRequest request;
  request.track = 1;
  request.clip_id = 1;
  request.source = 1;
  request.source_ts = ms(source_ts_ms);
  request.source_in = ms(source_in_ms);
  request.source_out = ms(source_out_ms);
  request.reversed = reversed;
  return request;
}

core::VideoToken make_clip_token(std::uint64_t epoch, core::ClipRequest request, core::TokenId id = 1) {
  core::VideoToken token;
  token.context.id = id;
  token.context.epoch = epoch;
  token.timeline_ts = request.source_ts;
  token.clip_plan = true;
  token.active_tracks = {request.track};
  token.clips.push_back(request);
  return token;
}

}  // namespace

TEST(VideoDecodeStage, ClipEndReturnsNoMaterialWithoutDecoding) {
  FakeSource source;
  source.packets = {make_packet(0), make_packet(33), make_packet(66)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  DemuxStage demux(source, io, consumer,
                   DemuxStage::Config{StreamKind::video, 0, DemuxRange{}, 4});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  VideoDecodeConfig config;
  VideoDecodeStage stage("decode", executor, std::move(owned), demux, config);

  // 片段终点不含：source_ts == source_out 属于编辑语义无素材，不应触发解码。
  const core::VideoResult ended =
      core::sync_wait(stage.execute(make_clip_token(1, make_request(66, 0, 66))));
  EXPECT_EQ(ended.status, core::StageStatus::no_material);
  EXPECT_EQ(decoder->configure_calls, 0);
  EXPECT_EQ(source.seek_calls, 0);

  // 片段内正常出帧。
  const core::VideoResult inside =
      core::sync_wait(stage.execute(make_clip_token(1, make_request(33, 0, 66), 2)));
  ASSERT_EQ(inside.status, core::StageStatus::ok);
  EXPECT_EQ(stamp_of(inside), ms(33).count());
}

TEST(VideoDecodeStage, ReverseClipWalksFramesBackwards) {
  FakeSource source;
  source.packets = {make_packet(0), make_packet(33), make_packet(66), make_packet(99)};
  // 两个 GOP：0ms 与 99ms 是关键帧。倒放首帧只解 [99, 99]，
  // 越过 99ms 关键帧后回退到前一 GOP（0ms 起）继续解。
  source.keyframes = {ms(0), ms(99)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  DemuxStage demux(source, io, consumer,
                   DemuxStage::Config{StreamKind::video, 0, DemuxRange{}, 8});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  VideoDecodeConfig config;
  VideoDecodeStage stage("decode", executor, std::move(owned), demux, config);

  // 倒放：源时刻从 source_in(99ms) 降到 source_out(-1ms，不含)。
  const std::vector<std::int64_t> targets{99, 66, 33, 0};
  for (std::size_t index = 0; index < targets.size(); ++index) {
    const core::VideoResult result = core::sync_wait(
        stage.execute(make_clip_token(1, make_request(targets[index], 99, -1, true),
                                      static_cast<core::TokenId>(index + 1))));
    ASSERT_EQ(result.status, core::StageStatus::ok);
    EXPECT_EQ(stamp_of(result), ms(targets[index]).count());
  }
  // 目标递减跨过 GOP 起点时回退到前一关键帧：共两次定位、一次 flush。
  // 每个 GOP 内的帧从 reorder buffer 复用，不再逐帧 seek。
  EXPECT_EQ(source.seek_calls, 2);
  EXPECT_EQ(decoder->flush_calls, 1);
}

TEST(VideoDecodeStage, ReducedSpeedReusesHeldFrame) {
  FakeSource source;
  source.packets = {make_packet(0), make_packet(33)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  DemuxStage demux(source, io, consumer,
                   DemuxStage::Config{StreamKind::video, 0, DemuxRange{}, 4});
  auto owned = std::make_unique<FakeDecoder>();

  core::InlineExecutor executor;
  VideoDecodeConfig config;
  VideoDecodeStage stage("decode", executor, std::move(owned), demux, config);

  // speed < 1：同一目标时刻会连续请求两拍，第二拍必须复用当前帧而不是报告缺失。
  core::VideoToken first = make_token(1, 0, 1);
  first.context.speed = 0.5;
  const core::VideoResult first_result = core::sync_wait(stage.execute(first));
  ASSERT_EQ(first_result.status, core::StageStatus::ok);
  EXPECT_EQ(stamp_of(first_result), ms(0).count());

  core::VideoToken second = make_token(1, 0, 2);
  second.context.speed = 0.5;
  const core::VideoResult second_result = core::sync_wait(stage.execute(second));
  ASSERT_EQ(second_result.status, core::StageStatus::ok);
  EXPECT_EQ(stamp_of(second_result), ms(0).count());
}

namespace {

// 统计投递次数：验证长解码 token 会周期性真实让出执行器（而不是一路同步恢复）。
class CountingExecutor final : public core::Executor {
 public:
  explicit CountingExecutor(core::Executor& inner) noexcept : inner_(inner) {}

  void post(std::coroutine_handle<> handle) override {
    ++posts;
    inner_.post(handle);
  }

  bool is_current() const override { return inner_.is_current(); }

  int posts = 0;

 private:
  core::Executor& inner_;
};

}  // namespace

TEST(VideoDecodeStage, LongSingleTokenDecodePeriodicallyYieldsExecutor) {
  // 单个 token 解码千级包：模拟倒放首帧 / seek 后补帧的长解码链。
  constexpr int kPackets = 1024;
  FakeSource source;
  source.seek_to_start = true;
  source.packets.reserve(kPackets);
  for (int index = 0; index < kPackets; ++index) {
    source.packets.push_back(make_packet(index));
  }

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  DemuxStage demux(source, io, consumer,
                   DemuxStage::Config{StreamKind::video, 0, DemuxRange{}, 4});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  // 真实 strand：让出时恢复被排到 drain 的下一轮，协程栈先返回再重新进入。
  core::InlineExecutor base;
  core::SerialExecutor strand(base);
  CountingExecutor executor(strand);

  VideoDecodeConfig config;
  config.max_packets_per_token = 4096;
  VideoDecodeStage stage("decode", executor, std::move(owned), demux, config);

  // 目标指向最后一个包：单次 execute 必须连续解码全部包才能出帧。
  const core::VideoResult result = core::sync_wait(stage.execute(make_token(1, kPackets - 1)));
  ASSERT_EQ(result.status, core::StageStatus::ok);
  EXPECT_EQ(stamp_of(result), ms(kPackets - 1).count());
  // 每 32 包让出一次；未修复时只有 execute 起点的那一次投递。
  EXPECT_EQ(executor.posts, kPackets / 32 + 1);
  EXPECT_EQ(decoder->submit_calls, kPackets);
}

TEST(VideoDecodeStage, HoldsLastFrameWhenTargetFallsPastItsPts) {
  // 正放素材读完后，目标时刻落在最后一帧的呈现区间内（下一帧起点之前）：
  // 必须复用最后一帧，而不是报 end_of_stream —— 否则 clip 交界会丢一层。
  FakeSource source;
  source.packets = {make_packet(0), make_packet(33), make_packet(66)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  DemuxStage demux(source, io, consumer,
                   DemuxStage::Config{StreamKind::video, 0, DemuxRange{}, 4});
  auto owned = std::make_unique<FakeDecoder>();

  core::InlineExecutor executor;
  VideoDecodeStage stage("decode", executor, std::move(owned), demux, VideoDecodeConfig{});

  for (const std::int64_t ts : {std::int64_t{0}, std::int64_t{33}, std::int64_t{66}}) {
    const core::VideoResult result = core::sync_wait(stage.execute(make_token(1, ts)));
    ASSERT_EQ(result.status, core::StageStatus::ok);
    EXPECT_EQ(stamp_of(result), ms(ts).count());
  }

  // 66ms 帧覆盖到下一帧起点（99ms）之前，91ms 仍应命中它。
  const core::VideoResult covered = core::sync_wait(stage.execute(make_token(1, 91)));
  ASSERT_EQ(covered.status, core::StageStatus::ok);
  EXPECT_EQ(stamp_of(covered), ms(66).count());
}

namespace {

// 可指定单帧载荷字节数的假解码器：用于验证 FrameReorderBuffer 按字节预算淘汰。
class SizedFakeDecoder final : public hal::IVideoDecoder {
 public:
  explicit SizedFakeDecoder(std::size_t frame_bytes)
      : pool_(core::byte_buffer_traits(frame_bytes)) {}

  int flush_calls = 0;

  hal::DecoderCapabilities query_capabilities() const noexcept override { return {}; }
  core::Status configure(const hal::DecoderConfig& /*config*/) override { return {}; }

  core::Status submit_packet(const EncodedPacket& packet) override {
    pending_.push_back(packet);
    return {};
  }

  core::Task<core::Expected<hal::DecodedFrame>> retrieve(
      const core::VideoToken& /*token*/) override {
    if (pending_.empty()) {
      co_return ErrorCode::not_ready;
    }
    const EncodedPacket packet = pending_.front();
    pending_.pop_front();

    core::BufferHandle handle = pool_.acquire();
    if (!handle.valid()) {
      co_return ErrorCode::decode_failed;
    }
    *handle.as<std::int64_t>() = packet.pts.count();
    hal::DecodedFrame decoded;
    decoded.frame = core::FrameRef(std::move(handle));
    decoded.pts = packet.pts;
    co_return decoded;
  }

  core::Status flush() override {
    ++flush_calls;
    pending_.clear();
    return {};
  }

  std::chrono::nanoseconds latency() const noexcept override { return ms(1); }

 private:
  std::deque<EncodedPacket> pending_;
  core::FrameBufferPool pool_;
};

// 模拟真实 H.264/HEVC 分层 B 帧解码器（按呈现顺序输出）：
// 收到 P(120ms) 之前拒绝解出依赖它的 B(60ms)；一旦 P(120ms) 被误跳，B(60ms) 解码失败。
class HierarchicalBFrameDecoder final : public hal::IVideoDecoder {
 public:
  hal::DecoderCapabilities query_capabilities() const noexcept override { return {}; }
  core::Status configure(const hal::DecoderConfig& /*config*/) override { return {}; }

  core::Status submit_packet(const EncodedPacket& packet) override {
    if (packet.pts == ms(120)) {
      saw_ref_120_ = true;
    }
    if (packet.pts == ms(60) && !saw_ref_120_) {
      missing_ref_ = true;
      return ErrorCode::decode_failed;
    }
    dpb_.push_back(packet.pts);
    std::sort(dpb_.begin(), dpb_.end());
    // 模拟 3 帧重排深度的 DPB：按呈现顺序吐出最早帧。
    if (dpb_.size() >= 4) {
      ready_.push_back(dpb_.front());
      dpb_.erase(dpb_.begin());
    }
    return {};
  }

  core::Task<core::Expected<hal::DecodedFrame>> retrieve(
      const core::VideoToken& /*token*/) override {
    if (missing_ref_) {
      co_return ErrorCode::decode_failed;
    }
    if (ready_.empty()) {
      co_return ErrorCode::not_ready;
    }
    const std::chrono::nanoseconds pts = ready_.front();
    ready_.pop_front();
    core::BufferHandle handle = pool_.acquire();
    if (!handle.valid()) {
      co_return ErrorCode::decode_failed;
    }
    *handle.as<std::int64_t>() = pts.count();
    hal::DecodedFrame decoded;
    decoded.frame = core::FrameRef(std::move(handle));
    decoded.pts = pts;
    co_return decoded;
  }

  core::Status flush() override {
    dpb_.clear();
    ready_.clear();
    saw_ref_120_ = false;
    missing_ref_ = false;
    return {};
  }

  std::chrono::nanoseconds latency() const noexcept override { return ms(1); }

 private:
  bool saw_ref_120_ = false;
  bool missing_ref_ = false;
  std::vector<std::chrono::nanoseconds> dpb_;
  std::deque<std::chrono::nanoseconds> ready_;
  core::FrameBufferPool pool_{core::byte_buffer_traits(sizeof(std::int64_t))};
};

// 模拟 Open-GOP（CRA + RADL）：解码顺序先收 CRA(100ms)，后收早于 CRA 的 RADL(33ms, 66ms)，
// 解码器缓存 2 帧后按呈现顺序吐出（33ms, 66ms, 100ms, 133ms）。
class OpenGopRadlDecoder final : public hal::IVideoDecoder {
 public:
  hal::DecoderCapabilities query_capabilities() const noexcept override { return {}; }
  core::Status configure(const hal::DecoderConfig& /*config*/) override { return {}; }

  core::Status submit_packet(const EncodedPacket& packet) override {
    dpb_.push_back(packet.pts);
    std::sort(dpb_.begin(), dpb_.end());
    if (dpb_.size() >= 3) {
      ready_.push_back(dpb_.front());
      dpb_.erase(dpb_.begin());
    }
    return {};
  }

  core::Task<core::Expected<hal::DecodedFrame>> retrieve(
      const core::VideoToken& /*token*/) override {
    if (ready_.empty()) {
      co_return ErrorCode::not_ready;
    }
    const std::chrono::nanoseconds pts = ready_.front();
    ready_.pop_front();
    core::BufferHandle handle = pool_.acquire();
    if (!handle.valid()) {
      co_return ErrorCode::decode_failed;
    }
    *handle.as<std::int64_t>() = pts.count();
    hal::DecodedFrame decoded;
    decoded.frame = core::FrameRef(std::move(handle));
    decoded.pts = pts;
    co_return decoded;
  }

  core::Status signal_end_of_stream() override {
    ++eos_calls;
    while (!dpb_.empty()) {
      ready_.push_back(dpb_.front());
      dpb_.erase(dpb_.begin());
    }
    return {};
  }

  core::Status flush() override {
    dpb_.clear();
    ready_.clear();
    return {};
  }

  int eos_calls = 0;

  std::chrono::nanoseconds latency() const noexcept override { return ms(1); }

 private:
  std::vector<std::chrono::nanoseconds> dpb_;
  std::deque<std::chrono::nanoseconds> ready_;
  core::FrameBufferPool pool_{core::byte_buffer_traits(sizeof(std::int64_t))};
};

}  // namespace

TEST(VideoDecodeStage, LongGopReverseRespectsFrameBudgetAndSubGopRollbacks) {
  // 单一超长 GOP：仅 0ms 是关键帧，共 30 帧（0..290ms），帧预算上限设为 6 帧。
  FakeSource source;
  source.keyframes = {ms(0)};
  for (int i = 0; i < 30; ++i) {
    source.packets.push_back(make_packet(i * 10));
  }

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  DemuxStage demux(source, io, consumer,
                   DemuxStage::Config{StreamKind::video, 0, DemuxRange{}, 8});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  VideoDecodeConfig config;
  config.reorder_budget.max_frames = 6;
  config.reorder_budget.max_bytes = 0;
  VideoDecodeStage stage("decode", executor, std::move(owned), demux, config);

  core::TokenId id = 1;
  // 包含一个落在两帧间隙的目标 235ms（应落回 230ms，验证淘汰边界的间隙目标）。
  for (int i = 29; i >= 0; --i) {
    if (i == 23) {
      const core::VideoResult gap = core::sync_wait(
          stage.execute(make_clip_token(1, make_request(235, 290, -1, true), id++)));
      ASSERT_EQ(gap.status, core::StageStatus::ok);
      EXPECT_EQ(stamp_of(gap), ms(230).count());
      EXPECT_TRUE(stage.reorder_cached_frames() <= std::size_t{6});
    }
    const core::VideoResult result = core::sync_wait(
        stage.execute(make_clip_token(1, make_request(i * 10, 290, -1, true), id++)));
    ASSERT_EQ(result.status, core::StageStatus::ok);
    EXPECT_EQ(stamp_of(result), ms(i * 10).count());
    EXPECT_TRUE(stage.reorder_cached_frames() <= std::size_t{6});
  }

  // 单个超长 GOP 被自动切成多段子窗口回退解码，内存严格不超过 6 帧。
  EXPECT_TRUE(source.seek_calls > 1);
  EXPECT_TRUE(decoder->flush_calls > 0);
}

TEST(VideoDecodeStage, LongGopReverseRespectsByteBudget) {
  constexpr std::size_t kFrameBytes = 1024;
  constexpr std::size_t kBudgetBytes = 4 * kFrameBytes;
  FakeSource source;
  source.keyframes = {ms(0)};
  for (int i = 0; i < 20; ++i) {
    source.packets.push_back(make_packet(i * 10));
  }

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  DemuxStage demux(source, io, consumer,
                   DemuxStage::Config{StreamKind::video, 0, DemuxRange{}, 8});
  auto owned = std::make_unique<SizedFakeDecoder>(kFrameBytes);
  SizedFakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  VideoDecodeConfig config;
  config.reorder_budget.max_frames = 0;
  config.reorder_budget.max_bytes = kBudgetBytes;
  VideoDecodeStage stage("decode", executor, std::move(owned), demux, config);

  for (int i = 19; i >= 0; --i) {
    const core::VideoResult result = core::sync_wait(stage.execute(
        make_clip_token(1, make_request(i * 10, 190, -1, true), static_cast<core::TokenId>(20 - i))));
    ASSERT_EQ(result.status, core::StageStatus::ok);
    EXPECT_EQ(stamp_of(result), ms(i * 10).count());
    EXPECT_TRUE(stage.reorder_cached_bytes() <= kBudgetBytes);
  }
  EXPECT_TRUE(decoder->flush_calls > 0);
}

TEST(VideoDecodeStage, ReverseHierarchicalBFramesDoNotSkipReferencePackets) {
  // 分层 B 帧解码顺序：I(0), P(80), B(40), P(120, ref for 60), B(60), P(160), P(200), P(240)。
  // 倒放目标 60ms 时，必须正常提交 PTS 大于目标的参考包 P(120ms)，使 B(60ms) 完整解码。
  FakeSource source;
  source.keyframes = {ms(0)};
  source.packets = {make_packet(0),   make_packet(80),  make_packet(40),  make_packet(120),
                    make_packet(60),  make_packet(160), make_packet(200), make_packet(240)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  DemuxStage demux(source, io, consumer,
                   DemuxStage::Config{StreamKind::video, 0, DemuxRange{}, 8});
  auto owned = std::make_unique<HierarchicalBFrameDecoder>();

  core::InlineExecutor executor;
  VideoDecodeStage stage("decode", executor, std::move(owned), demux, VideoDecodeConfig{});

  const std::vector<std::int64_t> targets{80, 60, 40, 0};
  for (std::size_t i = 0; i < targets.size(); ++i) {
    const core::VideoResult result = core::sync_wait(stage.execute(
        make_clip_token(1, make_request(targets[i], 80, -1, true),
                        static_cast<core::TokenId>(i + 1))));
    ASSERT_EQ(result.status, core::StageStatus::ok);
    EXPECT_EQ(stamp_of(result), ms(targets[i]).count());
  }
}

TEST(VideoDecodeStage, OpenGopLeadingRadlFramesBeforeKeyframePtsAreNotDropped) {
  // Open-GOP 解码顺序：首包是 CRA(100ms)，随后两包 RADL 引导帧 pts=33ms, 66ms 早于 CRA。
  FakeSource source;
  source.keyframes = {ms(100)};
  source.seek_to_start = true;
  source.packets = {make_packet(100), make_packet(33), make_packet(66), make_packet(133),
                    make_packet(166), make_packet(200)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  DemuxStage demux(source, io, consumer,
                   DemuxStage::Config{StreamKind::video, 0, DemuxRange{}, 8});
  auto owned = std::make_unique<OpenGopRadlDecoder>();

  core::InlineExecutor executor;
  VideoDecodeStage stage("decode", executor, std::move(owned), demux, VideoDecodeConfig{});

  // 正放请求早于首包 CRA(100ms) 的引导帧 33ms 与 66ms：必须成功出帧，不得误判 missing。
  const core::VideoResult f1 = core::sync_wait(stage.execute(make_token(1, 33, 1)));
  ASSERT_EQ(f1.status, core::StageStatus::ok);
  EXPECT_EQ(stamp_of(f1), ms(33).count());

  const core::VideoResult f2 = core::sync_wait(stage.execute(make_token(1, 66, 2)));
  ASSERT_EQ(f2.status, core::StageStatus::ok);
  EXPECT_EQ(stamp_of(f2), ms(66).count());

  const core::VideoResult f3 = core::sync_wait(stage.execute(make_token(1, 100, 3)));
  ASSERT_EQ(f3.status, core::StageStatus::ok);
  EXPECT_EQ(stamp_of(f3), ms(100).count());

  // 倒放跨过 CRA(100ms) 继续回到 66ms / 33ms：不得因首包 100ms 提前误判 EOS。
  const std::vector<std::int64_t> rev_targets{133, 100, 66, 33};
  for (std::size_t i = 0; i < rev_targets.size(); ++i) {
    const core::VideoResult rev = core::sync_wait(stage.execute(
        make_clip_token(2, make_request(rev_targets[i], 133, 0, true),
                        static_cast<core::TokenId>(10 + i))));
    ASSERT_EQ(rev.status, core::StageStatus::ok);
    EXPECT_EQ(stamp_of(rev), ms(rev_targets[i]).count());
  }
}

TEST(VideoDecodeStage, DrainsBufferedTailFramesOnContainerEof) {
  // OpenGopRadlDecoder 内部 DPB 会保留最后 2 帧直到收到 signal_end_of_stream()。
  // 验证容器到达 EOF 时，VideoDecodeStage 必须排空解码器尾帧，正放/倒放片尾均不丢帧。
  FakeSource source;
  source.keyframes = {ms(0)};
  source.seek_to_start = true;
  source.packets = {make_packet(0), make_packet(33), make_packet(66), make_packet(99),
                    make_packet(132)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  DemuxStage demux(source, io, consumer,
                   DemuxStage::Config{StreamKind::video, 0, DemuxRange{}, 8});
  auto owned = std::make_unique<OpenGopRadlDecoder>();
  OpenGopRadlDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  VideoDecodeStage stage("decode", executor, std::move(owned), demux, VideoDecodeConfig{});

  // 正放取最尾两帧 99ms 与 132ms：若未 signal_end_of_stream 则会永远卡在 DPB 里取不到。
  for (const std::int64_t ts : {std::int64_t{0}, std::int64_t{33}, std::int64_t{66},
                                std::int64_t{99}, std::int64_t{132}}) {
    const core::VideoResult res = core::sync_wait(stage.execute(make_token(1, ts)));
    ASSERT_EQ(res.status, core::StageStatus::ok);
    EXPECT_EQ(stamp_of(res), ms(ts).count());
  }
  EXPECT_EQ(decoder->eos_calls, 1);

  // 倒放直接从最后一帧 132ms 起播：也必须排空尾帧并完整回退到 0ms。
  const std::vector<std::int64_t> rev_targets{132, 99, 66, 33, 0};
  for (std::size_t i = 0; i < rev_targets.size(); ++i) {
    const core::VideoResult res = core::sync_wait(stage.execute(
        make_clip_token(2, make_request(rev_targets[i], 132, -1, true),
                        static_cast<core::TokenId>(20 + i))));
    ASSERT_EQ(res.status, core::StageStatus::ok);
    EXPECT_EQ(stamp_of(res), ms(rev_targets[i]).count());
  }
  EXPECT_EQ(decoder->eos_calls, 2);
}

TEST(VideoDecodeStage, ForwardLongGopSeekPrunesDeadFramesToConstantPoolFootprint) {
  // 正放 Seek 到 120 帧超长 GOP 尾部（1190ms）：即使预算设得很大（max_frames=1000），
  // 正放追帧期间也必须实时释放 <= target 的旧废帧，解码器帧池峰值仅占 1~2 帧而非 120 帧。
  class PoolPeakDecoder final : public hal::IVideoDecoder {
   public:
    hal::DecoderCapabilities query_capabilities() const noexcept override { return {}; }
    core::Status configure(const hal::DecoderConfig& /*config*/) override { return {}; }

    core::Status submit_packet(const EncodedPacket& packet) override {
      pending_.push_back(packet);
      return {};
    }

    core::Task<core::Expected<hal::DecodedFrame>> retrieve(
        const core::VideoToken& /*token*/) override {
      if (pending_.empty()) {
        co_return ErrorCode::not_ready;
      }
      const EncodedPacket packet = pending_.front();
      pending_.pop_front();
      core::BufferHandle handle = pool_.acquire();
      *handle.as<std::int64_t>() = packet.pts.count();
      if (pool_.live_count() > peak_in_use) {
        peak_in_use = pool_.live_count();
      }
      hal::DecodedFrame decoded;
      decoded.frame = core::FrameRef(std::move(handle));
      decoded.pts = packet.pts;
      co_return decoded;
    }

    core::Status flush() override {
      pending_.clear();
      return {};
    }

    std::chrono::nanoseconds latency() const noexcept override { return ms(1); }
    std::size_t fabricated_count() const noexcept { return pool_.fabricated_count(); }

    std::size_t peak_in_use = 0;

   private:
    std::deque<EncodedPacket> pending_;
    core::FrameBufferPool pool_{core::byte_buffer_traits(sizeof(std::int64_t))};
  };

  FakeSource source;
  source.seek_to_start = true;
  for (int i = 0; i < 120; ++i) {
    source.packets.push_back(make_packet(i * 10));
  }

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  DemuxStage demux(source, io, consumer,
                   DemuxStage::Config{StreamKind::video, 0, DemuxRange{}, 4});
  auto owned = std::make_unique<PoolPeakDecoder>();
  PoolPeakDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  VideoDecodeConfig config;
  config.reorder_budget.max_frames = 1000;
  config.reorder_budget.max_bytes = 0;
  VideoDecodeStage stage("decode", executor, std::move(owned), demux, config);

  const core::VideoResult res = core::sync_wait(stage.execute(make_token(1, 1185, 1)));
  ASSERT_EQ(res.status, core::StageStatus::ok);
  EXPECT_EQ(stamp_of(res), ms(1180).count());
  // 追赶 119 帧过程中帧池并发占用与真实分配数均恒定 <= 2，绝不囤积整段 GOP。
  EXPECT_TRUE(decoder->peak_in_use <= std::size_t{2});
  EXPECT_TRUE(decoder->fabricated_count() <= std::size_t{2});
}

TEST(VideoDecodeStage, LongGopReverseSubMicrosecondOffsetAfterRollbackDoesNotReturnEos) {
  // 复现 60fps 长 GOP（250 帧）倒放跨 GOP / 子窗口回退时，时间线 30fps 有理数取整与源帧 PTS
  // 存在亚微秒差（如 333ns）导致的黑帧 bug：
  // 回退后刚解出比 target 仅小 333ns 的帧时，安全点尚未满足（frames_.back().pts < target），
  // 但 last_decoded_pts_ + 1us >= target；若 evicted_before_target 未校验目标确实早于当前
  // 保留窗口，会在 gop_seek_armed_==false 时误判 end_of_stream 造成每 1 秒丢 1 帧黑屏。
  FakeSource source;
  source.keyframes = {ms(0), ms(300)};
  for (int i = 0; i < 40; ++i) {
    source.packets.push_back(make_packet(i * 10));
  }

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  DemuxStage demux(source, io, consumer,
                   DemuxStage::Config{StreamKind::video, 0, DemuxRange{}, 8});
  auto owned = std::make_unique<FakeDecoder>();

  core::InlineExecutor executor;
  VideoDecodeConfig config;
  config.reorder_budget.max_frames = 6;
  config.reorder_budget.max_bytes = 0;
  VideoDecodeStage stage("decode", executor, std::move(owned), demux, config);

  auto make_ns_request = [](std::chrono::nanoseconds ts) {
    core::ClipRequest req;
    req.clip_id = 1;
    req.source = 1;
    req.source_ts = ts;
    req.source_in = ms(350);
    req.source_out = ms(-1);
    req.reversed = true;
    return req;
  };

  core::TokenId id = 1;
  // 先从第二个 GOP（300ms）进入倒放。
  const core::VideoResult first = core::sync_wait(
      stage.execute(make_clip_token(1, make_ns_request(ms(300)), id++)));
  ASSERT_EQ(first.status, core::StageStatus::ok);
  EXPECT_EQ(stamp_of(first), ms(300).count());

  // 跨入第一个长 GOP（0..290ms），目标比帧 280ms 大 333ns（落在 1us 容差内但未达安全点），
  // 随后继续跨多个 6 帧淘汰边界倒放：每一帧都必须命中而非误判 EOS。
  const std::vector<std::int64_t> ms_targets{280, 270, 220, 210, 160, 150, 100, 90, 40, 0};
  for (std::int64_t target_ms : ms_targets) {
    const std::chrono::nanoseconds target_ns = ms(target_ms) + std::chrono::nanoseconds(333);
    const core::VideoResult res = core::sync_wait(
        stage.execute(make_clip_token(1, make_ns_request(target_ns), id++)));
    ASSERT_EQ(res.status, core::StageStatus::ok);
    EXPECT_EQ(stamp_of(res), ms(target_ms).count());
  }
}

TEST(VideoDecodeStage, SameGopForwardContinuationSkipsFlushAndSeek) {
  FakeSource source;
  source.keyframes = {ms(0), ms(100)};
  for (int i = 0; i < 20; ++i) {
    source.packets.push_back(make_packet(i * 10));
  }

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  DemuxStage demux(source, io, consumer,
                   DemuxStage::Config{StreamKind::video, 0, DemuxRange{}, 4, 8});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  VideoDecodeStage stage("decode", executor, std::move(owned), demux, VideoDecodeConfig{});

  auto make_fwd_request = [](std::int64_t ts_ms) {
    core::ClipRequest req;
    req.clip_id = 1;
    req.source = 1;
    req.source_ts = ms(ts_ms);
    req.source_in = ms(0);
    req.source_out = ms(200);
    req.reversed = false;
    return req;
  };

  // 代次 1：解码至 30ms（位于第 1 个 GOP 0..90ms 内）。
  const core::VideoResult r1 =
      core::sync_wait(stage.execute(make_clip_token(1, make_fwd_request(30), 1)));
  ASSERT_EQ(r1.status, core::StageStatus::ok);
  EXPECT_EQ(stamp_of(r1), ms(30).count());
  EXPECT_EQ(source.seek_calls, 1);
  EXPECT_EQ(decoder->flush_calls, 0);
  EXPECT_EQ(stage.flush_count(), std::uint64_t{0});

  const auto snap1 = stage.cursor_snapshot();
  EXPECT_TRUE(snap1.active);
  EXPECT_TRUE(snap1.can_continue_forward);
  ASSERT_TRUE(snap1.last_decoded_pts.has_value());
  EXPECT_TRUE(*snap1.last_decoded_pts >= ms(30));

  // 代次 2：软打断保留缓存后走同 GOP 前向续解到 70ms -> 0 次额外 seek，0 次 flush。
  demux.abort(/*preserve_cache=*/true);
  EXPECT_TRUE(demux.can_continue());
  demux.continue_after_epoch(2, ms(70));
  demux.clear_abort();

  const core::VideoResult r2 =
      core::sync_wait(stage.execute(make_clip_token(2, make_fwd_request(70), 2)));
  ASSERT_EQ(r2.status, core::StageStatus::ok);
  EXPECT_EQ(stamp_of(r2), ms(70).count());
  EXPECT_EQ(source.seek_calls, 1);
  EXPECT_EQ(decoder->flush_calls, 0);
  EXPECT_EQ(stage.flush_count(), std::uint64_t{0});

  // 代次 3：跨 GOP 硬定位到 140ms -> 正常执行 1 次 flush 并准确出帧。
  ASSERT_TRUE(source.seek(SourceReadContext{0, 3}, ms(140)).ok());
  demux.reset_after_reposition(3, ms(140));
  const core::VideoResult r3 =
      core::sync_wait(stage.execute(make_clip_token(3, make_fwd_request(140), 3)));
  ASSERT_EQ(r3.status, core::StageStatus::ok);
  EXPECT_EQ(stamp_of(r3), ms(140).count());
  EXPECT_EQ(source.seek_calls, 2);
  EXPECT_EQ(decoder->flush_calls, 1);
  EXPECT_EQ(stage.flush_count(), std::uint64_t{1});
}

TEST(VideoDecodeStage, DroppedCachePreventsContinuationAndForcesSafeReset) {
  FakeSource source;
  source.keyframes = {ms(0), ms(100)};
  for (int i = 0; i < 20; ++i) {
    source.packets.push_back(make_packet(i * 10));
  }

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  DemuxStage demux(source, io, consumer,
                   DemuxStage::Config{StreamKind::video, 0, DemuxRange{}, 4, 8});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  VideoDecodeStage stage("decode", executor, std::move(owned), demux, VideoDecodeConfig{});

  auto make_fwd_request = [](std::int64_t ts_ms) {
    core::ClipRequest req;
    req.clip_id = 1;
    req.source = 1;
    req.source_ts = ms(ts_ms);
    req.source_in = ms(0);
    req.source_out = ms(200);
    req.reversed = false;
    return req;
  };

  const core::VideoResult r1 =
      core::sync_wait(stage.execute(make_clip_token(1, make_fwd_request(30), 1)));
  ASSERT_EQ(r1.status, core::StageStatus::ok);
  EXPECT_TRUE(demux.can_continue());

  // 硬打断清空预读缓存后，can_continue 必须变 false，防止丢包续解。
  demux.abort(/*preserve_cache=*/false);
  EXPECT_FALSE(demux.can_continue());

  // 走硬定位恢复后，can_continue 恢复 true 且帧精确。
  ASSERT_TRUE(source.seek(SourceReadContext{0, 2}, ms(70)).ok());
  demux.reset_after_reposition(2, ms(70));
  demux.clear_abort();
  EXPECT_TRUE(demux.can_continue());

  const core::VideoResult r2 =
      core::sync_wait(stage.execute(make_clip_token(2, make_fwd_request(70), 2)));
  ASSERT_EQ(r2.status, core::StageStatus::ok);
  EXPECT_EQ(stamp_of(r2), ms(70).count());
  EXPECT_EQ(decoder->flush_calls, 1);
}
