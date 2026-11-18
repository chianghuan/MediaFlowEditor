## MODIFIED Requirements

### Requirement: 翻译为运行时产物

加载 MUST 直接产出运行时产物，MUST NOT 引入与草稿重复的内存文档模型。毫秒 MUST 精确转换为纳秒（乘以 1,000,000）；`reverse` MUST 映射为反向播放并交换源区间起止；片段的活动窗口 MUST 等于 `[timeline.start, timeline.end)`。产物 MUST 包含素材与轨道映射及轨道显示顺序。翻译 MUST NOT 修改输入草稿。音频片段 MUST 与视频片段一样进入统一运行时时间线，并保留其轨道类型、素材引用、时间窗口、速度、倒放与离线标记；播放装配层 MUST 按轨道类型分流，MUST NOT 将音频轨送入视频终端图。

#### Scenario: 倒放片段翻译

- **WHEN** 片段 `source.in=0`、`source.out=3000`、`reverse=true`
- **THEN** 运行时片段的源区间起点为 3000ms、终点为 0ms，并标记为反向

#### Scenario: 毫秒转换

- **WHEN** 片段 `timeline.start=1234` 毫秒
- **THEN** 运行时时间线起点为 1,234,000,000 纳秒

#### Scenario: 音频片段暂不进入时间线

- **WHEN** 读取按旧契约仅解析音频片段的既有草稿
- **THEN** 旧的占位跳过行为不再生效，音频片段按新契约进入时间线，草稿内容无需迁移

#### Scenario: 音频片段进入时间线

- **WHEN** 草稿包含一条音频轨道及其片段
- **THEN** 时间线保留对应片段、轨道类型与素材映射，时间窗口、速度和倒放方向与草稿一致
- **THEN** 不再产生「音频尚未接入」的占位警告

#### Scenario: 音频轨不进入视频图

- **WHEN** 同一草稿同时包含视频轨与音频轨
- **THEN** 视频图只为视频轨建立终端链，音频轨由独立 AudioFlow 消费
- **THEN** 音频轨缺失视频源不导致整份草稿构建失败
