// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/epoch_source.hpp"
#include "mediaflow/core/runtime/video_token.hpp"
#include "mediaflow/core/runtime/token_admission.hpp"
#include "mediaflow/core/runtime/token_pump.hpp"
#include "mediaflow/core/runtime/clock_source.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::EpochSource;
using mediaflow::core::Expected;
using mediaflow::core::FixedIntervalClock;
using mediaflow::core::VideoToken;
using mediaflow::core::TokenAdmission;
using mediaflow::core::TokenPump;
using mediaflow::core::TokenPumpConfig;

}  // namespace

TEST(EpochSource, SeekAdvancesAndMarksOldTokensStale) {
  TokenAdmission admission(2);
  EpochSource epochs(7);

  EXPECT_EQ(epochs.current(), std::uint64_t{7});

  VideoToken old_token;
  old_token.context.id = 1;
  old_token.context.epoch = 7;
  EXPECT_FALSE(epochs.stale(old_token.context));

  EXPECT_EQ(epochs.advance(), std::uint64_t{8});
  EXPECT_EQ(epochs.current(), std::uint64_t{8});
  EXPECT_TRUE(epochs.stale(old_token.context));
  EXPECT_FALSE(epochs.stale(std::uint64_t{8}));

  Expected<TokenAdmission::Slot> old_slot = admission.try_acquire(old_token);
  ASSERT_TRUE(old_slot.has_value());

  VideoToken current_token;
  current_token.context.id = 2;
  current_token.context.epoch = epochs.current();
  Expected<TokenAdmission::Slot> current_slot = admission.try_acquire(current_token);
  ASSERT_TRUE(current_slot.has_value());
  EXPECT_EQ(admission.in_flight(), static_cast<std::size_t>(2));

  // seek 同时推进代次并批量归还旧槽位；两种代次的 guard 都变为 cancelled。
  EXPECT_EQ(epochs.seek(admission), std::uint64_t{9});
  EXPECT_EQ(admission.in_flight(), static_cast<std::size_t>(0));
  EXPECT_TRUE(old_slot.value().cancelled());
  EXPECT_TRUE(current_slot.value().cancelled());
}

TEST(EpochCancel, HundredSeeksReleaseSlotsWithoutDeadlock) {
  TokenAdmission admission(3);
  EpochSource epochs;
  FixedIntervalClock clock(30);

  std::vector<VideoToken> tokens;
  std::vector<TokenAdmission::Slot> slots;
  TokenPump pump(admission, clock, [&](VideoToken token, TokenAdmission::Slot slot) {
    tokens.push_back(std::move(token));
    slots.push_back(std::move(slot));
  });

  TokenPumpConfig config;
  config.epoch = epochs.current();
  EXPECT_EQ(pump.start(config), static_cast<std::size_t>(2));  // warmup: capacity-1
  EXPECT_TRUE(pump.pump());
  ASSERT_EQ(admission.in_flight(), admission.capacity());

  for (int seek = 0; seek < 100; ++seek) {
    // 旧 guard 保持存活，直到旧槽位被新代次复用后再析构，验证 generation
    // 保护不会让旧 guard 二次归还新槽位。
    std::vector<TokenAdmission::Slot> superseded = std::move(slots);
    slots.clear();

    const std::uint64_t next = epochs.seek(admission);
    EXPECT_EQ(admission.in_flight(), static_cast<std::size_t>(0));
    EXPECT_EQ(admission.available(), admission.capacity());
    for (const TokenAdmission::Slot& slot : superseded) {
      EXPECT_TRUE(slot.cancelled());
      EXPECT_TRUE(slot.epoch() < next);
    }

    // 新代次立即可取得槽位：容量已在 seek 内归还，不存在永久占满。
    pump.set_epoch(next);
    EXPECT_TRUE(pump.pump());
    ASSERT_EQ(slots.size(), static_cast<std::size_t>(1));
    EXPECT_EQ(slots.back().epoch(), next);
    EXPECT_EQ(admission.in_flight(), static_cast<std::size_t>(1));

    superseded.clear();
    EXPECT_EQ(admission.in_flight(), static_cast<std::size_t>(1));

    // 补满容量，让下一次 seek 面对满槽状态。
    while (pump.pump()) {
    }
    ASSERT_EQ(admission.in_flight(), admission.capacity());
  }

  EXPECT_EQ(epochs.current(), std::uint64_t{100});
  ASSERT_FALSE(tokens.empty());
  EXPECT_EQ(tokens.back().context.epoch, epochs.current());

  // 最终释放全部 guard：无泄漏，且仍可继续取槽。
  slots.clear();
  EXPECT_EQ(admission.in_flight(), static_cast<std::size_t>(0));
  EXPECT_EQ(admission.available(), admission.capacity());

  VideoToken fresh;
  fresh.context.id = 1000;
  fresh.context.epoch = epochs.current() + 1;
  EXPECT_TRUE(admission.try_acquire(fresh).has_value());
}

TEST(EpochSource, SoftAdvanceKeepsInFlightTokensAliveButStale) {
  TokenAdmission admission(2);
  EpochSource epochs(3);

  VideoToken token;
  token.context.id = 1;
  token.context.epoch = 3;
  token.context.cancel = epochs.view();
  Expected<TokenAdmission::Slot> slot = admission.try_acquire(token);
  ASSERT_TRUE(slot.has_value());

  // scrub 事件只推进 current：旧 token 软过期，但未被硬取消。
  EXPECT_EQ(epochs.advance(), std::uint64_t{4});
  EXPECT_TRUE(epochs.stale(token.context));
  EXPECT_FALSE(epochs.cancelled(token.context));
  EXPECT_TRUE(token.stale());
  EXPECT_FALSE(token.cancelled());
  EXPECT_FALSE(slot.value().cancelled());
  EXPECT_EQ(admission.in_flight(), static_cast<std::size_t>(1));
}

TEST(EpochSource, SettleCancelsIntermediateButKeepsFinalTarget) {
  TokenAdmission admission(4);
  EpochSource epochs(3);

  VideoToken first;
  first.context.epoch = 3;
  first.context.cancel = epochs.view();
  Expected<TokenAdmission::Slot> first_slot = admission.try_acquire(first);
  ASSERT_TRUE(first_slot.has_value());

  epochs.advance();
  VideoToken middle;
  middle.context.epoch = 4;
  middle.context.cancel = epochs.view();
  Expected<TokenAdmission::Slot> middle_slot = admission.try_acquire(middle);
  ASSERT_TRUE(middle_slot.has_value());

  epochs.advance();
  VideoToken final_token;
  final_token.context.epoch = 5;
  final_token.context.cancel = epochs.view();
  Expected<TokenAdmission::Slot> final_slot = admission.try_acquire(final_token);
  ASSERT_TRUE(final_slot.has_value());

  // settle 不推进代次：当前代次的最终落点 token 必须存活。
  EXPECT_EQ(epochs.settle(admission), static_cast<std::size_t>(2));
  EXPECT_TRUE(first.cancelled());
  EXPECT_TRUE(middle.cancelled());
  EXPECT_FALSE(final_token.cancelled());
  EXPECT_FALSE(final_token.stale());

  EXPECT_TRUE(first_slot.value().cancelled());
  EXPECT_TRUE(middle_slot.value().cancelled());
  EXPECT_FALSE(final_slot.value().cancelled());
  EXPECT_EQ(admission.in_flight(), static_cast<std::size_t>(1));
}

TEST(EpochSource, CancelBeforeEvictsOnlyOlderEpochs) {
  TokenAdmission admission(4);
  EpochSource epochs(2);

  VideoToken old_token;
  old_token.context.epoch = 2;
  old_token.context.cancel = epochs.view();
  VideoToken kept_token;
  kept_token.context.epoch = 3;
  kept_token.context.cancel = epochs.view();
  auto old_slot = admission.try_acquire(old_token);
  auto kept_slot = admission.try_acquire(kept_token);
  ASSERT_TRUE(old_slot.has_value());
  ASSERT_TRUE(kept_slot.has_value());

  EXPECT_EQ(epochs.cancel_before(3, admission), static_cast<std::size_t>(1));
  EXPECT_TRUE(old_token.cancelled());
  EXPECT_FALSE(kept_token.cancelled());
  EXPECT_TRUE(old_slot.value().cancelled());
  EXPECT_FALSE(kept_slot.value().cancelled());
  EXPECT_EQ(admission.in_flight(), static_cast<std::size_t>(1));

  // floor 单调：较小阈值不会把已取消的代次重新变为有效。
  epochs.cancel_before(1, admission);
  EXPECT_TRUE(old_token.cancelled());
}
