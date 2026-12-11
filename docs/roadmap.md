# MediaFlowEditor 演进路线图：Agent-Native 音视频与特效引擎

> **愿景**：打造一套 **视频 + 音频 + 特效** 三位一体的 **Agent-Native 跨平台 NLE 引擎与 CLI 工具链**——不仅让 AI Agent 能看、能听、能编排剪辑和导出成片，还能基于用户素材自主创作、校验并生产可跨端复用的特效与转场资产。

---

## 1. 架构与产品定位判断

这条路线具备极高的工程内聚度与差异化优势：

1. **先打牢“真实素材正确性”再发 MVP CLI**：优先解决手机竖拍旋转、HDR→SDR、复杂封装容错与基础音频质量，避免 MVP 在真实 iPhone/安卓素材上翻车。
2. **先交付 `mediaflow-cli` MVP 建立真实反馈闭环**：当前引擎已具备 `probe`、抽帧/网格拼图/关键帧扫描、音频提取、声明式草稿加载、多轨剪辑与离线导出，封装为无头 CLI 后即可立刻让 AI Agent 跑通完整的“感知 → 编排 → 自检 → 导出”闭环。
3. **把特效做成「独立渲染组件 + 特效生产 CLI」**：以声明式特效描述模型 JSON + 多目标 Shader（Fat Bundle / SPIR-V）为契约，让 AI Agent 能够根据用户素材**生成 → 编译校验 → 渲染预览图自检 → 迭代修正 → 打包发布**特效与转场，形成持续增长的资产飞轮。
4. **音视频与特效统一在 Agent-Native 协议之下**：所有 CLI 子命令统一采用结构化 JSON 输出、明确字段级校验错误码与无头视觉/听觉反馈（Contact Sheet / 音频波形与静音点），天然适配大模型工具调用。

---

## 2. 现有能力盘点（Baseline）

目前引擎底层骨架与基础能力已落地并通过完整单元测试：

- **核心运行时**：C++20 无栈协程、线程池 + 轨道独立 Strand、`TokenAdmission` 背压、硬件主时钟 AV Sync、代次全流程可 Cancel、`KeyframeIndex` 同 GOP 正向免 Seek/Flush 续解。
- **形态与资源复用**：`MediaFlowEditor` 统一承载 `player()` / `exporter()` / `grabber()` 三个稳定控制门面，支持 `clone()` 并发与 `retarget` 原位热复用。
- **感知与剪辑能力**：`probe_media`、单素材与时间线抽帧/网格拼图/关键帧扫描、`extract_audio`（WAV/M4A）、静态图片轨（WIC / ImageIO / FFmpeg）、多轨变速/倒放/画中画/透明叠加、MP4/M4A/WAV 原子落盘导出。
- **跨平台格局**：核心层零平台依赖；已具备 Windows / macOS 预览与原生后端（WIC / WASAPI / VideoToolbox / ImageIO / CoreAudio），并已预留 iOS / Android / Linux / 鸿蒙（OHOS）平台位。

---

## 3. 分阶段演进路线图

```mermaid
flowchart LR
    M1["Milestone 1\n基础正确性与真实素材兼容"] --> M2["Milestone 2\nAgent CLI MVP\n(视频 + 基础音频)"]
    M2 --> M3["Milestone 3\nGPU 渲染 + 独立 Effect 组件\n+ 特效生产 CLI"]
    M3 --> M4["Milestone 4\n专业音频 CLI 与 NLE 核心补齐"]
    M4 --> M5["Milestone 5\n全平台硬编硬解与资产飞轮"]
```

### Milestone 1：基础正确性与真实素材兼容（P0，当前优先）

目标：确保引擎面对真实手机拍摄、录屏、网盘素材时画面方向、色彩、时序与基础音质完全可靠。

- [x] **视频旋转元数据（`rotation_cw`）全链路自动纠偏**：解码/合成链路自动按容器 Display Matrix（90°/180°/270°、镜像翻转与老式 `rotate` 标签兜底）及 SAR 归一化到展示坐标系，确保手机竖拍视频在预览、抽帧、导出中方向一致（详见 [docs/display_orientation_design.md](display_orientation_design.md)）。
- [ ] **HDR（10-bit HLG / PQ）→ SDR 基础色调映射兜底**：确保 iPhone/安卓默认拍摄的 10-bit HDR 素材导入后不报错、不发灰偏色。
- [ ] **复杂封装与 VFR 容错加固**：建立真实脏素材测试集，覆盖手机录屏 VFR（变帧率）、复杂 Edit List、音频 priming 偏移与坏帧恢复。
- [ ] **基础构图能力补齐**：单片段裁剪（Crop）、水平/垂直镜像翻转（Flip）、片段级 `FillMode` 适配。
- [ ] **草稿强校验器（Draft Validator）**：对草稿 JSON 提供清晰的路径/字段级错误定位（便于后续 CLI 直接返回给 AI Agent 自修复）。

---

### Milestone 2：`mediaflow-cli` MVP（面向 AI Agent 的无头剪辑闭环）

目标：在 Linux / macOS / Windows 无头环境下提供一套开箱即用、结构化输入输出的命令行工具，让 AI Agent 能够独立完成素材理解、粗剪编排、视觉自检与成片导出。

- [ ] **统一 CLI 协议规范**：
  - 统一 `--json` 结构化输出（进度以 JSON Lines 流式输出，退出码与错误码标准化）；
  - 版本化 `draft.schema.json` 供 Agent 严格生成和校验草稿。
- [ ] **核心子命令集（MVP）**：
  - `mediaflow probe <file>`：输出视频/音频/图片完整元数据（含 `rotation_cw`、展示宽高、帧率、编码、音轨参数）。
  - `mediaflow inspect-video <file|draft.json>`：支持单帧抽图、时间区间批量抽帧、Contact Sheet 网格拼图、全关键帧扫描（`exact` / `nearest_keyframe`）。
  - `mediaflow extract-audio <file|draft.json>`：快速导出 WAV（默认 16kHz 单声道供 ASR/Whisper 识别）或 M4A。
  - `mediaflow validate <draft.json>`：离线校验草稿结构、素材可达性与时间线合法性，输出字段级诊断。
  - `mediaflow export <draft.json> -o <out.mp4>`：离线渲染导出（支持分辨率、FPS、画质档位、纯音频导出与结构化进度）。
- [ ] **基础音频感知子命令（MVP 延伸）**：
  - `mediaflow audio analyze <file>`：输出音频波形峰值包络（Waveform Peaks）、响度（LUFS / Peak）与静音段区间（Silence Detection），让 Agent 能基于“气口/停顿/节拍”做自动粗剪。

---

### Milestone 3：GPU 渲染管线 + 独立 Effect 组件 + 特效生产 CLI（核心差异化）

目标：将合成阶段升级为跨平台 GPU 渲染，解耦出独立的 **Effect 组件** 与 **AI 特效生产工具链**，实现“用户提供素材 → AI 创作/自检特效与转场 → 打包下发全端复用”。

- [ ] **GPU 渲染基础设施（详见 [docs/platform_acceleration.md](platform_acceleration.md)）**：
  - `DedicatedThreadExecutor` 固定渲染线程亲和；
  - 跨平台 GPU Backend（YUV 平面直传 `R8`/`RG8`、GPU 色转与多轨合成、导出端 GPU `RGBA→NV12` 回读、无 GPU 环境自动回落 CPU）。
- [ ] **独立 Effect 组件（挂入 `RenderGraphEvaluator`）**：
  - 宿主注入 `IGpuContext` 原生句柄（同流水线强共享 Context，跨 `clone()` 独立，兼容 `retarget` 原位复用）；
  - 统一输入契约：**声明式特效描述模型 JSON**（版本号增量更新）+ **`pts`** + **当前时刻全部轨道画面 `GpuTexture` 输入**；
  - 支持基础混合模式（Blend Mode）、蒙版（Mask）、3D LUT（`.cube`）、滤镜、转场（Transitions）、贴纸与多 Pass Shader 节点图。
- [ ] **AI 特效生产 CLI（`mediaflow-effect`）**：
  - 定义标准化的 **特效资产包规范（`.mfx`）**：`manifest.json` + 通用贴图/LUT/素材 + 多目标 Shader（单包内含 `spv` / `msl` / `gles3` Fat Bundle，全 6 端共用同一份包）；
  - `effect compile / validate`：离线编译与语法/契约校验（GLSL/WGSL → SPIR-V / MSL / GLSL ES），返回精确编译报错行号供 AI 迭代修复；
  - `effect preview`：输入用户素材或标准测试图，无头渲染特效/转场预览 Contact Sheet 或短片，让 AI Agent 视觉验收效果；
  - `effect pack`：一键打包为可网上下发、跨端即插即用的标准特效包。

---

### Milestone 4：专业音频处理 CLI 与 NLE 核心能力补齐

目标：补全专业剪辑与口播/短视频生产中最关键的音频处理、文字字幕与动画能力。

- [ ] **音频专业处理与独立音频 CLI（`mediaflow audio ...`）**：
  - **变速不变调（Time-Stretch / Pitch Preservation）**：支持 0.5x~2.0x 口播加速不变音调；
  - **响度归一化（LUFS Normalize）、软限幅防爆音（Limiter）、背景音乐自动闪避（Audio Ducking）**；
  - 混音热路径 SIMD / `vDSP` 向量化加速（保持预览与离线导出确定性一致）；
  - 独立音频处理 CLI 命令（裁剪、拼接、混音、变速不变调、响度标准化、降噪/人声分离插件钩子）。
- [ ] **文字与字幕轨（Text / Subtitles）**：
  - 支持 SRT / ASS 字幕导入与声明式文字片段；
  - 字体加载（含 CJK）、排版换行、描边/阴影/背景框与时间轴对齐。
- [ ] **通用关键帧动画系统（Keyframes & Easing）**：
  - 支持位置、缩放、旋转、透明度、裁剪、音量与特效参数随时间插值（线性 / 贝塞尔缓动，覆盖图文 Ken Burns 推拉与动态转场）。

---

### Milestone 5：全平台原生硬件落地、高阶 NLE 与持续资产沉淀

目标：完善全 6 端性能与功耗表现，沉淀可持续扩充的特效/转场/音频模板资产库。

- [ ] **全平台硬件编解码与零拷贝**：
  - 硬件视频编码器（Apple VideoToolbox、Windows MF/NVENC、Android MediaCodec、鸿蒙 AVCodec Kit、Linux VA-API/NVENC）；
  - 硬件解码全平台补齐与 `ExternalTexture` 零拷贝导入（`CVPixelBuffer` / `AHardwareBuffer` / `OH_NativeBuffer` / D3D-Vulkan）。
- [ ] **移动端与鸿蒙原生音频/渲染后端**：
  - 补全 iOS（AudioUnit / Metal）、Android（AAudio / Vulkan-GLES）、鸿蒙 OHOS（OHAudio / XComponent + Vulkan-GLES）。
- [ ] **高阶 NLE 工程能力**：
  - 增量编辑命令 API 与 Undo/Redo（面向重度交互式 UI 宿主）；
  - 4K/长 GOP 自动代理剪辑（Proxy Media）与缓存管理；
  - 复合片段（Compound Clip）、完整 10-bit HDR 工作空间与导出断点续导。
- [ ] **资产与模板飞轮**：
  - 持续通过 AI + CLI 生产、校验并沉淀高质量转场库、滤镜/LUT 库、动态字幕样式库与音频处理预设，形成开箱即用的 Agent-Native 创意资产库。

---

## 4. 当前已知缺口与里程碑映射总览

| 缺口类别 | 具体能力 | 归属阶段 |
| --- | --- | --- |
| 基础正确性 | 手机竖拍 `rotation_cw` 自动纠偏 | Milestone 1 |
| 基础正确性 | 10-bit HDR（HLG/PQ）→ SDR 色调映射兜底 | Milestone 1 |
| 基础正确性 | VFR / Edit List / 脏素材容错回归 | Milestone 1 |
| 基础构图 | 单片段 Crop / Flip / FillMode | Milestone 1 |
| Agent 闭环 | `mediaflow-cli` MVP（probe/inspect/extract-audio/validate/export） | Milestone 2 |
| Agent 闭环 | 音频波形峰值与静音段检测（Waveform / Silence） | Milestone 2 |
| 渲染与特效 | GPU Backend + `DedicatedThreadExecutor` 线程亲和 | Milestone 3 |
| 渲染与特效 | 独立 Effect 组件（JSON 描述 + pts + 全轨输入） | Milestone 3 |
| 渲染与特效 | 特效生产 CLI（Shader 多目标打包 / 预览自检 / Fat Bundle） | Milestone 3 |
| 渲染与特效 | 混合模式 / 蒙版 / LUT / 转场 / 滤镜 | Milestone 3 |
| 专业音频 | 变速不变调（Time-Stretch）、响度归一化、Limiter、Ducking | Milestone 4 |
| 专业音频 | 独立音频处理 CLI + SIMD/`vDSP` 混音优化 | Milestone 4 |
| 编辑表现力 | 字幕与文字轨（SRT/ASS、排版/描边/背景框） | Milestone 4 |
| 编辑表现力 | 通用关键帧与贝塞尔缓动动画系统 | Milestone 4 |
| 性能与全平台 | 全平台硬件编码器 + 硬解零拷贝 + iOS/Android/OHOS 原生落地 | Milestone 5 |
| 高阶工程 | 增量编辑/Undo-Redo、代理剪辑、复合片段、断点续导、完整 HDR | Milestone 5 |
