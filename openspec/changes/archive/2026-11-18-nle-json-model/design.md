## Context

现有运行时模型是 [core::Timeline](file:///e:/work/NodeGraph/src/mediaflow/core/timeline/timeline.hpp)：片段以纳秒表达，`source_in` 是时间线上的源时刻，`reversed` 时 `source_out < source_in`；片段自带 `layer`，合成按 `(layer, track, clip_id)` 全序排序（[effect_stage.cpp](file:///e:/work/NodeGraph/src/mediaflow/core/runtime/effect_stage.cpp#L13-L18)），与合成器输入顺序无关。每拍由 `resolve_clip_requests` 展开为逐轨 [ClipRequest](file:///e:/work/NodeGraph/src/mediaflow/core/runtime/token.hpp#L56-L66)，图由 [FlowCompiler](file:///e:/work/NodeGraph/src/mediaflow/core/runtime/flow_compiler.hpp) 按 `TrackId` 增量复用。

工程当前没有 C++ JSON 依赖，也没有 `third_party/`；构建强制 C++20 与告警即错误。[ProjectOptions.cmake](file:///e:/work/NodeGraph/cmake/ProjectOptions.cmake) 指出 Android 侧可能以 `-fno-exceptions` 编译，错误统一通过 `Status`/`Expected` 传递。

动机与范围见 [proposal.md](proposal.md)；行为契约见 [specs/nle-draft-model/spec.md](specs/nle-draft-model/spec.md)。

## Goals / Non-Goals

**Goals:**

- 用一份平台无关的 JSON 契约描述简单剪辑：画布、素材、视频/音频轨道、片段、`transform`。
- 加载即翻译：不产生与运行时重复的文档对象，直接得到时间线片段、资源映射、轨道顺序与渲染参数快照。
- 参数类与结构类更新有明确且不同的传播路径，参数编辑不打断播放。
- 依赖被限制在单个翻译单元，公开头文件不暴露 JSON 库类型。

**Non-Goals:**

- 转场、关键帧、变速曲线、音频效果（`gain/fade/pan`）、`fit` 附件。
- 导出/播放 profile（帧率、分辨率、采样率）与导出管线。
- 草稿序列化/保存：引擎只消费，生产端负责写。
- 预览程序改为读取草稿；接入留作后续变更。

## Decisions

### D1. JSON 库选 nlohmann/json，且只在一个 TU 内可见

选型理由：维护活跃、文档成熟、API 对“小 schema + 大量可选字段”的容错读取更省代码。RapidJSON 在 `-fno-exceptions` 下更天然，但上游长期停滞；草稿解析不是热路径。

约束：

- 公开头文件不得包含 `nlohmann/json.hpp`；只有 `draft_loader.cpp` 包含它。
- 解析使用非抛出重载 `parse(begin, end, nullptr, false)`，拒绝 `discarded`；字段一律经过本模块的类型检查助手，禁止未检查的 `get<T>()` / `at()`。
- 禁用异常时定义 `JSON_NOEXCEPTION`，此时错误路径会 `abort()`，因此“先检查类型再取值”是硬性规范，并由异常输入测试覆盖。
- **不实现保存**，因此不引入 `ordered_json`，也不存在字段顺序契约；加载器忽略未知字段。

### D2. 草稿用整数毫秒，运行时用纳秒

移动端剪辑草稿普遍以毫秒为最小单位；引擎内部已是纳秒，只在翻译入口做一次换算：`ns = ms * 1_000_000`。草稿不携带 `timebase` 或帧率，避免把“存储精度”和“输出节奏”混在一起。

备选：整数 tick + timebase（移动端生产者不这么写）；直接存纳秒（数值大、可读性差）。

### D3. 素材全局表 + 两段式路径解析

`assets[]` 是全局素材表，片段用 `asset` 引用；同一素材可被多个片段复用，替换素材只改一处。路径为 POSIX 风格相对路径。

跨平台差异被抽成两个独立步骤，都不属于模型层：

```
draft asset.path (POSIX 相对)
  --PathResolver(base_dir, path)-->  平台路径            (纯函数，可单测)
  --AssetOpener(平台路径, asset id)--> SourceId | 失败    (宿主注入，触碰平台)
```

- `PathResolver` 只做拼接与相对路径合法性检查，不访问文件系统。
- `AssetOpener` 由宿主提供（iOS 沙箱、Android asset manager、桌面文件系统），负责探测与建源。
- 素材无法打开时该片段不进入时间线并产生警告；草稿本身不被修改。

备选：路径直接挂在片段上（重复、难去重）；模型层内做平台判断（违反平台无关约束）。

### D4. 方向用显式 `reverse`，`in/out` 永远升序

草稿里 `source.in < source.out` 只表达“取哪一段”，方向由 `reverse` 决定；翻译到内核时一次映射：

```
forward:  Clip.source_in = source.in     Clip.source_out = source.out    reversed = false
reverse:  Clip.source_in = source.out    Clip.source_out = source.in     reversed = true
```

理由：避免 `in > out` 的反直觉写法；UI 切换方向只翻转布尔值；内核“起点在区间末端”的语义被隔离在翻译处。

### D5. `canvas` + 归一化 `translate` + 相对素材的 `scale`

- `translate`：图层左上角的画布归一化位置（`0..1`，原点左上）。
- `scale`：素材原生像素倍数（`1.0` = 原始尺寸）。

翻译时 `translate_px = (translate.x * canvas.width, translate.y * canvas.height)`，`scale` 原样进入 `LayerTransform`。该换算只依赖草稿自身，不依赖素材探测结果。

理由：`translate` 归一化让同一草稿在不同导出分辨率下位置一致；`scale` 与合成器坐标完全一致，不需要隐藏的自动适配规则。

备选：`scale` 按画布归一化（异宽高比时需额外 `fit` 规则）；全像素坐标（导出分辨率变化时要重算）。

### D6. 宽容加载的边界：结构错误失败，语义异常降级

```
JSON 语法 / 顶层结构 / tracks 缺失  ->  Expected 错误（不产生任何构建结果）
单个对象语义异常                    ->  跳过 / 归一化 / 忽略 + warning
```

- 跳过：轨道与片段类型不匹配、`in == out`、`end <= start`、未知轨道/片段类型、素材无法打开。
- 归一化：`speed <= 0` 或无值按 `1.0`；`in > out` 交换并告警。
- 忽略并告警：未知 attachment 类型、音频片段上的 `transform`、版本高于当前支持。
- 速度优先：`speed` 原样保留，片段时长取时间线窗口 `end - start`，源区间另一端按「窗口 × 速度」推导。窗口与草稿源区间不一致时，实际播多播少由解码层按素材边界收敛为 `no_material`。用户编辑以窗口为主；生产端调整 `speed` 时同步改写窗口。

返回 `Expected<LoadResult>`，`LoadResult` 携带翻译产物与 warning 列表；warning 不阻断加载。

### D7. 不设中间文档结构，加载直接产出运行时产物

引擎只需要“能播放/能导出”的形态，草稿 JSON 本身是可持久化真相，内存里再镜像一份 `Draft` 只会带来第二套时间与层级语义。

```
draft.json
  --parse-->  TrackSpec[] / AssetSpec[] / ClipSpec[]        (局部、立即消费的视图)
  --translate--> Timeline + AssetIds + TrackKinds + TrackOrder + EffectParams + warnings
```

- `ClipSpec` 等只是解析过程中的栈上视图，不作为公开模型，不跨模块传递。
- `LoadResult` 是翻译产物，不是文档模型：不重复保存 `timeline.start` 等字段。
- 轨道/片段/素材的 id 保持草稿原值到运行时映射，避免运行时再引入一套编号。
- 音频轨道与音频片段当前只被解析和校验，不进入 `Timeline`（尚无音频管线），并产生一条“未接入”警告。

备选：定义完整 `Draft` 模型再编译（类型安全，但两套语义需长期同步）。

### D8. 渲染参数是独立抽象，`EffectStage` 是链上唯一切面

理想装配里没有逐轨参数包装阶段：每轨链止于上传，合成节点是唯一能同时看到「全部轨道帧 + 本拍 clip 计划 + 参数版本」的地方。

- 翻译期把 attachment 组装为不可变 `EffectParams`，以 `(track, clip_id)` 为键；控制面持有可原子替换的版本指针。
- `EffectStage::on_execute()` 入口读取一次版本，生成本拍副本（clip 计划 + 参数视图），再交给 `join_tracks` 扇出。
- 汇合后，对「状态 ok、只有帧、没有样本」的轨道，`EffectStage` 物化为 `LayerSample`：`track` 取汇合顺序，`clip/layer` 取副本中的 `ClipRequest`。
- 参数由同一节点在 `on_render()` 应用（生成 `RenderLayer.transform` / alpha）。
- 转场将来返回 A/B 两个样本时仍走既有样本路径；物化只覆盖「一轨一帧」的普通情形。

为什么现在必须有 `PreviewTrackStage`：`UploadStage` 只返回 `FrameRef`（`samples` 为空），而 `EffectStage` 只收集上游样本，所以必须有人在轨内把帧包成样本。把包装搬进合成器后，这个阶段失去存在理由；`sample.clip = track`、`layer = 0` 这类预览妥协也一并消失。

为什么不把参数放进 `Token`：发放器（`TokenPump`）会因此依赖渲染子系统；且 token 在 fan-out 后是共享的 const 对象，写入需要额外同步。放在合成器入口既保持单点读取，又让已在解码流水线里的帧用上新参数，陈旧窗口从“整条流水线深度”缩到“合成器之后的队列深度”。

一致性：解码只消费同一份副本里的 clip 计划，参数只被合成器读一次，不存在两个步骤各读一次。

演进路径：`EffectParams` 的类型与内部布局可在 EffectSDK 落地时整体替换；EffectSDK 也在同一个切面消费全部样本纹理，“读一次、应用一次”的接口不变。

### D9. 参数换版本，结构换代次

两种更新的传播路径不同：

| 变更 | 机制 | 生效点 | 图 |
| --- | --- | --- | --- |
| 参数（transform / 未来特效） | 控制面原子替换 `EffectParams` 版本 | 下一次进入合成器的 token | 不重建 |
| 结构（轨道/片段增删、边界） | `epoch` 换代 + `FlowCompiler::compile()` | 丢弃在途 token | 按 `TrackId` 增量复用 |

- 读取只在合成器入口发生一次，clip 计划与参数来自同一版本；不存在“旧结构 + 新参数”或同帧跨步骤读到两版。
- 参数编辑退化为换一个指针：不重建链、不触碰任何阶段实例、不取消在途 token。
- 效果延迟 = 合成器之后的队列深度 × 帧间隔，与解码流水线深度无关。
- 导出需要确定性：作业期间钉住一个参数版本，避免调度导致同一帧两次产出不同结果。

### D10. TrackId 稳定、轨道顺序原样保留、层级由 layer 决定

- 草稿轨道 MUST 带生成端给出的稳定 `id`；加载器不按数组下标生成 id，也不按 id 排序。
- `tracks[]` 顺序即界面回显顺序，翻译产物显式携带 `TrackOrder`（`TrackId -> 下标`），宿主据此渲染轨道列表。
- 渲染层级由片段 `layer` 决定；`EffectStage` 已按 `(layer, track, clip_id)` 全序排序，与轨道显示顺序、合成器接入顺序都无关。
- `FlowCompiler` 复用按 `TrackId` 匹配，稳定 id 正好满足；草稿重排轨道不会触发链重建。仅当轨道集合增减时才创建/移除对应链。
- 空轨道不建链（`FlowCompiler` 目前从片段推导轨道集合）；等到该轨道出现片段时再创建。

### D11. 版本与向前兼容

顶层 `version` 当前为 `1`；加载器忽略未知字段，`version` 缺失按 `1` 处理并告警，高于当前支持时告警但继续尽力加载。生产端可以先加字段，引擎不会因此拒绝草稿。

## Risks / Trade-offs

- **[nlohmann 在 `-fno-exceptions` 下的 abort 路径]** → 只使用非抛出 `parse`，字段访问全部经过类型检查助手，并用异常输入测试覆盖；实现被限制在 `draft_loader.cpp`，必要时可替换库。
- **[`scale` 相对素材像素，换源后构图变化]** → 选择“与合成器一致”的代价；未来用独立 `fit` 附件解决自动铺满，不改 `transform` 语义。
- **[毫秒精度不足以表达亚毫秒裁剪]** → 对简单剪辑可接受；若需提升，走 schema 版本升级。
- **[不做一致性校验，`end` 与源区间可能矛盾]** → 以时间线窗口为准，源区间越界由解码层返回 `no_material`。
- **[相对路径未做沙箱，`..` 可越出草稿目录]** → 草稿被信任为自家生产端产物；接收外部草稿时由应用层加约束。
- **[轨道显示顺序与渲染层级可能不一致]** → 这是两个独立契约；生产端若希望“上排即上层”，自行按轨道顺序赋 `layer`，引擎不做隐式推导。
- **[`EffectParams` 版本切换频繁时的分配开销]** → 版本表规模与片段数同阶，替换只移动一个指针；若未来 EffectSDK 模型很大，可改为“基线 + 增量补丁”。
- **[渲染入口读到的版本取决于调度]** → 这是参数类“最后写入生效”的语义；导出作业钉住版本以保证确定性。
- **[合成器之后的步骤重读版本源会分叉]** → 参数只允许在合成器入口读一次；后续步骤若需要，必须由合成器随结果显式下传。
- **[vendored 头文件体积与编译时间]** → 限制在单一 TU。

## Migration Plan

纯新增，不改变现有播放语义：

1. 引入 `third_party/nlohmann`，把草稿源文件并入 `mediaflow_core`，接入现有测试。
2. 落地 `PathResolver`、`AssetOpener` 接口、加载器与 `EffectParams` 版本源；未发布版本时等价于单位变换。
3. `EffectStage` 在入口读取版本、把轨道帧物化为图层样本并在 `on_render` 应用参数；删除 `PreviewTrackStage`，预览的两路构图改由版本源提供。
4. 预览改为从草稿装配留到后续变更，届时只替换装配代码；导出在作业期间钉住版本。

回滚：删除 `src/mediaflow/draft/`、`third_party/nlohmann/`、测试源与对应 CMake 行，并还原 `EffectStage`/`CompositorStage` 的参数读取即可。
