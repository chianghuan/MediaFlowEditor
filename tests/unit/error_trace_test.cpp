// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/video_token.hpp"
#include "mediaflow/core/trace/trace.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::ErrorCode;
using mediaflow::core::Expected;
using mediaflow::core::Logger;
using mediaflow::core::LogLevel;
using mediaflow::core::Status;
using mediaflow::core::VideoToken;
using mediaflow::core::TokenTracer;
using mediaflow::core::TraceContext;
using mediaflow::core::error_message;

struct LogEntry {
  LogLevel level;
  TraceContext trace;
  std::string message;
};

class RecordingLogger final : public Logger {
 public:
  void log(LogLevel level, const TraceContext& trace, std::string_view message) override {
    entries.push_back(LogEntry{level, trace, std::string(message)});
  }

  std::vector<LogEntry> entries;
};

}  // namespace

TEST(ErrorCode, MessagesAreStaticAndLayered) {
  EXPECT_FALSE(error_message(ErrorCode::none).empty());
  EXPECT_EQ(error_message(ErrorCode::no_slot), std::string_view("no admission slot available"));
  EXPECT_EQ(error_message(ErrorCode::not_registered), std::string_view("backend not registered"));
  EXPECT_EQ(error_message(ErrorCode::decode_failed), std::string_view("decode failed"));
  EXPECT_NE(error_message(ErrorCode::decode_failed), error_message(ErrorCode::render_failed));
}

TEST(ErrorCode, ContainerSegmentIsDistinctAndDocumented) {
  // 容器段固定落在 500-599，且不与其他段共用取值。
  EXPECT_EQ(static_cast<std::uint16_t>(ErrorCode::container_open_failed), 500U);
  EXPECT_EQ(static_cast<std::uint16_t>(ErrorCode::container_seek_failed), 501U);
  EXPECT_EQ(static_cast<std::uint16_t>(ErrorCode::container_read_failed), 502U);
  EXPECT_EQ(static_cast<std::uint16_t>(ErrorCode::container_write_failed), 503U);
  EXPECT_EQ(static_cast<std::uint16_t>(ErrorCode::mux_pts_not_monotonic), 504U);
  EXPECT_EQ(static_cast<std::uint16_t>(ErrorCode::container_eof), 505U);

  for (const ErrorCode code : {ErrorCode::container_open_failed,
                               ErrorCode::container_seek_failed,
                               ErrorCode::container_read_failed,
                               ErrorCode::container_write_failed,
                               ErrorCode::mux_pts_not_monotonic,
                               ErrorCode::container_eof}) {
    EXPECT_FALSE(error_message(code).empty());
    EXPECT_NE(error_message(code), std::string_view("unknown error"));
  }
  EXPECT_NE(error_message(ErrorCode::container_read_failed),
            error_message(ErrorCode::container_write_failed));
  EXPECT_NE(error_message(ErrorCode::container_eof),
            error_message(ErrorCode::container_read_failed));
}

TEST(ExpectedResult, HoldsValueOrErrorWithoutThrowing) {
  Expected<int> value(42);
  ASSERT_TRUE(value.has_value());
  EXPECT_EQ(value.value(), 42);
  EXPECT_TRUE(static_cast<bool>(value));

  Expected<int> failure(ErrorCode::timeout);
  EXPECT_FALSE(failure.has_value());
  EXPECT_EQ(failure.error(), ErrorCode::timeout);

  // 只可移动的值类型（槽位 guard 的使用场景）。
  Expected<std::unique_ptr<int>> movable(std::make_unique<int>(7));
  ASSERT_TRUE(movable.has_value());
  std::unique_ptr<int> pointer = std::move(movable).value();
  EXPECT_EQ(*pointer, 7);

  Expected<std::unique_ptr<int>> move_failure(ErrorCode::no_slot);
  EXPECT_FALSE(move_failure.has_value());
  EXPECT_EQ(move_failure.error(), ErrorCode::no_slot);
}

TEST(StatusResult, DistinguishesOkFromError) {
  Status ok;
  EXPECT_TRUE(ok.ok());
  EXPECT_EQ(ok.error(), ErrorCode::none);

  Status failed(ErrorCode::shutting_down);
  EXPECT_FALSE(failed.ok());
  EXPECT_EQ(failed.error(), ErrorCode::shutting_down);
}

TEST(TokenTracer, DisabledByDefaultAndFiltersByLevel) {
  RecordingLogger logger;
  TokenTracer disabled;
  disabled.log(LogLevel::error, TraceContext{}, "dropped");
  EXPECT_TRUE(logger.entries.empty());

  TokenTracer tracer(logger, LogLevel::info);
  VideoToken token;
  token.context.id = 11;
  const TraceContext trace = TraceContext::from_token(token);

  tracer.log(LogLevel::debug, trace, "filtered");
  tracer.log(LogLevel::info, trace, "kept");
  tracer.log(LogLevel::error, trace, "kept too");

  ASSERT_EQ(logger.entries.size(), static_cast<std::size_t>(2));
  EXPECT_EQ(logger.entries[0].level, LogLevel::info);
  EXPECT_EQ(logger.entries[1].level, LogLevel::error);
}

TEST(TokenTracer, ChainsOneRequestAcrossStages) {
  RecordingLogger logger;
  TokenTracer tracer(logger, LogLevel::debug);

  VideoToken token;
  token.context.id = 42;
  token.context.epoch = 7;
  token.timeline_ts = std::chrono::milliseconds(120);
  const TraceContext trace = TraceContext::from_token(token);

  tracer.logf(LogLevel::info, trace, "issued slot=%d", 2);
  tracer.log(LogLevel::debug, trace, "decode start");
  tracer.log(LogLevel::info, trace, "decode done");
  tracer.log(LogLevel::info, trace, "presented");

  ASSERT_EQ(logger.entries.size(), static_cast<std::size_t>(4));
  for (const LogEntry& entry : logger.entries) {
    EXPECT_EQ(entry.trace.token_id, static_cast<mediaflow::core::TokenId>(42));
    EXPECT_EQ(entry.trace.epoch, static_cast<std::uint64_t>(7));
    EXPECT_EQ(entry.trace.timeline_ts, std::chrono::milliseconds(120));
  }
  EXPECT_EQ(logger.entries[0].message, "issued slot=2");
  EXPECT_EQ(logger.entries[1].message, "decode start");
  EXPECT_EQ(logger.entries[2].message, "decode done");
  EXPECT_EQ(logger.entries[3].message, "presented");
}

TEST(TokenTracer, LogfTruncatesIntoStackBuffer) {
  RecordingLogger logger;
  TokenTracer tracer(logger, LogLevel::debug);
  const TraceContext trace = TraceContext::from_token(VideoToken{});

  tracer.logf(LogLevel::warn, trace, "%s", std::string(400, 'x').c_str());

  ASSERT_EQ(logger.entries.size(), static_cast<std::size_t>(1));
  EXPECT_EQ(logger.entries[0].message.size(), static_cast<std::size_t>(255));
  EXPECT_EQ(logger.entries[0].message.front(), 'x');
}
