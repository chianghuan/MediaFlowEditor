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
