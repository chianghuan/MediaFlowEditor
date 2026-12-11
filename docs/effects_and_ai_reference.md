# 特效、滤镜、转场、抠像与目标追踪架构参考与开源资源选型

本文档汇总 MediaFlowEditor 后续演进 **动态特效资源包、Shader 跨平台编译、滤镜/转场生态、抠像（Chroma Key / AI Matting）与目标追踪（Motion Tracking）** 的架构建议、跨平台隔离原则及开源资源库选型，作为后续制定详细技术方案的输入依据。

---

## 1. 当前工程内已有 Effect 积木盘点

| 组件 | 路径 | 当前状态 | 能力 |
|---|---|---|---|
| `CompositorStage` | `src/mediaflow/pipeline/compositor_stage.hpp` | 已接入 `VideoFlow` | 多轨图层叠加、2D 变换（平移/缩放/旋转）、透明度、混合模式（`source_over` / `add` / `multiply`） |
| `TransformStage` | `src/mediaflow/pipeline/transform_stage.hpp` | 已接入 `VideoFlow` | 2D 缩放 / 旋转 / 水平翻转（当前用于展示朝向归一化） |
| `VideoEffectStage` | `src/mediaflow/pipeline/video_effect_stage.hpp` | 已实现（未接入 `VideoFlow`） | 3D LUT 调色滤镜 + 透明度（`rgba8`） |
| `TransitionStage` | `src/mediaflow/pipeline/transition_stage.hpp` | 已实现（未接入 `VideoFlow`） | 双片段转场混合 |
| `IAudioEffect` | `src/mediaflow/hal/audio_effect.hpp` | HAL 抽象与 Mock | 音频效果器接口 |

---

## 2. 动态特效资源包与脚本架构

### 2.1 三层解耦（脚本只做编排，不直接画像素）

一个动态特效包（`EffectBundle`）建议拆为三层：

1. **声明式渲染图（Render Graph JSON）**：描述 Pass 列表、纹理输入输出、中间缓冲与混合模式。
2. **像素算子（内置算子 / 自定义 Shader）**：重计算全部由原生 C++/SIMD 或 GPU Shader 完成。
3. **轻量脚本（Script）**：每帧只执行一次（微秒级），根据 `clip_time / duration / canvas_size / user_params / audio_beat` 计算各 Pass 的 `uniform`、变换矩阵和开关。

> **确定性契约（匹配 Scrub / Seek / 倒放 / 预览与导出一致）**：
> 脚本接口优先设计为纯函数 `eval(clip_time, duration, params, env) -> PassCommands`。
> 若特效确需跨帧状态（如粒子、残影），必须由引擎在 `epoch` 变化 / Seek / 方向切换时显式触发 `on_reset(seed)`。

### 2.2 脚本引擎选型对比（C++20 跨平台）

| 引擎 | 体积 | 每帧调用开销 | 沙箱与熔断 | 建议 |
|---|---|---|---|---|
| **Lua 5.4 / Luau** | ~200 KB | 极低（微秒级） | 极易做指令数超时熔断；Luau 原生强沙箱 + 类型检查 | **首选**，音视频/游戏行业事实标准 |
| **QuickJS** | ~600 KB | 低（十几微秒） | 支持中断回调与内存上限 | 若特效团队偏前端/JS 生态可选 |
| **WASM（Wasm3 / Wasmtime）** | 较大 | 极低 | 最强隔离 | 适合未来重逻辑插件体系，纯参数编排偏重 |

### 2.3 旧版本兼容线上新特效的 5 条核心机制

1. **原子能力正交化**：90% 线上新特效是已有原子能力（多 Pass、Shader、LUT、遮罩、变换、曲线、脚本编排）的重新组合，旧客户端直接运行。
2. **能力协商（`required_capabilities` + 服务端分流）**：
   - 资源包 `manifest.json` 显式声明 `schema_version`、`host_api_version`、`required_capabilities`（如 `["shader.frag_v1", "script.lua_v1"]`）与 `optional_capabilities`（如 `["ai.person_mask"]`）；
   - 客户端拉取素材列表时上报本地 `capabilities`，服务端直接下发兼容包。
3. **包内多档位回退（Variants）+ 运行时特性检测**：
   - 同一资源包可内建高配/降级多 Variant，按能力优先级命中；
   - 脚本支持 `host.has_capability("xxx")` 做运行时降级分支；
   - 未知 JSON 字段按 **Forward-compatible** 忽略并原样保留（Round-trip 不丢数据，防止旧版保存草稿抹掉新版参数）。
4. **Host API 强版本化**：脚本绝不直接绑定 C++ 内部类，只通过薄而稳定的 Host API 表交互；严格遵守**只增不删、不改旧签名**。
5. **沙箱与故障隔离**：禁用文件/网络/OS 库，强制单次 `eval()` 指令数/时间熔断（如 1ms）与内存上限；异常特效自动降级为透传并通过 `editor.warnings()` / `TrackFailureSink` 上报，不拖垮播放管线。

---

## 3. ISF 规范与跨 Metal / Vulkan Shader 编译链路

### 3.1 ISF（Interactive Shader Format）定位

ISF 是一套开源规范，通过在 `.fs`（Fragment Shader）文件顶部嵌入 `/* { JSON } */` 元数据块，声明输入纹理（单轨滤镜 / 双轨转场）、参数名/类型/默认值/上下限（可直接自动生成 UI 滑杆）以及多 Pass 临时缓冲。可直接借鉴或兼容其子集作为 `EffectBundle` 的 Shader 规范。

### 3.2 一套 Shader 兼容 Metal / Vulkan / D3D12 / GLES 的标准链路

```text
1 份源 Shader（ISF / GLSL）
        │  轻量预处理（~200-300 行 C++：解析 JSON、展开宏、生成 std140 UBO 与 binding）
        ▼
   GLSL 450（Vulkan 规范）
        │  glslang / shaderc（建议在打包期/服务端离线编译）
        ▼
     SPIR-V（平台无关字节码）
      ├──► Vulkan：原生直接加载
      ├──► Metal (macOS/iOS)：SPIRV-Cross 转 MSL → MTLDevice 编译并按哈希缓存
      └──► D3D12 / GLES：SPIRV-Cross 转 HLSL / GLSL ES
```

> 若引入 **Google Filament**，其离线编译器 `matc` 可将 1 份 `.mat` 一次性编成内含 Metal / Vulkan / OpenGL 字节码的 `.filamat`，服务端预编后客户端零编译负担。

### 3.3 现成开源编译/转译工具清单

| 工具 / 库 | 维护方 | 开源协议 | 作用 |
|---|---|---|---|
| **glslang** / **shaderc** | Khronos / Google | Apache-2.0 / BSD | GLSL → SPIR-V 编译 |
| **SPIRV-Cross** | Khronos | Apache-2.0 | SPIR-V → MSL (Metal) / HLSL (D3D12) / GLSL ES 转译 + Uniform/Binding 反射 |
| **Naga** | wgpu 社区 | Apache-2.0 / MIT | WGSL / GLSL / SPIR-V 互转 Metal / Vulkan / HLSL |
| **Filament `matc`** | Google | Apache-2.0 | `.mat` → 跨平台 `.filamat` 材质包 |

### 3.4 跨 Metal / Vulkan 预处理层需统一屏蔽的 3 个差异

1. **UV Y 轴方向**：OpenGL/ISF 原点左下角，Metal/Vulkan 原点左上角；在引擎注入的公共头中按后端统一翻转 `v`。
2. **Uniform 布局（`std140` UBO）**：根据参数声明自动打包为 `layout(std140, binding = 0) uniform Params`，纹理从 `binding = 1` 顺序编号，两端内存布局严格一致。
3. **纹理与采样器**：源 GLSL 写标准 `sampler2D`，`SPIRV-Cross` 转 Metal 时自动拆成 `texture2d` + `sampler` 对。

---

## 4. 社区现成特效 / 转场 / 滤镜资源库

| 资源库 | 协议 | 内容与用途 | 地址 |
|---|---|---|---|
| **ISF 在线社区与编辑器** | 开放规范（各文件独立标注） | 浏览器实时预览、调滑杆、下载 `.fs` 滤镜/转场/视觉发生器 | https://editor.isf.video |
| **ISF 官方基础滤镜库** | 开源（Vidvox） | 上百个常用滤镜、模糊、色彩、变形、转场源码 | https://github.com/mrRay/ISF_Files |
| **GL Transitions** | **MIT** | 60+ 高质量开源视频转场，统一 `vec4 transition(vec2 uv)` + `progress` 接口 | https://gl-transitions.com/gallery <br> https://github.com/gl-transitions/gl-transitions |
| **Shadertoy** | 各作品独立（注意 CC-BY-NC，商用需逐个核查） | 海量 2D/3D 创意特效、故障风、光效、扭曲、粒子灵感与源码 | https://www.shadertoy.com |
| **HaldCLUT / `.cube` 3D LUT** | 开源 | 经典胶片模拟调色 LUT，可转 `.cube` 直接接入现有 `VideoEffectStage` | https://github.com/cedeber/hald-clut |
| **OpenFX (OFX)** | BSD | DaVinci Resolve / Nuke 桌面专业插件标准（偏桌面专业路线，轻量/移动端偏重） | https://openeffects.org |
| **商业 Effect SDK** | 商业授权 | 若需海量潮流贴纸、美颜、3D 道具等运营级素材库，可通过 `BackendRegistry` 封装接入（如火山引擎/优图/相芯等） | — |

---

## 5. 抠像（Chroma Key & AI Matting）方案与开源算法

### 5.1 架构落点与图像处理关键点

- **挂载位置**：必须是 **Per-Track（单轨）Stage**，位于 `CompositorStage` 之前，允许多轨并行抠像。
  - **Chroma Key（绿幕/蓝幕）**：纯数学无状态（YCbCr 色度距离 + 软阈值羽化 + **Spill Suppression 溢色抑制**），CPU SIMD 即可 1080p 实时；跨平台无差异，适合 P0 优先落地，跑通整条 Alpha 合成与参数快照链路。
  - **AI 人像/主体抠像**：**必须放在 `TransformStage` 之后**（旋转/翻转归一化后再推理，避免竖拍画面未转正导致模型精度暴跌）。
- **Alpha 语义与内部拆分**：
  - 全链路严格统一 `Straight` vs `Premultiplied Alpha` 与 `CompositorStage::BlendMode::source_over`；
  - Stage 内部按 **`生成 R8 Mask → Mask 后处理（腐蚀/膨胀/羽化） → 溢色抑制 & 写回 Alpha`** 拆解，便于后续扩展多蒙版与迁移 GPU。
- **AI 性能与剪辑交互**：
  - **低分推理 + 原图 Fast Guided Filter 引导上采样**（256~512 边长推理，速度提升 5~10 倍且发丝清晰）；
  - 复用 `token.scrub.active`（Scrub 降精度/快路径）与 `OutputKind::export_`（导出全精度）；
  - 复杂长片段可采用**后台预分析 + 本地 Mask 缓存**。

### 5.2 平台差异隔离（macOS 支持 / Windows 暂不支持时）

沿用项目现有的 `HAL + BackendRegistry` 隔离模式（核心层零 `#ifdef`）：

1. `BackendKind` 新增 `matting`，在 `src/mediaflow/hal/matting.hpp` 定义纯跨平台 `IMattingBackend`；
2. `platform/apple/` 实现基于 Apple `Vision.framework` 的后端（仅 Apple CMake 链接）；
3. 上层 UI 通过 `backends().available(BackendKind::matting)` 做运行时能力发现；
4. **跨平台草稿降级**：`draft/` 始终无损解析并保留抠像配置；无可用后端时，预览跳过挂载 `MattingStage` 透传原画面并写入 `editor.warnings()`，导出支持 Strict 模式明确报错；
5. `hal/mock/` 提供 `MockMattingBackend` 保证 Windows/Linux CI 全链路覆盖；未来 Windows 接入 `ONNX Runtime + DirectML` 只需注册后端，核心层零改动。

### 5.3 开源 Matting 算法与协议对比

| 算法 / 项目 | 适用场景 | 协议 | 特点与剪辑适配度 | 地址 |
|---|---|---|---|---|
| **Apple Vision** | macOS / iOS 人像 & 通用前景 | 系统自带 | `VNGeneratePersonSegmentationRequest` / `VNGenerateForegroundInstanceMaskRequest`，零包体、直跑 Neural Engine | Apple SDK |
| **MODNet** | 跨平台人像 Matting | **Apache-2.0** | **无状态单帧推理**，天然适配 Scrub / Seek / 倒放，ONNX ~25MB，商用友好 | https://github.com/ZHKKKe/MODNet |
| **PP-MattingV2 / PP-HumanSegV2** | 跨平台人像 Matting | **Apache-2.0** | 无 Trimap 端到端，提供轻量与高精度版本，易导 ONNX | https://github.com/PaddlePaddle/PaddleSeg |
| **RVM (Robust Video Matting)** | 视频人像（时序稳） | **GPL-3.0**（商用闭源注意） | MobileNetV3 版极快、边缘不闪烁；有循环隐状态，Scrub/倒放需按 `epoch` 重置 | https://github.com/PeterL1n/RobustVideoMatting |
| **MediaPipe Selfie Segmentation** | 极速人像粗分割 | **Apache-2.0** | 几毫秒级，适合低端机或 Scrub 预览降级 | https://github.com/google-ai-edge/mediapipe |
| **BiRefNet**（含 `_lite`） | 通用前景主体 | **MIT** | 开源综合精度顶尖，算力较重，适合导出或后台预分析 | https://github.com/ZhengPeng7/BiRefNet |
| **IS-Net (DIS)** | 通用前景主体 | **Apache-2.0** | 高精度通用主体抠像，ONNX 生态完善 | https://github.com/xuebinqin/DIS |
| **SAM 2** | 任意物体点选 + 追踪抠像 | **Apache-2.0** | 支持点选/框选跨帧 Mask 追踪，适合后台预分析生成 Mask 缓存 | https://github.com/facebookresearch/sam2 |

> **协议避坑**：接入前需同时核对**代码仓库 License 与预训练权重 License**（例如 `RMBG-2.0` 等热门权重为 `CC-BY-NC` 非商用，严禁直接用于闭源商业版）。

---

## 6. 目标追踪（Motion Tracking）方案与开源算法

### 6.1 架构本质：离线预分析 → 关键帧轨迹

与实时抠像不同，剪辑软件里的目标追踪（贴纸跟随、局部打码、文字跟踪、防抖）属于**离线预分析任务**：

1. 复用现有离线顺序解码能力（`MediaStreamReader` + 解码器），从用户框选/点选帧分别**正向 + 反向双向追踪**；
2. 产出标准化关键帧曲线 `TrackMotionCurve`（`timestamp_ns -> {x, y, width, height, rotation, confidence}`）写入草稿；
3. **播放、Scrub、倒放与导出零推理开销**，直接按时间戳插值驱动 `Transform` / `Compositor`，且天然跨平台兼容。

### 6.2 开源目标追踪算法与协议对比

| 算法 / 项目 | 类型 | 协议 | 特点与建议 | 地址 |
|---|---|---|---|---|
| **OpenCV `VitTrack` / `NanoTrack`** | 单目标框追踪 | **Apache-2.0** | 极轻量深度追踪（ONNX 仅 **1~3 MB**），CPU 可达 50~100fps，抗形变/旋转远超传统 KCF，**跨平台默认首选** | https://github.com/opencv/opencv |
| **OpenCV `CSRT` / `KCF`** | 单目标框追踪 | **Apache-2.0** | 纯传统算法、零模型依赖；遮挡恢复弱于 `NanoTrack` | https://github.com/opencv/opencv |
| **MixFormer / MixFormerV2** | 高精度单目标框追踪 | **MIT** | 抗快速运动与短时遮挡强，可导 ONNX | https://github.com/MCG-NJU/MixFormer |
| **OpenCV 光流（`PyrLK`）+ Homography** | 2D 点 / 平面追踪 | **Apache-2.0** | 零模型极速，适合画面防抖与平面贴图替换 | https://github.com/opencv/opencv |
| **CoTracker (Meta)** | 任意多点长时追踪 | **Apache-2.0** | 可同时追踪多点求解平移+缩放+旋转，抗短暂完全遮挡，专业级点追踪 | https://github.com/facebookresearch/co-tracker |
| **SAM 2 (Meta)** | 像素级轮廓追踪 | **Apache-2.0** | 框选/点选同时输出动态 Mask，一步完成追踪 + 局部调色/打码 | https://github.com/facebookresearch/sam2 |
| **ByteTrack** | 多目标 ID 追踪 | **MIT** | 配合检测器（YOLOX/RT-DETR）实现多人自动追踪与分别打码 | https://github.com/ifzhang/ByteTrack |
| **Apple Vision** | macOS / iOS 原生 | 系统自带 | `VNTrackObjectRequest` / `VNTrackRectangleRequest`，零第三方依赖 | Apple SDK |

---

## 7. 音频 AI 与处理算法选型（STT / TTS / 变声 / 仿声 / 降噪与分离）

### 7.1 架构落点：实时 `IAudioEffect` vs 离线分析/生成

在 `MediaFlowEditor` 的音频架构中，音频能力应严格按实时性分为两类：

1. **实时效果器（实现 `hal::IAudioEffect`，挂入 `AudioFlow` 轨道链）**：
   - 包括基础变声（音高/共振峰调节）、变速不变调、实时人声降噪、EQ / 压缩 / 混响；
   - 要求固定帧块、无阻塞、低延迟，播放与导出共享同一条 `AudioFlow` 确定性执行。
2. **离线分析 / 生成任务（独立于播放热路径，产出字幕或新音频素材）**：
   - **STT + VAD**：复用 `MediaStreamReader` 解码音轨，离线产出词级时间戳字幕轨（SubtitleTrack）或静音剪除区间；
   - **TTS / 仿声 / AI 变声 / 人声分离**：离线生成新的音频文件（WAV / AAC）作为普通 Clip 挂入音频轨，播放、Scrub、倒放与导出零推理开销，天然跨平台。

### 7.2 语音转字幕 / 端点检测（STT / ASR / VAD）

| 项目 | 协议 | 特点与部署方式 | 地址 |
|---|---|---|---|
| **sherpa-onnx** | **Apache-2.0** | 纯 C++ ONNX Runtime 跨平台部署框架，一站式集成 **SenseVoice / Paraformer / Zipformer / Whisper / VAD / TTS**，中文与中英混排极强，桌面/移动端极轻 | https://github.com/k2-fsa/sherpa-onnx |
| **whisper.cpp** | **MIT** | 纯 C/C++ 零依赖，支持 Apple CoreML / Metal / CUDA / Vulkan 加速，多语种强，支持词级时间戳 | https://github.com/ggml-org/whisper.cpp |
| **FunASR / SenseVoice** | **MIT** | 阿里通义开源，中文识别精度与速度顶尖，自带标点、VAD、词级时间戳与情感识别（可经 `sherpa-onnx` C++ 离线部署） | https://github.com/modelscope/FunASR |
| **Silero VAD** | **MIT** | ~2 MB ONNX 极速人声活动检测，用于“一键剪除气口/静音片段”与长音频 STT 切分 | https://github.com/snakers4/silero-vad |

### 7.3 文本转语音（TTS）与零样本仿声（Voice Cloning）

| 项目 | 协议 | 特点与建议 | 地址 |
|---|---|---|---|
| **CosyVoice / CosyVoice 2** | **Apache-2.0** | 阿里通义开源，支持 **3 秒零样本仿声**、跨语种克隆、自然语速与情感指令控制，中文拟真度顶尖 | https://github.com/FunAudioLLM/CosyVoice |
| **F5-TTS** | **MIT** | Flow Matching 架构，中英文零样本仿声自然度高，商用协议极友好 | https://github.com/SWivid/F5-TTS |
| **GPT-SoVITS** | **MIT** | 5 秒少样本/零样本声音克隆与跨语种 TTS，社区生态极繁荣 | https://github.com/RVC-Boss/GPT-SoVITS |
| **OpenVoice** | **MIT** | 轻量级零样本跨语种音色克隆与风格迁移，推理开销低，适合端侧/轻量服务端 | https://github.com/myshell-ai/OpenVoice |
| **Kokoro-82M** | **Apache-2.0** | 仅 82M 参数的超轻量高质量 TTS，支持 ONNX 端侧高速离线合成（可经 `sherpa-onnx` 接入） | https://github.com/hexgrad/kokoro |
| **Piper TTS** | **MIT** | 极轻纯 CPU ONNX 离线 TTS，适合低算力完全本地化场景 | https://github.com/rhasspy/piper |

> **协议避坑**：部分热门开源 TTS（如 `ChatTTS` 权重为 `CC-BY-NC-4.0`、`XTTS-v2` 为 Coqui CPML 非商用许可）禁止直接商用，选型时务必核查模型权重协议。

### 7.4 变声（实时 DSP 变声 & AI 音色转换 VC）

| 类型 | 项目 | 协议 | 特点与建议 | 地址 |
|---|---|---|---|---|
| 实时 DSP | **Signalsmith Stretch** | **MIT** | 纯 C++ 头文件库，高质量音高/时长伸缩，商用零负担，极易封装为 `hal::IAudioEffect` | https://github.com/Signalsmith-Audio/signalsmith-stretch |
| 实时 DSP | **SoundTouch** | **LGPL-2.1** | 经典 C++ 变速不变调 / 变调不变速库，适合基础变声（大叔/萝莉/花栗鼠）与变速音频 | https://codeberg.org/soundtouch/soundtouch |
| 实时 DSP | **Rubber Band** | **GPL-2.0 / 商业双协议** | 专业级音高伸缩 + 共振峰保持（Formant Preservation），人声变调自然度高 | https://github.com/breakfastquay/rubberband |
| AI 变声 | **RVC** | **MIT** | 社区最流行的高拟真 AI 语音/歌声转换方案，支持低延迟实时变声与离线渲染 | https://github.com/RVC-Boss/Retrieval-based-Voice-Conversion-WebUI |
| AI 变声 | **Seed-VC** | **GPL-3.0**（商用闭源注意） | 零样本语音/歌声转换，无需提前训练目标说话人，支持流式实时变声 | https://github.com/Plachtaa/seed-vc |

### 7.5 音频降噪与人声/伴奏分离（剪辑高频刚需）

| 能力 | 项目 | 协议 | 特点与建议 | 地址 |
|---|---|---|---|---|
| 实时降噪 | **RNNoise** | **BSD-3-Clause** | 纯 C、极小零依赖、实时语音降噪，可直接封装为 `hal::IAudioEffect` | https://github.com/xiph/rnnoise |
| 实时降噪 | **DeepFilterNet** | **MIT / Apache-2.0** | 48kHz 全频带实时语音降噪，效果远超 RNNoise，支持端侧 ONNX / C FFI | https://github.com/Rikorose/DeepFilterNet |
| 人声/伴奏分离 | **Demucs (Meta)** | **MIT** | 开源界顶尖的 4 轨分离（人声/鼓/贝斯/其他），适合离线“提取人声/消原唱” | https://github.com/facebookresearch/demucs |
| 人声/去混响 | **audio-separator (UVR5)** | **MIT** | 汇总 MDX-Net / BS-Roformer 等开源 ONNX 人声分离与去混响模型 | https://github.com/nomadkaraoke/python-audio-separator |

### 7.6 音频能力落地建议
- **纯端侧轻量组合（零 Python、纯 C++ ONNX）**：`sherpa-onnx`（一站式吃掉中文 STT + Silero VAD + 轻量 TTS）+ `Signalsmith Stretch`（实时变声/变速）+ `DeepFilterNet` / `RNNoise`（实时降噪），全部 Apache-2.0 / MIT / BSD，商用无忧。
- **高拟真仿声 / 复杂人声分离**：`CosyVoice 2` / `F5-TTS`（仿声）与 `Demucs`（分离）算力偏重，建议以**离线异步任务**（桌面高端 GPU 本地跑，或服务端 API 统一托管）形态接入，生成标准音频素材挂入时间线。

---

## 8. AI 推理引擎选型

### 8.1 主流跨平台开源推理机对比

| 推理引擎 | 协议 | 跨平台硬件加速 | 包体增量 | 定位与优缺点 | 地址 |
|---|---|---|---|---|---|
| **ONNX Runtime**（**桌面跨平台主力首选**） | **MIT** | Win: **DirectML**（通吃 N/A/I 卡，免装 CUDA）/ CUDA<br>macOS/iOS: **CoreML EP**（ANE/GPU）<br>Android: NNAPI / XNNPACK | 中（~15–30 MB） | 生态最全：MODNet、PP-MattingV2、NanoTrack、sherpa-onnx、Silero VAD、DeepFilterNet 均有现成 `.onnx`；一套 C++ API 通吃视觉与音频 | https://github.com/microsoft/onnxruntime |
| **MNN**（阿里） | **Apache-2.0** | Metal / Vulkan / OpenCL / ARM NEON / CUDA | **小**（~2–5 MB） | 端侧性能与包体控制极佳，适合移动端或包体敏感场景；少数新算子转 `.mnn` 适配成本略高于 ONNX | https://github.com/alibaba/MNN |
| **NCNN**（腾讯） | **BSD-3-Clause** | **Vulkan** / ARM NEON | **极小**（~1–2 MB） | 纯 C++ 零依赖，CNN 小模型（追踪、检测、轻量分割）极快；对动态 shape / 音频 / 大 Transformer 支持弱于 ORT | https://github.com/Tencent/ncnn |
| **GGML**（`whisper.cpp` 底座） | **MIT** | Metal / Vulkan / CUDA / CPU | **极小** | 语音 STT（Whisper）及量化大模型专项，原生支持 FP16 / Q8 / Q4 量化与 Metal 加速 | https://github.com/ggml-org/ggml |
| **Apple CoreML / Vision** | 系统自带 | Apple Neural Engine / Metal | **0 MB** | macOS/iOS 功耗与速度最优，通过 `BackendRegistry` 作为 Apple 专属后端挂接 | Apple SDK |

### 8.2 推荐组合
- **桌面默认底座**：**ONNX Runtime（MIT）**（Windows DirectML EP + macOS CoreML EP + CPU 兜底），统一服务视觉与音频模型；
- **Apple 零包体特化**：人像抠像、框追踪等系统原生能力在 `platform/apple/` 优先注册 `Vision.framework` 后端；
- **移动端包体敏感场景**：保持 `hal` 接口不变，在移动端按需增挂 **MNN** / **CoreML** 后端。

---

## 9. 推荐演进路线摘要

1. **近期（CPU 阶段即可出效果）**：
   - 将已有 `VideoEffectStage`（补 `.cube` 3D LUT 解析）与 `TransitionStage` 接入 `VideoFlow`；
   - 实现跨平台 CPU SIMD **Chroma Key（绿幕抠像）**，跑通全链路 Alpha 合成与参数快照；
   - 音频侧可率先通过 `hal::IAudioEffect` 接入 `Signalsmith Stretch`（变声/变速）与 `RNNoise` / `DeepFilterNet`（降噪）；
   - （可选）接入 `MediaStreamReader` 离线分析通道 + `NanoTrack` / Apple `Vision` 落地目标追踪，或 `sherpa-onnx` 落地离线 STT 自动字幕与 VAD 剪气口。
2. **中期（GPU 渲染基础设施就绪后）**：
   - 搭建 **ISF 风格 Shader 包 + `glslang` / `SPIRV-Cross`（或 Filament `matc`）** 跨 Metal/Vulkan 渲染管线；
   - 接入 **GL Transitions** 与 **ISF** 开源滤镜/转场生态；
   - 引入 **Lua / Luau** 轻量脚本编排与 `capabilities` 能力协商，支撑线上动态下发新特效并保持旧版本向后兼容。
3. **进阶（AI 能力扩展）**：
   - 视觉侧通过 `BackendKind::matting` 接入 **macOS Vision** 与 **跨平台 ONNX Runtime（MODNet / PP-MattingV2）** + Guided Filter 引导上采样；高精度通用主体/点选抠像（BiRefNet / SAM 2）走后台预分析 + 本地 Mask 缓存；
   - 音频侧接入离线 **CosyVoice 2 / F5-TTS**（仿声/配音）与 **Demucs**（人声伴奏分离），生成音频素材轨接入时间线。
