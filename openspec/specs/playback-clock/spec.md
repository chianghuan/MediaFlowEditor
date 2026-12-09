## Purpose

定义播放传输状态与时间线时刻的来源，为运行时图提供稳定的 token 节拍，并规定 seek 与停止时的取消语义。

## Requirements

### Requirement: seek 取消语义

执行 seek 时，epoch SHALL 自增；所有在途 token MUST 失效并释放其槽位，新的 token MUST 从目标时刻开始发放。

#### Scenario: seek 使在途 token 失效

- **WHEN** 播放过程中执行 seek
- **THEN** epoch 自增，在途 token 在下一个可取消点终止
- **THEN** 所有被终止 token 占用的槽位在终止路径上归还
- **THEN** 后续 token 从 seek 目标时刻开始

#### Scenario: 连续 seek

- **WHEN** 用户连续快速拖动播放头
- **THEN** 系统不累积失效 token，槽位数量保持在上限内，不出现永久性卡死

### Requirement: 截止时间

播放模式下每个 token SHALL 携带截止时间；超过截止时间仍未完成的结果 MAY 被丢弃，但 MUST NOT 阻塞后续 token 的发放。

#### Scenario: 超过截止时间

- **WHEN** 某 token 超过其截止时间仍未完成
- **THEN** 播放可跳过该 token 的呈现，继续推进后续 token
- **THEN** 被跳过 token 的槽位仍被正确归还

### Requirement: 传输状态

系统 SHALL 维护统一的播放传输状态，包含播放头位置、播放速率、运行状态与 epoch；该状态是驱动帧请求的唯一时间基准。

#### Scenario: 播放推进

- **WHEN** 传输处于播放状态
- **THEN** 播放头按速率随时间推进，并据此发放 token

#### Scenario: 暂停

- **WHEN** 传输切换为暂停
- **THEN** 停止发放新 token，已发放的 token 允许完成

### Requirement: 固定帧率时钟源

系统 SHALL 提供固定帧率时钟源，按 `1/fps` 的间隔产生时间线时刻；该时钟源不依赖任何外部设备。

#### Scenario: 按帧率发放

- **WHEN** 传输以 30fps 播放
- **THEN** 相邻 token 的时间线时刻间隔为 1/30 秒
- **THEN** 相邻 token 的发放节奏受输出端呈现节奏约束，不产生无界排队

#### Scenario: 变速播放

- **WHEN** 播放速率从 1.0 变为 2.0
- **THEN** 时间线时刻的推进速度随之加倍，帧间隔仍按输出帧率的节拍产生

### Requirement: 速率变更的刷新语义

播放速率的变更 SHALL 被视为参数突变：传输 epoch MUST 递增，视频图与音频图 MUST 在同一 epoch 下刷新。

速率变更 MUST NOT 通过音频重采样微调通道实现；该通道仅用于时钟漂移修正。

速率变更后，音频图 MUST 清空时间伸缩与重采样的插值历史，禁止跨速率复用状态。

#### Scenario: 播放中变速

- **WHEN** 播放速率在播放中从 1.0 变为 2.0
- **THEN** epoch 递增，两图在同一次刷新后按新速率继续
- **THEN** 不出现跨速率的音频拖尾或爆音

#### Scenario: 变速与漂移修正分离

- **WHEN** 用户设置 2.0 倍速播放
- **THEN** 音频按 2.0 倍速的时间伸缩处理
- **THEN** 漂移微调通道保持在其限幅范围内，不承担变速职责

### Requirement: 时钟源可替换

时钟源 SHALL 与驱动方解耦，允许新增按素材原始时间戳驱动的实现；本期不要求实现该模式。

#### Scenario: 替换时钟源

- **WHEN** 引入新的时钟源实现
- **THEN** 驱动方逻辑与图结构保持不变，仅替换时钟源
