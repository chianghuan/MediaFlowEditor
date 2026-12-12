# Apple Metal GPU 颜色链路与合成器架构设计及执行计划

本文档记录 MediaFlowEditor 引入 Apple Metal GPU 渲染后端（颜色转换 + 朝向归一化 + 多轨合成 + `CAMetalLayer` 上屏 + `VideoToolbox` 零拷贝）的分层隔离方案、GPU 上下文与执行器管理决策，以及分阶段执行计划。

---

## 1. 架构原则与管线拓扑

### 1.1 核心决策：单轨 GPU 处理与 Compositor 严格分离

虽然可以将单轨 YUV→RGB 融合进 Compositor 减少一次 Draw Call，但综合平台 Draw Call 余量与中长期架构演进，明确采用**单轨处理与 Compositor 分离**的设计：

```text
[片段 A] ClipDecodeOp (ClipDecoder → NV12 / YUV420P)
           → ColorNormalizeOp (导入为 Metal 原生 YUV 纹理 + 单轨 GPU Pass：硬件双线性色度采样 + Range/Matrix + Primaries 3×3 + 朝向/SAR 归一化 → 工作空间 BGRA8 纹理)
           → [可选：EffectOp / MatteApplyOp（LUT / ChromaKey / ISF Shader / AI Matting）]
           ┐
           ├──► TransitionOp / CompositorOp（多路工作空间纹理 Transform + Opacity + Blend / 交叠转场）
           ┘
[片段 B] ...（同上，由 FrameGraphExecutor 并行求值）
           │
           ▼
     PreviewSink → CAMetalLayer（kCGColorSpaceSRGB 零回读上屏）
     ExportSink  → UMA 共享内存回读（BGRA8 cpu_buffer 进编码器）
```

**这样拆分的收益**：
1. **职责正交**：
   - `ColorNormalizeOp`（底层调 `hal::IColorConvertRenderer::render()`）专职把任意源像素格式与色彩空间归一化到统一工作空间纹理；
   - `CompositorOp`（底层调 `hal::ICompositorRenderer::render()`）只处理统一工作空间纹理的多路叠加与混合（`source_over / add / multiply`）；
   - `TransitionOp` / `EffectOp` / `MatteApplyOp` 作为独立 `RenderPlan` 算子节点挂载在 `ColorNormalizeOp` 与 `CompositorOp` 之间。
2. **流水线最大化交叠**：先解码完的轨道立即提交单轨 GPU 色彩与特效 Pass，无需等待其他慢轨道，最大化多轨流水线并行度。

---

## 2. 分层与分平台隔离方案（核心层零 `#ifdef`）

| 层次 | 路径 | 职责与隔离约束 |
|---|---|---|
| **HAL 抽象层** | `src/mediaflow/hal/renderer.hpp` | 纯跨平台、零平台 SDK 头文件：<br>1. `PixelFormat` 补齐 `yuv420p`（与现有 `nv12 / bgra8 / rgba8` 对齐）；<br>2. 渲染能力按接口族拆分：`hal::ICompositorRenderer`（多轨合成，必需）与 `hal::IColorConvertRenderer`（单轨色转与可选朝向/SAR 归一化，可选，CPU / Mock 返回 `nullptr`），两者动作统一为 `render()`；<br>3. `hal::IRenderer` 退化为能力入口：`context()` / `compositor_renderer()` / `color_convert_renderer()`，本身不承载具体渲染语义。 |
| **渲染求值层** | `src/mediaflow/editor/render_graph_evaluator.{hpp,cpp}` | 纯跨平台算子求值：`ColorNormalizeOp` 运行在 `IGpuContext::executor()` 上，调用 `hal::IColorConvertRenderer::render()` 异步产出工作空间 `native_texture`；同时服务 Apple Metal 与 Vulkan 后端。 |
| **Apple 共享层** | `src/mediaflow/platform/apple/` | **macOS 与 iOS 共用**（与 `VideoToolbox` / `ImageIO` 同级）：<br>- `metal_gpu_context.{hpp,mm}`：实现 `hal::IGpuContext`（`MTLDevice`、`MTLCommandQueue`、`CVMetalTextureCacheRef`、纹理池、`MTLSharedEvent`）；<br>- `metal_renderer.{hpp,mm}`：实现 `hal::IRenderer`（能力入口）与 `hal::ICompositorRenderer` / `hal::IColorConvertRenderer`（MSL 着色器编译与 PSO 缓存；合成与色转分别落在 `metal_compositor_renderer.mm` / `metal_color_convert_renderer.mm`）；<br>- 在 `apple_backends.cpp` 注册 `BackendKind::renderer`（`"apple_metal"`）。 |
| **macOS 窗口层** | `src/mediaflow/platform/macos/` | 仅负责 AppKit 窗口与 `CAMetalLayer` 上屏对接（`kCGColorSpaceSRGB`、`nextDrawable` + `presentDrawable` 零 CPU 回读）；保留 `cpu_buffer` → `CGImage` 兼容兜底路径。未来 iOS 仅需换 UIKit 壳即可复用全部 `platform/apple/` 代码。 |
| **Editor 管线层** | `src/mediaflow/editor/video_pipeline.cpp` | 运行时通过 `renderer_.color_convert_renderer()` 能力查询自动决定 `ColorNormalizeOp` 路径：<br>- **GPU 路径**：直接上传/导入原生纹理并走 `IColorConvertRenderer::render()` → `ICompositorRenderer::render()`；<br>- **CPU 兜底路径**（无 GPU 环境 / Mock / 特殊格式）：自动回落 CPU SIMD 色彩转换与几何变换。 |

---

## 3. GPU 上下文与执行器分配管理方案

### 3.1 执行器划分（3 类角色清晰隔离）

| 角色 | 执行器 | 承载节点 / 操作 | 设计考量 |
|---|---|---|---|
| **GPU 编码与提交执行器** | `MetalGpuContext` 内持有的专属单线程 `SerialExecutor`（独立 1 线程，与 `EditorRuntime::pool` 物理隔离） | `ColorNormalizeOp`、`EffectOp`、`TransitionOp`、`CompositorOp` 的纹理池借还、外部纹理导入、`MTLCommandBuffer` 编码与 `commit` | 1. 满足 `IGpuContext` 单线程亲和契约（零锁，兼容 Vulkan/OpenGL）；<br>2. **避免被 CPU 重算力饿死**（类似 `audio_pool` 物理隔离）：CPU 软解/倒放塞满通用 `pool` 时，轻量 GPU 编码（~0.1–0.2ms/帧）仍可即时提交；<br>3. 渲染算子与 GPU 编码不拆分两个 CPU 线程，避免无意义的线程切换，同时 `FrameGraphExecutor` 通过 `when_all` 并行拉取各解码片段。 |
| **GPU 硬件异步执行** | `id<MTLCommandQueue>` + `addCompletedHandler` | Shader 计算、色转、合成渲染 | **严禁 `waitUntilCompleted` 阻塞 CPU 线程**：`commit` 后注册 `addCompletedHandler` 唤醒 `CallbackAwaiter` 并立即让出 `gpu` 线程，实现 CPU 编码下一帧/下一轨与 GPU 硬件执行的完全流水线重叠。 |
| **节律上屏执行器** | 现有 `EditorRuntime::present` (`SerialExecutor` + `present_timer`) | `PreviewSink` 按主时钟节律触发 `CAMetalLayer` 绘制上屏 | 节律等待不阻塞 GPU 编码线程；`CAMetalLayer` 支持非主线程 `nextDrawable` / `presentDrawable`，不阻塞 AppKit 主线程。 |

### 3.2 GPU 上下文归属、显存池与安全拆除

- **设备共享、队列隔离**：单进程共享同一个 `MTLCreateSystemDefaultDevice()`，但每个 `MetalRenderer` 实例（例如预览会话 vs 离线导出会话）各自持有独立的 `MTLCommandQueue` 与 `FrameBufferPool`，并发执行互不争抢、拆除互不干扰。
- **统一内存（UMA）优化**：Apple Silicon 上 CPU 上传软解 YUV 纹理以及导出回读输出纹理均使用 `MTLStorageModeShared`，免除额外 staging buffer 拷贝。
- **纹理池键与复用**：严格按 `(TextureKind, PixelFormat, width, height)` 分池（D17，禁止混池），由 `FrameBufferPool` + `BufferTraits::reset` 复用 `MTLTexture` 并清理上游 `FrameRef owner`。
- **安全拆除顺序**：`stop/pause → 排空所有在途协程（等待已 commit 的 MTLCommandBuffer 回调全部收束） → on_pipeline_destroy() 释放纹理池 → 拆管线 → 销毁 MetalGpuContext`，彻底杜绝 `MTLTexture` / `FrameRef` 悬空与 UAF。

---

## 4. Metal 着色器与色彩管理规格

### 4.1 单轨 `GpuColorConvert` Pass
- **输入格式**：`nv12`（Y `R8Unorm` + UV `RG8Unorm`）、`yuv420p`（Y/U/V 三张 `R8Unorm`）、`bgra8` / `rgba8`。
- **色度上采样**：纹理 Sampler 开启 `MTLSamplerMinMagFilterLinear` + `ClampToEdge`，利用 GPU 硬件免费完成 4:2:0 双线性色度上采样，并预留 `chroma_location` 亚像素偏移 uniform。
- **色彩管理（8-bit 完整覆盖）**：
  - `ColorRange`：`limited`（MPEG/TV）与 `full`（PC/JPEG）；
  - `MatrixCoefficients`：`BT.601`、`BT.709`、`BT.2020 NCL`；
  - `ColorPrimaries`：线性光 3×3 色域矩阵（`Display P3 / BT.2020 / BT.601 → BT.709`），同色域时矩阵为单位阵直接跳过 EOTF/OETF。
- **展示几何归一化**：通过顶点 UV 变换在同一次 Pass 内顺手完成 `SAR 缩放 → 水平翻转 → 顺时针旋转（0/90/180/270）`，无需独立 CPU 几何变换。
- **输出**：工作空间 `BGRA8Unorm` `native_texture`（池化复用）。

### 4.2 多轨 `Compositor` Pass
- **输入**：若干层工作空间 `BGRA8` / `RGBA8` `native_texture`（有序列表）。
- **每层能力**：列主序 4×4 `transform`、`opacity`、硬件混合管线状态（`source_over` / `add` / `multiply`）。
- **输出**：画布尺寸 `BGRA8` `native_texture`（预览直出 `CAMetalLayer`），或按 `RendererConfig::output.kind == cpu_buffer` 回读给导出编码器/抓帧/单测。

### 4.3 macOS 显示端色彩空间
- `CAMetalLayer.colorspace = CGColorSpaceCreateWithName(kCGColorSpaceSRGB)`，由 macOS WindowServer 按当前屏幕 ICC（Display P3 / 外接 sRGB 屏）精确映射。

---

## 5. 分阶段执行计划

### Milestone 1：HAL 扩展 + GPU 色转算子 + Apple Metal 核心后端 + 单测
- **交付物**：
  1. `hal/renderer.hpp`：新增 `PixelFormat::yuv420p`、`ColorConvertRequest`、`hal::IColorConvertRenderer` 与 `IRenderer::color_convert_renderer()` 默认接口；
  2. `RenderGraphEvaluator`：`ColorNormalizeOp` GPU 色彩转换与方向归一化实现；
  3. `platform/apple/metal_gpu_context.{hpp,mm}` + `metal_renderer.{hpp,mm}`（含 MSL 着色器与 PSO 缓存，实现 `IGpuContext`、`ICompositorRenderer`、`IColorConvertRenderer`、`IRenderer`，并注册到 `apple_backends.cpp`）；
  4. `tests/unit/metal_renderer_test.cpp`（Apple 专属）：验证 `nv12 / yuv420p / bgra8`、full/limited range、BT.601/709/2020、Display P3→BT.709、旋转/翻转、`source_over/add/multiply`、多轨叠加，与 CPU 参考实现逐像素误差 ≤ 2 LSB；验证快速 Cancel / 连续析构零泄漏。
- **验收标准**：全量单测在 Release + `-Werror` 下 100% 通过。

### Milestone 2：接入 `VideoPipeline` + macOS `CAMetalLayer` 零回读上屏
- **交付物**：
  1. `editor/video_pipeline.cpp` & `render_graph_evaluator.cpp`：按 `renderer_.color_convert_renderer()` 自动走 GPU `ColorNormalizeOp → CompositorOp` 零回读路径；
  2. `platform/macos/cocoa_window.mm` & `cocoa_surface.{hpp,cpp}`：支持 `MetalRenderer` + `CAMetalLayer`（`kCGColorSpaceSRGB`、零 CPU 回读上屏），保留 CPU 渲染器兼容切换；
  3. 实测 `mediaflow_macos_preview` 播放草稿 01（1080p60）与多轨/旋转草稿、大幅度连续 Scrub 的帧耗时与色彩一致性。
- **验收标准**：`macos_preview` 零回读流畅播放与 Scrub，色彩与 QuickTime 一致，退出排空无泄漏。

### Milestone 3：`VideoToolbox` 零拷贝直通 Metal
- **交付物**：
  1. `VideoToolboxVideoDecoder` 支持直接输出持有 `CVPixelBufferRef` 的 `TextureKind::platform_buffer` 帧（可按解码配置开启，保留 CPU NV12 输出供软链路/单测）；
  2. `MetalGpuContext::import_texture()` 通过 `CVMetalTextureCacheCreateTextureFromImage` 零拷贝映射 Y/UV `MTLTexture`，彻底消除解码后的 NV12 CPU `memcpy`。
- **验收标准**：1080p / 4K 播放与 Scrub 全链路零整帧 CPU 拷贝，单测与预览实测稳定通过。
