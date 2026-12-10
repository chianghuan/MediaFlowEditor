# MediaFlow 导出链路与形态切换设计

> **状态**：设计草案（SDD 规格对齐稿，待实现）
> **关联模块**：`mediaflow::editor`、`mediaflow::pipeline`、`mediaflow::core`、`mediaflow::hal`、`mediaflow::ffmpeg`

## 1. 设计目标与场景约束

导出链路需要在一套统一抽象下同时覆盖三类宿主形态：

1. **移动端（iOS / Android，资源受限）**：硬件编解码会话数量与内存预算严格受限，编辑预览与导出互斥存在；要求从预览切入导出、以及导出完成/取消切回预览时**复用已热的容器读取器与硬件解码会话**，避免跨进程销毁再重建硬解带来的数百毫秒卡顿与瞬时会话超限。
2. **桌面端（Windows / macOS，编辑与后台导出并行）**：支持在保持当前预览播放与继续编辑的同时，在后台独立执行导出任务，两者零状态共享、零游标争抢。
3. **无界面 CLI / AI Agent（Headless）**：无需创建窗口、`VideoSurface` 或音频输出设备，加载草稿后直接进入导出形态并输出目标容器文件。

---

## 2. 核心抽象：`MediaFlowEditor` 的克隆与形态切换

`MediaFlowEditor` 作为唯一领域主体，通过 **轻量克隆（`clone`）** 与 **原位形态切换（`retarget`）** 两个正交原语覆盖全部场景：

```mermaid
stateDiagram-v2
    [*] --> Idle: create() + load(draft)
    Idle --> Player: attach_surface(surface, audio)
    Idle --> Exporter: attach_exporter(config)

    Player --> Exporter: retarget_to_exporter(config)\n[保留热 Reader/Decoder/Effect，解绑外部 Surface/Audio，申请 Encoder/Muxer]
    Exporter --> Player: retarget_to_player(surface, audio)\n[释放 Encoder/Muxer，保留热 Reader/Decoder/Effect，重绑外部 Surface/Audio]

    Player --> Idle: detach_target() [保留热解码与特效图]\nrelease_resources() [彻底释放全部重资源]
    Exporter --> Idle: detach_target() [释放 Encoder/Muxer，保留热解码与特效图]\nrelease_resources() [彻底释放全部重资源]
```

### 2.1 场景映射

| 场景 | 调用路径 | 资源行为 |
| --- | --- | --- |
| **桌面端并行导出** | `auto bg = editor.clone();`<br>`bg->attach_exporter(cfg);` | `clone()` 仅复制轻量拓扑（`PlayerContent`、`EffectParams` 快照、`BackendRegistry`），**零重资源**；`bg` 独立建立自己的解码与编码链，导完析构整套释放，原 `editor` 预览零干扰 |
| **移动端互斥导出** | `editor.retarget_to_exporter(cfg);`<br>导完/取消 → `editor.retarget_to_player(surface, audio);` | **原位复用**各轨已打开的 `MultiStreamReader`、`IVideoDecoder`（硬解会话）/`SoftAudioDecoder` 与 GPU 特效组件；切离预览时解绑外部 `Surface`/`IAudioOutput`，离开导出时立即销毁 `Encoder`/`Muxer` |
| **CLI 离线导出** | `create()` → `load(json)` → `attach_exporter(cfg)` → `exporter().start()` → `wait()` | 全程无窗口、无音频设备，单份离线图跑完即毁 |

### 2.2 控制面门面（`player()` / `exporter()`）跨 `retarget` 生命周期契约

上层宿主（如 UI 读秒定时器、键盘回调、iOS/Android ViewModel 包装层）往往会在初始化时缓存 `MediaFlowPlayer& player = editor.player();` 或 `MediaFlowExporter& exporter = editor.exporter();`。如果在 `retarget` 时销毁并重新 `new` 门面对象，会导致上层已持有的引用悬空（UAF）。

因此规定 **`MediaFlowPlayer` 与 `MediaFlowExporter` 均为 `MediaFlowEditor` 内置的终身稳定薄门面（与 `Editor` 同生命周期，地址永不改变）**，`retarget` 只切换它们内部的激活会话绑定：

- **对已持有的 `player` 引用**：
  - 处于 `EditorTarget::player`（激活态）：`play() / pause() / seek() / stop()` 正常驱动共享双图与当前 `VideoSurface`；
  - `retarget_to_exporter(...)` 切走期间（非激活态）：原 `player` 引用**仍然合法、零 UAF**；只读 `player.snapshot()` 安全返回切走前冻结的最后快照（含 `PreviewBookmark` 播头），主动播控调用（如 `play() / seek()`）直接返回 `ErrorCode::not_ready`；
  - 再次 `retarget_to_player(...)` 切回后：**上层原先持有的同一个 `player` 引用原地重新激活并恢复有效**，宿主无需重绑 UI 回调。
- **对已持有的 `exporter` 引用**：
  - 处于 `EditorTarget::exporter`（激活态）：装入本次 `ExportConfig` 与编码/封装会话，`start() / cancel() / wait() / snapshot()` 全部可用；
  - `retarget_to_player(...)` 切走后（非激活态）：内部重型编码器（`IVideoEncoder`、`AudioEncoder`）与封装器（`IMuxer`）**已彻底销毁释放**，但原 `exporter` 引用**仍然合法**；只读 `exporter.snapshot()` 安全保留最近一次导出的终态快照（`completed / cancelled / failed` 及总帧数/错误码），供迟到的 UI 进度轮询安全读取；此时调用 `exporter.start()` 返回 `ErrorCode::not_ready`；
  - 下次再次 `retarget_to_exporter(new_config)` 时：同一个 `exporter` 门面装入新配置与新编码会话，状态重置为 `ExportState::idle`。
- **防呆保护**：当 `exporter` 正在 `ExportState::running` 时，调用 `retarget_to_player(...)` 直接拒绝并返回错误（避免误调用悄悄中断并删掉快导完的文件），要求上层先等待导出结束或显式调用 `exporter.cancel()` 确认放弃导出。

---

## 3. 资源生命周期与复用边界

### 3.1 为什么 `retarget` 必须保留 `Reader` 与 `Decoder`，而释放 `Encoder` 与 `Muxer`？

- **解码侧重资源代价高且跨形态完全同构**：
  - `MultiStreamReader`（容器上下文 + 流信息）与 `IVideoDecoder`（如 iOS `VTDecompressionSession`、Android `MediaCodec` 跨进程会话）的销毁与重新申请动辄数十至数百毫秒；在移动端取消导出切回编辑时，重建硬解会造成明显冻结，且在系统媒体守护进程异步回收旧会话的窗口期立刻申请新会话容易触发瞬时配额耗尽。
  - 同一个 `Editor` 在预览与导出解的是**同一批轨道与素材**，且解码阶段始终按源素材原生分辨率输出，与目标画布尺寸或输出帧率无关。切换形态时只需经 `FlowEpochBarrier` 递增 `epoch`，触发 `decoder->flush()`、`reorder_.clear()` 与 `reader->seek(target)`（与常规 `seek()` 完全同路径，毫秒级清零内部缓冲），即可零污染复用。
- **编码与封装资源仅属导出态**：
  - 预览不需要编码器与封装器；进入导出时申请编码器的几十毫秒完全淹没在整体导出耗时中，用户体验无感；
  - 退出导出形态（完成、失败、取消或 `retarget_to_player`）时**立即销毁 `IVideoEncoder`、`AudioEncoder` 与 `IMuxer`**，第一时间归还硬件编码会话与输出文件句柄。

### 3.2 GPU 特效/合成组件独立所有权（`Compositor` → `EffectEngine`，彻底与输出形态解耦）

当前的 `CompositorStage` 仅承担基础 CPU 图层合成占位，**未来将被运行在 GPU 上的特效渲染组件（`EffectEngine`，负责 3D LUT、转场、贴纸、人脸挂件/AR 网格、滤镜链与多轨合成）整体替代**。该组件持有极重的长生命周期 GPU 资源：

- GPU Context 与**专属 GPU 渲染线程执行器（`IGpuContext::executor()`，保证 OpenGL / Filament 线程亲和性）**；
- Shader / Material / Pipeline 编译缓存；
- 3D LUT 纹理、贴纸贴图集、人脸检测/挂件模型权重与网格资产；
- GPU FBO / RenderTarget 纹理缓冲池。

因此必须在架构上确立三条硬边界，纠正历史上由 `VideoSurface::renderer()` 反向持有渲染器的所有权倒挂：

1. **所有权严格独立于 `Preview` 与 `Export` 形态**：
   - 将现有代码中放在 `MediaFlowPlayer` 内部的图组合（原 [player_graph.hpp](../src/mediaflow/editor/player_graph.hpp) 中的 `VideoFlow` + `AudioFlow` + `FlowEpochBarrier`）连同特效/合成渲染组件一起**直接上移归 `MediaFlowEditor` 持有**（不引入任何新的中间层概念），**绝不附着在 `VideoSurface`、`MediaFlowPlayer` 或 `MediaFlowExporter` 上**；
   - `Preview`（`VideoSurface`）和 `Export`（`IVideoEncoder` / Readback）都只是该组件输出帧 `FrameRef(GpuTexture)` 的**下游消费者**：预览拿到纹理后送入窗口 `SwapChain` 上屏，导出拿到同一张纹理后零拷贝送入平台硬编（如 `CVPixelBuffer` / `Surface`）或经 GPU Shader `RGB→YUV` / Readback 送入软编。
2. **`retarget` 时 100% 常驻保留，FBO 尺寸固定锚定草稿 `canvas`**：
   - `Editor` 内部渲染与特效管线**始终以草稿 `canvas` 分辨率为唯一工作尺寸**，`Preview ↔ Export` 切换时，GPU Context、专属渲染线程、输出 FBO 缓冲池、已加载的 LUT/贴纸/人脸模型与 Shader 管线**全部原位保留，连 FBO 尺寸都无需重配**；
   - 配合 `FlowEpochBarrier` 的 `epoch++`，仅重置与时间连续性相关的轻量时序状态（如粒子计时器、人脸跟踪平滑滤波历史帧），保证导出从起点确定性渲染。
3. **`clone()` 并行导出时的隔离与共享**：
   - `editor.clone()` 产生的新 `Editor` 在建图时创建独立的特效会话实例（隔离可变 FBO、GL 上下文或时序状态，避免预览与后台导出并发踩踏），底层只读重资产（预编译 Shader 包、模型权重）可由引擎工厂跨实例共享。

### 3.3 `retarget` 资源留存矩阵

| 资源项 | `Preview → Export` | `Export → Preview` | `release_resources()` / 析构 |
| --- | --- | --- | --- |
| 线程池（`pool` / `audio_pool`）、`BackendRegistry` | **保留复用** | **保留复用** | 析构释放（共享时按引用计数） |
| 各视频轨 `MultiStreamReader` + `DemuxStage` + `IVideoDecoder`（硬解会话）+ `ColorConvertStage` + `UploadStage` | **保留复用**（`epoch++` → `flush` + `seek`） | **保留复用**（`epoch++` → `flush` + `seek`） | **彻底销毁** |
| 各音频轨 `MultiStreamReader` + `SoftAudioDecoder` + `AudioMixStage` | **保留复用**（`epoch++` → `seek`） | **保留复用**（`epoch++` → `seek`） | **彻底销毁** |
| **GPU 特效/合成组件（现 `CompositorStage` / 未来 `EffectEngine`：GPU Context、专属渲染线程、Shader、LUT、贴纸、人脸挂件模型、固定 `canvas` 纹理池）** | **保留复用**（FBO 尺寸不变，仅重置时序特效状态） | **保留复用**（FBO 尺寸不变，仅重置时序特效状态） | **彻底销毁** |
| 外部 `VideoSurface*` / `IAudioOutput*` | **立即解绑**（调 `on_flow_destroy()`、`audio->close()`，记录 `PreviewBookmark`） | **重新绑定**宿主传入的当前有效实例，恢复 `PreviewBookmark` | 未绑定 / 解绑 |
| `PreviewSinkStage` / `PlaybackClock` / `SpscAudioRingBuffer` | **销毁** | **按需创建** | **彻底销毁** |
| `ExportSinkStage` / `Resample + ToYuv` / `IVideoEncoder` / `AudioEncoder` / `IMuxer` | **按 `ExportConfig` 创建** | **立即销毁**（释放硬编会话与文件句柄） | **彻底销毁** |

> [!IMPORTANT]
> **外部 `VideoSurface` 不跨形态私自缓存**：移动端（尤其 Android 跳转导出页或退后台）预览 `Surface` 可能随时被系统销毁。`retarget_to_exporter` 立即解绑外部指针，仅保留几十字节的 `PreviewBookmark`（`playhead`、`loop`、`volume`、`muted`）；切回时由宿主显式传入当前有效的 `VideoSurface` 与 `IAudioOutput`。

---

## 4. 共享前端与双形态末端拓扑

预览与导出共享完全相同的前端媒体图（保证**所见即所得**），差异仅在 **驱动源（`TokenPump` 配置）** 与 **末端汇点（Sink）**：

```mermaid
flowchart LR
    subgraph Driver["驱动源（按形态切换）"]
        PDriver["Preview 驱动\nTokenPump(playback)\nPlaybackClock + 允许迟到早停"]
        EDriver["Export 驱动\nTokenPump(export_output)\n无时钟 · 空槽全速 · 零丢帧"]
    end

    subgraph SharedVideo["共享视频与 GPU 特效前端（跨 retarget 常驻复用）"]
        VDemux["DemuxStage × N"] --> VDec["VideoDecodeStage × N\n(硬解 / 软解会话常驻)"]
        VDec --> VColor["ColorConvertStage × N"]
        VColor --> VUpload["UploadStage × N\n(运行于 GPU 专属执行器)"]
        VUpload --> VComp["Compositor / GPU EffectEngine\n(LUT · 转场 · 贴纸 · 人脸挂件 · GPU 资源常驻)"]
    end

    subgraph VideoTail["视频末端（按形态挂载）"]
        PSink["PreviewSinkStage\n节律等待 → VideoSurface 视口缩放上屏"]
        ESink["ExportSinkStage\n(窗口按 TokenId 保序 + CFR 补帧)"] --> Resample["Resample (canvas → 导出尺寸)\n+ BGRA → NV12/YUV420P"] --> VEnc["IVideoEncoder"]
    end

    subgraph SharedAudio["共享音频前端（跨 retarget 常驻复用）"]
        ATrack["AudioTrackStage × M\n(独占 Reader + 解码 + 变速/倒放)"] --> AMix["AudioMixStage\n(淡入淡出 + 多轨混音)"]
    end

    subgraph AudioTail["音频末端（按形态挂载）"]
        ARing["RealtimeAudioSinkStage\n→ SpscAudioRingBuffer → IAudioOutput"]
        AOff["OfflineAudioSinkStage\n→ AudioEncoder (AAC-LC)"]
    end

    Mux["IMuxer (ffmpeg::MuxStage)\n单串行通道交错写盘"]

    PDriver -.-> VComp
    EDriver -.-> VComp
    VComp -->|Preview| PSink
    VComp -->|Export| ESink
    AMix -->|Preview| ARing
    AMix -->|Export| AOff
    VEnc --> Mux
    AOff --> Mux
```

---

## 5. 导出流水线关键机制

### 5.1 空槽全速背压与严格保序（零丢帧）

1. **视频泵配置**：
   - `output_kind = core::OutputKind::export_output`
   - `media_clock = nullptr`，`deadline = {}`，`late_drop_threshold = 0`（禁用一切播放态迟到早停与跳帧）
   - 准入窗口容量 `D`（默认 4 槽）：4 个 `VideoToken` 在多轨解码、SIMD 色转与合成上并发流水推进；每当 1 帧完成编码写盘归还槽位，立即泵入下一帧。
2. **`ExportSinkStage` 窗口保序 + CFR 补帧**：
   - 并发窗口内各帧解码耗时不同（如跨 GOP 帧更慢），到达汇点可能乱序；`ExportSinkStage` 按 `token.context.id` 严格递增排队，仅当连续前缀到齐时才向编码提交器输出，确保进入编码器的 PTS 严格单调递增，且最多只驻留 `D` 帧内存。
   - 时间线上的空白无素材区间（`no_material` / `missing` / `end_of_stream`）自动注入画布尺寸的不透明黑底帧，保证恒定帧率（CFR）输出总帧数与导出区间严格一致。

### 5.2 像素转换与视频编码排空

1. **像素格式适配（`ToYuv`）**：
   - 当前合成输出为 `BGRA8`；送入软件编码器（FFmpeg H.264/HEVC）前转为 `YUV420P` 或 `NV12`（复用作用于 `simd/pixel_kernels` 的行级 SIMD 通道）；送入平台硬编（如 Apple VideoToolbox `CVPixelBuffer`）时可直接接收 `BGRA8` / `NV12` `CVPixelBuffer`。
2. **多包拉取与尾帧 `flush`**：
   - 真实视频编码器（尤其含 B 帧或 lookahead 时）并非“进 1 帧出 1 包”：每次 `submit_frame(frame, pts)` 后循环调用 `retrieve_packet()` 直至返回 `not_ready`；
   - 全部视频 Token 提交完毕后，调用 `video_encoder.flush()` 并再次循环 `retrieve_packet()` 直至 `container_eof`，确保尾部滞留帧 100% 落盘。

### 5.3 音视频步进协同与串行封装

1. **控制交错水位（防内存暴涨）**：
   - 尽管 `ffmpeg::MuxStage` 开启了 `interleave = true`（底层 `av_interleaved_write_frame`），但如果一口气先把全片音频编完再编视频，封装器内部交错队列会囤积全片压缩包。
   - 导出驱动按时间线窗口协同推进：**每当视频已提交 PTS 推进到 $T_v$，驱动立即拉取并编码音频样本直至音频已提交 PTS $T_a \ge \min(T_v + \Delta, T_{\text{end}})$**（例如 $\Delta = 200\text{ms}$），使音视频交错缓冲始终有界（几百 KB 以内）。
2. **`IMuxer` 串行提交**：
   - `IMuxer::submit_packet` 非线程安全；视频编码包与音频编码包统一在同一个 `mux` `SerialExecutor`（或导出提交串行队列）上写入，严格遵守 `open → write_header → submit_packet × N → write_trailer → close` 生命周期。

### 5.4 输出文件完整性（临时文件原子替换）与后续演进边界

1. **同目录临时文件 + 成功后原子重命名（Staging & Atomic Commit）**：
   - **禁止直接覆写 `output_path`**：MP4/MOV 在 `write_trailer()` 写出 `moov` 索引之前均是不可播放的残缺文件；若直接打开目标路径写入，中途取消、失败或崩溃既会留下损坏的半成品，也会破坏用户原有的同名旧文件。
   - **写入阶段**：始终在 `output_path` **同一父目录**下创建唯一临时文件（如 `<output_path>.<uid>.part`，确保与目标路径位于同一文件系统卷，且容器格式由 `IMuxer::open` 的 `format` 参数显式指定，不依赖扩展名推断）。
   - **提交阶段（严格顺序）**：
     1. 视频与音频编码器全部 `flush` 排空；
     2. `muxer.write_trailer()` 成功写出索引并刷盘；
     3. **`muxer.close()` 先行关闭底层文件句柄**（Windows 下文件句柄未关闭前执行重命名会触发 `ERROR_SHARING_VIOLATION`）；
     4. 执行同卷原子重命名替换到 `output_path`（POSIX `rename` / Windows `MoveFileExW(..., MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)`），仅在此步成功后导出状态才置为 `ExportState::completed`。
   - **取消与失败回滚**：`cancel()` 或任意阶段失败时，在途协程排空后先执行 `muxer.close()` 释放文件句柄，再删除 `.part` 临时文件，`output_path` 保持未被污染的原始状态。
2. **后续策略演进（本阶段暂不纳入，留待专项方案完善）**：
   - **断点续导与分段导出**：虽然 `ExportSinkStage` 已预留 `next_token_id` / `last_committed_ts` 检查点字段，但真实容器层的断点续导涉及关键帧对齐、fMP4（Fragmented MP4）或分段切片合并（Concat Mux）与崩溃恢复校验，不在首版导出闭环内强塞，作为后续独立特性演进。

### 5.5 草稿 `canvas` 恒定渲染、编码前重采样与统一 `FillMode`

预览与导出在末端都会遇到“目标尺寸（预览窗口视口 / 导出目标宽高）与草稿 `canvas` 宽高比不一致”的问题。采用 **“`Editor` 内部恒定以草稿 `canvas` 为准，末端（预览 `VideoSurface` 与导出编码前 `Resample`）共用统一的 `FillMode` 几何策略（默认 `FillMode::aspect_fit`）”**：

1. **与 `Preview` 架构 100% 对称并复用同一套几何与重采样设施**：
   - 现有 [present_geometry.hpp](../src/mediaflow/editor/present_geometry.hpp) 已为各平台 `VideoSurface` 提供 `fit_into` 计算（即硬编码的 `aspect_fit`）；
   - 将其扩展为预览与导出共享的 **`FillMode`（`aspect_fit` 默认、`aspect_fill`、`stretch`）+ 源/目标双矩形映射 `PresentMapping{src_rect, dst_rect}`**：
     - `aspect_fit`（默认）：`src_rect` 取完整 `canvas`，`dst_rect` 为目标内居中内接等比矩形，未覆盖区填黑边，不丢画面、不变形；
     - `aspect_fill`：`src_rect` 取 `canvas` 居中裁切等比子矩形，`dst_rect` 铺满整个目标区域，无黑边、不变形；
     - `stretch`：`src_rect` 取完整 `canvas`，`dst_rect` 铺满整个目标区域，非等比拉伸；
   - `VideoSurface` 与 `ExportVideoOptions` 共用同一个 `FillMode`（默认均为 `FillMode::aspect_fit`），且 CPU 侧重采样内核也可在桌面预览上屏与软编导出之间直接共用，消除 `win32_surface` / `cocoa_surface` 中的重复缩放代码。
2. **保护 GPU 特效一致性与 `retarget` 零重配**：
   - 前端 `CompositorStage` / 未来 GPU `EffectEngine` **始终固定按草稿 `canvas (Cw, Ch)` 尺寸渲染**，像素级滤镜（模糊核半径、描边像素宽度、粒子尺寸、人脸跟踪中间缓冲）锚定在唯一不变的 `canvas` 尺寸上，既避免特效随输出分辨率走样，`retarget` 时也无需重建任何 FBO 纹理池；
   - 超出画布的图层在合成出图时已被 `Cw × Ch` 边界自然裁切，下游做异比例 `aspect_fit` 留黑边时天然不会出现画布外元素越界穿帮。
3. **导出编码前一步重采样（`Resample + ToYuv`）**：
   - 位于 `ExportSinkStage` 保序输出之后、`IVideoEncoder::submit_frame` 之前；
   - `ExportVideoOptions` 内部仅保留唯一的 `(width, height, fill_mode)` 真值，消除预设与像素宽高两套字段冲突（上层 UI/CLI 的 `720p/1080p/4K` 按钮通过纯计算助手 `resolve_export_size(preset, canvas_w, canvas_h)` 折算为偶数宽高填入）；
   - 分辨率推导规则：
     - `width == 0 && height == 0`（默认）：沿用草稿 `canvas` 宽高（向偶数对齐），若无变化则跳过缩放直接 `ToYuv`；
     - 单边指定（如 `width == 0, height == 720`）：按草稿 `canvas` 宽高比自动等比推算另一边并向最近偶数取整；
     - 双边显式指定（`width > 0 && height > 0`，要求偶数）：输出精确 `width × height`，比例与 `canvas` 不一致时按 `FillMode`（默认 `aspect_fit`）算出的 `PresentMapping{src_rect, dst_rect}` 重采样并转为编码器输入格式。

### 5.6 有理帧率（`RationalFps`）归属下沉与 `EditorRuntime::clock` 切换

当前代码中 `EditorConfig` 持有一个整数 `uint32_t output_fps = 30`，导致 `Editor` 被绑定在单一整数帧率上，既无法表达 `24000/1001`（23.976）、`30000/1001`（29.97）、`60000/1001`（59.94）等有理帧率，也不符合“`Timeline` 是连续纳秒时间轴，输出帧率属于具体消费形态（`Player` 或 `Exporter`）”的职责边界。

因此将 `fps` 从 `EditorConfig` 下沉到 **`PlayerConfig`** 与 **`ExportConfig`**，并统一升级为有理数 `core::RationalFps{num, den}`：

1. **`core::RationalFps` 与 `EditorRuntime::clock` 对齐**：
   - 在 [clock_source.hpp](../src/mediaflow/core/runtime/clock_source.hpp) 中定义 `core::RationalFps{num = 30, den = 1}`；`FixedIntervalClock` 本身已原生按 `(numerator_, denominator_)` 商余分解计算 $t(n) = \lfloor n \cdot \text{den} \cdot 10^9 / \text{num} \rfloor$，只需直接接收 `RationalFps` 并支持在静默屏障期调用 `set_fps(RationalFps)` 更新 `(num, den)`。
   - `EditorConfig` 移除 `output_fps`（草稿与编辑器本体与输出帧率解耦）。
2. **`attach` / `retarget` 时按目标 Config 切换 `runtime.clock` 节律**：
   - 单个 `MediaFlowEditor` 内的 `Player` 与 `Exporter` 严格互斥；每次 `attach_surface(..., PlayerConfig)` / `retarget_to_player(..., PlayerConfig)` 或 `attach_exporter(ExportConfig)` / `retarget_to_exporter(ExportConfig)` 时，在旧会话已停泵并排空在途协程的静默点，将 `runtime_->clock` 切换为目标 Config 的 `RationalFps`（默认均为 `{30, 1}`），随后启动该目标的 `TokenPump`（对于 `clone()` 出的新 `Editor`，拥有独立的 `EditorRuntime::clock` 实例，并行预览 30fps 与后台导出 60fps 同样零冲突）。
3. **对共享解码层（`VideoDecodeStage`）零重配，天然完成 CFR 抽帧 / 补重帧**：
   - 软硬视频解码器（`FFmpegSoftVideoDecoder` / `VideoToolboxDecoder`）始终按源素材包自身的容器 PTS 解码，不依赖输出 `fps`，因此切换帧率**无需重建解码器**；
   - **升帧率**（如 `30fps` 素材按 `60fps` 泵出）：相邻 `timeline_ts` 落在同一源帧区间，`VideoDecodeStage`（`hold = true`）直接从 `FrameReorderBuffer` 零解码复用当前源帧（CFR Frame Hold）；
   - **降帧率**（如 `60fps` 素材按 `24fps` 泵出）：`VideoDecodeStage` 解码推进并经 `prune_forward` 实时丢弃跨过的中间源帧（CFR Frame Drop）。
4. **对 GPU 特效层、编码层与音频层的影响**：
   - **特效/转场层**：所有关键帧插值、转场进度与特效统一基于 `token.timeline_ts`（纳秒时刻）求值而非按帧序号计数，改变 `fps` 不会改变动画快慢，仅改变时间采样密度；
   - **编码与封装层**：`ExportVideoOptions::fps`（`num, den`）同步决定总导出帧数、编码器 `time_base / framerate`、`keyframe_interval` 换算出的 `gop_size`、`preset_auto` 自动码控的像素吞吐率，以及 `IMuxer` 写入 MP4 `mdhd / stts` 的流时间基；
   - **音频层（`AudioFlow`）**：完全运行在采样率域（如 `48kHz` `SampleRange`），与视频 `fps` 正交无关，仅在交错封装时按当前视频已提交的纳秒 PTS 水位协同步进。

---

## 6. 导出参数体系与对外接口草案

导出参数需要同时满足两类调用方：
- **AI Agent CLI / 普通用户**：只需给语义档位（如 `1080p` + `VideoQualityPreset::high`），引擎自动按分辨率、帧率与编码标准推导最佳码控、Profile 与 GOP；
- **专业剪辑与跨端精细调优**：显式控制码控模式（CRF/CQ 恒定画质、VBR 目标+峰值码率、CBR）、编码速度预设、Profile、GOP 长度（含 All-Intra 全 I 帧精剪代理）、B 帧上限、有理数帧率（`23.976 / 29.97 / 59.94`）、画幅缩放策略、色彩元数据（VUI / `colr` box）以及 MP4 `faststart`。

### 6.1 跨平台码控与编码参数映射表

`hal::VideoEncoderConfig` 与 `hal::MuxOptions` 同步扩展以下字段，在各平台后端按统一语义落地：

| 参数维度 | 引擎抽象字段 | FFmpeg 软编 (`x264` / `x265`) | Apple `VideoToolbox` | Android `MediaCodec`（规划） |
| --- | --- | --- | --- | --- |
| **自动档位** | `preset_auto` + `VideoQualityPreset` | 按像素吞吐率 × 编码效率系数计算等效 CRF 或 VBR 码率 | 计算等效 `Quality` 或 `AverageBitRate` + `DataRateLimits` | 计算等效 VBR 码率 |
| **恒定画质** | `constant_quality` (`quality` $\in [0,1]$) | 内部映射为对应编码器 CRF / QP（如 H.264 高画质区间 ~18–20） | `kVTCompressionPropertyKey_Quality`；不支持 CQ 的机型回落等效高码率 VBR | `BITRATE_MODE_CQ`（不支持时回落 VBR 并记录告警） |
| **可变码率** | `vbr` (`target_bitrate_bps` + `max_bitrate_bps`) | `bit_rate` + `rc_max_rate` + `rc_buffer_size` (VBV) | `AverageBitRate` + `DataRateLimits` (1s 滑窗峰值) | `BITRATE_MODE_VBR` + `KEY_BIT_RATE` |
| **恒定码率** | `cbr` (`target_bitrate_bps`) | `bit_rate = maxrate = minrate` + `nal-hrd=cbr` | `AverageBitRate` + 紧缩 `DataRateLimits` | `BITRATE_MODE_CBR` |
| **速度/压缩比** | `EncoderSpeedPreset` (`fast / balanced / quality`) | `-preset veryfast / medium / slow` | `RealTime = false`（离线高质量模式）+ `PrioritizeEncodingSpeedOverQuality` | `KEY_PRIORITY` / `KEY_COMPLEXITY` |
| **GOP / 全 I 帧** | `keyframe_interval`（`0` = All-Intra）+ `max_b_frames` | `gop_size`、`max_b_frames`、`+cgop` | `MaxKeyFrameInterval` + `MaxKeyFrameIntervalDuration` + `AllowFrameReordering` | `KEY_I_FRAME_INTERVAL` + `KEY_MAX_B_FRAMES` |
| **色彩防偏色** | `hal::ColorInfo`（默认 BT.709 SDR Limited） | 写入 `AVCodecContext` VUI + 容器 `colr (nclx)` | 写入 `CVBuffer` / `VTCompression` ColorPrimaries/Transfer/YCbCrMatrix | `KEY_COLOR_STANDARD / TRANSFER / RANGE` |
| **流式秒开** | `MuxOptions::fast_start = true` | `movflags=+faststart`（`write_trailer` 时前置 `moov`） | 同左（统一复用 `ffmpeg::MuxStage`） | 同左 |

### 6.2 `ExportConfig` 与 `MediaFlowExporter`

```cpp
namespace mediaflow::core {

// 有理数帧率（定义于 clock_source.hpp，直接驱动 FixedIntervalClock(num, den)）：
// 精确表达 30/1、60/1 以及 24000/1001 (23.976)、30000/1001 (29.97)、60000/1001 (59.94)。
struct RationalFps {
  std::uint32_t num = 30;
  std::uint32_t den = 1;

  constexpr RationalFps() noexcept = default;
  constexpr RationalFps(std::uint32_t numerator, std::uint32_t denominator = 1) noexcept
      : num(numerator), den(denominator) {}
  constexpr bool valid() const noexcept { return num > 0 && den > 0; }
};

}  // namespace mediaflow::core

namespace mediaflow::editor {

enum class VideoQualityPreset : std::uint8_t {
  low = 0,       // 草稿预览 / 小体积分享
  standard,      // 社交媒体标准画质
  high,          // 默认推荐高画质
  ultra,         // 视觉无损级高码率存档
};

enum class VideoRateControlMode : std::uint8_t {
  preset_auto = 0,   // 按 quality_preset + 分辨率 + 帧率 + codec 自动推导（默认）
  constant_quality,  // 恒定画质（CRF / CQ 质量优先）
  vbr,               // 可变码率（目标平均码率 + 峰值上限）
  cbr,               // 恒定码率
};

enum class EncoderSpeedPreset : std::uint8_t {
  fast = 0,      // 编码速度优先
  balanced,      // 速度与压缩率均衡（默认）
  quality,       // 压缩效率与画质优先（硬编强制关闭 RealTime 走离线分析）
};

enum class VideoProfile : std::uint8_t {
  auto_select = 0,  // H.264 默认 High，HEVC 8-bit 默认 Main / 10-bit 默认 Main10
  h264_baseline,    // 极高旧设备兼容（无 B 帧 / CABAC）
  h264_main,
  h264_high,
  hevc_main,
  hevc_main10,
};

// 供 UI / CLI 使用的清晰度档位纯计算助手：以短边对齐目标档位，按草稿 canvas 宽高比推导偶数宽高。
// 例如 16:9 草稿选 p1080 -> {1920, 1080}；9:16 竖屏草稿选 p1080 -> {1080, 1920}。
enum class ResolutionPreset : std::uint8_t {
  match_canvas = 0,
  p480,
  p720,
  p1080,
  p1440_2k,
  p2160_4k,
};

struct ExportSize {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
};

ExportSize resolve_export_size(ResolutionPreset preset, std::uint32_t canvas_width,
                               std::uint32_t canvas_height) noexcept;

// 预览 VideoSurface 与导出编码前 Resample 共用的画幅填充模式（定义于 present_geometry.hpp）。
enum class FillMode : std::uint8_t {
  aspect_fit = 0,   // 等比缩放完整容纳，未覆盖区居中填黑边（默认，不裁切不变形）
  aspect_fill,      // 等比缩放铺满目标，超出部分居中裁切（无黑边不变形）
  stretch,          // 非等比拉伸铺满目标宽高
};

struct VideoRateControl {
  VideoRateControlMode mode = VideoRateControlMode::preset_auto;
  VideoQualityPreset quality_preset = VideoQualityPreset::high;
  // constant_quality 模式下使用：归一化画质 [0.0, 1.0]（1.0 最高，FFmpeg 后端内部映射 CRF/QP）。
  float quality = 0.8F;
  // vbr / cbr 模式下使用（使用 64 位防止 4K/8K All-Intra 高码率溢出 uint32）。
  std::uint64_t target_bitrate_bps = 0;
  // vbr 峰值码率上限；为 0 时默认按 target_bitrate_bps * 1.5 设置 VBV 上限。
  std::uint64_t max_bitrate_bps = 0;
};

struct ExportVideoOptions {
  bool enabled = true;  // false 时支持纯音频导出（如 .m4a / .wav）
  hal::VideoCodec codec = hal::VideoCodec::h264;
  VideoProfile profile = VideoProfile::auto_select;
  EncoderSpeedPreset speed_preset = EncoderSpeedPreset::balanced;

  // 输出分辨率单一真值：
  // - width == 0 && height == 0（默认）：沿用草稿 canvas 宽高（偶数对齐）；
  // - 单边为 0：按草稿 canvas 比例自动等比推算另一边（偶数对齐）；
  // - 双边 > 0（须为偶数）：输出指定宽高，比例不符时在编码前按 fill_mode 重采样。
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  FillMode fill_mode = FillMode::aspect_fit;
  // 导出帧率（默认 30/1）：挂载或 retarget 到 Exporter 时同步更新 EditorRuntime::clock(num, den)。
  core::RationalFps fps{30, 1};

  VideoRateControl rate_control{};

  // GOP 结构：keyframe_interval == 0 表示 All-Intra（全 I 帧，供二次精剪）；默认 2 秒一个关键帧。
  std::chrono::milliseconds keyframe_interval{2000};
  // B 帧上限：< 0 表示按编码器与 profile 默认（通常为 2）；设为 0 显式禁用 B 帧。
  int max_b_frames = -1;
  bool closed_gop = true;

  // 输出色彩空间（同时写入码流 VUI 与容器 colr box）；默认 BT.709 / SDR / Limited / 8-bit。
  hal::ColorInfo color{hal::ColorPrimaries::bt709, hal::TransferFunction::sdr,
                       hal::MatrixCoefficients::bt709, hal::ColorRange::limited,
                       hal::BitDepth::bit8};

  std::string preferred_backend;        // 空串：优先 BackendRegistry 硬编
  bool allow_software_fallback = true;  // 硬编不可用或超规格时允许自动回落 FFmpeg 软编
};

enum class AudioExportCodec : std::uint8_t {
  aac_lc = 0,   // MP4 / MOV / M4A 默认有损编码
  pcm_s16le,    // 无损 16-bit PCM（WAV / MOV）
  pcm_f32le,    // 无损 32-bit Float PCM（WAV / MOV）
};

struct ExportAudioOptions {
  bool enabled = true;  // false 或草稿无有效音轨时仅封装单视频流
  AudioExportCodec codec = AudioExportCodec::aac_lc;
  std::uint32_t sample_rate = 48000;
  std::uint32_t channel_count = 2;
  std::uint32_t bitrate_bps = 192000;  // 仅有损编码（AAC）生效，常见范围 64k..320k
};

struct ExportContainerOptions {
  std::string format = "mp4";  // "mp4" / "mov" / "m4a" / "wav"
  // MP4 / MOV 写完后将 moov 索引前置（+faststart），支持 Web 与社媒边下边播。
  bool fast_start = true;
  // 可选容器元数据（如 title / comment / creation_time）。
  std::map<std::string, std::string> metadata;
};

struct ExportConfig {
  std::string output_path;
  ExportContainerOptions container{};
  ExportVideoOptions video{};
  ExportAudioOptions audio{};
  // 导出时间线区间；export_out <= 0 表示导出至草稿总时长 duration()。
  std::chrono::nanoseconds export_in{0};
  std::chrono::nanoseconds export_out{0};
};

enum class ExportState : std::uint8_t {
  idle = 0,
  running,
  completed,
  cancelled,
  failed,
};

struct ExportSnapshot {
  ExportState state = ExportState::idle;
  std::uint64_t committed_frames = 0;
  std::uint64_t total_frames = 0;
  std::uint64_t bytes_written = 0;
  // 当前已保序提交编码的时间线时刻（纯音频导出时为已提交音频样本对应的时间线时刻）。
  std::chrono::nanoseconds exported_pts{0};
  // 本次导出的目标总时长（= export_out - export_in；未设子区间时即等于 draft_duration）。
  std::chrono::nanoseconds export_duration{0};
  // 引擎解析多轨与变速后算出的草稿总时长，供上层 UI 直接展示无需自行推算。
  std::chrono::nanoseconds draft_duration{0};
  // 归一化进度 [0.0, 1.0]，按 clamp((exported_pts - export_in) / export_duration, 0, 1) 计算，
  // 并在原子落盘进入 completed 终态时确保为 1.0。
  double progress = 0.0;
  // 实际选中的视频编码器后端名称（如 "videotoolbox" / "ffmpeg-libx264"），便于诊断与 CLI 回显。
  std::string active_video_backend;
  core::Status error{};
};

class MediaFlowExporter {
 public:
  using ProgressCallback = std::function<void(const ExportSnapshot&)>;

  ~MediaFlowExporter();

  // 注册或清除进度回调（在内部锁外触发；门面跨 retarget 常驻，已注册回调在下次导出仍保持有效）。
  void set_progress_callback(ProgressCallback callback);

  // 异步启动导出驱动；若传入非空 on_progress 则覆盖当前进度回调。重复启动返回 invalid_argument。
  core::Status start(ProgressCallback on_progress = {});

  // 请求取消并打断在途任务，等待安全排空后清理残缺临时文件。
  core::Status cancel();

  // 阻塞等待导出结束（completed / cancelled / failed），返回最终状态。
  core::Status wait();

  // 跨线程只读进度快照。
  ExportSnapshot snapshot() const;
};

// 预览进度快照：上层无需自行解析多轨/变速计算总时长，也无需开 UI 定时器轮询 snapshot()。
struct PlayerProgress {
  std::chrono::nanoseconds playhead{0};   // 当前权威播放头 [0, duration]
  std::chrono::nanoseconds duration{0};   // 引擎计算出的当前草稿总时长（多轨 + 变速收敛后）
  double progress = 0.0;                  // 归一化进度 [0.0, 1.0]（duration == 0 时为 0.0）
  core::TransportState state = core::TransportState::stopped;
};

// MediaFlowPlayer 同步补充对称的进度回调接口（门面跨 retarget 持久保留回调，锁外去重触发，
// 自然播到片尾结束时保证发出 playhead == duration、progress == 1.0 的终态回调）：
//   using ProgressCallback = std::function<void(const PlayerProgress&)>;
//   void set_progress_callback(ProgressCallback callback);

}  // namespace mediaflow::editor
```

### 6.3 `MediaFlowEditor` 扩展接口

```cpp
enum class EditorTarget : std::uint8_t {
  none = 0,
  player,
  exporter,
};

// 预览目标配置：与 ExportVideoOptions 对称持有预览帧率与视口填充模式。
struct PlayerConfig {
  core::RationalFps fps{30, 1};
  FillMode fill_mode = FillMode::aspect_fit;
};

// EditorConfig 移除原整数 output_fps，草稿与编辑器本体彻底与输出帧率解耦。
struct EditorConfig {
  std::string resource_root;
  draft::AssetOpener* asset_opener = nullptr;
  std::chrono::milliseconds drain_timeout{2000};
  std::chrono::milliseconds refresh_timeout{2000};
};

class MediaFlowEditor {
 public:
  // 1. 轻量克隆：仅复制草稿拓扑、当前 EffectParams 快照与 BackendRegistry，
  //    返回处于 EditorTarget::none 且零重资源的新实例（供桌面端边播边后台导出）。
  core::Expected<std::unique_ptr<MediaFlowEditor>> clone() const;

  EditorTarget current_target() const noexcept;

  // 2. 基础挂载 / 卸载（挂载时按对应 Config 的 RationalFps 设置 EditorRuntime::clock）
  core::Status attach_surface(VideoSurface& surface, hal::IAudioOutput* audio_output = nullptr,
                              PlayerConfig config = {});
  core::Status attach_surface(std::shared_ptr<VideoSurface> surface,
                              std::shared_ptr<hal::IAudioOutput> audio_output = nullptr,
                              PlayerConfig config = {});
  core::Status attach_exporter(ExportConfig config);

  // 卸下当前输出目标（Player 解绑外部 Surface/Audio；Exporter 立即释放 Encoder/Muxer），
  // 但保留底层已热的 Reader / Decoder / Effect 图供后续快速切换。
  core::Status detach_target();

  // 彻底卸载输出目标并销毁全部底层 Reader / Decoder / Effect / 帧缓冲池（如移动端退后台、关闭工程）。
  // 原 detach_surface() 作为兼容接口保留。
  core::Status release_resources();

  // 3. 原位形态切换（移动端主路径：复用热 Reader / Decoder / Effect，并在静默屏障期将
  //    EditorRuntime::clock 切换为目标 Config 的 RationalFps(num, den)）
  core::Status retarget_to_exporter(ExportConfig config);
  core::Status retarget_to_player(VideoSurface& surface,
                                  hal::IAudioOutput* audio_output = nullptr,
                                  PlayerConfig config = {});
  core::Status retarget_to_player(std::shared_ptr<VideoSurface> surface,
                                  std::shared_ptr<hal::IAudioOutput> audio_output = nullptr,
                                  PlayerConfig config = {});

  // 终身稳定门面（与 Editor 同寿，跨 retarget 引用永不悬空；非激活态操作返回 ErrorCode::not_ready）。
  MediaFlowPlayer& player() noexcept;
  const MediaFlowPlayer& player() const noexcept;
  MediaFlowExporter& exporter() noexcept;
  const MediaFlowExporter& exporter() const noexcept;
};
```

---

## 7. 分阶段实施路线（SDD + TDD）

按风险隔离与可测性拆为 4 个递进步骤，每步均配套独立单元测试：

1. **Step 1 — 视频编码 HAL 扩展与 FFmpeg 软编后端落地**
   - 同步扩展 `hal::VideoEncoderConfig`（码控模式 CRF/CQ/VBR/CBR、64 位码率、Profile、速度预设、GOP 间隔/All-Intra、B 帧上限、色彩 VUI）与 `hal::MuxOptions`（`fast_start`、容器元数据、`colr` box）；
   - 实现 `ffmpeg::FFmpegSoftVideoEncoder : public hal::IVideoEncoder`（支持 H.264 / HEVC，自动协商 `libx264`/`libx265` 或内置编码器，处理 `BGRA8 → YUV420P` 转换、多包排空与 `stream_params()` SPS/PPS 提取）；
   - 单测覆盖：校验不同码控档位（如 High vs Low 码率/体积显著差异、All-Intra 每帧关键帧、无 B 帧模式、`fast_start` `moov` 前置），并经 `MultiStreamReader` + `FFmpegSoftVideoDecoder` 回读校验总帧数、分辨率、色彩元数据与单调 PTS。
2. **Step 2 — 既有双图上移至 `MediaFlowEditor` 与特效/渲染组件所有权解耦**
   - 不引入新抽象层：将现有的双图组合（原 [player_graph.hpp](../src/mediaflow/editor/player_graph.hpp) 中的 `VideoFlow` + `AudioFlow` + `FlowEpochBarrier`）从 `MediaFlowPlayer` 内部上移归 `MediaFlowEditor` 直接持有；
   - 解除 `VideoSurface::renderer()` 的所有权倒挂：将特效/合成渲染器（当前为 CPU `DesktopRenderer`，未来对接 GPU `EffectEngine`）一并归 `MediaFlowEditor` 常驻持有，并将 `UploadStage` / `CompositorStage` 绑定到渲染组件的专属 `IGpuContext::executor()`；
   - 支持在不销毁 `Reader / Decoder / EffectEngine`（且保持 `canvas` FBO 尺寸不变）的前提下热切换 `VideoFlow` / `AudioFlow` 的末端 Sink，保持现有 490+ 预览与播控单测 100% 零回归。
3. **Step 3 — `MediaFlowExporter` 离线驱动、编码前重采样、音视频交错与原子落盘**
   - 串接 `TokenPump(export_output)` + `ExportSinkStage`（窗口保序 + CFR 黑帧补齐）+ 编码前 `Resample (canvas → 目标导出分辨率) + ToYuv` + `IVideoEncoder` + `AudioFlow(offline)` + `ffmpeg::AudioEncoder` + `ffmpeg::MuxStage`；
   - 实现音视频窗口协同步进、`start / cancel / wait / snapshot`、同目录 `.part` 临时文件写入、`write_trailer + close` 后原子重命名替换，以及取消/失败时的临时文件清理；
   - 单测覆盖：多轨画中画 + 变速 + 倒放 + 内嵌/独立音频草稿导出成 MP4，回读验证音视频时长一致、无丢帧；校验中途 `cancel()` 零 UAF、不残留 `.part` 文件且**不破坏已存在的同名旧目标文件**。
4. **Step 4 — `MediaFlowEditor::clone()` 与 `retarget` 全闭环 + 平台硬编扩展**
   - 落地 `clone()`、`attach_exporter()`、`retarget_to_exporter()`、`retarget_to_player()`（含终身稳定门面引用安全、`PreviewBookmark` 恢复与解码器实例复用计数断言测试）；
   - 后续按 `BackendRegistry` 渐进接入 Apple `VideoToolbox` 硬编与 CLI 入口。
