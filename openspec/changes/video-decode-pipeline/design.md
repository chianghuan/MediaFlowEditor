## Context

承接原 change「runtime-frame-graph」（已归档，决策编号沿用）：流核心已定义轨道链「token 进、帧出」契约与解码资源跨帧复用要求。本 change 落地视频链首三阶段（demux → decode → upload）。设计决策从原 design.md 拷贝并按本层范围裁剪。

## Goals / Non-Goals

**Goals:**

- Demux 输出指定时间范围的压缩包；B 帧素材经预读重排按呈现顺序产出。
- 解码器实例跨帧复用，连续 300 帧无实例重建；seek 后 flush 使解码器状态干净。
- 解码失败可观测且不破坏轨道链；Upload 不触发整帧拷贝。

**Non-Goals:**

- 不实现真机解码后端（VideoToolbox / MediaCodec，属平台 change）。
- 不实现色彩转换、变换、合成等下游阶段（属 video-compose-export）。
- 不实现 byPts 模式的 demux 预读/重排与 PTS 探针（本期 Non-Goal；本阶段的预读重排服务于 B 帧呈现顺序，与 byPts 的源级预读是两回事）。

## Decisions

### D3 节选: 持久链与解码器实例复用

```
[Timeline] --结构编译(编辑时增量)--> [Topology: 每轨一条持久链]
                                            Demux -> Decode -> Color -> TrackOut
[Token] --解析(timeline_ts)--> 每轨的 { clip, 源时间, 变换参数 }
```

- 拓扑按轨道持久，Demux/Decode 节点对象与解码器实例跨帧复用，不按帧重建；编辑时仅受影响链重建，无关链的解码器实例保持复用。
- mock 解码器下连续 300 帧无实例重建作为验收判据。

### D14 第 1、2 条: 禁止 latest-wins 与按时间索引缓存

- 解码层不得丢弃 token、不得缓存「最近一帧」：token 进、帧出由接口语义保证，播放丢帧只允许发生在 pump 层。
- 解码产物的缓存（若有）必须按时间索引且可精确失效；seek/epoch 变更后能回到确定状态，不残留历史。
- 「选哪一帧」属于 Source 节点职责：解码器只按 pts 取帧（`pts <= t' < pts + duration` 由时间映射层给出）。

### B 帧重排与呈现顺序

- 压缩包按解码顺序（dts）提交，解码产物按呈现顺序（pts）产出：预读重排缓冲按 pts 排序后释放。
- 重排缓冲以时间索引组织，flush 时整体清空——不残留跨 seek 状态（D14 第 3 条）。
- 重排深度由容器/码流属性决定，不依赖固定窗口猜测。

### D17 节选: 解码产物的载荷形态

- 解码产物经 `BufferTraits` 由后端铸造载荷；核心层只持类型擦除指针，引用计数归零归还所属池。
- 上传产物为纹理类载荷，必须包装为元数据结构体（native texture + fence + 宽高/格式）：`payload_size` 置 0，fence 与纹理一起归还，避免 GPU 完成信号悬空。
- 一个池只服务一种 (载荷形态, 尺寸, 格式)，禁止混池；解码产物池按 (kind, size, format) 在图编译期建立，生命周期跟随持久拓扑。
- CVPixelBuffer 等自带引用计数的平台缓冲由 traits 内部对接系统池，帧池只复用外层 wrapper。

### 解码失败与 flush

- 解码失败返回错误码/expected，映射为轨道结果语义中的 `failed`（占位策略由流核心的失败隔离承担）；单轨失败不中断轨道链。
- flush 是唯一的状态重置入口：seek（epoch 变更）后必须 flush，保证解码器无跨 seek 状态残留；flush 后首帧不产出半成品。
- 解码器延迟经接口的延迟上报暴露，供呈现时刻对齐使用。

### UploadStage 与纹理缓存

- UploadStage 基于渲染抽象把解码产物导入 GPU：优先零拷贝路径（外部纹理导入），不可用时回退 CPU 上传；不触发整帧拷贝。
- 纹理缓存按 (kind, size, format) 池组织（D17），导入产物与 fence 打包为元数据结构体。
- 上传是异步操作：协程在 await 点挂起，恢复时绑定节点所属 executor（执行器亲和由基础设施与接口层保证）。

## Risks / Trade-offs

- [预读重排在低延迟 seek 时浪费解码] → flush 清空重排缓冲并重新预读；播放态按 deadline 丢帧由 pump 承担，解码层不丢。
- [mock 解码器无法覆盖真实 B 帧时序] → 用构造的 dts/pts 乱序流驱动 mock，验证重排逻辑本身；真机时序留待平台 change。
- [零拷贝路径平台差异大] → 回退路径（CPU 上传）为显式声明的降级，导入失败返回错误码而非静默拷贝。
