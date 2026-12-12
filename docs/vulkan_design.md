# 跨平台 Vulkan GPU 渲染后端与 Windows 色彩管理设计

本文档记录 MediaFlowEditor 引入**跨平台共享 Vulkan GPU 后端**（服务 Windows / Linux / Android / 鸿蒙，严格与 Apple Metal 隔离）以及 **Windows 显示端 / 静态图色彩修正** 的分层架构与执行计划。

---

## 1. 跨平台隔离原则（核心零 `#ifdef`，Apple 保持 Metal）

沿用与 [apple_metal_design.md](apple_metal_design.md) 完全对称的抽象边界，保证核心引擎与 Apple 端零侵入：

| 层次 | 路径 | 职责与隔离边界 |
|---|---|---|
| **HAL 抽象层** | `src/mediaflow/hal/renderer.hpp` | 零改动：复用已有的 `IGpuContext`、`IColorConvertRenderer`、`ICompositorRenderer`、`IRenderer` 与 `PixelFormat::yuv420p` |
| **渲染求值层** | `src/mediaflow/editor/render_graph_evaluator.{hpp,cpp}` | 按 `RenderPlan` 节点执行 `ColorNormalizeOp`（GPU 色转/朝向归一化）与 `CompositorOp`（多轨合成），两者严格分离 |
| **Editor 管线层** | `src/mediaflow/editor/video_pipeline.cpp` | 运行时按 `renderer_.color_convert_renderer()` 自动选择 GPU 零回读路径或 CPU 兜底路径 |
| **Apple 共享层** | `src/mediaflow/platform/apple/` & `macos/` | **零改动**：macOS / iOS 继续独享 Metal + `CAMetalLayer` + VideoToolbox，绝不引入 Vulkan 依赖 |
| **Vulkan 共享层（新增）** | `src/mediaflow/platform/vulkan/` | **非 Apple 平台共用**（Windows / Linux / Android / 鸿蒙），**零 OS SDK 头文件、零 `#ifdef _WIN32`**：<br>- `shaders/*.vert, *.frag`：GLSL 450 源码，构建期由 `glslangValidator` 编译为 SPIR-V C 头文件；<br>- `vulkan_gpu_context.{hpp,cpp}`：实现 `hal::IGpuContext`（`VkInstance`、`VkPhysicalDevice`、`VkDevice`、`VkQueue`、专属 1 线程 GPU 提交 `SerialExecutor`、纹理池、Staging 上传/回读缓冲、同步 Fence）；<br>- `vulkan_renderer.{hpp,cpp}`：实现 `hal::IRenderer`（能力入口）与 `hal::ICompositorRenderer` / `hal::IColorConvertRenderer` 两个渲染能力接口，具体 GPU 工作分在 `vulkan_compositor_renderer.cpp` 与 `vulkan_color_convert_renderer.cpp`；<br>- `vulkan_swapchain.{hpp,cpp}`：平台无关 SwapChain 呈现器，接收外部平台壳创建的不透明 `VkSurfaceKHR` 句柄，完成黑边等比缩放、显示器色域矩阵映射与透明 UI 叠层混合。 |
| **Windows 窗口与色彩层** | `src/mediaflow/platform/windows/` | 仅本目录包含 `<windows.h>` / Win32 / DXGI / WIC：<br>- `win32_display_color.{hpp,cpp}`：检测窗口所在显示器是否开启 Win11 ACM/HDR，未开启时解析显示器 ICC Profile（`rXYZ/gXYZ/bXYZ/wtpt/chad`）或 `IDXGIOutput6` 原生色域坐标，计算线性光 `sRGB → Display` 3×3 色域矩阵；<br>- `win32_window.{hpp,cpp}`：通过 `vkCreateWin32SurfaceKHR` 为 `HWND` 创建 `VkSurfaceKHR`，挂载 `VulkanSwapchain` 零回读上屏，并把左上角叠层与底部进度条合成进同一 Present Pass（保留 GDI CPU 兜底路径）；<br>- `win32_surface.{hpp,cpp}`：默认优先启用 `VulkanRenderer`，无 Vulkan 环境自动回退 `DesktopCpuRenderer`；<br>- `wic_image_decoder.cpp`：读取图片内嵌 ICC Profile，经 `IWICColorTransform` 转换至统一 sRGB 工作空间。 |

---

## 2. 管线拓扑与执行器模型

```text
[片段 A] ClipDecodeOp (ClipDecoder → NV12 / YUV420P)
           → ColorNormalizeOp (经 VulkanGpuContext Staging 上传 R8/RG8 平面纹理，带宽降 62.5%；单轨 Vulkan Pass：硬件双线性色度采样 + Range/Matrix + 线性光 Primaries 3×3 + 朝向/SAR 归一化 → BGRA8/RGBA8 工作空间纹理)
           → [可选：EffectOp / MatteApplyOp（SPIR-V / ISF / LUT / AI Matting）]
           ┐
           ├──► TransitionOp / CompositorOp（多轨工作空间纹理 4×4 Transform + Opacity + source_over/add/multiply）
           ┘
[片段 B] ...
           │
           ▼
     PreviewSink → VulkanSwapchain（VK_COLOR_SPACE_SRGB_NONLINEAR_KHR + 可选显示器色域 3×3 修正 + UI 叠层混合，零 CPU 回读上屏）
     ExportSink  → Staging 共享回读（BGRA8 cpu_buffer 进编码器）
```

### 执行器与安全拆除
1. **专属 1 线程 GPU 提交执行器**：`VulkanGpuContext` 内持独立 1 线程 `ThreadPoolExecutor(1, "mf-vk-gpu")` + `SerialExecutor`，与通用 CPU `pool` 物理隔离，满足 Vulkan `VkQueue` / `VkCommandPool` 单线程亲和契约，零锁提交且不被软解/倒放饿死。
2. **D17 纹理池隔离**：严格按 `(TextureKind, PixelFormat, width, height)` 分池，禁止混池；载荷结构体 `VulkanTextureStorage` 以 `hal::GpuTexture` 为首成员，通过 `BufferTraits::reset` 归还时清理 `FrameRef owner`。
3. **安全拆除顺序**：停播排空在途协程 → `on_pipeline_destroy()` 调用 `vkDeviceWaitIdle` + 释放 SwapChain 与纹理池 → 拆管线 → 销毁 `VkDevice` / `VkInstance`。

---

## 3. Windows 色彩管理全链路

1. **视频解码 → 工作空间**：由跨平台 `VideoPipeline` + `ffmpeg/color_mapping.hpp` 传递容器/VUI 元数据，`VulkanRenderer::render()`（色彩转换重载）在 Shader 内以与 `MetalRenderer` 和 CPU SIMD 色彩转换一致的精度完成 Range / Matrix / 线性光 Primaries 3×3（BT.709 / BT.601 / Display P3 / BT.2020 → BT.709 sRGB）。
2. **静态图片 → 工作空间**：`WicImageDecoder` 通过 `IWICBitmapFrameDecode::GetColorContexts()` + `IWICColorTransform` 将内嵌 Display P3 / AdobeRGB 等 ICC Profile 转换到标准 sRGB，消除静态图偏灰/偏色。
3. **工作空间 → Windows 显示器上屏**：
   - `VulkanSwapchain` 声明 `VK_COLOR_SPACE_SRGB_NONLINEAR_KHR`；
   - `win32_display_color` 按当前 `HMONITOR` 查询 `DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO`：
     - 若系统已开启 **Win11 ACM 或 HDR**（`advancedColorEnabled == TRUE`），由 DWM 负责广色域映射，Present Shader 走单位阵避免二次压缩；
     - 若处于 **普通 SDR 模式**（Win10 或未开 ACM 的 Win11），读取显示器 ICC Profile（`GetICMProfileW`）或 `IDXGIOutput6::GetDesc1()` 原生三原色，计算精确的线性光 `sRGB → Display` 3×3 矩阵传入 Present Shader，彻底解决广色域屏过饱和问题；
     - 响应 `WM_DISPLAYCHANGE` 与跨屏移动动态刷新目标显示器色域矩阵。

---

## 4. 分阶段交付

- **Phase 1**：`platform/vulkan/` 核心实现（GLSL 450 → SPIR-V 构建集成、`VulkanGpuContext`、`VulkanRenderer`、`VulkanSwapchain`）+ `vulkan_renderer_test.cpp` 单元测试（对标 `metal_renderer_test.cpp` 全量像素精度与多轨混合验证）。
- **Phase 2**：`platform/windows/` 接入 `VulkanRenderer` + Win32 `VkSurfaceKHR` 零回读上屏 + 叠层/进度条无闪烁合成 + `win32_display_color` 广色域修正 + `WicImageDecoder` ICC→sRGB 转换与单测。
- **Phase 3（后续演进）**：Windows `d3d11va` / Media Foundation 硬解经 `VK_KHR_external_memory_win32`（或 Vulkan Video）零拷贝导入 `VulkanGpuContext::import_texture()`；Linux / Android / 鸿蒙直接复用 `platform/vulkan/` 仅换各自窗口壳。
