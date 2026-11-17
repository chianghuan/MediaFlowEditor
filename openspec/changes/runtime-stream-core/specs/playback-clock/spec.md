## Purpose

定义播放传输状态与时间线时刻的来源，为运行时图提供稳定的 token 节拍，并规定 seek 与停止时的取消语义。

## ADDED Requirements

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
