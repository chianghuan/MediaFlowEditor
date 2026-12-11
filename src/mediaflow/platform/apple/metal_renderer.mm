// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/platform/apple/metal_renderer.hpp"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>
#include <utility>

#include "mediaflow/core/coroutine/callback_awaiter.hpp"
#include "mediaflow/core/executor/executor.hpp"
#include "mediaflow/platform/apple/metal_color_convert_shaders.hpp"

namespace mediaflow::platform::apple {
namespace {

constexpr std::array<hal::PixelFormat, 2> kOutputFormats{
    hal::PixelFormat::bgra8, hal::PixelFormat::rgba8};
constexpr std::array<hal::TransferFunction, 2> kTransferFunctions{
    hal::TransferFunction::sdr, hal::TransferFunction::srgb};
constexpr std::uint32_t kMaxTextureSize = 8192;
constexpr std::uint32_t kMaxLayerCount = 64;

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

struct Mat3 {
  double m[3][3] = {{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}};
};

struct PrimariesXy {
  double rx, ry, gx, gy, bx, by;
};

PrimariesXy primaries_xy(hal::ColorPrimaries p) noexcept {
  switch (p) {
    case hal::ColorPrimaries::bt601:
      return {0.630, 0.340, 0.310, 0.595, 0.155, 0.070};
    case hal::ColorPrimaries::display_p3:
      return {0.680, 0.320, 0.265, 0.690, 0.150, 0.060};
    case hal::ColorPrimaries::bt2020:
      return {0.708, 0.292, 0.170, 0.797, 0.131, 0.046};
    case hal::ColorPrimaries::bt709:
    case hal::ColorPrimaries::unspecified:
    default:
      return {0.640, 0.330, 0.300, 0.600, 0.150, 0.060};
  }
}

Mat3 invert_mat3(const Mat3& a) noexcept {
  const double c00 = a.m[1][1] * a.m[2][2] - a.m[1][2] * a.m[2][1];
  const double c01 = -(a.m[1][0] * a.m[2][2] - a.m[1][2] * a.m[2][0]);
  const double c02 = a.m[1][0] * a.m[2][1] - a.m[1][1] * a.m[2][0];
  const double c10 = -(a.m[0][1] * a.m[2][2] - a.m[0][2] * a.m[2][1]);
  const double c11 = a.m[0][0] * a.m[2][2] - a.m[0][2] * a.m[2][0];
  const double c12 = -(a.m[0][0] * a.m[2][1] - a.m[0][1] * a.m[2][0]);
  const double c20 = a.m[0][1] * a.m[1][2] - a.m[0][2] * a.m[1][1];
  const double c21 = -(a.m[0][0] * a.m[1][2] - a.m[0][2] * a.m[1][0]);
  const double c22 = a.m[0][0] * a.m[1][1] - a.m[0][1] * a.m[1][0];
  const double det = a.m[0][0] * c00 + a.m[0][1] * c01 + a.m[0][2] * c02;
  if (std::abs(det) < 1e-12) {
    return Mat3{};
  }
  const double inv = 1.0 / det;
  Mat3 r;
  r.m[0][0] = c00 * inv;
  r.m[0][1] = c10 * inv;
  r.m[0][2] = c20 * inv;
  r.m[1][0] = c01 * inv;
  r.m[1][1] = c11 * inv;
  r.m[1][2] = c21 * inv;
  r.m[2][0] = c02 * inv;
  r.m[2][1] = c12 * inv;
  r.m[2][2] = c22 * inv;
  return r;
}

Mat3 mul_mat3(const Mat3& a, const Mat3& b) noexcept {
  Mat3 r{};
  for (int i = 0; i < 3; ++i) {
    for (int j = 0; j < 3; ++j) {
      r.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j];
    }
  }
  return r;
}

Mat3 rgb_to_xyz_mat3(hal::ColorPrimaries p) noexcept {
  constexpr double kD65X = 0.3127;
  constexpr double kD65Y = 0.3290;
  const PrimariesXy xy = primaries_xy(p);
  Mat3 basis;
  basis.m[0][0] = xy.rx / xy.ry;
  basis.m[1][0] = 1.0;
  basis.m[2][0] = (1.0 - xy.rx - xy.ry) / xy.ry;
  basis.m[0][1] = xy.gx / xy.gy;
  basis.m[1][1] = 1.0;
  basis.m[2][1] = (1.0 - xy.gx - xy.gy) / xy.gy;
  basis.m[0][2] = xy.bx / xy.by;
  basis.m[1][2] = 1.0;
  basis.m[2][2] = (1.0 - xy.bx - xy.by) / xy.by;

  const double wx = kD65X / kD65Y;
  const double wy = 1.0;
  const double wz = (1.0 - kD65X - kD65Y) / kD65Y;
  const Mat3 inv_b = invert_mat3(basis);
  const double sr = inv_b.m[0][0] * wx + inv_b.m[0][1] * wy + inv_b.m[0][2] * wz;
  const double sg = inv_b.m[1][0] * wx + inv_b.m[1][1] * wy + inv_b.m[1][2] * wz;
  const double sb = inv_b.m[2][0] * wx + inv_b.m[2][1] * wy + inv_b.m[2][2] * wz;

  Mat3 res;
  for (int row = 0; row < 3; ++row) {
    res.m[row][0] = basis.m[row][0] * sr;
    res.m[row][1] = basis.m[row][1] * sg;
    res.m[row][2] = basis.m[row][2] * sb;
  }
  return res;
}

ColorConvertUniformsCpu make_color_uniforms(const hal::ColorInfo& src, const hal::ColorInfo& dst,
                                            int rotation_cw, bool flip_horizontal) noexcept {
  ColorConvertUniformsCpu u;
  const bool full_range = src.range == hal::ColorRange::full;
  u.y_offset = full_range ? 0.0F : (16.0F / 255.0F);
  u.y_scale = full_range ? 1.0F : (255.0F / 219.0F);
  u.chroma_scale = full_range ? 1.0F : (255.0F / 224.0F);

  switch (src.matrix) {
    case hal::MatrixCoefficients::bt601:
      u.r_v = 1.402F;
      u.g_u = -0.344136F;
      u.g_v = -0.714136F;
      u.b_u = 1.772F;
      break;
    case hal::MatrixCoefficients::bt2020_ncl:
      u.r_v = 1.4746F;
      u.g_u = -0.164553F;
      u.g_v = -0.571353F;
      u.b_u = 1.8814F;
      break;
    case hal::MatrixCoefficients::bt709:
    case hal::MatrixCoefficients::smpte2085:
    case hal::MatrixCoefficients::identity:
    case hal::MatrixCoefficients::unspecified:
    default:
      u.r_v = 1.5748F;
      u.g_u = -0.187324F;
      u.g_v = -0.468124F;
      u.b_u = 1.8556F;
      break;
  }

  const int norm_rot = ((rotation_cw % 360) + 360) % 360;
  u.rotation_cw = static_cast<std::uint32_t>(norm_rot);
  u.flip_horizontal = flip_horizontal ? 1U : 0U;

  if (src.primaries != hal::ColorPrimaries::unspecified &&
      dst.primaries != hal::ColorPrimaries::unspecified && src.primaries != dst.primaries) {
    const Mat3 m = mul_mat3(invert_mat3(rgb_to_xyz_mat3(dst.primaries)),
                            rgb_to_xyz_mat3(src.primaries));
    u.apply_gamut = 1U;
    for (int j = 0; j < 3; ++j) {
      u.gamut_row0[j] = static_cast<float>(m.m[0][j]);
      u.gamut_row1[j] = static_cast<float>(m.m[1][j]);
      u.gamut_row2[j] = static_cast<float>(m.m[2][j]);
    }
  }
  return u;
}

id<MTLRenderPipelineState> build_pso(id<MTLDevice> device, id<MTLLibrary> lib, NSString* vs_name,
                                     NSString* fs_name, MTLPixelFormat color_fmt,
                                     bool enable_blend, hal::BlendMode blend_mode) {
  id<MTLFunction> vs = [lib newFunctionWithName:vs_name];
  id<MTLFunction> fs = [lib newFunctionWithName:fs_name];
  if (vs == nil || fs == nil) {
    return nil;
  }
  MTLRenderPipelineDescriptor* desc = [[MTLRenderPipelineDescriptor alloc] init];
  desc.vertexFunction = vs;
  desc.fragmentFunction = fs;
  desc.colorAttachments[0].pixelFormat = color_fmt;
  if (enable_blend) {
    desc.colorAttachments[0].blendingEnabled = YES;
    desc.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
    desc.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
    desc.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorZero;
    desc.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
    if (blend_mode == hal::BlendMode::source_over) {
      desc.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
      desc.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    } else if (blend_mode == hal::BlendMode::add) {
      desc.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
      desc.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
    } else {
      // multiply：fragment 已输出 mix(1, src, a)，用 dst * src_out 精确混合。
      desc.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorDestinationColor;
      desc.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorZero;
    }
  }
  NSError* err = nil;
  return [device newRenderPipelineStateWithDescriptor:desc error:&err];
}

}  // namespace

struct MetalRenderer::Impl {
  explicit Impl(MetalGpuContext& ctx) {
    @autoreleasepool {
      id<MTLDevice> device = (__bridge id<MTLDevice>)ctx.native_device();
      if (device == nil) {
        return;
      }
      NSError* err = nil;
      MTLCompileOptions* opts = [[MTLCompileOptions alloc] init];
      NSString* src = [NSString stringWithUTF8String:kMetalColorConvertAndComposeShaderSource];
      library = [device newLibraryWithSource:src options:opts error:&err];
      if (library == nil) {
        return;
      }

      MTLSamplerDescriptor* sdesc = [[MTLSamplerDescriptor alloc] init];
      sdesc.minFilter = MTLSamplerMinMagFilterLinear;
      sdesc.magFilter = MTLSamplerMinMagFilterLinear;
      sdesc.sAddressMode = MTLSamplerAddressModeClampToEdge;
      sdesc.tAddressMode = MTLSamplerAddressModeClampToEdge;
      linear_sampler = [device newSamplerStateWithDescriptor:sdesc];

      // 预编译 BGRA8 (index 0) 与 RGBA8 (index 1) 两套目标格式的全部 PSO。
      const std::array<MTLPixelFormat, 2> fmts{MTLPixelFormatBGRA8Unorm, MTLPixelFormatRGBA8Unorm};
      for (std::size_t f = 0; f < 2; ++f) {
        pso_nv12[f] = build_pso(device, library, @"mf_color_vertex", @"mf_convert_nv12", fmts[f],
                                false, hal::BlendMode::source_over);
        pso_yuv420p[f] = build_pso(device, library, @"mf_color_vertex", @"mf_convert_yuv420p",
                                   fmts[f], false, hal::BlendMode::source_over);
        pso_rgb[f] = build_pso(device, library, @"mf_color_vertex", @"mf_convert_rgb", fmts[f],
                               false, hal::BlendMode::source_over);
        pso_compose[f][0] = build_pso(device, library, @"mf_compose_vertex", @"mf_compose_fragment",
                                      fmts[f], true, hal::BlendMode::source_over);
        pso_compose[f][1] = build_pso(device, library, @"mf_compose_vertex", @"mf_compose_fragment",
                                      fmts[f], true, hal::BlendMode::add);
        pso_compose[f][2] = build_pso(device, library, @"mf_compose_vertex", @"mf_compose_fragment",
                                      fmts[f], true, hal::BlendMode::multiply);
      }

      ready = (linear_sampler != nil && pso_nv12[0] != nil && pso_yuv420p[0] != nil &&
               pso_rgb[0] != nil && pso_compose[0][0] != nil && pso_compose[0][1] != nil &&
               pso_compose[0][2] != nil && pso_nv12[1] != nil && pso_compose[1][0] != nil);
    }
  }

  ~Impl() {
    @autoreleasepool {
      for (std::size_t f = 0; f < 2; ++f) {
        pso_nv12[f] = nil;
        pso_yuv420p[f] = nil;
        pso_rgb[f] = nil;
        for (std::size_t b = 0; b < 3; ++b) {
          pso_compose[f][b] = nil;
        }
      }
      linear_sampler = nil;
      library = nil;
    }
  }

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

MetalRenderer::MetalRenderer() : impl_(std::make_unique<Impl>(context_)) {}

MetalRenderer::~MetalRenderer() { reset_pools(); }

bool MetalRenderer::valid() const noexcept {
  return context_.valid() && impl_ != nullptr && impl_->ready;
}

hal::RendererCapabilities MetalRenderer::query_capabilities() const noexcept {
  return hal::RendererCapabilities{
      kMaxTextureSize,
      kMaxTextureSize,
      kMaxLayerCount,
      std::span<const hal::PixelFormat>(kOutputFormats.data(), kOutputFormats.size()),
      std::span<const hal::TransferFunction>(kTransferFunctions.data(), kTransferFunctions.size()),
  };
}

core::Status MetalRenderer::configure(const hal::RendererConfig& config) {
  if (!valid()) {
    return core::ErrorCode::not_ready;
  }
  if (config.output.width == 0 || config.output.height == 0 ||
      config.output.width > kMaxTextureSize || config.output.height > kMaxTextureSize) {
    return core::ErrorCode::invalid_argument;
  }
  if (config.output.format != hal::PixelFormat::bgra8 &&
      config.output.format != hal::PixelFormat::rgba8) {
    return core::ErrorCode::unsupported_format;
  }
  if (config.output.kind != hal::TextureKind::native_texture &&
      config.output.kind != hal::TextureKind::cpu_buffer) {
    return core::ErrorCode::unsupported_format;
  }
  if (config.output_color.hdr()) {
    return core::ErrorCode::unsupported_format;
  }

  impl_->config = config;
  impl_->configured = true;
  return {};
}

bool MetalRenderer::supports_input(hal::PixelFormat format) const noexcept {
  if (!valid()) {
    return false;
  }
  return format == hal::PixelFormat::nv12 || format == hal::PixelFormat::yuv420p ||
         format == hal::PixelFormat::bgra8 || format == hal::PixelFormat::rgba8;
}

core::Task<core::Expected<hal::RenderResult>> MetalRenderer::convert(
    const hal::GpuColorConvertRequest& request, const core::VideoToken& token) {
  co_await core::schedule_on(context_.executor());

  if (!valid()) {
    co_return core::ErrorCode::not_ready;
  }
  if (token.cancelled()) {
    co_return core::ErrorCode::cancelled;
  }
  if (!request.input.valid() || request.output_width == 0 || request.output_height == 0 ||
      request.output_width > kMaxTextureSize || request.output_height > kMaxTextureSize) {
    co_return core::ErrorCode::invalid_argument;
  }
  if (request.output_format != hal::PixelFormat::bgra8 &&
      request.output_format != hal::PixelFormat::rgba8) {
    co_return core::ErrorCode::unsupported_format;
  }

  const auto* in_tex = request.input.as<hal::GpuTexture>();
  if (in_tex == nullptr || !supports_input(in_tex->format)) {
    co_return core::ErrorCode::unsupported_format;
  }
  if (in_tex->color.hdr() || request.output_color.hdr()) {
    co_return core::ErrorCode::unsupported_format;
  }

  const auto started = std::chrono::steady_clock::now();
  const hal::TextureDescriptor out_desc{hal::TextureKind::native_texture, request.output_format,
                                        request.output_width, request.output_height};
  core::BufferHandle out_handle = context_.texture_pool(out_desc).acquire();
  if (!out_handle.valid()) {
    co_return core::ErrorCode::render_failed;
  }
  auto* out_gpu = out_handle.as<hal::GpuTexture>();
  out_gpu->color = request.output_color;
  out_gpu->completion_fence = 0;

  core::FrameRef out_frame(std::move(out_handle));
  auto done = std::make_shared<core::CallbackAwaiter>(&context_.executor());
  bool committed = false;

  @autoreleasepool {
    id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)context_.native_command_queue();
    id<MTLTexture> dst_tex = (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(out_frame, 0);
    if (queue == nil || dst_tex == nil) {
      co_return core::ErrorCode::render_failed;
    }

    const std::size_t fmt_idx = request.output_format == hal::PixelFormat::rgba8 ? 1U : 0U;
    id<MTLRenderPipelineState> pso = nil;
    if (in_tex->format == hal::PixelFormat::nv12) {
      pso = impl_->pso_nv12[fmt_idx];
    } else if (in_tex->format == hal::PixelFormat::yuv420p) {
      pso = impl_->pso_yuv420p[fmt_idx];
    } else {
      pso = impl_->pso_rgb[fmt_idx];
    }
    if (pso == nil) {
      co_return core::ErrorCode::render_failed;
    }

    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    if (cmd == nil) {
      co_return core::ErrorCode::render_failed;
    }

    MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = dst_tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;

    id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:rpd];
    if (enc == nil) {
      co_return core::ErrorCode::render_failed;
    }

    [enc setRenderPipelineState:pso];
    [enc setFragmentSamplerState:impl_->linear_sampler atIndex:0];

    const ColorConvertUniformsCpu uniforms =
        make_color_uniforms(in_tex->color, request.output_color, request.rotation_cw,
                            request.flip_horizontal);
    [enc setFragmentBytes:&uniforms length:sizeof(uniforms) atIndex:0];

    if (in_tex->format == hal::PixelFormat::nv12) {
      id<MTLTexture> ty = (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(request.input, 0);
      id<MTLTexture> tuv =
          (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(request.input, 1);
      if (ty == nil || tuv == nil) {
        [enc endEncoding];
        co_return core::ErrorCode::render_failed;
      }
      [enc setFragmentTexture:ty atIndex:0];
      [enc setFragmentTexture:tuv atIndex:1];
    } else if (in_tex->format == hal::PixelFormat::yuv420p) {
      id<MTLTexture> ty = (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(request.input, 0);
      id<MTLTexture> tu = (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(request.input, 1);
      id<MTLTexture> tv = (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(request.input, 2);
      if (ty == nil || tu == nil || tv == nil) {
        [enc endEncoding];
        co_return core::ErrorCode::render_failed;
      }
      [enc setFragmentTexture:ty atIndex:0];
      [enc setFragmentTexture:tu atIndex:1];
      [enc setFragmentTexture:tv atIndex:2];
    } else {
      id<MTLTexture> trgb =
          (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(request.input, 0);
      if (trgb == nil) {
        [enc endEncoding];
        co_return core::ErrorCode::render_failed;
      }
      [enc setFragmentTexture:trgb atIndex:0];
    }

    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];

    [cmd addCompletedHandler:^(id<MTLCommandBuffer>) {
      done->complete();
    }];
    [cmd commit];
    committed = true;
  }

  if (!committed) {
    co_return core::ErrorCode::render_failed;
  }
  co_await *done;

  if (token.cancelled()) {
    co_return core::ErrorCode::cancelled;
  }
  const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now() - started);
  co_return hal::RenderResult{std::move(out_frame), 0, elapsed};
}

core::Task<core::Expected<hal::RenderResult>> MetalRenderer::render(
    const hal::RenderRequest& request, const core::VideoToken& token) {
  co_await core::schedule_on(context_.executor());

  if (!valid() || !impl_->configured) {
    co_return core::ErrorCode::not_ready;
  }
  if (token.cancelled()) {
    co_return core::ErrorCode::cancelled;
  }
  if (request.layers.size() > kMaxLayerCount) {
    co_return core::ErrorCode::invalid_argument;
  }

  const auto started = std::chrono::steady_clock::now();
  const hal::TextureDescriptor out_desc = impl_->config.output;
  core::BufferHandle out_handle = context_.texture_pool(out_desc).acquire();
  if (!out_handle.valid()) {
    co_return core::ErrorCode::render_failed;
  }
  auto* out_gpu = out_handle.as<hal::GpuTexture>();
  out_gpu->color = impl_->config.output_color;
  out_gpu->completion_fence = 0;

  core::FrameRef out_frame(std::move(out_handle));
  auto done = std::make_shared<core::CallbackAwaiter>(&context_.executor());
  bool committed = false;

  @autoreleasepool {
    id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)context_.native_command_queue();
    id<MTLTexture> dst_tex = (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(out_frame, 0);
    if (queue == nil || dst_tex == nil) {
      co_return core::ErrorCode::render_failed;
    }

    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    if (cmd == nil) {
      co_return core::ErrorCode::render_failed;
    }

    MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = dst_tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;

    id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:rpd];
    if (enc == nil) {
      co_return core::ErrorCode::render_failed;
    }

    const std::size_t fmt_idx = out_desc.format == hal::PixelFormat::rgba8 ? 1U : 0U;
    [enc setFragmentSamplerState:impl_->linear_sampler atIndex:0];

    for (const hal::RenderLayer& layer : request.layers) {
      if (!layer.texture.valid() || layer.opacity <= 0.0F) {
        continue;
      }
      const auto* src_meta = layer.texture.as<hal::GpuTexture>();
      if (src_meta == nullptr || src_meta->width == 0 || src_meta->height == 0) {
        continue;
      }
      id<MTLTexture> src_tex =
          (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(layer.texture, 0);
      if (src_tex == nil) {
        [enc endEncoding];
        co_return core::ErrorCode::unsupported_format;
      }

      const std::size_t blend_idx =
          layer.blend == hal::BlendMode::add
              ? 1U
              : (layer.blend == hal::BlendMode::multiply ? 2U : 0U);
      [enc setRenderPipelineState:impl_->pso_compose[fmt_idx][blend_idx]];

      ComposeUniformsCpu u{};
      for (int i = 0; i < 4; ++i) {
        u.col0[i] = layer.transform[static_cast<std::size_t>(0 + i)];
        u.col1[i] = layer.transform[static_cast<std::size_t>(4 + i)];
        u.col2[i] = layer.transform[static_cast<std::size_t>(8 + i)];
        u.col3[i] = layer.transform[static_cast<std::size_t>(12 + i)];
      }
      u.src_size[0] = static_cast<float>(src_meta->width);
      u.src_size[1] = static_cast<float>(src_meta->height);
      u.dst_size[0] = static_cast<float>(out_desc.width);
      u.dst_size[1] = static_cast<float>(out_desc.height);
      u.opacity = std::clamp(layer.opacity, 0.0F, 1.0F);
      u.multiply_mode = layer.blend == hal::BlendMode::multiply ? 1U : 0U;

      [enc setVertexBytes:&u length:sizeof(u) atIndex:0];
      [enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
      [enc setFragmentTexture:src_tex atIndex:0];
      [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    }

    [enc endEncoding];
    [cmd addCompletedHandler:^(id<MTLCommandBuffer>) {
      done->complete();
    }];
    [cmd commit];
    committed = true;
  }

  if (!committed) {
    co_return core::ErrorCode::render_failed;
  }
  co_await *done;

  if (token.cancelled()) {
    co_return core::ErrorCode::cancelled;
  }

  if (out_desc.kind == hal::TextureKind::cpu_buffer) {
    if (!MetalGpuContext::readback_to_cpu(out_frame)) {
      co_return core::ErrorCode::render_failed;
    }
  }

  const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now() - started);
  impl_->latency_ns.store(elapsed.count(), std::memory_order_relaxed);
  co_return hal::RenderResult{std::move(out_frame), 0, elapsed};
}

std::chrono::nanoseconds MetalRenderer::latency() const noexcept {
  return std::chrono::nanoseconds{impl_->latency_ns.load(std::memory_order_relaxed)};
}

hal::IGpuContext& MetalRenderer::context() noexcept { return context_; }

void MetalRenderer::reset_pools() noexcept { context_.clear_pools(); }

}  // namespace mediaflow::platform::apple
