#pragma once

// 色彩描述、HDR 静态元数据与压缩包 side data 的公共类型。
//
// 约束（design: 色彩与 HDR 描述、side data 通道）：
// 1. 本层只描述与传递色彩信息，不定义转换公式；转换实现归 ColorConvertStage。
// 2. 能力由后端经能力查询上报，调用方不得按平台猜测是否支持 HDR。
// 3. side data 承载 HDR 静态元数据与 Dolby Vision RPU 等码流级元数据，
//    必须能跨 demux → decode → compose → encode → mux 全链路透传。
// 4. 本头文件不含任何平台 SDK 头文件。

#include <cstdint>
#include <span>

namespace mediaflow::hal {

// 色度坐标的参考原色。
enum class ColorPrimaries : std::uint8_t {
  unspecified = 0,
  bt709,
  bt601,
  display_p3,
  bt2020,
};

// 光电传输函数。pq / hlg 为 HDR 传递函数。
enum class TransferFunction : std::uint8_t {
  unspecified = 0,
  sdr,      // 传统 SDR（BT.1886）
  srgb,
  linear,
  pq,       // SMPTE ST 2084（HDR10 / Dolby Vision 基础层）
  hlg,      // ARIB STD-B67
};

// YUV 与 RGB 之间的矩阵系数。
enum class MatrixCoefficients : std::uint8_t {
  identity = 0,  // RGB 直通
  bt709,
  bt601,
  bt2020_ncl,
  smpte2085,
};

// 量化范围。
enum class ColorRange : std::uint8_t {
  unspecified = 0,
  limited,
  full,
};

// 采样位深；float16 表示浮点纹理。
enum class BitDepth : std::uint8_t {
  unknown = 0,
  bit8 = 8,
  bit10 = 10,
  bit12 = 12,
  float16 = 16,
};

// 一帧/一个表面的色彩描述。逐跳携带，使色彩判定不依赖约定。
struct ColorInfo {
  ColorPrimaries primaries = ColorPrimaries::unspecified;
  TransferFunction transfer = TransferFunction::unspecified;
  MatrixCoefficients matrix = MatrixCoefficients::identity;
  ColorRange range = ColorRange::unspecified;
  BitDepth bit_depth = BitDepth::unknown;

  // HDR 仅由传递函数判定；色域与位深单独表达。
  bool hdr() const noexcept {
    return transfer == TransferFunction::pq || transfer == TransferFunction::hlg;
  }

  friend bool operator==(const ColorInfo&, const ColorInfo&) noexcept = default;
};

// HDR 静态元数据（容器/码流携带的 MaxCLL、MaxFALL、母版亮度）。
struct HdrStaticMetadata {
  float max_content_light_level = 0.0F;        // MaxCLL，单位 nits
  float max_frame_average_light_level = 0.0F;  // MaxFALL，单位 nits
  float mastering_max_luminance = 0.0F;        // 母版最大亮度，单位 nits
  float mastering_min_luminance = 0.0F;        // 母版最小亮度，单位 nits

  friend bool operator==(const HdrStaticMetadata&, const HdrStaticMetadata&) noexcept = default;
};

// side data 类型。字节布局由类型自身的规范决定，本层只做透传。
enum class SideDataType : std::uint8_t {
  hdr_static_metadata = 0,
  mastering_display,
  dolby_vision_rpu,
  dolby_vision_config,
};

// 一条 side data：类型 + 原始字节。
//
// 生命周期与所属压缩包的数据一致：由持有包数据的一方保证字节有效；
// 采用薄包装的后端必须把 side data 拷贝进自有存储。
struct SideDataEntry {
  SideDataType type = SideDataType::hdr_static_metadata;
  std::span<const std::uint8_t> data;
};

}  // namespace mediaflow::hal
