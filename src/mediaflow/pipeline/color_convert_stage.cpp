#include "mediaflow/pipeline/color_convert_stage.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace mediaflow::pipeline {

namespace {

using core::StageError;
using core::StageResult;

constexpr double kLimitedYOffset = 16.0;
constexpr double kLimitedYScale = 219.0;
constexpr double kLimitedChromaOffset = 128.0;
constexpr double kLimitedChromaScale = 224.0;
constexpr double kFullScale = 255.0;

struct RgbMatrix {
  double rv = 0.0;  // R = Y + rv * V
  double gu = 0.0;  // G = Y + gu * U + gv * V
  double gv = 0.0;
  double bu = 0.0;  // B = Y + bu * U
};

// identity / unspecified 按 BT.709 处理：YUV 输入必须给出一个可用的默认矩阵。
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

// 输入样本（显示参考域）→ 输出传递函数域。
double convert_transfer(double value, hal::TransferFunction from,
                        hal::TransferFunction to) noexcept {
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
         config.input.height == config.output.height &&
         is_rgb_layout(config.output.layout) &&
         is_8bit_layout(config.input.color) && is_8bit_layout(config.output.color) &&
         transfer_supported(config.input.color.transfer) &&
         transfer_supported(config.output.color.transfer);
}

// 色度采样：420/422 取覆盖当前像素的采样点，444 逐像素，nv12 为交错 UV。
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
    default:
      u = kLimitedChromaOffset;
      v = kLimitedChromaOffset;
      return;
  }
}

}  // namespace

ColorConvertStage::ColorConvertStage(std::string_view name, core::Executor& executor,
                                     ColorConvertConfig config)
    : Stage(name, executor),
      config_(config),
      output_pool_(core::byte_buffer_traits(frame_byte_size(config.output))) {}

core::Task<StageResult> ColorConvertStage::on_execute(const core::Token& token) {
  if (inputs().size() != 1) {
    co_return StageResult::failed(StageError::invalid_flow);
  }
  if (token.cancelled()) {
    co_return StageResult::cancelled();
  }

  StageResult upstream = co_await execute_input(0, token);
  if (upstream.status != core::StageStatus::ok) {
    co_return upstream;
  }
  if (!upstream.frame.valid()) {
    co_return StageResult::missing();
  }
  if (token.cancelled()) {
    co_return StageResult::cancelled();
  }
  if (!config_supported(config_) || upstream.frame.payload() == nullptr) {
    co_return StageResult::failed(StageError::execution_failed);
  }

  core::BufferHandle handle = output_pool_.acquire();
  if (!handle.valid()) {
    co_return StageResult::failed(StageError::execution_failed);
  }

  const auto* source = static_cast<const std::uint8_t*>(upstream.frame.payload());
  auto* destination = static_cast<std::uint8_t*>(handle.data());
  if (destination == nullptr) {
    co_return StageResult::failed(StageError::execution_failed);
  }

  const std::size_t width = config_.input.width;
  const std::size_t height = config_.input.height;
  const bool full_range = config_.input.color.range == hal::ColorRange::full;
  const bool rgb_input = is_rgb_layout(config_.input.layout);
  const RgbMatrix matrix = matrix_for(config_.input.color.matrix);
  const hal::TransferFunction input_transfer =
      rgb_input ? config_.input.color.transfer
                : (config_.input.color.transfer == hal::TransferFunction::unspecified
                       ? hal::TransferFunction::srgb
                       : config_.input.color.transfer);
  const hal::TransferFunction output_transfer =
      config_.output.color.transfer == hal::TransferFunction::unspecified
          ? hal::TransferFunction::srgb
          : config_.output.color.transfer;

  for (std::size_t y = 0; y < height; ++y) {
    for (std::size_t x = 0; x < width; ++x) {
      double red = 0.0;
      double green = 0.0;
      double blue = 0.0;
      double alpha = 1.0;

      if (rgb_input) {
        const std::size_t index = (y * width + x) * 4;
        red = static_cast<double>(source[index + 0]) / kFullScale;
        green = static_cast<double>(source[index + 1]) / kFullScale;
        blue = static_cast<double>(source[index + 2]) / kFullScale;
        alpha = static_cast<double>(source[index + 3]) / kFullScale;
        red = convert_transfer(red, input_transfer, output_transfer);
        green = convert_transfer(green, input_transfer, output_transfer);
        blue = convert_transfer(blue, input_transfer, output_transfer);
      } else {
        double luma = static_cast<double>(source[y * width + x]);
        double chroma_u = 0.0;
        double chroma_v = 0.0;
        read_chroma(source, config_.input, x, y, chroma_u, chroma_v);

        if (full_range) {
          luma /= kFullScale;
          chroma_u = (chroma_u - kLimitedChromaOffset) / kFullScale;
          chroma_v = (chroma_v - kLimitedChromaOffset) / kFullScale;
        } else {
          luma = (luma - kLimitedYOffset) / kLimitedYScale;
          chroma_u = (chroma_u - kLimitedChromaOffset) / kLimitedChromaScale;
          chroma_v = (chroma_v - kLimitedChromaOffset) / kLimitedChromaScale;
        }

        red = luma + matrix.rv * chroma_v;
        green = luma + matrix.gu * chroma_u + matrix.gv * chroma_v;
        blue = luma + matrix.bu * chroma_u;

        red = convert_transfer(clamp01(red), hal::TransferFunction::srgb, output_transfer);
        green = convert_transfer(clamp01(green), hal::TransferFunction::srgb, output_transfer);
        blue = convert_transfer(clamp01(blue), hal::TransferFunction::srgb, output_transfer);
      }

      const std::size_t out_index = (y * width + x) * 4;
      destination[out_index + 0] = to_byte(red);
      destination[out_index + 1] = to_byte(green);
      destination[out_index + 2] = to_byte(blue);
      destination[out_index + 3] = to_byte(alpha);
    }
  }

  co_return StageResult::success(core::FrameRef(std::move(handle)));
}

}  // namespace mediaflow::pipeline
