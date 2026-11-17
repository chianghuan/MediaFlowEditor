## Context

现状见 [proposal.md](proposal.md) 的 Why。与设计相关的既有约束：

- `StageResult` 已有 `ok / missing / failed / skipped / cancelled` 五种状态，所有消费方以 `status != ok` 作为失败分支；
- 轨道链输出 `samples`（每 token 最多 2 个 `LayerSample`），合成阶段据此按 `(layer, track, clip_id)` 全序渲染；
- 占位目前由 `EffectStage::on_placeholder` 在合成阶段按轨道提供，拿不到本帧的活动片段；
- 汇点在 `missing` 或无效帧时直接返回，不产生替代内容；
- 帧载荷由 `FrameBufferPool` 按 `BufferTraits` 创建，句柄为原子引用计数，可跨执行器释放。

平台约束：透明纹理与合成仍在渲染后端抽象之后，核心层只持 `FrameRef`，不引入平台 SDK 头文件。

## Goals / Non-Goals

**Goals:**

- 失败占位在轨道链内完成，转换过程不丢帧、不中止导出。
- 汇点的冻结与透明兜底对预览、导出行为一致，且不污染 seek 后的画面。
- 所有兜底都显式可观测，失败不被伪装成「本来没内容」。

**Non-Goals:**

- 不定义草稿模板中「空素材槽位」的时间线表达（后续单独提案）。
- 不把失败原因做成完整的错误码体系，只补足区分「源不可用」与「执行失败」。
- 不改变迟到 token 跳过、取消、槽位背压的既有语义。

## Decisions

### D1 占位用 `ok + placeholder` 标记，不新增 `StageStatus`

`StageResult` 增加 `bool placeholder = false` 与 `success_placeholder(samples)` 构造。理由：现有所有路径按 `status != ok` 分支，新增枚举值会被漏检；`ok` 保证合成照常进行。

备选：新增 `StageStatus::degraded`，被否——需要改动每个状态判断点，且容易与 `missing` 混淆。

### D2 透明帧用共享的 1×1 预乘透明纹理

`TransparentFrameProvider` 每个渲染后端/帧池一份，输出 1×1、预乘 RGB=0、alpha=0、采样方式 clamp 的纹理，以引用计数共享。理由：像素全透明时采样结果与分辨率无关，合成器无需感知占位；`LayerSample` 始终持有有效 `FrameRef`，避免每个使用方写空帧分支。

备选：空 `FrameRef` + `transparent` 标志——每处采样都要分支，易漏；全尺寸透明帧——每次失败都占一块显存，且要按输出规格反复分配。

### D3 占位在轨道链末端生成，`EffectStage` 只做最后兜底

只有链条知道本 token 的活动片段与 clip 元数据，因此占位层由链末端生成（每个活动片段一个，最多 2 个），随后走正常 `samples` 通道。`TrackFallbackConfig` 的策略语义收窄为「链条返回 `failed` 时合成阶段怎么办」。

备选：继续在 `EffectStage` 里按轨道占位——无法表达转场的两层，被否。

### D4 占位层内容全透明，但样本 alpha 保持片段自身不透明度

转场权重由合成器按 clip 区间与 token 时间计算；占位层的作用是「占住该片段在图层全序中的位置」。若把 `LayerSample::alpha` 置 0，采用直通 alpha 混合的合成器会把该层完全跳过，另一侧无法按 `1 - t` 衰减，画面跳变。因此：

- 纹理像素全透明（预乘 RGB=0，alpha=0）；
- 样本 `alpha`、`layer`、`track`、`clip`、`transform` 保留片段原值；
- 合成器对占位层照常采样与混合，结果自然为「该侧没有内容」。

### D5 汇点持有单帧 `FrameHold`，按 epoch 失效

预览与导出各自持有一个 `FrameHold { FrameRef frame; uint64_t epoch; bool valid; }`：

- `ok` 且呈现/提交成功 → 更新；
- `missing` → 有效则复用，无效则输出按输出规格懒创建的全尺寸透明帧（只创建一次，随汇点释放）；
- `skipped` / `cancelled` / `failed` → 不更新、不复用（`failed` 仍走错误路径，不是缺帧）；
- `token.epoch != hold.epoch`、`abort()`、`resume()` → 失效并释放引用。

全尺寸透明帧只用于「无上一帧」的兜底，不能复用 1×1 纹理：导出编码器要求帧尺寸与输出规格一致。

### D6 失败观测按源状态迁移上报

`StageError` 增加 `source_unavailable`，用于打开失败、格式不支持、容器损坏；解码器运行期错误仍用 `execution_failed`。链末端维护按 `(TrackId, SourceId)` 的健康状态（healthy / degraded / unavailable），仅在状态变化时调用 `TrackFailureSink`；每帧只在 `StageResult` 上带 `placeholder` 标记与占位层数，供指标累计。

### D7 占位策略仍是装配期参数

`TrackFallbackConfig` 由图装配期注入，节点不读取 `output_kind`。导出与预览共用同一策略，差异只体现在汇点的提交方式上。

## Risks / Trade-offs

- [透明占位把损坏素材伪装成空内容] → `placeholder` 标记 + 状态迁移事件 + 每帧占位层数指标，调试面板可区分。
- [1×1 纹理在某些后端不可采样] → 由后端能力查询声明是否支持最小尺寸纹理；不支持时退化为全尺寸透明帧。
- [汇点驻留一帧延长缓冲生命周期] → 仅在 `ok` 后驻留一帧，epoch 变化立即释放；帧池水位指标会体现 +1 的驻留。
- [冻结掩盖时间线空洞，导出画面停住] → 这是产品选择（优于漏帧）；后续如需可见提示，可在合成层叠加调试图案，不影响本设计。
- [占位需要活动片段信息，链构建失败时拿不到] → 明确回退为 `failed`，由 `EffectStage` 的兜底策略处理。
- [续导首帧缺帧] → 检查点不含帧内容，明确规定输出透明帧，不补写旧帧。

## Migration Plan

1. 先落 `StageResult` 标记、`StageError::source_unavailable` 与汇点 `FrameHold`——不依赖真实解码链，可先行验证。
2. 再接 `TransparentFrameProvider` 与链末端占位，依赖 `video-decode-pipeline` 的链实现；在此之前占位路径由单测的假链覆盖。
3. 现有 `TrackFallbackConfig::placeholder` 保留，未接入占位的链行为不变，可逐链灰度。

## Open Questions

- 透明占位是否需要效果节点参与（例如给占位加棋盘格提示）——属于后续合成层可选项，不影响规格与任务拆分。
- 全尺寸透明帧的色彩描述取输出规格还是项目色彩空间——可随导出配置定型，首个实现取输出规格。
