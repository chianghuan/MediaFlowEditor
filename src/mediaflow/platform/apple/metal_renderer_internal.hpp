// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// MetalRenderer 内部拆分头，不属于公开 API，仅供本目录 *.mm 编译单元包含
// （含 Objective-C / Metal 类型，纯 C++ 编译单元不可包含）。
//
// 同一个渲染器实现按职责拆成三个翻译单元：
//   metal_renderer.mm               —— 公共入口 / 采样器与 PSO 工厂
//   metal_color_convert_renderer.mm —— 单轨色彩归一化（supports_input + convert）
//   metal_compositor_renderer.mm    —— 多轨图层合成（render）
//
// 三者必须共享同一份 Impl：MTLDevice / 命令队列 / 共享事件时间线 / 纹理池都只有一份，
// 因此对外仍然是单个 MetalRenderer 实例（同时实现 hal::IRenderer 与
// hal::IColorConvertRenderer），不存在两个可独立构造的 renderer。
//
// 未来加入 Effect 等跨节点融合时，命令缓冲的归属需要上移到节点，届时再把
// 提交/持有帧的逻辑从各实现单元上提，而不是各自持有一条命令队列。

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <array>
#include <atomic>
#include <cstdint>

#include "mediaflow/platform/apple/metal_renderer.hpp"

namespace mediaflow::platform::apple {

inline constexpr std::array<hal::PixelFormat, 2> kOutputFormats{
    hal::PixelFormat::bgra8, hal::PixelFormat::rgba8};
inline constexpr std::array<hal::TransferFunction, 2> kTransferFunctions{
    hal::TransferFunction::sdr, hal::TransferFunction::srgb};
inline constexpr std::uint32_t kMaxTextureSize = 8192;
inline constexpr std::uint32_t kMaxLayerCount = 64;

// convert 片元的 uniform，须与 metal_color_convert_shaders.hpp 中的 MSL 布局一致。
struct ColorConvertUniformsCpu {
  float y_offset = 16.0F / 255.0F;
  float y_scale = 255.0F / 219.0F;
  float r_v = 1.5748F;
  float g_u = -0.187324F;
  float g_v = -0.468124F;
  float b_u = 1.8556F;
  float chroma_scale = 255.0F / 224.0F;
  std::uint32_t rotation_cw = 0;
  std::uint32_t flip_horizontal = 0;
  std::uint32_t apply_gamut = 0;
  std::uint32_t pad0 = 0;
  std::uint32_t pad1 = 0;
  float gamut_row0[4] = {1.0F, 0.0F, 0.0F, 0.0F};
  float gamut_row1[4] = {0.0F, 1.0F, 0.0F, 0.0F};
  float gamut_row2[4] = {0.0F, 0.0F, 1.0F, 0.0F};
};

// compose 片元的 uniform，须与 metal_color_convert_shaders.hpp 中的 MSL 布局一致。
struct ComposeUniformsCpu {
  float col0[4];
  float col1[4];
  float col2[4];
  float col3[4];
  float src_size[2];
  float dst_size[2];
  float opacity;
  std::uint32_t multiply_mode;
  std::uint32_t pad0;
  std::uint32_t pad1;
};

struct MetalRenderer::Impl {
  explicit Impl(MetalGpuContext& ctx);
  ~Impl();

  bool ready = false;
  bool configured = false;
  hal::RendererConfig config{};
  std::atomic<std::int64_t> latency_ns{0};

  id<MTLLibrary> library = nil;
  id<MTLSamplerState> linear_sampler = nil;
  std::array<id<MTLRenderPipelineState>, 2> pso_nv12{nil, nil};
  std::array<id<MTLRenderPipelineState>, 2> pso_yuv420p{nil, nil};
  std::array<id<MTLRenderPipelineState>, 2> pso_rgb{nil, nil};
  std::array<std::array<id<MTLRenderPipelineState>, 3>, 2> pso_compose{};
};

}  // namespace mediaflow::platform::apple
