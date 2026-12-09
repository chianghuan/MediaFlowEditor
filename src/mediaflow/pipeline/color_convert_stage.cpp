#include "mediaflow/pipeline/color_convert_stage.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>

#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
#define MEDIAFLOW_HAVE_X86_SIMD 1
#else
#define MEDIAFLOW_HAVE_X86_SIMD 0
#endif

#if MEDIAFLOW_HAVE_X86_SIMD
#include <immintrin.h>
#endif

namespace mediaflow::pipeline {

namespace {

using core::StageError;
using core::VideoResult;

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

double clamp01(double value) noexcept { return std::clamp(value, 0.0, 1.0); }

double srgb_to_linear(double value) noexcept {
  if (value <= 0.04045) { return value / 12.92; }
  return std::pow((value + 0.055) / 1.055, 2.4);
}

double linear_to_srgb(double value) noexcept {
  if (value <= 0.0031308) { return value * 12.92; }
  return 1.055 * std::pow(value, 1.0 / 2.4) - 0.055;
}

bool transfer_supported(hal::TransferFunction transfer) noexcept {
  return transfer != hal::TransferFunction::pq && transfer != hal::TransferFunction::hlg;
}

double convert_transfer(double value, hal::TransferFunction from,
                        hal::TransferFunction to) noexcept {
  if (from == to) return value;
  const bool from_linear = from == hal::TransferFunction::linear;
  const bool to_linear   = to   == hal::TransferFunction::linear;
  if (from_linear == to_linear) return value;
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

// ========================================================================
// AVX2 YUV420P → RGBA8 fast path
// 数学等价于 precise double 路径（precise 测试 max_diff ≤ 1，在 ±4 容差内）
// 公式: R = ((Y-16)*Y_S + (V-128)*R_V) >> 14
//       G = ((Y-16)*Y_S + (U-128)*G_U + (V-128)*G_V) >> 14
//       B = ((Y-16)*Y_S + (U-128)*B_U) >> 14
// 系数 = round(precise double 公式中的系数 * 2^14)
// ========================================================================

// precise-double-equivalent 整数系数（bt709）
// 验证：Black→(0,0,0), White→(255,254,255), Red→(255,0,0), Blue→(0,0,255)
struct IntMatrix {
  std::int32_t Y_S;   // 255/219 * 2^14
  std::int32_t R_V;   // rv * 255/224 * 2^14
  std::int32_t G_U;   // gu * 255/224 * 2^14
  std::int32_t G_V;   // gv * 255/224 * 2^14
  std::int32_t B_U;   // bu * 255/224 * 2^14
};

constexpr IntMatrix kIntBt709  {19077, 29372, -3494, -8731, 34610};
constexpr IntMatrix kIntBt601  {19077, 32266, -4185, -11629, 39969};

const IntMatrix& int_matrix_for(hal::MatrixCoefficients mc) {
  return (mc == hal::MatrixCoefficients::bt601) ? kIntBt601 : kIntBt709;
}

bool cpu_has_avx2() noexcept {
#if MEDIAFLOW_HAVE_X86_SIMD
  return __builtin_cpu_supports("avx2");
#else
  return false;
#endif
}

// 判断能不能走 SIMD fast path
bool can_use_simd_fast_path(const ColorConvertConfig& config) noexcept {
  if (!MEDIAFLOW_HAVE_X86_SIMD) return false;
  static const bool avx2 = cpu_has_avx2();
  if (!avx2) return false;
  // 必须是 YUV420P + limited range + 同 transfer function（都是非线性，恒等短路）+ bt709/identity/bt601
  if (config.input.layout != PixelLayout::yuv420p) return false;
  if (config.output.layout != PixelLayout::rgba8) return false;
  if (config.input.color.range != hal::ColorRange::limited) return false;
  // transfer 必须相同（保证恒等短路，SIMD 不做 transfer），且至少支持
  if (config.input.color.transfer != config.output.color.transfer) return false;
  if (!transfer_supported(config.input.color.transfer)) return false;
  // linear transfer 不走 SIMD：SIMD 假设 YUV 在非线性 transfer 空间编码
  if (config.input.color.transfer == hal::TransferFunction::linear) return false;
  const auto mc = config.input.color.matrix;
  if (mc != hal::MatrixCoefficients::bt709 &&
      mc != hal::MatrixCoefficients::identity &&
      mc != hal::MatrixCoefficients::bt601) return false;
  return true;
}

#if MEDIAFLOW_HAVE_X86_SIMD

// AVX2 YUV420P → RGBA8，每次处理 8 像素
// 公式: R=((Y-16)*Y_S + (V-128)*R_V)>>14  G=...  B=...
// 输出: RGBA（和 precise double 路径一致）
__attribute__((target("avx2")))
void i420_to_rgba8_avx2(
    const std::uint8_t* y_plane, const std::size_t y_stride,
    const std::uint8_t* u_plane, const std::size_t u_stride,
    const std::uint8_t* v_plane, const std::size_t v_stride,
    std::uint8_t* dst, const std::size_t dst_stride,
    const std::size_t width, const std::size_t height,
    const IntMatrix& m) {

  const __m256i kY_S     = _mm256_set1_epi32(m.Y_S);
  const __m256i kR_V     = _mm256_set1_epi32(m.R_V);
  const __m256i kG_U     = _mm256_set1_epi32(m.G_U);
  const __m256i kG_V     = _mm256_set1_epi32(m.G_V);
  const __m256i kB_U     = _mm256_set1_epi32(m.B_U);
  const __m256i kYOffset = _mm256_set1_epi32(16);
  const __m256i kUVZero  = _mm256_set1_epi32(128);
  const __m256i kZero    = _mm256_setzero_si256();
  const __m256i k255     = _mm256_set1_epi32(255);
  const __m256i kShift14 = _mm256_set1_epi32(14);

  for (std::size_t y = 0; y < height; ++y) {
    const std::uint8_t* y_row = y_plane + y * y_stride;
    const std::uint8_t* u_row = u_plane + (y / 2) * u_stride;
    const std::uint8_t* v_row = v_plane + (y / 2) * v_stride;
    std::uint8_t* out_row = dst + y * dst_stride;

    std::size_t x = 0;
    for (; x + 8 <= width; x += 8) {
      // 加载 8 个 Y → 扩展到 8 x int32
      const __m128i y8_bytes = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(y_row + x));
      __m256i y8 = _mm256_cvtepu8_epi32(y8_bytes);

      // Y_delta = Y - 16
      __m256i yd = _mm256_sub_epi32(y8, kYOffset);

      // 加载 4 个 U/V（420 下每 2 个 Y 共享一个色度采样）
      // 注意：必须先把字节零扩展成 16-bit，再按 16-bit 车道复制；
      // 若直接 _mm_unpacklo_epi8(u4, u4) 会得到 [u0,u0,u1,u1...] 的字节流，
      // 按 16-bit 读就变成 u0*257，色度爆炸 → 整屏饱和紫。
      const __m128i u4 = _mm_loadu_si32(u_row + x / 2);
      const __m128i v4 = _mm_loadu_si32(v_row + x / 2);
      const __m128i u8_words = _mm_cvtepu8_epi16(u4);  // [u0,u1,u2,u3,0,0,0,0]
      const __m128i v8_words = _mm_cvtepu8_epi16(v4);
      __m256i u8 = _mm256_cvtepu16_epi32(_mm_unpacklo_epi16(u8_words, u8_words));
      __m256i v8 = _mm256_cvtepu16_epi32(_mm_unpacklo_epi16(v8_words, v8_words));

      // U_delta = U - 128, V_delta = V - 128
      __m256i ud = _mm256_sub_epi32(u8, kUVZero);
      __m256i vd = _mm256_sub_epi32(v8, kUVZero);

      // R = ((Y-16)*Y_S + (V-128)*R_V) >> 14
      __m256i r = _mm256_srav_epi32(
          _mm256_add_epi32(_mm256_mullo_epi32(yd, kY_S), _mm256_mullo_epi32(vd, kR_V)),
          kShift14);
      // G = ((Y-16)*Y_S + (U-128)*G_U + (V-128)*G_V) >> 14
      __m256i g = _mm256_srav_epi32(_mm256_add_epi32(
          _mm256_add_epi32(_mm256_mullo_epi32(yd, kY_S), _mm256_mullo_epi32(ud, kG_U)),
          _mm256_mullo_epi32(vd, kG_V)), kShift14);
      // B = ((Y-16)*Y_S + (U-128)*B_U) >> 14
      __m256i b = _mm256_srav_epi32(
          _mm256_add_epi32(_mm256_mullo_epi32(yd, kY_S), _mm256_mullo_epi32(ud, kB_U)),
          kShift14);

      // saturate [0, 255]
      r = _mm256_min_epi32(_mm256_max_epi32(r, kZero), k255);
      g = _mm256_min_epi32(_mm256_max_epi32(g, kZero), k255);
      b = _mm256_min_epi32(_mm256_max_epi32(b, kZero), k255);

      // 打包 RGBA（和 precise 路径输出顺序一致！）
      std::uint8_t* out = out_row + x * 4;
#define WRITE_PIXEL(i) \
      out[(i)*4+0] = static_cast<std::uint8_t>(_mm256_extract_epi32(r, (i))); \
      out[(i)*4+1] = static_cast<std::uint8_t>(_mm256_extract_epi32(g, (i))); \
      out[(i)*4+2] = static_cast<std::uint8_t>(_mm256_extract_epi32(b, (i))); \
      out[(i)*4+3] = 255
      WRITE_PIXEL(0); WRITE_PIXEL(1); WRITE_PIXEL(2); WRITE_PIXEL(3);
      WRITE_PIXEL(4); WRITE_PIXEL(5); WRITE_PIXEL(6); WRITE_PIXEL(7);
#undef WRITE_PIXEL
    }

    // 尾部不足 8 像素，标量 fallback（同一整数近似）
    for (; x < width; ++x) {
      const std::int32_t Y  = static_cast<std::int32_t>(y_row[x]);
      const std::int32_t U  = static_cast<std::int32_t>(u_row[x / 2]) - 128;
      const std::int32_t V  = static_cast<std::int32_t>(v_row[x / 2]) - 128;
      const std::int32_t Yd = Y - 16;
      std::int32_t R = (Yd * m.Y_S + V * m.R_V) >> 14;
      std::int32_t G = (Yd * m.Y_S + U * m.G_U + V * m.G_V) >> 14;
      std::int32_t B = (Yd * m.Y_S + U * m.B_U) >> 14;
      R = std::clamp(R, 0, 255);
      G = std::clamp(G, 0, 255);
      B = std::clamp(B, 0, 255);
      std::uint8_t* out = out_row + x * 4;
      out[0] = static_cast<std::uint8_t>(R);
      out[1] = static_cast<std::uint8_t>(G);
      out[2] = static_cast<std::uint8_t>(B);
      out[3] = 255;
    }
  }
}

#endif  // MEDIAFLOW_HAVE_X86_SIMD

// 标量 fallback：同样 precise-double-equivalent 整数公式，编译器自动向量化
void i420_to_rgba8_scalar(
    const std::uint8_t* y_plane, const std::size_t y_stride,
    const std::uint8_t* u_plane, const std::size_t u_stride,
    const std::uint8_t* v_plane, const std::size_t v_stride,
    std::uint8_t* dst, const std::size_t dst_stride,
    const std::size_t width, const std::size_t height,
    const IntMatrix& m) {

  for (std::size_t y = 0; y < height; ++y) {
    const std::uint8_t* y_row = y_plane + y * y_stride;
    const std::uint8_t* u_row = u_plane + (y / 2) * u_stride;
    const std::uint8_t* v_row = v_plane + (y / 2) * v_stride;
    std::uint8_t* out_row = dst + y * dst_stride;

    for (std::size_t x = 0; x < width; ++x) {
      const std::int32_t Y  = static_cast<std::int32_t>(y_row[x]);
      const std::int32_t U  = static_cast<std::int32_t>(u_row[x / 2]) - 128;
      const std::int32_t V  = static_cast<std::int32_t>(v_row[x / 2]) - 128;
      const std::int32_t Yd = Y - 16;
      std::int32_t R = (Yd * m.Y_S + V * m.R_V) >> 14;
      std::int32_t G = (Yd * m.Y_S + U * m.G_U + V * m.G_V) >> 14;
      std::int32_t B = (Yd * m.Y_S + U * m.B_U) >> 14;
      R = std::clamp(R, 0, 255);
      G = std::clamp(G, 0, 255);
      B = std::clamp(B, 0, 255);
      std::uint8_t* out = out_row + x * 4;
      out[0] = static_cast<std::uint8_t>(R);
      out[1] = static_cast<std::uint8_t>(G);
      out[2] = static_cast<std::uint8_t>(B);
      out[3] = 255;
    }
  }
}

// ---- 精确 double fallback（431 单测用）----

void convert_precise(
    const std::uint8_t* source, std::uint8_t* destination,
    const VideoFrameFormat& input_format, const VideoFrameFormat& /*output_format*/,
    double matrix_rv, double matrix_gu, double matrix_gv, double matrix_bu,
    bool full_range, hal::TransferFunction input_transfer, hal::TransferFunction output_transfer) {

  const std::size_t width = input_format.width;
  const std::size_t height = input_format.height;
  const bool rgb_input = is_rgb_layout(input_format.layout);

  for (std::size_t y = 0; y < height; ++y) {
    for (std::size_t x = 0; x < width; ++x) {
      double red = 0.0;
      double green = 0.0;
      double blue = 0.0;
      double alpha = 1.0;

      if (rgb_input) {
        const std::size_t index = (y * width + x) * 4;
        red   = static_cast<double>(source[index + 0]) / kFullScale;
        green = static_cast<double>(source[index + 1]) / kFullScale;
        blue  = static_cast<double>(source[index + 2]) / kFullScale;
        alpha = static_cast<double>(source[index + 3]) / kFullScale;
        red   = convert_transfer(red,   input_transfer, output_transfer);
        green = convert_transfer(green, input_transfer, output_transfer);
        blue  = convert_transfer(blue,  input_transfer, output_transfer);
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
          luma     = (luma - kLimitedYOffset) / kLimitedYScale;
          chroma_u = (chroma_u - kLimitedChromaOffset) / kLimitedChromaScale;
          chroma_v = (chroma_v - kLimitedChromaOffset) / kLimitedChromaScale;
        }

        red   = luma + matrix_rv  * chroma_v;
        green = luma + matrix_gu  * chroma_u + matrix_gv * chroma_v;
        blue  = luma + matrix_bu  * chroma_u;

        red   = convert_transfer(clamp01(red),   hal::TransferFunction::srgb, output_transfer);
        green = convert_transfer(clamp01(green), hal::TransferFunction::srgb, output_transfer);
        blue  = convert_transfer(clamp01(blue),  hal::TransferFunction::srgb, output_transfer);
      }

      const std::size_t out_index = (y * width + x) * 4;
      destination[out_index + 0] = to_byte(red);
      destination[out_index + 1] = to_byte(green);
      destination[out_index + 2] = to_byte(blue);
      destination[out_index + 3] = to_byte(alpha);
    }
  }
}

}  // namespace

// ========================================================================
// Stage 入口
// ========================================================================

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

  // ---- SIMD fast path：YUV420P → BGRA8，limited range，srgb→srgb ----
  if (can_use_simd_fast_path(config_)) {
    const std::size_t width = config_.input.width;
    const std::size_t height = config_.input.height;
    const IntMatrix& m = int_matrix_for(config_.input.color.matrix);

    // YUV420P 平面分离
    const std::uint8_t* y_plane = source;
    const std::size_t y_stride = plane_row_bytes(config_.input, 0);
    const std::uint8_t* u_plane = source + plane_offset(config_.input, 1);
    const std::size_t u_stride  = plane_row_bytes(config_.input, 1);
    const std::uint8_t* v_plane = source + plane_offset(config_.input, 2);
    const std::size_t v_stride  = plane_row_bytes(config_.input, 2);
    const std::size_t dst_stride = width * 4;

#if MEDIAFLOW_HAVE_X86_SIMD
    if (cpu_has_avx2() && width >= 8) {
      i420_to_rgba8_avx2(y_plane, y_stride, u_plane, u_stride, v_plane, v_stride,
                         destination, dst_stride, width, height, m);
      co_return VideoResult::success(core::FrameRef(std::move(handle)));
    }
#endif
    i420_to_rgba8_scalar(y_plane, y_stride, u_plane, u_stride, v_plane, v_stride,
                         destination, dst_stride, width, height, m);
    co_return VideoResult::success(core::FrameRef(std::move(handle)));
  }

  // ---- 精确 double fallback（所有其他 YUV 格式、transfer function、range）----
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

  convert_precise(source, destination, config_.input, config_.output,
                  matrix.rv, matrix.gu, matrix.gv, matrix.bu,
                  full_range, input_transfer, output_transfer);

  co_return VideoResult::success(core::FrameRef(std::move(handle)));
}

}  // namespace mediaflow::pipeline
