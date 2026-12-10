// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/pipeline/color_convert_stage.hpp"

#include <algorithm>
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
                     hal::TransferFunction output_transfer) noexcept {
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
        red = convert_transfer(red, input_transfer, output_transfer);
        green = convert_transfer(green, input_transfer, output_transfer);
        blue = convert_transfer(blue, input_transfer, output_transfer);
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

        red = luma + matrix_rv * chroma_v;
        green = luma + matrix_gu * chroma_u + matrix_gv * chroma_v;
        blue = luma + matrix_bu * chroma_u;

        red = convert_transfer(clamp01(red), hal::TransferFunction::srgb, output_transfer);
        green = convert_transfer(clamp01(green), hal::TransferFunction::srgb, output_transfer);
        blue = convert_transfer(clamp01(blue), hal::TransferFunction::srgb, output_transfer);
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
                  matrix.gv, matrix.bu, full_range, input_transfer, output_transfer);

  co_return VideoResult::success(core::FrameRef(std::move(handle)));
}

}  // namespace mediaflow::pipeline
