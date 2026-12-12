# MediaFlowEditor (WIP)

一个用 C++20 写的跨平台音视频非线性编辑（NLE）引擎。通过 JSON 草稿描述时间线、轨道、裁剪、变速、倒放、合成与混音，既可以嵌入桌面/移动端做实时预览，也用于离线渲染导出。

## 项目目标

1. **视频 NLE 引擎**：提供跨平台的多轨音视频解码、处理、合成、实时预览与离线导出能力。
2. **面向 AI Agent 的 CLI 剪辑接口**：最终对外提供无 GUI 依赖的命令行接口（CLI），让 AI Agent 能通过读写 JSON 草稿与调用命令完成素材探测、剪辑编排、校验和视频导出（CLI 协议与命令集后续持续设计）。

## 现有功能

- **声明式草稿与时间线**：支持 JSON 草稿加载、多轨视频/音频/静态图片编排、片段裁剪、变速、倒放、层级排序、平移/缩放变换（`transform` 附件）与离线容错。
- **素材探测与单素材感知提取**：
  - `probe_media` 统一探测视频、纯音频与静态图片（自动忽略音频内嵌封面，输出旋转角 `rotation_cw`、展示宽高、`RationalFps`、编码、透明通道与音频参数）；
  - `extract_frame` / `extract_frames` / `extract_contact_sheet` 支持免草稿单素材抽帧与网格拼图（支持 `exact` 精确解码与 `nearest_keyframe` 极速只解关键帧模式），`extract_keyframes` 支持跳过 P/B 帧顺序扫描导出全片关键帧（带 `min_interval` 与 `max_frames` 防爆上限）；
  - `extract_audio` 只订阅音频流跳过视频解码，快速提取为 **WAV（默认 16kHz 单声道 PCM 供 ASR/Whisper）** 或 **M4A（AAC）**，支持起止区间裁剪。
- **视频解码与合成**：
  - 支持 FFmpeg 软解与 Apple VideoToolbox 硬件解码（经 `BackendRegistry` 能力插拔与自动回落）；
  - 支持长 GOP 倒放有界内存子窗口回退、正向追帧早丢与 B 帧重排；
  - 多轨合成经 `ICompositorRenderer` 统一合成（Vulkan / Metal GPU 全链路零回读，CPU 侧 AVX2 / NEON SIMD 像素内核兜底），支持 per-pixel Alpha 透明叠加与 `FillMode` 画面适配。
- **静态图片与时间线抽帧截图（`MediaFlowGrabber`）**：
  - 视频轨支持 `"type": "image"` 静态图片片段，通过 `RenderPlan`（`ImageLoadOp`）单次解码并缓存纹理；已接入 Windows WIC、Apple ImageIO 原生后端与 FFmpeg 软解兜底；
  - `editor.grabber()` 作为第三个终身稳定控制门面（与 `player()` / `exporter()` 并列），支持单帧内存抓取（`BGRA8`）、指定尺寸导出（`0×0` 沿用画布，单边为 `0` 按画布比例 `aspect_fit` 推算，双边非 `0` 按 `FillMode` 缩放）、**PNG / JPEG / BMP / 原始 YUV420P** 编码落盘、批量抽帧与带 5×7 点阵时间码的 **Contact Sheet 网格拼图**；支持 `clone()` 并发与 `retarget_to_grabber()` / `retarget_to_player()` 原位切换并自动恢复原 `playhead`。
- **音频处理与 AV Sync**：
  - 独立 `AudioPipeline` 混音管线（基于 `core::run_on`），支持视频伴随音频与独立音轨同步变速/倒放、音量、静音与淡入/淡出；
  - Windows WASAPI / macOS CoreAudio 实时播放输出，音频硬件主时钟与墙钟平滑兜底。
- **离线导出（MP4 / M4A / WAV）**：
  - 支持 H.264 / HEVC（软编已落地，预留硬编注册位）+ AAC / PCM 封装、纯音频 WAV（任意采样率/声道）与 M4A 导出、码率/画质档位、有理帧率（`RationalFps`）、自定义导出分辨率与 `FillMode` 预编码重采样；
  - 支持 `editor.clone()` 并行后台导出（不中断预览）与 `retarget_to_exporter()` / `retarget_to_player()` 移动端复用形态切换；
  - 写入同目录 `.part` 临时文件并经 `core/platform/atomic_file_*` 原子重命名，支持 `faststart` 与精确进度回调（自然完成保证 `1.0`）。
- **桌面开发预览壳**：支持 Windows 与 macOS 窗口实时预览、毫秒读秒叠层、键控播控及按 `E` 后台导出 MP4。

## TODO / 后续规划

完整分阶段演进路线图（含基础正确性、Agent-Native 视频/音频/特效 CLI 与全平台硬件加速规划）详见 [`docs/roadmap.md`](docs/roadmap.md) 与 [`docs/platform_acceleration.md`](docs/platform_acceleration.md)，核心里程碑摘要：

- [ ] **Milestone 1 — 基础正确性**：手机竖拍 `rotation_cw` 自动纠偏、10-bit HDR→SDR 色调映射兜底、VFR/Edit List 容错、单片段 Crop/Flip 与草稿强校验器。
- [ ] **Milestone 2 — `mediaflow-cli` MVP**：面向 AI Agent 的无头 CLI（`probe` / `inspect-video` / `extract-audio` / `validate` / `export` / 音频波形与静音检测，统一 JSON 输出）。
- [ ] **Milestone 3 — GPU 渲染与特效生态**：跨平台 GPU Backend + 线程亲和、独立 Effect 组件（JSON 描述模型 + `pts` + 全轨画面输入）、混合模式/蒙版/LUT/转场，以及 **AI 特效生产 CLI**（多目标 Shader 打包与无头预览自检）。
- [ ] **Milestone 4 — 专业音频 CLI 与 NLE 核心补齐**：音频变速不变调（Time-Stretch）、响度归一化/限幅/闪避、独立音频处理 CLI、字幕与文字轨（SRT/ASS）、通用关键帧动画系统。
- [ ] **Milestone 5 — 全平台硬编硬解与资产飞轮**：全平台硬件编码器与零拷贝纹理导入、iOS / Android / 鸿蒙 OHOS / Linux 后端补全、增量编辑/代理剪辑/断点续导，以及持续沉淀的特效/转场/音频素材库。

## 跨平台设计

目标覆盖 **Windows（开发预览与 CLI）**、**macOS**、**iOS**、**Android**、**Linux（无头 CLI / 服务端一等公民）** 与 **鸿蒙（HarmonyOS NEXT / OHOS）**：

- **核心层无平台依赖**：`core/`、`hal/`、`draft/`、`pipeline/` 只依赖标准 C++20，不引入 Win32 / Metal / Cocoa / JNI / OHOS / FFmpeg 头文件；`editor/` 独占 FFmpeg 容器读写与软编解码资源，对外仍是平台无关门面。
- **平台代码独立目录**：
  - [`src/mediaflow/core/platform/`](src/mediaflow/core/platform/) 与 [`src/mediaflow/core/executor/platform/`](src/mediaflow/core/executor/platform/)：OS 级原子文件落盘与线程命名适配（由 CMake 按平台分文件编译，业务源码零 `#ifdef`）。
  - [`src/mediaflow/platform/common/`](src/mediaflow/platform/common/)：跨平台公共渲染与测试源（CPU 渲染器、测试图卡）。
  - [`src/mediaflow/platform/windows/`](src/mediaflow/platform/windows/)：Windows 窗口、输出面、WASAPI 音频与 WIC 图片编解码后端。
  - [`src/mediaflow/platform/apple/`](src/mediaflow/platform/apple/)：Apple 共享后端（macOS & iOS 复用：VideoToolbox 硬解、ImageIO 图片编解码）。
  - [`src/mediaflow/platform/macos/`](src/mediaflow/platform/macos/)：macOS AppKit 窗口、输出面与 CoreAudio/AudioQueue 音频后端。
  - [`src/mediaflow/platform/ios/`](src/mediaflow/platform/ios/)、[`src/mediaflow/platform/android/`](src/mediaflow/platform/android/)、[`src/mediaflow/platform/linux/`](src/mediaflow/platform/linux/) 与 [`src/mediaflow/platform/ohos/`](src/mediaflow/platform/ohos/)：原生平台后端预留接入位。
  - [`apps/windows_preview/`](apps/windows_preview/) / [`apps/macos_preview/`](apps/macos_preview/)：Windows / macOS 开发预览程序。
- **硬件抽象与 FFmpeg 隔离**：[`hal/`](src/mediaflow/hal/) 抽象解码器、渲染器、GPU 上下文与音频输出接口；FFmpeg 容器与软编解码全部封装在 [`src/mediaflow/ffmpeg/`](src/mediaflow/ffmpeg/) 内部。
- **渲染与硬件加速演进**：`IRenderer` 能力入口（`compositor_renderer()` / `color_convert_renderer()`）+ `ICompositorRenderer` / `IColorConvertRenderer` 已落地 Windows Vulkan 与 macOS Metal 后端（色彩归一化、转场、合图全程 GPU 零回读），无 GPU 时自动回落到 [`platform/common/`](src/mediaflow/platform/common/) 的 CPU 渲染器与 SIMD 像素内核；后续规划详见 [`docs/platform_acceleration.md`](docs/platform_acceleration.md)。

## 架构特点

### 1. 协程与执行器模型
- 基于 C++20 无栈协程（`Task<T>` 对称转移）串联解复用、解码、转换、合成、呈现等异步阶段。
- 调度层由 `ThreadPoolExecutor`、`SerialExecutor`（串行 Strand）和 `TimerExecutor` 组成，每条轨道绑定独立 Strand 保证状态无锁串行推进。

### 2. 驱动模式与背压
- 采用**空槽背压驱动 + 消费端时钟节律**的流水线模式：
  - 生产端由固定容量的 `TokenAdmission` 槽位控制并发在途帧数，消费释放空槽后立即补发下一帧，形成多帧流水线重叠；无空槽时按场景执行播放丢帧或导出阻塞背压。
  - 播放呈现端（`PreviewSink`）按 `TokenId` 保序，由 `TimerExecutor` 对齐主时钟节律上屏；离线导出端（`ExportSink`）按序送入编码封装，复用同一套前段流水线。

### 3. 音视频架构与 AV Sync
- 音视频按各自独立的 `VideoPipeline`（`RenderPlan` + `FrameGraphExecutor` + `ClipSessionManager`）与 `AudioPipeline`（`AudioTrackDecoder` + `AudioMixer` + `AudioSink`）组织，均经 `core::run_on` 协程治理，每条轨道/片段持有独立的容器读取器，互不争抢游标。
- 播放期通过统一 `IMediaClock` 抽象驱动同步：有真实音频设备输出时，以声卡硬件消费采样数（扣除设备输出延迟）作为主时钟；无音频设备、无音轨或音频回调中断时自动回落到单调墙钟，保证音画同步且不冻屏。

### 4. 全流程可 Cancel
- 控制面通过单调递增的代次（`EpochSource` / `CancelView`）实现零分配、无锁的跨线程取消，并区分两层语义：
  - `stale`（软过期）：用于 Scrub 拖动预览，允许已解出帧上屏；
  - `cancelled`（硬取消）：用于 Seek / Stop / 重建，沿整条流水线（预取 IO、解码、后处理、合成、呈现汇点）快速中断在途工作并归还槽位。

### 5. 声明式草稿（JSON Draft）
- 编辑工程以 JSON 草稿描述画布尺寸、素材列表、多条音视频轨道、片段裁剪、变速、倒放、音量/淡入淡出和变换参数。
- 草稿加载器负责路径解析与时间线构建；结构变化触发增量图重建，变换等渲染参数通过版本号（`EffectParamsVersion`）热更新，不重建整张图。

## 目录结构

```text
MediaFlowEditor/
├── apps/
│   ├── windows_preview/        # Windows 开发预览壳
│   └── macos_preview/          # macOS 开发预览壳
├── src/mediaflow/
│   ├── core/                   # 协程、执行器（含 platform/）、RenderPlan/FrameGraph、run_on、时钟、传输、时间线
│   ├── hal/                    # 硬件抽象接口与 Mock 后端
│   ├── ffmpeg/                 # FFmpeg 容器读写、Muxer、软编解码与重采样封装
│   ├── draft/                  # JSON 草稿解析与时间线加载
│   ├── pipeline/               # ClipDemuxer、预取、ClipDecoder、ClipSessionManager、重排与 SIMD 像素内核
│   ├── editor/                 # MediaFlowEditor、Player、Exporter、Grabber、Probe/Extract、Video/AudioPipeline
│   │   └── ops/                # RenderPlan 算子实现：解码 / 图片 / 归一化 / 转场 / 合成 / 特效
│   └── platform/               # 平台实现：common / windows / apple / macos / ios / android / linux / ohos
├── tests/                      # 单元测试与测试草稿/素材
└── docs/                       # 设计文档与问题追踪（docs/known_issues.md）
```

## 构建与测试

### 依赖
- 支持 **C++20** 的编译器（GCC 13+ / Clang 16+ / MSVC 19.36+）
- **CMake >= 3.25**、**Ninja**
- **FFmpeg** 开发库（可选；启用后支持真实媒体读写与编解码）

### 构建与运行单元测试

```bash
cmake -S . -B build -G Ninja
cmake --build build
ctest --test-dir build --output-on-failure
```

### 构建与运行桌面预览程序（支持 Windows / macOS）

```bash
cmake -S . -B build/preview -G Ninja -DCMAKE_BUILD_TYPE=Release -DMEDIAFLOW_BUILD_DESKTOP_PREVIEW=ON
cmake --build build/preview
```

预览程序支持传入 **草稿 `.json`** 或 **单个音视频素材文件**，并可通过 `--fps` / `--size` 指定输出帧率与窗口尺寸：

```bash
# Windows 基本用法
./build/preview/apps/windows_preview/mediaflow_windows_preview.exe <素材路径|草稿.json> [--fps <n>] [--size <宽x高>]

# macOS 基本用法
./build/preview/apps/macos_preview/mediaflow_macos_preview <素材路径|草稿.json> [--fps <n>] [--size <宽x高>]

# 双轨画中画预览（macOS 同理替换为 mediaflow_macos_preview）
./build/preview/apps/windows_preview/mediaflow_windows_preview.exe tests/data/drafts/02-two-layer-pip.json

# 720p 多轨变速/倒放 + 独立 BGM 音频轨（含淡入淡出）
./build/preview/apps/macos_preview/mediaflow_macos_preview tests/data/drafts/09-preview-reverse-edit-720p.json

# 720p 内嵌音频 MP4 随视频轨同步变速/倒放 + 静音画中画
./build/preview/apps/macos_preview/mediaflow_macos_preview tests/data/drafts/10-preview-video-embedded-audio-720p.json

# 单声道音频素材（clip-c.mp4）1x / 1.5x / 0.75x 倒放 / 1.5x 倒放全场景测试
./build/preview/apps/macos_preview/mediaflow_macos_preview tests/data/drafts/11-preview-clip-c-av.json --fps 30 --size 960x540

# 720p 视频 + 透明 PNG 贴纸叠加（验证 WIC / ImageIO / FFmpeg 静态图片解码与 Alpha 混合）
./build/preview/apps/windows_preview/mediaflow_windows_preview.exe tests/data/drafts/12-preview-image-overlay-720p.json
```

全部示例草稿位于 [`tests/data/drafts/`](tests/data/drafts/)（含 `98-missing-asset.json` / `99-invalid-json.json` 等异常校验用例）。

快捷键：`Space` 播放/暂停、`S` 停止并回到开头、`R` 回到开头、`E` 后台导出 MP4（Windows 预览程序，输出到当前目录 `exports/<文件名>_export.mp4`）、`M` 静音切换、`Left/Right` 后退/前进 1s。

## 开发模式

本项目采用 **SDD（Spec-Driven Development，规格驱动开发）** 与 **TDD（Test-Driven Development，测试驱动开发）** 结合的方式推进——先在 [`openspec/`](openspec/) 与 [`docs/`](docs/) 明确设计契约与边界，再以单元测试（[`tests/unit/`](tests/unit/)）验证实现并保持持续回归。

## 许可证（Dual License）

Copyright © 2026 **Jiang Huan**. All rights reserved.

本项目采用 **GNU AGPLv3 + 商业授权** 双重许可（`AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial`）：

- **开源使用（[`LICENSE`](LICENSE)）**：遵循 **GNU Affero General Public License v3.0 或更高版本**。个人、学习、科研及遵守 AGPLv3 开源义务（含网络/SaaS 服务开源义务）的商业项目均可免费使用。
- **商业闭源授权（[`LICENSE-COMMERCIAL.md`](LICENSE-COMMERCIAL.md)）**：若需将本引擎集成到闭源桌面/移动端应用，或在闭源云端/AI SaaS 服务中提供能力而不按 AGPLv3 开源您的上层代码，需另行获取作者（Jiang Huan）的书面商业授权。

## 相关文档

- 设计文档：[`docs/render_plan_architecture.md`](docs/render_plan_architecture.md)、[`docs/audio_video_pipeline.md`](docs/audio_video_pipeline.md)、[`docs/export.md`](docs/export.md)、[`docs/coroutine_executor.md`](docs/coroutine_executor.md)、[`docs/timeline.md`](docs/timeline.md)、[`docs/scrub.md`](docs/scrub.md)
- 问题盘点与演进记录：[`docs/known_issues.md`](docs/known_issues.md)
