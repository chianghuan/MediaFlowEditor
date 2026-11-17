## Why

运行时核心（协程库、执行器、帧池、准入/错误/能力/生命周期基础设施）逐步就绪后，硬件解码、GPU 渲染、音频设备、编码封装都必须隔离在抽象接口之后——这是项目 config.yaml 的硬约束：核心代码平台无关，平台差异只能通过能力查询暴露。没有这层接口，后续视频/音频阶段实现无法用 mock 驱动单测，真机后端也无从接入。

## What Changes

- 定义视频解码接口：提交包、取帧、flush、能力查询、延迟上报。
- 定义渲染/合成接口与 GPU 上下文、外部纹理互操作约束。
- 定义音频渲染接口（按样本区间拉取、设备延迟查询）与音频效果阶段的延迟契约。
- 定义视频编码与封装接口（有序提交、时间戳写入）。
- 提供 null/mock 后端与后端工厂，无平台 SDK 时核心模块可单测。

## Capabilities

### New Capabilities

（无——接口层为实现基础设施，运行时行为契约由 runtime-stream-core、audio-graph-sync 等 capability 承载；本层以 mock 驱动的单测验证接口形态。）

### Modified Capabilities

（无）

## Impact

- 新增平台抽象接口层（目录三层结构中的「平台抽象接口」）：`IVideoDecoder`、`IRenderer`、`IAudioRenderer`、编码/封装接口、能力工厂注册。
- 依赖 runtime-infra 的能力工厂注册与错误码体系、已归档 change 的帧池/`BufferTraits`。
- 被 video-decode-pipeline、video-compose-export、audio-pipeline 等阶段 change 依赖；iOS/Android 真机后端留待后续 change。
