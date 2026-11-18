## Context

当前唯一可用的播放装配在 [apps/preview/main.cpp](file:///e:/work/NodeGraph/apps/preview/main.cpp)：约 500 行 `wmain` 内联代码负责建执行器、开 reader、手工连接 `demux → decode → color → upload → compositor → sink`、发布 `EffectParamsVersion`、驱动 `Transport` 与 `TokenPump`、处理时间线尾与排空。`Transport`、`TokenAdmission`、`TokenPump`、`FlowCompiler`、`PreviewSinkStage`、`EffectParamsVersion` 都已具备，缺的是一个把它们组织成可复用对象边界的层。

草稿模型已归档在主 spec [nle-draft-model](file:///e:/work/NodeGraph/openspec/specs/nle-draft-model/spec.md)：加载直接产出 `Timeline + AssetIds + TrackKinds + TrackOrder + EffectParams + warnings`，没有中间文档对象，正好可作为编辑器的内容来源。

约束：核心层平台无关、无 ffmpeg 依赖；平台差异只能经能力查询与抽象接口暴露；构建开启告警即错误，Android 侧可能 `-fno-exceptions`。

## Goals / Non-Goals

**Goals:**

- 一份草稿字符串 + 一个平台输出面即可播放，宿主不接触执行器、图与时钟。
- 播放器生命周期按需创建、可完整拆除，销毁顺序由播放器保证。
- `play / pause / seek / stop / set_loop` 语义稳定，暂停恢复、定位与循环都不重建图。
- 预览程序重写为该 API 的薄外壳，验证接口可用性。

**Non-Goals:**

- scrub（另开 scrub optimization change；本轮连 API 都不放）。
- 音频解码、混音与音画同步（仅预留空实现入口）。
- 播放中热更新草稿（`load` 仅允许停止态）。
- 多 player、多窗口、导出管线改造。
- 帧率自适应或 display link 驱动的时钟。

## Decisions

### D1. 独立 `mediaflow_editor` 目标，core 不含 ffmpeg

新增 `src/mediaflow/editor/` 与目标 `mediaflow_editor`，链接 `mediaflow_core`、ffmpeg 与 pipeline。理由：编辑器必然依赖 demux/decoder 与合成阶段，而 `mediaflow_core` 必须保持平台无关且无 ffmpeg；把编辑器塞进 core 会污染底层，放进 apps 则无法被移动端复用。

备选：直接扩展现有 `mediaflow_pipeline` 目标（职责混杂，pipeline 不应知道草稿与播控）。

### D2. 合成输出固定为画布尺寸，输出面负责缩放

草稿翻译期已把 `translate` 按画布换算成像素、`scale` 相对素材像素（见 nle-draft-model D5）。若合成按视口尺寸出图，图层位置会整体错位。因此合成始终按 `canvas` 产帧，输出面等比缩放并留边呈现。

备选：合成按视口出图（需要把归一化位置再次映射，语义分裂）；v1 强制视口等于画布（移动端不可行）。

### D3. 输出面 = 呈现入口 + 渲染设备 + 拆除钩子

`VideoSurface` 继承既有 [IFramePresenter](file:///e:/work/NodeGraph/src/mediaflow/core/runtime/frame_output.hpp#L15-L21)，并扩展三项：

- `info()`：视口尺寸，供呈现缩放。
- `renderer()`：`hal::IRenderer&`，上传与合成需要；移动端该设备与原生视口绑定。
- `on_flow_destroy()`：图析构前的拆除回调，替代预览里手工调用的 `release_resources()`。

理由：纹理池在渲染设备内，池中空闲纹理持有上游阶段池的 `FrameRef`；若图先于渲染设备释放会访问已销毁的池。把拆除钩子放进输出面，宿主不需要知道这个顺序。

备选：输出面只负责 `present`、渲染设备由编辑器另建（移动端无法把设备与视口解耦）；播放器直接持有桌面渲染器（编辑器就依赖平台实现，违反 D1）。

### D4. Player 持有一次播放会话，pump 需要重定基准

`TokenPump` 的 `start()` 只允许调用一次（`started_` 置位后直接返回 0），而暂停恢复、seek、循环都要求以新的起始帧号重新发放。设计上：

- Player 每次进入播放态建立一次「会话」：设 `Transport` 状态为播放，按播放头换算起始帧号，起泵并预卷。
- 暂停即结束会话：停泵、允许在途 token 完成呈现；播放头保留。
- seek 换代次并清空旧会话在途 token，再从目标起新会话。
- 循环在尾部等价于一次 `seek(0)` 后起新会话。

`TokenPump` 因此需要按起始帧号重定基准的新入口（重置 `next_index_` 并允许重新 `start`）；这是本变更唯一需要改核心层的点。

备选：pump 常驻、暂停只靠不调用 `pump()`（无法停止预卷与在途请求，暂停语义不干净）；每次重建 `FixedIntervalClock` 并加偏移（时间戳换算分散到两个对象）。

### D5. 状态机与结尾语义

| 事件 | 状态 | 播放头 |
| --- | --- | --- |
| `play()` | playing | 不变；已在尾部则归零 |
| `pause()` | paused | 不变 |
| `seek(t)` | 保持 | 收敛到 `[0, duration]` |
| `stop()` | stopped | 0 |
| 自然到尾 | paused | duration |
| 循环到尾 | playing | 0，旧会话失效 |

自然结束刻意不同于 `stop()`：编辑器习惯是把最后一帧留在画面上、播放头停在尾部；`stop()` 是显式回到起点。二者在实现上是两个出口，不能共用清零路径。

### D6. 图由草稿驱动，按轨道复用

Player 用 [FlowCompiler](file:///e:/work/NodeGraph/src/mediaflow/core/runtime/flow_compiler.hpp) 装配：

- 轨道工厂：按 `TrackId` 建 `DemuxStage → VideoDecodeStage → ColorConvertStage → UploadStage`，读取源为该轨道独占的 `MultiStreamReader`（同一素材被多轨引用也各开一路）。
- 合成工厂：建 `CompositorStage`，输出配置取草稿画布，传入 `EffectParamsVersion` 指针；末端接 `PreviewSinkStage`，其 presenter 即输出面。
- 素材表：编辑器持有 `SourceId → 平台路径 + 容器信息`，轨道工厂据此创建读取源；切换片段到另一素材时沿用同一读取阶段还是重建链由 `FlowCompiler` 的轨道集合变化决定。

`load()` 在停止态重新翻译草稿并调用 `compile()`；仅参数变化不经过 `compile`，继续走版本替换。

### D7. 生命周期与销毁顺序

编辑器持有线程池与各 strand，播放器持有控制面、准入、泵、驱动线程与图。释放顺序固定为：

```
stop() -> 排空准入槽位 -> 等待在途 token 结束
      -> 停驱动线程 -> surface.on_flow_destroy()
      -> 析构 Flow/阶段 -> 释放播放器对 surface 的引用
```

输出面由宿主创建且必须晚于播放器释放；编辑器析构时若仍有播放器，按同一路径释放。

### D8. API 形态与线程契约

采用两段式初始化：`create(config)` 建立环境，`load(json)` 提供或更新内容，`attach_surface(surface)` 绑定输出并创建播控面板。编辑器是草稿加载/更新的主体；播放器只是编辑器的薄附件，宿主经 `editor.player()` 访问播控命令。宿主可只创建编辑器用于取时长、轨道顺序与告警，不绑定输出面。

播放控制方法同步返回：内部向控制 strand 投递任务并等待结果。调用方不得在控制 strand 或呈现回调内调用，否则死锁；该约束写入头文件注释。只读属性（状态、播放头）返回原子快照，可跨线程调用。

音频接口 `set_volume(float)` / `set_mute(bool)` 本轮为空实现，返回成功，文档标注待音频管线接入。

### D9. 验证方式

- 假输出面：记录呈现次数与最后一帧尺寸，驱动状态机用例（暂停保留、定位刷新、停止归零、自然结束、循环）。
- 图装配用例：两条轨道引用同一素材时读取游标独立；停止态重新加载仅新增轨道建链。
- 预览冒烟：用已有素材与测试图卡各跑一次，确认画面与统计行为不退化。

## Risks / Trade-offs

- **[pump 重定基准与预卷的配合]** 每次新会话都会预卷 `capacity-1` 个 token；若起始帧号换算错误会出现重复帧或跳帧。→ 以播放头/帧间隔统一换算起始帧号，并用暂停恢复与循环用例覆盖。
- **[播放态 seek 的排空延迟]** 换代次后旧 token 仍占用准入槽位，新会话可能短暂拿不到槽。→ 沿用 `TokenAdmission` 的批量取消与有界等待，超时仅记录不阻塞 UI。
- **[CPU 缩放开销]** 输出面每帧做一次画布→视口缩放。→ v1 用整数倍/最近邻或简单双线性，后续由 GPU 输出面替换，接口不变。
- **[单 player 限制]** 同时预览与外部投屏需要两个 player。→ 本轮明确拒绝，接口未来可扩展为按 surface 取 player，不破坏现有签名。
- **[自然结束时最后一帧与后续 seek]** 暂停态停在尾部时，输出面仍持有该帧；`play()` 归零后新会话首帧到达前可能保留旧画面。→ 首帧呈现前由汇点保持上一帧，属于既有呈现语义。
- **[无 scrub]** UI 拖动只能退化为 `seek` 连续调用。→ 明确记录为独立 change，本轮不做半成品。
- **[`load` 仅停止态]** 播放中改草稿需要先 `stop()`，会打断播放。→ 与产品预期一致（本轮不追求热更新），后续单独设计。

## Migration Plan

纯新增 + 预览重写，不改变既有播放语义：

1. `TokenPump` 增加重定基准入口并补单测，既有调用保持原行为。
2. 建立 `mediaflow_editor` 目标与 `VideoSurface` 抽象，桌面实现放在 `platform/desktop_preview/`。
3. 实现 Editor（环境、加载、素材表、执行器）与 Player（会话、状态机、图装配、销毁顺序）。
4. 用新 API 重写 `apps/preview/main.cpp`，删除首帧预检、尺寸推导、手工连边与画中画特例；测试图卡模式改为直接构造迷你草稿或保留专用路径。
5. 全量构建、单测与两种预览模式冒烟。

回滚：删除 `src/mediaflow/editor/` 与对应目标、桌面输出面实现，恢复 `apps/preview/main.cpp`，撤销 `TokenPump` 新增入口。
