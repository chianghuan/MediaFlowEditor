## Why

流核心（runtime-stream-core）定义了「token 进、帧出」的轨道链形状，但链首的素材供给仍缺失：需要 demux 解复用、包预读重排、解码器实例复用与纹理上传，视频链才能产出可用帧。这些是视频阶段中最先被流核心与合成消费的部分，先行落地。

## What Changes

- 实现 `DemuxStage`（容器解复用）：输出指定时间范围的压缩包。
- 实现异步包预读与缓存：容器读取固定在独立 IO 执行器上，与解码并行；面向网络文件源（WiFi 近场点对点）消除等 IO 造成的解码空转。
- 实现包预读与重排缓冲：B 帧素材按呈现顺序产出。
- 实现 `VideoDecodeStage`（对接视频解码接口，实例跨帧复用）与解码失败/flush 处理。
- 实现 `UploadStage` 与纹理缓存（基于渲染抽象，不触发整帧拷贝）。

## Capabilities

### New Capabilities

（无——视频阶段的行为经 runtime-frame-graph 的轨道链语义对外可观测（单 token 产出一帧、实例复用、失败隔离）；本 change 以 mock 解码器/渲染器驱动单测验证实现。）

### Modified Capabilities

（无）

## Impact

- 新增 Demux/Decode/Upload 阶段实现（平台无关核心层，经平台抽象接口调用）。
- 依赖 platform-abstraction（解码接口、渲染抽象）、runtime-stream-core（轨道链与 token 语义）、timeline-mapping（源 pts 取帧）。
- 被 video-compose-export（下游消费解码产物）依赖；真机解码后端留待平台 change。
