// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/editor/source_runtime.hpp"
#include "support/test_framework.hpp"

namespace {

namespace core = mediaflow::core;
namespace editor = mediaflow::editor;
namespace ffmpeg = mediaflow::ffmpeg;
namespace pipeline = mediaflow::pipeline;

// 测试素材不入库：未设置 MEDIAFLOW_TEST_MEDIA 时整组跳过并打印原因。
const char* require_media() {
  const char* path = std::getenv("MEDIAFLOW_TEST_MEDIA");
  if (path == nullptr || *path == '\0') {
    std::fprintf(stderr, "    skipped: MEDIAFLOW_TEST_MEDIA not set\n");
    return nullptr;
  }
  return path;
}

// 读取器调用记录独立于实例存在：Runtime 销毁后仍能断言次数。
struct ReaderLog {
  int opens = 0;
  int closes = 0;
  std::vector<std::string> paths;
};

// 可控读取器：按构造标记决定首开是否失败，便于验证半初始化路径。
class FakeReader final : public editor::SourceReader {
 public:
  FakeReader(ReaderLog& log, bool fail_open) : log_(log), fail_open_(fail_open) {}

  core::Expected<ffmpeg::ContainerInfo> open(const std::string& path) override {
    ++log_.opens;
    log_.paths.push_back(path);
    if (fail_open_) {
      return core::ErrorCode::container_open_failed;
    }
    info_ = ffmpeg::ContainerInfo{};
    info_.duration = std::chrono::seconds(2);
    return info_;
  }

  void close() noexcept override {
    ++log_.closes;
    info_ = ffmpeg::ContainerInfo{};
  }

  const ffmpeg::ContainerInfo& info() const noexcept override { return info_; }

  // 注册表用例不走读取路径；返回 EOF 以满足契约。
  core::Task<core::Expected<ffmpeg::EncodedPacket>> next_packet(
      ffmpeg::StreamKind /*kind*/) override {
    co_return core::ErrorCode::container_eof;
  }

  core::Status seek(std::chrono::nanoseconds /*timeline_ts*/) override { return {}; }

  core::Status flush() override { return {}; }

  std::uint64_t epoch() const noexcept override { return 0; }

  void abort_reads(bool /*abort*/) noexcept override {}

 private:
  ReaderLog& log_;
  bool fail_open_;
  ffmpeg::ContainerInfo info_{};
};

// 门控输出与独立读取器的帧序列必须一致；EOF 也必须同步出现。
// 只比较呈现时间与关键帧标记：重复 seek 会让读取器内部对 dts 的展开产生
// 1ns 级舍入差异，但那不影响帧的身份与顺序。
bool same_packet(const core::Expected<pipeline::SourcePacket>& gated,
                 const core::Expected<ffmpeg::EncodedPacket>& direct) {
  if (gated.has_value() != direct.has_value()) {
    return false;
  }
  if (!direct.has_value()) {
    return true;
  }
  return gated.value().packet.pts == direct.value().pts &&
         gated.value().packet.is_key_frame == direct.value().is_key_frame;
}

}  // namespace

TEST(SourceRuntimeRegistry, ReusesOneRuntimePerSource) {
  ReaderLog log;
  editor::SourceRuntimeRegistry registry(
      [&log](const editor::SourceOpenOptions&) { return std::make_unique<FakeReader>(log, false); });

  auto first = registry.acquire(7, "a.mp4");
  ASSERT_TRUE(first.has_value());
  auto second = registry.acquire(7, "a.mp4");
  ASSERT_TRUE(second.has_value());

  EXPECT_TRUE(first.value() == second.value());
  EXPECT_EQ(log.opens, 1);
  ASSERT_EQ(log.paths.size(), 1u);
  EXPECT_EQ(log.paths[0], std::string("a.mp4"));
  EXPECT_EQ(registry.size(), 1u);
  EXPECT_EQ(registry.stats().opens, 1u);
  EXPECT_EQ(first.value()->info().duration, std::chrono::seconds(2));
}

TEST(SourceRuntimeRegistry, OpensDistinctSourcesSeparately) {
  ReaderLog log;
  editor::SourceRuntimeRegistry registry(
      [&log](const editor::SourceOpenOptions&) { return std::make_unique<FakeReader>(log, false); });

  auto first = registry.acquire(1, "a.mp4");
  auto second = registry.acquire(2, "b.mp4");
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(second.has_value());

  EXPECT_TRUE(first.value() != second.value());
  EXPECT_EQ(log.opens, 2);
  EXPECT_EQ(registry.size(), 2u);
  EXPECT_EQ(registry.stats().opens, 2u);
}

TEST(SourceRuntimeRegistry, ClosesEachRuntimeOnce) {
  ReaderLog log;
  editor::SourceRuntimeRegistry registry(
      [&log](const editor::SourceOpenOptions&) { return std::make_unique<FakeReader>(log, false); });

  ASSERT_TRUE(registry.acquire(1, "a.mp4").has_value());
  ASSERT_TRUE(registry.acquire(2, "b.mp4").has_value());

  registry.close(1);
  registry.close(2);
  EXPECT_EQ(log.closes, 2);
  EXPECT_EQ(registry.stats().closes, 2u);
  EXPECT_EQ(registry.size(), 0u);
  EXPECT_TRUE(registry.find(1) == nullptr);
  EXPECT_TRUE(registry.find(2) == nullptr);

  // 重复关闭不重复计数。
  registry.close(1);
  EXPECT_EQ(registry.stats().closes, 2u);
}

TEST(SourceRuntimeRegistry, FailedOpenLeavesNoEntry) {
  ReaderLog log;
  int created = 0;
  editor::SourceRuntimeRegistry registry([&log, &created](const editor::SourceOpenOptions&) {
    return std::make_unique<FakeReader>(log, ++created == 1);
  });

  auto failed = registry.acquire(3, "missing.mp4");
  EXPECT_FALSE(failed.has_value());
  EXPECT_EQ(failed.error(), core::ErrorCode::container_open_failed);
  EXPECT_EQ(log.opens, 1);
  EXPECT_EQ(log.closes, 0);
  EXPECT_EQ(registry.size(), 0u);
  EXPECT_TRUE(registry.find(3) == nullptr);
  EXPECT_EQ(registry.stats().opens, 0u);

  // 修正输入后重新尝试：失败条目已销毁，不会被误复用。
  auto retried = registry.acquire(3, "missing.mp4");
  ASSERT_TRUE(retried.has_value());
  EXPECT_EQ(log.opens, 2);
  EXPECT_EQ(registry.size(), 1u);
  EXPECT_EQ(registry.stats().opens, 1u);
}

TEST(SourceRuntimeRegistry, DestructorClosesOpenSources) {
  ReaderLog log;
  {
    editor::SourceRuntimeRegistry registry(
        [&log](const editor::SourceOpenOptions&) { return std::make_unique<FakeReader>(log, false); });
    ASSERT_TRUE(registry.acquire(1, "a.mp4").has_value());
    EXPECT_EQ(log.closes, 0);
  }
  EXPECT_EQ(log.closes, 1);
}

// 同一素材、不同源起点的两个消费者交错读取，共享一个物理读取器；
// 每一步都必须与各自独占读取器的输出一致，且不发生队列串扰或假 EOS。
TEST(SourceGate, MatchesIndependentReadersAcrossConsumers) {
  const char* media = require_media();
  if (media == nullptr) {
    return;
  }

  editor::SourceRuntimeRegistry registry;
  auto acquired = registry.acquire(9, media);
  ASSERT_TRUE(acquired.has_value());
  editor::SourceRuntime& runtime = *acquired.value();

  ffmpeg::MediaStreamReader reference_a;
  ffmpeg::MediaStreamReader reference_b;
  ASSERT_TRUE(reference_a.open(media).has_value());
  ASSERT_TRUE(reference_b.open(media).has_value());

  const pipeline::SourceReadContext a{1, 0};
  const pipeline::SourceReadContext b{2, 0};
  const auto start_a = std::chrono::nanoseconds::zero();
  const auto start_b = std::chrono::milliseconds(200);

  ASSERT_TRUE(runtime.gate().seek(a, start_a).ok());
  ASSERT_TRUE(runtime.gate().seek(b, start_b).ok());
  ASSERT_TRUE(reference_a.seek(start_a).ok());
  ASSERT_TRUE(reference_b.seek(start_b).ok());

  for (int round = 0; round < 16; ++round) {
    auto gated_a = runtime.gate().read(a, ffmpeg::StreamKind::video);
    auto direct_a = core::sync_wait(reference_a.next_packet(ffmpeg::StreamKind::video));
    ASSERT_TRUE(same_packet(gated_a, direct_a));

    auto gated_b = runtime.gate().read(b, ffmpeg::StreamKind::video);
    auto direct_b = core::sync_wait(reference_b.next_packet(ffmpeg::StreamKind::video));
    ASSERT_TRUE(same_packet(gated_b, direct_b));

    if (!direct_a.has_value() || !direct_b.has_value()) {
      break;
    }
  }

  // 每轮都切换租约：物理定位与已交付包跳过都被计入，且未伪造读取。
  const editor::SourceGateStats& stats = runtime.gate().stats();
  EXPECT_TRUE(stats.cursor_switches >= 4);
  EXPECT_TRUE(stats.skipped_packets > 0);
  EXPECT_TRUE(stats.reads >= stats.cursor_switches);
}
