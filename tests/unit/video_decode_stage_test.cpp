#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/core/runtime/stage.hpp"
#include "mediaflow/core/runtime/token.hpp"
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

  core::Expected<SourcePacket> next(StreamKind /*kind*/) override {
    if (index_ >= packets.size()) {
      return ErrorCode::container_eof;
    }
    return packets[index_++];
  }

  core::Status seek(std::chrono::nanoseconds timeline_ts) override {
    ++seek_calls;
    index_ = 0;
    while (index_ < packets.size() && packets[index_].packet.pts < timeline_ts) {
      ++index_;
    }
    return {};
  }

  core::Status flush() override {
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
      const core::Token& /*token*/) override {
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

core::Token make_token(std::uint64_t epoch, std::int64_t pts_ms, core::TokenId id = 1) {
  core::Token token;
  token.id = id;
  token.epoch = epoch;
  token.timeline_ts = ms(pts_ms);
  return token;
}

std::int64_t stamp_of(const core::StageResult& result) {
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
                   DemuxStage::Config{StreamKind::video, DemuxRange{}, 4});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  VideoDecodeConfig config;
  config.decoder.width = 64;
  config.decoder.height = 48;

  VideoDecodeStage stage("decode", executor, std::move(owned), demux, config);

  for (int index = 0; index < 300; ++index) {
    const core::StageResult result =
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

TEST(VideoDecodeStage, PresentsBFramesInPtsOrder) {
  // 解码顺序 I0、P133、B66、B33、B100。
  FakeSource source;
  source.packets = {make_packet(0), make_packet(133), make_packet(66), make_packet(33),
                    make_packet(100)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  DemuxStage demux(source, io, consumer,
                   DemuxStage::Config{StreamKind::video, DemuxRange{}, 8});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  VideoDecodeConfig config;
  VideoDecodeStage stage("decode", executor, std::move(owned), demux, config);

  const std::vector<std::int64_t> targets{0, 33, 66, 100, 133};
  for (std::size_t index = 0; index < targets.size(); ++index) {
    const core::StageResult result =
        core::sync_wait(stage.execute(make_token(1, targets[index], index + 1)));
    ASSERT_EQ(result.status, core::StageStatus::ok);
    // 每个 token 拿到不晚于目标的最近呈现帧，且按呈现顺序前进。
    EXPECT_EQ(stamp_of(result), ms(targets[index]).count());
  }
  EXPECT_EQ(decoder->configure_calls, 1);
}

TEST(VideoDecodeStage, EpochChangeFlushesAndContinuesFromSeek) {
  FakeSource source;
  source.packets = {make_packet(0), make_packet(33), make_packet(66)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  DemuxStage demux(source, io, consumer,
                   DemuxStage::Config{StreamKind::video, DemuxRange{}, 4});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  VideoDecodeConfig config;
  VideoDecodeStage stage("decode", executor, std::move(owned), demux, config);

  const core::StageResult first = core::sync_wait(stage.execute(make_token(1, 0)));
  ASSERT_EQ(first.status, core::StageStatus::ok);
  EXPECT_EQ(stamp_of(first), ms(0).count());

  const core::StageResult second = core::sync_wait(stage.execute(make_token(1, 33, 2)));
  ASSERT_EQ(second.status, core::StageStatus::ok);
  EXPECT_EQ(stamp_of(second), ms(33).count());
  EXPECT_EQ(decoder->flush_calls, 0);

  // 代次变化：先 flush，再按新目标重新定位。
  const core::StageResult third = core::sync_wait(stage.execute(make_token(2, 66, 3)));
  ASSERT_EQ(third.status, core::StageStatus::ok);
  EXPECT_EQ(stamp_of(third), ms(66).count());
  EXPECT_EQ(decoder->flush_calls, 1);
  EXPECT_EQ(decoder->configure_calls, 1);
  EXPECT_EQ(source.seek_calls, 2);
}

TEST(VideoDecodeStage, DiscontinuityFlushesDecoder) {
  FakeSource source;
  source.packets = {make_packet(0), make_packet(33, true), make_packet(66)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  DemuxStage demux(source, io, consumer,
                   DemuxStage::Config{StreamKind::video, DemuxRange{}, 4});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  VideoDecodeConfig config;
  VideoDecodeStage stage("decode", executor, std::move(owned), demux, config);

  const core::StageResult first = core::sync_wait(stage.execute(make_token(1, 0)));
  ASSERT_EQ(first.status, core::StageStatus::ok);

  const core::StageResult second = core::sync_wait(stage.execute(make_token(1, 33, 2)));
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
                   DemuxStage::Config{StreamKind::video, DemuxRange{}, 4});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();
  decoder->fail_retrieve = true;

  core::InlineExecutor executor;
  VideoDecodeConfig config;
  VideoDecodeStage stage("decode", executor, std::move(owned), demux, config);

  const core::StageResult failed = core::sync_wait(stage.execute(make_token(1, 0)));
  EXPECT_EQ(failed.status, core::StageStatus::failed);
  EXPECT_EQ(failed.error, core::StageError::execution_failed);
  EXPECT_TRUE(&stage.decoder() == decoder);

  // 失败不销毁解码器：下一次代次切换后仍可继续出帧。
  decoder->fail_retrieve = false;
  const core::StageResult recovered = core::sync_wait(stage.execute(make_token(2, 33, 2)));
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
                   DemuxStage::Config{StreamKind::video, DemuxRange{}, 4});
  auto owned = std::make_unique<FakeDecoder>();

  core::InlineExecutor executor;
  VideoDecodeConfig config;
  VideoDecodeStage stage("decode", executor, std::move(owned), demux, config);

  const core::StageResult result = core::sync_wait(stage.execute(make_token(1, 0)));
  EXPECT_EQ(result.status, core::StageStatus::missing);
}
