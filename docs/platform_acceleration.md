# MediaFlow 跨平台架构与硬件加速规划（GPU / 音频 DSP）

> **状态**：设计讨论沉淀稿（SDD 规划）
> **关联模块**：`mediaflow::hal`、`mediaflow::core`、`mediaflow::pipeline`、`mediaflow::editor`、`mediaflow::platform`

---

## 1. 跨平台目标与分层矩阵

引擎核心层（`core/`、`hal/`、`draft/`、`ffmpeg/`、`pipeline/`、`editor/`）保持纯标准 C++20 与 POSIX/Win32 隔离（业务源码零平台宏），原生硬件能力全部通过 `BackendRegistry` 与 `src/mediaflow/platform/<os>/` 按平台插拔。

目标覆盖 **6 个平台**：

| 平台 | 定位 | 目录 | 无头剪辑 / 导出 / CLI | 硬件编解码（规划/已实现） | 图片编解码 | 音频播放输出 | GPU / 上屏（规划） |
| --- | --- | --- | --- | --- | --- | --- | --- |
| **Windows** | 桌面预览、CLI、离线渲染 | `platform/windows/` | 已可用 | MediaFoundation / NVDEC-NVENC | WIC（已实现）+ FFmpeg | WASAPI（已实现） | Vulkan / D3D11-12 + Win32 |
| **macOS** | 桌面预览、CLI、离线渲染 | `platform/apple/` + `platform/macos/` | 已可用 | VideoToolbox（硬解已实现） | ImageIO（已实现）+ FFmpeg | CoreAudio（已实现） | Metal + AppKit |
| **iOS** | 移动端嵌入式引擎 | `platform/apple/` + `platform/ios/` | 支持嵌入 | VideoToolbox（复用 `apple/`） | ImageIO（复用 `apple/`） | AudioUnit / CoreAudio | Metal + CAMetalLayer |
| **Android** | 移动端嵌入式引擎 | `platform/android/` | 支持嵌入 | MediaCodec | AImageDecoder + FFmpeg | AAudio | Vulkan / GLES3 + ANativeWindow |
| **Linux** | **AI Agent CLI / 云端批量渲染一等公民** | `platform/linux/` | **核心层原生可编可跑** | VA-API / NVDEC-NVENC（可选） | FFmpeg | PipeWire / ALSA（桌面可选） | Vulkan / 无头 EGL + CPU 兜底 |
| **鸿蒙（OHOS / HarmonyOS NEXT）** | 移动端嵌入式引擎 | `platform/ohos/` | 接入 OHOS NDK + FFmpeg 即支持 | AVCodec Kit（`OH_VideoDecoder` / `OH_VideoEncoder`） | Image Kit + FFmpeg | OHAudio（`OH_AudioStreamBuilder`） | Vulkan / GLES3 + XComponent（`OHNativeWindow`） |

> **说明**：`core/CMakeLists.txt` 中 `UNIX` 分支已提供 POSIX 原子写（`atomic_file_posix.cpp`）与 `prctl(PR_SET_NAME)` 线程命名（`thread_name_linux.cpp`），天然兼容 Linux 与鸿蒙（musl libc + Linux 内核）。

---

## 2. 视频 GPU 加速设计（色彩转换 + 多轨合成）

当前视频处理的主要 CPU 热点集中在 **`ColorConvertStage`（逐像素 YUV→BGRA）** 与 **`DesktopCpuRenderer`（逐像素几何缩放 + 多轨 Alpha 混合）**。

### 2.1 Phase 1 管线形态（先不引入零拷贝与 HDR）

进入 GPU 阶段后，**不再在 CPU 上做 YUV→RGBA 转换后再上传**，而是把解码产物直接按紧凑平面上传 GPU，在 Shader 内合并完成色彩转换与合成：

```mermaid
flowchart LR
    D["VideoDecodeStage\n(YUV420P / NV12)"] --> U["UploadStage\n上传 R8 / RG8 平面纹理\n(1.5 B/px)"]
    I["ImageSourceStage\n(BGRA8 静态图)"] --> U2["上传 RGBA8 纹理"]
    U --> C["GPU Compositor / Effect Pass\nYUV->RGB + 变换 + Alpha 混合\n(+ 未来 LUT / 滤镜 / 转场)"]
    U2 --> C
    C --> P["预览路径：直接呈现 Swapchain\n(零回读)"]
    C --> E["导出路径：GPU RGBA->NV12 Pass\n回读 1.5 B/px 送编码器"]
```

这一形态的直接收益：
1. **上传带宽降低 62.5%**：上传 `YUV420P`（3 张 `R8`）或 `NV12`（`R8` + `RG8`）仅 `1.5 B/px`，远低于 `RGBA8` 的 `4 B/px`。
2. **消除 CPU 色彩转换热点**：BT.709 / BT.601 矩阵与 Limited/Full Range 展开直接在 Fragment / Compute Shader 中与采样合并完成，耗时近似归零。
3. **导出回读同样降 62.5%**：离线导出在 GPU 端完成 `RGBA → NV12` 转换后再回读给软/硬编码器，大幅降低 PCIe / 内存带宽压力。
4. **无 GPU 优雅降级**：保留 `platform/common/cpu_renderer` 与 `ColorConvertStage` 作为兜底，无 GPU 的 Linux 容器或 CI 环境自动走 CPU 链路，无需上层切换业务代码。

### 2.2 跨 6 平台 GPU 后端技术选型对比

| 备选路线 | 6 平台覆盖方式 | 优势 | 权衡与代价 |
| --- | --- | --- | --- |
| **方案 A：极简 NLE 专用 RHI（Metal + Vulkan，可选 GLES3 兜底）** | **Metal** 覆盖 macOS / iOS；**Vulkan** 覆盖 Windows / Linux / Android / 鸿蒙（OHOS 原生支持 Vulkan 1.1+ 与 GLES3） | NLE 渲染以 2D 纹理、离屏 FBO 与全屏/Compute Pass 为主，无需 3D PBR 场景图；单后端仅约 1500–2500 行；**包体极小、无头 Linux CLI 友好，且未来对接各平台零拷贝（`CVMetalTextureCache` / `AHardwareBuffer` / `OH_NativeBuffer` / D3D-Vulkan）控制力最强** | 需维护 2 套图形后端，Shader 经 `shaderc` / `SPIRV-Cross` 在构建期生成 SPIR-V 与 MSL |
| **方案 B：Google Dawn（WebGPU）** | D3D12（Win）+ Metal（Apple）+ Vulkan（Linux / Android / 鸿蒙） | 统一 WGSL Shader、现代显式 API、原生无头离屏渲染极佳、无 3D 引擎包袱 | 第三方体量与编译链较重；鸿蒙 NDK 交叉编译与私有外部纹理导入（如 `OH_NativeBuffer`）适配成本较高 |
| **方案 C：Google Filament（整套或仅用 `backend` 驱动层）** | Metal + Vulkan + OpenGL / GLES | 现成的跨平台驱动抽象与材质编译工具链（`matc`）；若未来做重度 3D 相机/粒子/3D 文字可直接复用 | 整套偏向 3D PBR 引擎，包体与构建复杂度较高；仅抽取内部 `backend` 存在版本升级耦合 |

**选型倾向**：
- 若核心定位聚焦 **2D/2.5D 专业 NLE（色转、多轨合成、LUT、转场、滤镜、字幕、关键帧 + Agent CLI 轻量分发 + 全平台零拷贝）**，推荐 **方案 A（极简 Metal + Vulkan RHI）**。
- 若明确规划引入 **完整 3D 渲染管线（3D 贴纸、光照、粒子、3D 相机运镜）**，则优先评估 **方案 C（Filament）**。

### 2.3 执行器与线程亲和性

[hal/renderer.hpp](file:///e:/work/MediaFlowEditor/src/mediaflow/hal/renderer.hpp) 中的 `IGpuContext::executor()` 已预留渲染执行器亲和契约。落地 GPU 时：
- 在 `EditorRuntime` 中引入固定单 OS 线程的 **`DedicatedThreadExecutor`（`gpu_executor`）**，替代当前跑在通用线程池上的 `SerialExecutor render{pool}`；
- **硬性收益**：
  - OpenGL / GLES 上下文严格绑定固定 OS 线程，绝不发生上下文线程漂移；
  - Metal / Vulkan 在单一专用线程录制与提交命令队列，消除多线程竞争，确保帧序号与 `completion_fence`（D14）生命周期严格确定；
  - 容器 IO、解码与音频处理仍保持在独立线程池并行推进，GPU 线程仅承担轻量的命令编码与提交。

### 2.4 分阶段演进路径

- **Phase 1（优先）**：落地 `DedicatedThreadExecutor` + GPU Texture 上传（YUV `R8`/`RG8`）+ GPU 色转/多轨合成 + 导出端 GPU `RGBA→NV12` 回读（先在桌面端跑通并对比 CPU 性能）。
- **Phase 2（零拷贝互操作）**：启用 [hal/renderer.hpp](file:///e:/work/MediaFlowEditor/src/mediaflow/hal/renderer.hpp) 中已定义的 `IGpuContext::import_texture(ExternalTexture)`，按平台逐个打通 `CVPixelBuffer`（Apple）、`AHardwareBuffer`（Android）、`OH_NativeBuffer`（鸿蒙）、D3D11/Vulkan 外部内存（Windows/Linux）。
- **Phase 3（渲染效果与 HDR）**：在统一 GPU Pass 架构上扩展 3D LUT、转场、模糊/滤镜、字幕合成以及 10bit / PQ / HLG HDR 工作空间（`rgba16f` / `rgb10a2`）。

---

## 3. 音频合成与处理链路加速策略（DSP / SIMD）

### 3.1 能耗与算力结构分析

在 NLE 引擎中，视频与音频的算力占比存在数量级差异：
- **基础多轨混音极轻**：以 48kHz / float32 / 立体声为例，每秒仅 `96,000` 个采样点，每 10ms 音频块仅 `480 帧 × 2 声道`。即使 8 条音轨叠加混音 + 增益 + 淡入淡出 + 软限幅，在现代移动端小核上单块耗时也仅约 **0.05 ~ 0.2ms（CPU 占用通常 < 1%）**。移动端发热大户（90%+）在于视频解码、色转与像素合成，而非基础混音。
- **音频链路真正吃算力的环节**：高质量变采样率重采样、变速不变调（Time-Stretch）、复杂卷积混响，以及 AI 人声分离/降噪。

### 3.2 为什么 NLE 混音链路不走移动端硬件 Audio DSP Offload

手机 SoC 上的低功耗音频协处理器（如高通 Hexagon DSP Offload）主要针对「单流 MP3/AAC 息屏长播放」设计，不适合作为 NLE 混音主路径：
1. **能力不匹配**：不支持多轨动态增删、任意倍率实时变速、倒放、精确到 sample 的非线性拼接与关键帧增益包络；
2. **预览与导出一致性要求**：NLE 必须保证实时预览与离线导出（含无头 CLI 导出）听感一致、可复现，依赖不可控的厂商私有硬件 DSP 管线会破坏跨平台与预览/导出一致性。

### 3.3 分层优化路线（按投入产出比排序）

1. **第一层：CPU SIMD 向量化 + 平台 DSP 数学库（最核心，覆盖全部 6 平台）**
   - 对 `AudioMixStage` 与音频效果中的热循环（多轨乘加 `dst[i] += src[i] * gain`、淡入淡出包络、软限幅、`float32 ↔ int16` 转换）采用对齐平面布局与 SIMD 加速：
     - **macOS / iOS**：直接调用系统 **Accelerate / `vDSP`**（系统级硬件优化，零三方依赖）；
     - **Android / 鸿蒙 / ARM Linux**：**ARM NEON**；
     - **Windows / x86 Linux**：**SSE4 / AVX2**。
   - 在保持预览与离线导出完全确定性的前提下，将混音与 DSP 算力消耗再压低 4–8 倍，达到几乎可忽略的发热水平。

2. **第二层：音频硬件低延迟回调直通（降低系统播放功耗）**
   - 保持内部统一 **48kHz / float32** 处理，并在各平台接入原生回调式低延迟音频接口，避免操作系统音频服务做不必要的二次重采样与多层拷贝：
     - Windows：**WASAPI**（已实现）
     - macOS：**CoreAudio**（已实现）
     - iOS：**AudioUnit / AVAudioSession**
     - Android：**AAudio**
     - 鸿蒙：**OHAudio**（`OH_AudioStreamBuilder`）
     - Linux（桌面可选）：**PipeWire / ALSA**

3. **第三层：重度 AI 音频处理下沉 NPU（远期按需）**
   - 若未来引入 AI 降噪、人声分离、智能响度分析等重计算节点，再通过 `BackendRegistry` 按平台接入推理硬件（Apple CoreML / ANE、Android NNAPI、鸿蒙 MindSpore Lite / NPU、桌面 ONNX Runtime），与实时混音核心保持解耦。
