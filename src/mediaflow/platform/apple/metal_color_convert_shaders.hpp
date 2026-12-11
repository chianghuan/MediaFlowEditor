// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// Apple Metal 内置色彩转换（GpuColorConvertStage）及基础合成/上屏着色器源码。
//
// 职责边界：
// - 仅服务于核心颜色转换（NV12 / YUV420P / RGB → 工作空间 BGRA8/RGBA8 + 朝向归一化）、
//   基础多轨混合（CompositorStage）与 CAMetalLayer 视口上屏；
// - 未来单轨/多轨动态 Effect（滤镜、转场、ISF Shader）各自独立管理与编译，不放入本文件。
// - 纯 C++ 常量字符串，不含 Objective-C/Metal SDK 头文件。

namespace mediaflow::platform::apple {

inline constexpr const char* kMetalColorConvertAndComposeShaderSource = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct ColorConvertUniforms {
  float y_offset;
  float y_scale;
  float r_v;
  float g_u;
  float g_v;
  float b_u;
  float chroma_scale;
  uint32_t rotation_cw;
  uint32_t flip_horizontal;
  uint32_t apply_gamut;
  uint32_t pad0;
  uint32_t pad1;
  float4 gamut_row0;
  float4 gamut_row1;
  float4 gamut_row2;
};

struct ColorVertexOut {
  float4 position [[position]];
  float2 uv;
};

vertex ColorVertexOut mf_color_vertex(uint vid [[vertex_id]]) {
  const float2 pos[3] = {
      float2(-1.0,  1.0),
      float2( 3.0,  1.0),
      float2(-1.0, -3.0),
  };
  const float2 uv[3] = {
      float2(0.0, 0.0),
      float2(2.0, 0.0),
      float2(0.0, 2.0),
  };
  ColorVertexOut out;
  out.position = float4(pos[vid], 0.0, 1.0);
  out.uv = uv[vid];
  return out;
}

static inline float2 apply_orientation_uv(float2 uv, uint32_t rotation_cw,
                                          uint32_t flip_horizontal) {
  float2 src = uv;
  if (rotation_cw == 90u) {
    src = float2(uv.y, 1.0 - uv.x);
  } else if (rotation_cw == 180u) {
    src = float2(1.0 - uv.x, 1.0 - uv.y);
  } else if (rotation_cw == 270u) {
    src = float2(1.0 - uv.y, uv.x);
  }
  if (flip_horizontal != 0u) {
    src.x = 1.0 - src.x;
  }
  return src;
}

static inline float srgb_to_linear_ch(float v) {
  return (v <= 0.04045) ? (v / 12.92) : pow((v + 0.055) / 1.055, 2.4);
}

static inline float linear_to_srgb_ch(float v) {
  return (v <= 0.0031308) ? (v * 12.92) : (1.055 * pow(v, 1.0 / 2.4) - 0.055);
}

static inline float3 maybe_apply_gamut(float3 rgb, constant ColorConvertUniforms& u) {
  rgb = clamp(rgb, 0.0, 1.0);
  if (u.apply_gamut == 0u) {
    return rgb;
  }
  float3 lin = float3(srgb_to_linear_ch(rgb.r), srgb_to_linear_ch(rgb.g), srgb_to_linear_ch(rgb.b));
  float3 mapped = float3(dot(u.gamut_row0.xyz, lin),
                         dot(u.gamut_row1.xyz, lin),
                         dot(u.gamut_row2.xyz, lin));
  mapped = clamp(mapped, 0.0, 1.0);
  return float3(linear_to_srgb_ch(mapped.r),
                linear_to_srgb_ch(mapped.g),
                linear_to_srgb_ch(mapped.b));
}

static inline float3 yuv_to_rgb(float y_raw, float u_raw, float v_raw,
                                constant ColorConvertUniforms& u) {
  float y = (y_raw - u.y_offset) * u.y_scale;
  float cb = (u_raw - (128.0 / 255.0)) * u.chroma_scale;
  float cr = (v_raw - (128.0 / 255.0)) * u.chroma_scale;
  float r = y + u.r_v * cr;
  float g = y + u.g_u * cb + u.g_v * cr;
  float b = y + u.b_u * cb;
  return maybe_apply_gamut(float3(r, g, b), u);
}

fragment float4 mf_convert_nv12(ColorVertexOut in [[stage_in]],
                                texture2d<float> tex_y [[texture(0)]],
                                texture2d<float> tex_uv [[texture(1)]],
                                sampler linear_sampler [[sampler(0)]],
                                constant ColorConvertUniforms& u [[buffer(0)]]) {
  float2 uv = apply_orientation_uv(in.uv, u.rotation_cw, u.flip_horizontal);
  float y = tex_y.sample(linear_sampler, uv).r;
  float2 c = tex_uv.sample(linear_sampler, uv).rg;
  return float4(yuv_to_rgb(y, c.x, c.y, u), 1.0);
}

fragment float4 mf_convert_yuv420p(ColorVertexOut in [[stage_in]],
                                   texture2d<float> tex_y [[texture(0)]],
                                   texture2d<float> tex_u [[texture(1)]],
                                   texture2d<float> tex_v [[texture(2)]],
                                   sampler linear_sampler [[sampler(0)]],
                                   constant ColorConvertUniforms& u [[buffer(0)]]) {
  float2 uv = apply_orientation_uv(in.uv, u.rotation_cw, u.flip_horizontal);
  float y = tex_y.sample(linear_sampler, uv).r;
  float cb = tex_u.sample(linear_sampler, uv).r;
  float cr = tex_v.sample(linear_sampler, uv).r;
  return float4(yuv_to_rgb(y, cb, cr, u), 1.0);
}

fragment float4 mf_convert_rgb(ColorVertexOut in [[stage_in]],
                               texture2d<float> tex_rgb [[texture(0)]],
                               sampler linear_sampler [[sampler(0)]],
                               constant ColorConvertUniforms& u [[buffer(0)]]) {
  float2 uv = apply_orientation_uv(in.uv, u.rotation_cw, u.flip_horizontal);
  float4 c = tex_rgb.sample(linear_sampler, uv);
  return float4(maybe_apply_gamut(c.rgb, u), c.a);
}

struct ComposeUniforms {
  float4 col0;
  float4 col1;
  float4 col2;
  float4 col3;
  float2 src_size;
  float2 dst_size;
  float opacity;
  uint32_t multiply_mode;
  uint32_t pad0;
  uint32_t pad1;
};

struct ComposeVertexOut {
  float4 position [[position]];
  float2 uv;
};

vertex ComposeVertexOut mf_compose_vertex(uint vid [[vertex_id]],
                                          constant ComposeUniforms& u [[buffer(0)]]) {
  const float2 unit[4] = {
      float2(0.0, 0.0),
      float2(1.0, 0.0),
      float2(0.0, 1.0),
      float2(1.0, 1.0),
  };
  float2 local = unit[vid] * u.src_size;
  float4x4 m = float4x4(u.col0, u.col1, u.col2, u.col3);
  float4 dst = m * float4(local.x, local.y, 0.0, 1.0);
  float ndc_x = (dst.x / u.dst_size.x) * 2.0 - 1.0;
  float ndc_y = 1.0 - (dst.y / u.dst_size.y) * 2.0;

  ComposeVertexOut out;
  out.position = float4(ndc_x, ndc_y, 0.0, 1.0);
  out.uv = unit[vid];
  return out;
}

fragment float4 mf_compose_fragment(ComposeVertexOut in [[stage_in]],
                                    texture2d<float> tex [[texture(0)]],
                                    sampler linear_sampler [[sampler(0)]],
                                    constant ComposeUniforms& u [[buffer(0)]]) {
  float4 c = tex.sample(linear_sampler, in.uv);
  float a = clamp(c.a * u.opacity, 0.0, 1.0);
  if (u.multiply_mode != 0u) {
    return float4(mix(float3(1.0), c.rgb, a), 1.0);
  }
  return float4(c.rgb, a);
}
)MSL";

inline constexpr const char* kMetalPresentShaderSource = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct PresentUniforms {
  float4 rect_norm; // (x0, y0, x1, y1) in [0,1] viewport space
};

struct PresentVertexOut {
  float4 pos [[position]];
  float2 uv;
};

vertex PresentVertexOut mf_present_vs(uint vid [[vertex_id]],
                                      constant PresentUniforms& u [[buffer(0)]]) {
  const float2 unit[4] = {
      float2(0.0, 0.0),
      float2(1.0, 0.0),
      float2(0.0, 1.0),
      float2(1.0, 1.0),
  };
  float2 p = mix(u.rect_norm.xy, u.rect_norm.zw, unit[vid]);
  PresentVertexOut o;
  o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
  o.uv = unit[vid];
  return o;
}

fragment float4 mf_present_fs(PresentVertexOut in [[stage_in]],
                              texture2d<float> tex [[texture(0)]],
                              sampler s [[sampler(0)]]) {
  return float4(tex.sample(s, in.uv).rgb, 1.0);
}
)MSL";

}  // namespace mediaflow::platform::apple
