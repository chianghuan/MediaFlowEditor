// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// token 级追踪：一次请求（token）从发放到提交共用同一追踪上下文，
// 日志按 token_id 串成完整调用链。
//
// 约束（design：错误码与 token 级追踪）：
// 1. 日志写入不得阻塞执行路径：调用方提供缓冲/旁路实现，核心只负责分层与转发。
// 2. 默认低开销：未绑定 Logger 时不构造消息、不分配内存。
// 3. 错误路径可使用 logf：格式化写入栈上定长缓冲，不做堆分配。

#include <chrono>
#include <cstdint>
#include <string_view>

#include "mediaflow/core/runtime/request.hpp"

namespace mediaflow::core {

enum class LogLevel : std::uint8_t {
  debug = 0,
  info = 1,
  warn = 2,
  error = 3,
};

// token 级追踪上下文：字段与 TokenContext 的控制面信息一一对应。
struct TraceContext {
  TokenId token_id = 0;
  std::uint64_t epoch = 0;
  TrackId track = 0;
  std::chrono::nanoseconds timeline_ts{0};

  static TraceContext from_context(
      const TokenContext& context, TrackId track = 0,
      std::chrono::nanoseconds timeline_ts = std::chrono::nanoseconds{0}) noexcept {
    return TraceContext{context.id, context.epoch, track, timeline_ts};
  }

  template <class TokenT>
  static TraceContext from_token(const TokenT& token, TrackId track = 0) noexcept {
    return from_context(token.context, track, token.timeline_ts);
  }
};

// 日志接收端。实现必须线程安全，且不得保存 message 的 string_view。
class Logger {
 public:
  Logger() = default;
  Logger(const Logger&) = delete;
  Logger& operator=(const Logger&) = delete;

  virtual ~Logger() = default;

  virtual void log(LogLevel level, const TraceContext& trace, std::string_view message) = 0;
};

// 轻量追踪器：按 token 串链，未绑定 Logger 时所有调用退化为空操作。
class TokenTracer {
 public:
  TokenTracer() noexcept = default;

  explicit TokenTracer(Logger& logger, LogLevel min_level = LogLevel::info) noexcept
      : logger_(&logger), min_level_(min_level) {}

  void set_logger(Logger* logger, LogLevel min_level = LogLevel::info) noexcept {
    logger_ = logger;
    min_level_ = min_level;
  }

  bool enabled(LogLevel level) const noexcept {
    return logger_ != nullptr && level >= min_level_;
  }

  void log(LogLevel level, const TraceContext& trace, std::string_view message) const {
    if (enabled(level)) {
      logger_->log(level, trace, message);
    }
  }

  // printf 风格格式化；超出定长缓冲的部分被截断，不分配内存。
  void logf(LogLevel level, const TraceContext& trace, const char* format, ...) const
#if defined(__GNUC__) || defined(__clang__)
      __attribute__((format(printf, 4, 5)))
#endif
      ;

 private:
  Logger* logger_ = nullptr;
  LogLevel min_level_ = LogLevel::info;
};

}  // namespace mediaflow::core
