## Purpose

定义音频图与视频图的一致性契约；本 change 承载其中「seek 时双图在同一 epoch 下原子刷新」一块。时间基准与漂移补偿由 `audio-flow` 的统一时间线时钟承载。

## ADDED Requirements

### Requirement: 双图原子刷新

执行 seek 时，音频图与视频图 MUST 在同一 epoch 下刷新，不得出现一边已到新位置而另一边仍在旧位置的状态。

#### Scenario: seek 时双图一致

- **WHEN** 用户执行 seek
- **THEN** 音频与视频在同一 epoch 下丢弃在途工作并从同一目标时刻重新开始
- **THEN** 音频在回调中仅读取 epoch，不在回调内执行重置逻辑
