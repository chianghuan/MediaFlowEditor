// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 渲染 / 合成抽象接口（design: 渲染/合成接口与外部纹理互操作 · D14 fence · D17 纹理载荷）。
//
// 约束（全部来自 design）：
// 1. GPU 上下文由接口持有；渲染命令在渲染执行器上提交，接口层强制该执行器亲和。
// 2. 异步产物必须携带 fence 或完成信号（D14），不得只依赖命令入队；fence 与纹理放在
//    同一元数据结构体内一起流转与归还。
// 3. 纹理类载荷必须包装为元数据结构体（native texture + fence + 宽高/格式）：
//    池的 payload_size 置 0，几何信息从结构体读取（D17）。
// 4. 纹理池按 (kind, size, format) 建，禁止混池。
// 5. 外部平台纹理经导入接口进入渲染上下文，导入失败返回错误码，不抛异常；
//    平台不支持的路径由调用方显式降级为 CPU 上传。
// 6. 本层不包含任何平台 SDK 头文件；平台差异经能力查询暴露。

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/core/executor/serial_executor.hpp"
#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/core/runtime/frame_ref.hpp"
#include "mediaflow/core/runtime/video_token.hpp"
#include "mediaflow/hal/media_info.hpp"

namespace mediaflow::hal {

// 像素格式。具体字节布局与色彩空间由色彩转换阶段决定，本层只做标识。
// 位深扩展见 BitDepth：rgb10a2 / rgba16f / p210 / p410 用于 HDR 合成与输出。
enum class PixelFormat : std::uint8_t {
  unknown = 0,
  rgba8,
  bgra8,
  nv12,
  yuv420p,
  p010,
  rgb10a2,  // 10bit RGB，A2 为填充位
  rgba16f,  // 半精度浮点 RGBA（线性工作空间）
  p210,     // 10bit 4:2:2
  p410,     // 10bit 4:4:4
};

// 纹理载荷形态，构成池键的一部分。
enum class TextureKind : std::uint8_t {
  native_texture = 0,  // 平台 GPU 纹理（Metal / Vulkan / GL）
  platform_buffer,     // CVPixelBuffer / AHardwareBuffer 等自带引用计数的平台缓冲
  cpu_buffer,          // 测试与降级路径
};

// 纹理池键：一个池只服务一种 (kind, size, format)，禁止混池（D17）。
struct TextureDescriptor {
  TextureKind kind = TextureKind::native_texture;
  PixelFormat format = PixelFormat::rgba8;
  std::uint32_t width = 0;
  std::uint32_t height = 0;

  friend bool operator==(const TextureDescriptor&, const TextureDescriptor&) noexcept = default;
};

// 纹理类载荷的元数据结构体（D17）。
//
// 该结构体就是纹理池创建的真实载荷，因此 FrameRef::as<GpuTexture>() 可直接读取；
// fence 与纹理在同一结构体内，缓冲复用时一起归还，避免完成信号悬空（D14）。
struct GpuTexture {
  const void* native_texture = nullptr;    // 平台纹理句柄；cpu_buffer 形态下指向字节块
  std::uint64_t completion_fence = 0;      // 0 = 立即完成
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  PixelFormat format = PixelFormat::rgba8;
  TextureKind kind = TextureKind::native_texture;
  ColorInfo color;                         // 该表面的色彩描述；逐跳传递
};

// 外部平台纹理导入描述。
struct ExternalTexture {
  const void* native_handle = nullptr;     // CVPixelBufferRef / AHardwareBuffer* / 纹理 id
  TextureKind kind = TextureKind::platform_buffer;
  PixelFormat format = PixelFormat::nv12;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  ColorInfo color;                         // 源表面的色彩描述（HDR 导入必须填写）
  core::FrameRef owner;                    // 非空时由后端随导入帧持有，保证零拷贝源载荷存活
};

// 导入产物：帧视图与 fence 打包，二者同生命周期。
struct ImportedTexture {
  core::FrameRef frame;                    // payload 为 GpuTexture
  std::uint64_t completion_fence = 0;      // 0 = 立即完成
};

// GPU 上下文：渲染执行器、纹理池与外部纹理导入的归属者。
//
// 线程模型：由渲染节点在渲染执行器上单线程访问，接口不保证并发安全。
class IGpuContext {
 public:
  IGpuContext() = default;
  IGpuContext(const IGpuContext&) = delete;
  IGpuContext& operator=(const IGpuContext&) = delete;
  virtual ~IGpuContext() = default;

  // 渲染命令执行器：节点协程的恢复必须绑定到此执行器（接口层强制亲和）。
  virtual core::SerialExecutor& executor() noexcept = 0;

  // 按池键取纹理池；同一 (kind, size, format) 必须返回同一个池。
  // 池的生命周期由上下文持有，不随帧创建或销毁。
  virtual core::FrameBufferPool& texture_pool(const TextureDescriptor& descriptor) = 0;

  // 导入外部平台纹理；不支持的路径返回错误码，由调用方降级。
  virtual core::Expected<ImportedTexture> import_texture(const ExternalTexture& external) = 0;

  // 等待某帧的上游 GPU 工作完成（CPU 侧阻塞），供呈现/回读等必须读到最终像素的路径调用。
  // 异步后端（Vulkan / Metal）实现为等待 timeline 到达 sync.seq；
  // 同步后端（CPU / Mock）载荷天然就绪，默认实现直接返回 true。
  virtual bool wait_cpu(core::FrameSync /*sync*/) { return true; }
};

// 渲染能力描述（图编译期经能力工厂查询）。
struct RendererCapabilities {
  std::uint32_t max_texture_width = 0;
  std::uint32_t max_texture_height = 0;
  std::uint32_t max_layer_count = 0;
  // 后端静态持有，不分配内存。
  std::span<const PixelFormat> supported_output_formats;
  // 支持的传递函数：决定该后端能否输出 HDR。
  std::span<const TransferFunction> supported_transfer_functions;
};

// 渲染会话配置：输出纹理形态决定输出池的池键。
struct RendererConfig {
  TextureDescriptor output;
  // 输出色彩描述；HDR 合成必须显式声明，不支持时 configure 返回错误码。
  ColorInfo output_color;
};

enum class BlendMode : std::uint8_t {
  source_over = 0,
  add,
  multiply,
};

// 合成输入层。
struct RenderLayer {
  core::FrameRef texture;  // payload 为 GpuTexture；无效帧表示该层本帧无素材
  // 列主序 4x4 变换（默认单位矩阵）。变换由节点计算，渲染器只做应用。
  std::array<float, 16> transform = {1.0F, 0.0F, 0.0F, 0.0F,
                                     0.0F, 1.0F, 0.0F, 0.0F,
                                     0.0F, 0.0F, 1.0F, 0.0F,
                                     0.0F, 0.0F, 0.0F, 1.0F};
  float opacity = 1.0F;
  BlendMode blend = BlendMode::source_over;
};

// 一次合成请求：图层按数组顺序从下到上叠加。
struct RenderRequest {
  std::span<const RenderLayer> layers;
  std::chrono::nanoseconds pts{0};  // 呈现时间戳
  std::uint64_t epoch = 0;          // 时间线代次，代次失效时后端应提前放弃
};

// 合成输出。
struct RenderResult {
  core::FrameRef frame;                       // 输出纹理，payload 为 GpuTexture
  std::uint64_t completion_fence = 0;         // 0 = 立即完成
  std::chrono::nanoseconds render_latency{0}; // 从提交到输出就绪
};

// 单轨色彩转换与展示朝向归一化请求。
// 将上传后的原始纹理（NV12 / YUV420P / BGRA8 / RGBA8）经硬件双线性色度上采样、
// Range/Matrix、线性光 Primaries 3×3 以及可选 SAR/翻转/旋转归一化为统一工作空间纹理。
struct ColorConvertRequest {
  core::FrameRef input;  // payload 为 GpuTexture
  std::uint32_t output_width = 0;
  std::uint32_t output_height = 0;
  PixelFormat output_format = PixelFormat::bgra8;
  ColorInfo output_color;
  int rotation_cw = 0;        // 0 / 90 / 180 / 270
  bool flip_horizontal = false;
};

// 单轨色彩转换渲染器（由支持 GPU 加速的 IRenderer 可选暴露）。
// 与 ICompositorRenderer 同族：两者都是"某种渲染能力"，动作统一为 render()。
// 约束：与所属 IRenderer 共享同一 IGpuContext 与执行器亲和。
class IColorConvertRenderer {
 public:
  IColorConvertRenderer() = default;
  IColorConvertRenderer(const IColorConvertRenderer&) = delete;
  IColorConvertRenderer& operator=(const IColorConvertRenderer&) = delete;
  virtual ~IColorConvertRenderer() = default;

  virtual bool supports_input(PixelFormat format) const noexcept = 0;

  virtual core::Task<core::Expected<RenderResult>> render(const ColorConvertRequest& request,
                                                          const core::VideoToken& token) = 0;
};

// 多轨合成渲染接口（具备合成能力的后端必须实现）。
//
// 生命周期：
//   1. 构造 → query_capabilities() → configure(config)
//   2. 循环：render(request, token) × N
//   3. 分辨率/格式变化时重新 configure（输出池按新池键重建）
//   4. 析构：后端清理上下文与池
class ICompositorRenderer {
 public:
  ICompositorRenderer() = default;
  ICompositorRenderer(const ICompositorRenderer&) = delete;
  ICompositorRenderer& operator=(const ICompositorRenderer&) = delete;
  virtual ~ICompositorRenderer() = default;

  virtual RendererCapabilities query_capabilities() const noexcept = 0;

  // 配置输出形态；在 render 之前调用。重复调用允许（分辨率变更）。
  virtual core::Status configure(const RendererConfig& config) = 0;

  // 提交一次合成，异步产出输出纹理。
  // token 携带 epoch 与 CancelView，后端应在提交/回读边界检查 token.cancelled()，
  // 代次失效时提前放弃，避免为过期帧提交 GPU 工作。
  virtual core::Task<core::Expected<RenderResult>> render(const RenderRequest& request,
                                                          const core::VideoToken& token) = 0;

  // 当前合成延迟估计（最近一次 render 的提交到输出就绪耗时）。
  virtual std::chrono::nanoseconds latency() const noexcept = 0;
};

// 渲染器 HAL 入口：只负责按功能取用后端能力，本身不承载任何具体渲染语义。
// - context()：各能力共用的 GPU 上下文（纹理池、导入、执行器亲和）；
// - compositor_renderer()：多轨合成能力，所有渲染后端都必须提供；
// - color_convert_renderer()：单轨色彩转换能力，可选（CPU / Mock 返回 nullptr）。
class IRenderer {
 public:
  IRenderer() = default;
  IRenderer(const IRenderer&) = delete;
  IRenderer& operator=(const IRenderer&) = delete;
  virtual ~IRenderer() = default;

  // 接口持有的 GPU 上下文（纹理池、导入、执行器亲和）。
  virtual IGpuContext& context() noexcept = 0;

  // 多轨合成能力；所有渲染后端都必须提供。
  virtual ICompositorRenderer* compositor_renderer() noexcept = 0;

  // 单轨色彩转换能力；CPU / Mock 渲染器返回 nullptr。
  virtual IColorConvertRenderer* color_convert_renderer() noexcept { return nullptr; }
};

}  // namespace mediaflow::hal
