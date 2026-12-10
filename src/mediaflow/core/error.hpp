// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 错误码与 expected 结果类型。
//
// 约束（design：错误码与 token 级追踪 / D15）：
// 1. 不允许异常跨越 co_await 边界；失败统一经 ErrorCode / Expected 返回。
// 2. 错误路径不得分配内存：错误码是轻量枚举，消息是字符串常量。
// 3. 错误码按层分段，便于从可观测信息判断失败归属。

#include <cstdint>
#include <exception>
#include <new>
#include <string_view>
#include <type_traits>
#include <utility>

namespace mediaflow::core {

enum class ErrorCode : std::uint16_t {
  none = 0,

  // 基础设施：1-99
  invalid_argument = 1,
  not_ready = 2,
  shutting_down = 3,
  no_slot = 4,
  cancelled = 5,
  timeout = 6,
  duplicate_registration = 7,
  not_registered = 8,
  backend_creation_failed = 9,

  // 编解码：100-199
  decode_failed = 100,
  unsupported_format = 101,
  missing_parameter_sets = 102,  // configure 硬解码器时缺少 SPS/PPS/VPS（MediaCodec 强制）
  encode_failed = 103,

  // 渲染：200-299
  render_failed = 200,

  // 音频：300-399
  audio_failed = 300,
  audio_encode_failed = 301,
  audio_encode_config_unsupported = 302,

  // 同步：400-499
  sync_failed = 400,

  // 容器（demux / mux）：500-599
  container_open_failed = 500,
  container_seek_failed = 501,
  container_read_failed = 502,
  container_write_failed = 503,
  mux_pts_not_monotonic = 504,
  // 读到文件末尾是正常结束，不是失败；单独成码以区分「读完」与「读错」。
  container_eof = 505,
};

constexpr std::string_view error_message(ErrorCode code) noexcept {
  switch (code) {
    case ErrorCode::none:
      return "ok";
    case ErrorCode::invalid_argument:
      return "invalid argument";
    case ErrorCode::not_ready:
      return "not ready";
    case ErrorCode::shutting_down:
      return "module is shutting down";
    case ErrorCode::no_slot:
      return "no admission slot available";
    case ErrorCode::cancelled:
      return "operation cancelled";
    case ErrorCode::timeout:
      return "operation timed out";
    case ErrorCode::duplicate_registration:
      return "backend already registered";
    case ErrorCode::not_registered:
      return "backend not registered";
    case ErrorCode::backend_creation_failed:
      return "backend creation failed";
    case ErrorCode::decode_failed:
      return "decode failed";
    case ErrorCode::unsupported_format:
      return "unsupported format";
    case ErrorCode::missing_parameter_sets:
      return "missing parameter sets (SPS/PPS/VPS required by backend)";
    case ErrorCode::encode_failed:
      return "encode failed";
    case ErrorCode::render_failed:
      return "render failed";
    case ErrorCode::audio_failed:
      return "audio failed";
    case ErrorCode::audio_encode_failed:
      return "audio encode failed";
    case ErrorCode::audio_encode_config_unsupported:
      return "audio encode configuration unsupported";
    case ErrorCode::sync_failed:
      return "sync failed";
    case ErrorCode::container_open_failed:
      return "container open failed";
    case ErrorCode::container_seek_failed:
      return "container seek failed";
    case ErrorCode::container_read_failed:
      return "container read failed";
    case ErrorCode::container_write_failed:
      return "container write failed";
    case ErrorCode::mux_pts_not_monotonic:
      return "mux pts is not monotonically increasing in stream";
    case ErrorCode::container_eof:
      return "container reached end of file";
  }
  return "unknown error";
}

// 无值结果：成功或一个错误码。用于 lifecycle/注册等只需要成功/失败的接口。
class Status {
 public:
  Status() noexcept = default;
  Status(ErrorCode error) noexcept : error_(error) {}  // NOLINT: 隐式转换便于 return ErrorCode

  bool ok() const noexcept { return error_ == ErrorCode::none; }
  explicit operator bool() const noexcept { return ok(); }
  ErrorCode error() const noexcept { return error_; }

 private:
  ErrorCode error_ = ErrorCode::none;
};

// expected<T, ErrorCode> 的轻量实现：C++20 没有 std::expected，
// 这里只提供本工程需要的子集，且错误路径不做任何分配。
template <class T>
class Expected {
 public:
  static_assert(!std::is_reference_v<T>, "Expected 不支持引用类型");
  static_assert(std::is_move_constructible_v<T>, "Expected 的值类型必须可移动");

  Expected(T value) noexcept(std::is_nothrow_move_constructible_v<T>)
      : has_value_(true) {
    ::new (static_cast<void*>(&storage_.value)) T(std::move(value));
  }

  Expected(ErrorCode error) noexcept : has_value_(false) { storage_.error = error; }  // NOLINT

  Expected(const Expected& other)
    requires std::copy_constructible<T>
      : has_value_(other.has_value_) {
    if (has_value_) {
      ::new (static_cast<void*>(&storage_.value)) T(other.storage_.value);
    } else {
      storage_.error = other.storage_.error;
    }
  }

  Expected& operator=(const Expected& other)
    requires std::copy_constructible<T>
  {
    if (this == &other) {
      return *this;
    }
    destroy();
    has_value_ = other.has_value_;
    if (has_value_) {
      ::new (static_cast<void*>(&storage_.value)) T(other.storage_.value);
    } else {
      storage_.error = other.storage_.error;
    }
    return *this;
  }

  Expected(Expected&& other) noexcept(std::is_nothrow_move_constructible_v<T>)
      : has_value_(other.has_value_) {
    if (has_value_) {
      ::new (static_cast<void*>(&storage_.value)) T(std::move(other.storage_.value));
    } else {
      storage_.error = other.storage_.error;
    }
  }

  Expected& operator=(Expected&& other) noexcept(std::is_nothrow_move_constructible_v<T>) {
    if (this == &other) {
      return *this;
    }
    destroy();
    has_value_ = other.has_value_;
    if (has_value_) {
      ::new (static_cast<void*>(&storage_.value)) T(std::move(other.storage_.value));
    } else {
      storage_.error = other.storage_.error;
    }
    return *this;
  }

  ~Expected() { destroy(); }

  bool has_value() const noexcept { return has_value_; }
  explicit operator bool() const noexcept { return has_value_; }

  // 前置条件：has_value()。误用时直接终止，不引入异常。
  T& value() & {
    ensure_value();
    return storage_.value;
  }
  const T& value() const& {
    ensure_value();
    return storage_.value;
  }
  T&& value() && {
    ensure_value();
    return std::move(storage_.value);
  }

  // 前置条件：!has_value()。
  ErrorCode error() const noexcept {
    if (has_value_) {
      std::terminate();
    }
    return storage_.error;
  }

 private:
  union Storage {
    constexpr Storage() noexcept : dummy() {}
    ~Storage() {}
    char dummy;
    T value;
    ErrorCode error;
  };

  void ensure_value() const noexcept {
    if (!has_value_) {
      std::terminate();
    }
  }

  void destroy() noexcept {
    if (has_value_) {
      storage_.value.~T();
      has_value_ = false;
    }
  }

  Storage storage_;
  bool has_value_ = false;
};

}  // namespace mediaflow::core
