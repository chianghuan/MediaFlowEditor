# video-flow Specification

## Purpose
定义播放器组合根、视频类型化图以及跨音视频共享的 Source 与 epoch 协调边界，使视频保持既有帧处理行为，并为独立音频图提供一致的读取、取消和生命周期语义。

## Requirements

### Requirement: 播放器组合根与视频图分离

播放器装配层 SHALL 区分「拥有播放会话资源的组合根」与「执行视频请求的 DAG」。组合根 SHALL 持有视频图、共享 Source 资源和 epoch 协调者，并允许后续音频图作为独立参与者加入，MUST NOT 要求音频阶段进入视频 DAG 或返回视频帧结果。

视频图 SHALL 只编译视频轨；音频轨、无视频链的纯音频轨 MUST NOT 被送入视频解码或视频合成节点。

#### Scenario: 混合轨道装配

- **WHEN** 播放器内容同时包含视频轨与音频轨
- **THEN** 视频 DAG 只包含视频轨终端链
- **THEN** 音频轨由独立音频参与者处理，其缺失视频源不导致视频图误建音频解码链

#### Scenario: 纯视频兼容

- **WHEN** 播放器内容只有视频轨且未装配音频参与者
- **THEN** 视频编译、执行、呈现与导出行为保持既有语义

### Requirement: 视频类型化请求与结果

公共图控制面 SHALL 携带请求标识、epoch、输出模式、截止时间与取消视图；视频请求 SHALL 在此基础上表达一个时间线帧时刻及其片段计划，视频结果 SHALL 只承载帧或有序图层样本与处理状态。

公共 DAG、构建、Executor 调度、取消和指标能力 SHALL 与视频载荷解耦，使其他媒体类型能定义自己的请求与结果，MUST NOT 以空帧、特殊图层或强制转换复用视频结果表达其他载荷。

#### Scenario: 单请求产生单帧

- **WHEN** 驱动方向视频图发放一个有效视频请求
- **THEN** 图末端最多产出与该请求时间线时刻对应的一帧
- **THEN** 请求完成后释放其并发槽位

#### Scenario: 公共控制面取消

- **WHEN** 任一类型化请求的 epoch 已失效或取消视图触发硬取消
- **THEN** 公共调度层按统一取消语义结束请求，不输出载荷并归还槽位

### Requirement: Source 唯一性与串行访问

同一播放器图会话内，同一 SourceId SHALL 只对应一个容器读取器和一个文件读取位置；视频轨与后续音频轨 SHALL 按 SourceId 共享，MUST NOT 按 TrackId 或媒体类型重复打开同一来源。

所有读取、定位与刷新 SHALL 经该 Source 的串行门控以事务执行，每次操作 SHALL 携带调用方 epoch 与逻辑游标。门控 MUST 防止并发直调和旧代次操作进入读取器，但 MUST NOT 把互斥锁本身视为代次失效机制。

共享 Source 的缓存 SHALL 有界：门控按 Source 执行预算，压力下 MUST 背压或按声明策略处理，MUST NOT 让未被任何消费者订阅的流无界累积。Source 定位 SHALL 能打断在途阻塞读取，使 barrier 的定位事务有界返回。

#### Scenario: 多轨引用同一素材

- **WHEN** 两条视频轨与一条音频轨引用同一 SourceId
- **THEN** 该播放器会话只打开一个容器读取器
- **THEN** 各消费者按流类型取得数据，文件句柄数量不随轨道数增长

#### Scenario: 预算压力

- **WHEN** 某条流的数据持续未被消费者取走并达到该 Source 的预算
- **THEN** 门控不再前移读取，而是报告暂时不可前进或按声明策略丢弃
- **THEN** 未被订阅的流不会随播放时长无界占用内存

#### Scenario: 阻塞读取被定位打断

- **WHEN** barrier 需要对正在阻塞读取的 Source 执行定位
- **THEN** 在途读取在有限时间内返回取消状态
- **THEN** 定位/刷新随后执行一次，abort 复位后正常读取恢复

#### Scenario: 旧代次读取被拒绝

- **WHEN** 一个旧 epoch 的读取事务在 seek 后才尝试进入 Source 门控
- **THEN** 该事务不读取或移动共享游标，并返回取消状态

### Requirement: 共享 Source 的逻辑游标正确性

多个消费者以不同源区间读取同一 Source 时，系统 SHALL 通过串行事务协调定位、读取与相关队列状态，保证每个消费者获得自己请求区间的数据，MUST NOT 将另一消费者的游标或已失效队列数据当作当前结果。

#### Scenario: 同源不同区间

- **WHEN** 两个视频链分别请求同一素材的不同源区间
- **THEN** 两链输出与各自独立读取相同区间时的帧序列一致
- **THEN** 不发生数据竞争、队列串扰或静默 EOS

#### Scenario: 音视频共享游标

- **WHEN** 音频与视频消费者交替读取同一 Source
- **THEN** 每次读取都属于明确的逻辑游标与 epoch
- **THEN** 一路解码延迟不会改变另一路请求的目标位置

### Requirement: Transport epoch 与跨图 barrier

Transport SHALL 是播放会话 epoch 的唯一权威。seek 与 speed 突变 SHALL 先递增 epoch，再由跨图 barrier 协调所有已注册参与者：停止发放新请求、取消并收束旧请求、停顿音频预渲染、对每个共享 Source 执行一次定位/刷新事务、清理两图处理历史，全部完成后 MUST 才允许新 epoch 请求恢复。

旧 epoch 的视频帧、音频样本、Source 数据和设备排队样本 MUST NOT 在新 epoch 输出。仅 mute/solo、音量或不改变读取位置与时间映射的参数更新 MUST NOT 伪造 seek epoch 或重建 Source。

播放态视频请求的目标时刻 SHALL 由统一时间线位置解析：播放按单调墙钟推进并在 play/resume/seek 重锚，MUST NOT 以已处理帧数累加时间；位置落后时 SHALL 选择最接近该位置的帧并允许丢弃迟到帧，MUST NOT 因此回退位置、改写时间基准或递增 epoch。导出 SHALL 按时间线映射逐帧产出，不参与迟到丢弃。

#### Scenario: 播放迟到追平

- **WHEN** 播放中某帧处理耗时超过一个帧间隔
- **THEN** 下一目标时刻仍按墙钟位置确定，跳过的时刻计入丢弃
- **THEN** 不出现 seek、epoch 变化或时间基准回退

#### Scenario: seek 原子生效

- **WHEN** 用户在音视频播放中执行 seek
- **THEN** epoch 递增且两路旧请求收束
- **THEN** 每个共享 Source 只执行一次目标定位/刷新事务，两图清理状态后从同一目标恢复

#### Scenario: speed 突变

- **WHEN** 播放速率从 1.0 切换到 2.0
- **THEN** 新速率请求使用新 epoch
- **THEN** 视频在途帧与音频插值、时间伸缩和环形缓冲旧历史均不跨代次复用

#### Scenario: 参数更新不换 epoch

- **WHEN** 用户只改变音量、mute/solo 或渲染参数
- **THEN** 系统不执行 Source seek，不伪造新的播放代次，后续请求按新参数生效

### Requirement: barrier 生命周期与平台边界

barrier 的等待、Source 定位与图状态清理 SHALL 在控制面或预渲染线程执行，MUST NOT 在实时音频设备回调内等待或加锁。设备回调在观察到 epoch 不一致时 SHALL 输出静音并等待控制面完成重置。

公共接口 SHALL 保持 C++20 与平台无关，MUST NOT 暴露 libav、Windows 或其他平台 SDK 类型；异步 IO 与解码等待 SHALL 使用协程或可替换 Executor 表达。

#### Scenario: 回调遇到代次变化

- **WHEN** 设备回调读取到比当前请求更旧的 epoch
- **THEN** 回调填充静音并立即返回
- **THEN** 控制面在回调外完成旧请求收束、Source 刷新与重新预填

#### Scenario: 移动端核心构建

- **WHEN** 构建 iOS 或 Android 核心库
- **THEN** 公共图与 Source 协调接口不需要桌面平台 SDK，平台后端通过既有抽象注入
