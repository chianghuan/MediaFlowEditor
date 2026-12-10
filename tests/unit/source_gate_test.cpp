// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

#include "mediaflow/editor/source_gate.hpp"
#include "mediaflow/editor/source_runtime.hpp"
#include "support/test_framework.hpp"

namespace {

namespace core = mediaflow::core;
namespace editor = mediaflow::editor;
namespace ffmpeg = mediaflow::ffmpeg;
namespace pipeline = mediaflow::pipeline;

using pipeline::SourceReadContext;

constexpr std::chrono::milliseconds kStep{40};
constexpr int kGop = 10;

// 可控读取器：按「关键帧间隔」实现 seek，记录并发进入次数。
// 每次取包故意休眠，便于多线程用例观察到是否被串行化。
class FakeReader final : public editor::SourceReader {
 public:
  explicit FakeReader(int packet_count) : count_(packet_count) {}

  core::Expected<ffmpeg::ContainerInfo> open(const std::string& /*path*/) override {
    return info_;
  }

  void close() noexcept override {}

  const ffmpeg::ContainerInfo& info() const noexcept override { return info_; }

  core::Task<core::Expected<ffmpeg::EncodedPacket>> next_packet(
      ffmpeg::StreamKind kind) override {
    const int active = active_.fetch_add(1) + 1;
    int expected = max_active_.load();
    while (active > expected && !max_active_.compare_exchange_weak(expected, active)) {
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    active_.fetch_sub(1);

    if (index_ >= count_) {
      co_return core::ErrorCode::container_eof;
    }
    ffmpeg::EncodedPacket packet;
    packet.kind = kind;
    packet.pts = kStep * index_;
    packet.dts = packet.pts;
    packet.is_key_frame = index_ % kGop == 0;
    ++index_;
    co_return packet;
  }

  core::Status seek(std::chrono::nanoseconds timeline_ts) override {
    ++seek_calls;
    const int raw = static_cast<int>(timeline_ts / kStep);
    const int clamped = std::max(0, std::min(raw, count_));
    index_ = clamped - clamped % kGop;
    return {};
  }

  core::Status flush() override {
    ++flush_calls;
    return {};
  }

  std::uint64_t epoch() const noexcept override { return 0; }

  void abort_reads(bool /*abort*/) noexcept override {}

  int max_concurrent() const noexcept { return max_active_.load(); }
  int seek_calls = 0;
  int flush_calls = 0;

 private:
  ffmpeg::ContainerInfo info_{};
  std::atomic<int> active_{0};
  std::atomic<int> max_active_{0};
  int index_ = 0;
  int count_;
};

// 可注入延迟的读取器：在途读按配置延迟阻塞；abort 置位时立即以 cancelled 收束，
// 用于验证 barrier 打断阻塞 IO 后 seek/flush 有界返回、读取可恢复。
class BlockingReader final : public editor::SourceReader {
 public:
  BlockingReader(int packet_count, std::chrono::milliseconds delay)
      : count_(packet_count), delay_(delay) {}

  core::Expected<ffmpeg::ContainerInfo> open(const std::string& /*path*/) override {
    return info_;
  }

  void close() noexcept override {}

  const ffmpeg::ContainerInfo& info() const noexcept override { return info_; }

  core::Task<core::Expected<ffmpeg::EncodedPacket>> next_packet(
      ffmpeg::StreamKind kind) override {
    reads.fetch_add(1);
    std::unique_lock<std::mutex> lock(mutex_);
    if (delivered_ >= count_) {
      co_return core::ErrorCode::container_eof;
    }
    // 等到延迟耗尽（模拟慢 IO）或被 abort 打断。
    cv_.wait_for(lock, delay_, [this] { return abort_flag_; });
    if (abort_flag_) {
      co_return core::ErrorCode::cancelled;
    }
    ffmpeg::EncodedPacket packet;
    packet.kind = kind;
    packet.pts = kStep * delivered_;
    packet.dts = packet.pts;
    packet.is_key_frame = true;
    ++delivered_;
    co_return packet;
  }

  core::Status seek(std::chrono::nanoseconds timeline_ts) override {
    std::lock_guard<std::mutex> lock(mutex_);
    ++seek_calls;
    const int raw = static_cast<int>(timeline_ts / kStep);
    delivered_ = std::max(0, std::min(raw, count_));
    return {};
  }

  core::Status flush() override { return {}; }

  std::uint64_t epoch() const noexcept override { return 0; }

  void abort_reads(bool abort) noexcept override {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      abort_flag_ = abort;
    }
    cv_.notify_all();
  }

  void set_delay(std::chrono::milliseconds delay) {
    std::lock_guard<std::mutex> lock(mutex_);
    delay_ = delay;
  }

  std::atomic<int> reads{0};
  int seek_calls = 0;

 private:
  ffmpeg::ContainerInfo info_{};
  std::mutex mutex_;
  std::condition_variable cv_;
  bool abort_flag_ = false;
  int count_;
  std::chrono::milliseconds delay_;
  int delivered_ = 0;
};

}  // namespace

TEST(SourceGate, RepositionAlignsAllConsumersWithOnePhysicalSeek) {
  FakeReader reader(40);
  editor::SourceGate gate(reader);
  const SourceReadContext video{1, 0};
  const SourceReadContext audio{2, 0};

  // 两条链各自建立起始游标。
  ASSERT_TRUE(gate.seek(video, std::chrono::nanoseconds::zero()).ok());
  ASSERT_TRUE(gate.seek(audio, std::chrono::nanoseconds::zero()).ok());
  const int seeks_before = reader.seek_calls;

  gate.abort_in_flight();
  ASSERT_TRUE(gate.reposition(4, std::chrono::milliseconds(400)).ok());
  EXPECT_EQ(reader.seek_calls, seeks_before + 1);
  EXPECT_EQ(gate.stats().repositions, 1u);
  EXPECT_EQ(gate.stats().seeks, static_cast<std::uint64_t>(seeks_before) + 1u);

  // 旧代次事务不触碰 reader，也不得到任何包。
  const auto stale = gate.read({1, 3}, ffmpeg::StreamKind::video);
  EXPECT_FALSE(stale.has_value());
  EXPECT_EQ(stale.error(), core::ErrorCode::cancelled);
  EXPECT_EQ(reader.seek_calls, seeks_before + 1);

  // 两个消费者都从 barrier 落点继续，不需要各自再次定位。
  const auto first_video = gate.read({1, 4}, ffmpeg::StreamKind::video);
  ASSERT_TRUE(first_video.has_value());
  EXPECT_EQ(first_video.value().packet.pts, std::chrono::milliseconds(400));
  const auto first_audio = gate.read({2, 4}, ffmpeg::StreamKind::audio);
  ASSERT_TRUE(first_audio.has_value());
  EXPECT_EQ(first_audio.value().packet.pts, std::chrono::milliseconds(400));
  EXPECT_EQ(gate.stats().repositions, 1u);
}

TEST(SourceGate, SeekMovesPhysicalCursorAndCounts) {
  FakeReader reader(40);
  editor::SourceGate gate(reader);
  const SourceReadContext consumer{1, 0};

  // 400ms 正好落在关键帧上，读取从该帧开始。
  ASSERT_TRUE(gate.seek(consumer, std::chrono::milliseconds(400)).ok());
  auto packet = gate.read(consumer, ffmpeg::StreamKind::video);
  ASSERT_TRUE(packet.has_value());
  EXPECT_EQ(packet.value().packet.pts, std::chrono::milliseconds(400));
  EXPECT_EQ(gate.stats().seeks, 1u);
  EXPECT_EQ(gate.stats().reads, 1u);
}

TEST(SourceGate, KeepsPerConsumerSequencesWithoutSplitting) {
  FakeReader reader(20);
  editor::SourceGate gate(reader);
  const SourceReadContext a{1, 0};
  const SourceReadContext b{2, 0};

  ASSERT_TRUE(gate.seek(a, std::chrono::nanoseconds::zero()).ok());
  ASSERT_TRUE(gate.seek(b, std::chrono::nanoseconds::zero()).ok());

  std::vector<std::chrono::nanoseconds> sequence_a;
  std::vector<std::chrono::nanoseconds> sequence_b;
  bool a_done = false;
  bool b_done = false;
  for (int round = 0; round < 64 && !(a_done && b_done); ++round) {
    if (!a_done) {
      auto packet = gate.read(a, ffmpeg::StreamKind::video);
      if (packet) {
        sequence_a.push_back(packet.value().packet.pts);
      } else {
        ASSERT_EQ(packet.error(), core::ErrorCode::container_eof);
        a_done = true;
      }
    }
    if (!b_done) {
      auto packet = gate.read(b, ffmpeg::StreamKind::video);
      if (packet) {
        sequence_b.push_back(packet.value().packet.pts);
      } else {
        ASSERT_EQ(packet.error(), core::ErrorCode::container_eof);
        b_done = true;
      }
    }
  }

  // 两条链各自拿到完整、无重复、按解码顺序的包序列（不被另一消费者抢走）。
  ASSERT_EQ(sequence_a.size(), 20u);
  ASSERT_EQ(sequence_b.size(), 20u);
  for (std::size_t i = 0; i < sequence_a.size(); ++i) {
    EXPECT_EQ(sequence_a[i], kStep * static_cast<int>(i));
    EXPECT_EQ(sequence_b[i], kStep * static_cast<int>(i));
  }
  EXPECT_TRUE(gate.stats().cursor_switches >= 2);
  EXPECT_TRUE(gate.stats().skipped_packets > 0);
}

TEST(SourceGate, SerializesConcurrentReads) {
  FakeReader reader(1000);
  editor::SourceGate gate(reader);

  std::atomic<int> delivered{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&gate, &delivered, t] {
      const SourceReadContext consumer{static_cast<std::uint64_t>(t + 1), 0};
      gate.seek(consumer, std::chrono::nanoseconds::zero());
      for (int i = 0; i < 20; ++i) {
        auto packet = gate.read(consumer, ffmpeg::StreamKind::video);
        if (packet) {
          ++delivered;
        }
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }

  // 物理读取不会并发进入读者。
  EXPECT_EQ(reader.max_concurrent(), 1);
  EXPECT_TRUE(delivered > 0);
}

TEST(SourceGate, RejectsStaleEpochWithoutMovingCursor) {
  FakeReader reader(40);
  editor::SourceGate gate(reader);

  gate.advance_epoch(3);

  auto stale_read = gate.read({7, 2}, ffmpeg::StreamKind::video);
  EXPECT_FALSE(stale_read.has_value());
  EXPECT_EQ(stale_read.error(), core::ErrorCode::cancelled);

  auto stale_seek = gate.seek({7, 2}, std::chrono::milliseconds(400));
  EXPECT_FALSE(stale_seek.ok());
  EXPECT_EQ(stale_seek.error(), core::ErrorCode::cancelled);

  auto stale_flush = gate.flush({7, 2});
  EXPECT_FALSE(stale_flush.ok());
  EXPECT_EQ(stale_flush.error(), core::ErrorCode::cancelled);

  // 旧代次没有触碰物理读取器或交付游标。
  EXPECT_EQ(reader.seek_calls, 0);
  EXPECT_EQ(reader.flush_calls, 0);
  EXPECT_EQ(gate.stats().stale_rejections, 3u);

  // 新代次正常读取。
  auto fresh = gate.read({7, 3}, ffmpeg::StreamKind::video);
  ASSERT_TRUE(fresh.has_value());
  EXPECT_EQ(fresh.value().packet.pts, std::chrono::milliseconds(0));
}

TEST(SourceGate, FlushResetsCursorAndCounts) {
  FakeReader reader(40);
  editor::SourceGate gate(reader);
  const SourceReadContext consumer{1, 0};

  ASSERT_TRUE(gate.seek(consumer, std::chrono::nanoseconds::zero()).ok());
  auto first = gate.read(consumer, ffmpeg::StreamKind::video);
  ASSERT_TRUE(first.has_value());

  ASSERT_TRUE(gate.flush(consumer).ok());
  EXPECT_EQ(reader.flush_calls, 1);
  EXPECT_EQ(gate.stats().flushes, 1u);
}

TEST(SourceGate, AbortUnblocksInFlightReadAndSeekRecovers) {
  BlockingReader reader(3, std::chrono::seconds(5));
  editor::SourceGate gate(reader);
  const SourceReadContext consumer{1, 0};

  std::atomic<int> outcome{-1};
  std::thread worker([&] {
    auto packet = gate.read(consumer, ffmpeg::StreamKind::video);
    outcome.store(packet ? 0 : static_cast<int>(packet.error()));
  });
  while (reader.reads.load() == 0) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  // barrier 语义：先打断在途阻塞读，再在同一 Source 上定位；两步都必须有界返回。
  const auto start = std::chrono::steady_clock::now();
  gate.abort_in_flight();
  const core::Status sought = gate.seek(consumer, std::chrono::nanoseconds::zero());
  worker.join();
  const auto elapsed = std::chrono::steady_clock::now() - start;

  EXPECT_TRUE(sought.ok());
  EXPECT_EQ(outcome.load(), static_cast<int>(core::ErrorCode::cancelled));
  // 注入延迟 5s；打断 + 定位应在 1s 内完成。
  EXPECT_TRUE(elapsed < std::chrono::seconds(1));

  // 复位后读取恢复：seek 已清除打断标志并回到起点。
  reader.set_delay(std::chrono::milliseconds::zero());
  auto packet = gate.read(consumer, ffmpeg::StreamKind::video);
  ASSERT_TRUE(packet.has_value());
  EXPECT_EQ(packet.value().packet.pts, std::chrono::nanoseconds::zero());

  // 打断不影响正常 EOF：余下包读完后仍返回 container_eof。
  int delivered = 1;
  for (;;) {
    auto next = gate.read(consumer, ffmpeg::StreamKind::video);
    if (!next) {
      EXPECT_EQ(next.error(), core::ErrorCode::container_eof);
      break;
    }
    ++delivered;
    ASSERT_TRUE(delivered <= 3);
  }
  EXPECT_EQ(delivered, 3);
}
