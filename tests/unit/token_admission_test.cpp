// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <chrono>
#include <stdexcept>
#include <thread>

#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/token_admission.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::ErrorCode;
using mediaflow::core::Expected;
using mediaflow::core::VideoToken;
using mediaflow::core::TokenAdmission;

VideoToken make_token(mediaflow::core::TokenId id, std::uint64_t epoch) {
  VideoToken token;
  token.context.id = id;
  token.context.epoch = epoch;
  return token;
}

}  // namespace

TEST(TokenAdmission, EnforcesSlotLimitAndReleasesOnDestroy) {
  TokenAdmission admission(2);
  EXPECT_EQ(admission.capacity(), static_cast<std::size_t>(2));
  EXPECT_EQ(admission.available(), static_cast<std::size_t>(2));

  {
    Expected<TokenAdmission::Slot> first = admission.try_acquire(make_token(1, 1));
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(admission.in_flight(), static_cast<std::size_t>(1));
    EXPECT_EQ(first.value().token_id(), static_cast<mediaflow::core::TokenId>(1));
    EXPECT_EQ(first.value().trace().epoch, static_cast<std::uint64_t>(1));

    Expected<TokenAdmission::Slot> second = admission.try_acquire(make_token(2, 1));
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(admission.available(), static_cast<std::size_t>(0));

    Expected<TokenAdmission::Slot> third = admission.try_acquire(make_token(3, 1));
    ASSERT_FALSE(third.has_value());
    EXPECT_EQ(third.error(), ErrorCode::no_slot);
  }

  // 离开作用域后 guard 归还槽位，容量恢复。
  EXPECT_EQ(admission.in_flight(), static_cast<std::size_t>(0));
  EXPECT_EQ(admission.available(), static_cast<std::size_t>(2));
}

TEST(TokenAdmission, ReturnsSlotWhenExceptionUnwinds) {
  TokenAdmission admission(1);

  try {
    Expected<TokenAdmission::Slot> slot = admission.try_acquire(make_token(4, 1));
    ASSERT_TRUE(slot.has_value());
    EXPECT_EQ(admission.in_flight(), static_cast<std::size_t>(1));
    throw std::runtime_error("simulated failure on the request path");
  } catch (const std::runtime_error&) {
  }

  EXPECT_EQ(admission.in_flight(), static_cast<std::size_t>(0));
  EXPECT_TRUE(admission.try_acquire(make_token(5, 1)).has_value());
}

TEST(TokenAdmission, InvalidatesOldEpochWithoutDoubleRelease) {
  TokenAdmission admission(2);
  Expected<TokenAdmission::Slot> first = admission.try_acquire(make_token(10, 5));
  Expected<TokenAdmission::Slot> second = admission.try_acquire(make_token(11, 5));
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(second.has_value());
  ASSERT_FALSE(first.value().cancelled());

  EXPECT_EQ(admission.invalidate_epochs_before(6), static_cast<std::size_t>(2));
  EXPECT_EQ(admission.in_flight(), static_cast<std::size_t>(0));
  EXPECT_TRUE(first.value().cancelled());
  EXPECT_TRUE(second.value().cancelled());
  EXPECT_EQ(admission.epoch_invalidated_total(), static_cast<std::size_t>(2));

  Expected<TokenAdmission::Slot> fresh = admission.try_acquire(make_token(12, 6));
  ASSERT_TRUE(fresh.has_value());
  EXPECT_EQ(admission.in_flight(), static_cast<std::size_t>(1));

  // 旧 guard 析构时槽位可能已被复用，generation 校验保证不会二次归还。
  first.value().release();
  second.value().release();
  EXPECT_EQ(admission.in_flight(), static_cast<std::size_t>(1));

  fresh.value().release();
  EXPECT_EQ(admission.in_flight(), static_cast<std::size_t>(0));
}

TEST(TokenAdmission, RejectsAfterCloseAndWaitsForDrain) {
  TokenAdmission admission(1);
  Expected<TokenAdmission::Slot> slot = admission.try_acquire(make_token(20, 1));
  ASSERT_TRUE(slot.has_value());

  admission.close();
  EXPECT_TRUE(admission.closed());
  Expected<TokenAdmission::Slot> rejected = admission.try_acquire(make_token(21, 1));
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(rejected.error(), ErrorCode::shutting_down);

  EXPECT_FALSE(admission.wait_for_drain(std::chrono::milliseconds(5)));

  slot.value().release();
  EXPECT_TRUE(admission.wait_for_drain(std::chrono::milliseconds(50)));
  EXPECT_EQ(admission.in_flight(), static_cast<std::size_t>(0));
}

TEST(TokenAdmission, BlockingAcquireTimesOutWhenNoSlot) {
  TokenAdmission admission(1);
  Expected<TokenAdmission::Slot> slot = admission.try_acquire(make_token(30, 1));
  ASSERT_TRUE(slot.has_value());

  Expected<TokenAdmission::Slot> blocked =
      admission.acquire(make_token(31, 1), std::chrono::milliseconds(5));
  ASSERT_FALSE(blocked.has_value());
  EXPECT_EQ(blocked.error(), ErrorCode::timeout);

  // 释放后阻塞取槽能立即成功。
  slot.value().release();
  Expected<TokenAdmission::Slot> acquired =
      admission.acquire(make_token(32, 1), std::chrono::milliseconds(50));
  EXPECT_TRUE(acquired.has_value());
}

TEST(TokenAdmission, CloseWakesBlockedAcquire) {
  TokenAdmission admission(1);
  Expected<TokenAdmission::Slot> slot = admission.try_acquire(make_token(40, 1));
  ASSERT_TRUE(slot.has_value());

  Expected<TokenAdmission::Slot> result = ErrorCode::none;
  std::thread waiter([&admission, &result] {
    result = admission.acquire(make_token(41, 1), std::chrono::seconds(5));
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  admission.close();
  waiter.join();

  EXPECT_FALSE(result.has_value());
  EXPECT_EQ(result.error(), ErrorCode::shutting_down);
}
