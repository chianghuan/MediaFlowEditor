#include "mediaflow/hal/renderer.hpp"

#include <array>
#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

#include "mediaflow/core/error.hpp"
#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/runtime/buffer_pool.hpp"

namespace mediaflow::hal {

namespace {

// mock 纹理池的 traits：真实载荷就是 GpuTexture 元数据结构体（D17）。
// payload_size 置 0：几何与格式从结构体读取，不按字节长度计算。
core::BufferTraits texture_traits(const TextureDescriptor& descriptor) {
  core::BufferTraits traits;
  traits.create = [descriptor]() -> void* {
    auto* texture = new GpuTexture{};
    texture->width = descriptor.width;
    texture->height = descriptor.height;
    texture->format = descriptor.format;
    texture->kind = descriptor.kind;
    return texture;
  };
  traits.destroy = [](void* payload) { delete static_cast<GpuTexture*>(payload); };
  traits.payload_size = 0;
  return traits;
}

constexpr std::uint32_t kMockMaxTextureSize = 4096;
constexpr std::uint32_t kMockMaxLayers = 8;

// mock 可产出的输出格式：含 10bit RGB，用于验证 HDR 合成路径的格式通道。
// rgba16f / p010 / p210 / p410 是已知格式但 mock 不提供，configure 会显式拒绝。
constexpr std::array<PixelFormat, 4> kMockOutputFormats{
    PixelFormat::rgba8,
    PixelFormat::bgra8,
    PixelFormat::nv12,
    PixelFormat::rgb10a2,
};

// mock 支持的传递函数：SDR + 两种 HDR 传递函数。
constexpr std::array<TransferFunction, 3> kMockTransferFunctions{
    TransferFunction::sdr,
    TransferFunction::pq,
    TransferFunction::hlg,
};

template <typename T, std::size_t N>
bool contains(const std::array<T, N>& values, T value) noexcept {
  for (const T& candidate : values) {
    if (candidate == value) return true;
  }
  return false;
}

// mock GPU 上下文：内联执行器模拟渲染执行器，纹理池按池键隔离。
// 单线程访问（由渲染节点保证），因此不加锁。
class MockGpuContext final : public IGpuContext {
 public:
  core::SerialExecutor& executor() noexcept override { return strand_; }

  core::FrameBufferPool& texture_pool(const TextureDescriptor& descriptor) override {
    for (Entry& entry : pools_) {
      if (entry.descriptor == descriptor) return *entry.pool;
    }
    pools_.push_back(Entry{descriptor,
                           std::make_unique<core::FrameBufferPool>(texture_traits(descriptor))});
    return *pools_.back().pool;
  }

  core::Expected<ImportedTexture> import_texture(const ExternalTexture& external) override {
    if (external.native_handle == nullptr) {
      return core::ErrorCode::invalid_argument;
    }
    if (external.width == 0 || external.height == 0) {
      return core::ErrorCode::invalid_argument;
    }
    // mock 不支持把 CPU 缓冲导入为 GPU 纹理：调用方应显式降级为上传路径。
    if (external.kind == TextureKind::cpu_buffer) {
      return core::ErrorCode::unsupported_format;
    }

    const TextureDescriptor descriptor{external.kind, external.format, external.width,
                                       external.height};
    core::BufferHandle handle = texture_pool(descriptor).acquire();
    if (!handle.valid()) {
      return core::ErrorCode::render_failed;
    }
    if (auto* texture = handle.as<GpuTexture>(); texture != nullptr) {
      texture->native_texture = external.native_handle;
      texture->completion_fence = 0;  // mock：立即完成
      // 导入保持源表面的色彩描述，下游据此判定是否走 HDR 转换。
      texture->color = external.color;
    }

    ImportedTexture imported;
    imported.frame = core::FrameRef(std::move(handle));
    imported.completion_fence = 0;
    return imported;
  }

 private:
  struct Entry {
    TextureDescriptor descriptor;
    std::unique_ptr<core::FrameBufferPool> pool;
  };

  // 声明顺序保证 strand_ 依赖的 base_ 先构造、后销毁。
  core::InlineExecutor base_;
  core::SerialExecutor strand_{base_};
  std::vector<Entry> pools_;
};

}  // namespace

// mock 渲染器：不执行真实合成，只产出元信息正确的占位纹理与「立即完成」fence。
class MockRenderer final : public IRenderer {
 public:
  explicit MockRenderer(std::chrono::nanoseconds fixed_latency = std::chrono::milliseconds(2))
      : fixed_latency_(fixed_latency) {}

  // ─── IRenderer ───

  RendererCapabilities query_capabilities() const noexcept override {
    return RendererCapabilities{
        .max_texture_width = kMockMaxTextureSize,
        .max_texture_height = kMockMaxTextureSize,
        .max_layer_count = kMockMaxLayers,
        .supported_output_formats =
            std::span<const PixelFormat>(kMockOutputFormats.data(), kMockOutputFormats.size()),
        .supported_transfer_functions = std::span<const TransferFunction>(
            kMockTransferFunctions.data(), kMockTransferFunctions.size()),
    };
  }

  core::Status configure(const RendererConfig& config) override {
    if (config.output.width == 0 || config.output.height == 0 ||
        config.output.format == PixelFormat::unknown) {
      return core::ErrorCode::invalid_argument;
    }
    // 已知但 mock 不产出的输出格式：显式报错，调用方据能力查询降级。
    if (!contains(kMockOutputFormats, config.output.format)) {
      return core::ErrorCode::unsupported_format;
    }
    // unspecified 交给后端决定；显式指定的传递函数必须在能力范围内。
    if (config.output_color.transfer != TransferFunction::unspecified &&
        !contains(kMockTransferFunctions, config.output_color.transfer)) {
      return core::ErrorCode::unsupported_format;
    }
    config_ = config;
    configured_ = true;
    return {};
  }

  core::Task<core::Expected<RenderResult>> render(const RenderRequest& request,
                                                  const core::Token& /*token*/) override {
    if (!configured_) {
      co_return core::Expected<RenderResult>(core::ErrorCode::not_ready);
    }
    if (request.layers.size() > kMockMaxLayers) {
      co_return core::Expected<RenderResult>(core::ErrorCode::invalid_argument);
    }

    // 输出纹理从按池键建立的池中取；不同 (kind,size,format) 永远不会混池。
    core::BufferHandle handle = context_.texture_pool(config_.output).acquire();
    if (!handle.valid()) {
      co_return core::Expected<RenderResult>(core::ErrorCode::render_failed);
    }
    // 色彩不属于池键，取到纹理后按本次配置回填，确保每个输出表面自带色彩描述。
    if (auto* texture = handle.as<GpuTexture>(); texture != nullptr) {
      texture->color = config_.output_color;
    }

    RenderResult result;
    result.frame = core::FrameRef(std::move(handle));
    result.completion_fence = 0;  // mock：立即完成
    result.render_latency = fixed_latency_;
    co_return result;
  }

  std::chrono::nanoseconds latency() const noexcept override { return fixed_latency_; }

  IGpuContext& context() noexcept override { return context_; }

 private:
  std::chrono::nanoseconds fixed_latency_;
  bool configured_ = false;
  RendererConfig config_;
  MockGpuContext context_;
};

// 工厂函数：给测试与平台后端链接点。
std::unique_ptr<IRenderer> mediaflow_hal_create_mock_renderer(
    std::chrono::nanoseconds fixed_latency) {
  return std::make_unique<MockRenderer>(fixed_latency);
}

}  // namespace mediaflow::hal
