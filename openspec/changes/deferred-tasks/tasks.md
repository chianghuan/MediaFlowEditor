## 1. 运行时可观测性（源自 runtime-stream-core 5.10）

已落地并随 `runtime-stream-core` 归档：`Stage` 的 wall / upstream 分段、汇点 present 分段，排他耗时按 wall - upstream 计算。以下是依赖尚未定型子系统的剩余项。

- [ ] 1.1 实现 admit 等待采集：泵从丢帧背压切换为可等待语义后，按 token 记录准入队列等待时长（`WaitPhase::admit`）
- [ ] 1.2 采集槽位指标：活跃槽位数与按 epoch 的占用分布，归属到持有它的 stage
- [ ] 1.3 采集解码会话指标：active / prewarmed 会话数与帧预算消耗，归属到解码阶段
- [ ] 1.4 采集 demux 队列指标：队列深度与提交等待时长
- [ ] 1.5 采集帧池水位：已分配 / 可用 / 上限
- [ ] 1.6 验证未挂接采集端时零开销、不分配、不格式化
