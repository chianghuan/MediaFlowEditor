// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "mediaflow/editor/epoch_barrier.hpp"
#include "support/test_framework.hpp"

namespace {

namespace core = mediaflow::core;
namespace editor = mediaflow::editor;

// 控制线程阶段里带停顿的参与者：模拟图与音频预渲染的本地收束。
class SlowParticipant final : public editor::FlowEpochParticipant {
 public:
  SlowParticipant(std::function<void(std::uint64_t)> publish, std::chrono::milliseconds delay)
      : publish_(std::move(publish)), delay_(delay) {}

  void quiesce(std::uint64_t epoch, std::chrono::nanoseconds /*target*/) override {
    // D5 第 1 步：新代次立即可见，随后才停发旧请求。
    publish_(epoch);
    std::this_thread::sleep_for(delay_);
  }

  core::Status reset_local(std::uint64_t /*epoch*/, std::chrono::nanoseconds /*target*/) override {
    std::this_thread::sleep_for(delay_);
    return {};
  }

  void resume(std::uint64_t /*epoch*/) override { std::this_thread::sleep_for(delay_ / 4); }

 private:
  std::function<void(std::uint64_t)> publish_;
  std::chrono::milliseconds delay_;
};

class RecordingParticipant final : public editor::FlowEpochParticipant {
 public:
  RecordingParticipant(std::string name, std::vector<std::string>& log) : name_(std::move(name)), log_(log) {}

  void quiesce(std::uint64_t epoch, std::chrono::nanoseconds target) override {
    log_.push_back(name_ + ":quiesce:" + std::to_string(epoch) + ":" + std::to_string(target.count()));
    if (on_quiesce) {
      on_quiesce();
    }
  }

  core::Status reset_local(std::uint64_t epoch, std::chrono::nanoseconds target) override {
    log_.push_back(name_ + ":reset:" + std::to_string(epoch) + ":" + std::to_string(target.count()));
    if (fail_reset) {
      return core::ErrorCode::decode_failed;
    }
    return {};
  }

  void resume(std::uint64_t epoch) override {
    log_.push_back(name_ + ":resume:" + std::to_string(epoch));
  }

  std::function<void()> on_quiesce;
  bool fail_reset = false;

 private:
  std::string name_;
  std::vector<std::string>& log_;
};

}  // namespace

TEST(FlowEpochBarrier, RunsPhasesInFixedOrderAcrossParticipants) {
  std::vector<std::string> log;
  RecordingParticipant first("a", log);
  RecordingParticipant second("b", log);
  editor::FlowEpochBarrier barrier;
  barrier.add_participant(&first);
  barrier.add_participant(&second);
  barrier.set_source_positioner([&log](std::uint64_t epoch, std::chrono::nanoseconds target) {
    log.push_back("source:" + std::to_string(epoch) + ":" + std::to_string(target.count()));
    return core::Status{};
  });

  const core::Status status = barrier.run(3, std::chrono::milliseconds(1500));
  EXPECT_TRUE(status.ok());
  EXPECT_FALSE(barrier.running());
  EXPECT_EQ(barrier.stats().runs, 1u);

  // 阶段固定：全部 quiesce -> Source 定位 -> 全部本地重置 -> 全部恢复。
  const std::vector<std::string> expected{
      "a:quiesce:3:1500000000", "b:quiesce:3:1500000000",
      "source:3:1500000000",
      "a:reset:3:1500000000", "b:reset:3:1500000000",
      "a:resume:3", "b:resume:3"};
  ASSERT_EQ(log.size(), expected.size());
  for (std::size_t index = 0; index < expected.size(); ++index) {
    EXPECT_EQ(log[index], expected[index]);
  }
}

TEST(FlowEpochBarrier, RejectsReentrantRunWithoutTouchingPhases) {
  std::vector<std::string> log;
  RecordingParticipant participant("a", log);
  editor::FlowEpochBarrier barrier;
  barrier.add_participant(&participant);
  barrier.set_source_positioner([](std::uint64_t, std::chrono::nanoseconds) {
    return core::Status{};
  });

  core::Status nested{};
  bool nested_rejected = false;
  participant.on_quiesce = [&] {
    // 屏障执行期间到达的重复事件必须被拒绝，且不调用任何阶段。
    nested = barrier.run(4, std::chrono::milliseconds(10));
    nested_rejected = !nested.ok() && barrier.running();
  };

  ASSERT_TRUE(barrier.run(3, std::chrono::milliseconds(100)).ok());
  EXPECT_TRUE(nested_rejected);
  EXPECT_EQ(static_cast<int>(nested.error()), static_cast<int>(core::ErrorCode::not_ready));
  EXPECT_EQ(barrier.stats().rejections, 1u);
  EXPECT_EQ(barrier.stats().runs, 1u);
  // 只有外层事件走完了阶段。
  EXPECT_EQ(log.size(), 3u);
}

TEST(FlowEpochBarrier, AbortsOnPositionerFailureWithoutResettingOrResuming) {
  std::vector<std::string> log;
  RecordingParticipant participant("a", log);
  editor::FlowEpochBarrier barrier;
  barrier.add_participant(&participant);
  barrier.set_source_positioner(
      [](std::uint64_t, std::chrono::nanoseconds) { return core::Status{core::ErrorCode::container_seek_failed}; });

  const core::Status status = barrier.run(2, std::chrono::milliseconds(50));
  EXPECT_FALSE(status.ok());
  EXPECT_EQ(static_cast<int>(status.error()), static_cast<int>(core::ErrorCode::container_seek_failed));
  EXPECT_EQ(barrier.stats().failures, 1u);
  EXPECT_FALSE(barrier.running());
  // 定位失败后不得重置本地状态，更不得恢复发放。
  ASSERT_EQ(log.size(), 1u);
  EXPECT_EQ(log[0], "a:quiesce:2:50000000");
}

TEST(FlowEpochBarrier, AbortsOnResetFailureWithoutResuming) {
  std::vector<std::string> log;
  RecordingParticipant first("a", log);
  RecordingParticipant second("b", log);
  second.fail_reset = true;
  editor::FlowEpochBarrier barrier;
  barrier.add_participant(&first);
  barrier.add_participant(&second);
  barrier.set_source_positioner([](std::uint64_t, std::chrono::nanoseconds) {
    return core::Status{};
  });

  EXPECT_FALSE(barrier.run(1, std::chrono::nanoseconds::zero()).ok());
  for (const std::string& event : log) {
    EXPECT_TRUE(event.find(":resume:") == std::string::npos);
  }
  EXPECT_EQ(barrier.stats().failures, 1u);
  // 失败后屏障退出，下一次事件仍可执行。
  EXPECT_FALSE(barrier.running());
}

TEST(FlowEpochBarrier, RequiresSourcePositioner) {
  std::vector<std::string> log;
  RecordingParticipant participant("a", log);
  editor::FlowEpochBarrier barrier;
  barrier.add_participant(&participant);

  const core::Status status = barrier.run(1, std::chrono::nanoseconds::zero());
  EXPECT_FALSE(status.ok());
  EXPECT_EQ(static_cast<int>(status.error()), static_cast<int>(core::ErrorCode::invalid_argument));
  EXPECT_EQ(barrier.stats().failures, 1u);
}

TEST(FlowEpochBarrier, RealtimeCallbackOnlyReadsEpochAndFillsSilence) {
  std::atomic<std::uint64_t> epoch{1};
  std::atomic<bool> stop{false};
  std::atomic<std::size_t> pulls{0};
  std::atomic<long long> max_gap_ns{0};
  std::atomic<bool> saw_new_epoch{false};
  std::atomic<bool> nonzero_sample{false};

  // fake 实时回调：只读原子代次并整段填静音，不碰 Source / DAG / 锁。
  std::thread callback([&] {
    std::array<float, 64> buffer{};
    auto last = std::chrono::steady_clock::now();
    while (!stop.load(std::memory_order_relaxed)) {
      const std::uint64_t observed = epoch.load(std::memory_order_acquire);
      if (observed >= 2) {
        saw_new_epoch.store(true, std::memory_order_relaxed);
      }
      // 停下期间没有可播样本：整段填静音（回调内不做等待或握手）。
      for (float& sample : buffer) {
        sample = 0.0F;
      }
      for (float sample : buffer) {
        if (sample != 0.0F) {
          nonzero_sample.store(true, std::memory_order_relaxed);
        }
      }
      ++pulls;
      const auto now = std::chrono::steady_clock::now();
      const long long gap = (now - last).count();
      last = now;
      long long previous = max_gap_ns.load(std::memory_order_relaxed);
      while (gap > previous &&
             !max_gap_ns.compare_exchange_weak(previous, gap, std::memory_order_relaxed)) {
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  });

  editor::FlowEpochBarrier barrier;
  SlowParticipant participant(
      [&epoch](std::uint64_t value) { epoch.store(value, std::memory_order_release); },
      std::chrono::milliseconds(40));
  barrier.add_participant(&participant);
  std::atomic<std::size_t> source_positions{0};
  barrier.set_source_positioner(
      [&](std::uint64_t value, std::chrono::nanoseconds /*target*/) {
        // Source 定位也只发生在控制面：回调线程永远不进入这里。
        ++source_positions;
        epoch.store(value, std::memory_order_release);
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        return core::Status{};
      });

  const auto start = std::chrono::steady_clock::now();
  ASSERT_TRUE(barrier.run(2, std::chrono::milliseconds(500)).ok());
  const auto elapsed = std::chrono::steady_clock::now() - start;
  stop.store(true);
  callback.join();

  // 控制面确实串行等待了各阶段，而回调在整个 barrier 期间持续被拉取且未被阻塞。
  EXPECT_TRUE(elapsed >= std::chrono::milliseconds(100));
  EXPECT_TRUE(pulls.load() >= 10);
  EXPECT_TRUE(std::chrono::nanoseconds{max_gap_ns.load()} < std::chrono::milliseconds(60));
  EXPECT_FALSE(nonzero_sample.load());
  EXPECT_TRUE(saw_new_epoch.load());
  // 每个 Source 只在控制面定位一次。
  EXPECT_EQ(source_positions.load(), std::size_t{1});
}

