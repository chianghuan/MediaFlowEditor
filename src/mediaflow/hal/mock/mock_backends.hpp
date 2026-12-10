// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// mock 后端注册入口：把 HAL 的 mock 实现接到能力工厂（core::BackendRegistry）。
//
// 目的：无平台 SDK 时，核心模块仍可经同一套工厂取得解码/渲染/编码/音频设备后端，
// 测试不直接依赖具体 mock 类型（需要驱动 mock 诊断接口时再取类型化引用）。
//
// 说明：封装器与音频效果不是「能力」，不注册进 BackendRegistry——
// 前者由装配层按导出目标直接构造，后者是图内阶段。

#include <chrono>
#include <memory>
#include <string_view>

#include "mediaflow/core/backend/backend_registry.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/hal/audio_output.hpp"
#include "mediaflow/hal/renderer.hpp"
#include "mediaflow/hal/video_decoder.hpp"
#include "mediaflow/hal/video_encoder.hpp"

namespace mediaflow::hal {

// 已注册 mock 后端统一使用的名称。
inline constexpr std::string_view kMockBackendName = "mock";

// 把 HAL 接口实例包装为 core::Backend，并提供类型化访问。
template <class Interface>
class MockBackendAdapter final : public core::Backend {
 public:
  MockBackendAdapter(core::BackendKind kind, std::unique_ptr<Interface> backend)
      : kind_(kind), backend_(std::move(backend)) {}

  core::BackendKind kind() const noexcept override { return kind_; }
  std::string_view name() const noexcept override { return kMockBackendName; }

  Interface& backend() noexcept { return *backend_; }
  const Interface& backend() const noexcept { return *backend_; }

 private:
  core::BackendKind kind_;
  std::unique_ptr<Interface> backend_;
};

// mock 解码器 / 渲染器的工厂（定义在各自 .cpp，供注册与测试直接调用）。
std::unique_ptr<IVideoDecoder> mediaflow_hal_create_mock_video_decoder(
    std::chrono::nanoseconds fixed_latency);
std::unique_ptr<IRenderer> mediaflow_hal_create_mock_renderer(
    std::chrono::nanoseconds fixed_latency);

// 注册 decoder / renderer / encoder / audio_device 四类 mock 后端（名称均为 "mock"）。
// 同一 registry 重复注册返回 duplicate_registration，且已注册项保持不变。
core::Status register_mock_backends(core::BackendRegistry& registry);

}  // namespace mediaflow::hal
