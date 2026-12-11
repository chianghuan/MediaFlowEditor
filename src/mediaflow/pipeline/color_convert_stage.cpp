// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/pipeline/color_convert_stage.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>

#include "mediaflow/pipeline/simd/pixel_kernels.hpp"

namespace mediaflow::pipeline {

namespace {

using core::StageError;
using core::VideoResult;
using simd::IntMatrixQ13;

constexpr double kLimitedYOffset = 16.0;
constexpr double kLimitedYScale = 219.0;
constexpr double kLimitedChromaOffset = 128.0;
constexpr double kLimitedChromaScale = 224.0;
constexpr double kFullScale = 255.0;

struct RgbMatrix {
  double rv = 0.0;
  double gu = 0.0;
  double gv = 0.0;
  double bu = 0.0;
};

RgbMatrix matrix_for(hal::MatrixCoefficients coefficients) noexcept {
  switch (coefficients) {
    case hal::MatrixCoefficients::bt601:
      return RgbMatrix{1.402, -0.344136, -0.714136, 1.772};
    case hal::MatrixCoefficients::bt2020_ncl:
      return RgbMatrix{1.4746, -0.164553, -0.571353, 1.8814};
    case hal::MatrixCoefficients::bt709:
    case hal::MatrixCoefficients::smpte2085:
    case hal::MatrixCoefficients::identity:
    case hal::MatrixCoefficients::unspecified:
    default:
      return RgbMatrix{1.5748, -0.187324, -0.468124, 1.8556};
  }
}

constexpr IntMatrixQ13 kLimitedBt709{16, 9539, 14686, -1747, -4365, 17305};
constexpr IntMatrixQ13 kLimitedBt601{16, 9539, 13075, -3209, -6660, 16526};
constexpr IntMatrixQ13 kLimitedBt2020{16, 9539, 13752, -1535, -5329, 17546};

constexpr IntMatrixQ13 kFullBt709{0, 8192, 12901, -1535, -3835, 15201};
constexpr IntMatrixQ13 kFullBt601{0, 8192, 11485, -2819, -5850, 14516};
constexpr IntMatrixQ13 kFullBt2020{0, 8192, 12080, -1348, -4681, 15412};

const IntMatrixQ13& int_matrix_for(hal::MatrixCoefficients mc, bool full_range) noexcept {
  if (full_range) {
    switch (mc) {
      case hal::MatrixCoefficients::bt601:
        return kFullBt601;
      case hal::MatrixCoefficients::bt2020_ncl:
        return kFullBt2020;
      case hal::MatrixCoefficients::bt709:
      case hal::MatrixCoefficients::smpte2085:
      case hal::MatrixCoefficients::identity:
      case hal::MatrixCoefficients::unspecified:
      default:
        return kFullBt709;
    }
  }
  switch (mc) {
    case hal::MatrixCoefficients::bt601:
      return kLimitedBt601;
    case hal::MatrixCoefficients::bt2020_ncl:
      return kLimitedBt2020;
    case hal::MatrixCoefficients::bt709:
    case hal::MatrixCoefficients::smpte2085:
    case hal::MatrixCoefficients::identity:
    case hal::MatrixCoefficients::unspecified:
    default:
      return kLimitedBt709;
  }
}

double clamp01(double value) noexcept { return std::clamp(value, 0.0, 1.0); }

double srgb_to_linear(double value) noexcept {
  if (value <= 0.04045) {
    return value / 12.92;
  }
  return std::pow((value + 0.055) / 1.055, 2.4);
}

double linear_to_srgb(double value) noexcept {
  if (value <= 0.0031308) {
    return value * 12.92;
  }
  return 1.055 * std::pow(value, 1.0 / 2.4) - 0.055;
}

bool transfer_supported(hal::TransferFunction transfer) noexcept {
  return transfer != hal::TransferFunction::pq && transfer != hal::TransferFunction::hlg;
}

double convert_transfer(double value, hal::TransferFunction from,
                        hal::TransferFunction to) noexcept {
  if (from == to) {
    return value;
  }
  const bool from_linear = from == hal::TransferFunction::linear;
  const bool to_linear = to == hal::TransferFunction::linear;
  if (from_linear == to_linear) {
    return value;
  }
  return to_linear ? srgb_to_linear(value) : linear_to_srgb(value);
}

std::uint8_t to_byte(double value) noexcept {
  return static_cast<std::uint8_t>(std::lround(clamp01(value) * 255.0));
}

// ---- 线性光 3×3 色域原色（Primaries）转换 -------------------------------
// 所有标准原色均以 D65（x=0.3127, y=0.3290）为白点，矩阵每行和严格为 1，保证中性灰不变。

struct Mat3 {
  double m[3][3] = {{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}};
};

struct PrimariesXy {
  double rx, ry;
  double gx, gy;
  double bx, by;
};

PrimariesXy primaries_xy(hal::ColorPrimaries p) noexcept {
  switch (p) {
    case hal::ColorPrimaries::bt601:
      // SMPTE 170M / SMPTE-C (D65)
      return {0.630, 0.340, 0.310, 0.595, 0.155, 0.070};
    case hal::ColorPrimaries::display_p3:
      // SMPTE RP 432-1 (Display P3, D65)
      return {0.680, 0.320, 0.265, 0.690, 0.150, 0.060};
    case hal::ColorPrimaries::bt2020:
      // ITU-R BT.2020 (D65)
      return {0.708, 0.292, 0.170, 0.797, 0.131, 0.046};
    case hal::ColorPrimaries::bt709:
    case hal::ColorPrimaries::unspecified:
    default:
      // ITU-R BT.709 / sRGB (D65)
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
  const Mat3 inv_basis = invert_mat3(basis);
  const double sr = inv_basis.m[0][0] * wx + inv_basis.m[0][1] * wy + inv_basis.m[0][2] * wz;
  const double sg = inv_basis.m[1][0] * wx + inv_basis.m[1][1] * wy + inv_basis.m[1][2] * wz;
  const double sb = inv_basis.m[2][0] * wx + inv_basis.m[2][1] * wy + inv_basis.m[2][2] * wz;

  Mat3 res;
  for (int row = 0; row < 3; ++row) {
    res.m[row][0] = basis.m[row][0] * sr;
    res.m[row][1] = basis.m[row][1] * sg;
    res.m[row][2] = basis.m[row][2] * sb;
  }
  return res;
}

bool needs_gamut_conversion(hal::ColorPrimaries src, hal::ColorPrimaries dst) noexcept {
  return src != hal::ColorPrimaries::unspecified && dst != hal::ColorPrimaries::unspecified &&
         src != dst;
}

Mat3 gamut_conversion_matrix(hal::ColorPrimaries src, hal::ColorPrimaries dst) noexcept {
  if (!needs_gamut_conversion(src, dst)) {
    return Mat3{};
  }
  return mul_mat3(invert_mat3(rgb_to_xyz_mat3(dst)), rgb_to_xyz_mat3(src));
}

struct SrgbGamutLuts {
  std::array<float, 256> to_linear{};
  std::array<std::uint8_t, 4096> to_srgb{};

  SrgbGamutLuts() noexcept {
    for (std::size_t i = 0; i < 256; ++i) {
      to_linear[i] = static_cast<float>(srgb_to_linear(static_cast<double>(i) / 255.0));
    }
    for (std::size_t i = 0; i < 4096; ++i) {
      to_srgb[i] = to_byte(linear_to_srgb(static_cast<double>(i) / 4095.0));
    }
  }
};

const SrgbGamutLuts& srgb_gamut_luts() noexcept {
  static const SrgbGamutLuts kLuts;
  return kLuts;
}

// 在 8-bit RGBA/BGRA 缓冲区上原地执行线性光 3×3 色域转换（EOTF LUT → 3×3 → OETF LUT）。
void apply_gamut_3x3_inplace(std::uint8_t* pixels, std::size_t pixel_count, bool is_bgra,
                             const Mat3& mat) noexcept {
  const SrgbGamutLuts& luts = srgb_gamut_luts();
  const auto m00 = static_cast<float>(mat.m[0][0]);
  const auto m01 = static_cast<float>(mat.m[0][1]);
  const auto m02 = static_cast<float>(mat.m[0][2]);
  const auto m10 = static_cast<float>(mat.m[1][0]);
  const auto m11 = static_cast<float>(mat.m[1][1]);
  const auto m12 = static_cast<float>(mat.m[1][2]);
  const auto m20 = static_cast<float>(mat.m[2][0]);
  const auto m21 = static_cast<float>(mat.m[2][1]);
  const auto m22 = static_cast<float>(mat.m[2][2]);

  const std::size_t r_idx = is_bgra ? 2 : 0;
  const std::size_t b_idx = is_bgra ? 0 : 2;
  for (std::size_t i = 0; i < pixel_count; ++i) {
    std::uint8_t* p = pixels + i * 4;
    const float r = luts.to_linear[p[r_idx]];
    const float g = luts.to_linear[p[1]];
    const float b = luts.to_linear[p[b_idx]];

    const float nr = std::clamp(m00 * r + m01 * g + m02 * b, 0.0F, 1.0F);
    const float ng = std::clamp(m10 * r + m11 * g + m12 * b, 0.0F, 1.0F);
    const float nb = std::clamp(m20 * r + m21 * g + m22 * b, 0.0F, 1.0F);

    p[r_idx] = luts.to_srgb[static_cast<std::size_t>(nr * 4095.0F + 0.5F)];
    p[1] = luts.to_srgb[static_cast<std::size_t>(ng * 4095.0F + 0.5F)];
    p[b_idx] = luts.to_srgb[static_cast<std::size_t>(nb * 4095.0F + 0.5F)];
  }
}

bool config_supported(const ColorConvertConfig& config) noexcept {
  return config.input.width > 0 && config.input.height > 0 &&
         config.input.width == config.output.width &&
         config.input.height == config.output.height && is_rgb_layout(config.output.layout) &&
         is_8bit_layout(config.input.color) && is_8bit_layout(config.output.color) &&
         transfer_supported(config.input.color.transfer) &&
         transfer_supported(config.output.color.transfer);
}

bool can_use_integer_fast_path(const ColorConvertConfig& config) noexcept {
  if (config.input.layout != PixelLayout::yuv420p && config.input.layout != PixelLayout::nv12) {
    return false;
  }
  if (!is_rgb_layout(config.output.layout)) {
    return false;
  }
  // 整数快路径直接产出显示域（非线性 SDR/sRGB）像素；输出为 linear 时需要 EOTF，走精确路径。
  if (config.output.color.transfer == hal::TransferFunction::linear ||
      config.input.color.transfer == hal::TransferFunction::linear) {
    return false;
  }
  return transfer_supported(config.input.color.transfer) &&
         transfer_supported(config.output.color.transfer);
}

void read_chroma(const std::uint8_t* data, const VideoFrameFormat& format, std::size_t x,
                 std::size_t y, double& u, double& v) noexcept {
  const std::size_t u_offset = plane_offset(format, 1);
  switch (format.layout) {
    case PixelLayout::yuv420p: {
      const std::size_t row = plane_row_bytes(format, 1);
      const std::size_t index = u_offset + (y / 2) * row + (x / 2);
      u = static_cast<double>(data[index]);
      v = static_cast<double>(data[index + plane_size(format, 1)]);
      return;
    }
    case PixelLayout::yuv422p: {
      const std::size_t row = plane_row_bytes(format, 1);
      const std::size_t index = u_offset + y * row + (x / 2);
      u = static_cast<double>(data[index]);
      v = static_cast<double>(data[index + plane_size(format, 1)]);
      return;
    }
    case PixelLayout::yuv444p: {
      const std::size_t row = plane_row_bytes(format, 1);
      const std::size_t index = u_offset + y * row + x;
      u = static_cast<double>(data[index]);
      v = static_cast<double>(data[index + plane_size(format, 1)]);
      return;
    }
    case PixelLayout::nv12: {
      const std::size_t row = plane_row_bytes(format, 1);
      const std::size_t index = u_offset + (y / 2) * row + (x / 2) * 2;
      u = static_cast<double>(data[index]);
      v = static_cast<double>(data[index + 1]);
      return;
    }
    case PixelLayout::rgba8:
    case PixelLayout::bgra8:
    default:
      u = kLimitedChromaOffset;
      v = kLimitedChromaOffset;
      return;
  }
}

void convert_precise(const std::uint8_t* source, std::uint8_t* destination,
                     const VideoFrameFormat& input_format, const VideoFrameFormat& output_format,
                     double matrix_rv, double matrix_gu, double matrix_gv, double matrix_bu,
                     bool full_range, hal::TransferFunction input_transfer,
                     hal::TransferFunction output_transfer, bool apply_gamut,
                     const Mat3& gamut) noexcept {
  const std::size_t width = input_format.width;
  const std::size_t height = input_format.height;
  const bool rgb_input = is_rgb_layout(input_format.layout);
  const bool input_is_bgra = input_format.layout == PixelLayout::bgra8;
  const bool output_is_bgra = output_format.layout == PixelLayout::bgra8;

  for (std::size_t y = 0; y < height; ++y) {
    for (std::size_t x = 0; x < width; ++x) {
      double red = 0.0;
      double green = 0.0;
      double blue = 0.0;
      double alpha = 1.0;

      if (rgb_input) {
        const std::size_t index = (y * width + x) * 4;
        red = static_cast<double>(source[index + (input_is_bgra ? 2 : 0)]) / kFullScale;
        green = static_cast<double>(source[index + 1]) / kFullScale;
        blue = static_cast<double>(source[index + (input_is_bgra ? 0 : 2)]) / kFullScale;
        alpha = static_cast<double>(source[index + 3]) / kFullScale;
        if (apply_gamut) {
          red = convert_transfer(red, input_transfer, hal::TransferFunction::linear);
          green = convert_transfer(green, input_transfer, hal::TransferFunction::linear);
          blue = convert_transfer(blue, input_transfer, hal::TransferFunction::linear);
          const double nr = clamp01(gamut.m[0][0] * red + gamut.m[0][1] * green + gamut.m[0][2] * blue);
          const double ng = clamp01(gamut.m[1][0] * red + gamut.m[1][1] * green + gamut.m[1][2] * blue);
          const double nb = clamp01(gamut.m[2][0] * red + gamut.m[2][1] * green + gamut.m[2][2] * blue);
          red = convert_transfer(nr, hal::TransferFunction::linear, output_transfer);
          green = convert_transfer(ng, hal::TransferFunction::linear, output_transfer);
          blue = convert_transfer(nb, hal::TransferFunction::linear, output_transfer);
        } else {
          red = convert_transfer(red, input_transfer, output_transfer);
          green = convert_transfer(green, input_transfer, output_transfer);
          blue = convert_transfer(blue, input_transfer, output_transfer);
        }
      } else {
        double luma = static_cast<double>(source[y * width + x]);
        double chroma_u = 0.0;
        double chroma_v = 0.0;
        read_chroma(source, input_format, x, y, chroma_u, chroma_v);

        if (full_range) {
          luma /= kFullScale;
          chroma_u = (chroma_u - kLimitedChromaOffset) / kFullScale;
          chroma_v = (chroma_v - kLimitedChromaOffset) / kFullScale;
        } else {
          luma = (luma - kLimitedYOffset) / kLimitedYScale;
          chroma_u = (chroma_u - kLimitedChromaOffset) / kLimitedChromaScale;
          chroma_v = (chroma_v - kLimitedChromaOffset) / kLimitedChromaScale;
        }

        red = clamp01(luma + matrix_rv * chroma_v);
        green = clamp01(luma + matrix_gu * chroma_u + matrix_gv * chroma_v);
        blue = clamp01(luma + matrix_bu * chroma_u);

        if (apply_gamut) {
          const double lr = srgb_to_linear(red);
          const double lg = srgb_to_linear(green);
          const double lb = srgb_to_linear(blue);
          const double nr = clamp01(gamut.m[0][0] * lr + gamut.m[0][1] * lg + gamut.m[0][2] * lb);
          const double ng = clamp01(gamut.m[1][0] * lr + gamut.m[1][1] * lg + gamut.m[1][2] * lb);
          const double nb = clamp01(gamut.m[2][0] * lr + gamut.m[2][1] * lg + gamut.m[2][2] * lb);
          red = convert_transfer(nr, hal::TransferFunction::linear, output_transfer);
          green = convert_transfer(ng, hal::TransferFunction::linear, output_transfer);
          blue = convert_transfer(nb, hal::TransferFunction::linear, output_transfer);
        } else {
          red = convert_transfer(red, hal::TransferFunction::srgb, output_transfer);
          green = convert_transfer(green, hal::TransferFunction::srgb, output_transfer);
          blue = convert_transfer(blue, hal::TransferFunction::srgb, output_transfer);
        }
      }

      const std::size_t out_index = (y * width + x) * 4;
      const std::uint8_t r_byte = to_byte(red);
      const std::uint8_t g_byte = to_byte(green);
      const std::uint8_t b_byte = to_byte(blue);
      destination[out_index + 0] = output_is_bgra ? b_byte : r_byte;
      destination[out_index + 1] = g_byte;
      destination[out_index + 2] = output_is_bgra ? r_byte : b_byte;
      destination[out_index + 3] = to_byte(alpha);
    }
  }
}

}  // namespace

ColorConvertStage::ColorConvertStage(std::string_view name, core::Executor& executor,
                                     ColorConvertConfig config)
    : core::VideoStage(name, executor),
      config_(config),
      output_pool_(core::byte_buffer_traits(frame_byte_size(config.output))) {}

core::Task<VideoResult> ColorConvertStage::on_execute(const core::VideoToken& token) {
  if (inputs().size() != 1) {
    co_return VideoResult::failed(StageError::invalid_flow);
  }
  if (token.cancelled()) {
    co_return VideoResult::cancelled();
  }

  VideoResult upstream = co_await execute_input(0, token);
  if (upstream.status != core::StageStatus::ok) {
    co_return upstream;
  }
  if (!upstream.frame.valid()) {
    co_return VideoResult::missing();
  }
  if (token.cancelled()) {
    co_return VideoResult::cancelled();
  }
  if (token.expired_for_playback()) {
    co_return VideoResult::skipped();
  }
  if (!config_supported(config_) || upstream.frame.payload() == nullptr) {
    co_return VideoResult::failed(StageError::execution_failed);
  }

  core::BufferHandle handle = output_pool_.acquire();
  if (!handle.valid()) {
    co_return VideoResult::failed(StageError::execution_failed);
  }

  const auto* source = static_cast<const std::uint8_t*>(upstream.frame.payload());
  auto* destination = static_cast<std::uint8_t*>(handle.data());
  if (destination == nullptr) {
    co_return VideoResult::failed(StageError::execution_failed);
  }

  const bool apply_gamut =
      needs_gamut_conversion(config_.input.color.primaries, config_.output.color.primaries);
  const Mat3 gamut = apply_gamut ? gamut_conversion_matrix(config_.input.color.primaries,
                                                           config_.output.color.primaries)
                                 : Mat3{};

  // 快路径：委托给按架构隔离的像素内核（ARM64 NEON / x86_64 AVX2 / Scalar）。
  if (can_use_integer_fast_path(config_)) {
    const bool full_range = config_.input.color.range == hal::ColorRange::full;
    const bool nv12 = config_.input.layout == PixelLayout::nv12;
    simd::YuvToRgbParams params;
    params.y_plane = source;
    params.y_stride = plane_row_bytes(config_.input, 0);
    params.u_plane = source + plane_offset(config_.input, 1);
    params.u_stride = plane_row_bytes(config_.input, 1);
    params.v_plane = nv12 ? nullptr : (source + plane_offset(config_.input, 2));
    params.v_stride = nv12 ? 0 : plane_row_bytes(config_.input, 2);
    params.dst = destination;
    params.dst_stride = static_cast<std::size_t>(config_.input.width) * 4;
    params.width = config_.input.width;
    params.height = config_.input.height;
    params.matrix = int_matrix_for(config_.input.color.matrix, full_range);
    params.nv12 = nv12;
    params.dst_bgra = config_.output.layout == PixelLayout::bgra8;
    simd::yuv420_to_rgb32(params);
    if (apply_gamut) {
      apply_gamut_3x3_inplace(
          destination,
          static_cast<std::size_t>(config_.input.width) *
              static_cast<std::size_t>(config_.input.height),
          params.dst_bgra, gamut);
    }
    co_return VideoResult::success(core::FrameRef(std::move(handle)));
  }

  // 精确 double 兜底（422/444、linear EOTF 或 RGB 传递函数转换）。
  const bool full_range = config_.input.color.range == hal::ColorRange::full;
  const RgbMatrix matrix = matrix_for(config_.input.color.matrix);
  const hal::TransferFunction input_transfer =
      is_rgb_layout(config_.input.layout)
          ? config_.input.color.transfer
          : (config_.input.color.transfer == hal::TransferFunction::unspecified
                 ? hal::TransferFunction::srgb
                 : config_.input.color.transfer);
  const hal::TransferFunction output_transfer =
      config_.output.color.transfer == hal::TransferFunction::unspecified
          ? hal::TransferFunction::srgb
          : config_.output.color.transfer;

  convert_precise(source, destination, config_.input, config_.output, matrix.rv, matrix.gu,
                  matrix.gv, matrix.bu, full_range, input_transfer, output_transfer, apply_gamut,
                  gamut);

  co_return VideoResult::success(core::FrameRef(std::move(handle)));
}

}  // namespace mediaflow::pipeline
