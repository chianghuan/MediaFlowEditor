## 1. 工程骨架与构建

- [x] 1.1 建立三层目录结构（平台无关核心 / 平台抽象接口 / 平台后端）与测试目录，验证 host 本地构建通过
- [x] 1.2 配置 C++20 并启用协程，约束不使用跨 await 异常，添加一个协程冒烟用例并验证本地构建通过
- [x] 1.3 接入单元测试运行器与静态检查，验证本地测试集可跑通

## 2. 基础组件包装

- [x] 2.1 实现协程运行库：`Task<T>`、取消令牌、`when_all`、测试用同步等待，验证挂起/恢复与取消的单元测试通过
- [x] 2.2 实现 `Executor` 接口与 `InlineExecutor`、`ThreadPoolExecutor`，验证任务在预期执行器上运行
- [x] 2.3 实现 `SerialExecutor`（strand，多 strand 共享线程池），验证同 strand 任务不并发且按投递顺序执行
- [x] 2.4 实现平台队列执行器包装接口与本地可测的串行队列实现，验证回调协程恢复到阶段所属执行器
- [x] 2.5 实现 `TimerExecutor` 与截止时间调度，验证超时回调按时触发且可取消
- [x] 2.6 实现按 token 池化的协程帧分配器，验证稳态渲染循环中堆分配次数为零
- [x] 2.7 实现 `FrameRef`、帧池与通用缓冲句柄抽象，验证引用计数释放后缓冲归还池

---

> 本变更已裁剪：剩余任务拆分为 8 个后续 change（runtime-infra、platform-abstraction、timeline-mapping、runtime-stream-core、video-decode-pipeline、video-compose-export、audio-pipeline、playback-sync），原 design.md 保留作为设计决策的冻结历史（各新 change 的 design.md 已拷贝所需决策）。
