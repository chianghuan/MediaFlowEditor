// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <chrono>
#include <cstdint>
#include <limits>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/executor/serial_executor.hpp"
#include "mediaflow/core/runtime/token_admission.hpp"
#include "mediaflow/core/runtime/transport.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::ErrorCode;
using mediaflow::core::Expected;
using mediaflow::core::InlineExecutor;
using mediaflow::core::SerialExecutor;
using mediaflow::core::VideoToken;
using mediaflow::core::TokenAdmission;
using mediaflow::core::Transport;
using mediaflow::core::TransportSnapshot;
using mediaflow::core::TransportState;

struct TransportFixture {
  InlineExecutor base;
  SerialExecutor strand{base};
  Transport transport{strand};
  TokenAdmission admission{2};
};

VideoToken make_token(const TransportSnapshot& snapshot, const Transport& transport) {
  VideoToken token;
  token.context.epoch = snapshot.epoch;
  token.context.cancel = transport.cancel_view();
  return token;
}

}  // namespace

TEST(Transport, PlayPauseResumePreservesEpochAndInFlightTokens) {
  using namespace std::chrono;
  TransportFixture fixture;
  const Transport::TimePoint t0{};

  const TransportSnapshot initial = mediaflow::core::sync_wait(fixture.transport.snapshot(t0));
  EXPECT_EQ(initial.state, TransportState::stopped);
  EXPECT_EQ(initial.playhead, nanoseconds::zero());
  EXPECT_EQ(initial.epoch, std::uint64_t{0});

  const TransportSnapshot playing = mediaflow::core::sync_wait(fixture.transport.play(t0));
  EXPECT_EQ(playing.state, TransportState::playing);
  VideoToken token = make_token(playing, fixture.transport);
  auto slot = fixture.admission.try_acquire(token);
  ASSERT_TRUE(slot.has_value());

  // 位置由墙钟反演，而不是逐拍累加。
  TransportSnapshot current =
      mediaflow::core::sync_wait(fixture.transport.position(t0 + milliseconds(40)));
  EXPECT_EQ(current.playhead, milliseconds(40));

  const TransportSnapshot paused =
      mediaflow::core::sync_wait(fixture.transport.pause(t0 + milliseconds(40)));
  EXPECT_EQ(paused.state, TransportState::paused);
  EXPECT_EQ(paused.playhead, milliseconds(40));
  EXPECT_EQ(paused.epoch, playing.epoch);
  EXPECT_FALSE(token.cancelled());
  EXPECT_EQ(fixture.admission.in_flight(), std::size_t{1});

  current = mediaflow::core::sync_wait(fixture.transport.position(t0 + seconds(1)));
  EXPECT_EQ(current.playhead, milliseconds(40));

  const TransportSnapshot resumed =
      mediaflow::core::sync_wait(fixture.transport.play(t0 + seconds(1)));
  EXPECT_EQ(resumed.state, TransportState::playing);
  EXPECT_EQ(resumed.epoch, playing.epoch);
  EXPECT_EQ(resumed.playhead, milliseconds(40));
  current =
      mediaflow::core::sync_wait(fixture.transport.position(t0 + seconds(1) + milliseconds(40)));
  EXPECT_EQ(current.playhead, milliseconds(80));
}

TEST(Transport, SeekAndSpeedChangeRefreshEpochAndCancelOldTokens) {
  using namespace std::chrono;
  TransportFixture fixture;
  const Transport::TimePoint t0{};
  const TransportSnapshot playing = mediaflow::core::sync_wait(fixture.transport.play(t0));

  VideoToken before_seek = make_token(playing, fixture.transport);
  auto seek_slot = fixture.admission.try_acquire(before_seek);
  ASSERT_TRUE(seek_slot.has_value());
  Expected<TransportSnapshot> sought =
      mediaflow::core::sync_wait(fixture.transport.seek(seconds(5), fixture.admission, t0));
  ASSERT_TRUE(sought.has_value());
  EXPECT_EQ(sought.value().playhead, seconds(5));
  EXPECT_EQ(sought.value().state, TransportState::playing);
  EXPECT_EQ(sought.value().epoch, std::uint64_t{1});
  EXPECT_TRUE(before_seek.cancelled());
  EXPECT_TRUE(seek_slot.value().cancelled());
  EXPECT_EQ(fixture.admission.in_flight(), std::size_t{0});

  VideoToken before_speed = make_token(sought.value(), fixture.transport);
  auto speed_slot = fixture.admission.try_acquire(before_speed);
  ASSERT_TRUE(speed_slot.has_value());
  Expected<TransportSnapshot> changed =
      mediaflow::core::sync_wait(fixture.transport.set_speed(2.0, fixture.admission, t0));
  ASSERT_TRUE(changed.has_value());
  EXPECT_EQ(changed.value().epoch, std::uint64_t{2});
  EXPECT_NEAR(changed.value().speed, 2.0, 1e-12);
  EXPECT_TRUE(before_speed.cancelled());
  EXPECT_EQ(fixture.admission.in_flight(), std::size_t{0});

  // 新速率从变速时刻起算：40ms 墙钟对应 80ms 素材时间。
  const TransportSnapshot advanced =
      mediaflow::core::sync_wait(fixture.transport.position(t0 + milliseconds(40)));
  EXPECT_EQ(advanced.playhead, milliseconds(5080));

  Expected<TransportSnapshot> unchanged = mediaflow::core::sync_wait(
      fixture.transport.set_speed(2.0, fixture.admission, t0 + milliseconds(40)));
  ASSERT_TRUE(unchanged.has_value());
  EXPECT_EQ(unchanged.value().epoch, advanced.epoch);
}

TEST(Transport, StopCancelsInFlightAndRestartUsesCurrentEpoch) {
  using namespace std::chrono;
  TransportFixture fixture;
  const Transport::TimePoint t0{};
  mediaflow::core::sync_wait(fixture.transport.play(t0));
  const TransportSnapshot before =
      mediaflow::core::sync_wait(fixture.transport.position(t0 + milliseconds(100)));
  VideoToken token = make_token(before, fixture.transport);
  auto slot = fixture.admission.try_acquire(token);
  ASSERT_TRUE(slot.has_value());

  const TransportSnapshot stopped =
      mediaflow::core::sync_wait(fixture.transport.stop(fixture.admission, t0 + milliseconds(100)));
  EXPECT_EQ(stopped.state, TransportState::stopped);
  EXPECT_EQ(stopped.playhead, milliseconds(100));
  EXPECT_EQ(stopped.epoch, before.epoch + 1);
  EXPECT_TRUE(token.cancelled());
  EXPECT_EQ(fixture.admission.in_flight(), std::size_t{0});

  const TransportSnapshot repeated =
      mediaflow::core::sync_wait(fixture.transport.stop(fixture.admission, t0 + milliseconds(100)));
  EXPECT_EQ(repeated.epoch, stopped.epoch);

  const TransportSnapshot restarted =
      mediaflow::core::sync_wait(fixture.transport.play(t0 + seconds(1)));
  EXPECT_EQ(restarted.state, TransportState::playing);
  EXPECT_EQ(restarted.epoch, stopped.epoch);
  EXPECT_EQ(restarted.playhead, stopped.playhead);
}

TEST(Transport, PositionFollowsWallClockWithoutDrift) {
  using namespace std::chrono;
  TransportFixture fixture;
  const Transport::TimePoint t0{};
  mediaflow::core::sync_wait(fixture.transport.play(t0));

  // 长时间播放不累积误差：任意墙钟读数都精确映射到名义位置。
  const auto far = mediaflow::core::sync_wait(fixture.transport.position(t0 + seconds(600)));
  EXPECT_EQ(far.playhead, seconds(600));
  const auto fine = mediaflow::core::sync_wait(
      fixture.transport.position(t0 + milliseconds(1234) + microseconds(567)));
  EXPECT_EQ(fine.playhead, milliseconds(1234) + microseconds(567));

  // seek 在播放态重锚：落点之后的墙钟从新锚点起算。
  Expected<TransportSnapshot> sought = mediaflow::core::sync_wait(
      fixture.transport.seek(seconds(3), fixture.admission, t0 + seconds(1)));
  ASSERT_TRUE(sought.has_value());
  EXPECT_EQ(sought.value().playhead, seconds(3));
  const auto after = mediaflow::core::sync_wait(
      fixture.transport.position(t0 + seconds(1) + milliseconds(250)));
  EXPECT_EQ(after.playhead, milliseconds(3250));
}

TEST(Transport, InvalidSeekAndSpeedDoNotMutateState) {
  using namespace std::chrono;
  TransportFixture fixture;
  const Transport::TimePoint t0{};
  const TransportSnapshot before = mediaflow::core::sync_wait(fixture.transport.play(t0));

  Expected<TransportSnapshot> negative =
      mediaflow::core::sync_wait(fixture.transport.seek(nanoseconds(-1), fixture.admission, t0));
  ASSERT_FALSE(negative.has_value());
  EXPECT_EQ(negative.error(), ErrorCode::invalid_argument);

  for (const double speed : {0.0, -1.0, std::numeric_limits<double>::quiet_NaN(),
                             std::numeric_limits<double>::infinity()}) {
    Expected<TransportSnapshot> invalid = mediaflow::core::sync_wait(
        fixture.transport.set_speed(speed, fixture.admission, t0));
    ASSERT_FALSE(invalid.has_value());
    EXPECT_EQ(invalid.error(), ErrorCode::invalid_argument);
  }

  const TransportSnapshot after = mediaflow::core::sync_wait(fixture.transport.snapshot(t0));
  EXPECT_EQ(after.state, before.state);
  EXPECT_EQ(after.playhead, before.playhead);
  EXPECT_EQ(after.epoch, before.epoch);
  EXPECT_NEAR(after.speed, before.speed, 1e-12);
}
