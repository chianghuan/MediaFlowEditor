## MODIFIED Requirements

### Requirement: 单轨失败隔离

单条轨道缺失或处理失败 MUST NOT 导致整帧丢弃，也 MUST NOT 中止导出。结果 SHALL 区分三种情形：`missing` 仅表示本帧无活动片段；轨道链内部失败 SHALL 转为成功结果，并按本帧活动片段产出透明占位层（带占位标记）；`failed` 仅保留给连占位都无法产出的情形（如轨道链未成功构建）。占位策略 SHALL 由图装配期显式声明，节点 MUST NOT 依据输出模式分支。

#### Scenario: 单轨解码失败

- **WHEN** 三条轨道中的一条解码失败
- **THEN** 该轨道按本帧活动片段数（1 或 2）产出完全透明的占位层（像素全透明，样本 alpha 保持片段自身不透明度），整帧仍为成功结果
- **THEN** 合成照常进行，其余轨道内容与顺序不变
- **THEN** 占位结果携带标记，失败可被上层观测

#### Scenario: 转场中单侧失败

- **WHEN** 轨道处于 A→B 转场且 B 解码失败
- **THEN** A 仍按转场进度以 alpha = 1 - t 输出，B 以透明占位层参与权重
- **THEN** 画面不得出现因掉层导致的透明度跳变

#### Scenario: 素材无法打开

- **WHEN** 片段引用的素材不存在、已损坏或格式不受支持
- **THEN** 该轨道按失败处理并产出透明占位层，不得降级为 `missing`
- **THEN** 失败仅在该源状态发生变化时上报一次，不逐帧重复上报

#### Scenario: 本帧无活动片段

- **WHEN** 某轨道在本 token 没有活动片段
- **THEN** 该轨道返回 `missing`，不产生占位层，也不计入失败
- **THEN** 其他轨道不受影响

#### Scenario: 占位不可用

- **WHEN** 轨道链未能构建或缺少生成占位所需的时间线信息
- **THEN** 该轨道返回 `failed`，整帧仍不得丢弃
- **THEN** 合成阶段按装配期声明的兜底策略处理

#### Scenario: 轨道尚未就绪

- **WHEN** 某轨道在截止时间前未产出结果
- **THEN** 播放模式可丢弃或复用上一帧；导出必须等待窗口内结果，不得静默跳过
- **THEN** 最终仍无帧时按汇点缺帧处理

#### Scenario: 导出遇失败不中止

- **WHEN** 导出过程中任意轨道出现占位结果
- **THEN** 导出继续进行，提交时间戳严格递增
- **THEN** 不因单轨失败而中断整次导出

## ADDED Requirements

### Requirement: 透明图层与不透明输出

最终渲染目标 MUST 不透明；参与合成的图层 MAY 携带 alpha 并允许透明。透明占位层 MUST 参与图层全序与转场权重，MUST NOT 改变 `(layer, track, clip_id)` 的排序，也 MUST NOT 使整帧输出变为透明。

#### Scenario: 占位层参与排序

- **WHEN** 失败轨道的活动片段带有图层序号
- **THEN** 透明占位层按原 `(layer, track, clip_id)` 位置参与排序
- **THEN** 相邻图层的先后关系与失败前一致

#### Scenario: 空图层集合仍产出背景帧

- **WHEN** 一个 token 下没有任何可合成图层
- **THEN** 合成阶段输出不透明背景帧，不得返回无帧结果
- **THEN** 背景色由项目或合成阶段配置决定

#### Scenario: 画中画透明图层

- **WHEN** 正常图层带有 alpha 且小于 1
- **THEN** 按 alpha 叠加到不透明背景上，输出帧保持不透明

### Requirement: 汇点缺帧处理

汇点（预览与导出）收到 `missing` 时 SHALL 输出上一可用帧；没有上一可用帧时 SHALL 输出透明帧。上一可用帧 MUST 在 epoch 变化、seek 以及导出续导后的首帧失效。迟到被跳过的 token 与取消的 token MUST NOT 更新上一可用帧。汇点最多驻留一帧，并在释放时归还帧池。

#### Scenario: 冻结上一帧

- **WHEN** 预览连续收到 `missing`
- **THEN** 呈现内容保持为上一可用帧，不出现黑帧或清屏

#### Scenario: 无上一帧可用

- **WHEN** 启动后首个 token 即为 `missing`
- **THEN** 输出透明帧，在不透明目标上表现为背景色
- **THEN** 导出继续，不中止

#### Scenario: 上一帧随 seek 失效

- **WHEN** seek 之后首个 token 为 `missing`
- **THEN** 不得复用 seek 之前的帧
- **THEN** 按无上一帧处理，输出透明帧

#### Scenario: 导出续导首帧缺失

- **WHEN** 从检查点恢复导出且首帧为 `missing`
- **THEN** 输出透明帧而不是中止或补写旧帧
- **THEN** 提交时间戳从检查点之后继续严格递增

#### Scenario: 跳过与取消不污染上一帧

- **WHEN** token 因迟到被跳过或因代次失效被取消
- **THEN** 不呈现、不提交，也不更新上一可用帧

#### Scenario: 冻结帧的时间戳

- **WHEN** 汇点以上一可用帧代替 `missing` 输出
- **THEN** 提交使用当前 token 的时间戳，输出序列仍严格递增
