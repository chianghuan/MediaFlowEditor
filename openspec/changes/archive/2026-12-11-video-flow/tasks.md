## 1. 类型化请求与公共 DAG

- [x] 1.1 新增 `TokenContext`、`VideoToken` 与 `VideoResult`，迁移公共标识、ClipRequest、ScrubHint 和 StageStatus/StageError；用编译期断言与 token 单测验证视频请求只含帧/片段语义，公共控制面不含 FrameRef 或音频载荷
- [x] 1.2 将 Stage/Flow/FlowBuilder 重构为 `BasicStage/BasicFlow/BasicFlowBuilder<TokenT, Result>` 并建立 Video 类型别名，迁移全部视频阶段；运行 flow、executor、coroutine、effect、renderer 测试，验证 Executor 切换、DAG 校验、取消和 Metrics 行为不变
- [x] 1.3 将 FlowCompiler 重构为 `BasicFlowCompiler<TokenT, Result>` 并迁移轨道链、合成和 Sink 工厂；运行 flow_compiler/track_join/track_fallback 测试，验证增量建链、资源复用和有序合成不变
- [x] 1.4 迁移 TokenPump、TokenAdmission、播放/导出 Sink 与所有视频调用方到 VideoToken；运行 token、output_sink、video_encode_mux、editor/export 测试，验证一请求一帧、背压、截止时间和双 Sink 输出不变

## 2. VideoFlow 与 PlayerGraph 组合根

- [x] 2.1 新增 editor 层 `VideoFlow` 装配单元，接管 VideoFlowCompiler、TrackRuntime 与预览 Sink，并把 PlayerGraph 改为持有 VideoFlow 的组合根；迁移 player 调用并用 editor/player 测试验证公开纯视频行为不变
- [x] 2.2 让 PlayerContent 提供轨道类型视图，VideoFlow 只筛选视频子时间线；用混合轨道与纯音频轨单测验证音频轨不会建立视频终端链，纯视频输入不产生额外空图或 Sink
- [x] 2.3 明确 PlayerGraph/VideoFlow/Source 资源声明与 shutdown 顺序；用重复 compile、stop、析构和异常装配测试验证阶段先于 Source 销毁，无悬挂协程或析构后回调
- [x] 2.4 将 `RequestContext` 重命名为 `TokenContext`、`VideoRequest` 重命名为 `VideoToken`；BasicStage/BasicFlow/BasicFlowBuilder/BasicFlowCompiler 模板参数从 `Request` 改为 `TokenT`、成员参数从 `request` 改为 `token`，同步更新 TokenPump/TokenAdmission/Sink/Stage 中所有调用点；运行全量单测验证一帧一 token、背压、截止时间和取消语义不变
- [x] 2.5 更正项目文档（design.md、proposal.md、audio-flow/design.md、docs/）中残留的旧命名引用，保持文档与实现的 Token 语义一致
- [x] 2.6 修复倒放卡顿：DemuxRange 按 clip 设正确容器范围（倒放取 min/max 源时刻），倒放首次 seek 到 source_out（容器低位）后升序全缓冲，后续仅靠 reorder rollback 内部回退，不再每次 token 重新 seek

## 3. SourceRuntimeRegistry 与逻辑游标

- [x] 3.1 实现 `SourceRuntimeRegistry/SourceRuntime`，按 SourceId 打开、复用和关闭唯一 MultiStreamReader 并保存元信息；用同源多轨测试断言 open/close 计数均为一次，失败路径不留下半初始化 Source
- [x] 3.2 把 TrackRuntime 的 reader 所有权迁移到 Registry，保留各链独立解码配置和本地 Demux 状态；用真实 MP4 多轨测试验证文件句柄不随 TrackId 增长，公共 core/editor 头经 Grep 不出现 libav 类型
- [x] 3.3 实现 `SourceGate` 的 read/seek/flush 串行事务、消费者/逻辑游标/epoch 校验和连续读 lease；用可控 reader 测试验证并发调用被串行化、旧 epoch 不移动游标、游标切换与统计正确；同时实现按 Source 的硬预算背压（超限返回不可前进，不再告警继续）与未订阅流的丢弃策略，使纯视频阶段不缓存未被消费的音频流
- [x] 3.4 扩展 IEncodedPacketSource、DemuxStage 与 PacketPrefetcher 传递消费者、游标和 epoch，后台预读在请求及完成时双重校验；用 demux/prefetch 并发测试验证旧事务不能重新入队、缓存仍有界且取消后协程正常收束
- [x] 3.5 实现同源多逻辑游标的定位/读取事务与本地队列隔离；用同一素材不同源区间的双视频链对照独立 reader 输出，验证帧序列一致、无队列串扰或假 EOS，并记录 seek/lease 切换计数
- [x] 3.6 为 reader 安装 `AVIOInterruptCB` 与门控 abort flag，使 barrier 定位前能打断在途阻塞 `av_read_frame`；用可注入延迟的 reader 验证 seek/flush 有界返回、abort 复位后读取恢复、且不影响正常 EOF

## 4. FlowEpochBarrier 与 Transport 接线

- [x] 4.1 实现 `FlowEpochBarrier` 参与者接口和固定阶段编排：停发、旧请求收束、Source 一次定位/刷新、参与者本地 reset、发布新代次后恢复；用两个 fake 图参与者验证调用顺序、失败中止和重复事件不提前恢复
- [x] 4.2 将 Transport seek/speed 突变接入 barrier，保持 Transport 为唯一 epoch 权威；用视频在途请求加 fake 音频生产者验证旧代次结果被丢弃、每个 Source 物理 seek/flush 只调用一次、新请求从目标状态恢复
- [x] 4.3 为 Demux/Prefetcher/视频解码消费者实现 Source 已定位后的本地 reset，禁止每个消费者重复操作 reader；运行 seek、连续 seek、GOP 边界与 decoder flush 回归，验证两路状态一致且无跨代次残留
- [x] 4.4 接通 pause/resume、stop/shutdown 与纯参数更新的不同路径；用 Transport/PlayerGraph 测试验证 resume 不伪造 seek epoch、mute/solo/音量/渲染参数不触发 Source barrier、销毁无等待死锁
- [x] 4.5 用 fake 实时回调验证 barrier 期间回调只读原子 epoch 并填静音，所有等待和 reset 均在回调外；以分配/锁检测与线程测试验证回调不执行 Source、DAG 或阻塞握手
- [x] 4.6 为 Transport 增加锚点语义并由 driver 以单调墙钟求位置：play/resume/seek 重锚、pause 冻结，`advance(elapsed)` 仅保留给导出；用可控时钟验证暂停恢复不累积误差、长时运行与名义时刻无漂移、resume 不伪造 epoch
- [x] 4.7 实现位置→帧号反演与迟到丢弃：`index = round(pos × fps)`、同一帧号去重、落后时直接跳到当前帧号并计入 `dropped`，`deadline_budget` 默认按名义帧间隔；用注入处理延迟的测试验证追平不累积、丢帧不递增 epoch/不 seek、导出路径不受影响

## 5. 视频回归与交付边界

- [x] 5.1 运行完整 `mediaflow_unit_tests` 与视频导出回归，覆盖多轨合成、转场、倒放、帧选择、播放/导出确定性和长时时间戳；确认与迁移前参考输出一致且无新增失败
- [x] 5.2 构建核心与桌面预览目标，扫描 core/hal/editor/pipeline 公共头的 libav 和平台 SDK 依赖并运行 `git diff --check`；验证 C++20、协程 Executor 和平台隔离约束未退化，为 audio-flow 记录可复用接口基线
