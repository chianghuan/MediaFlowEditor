## 1. AudioFlow 类型与草稿分流

- [ ] 1.1 前置检查 `video-flow` 的 Basic*、SourceGate 与 FlowEpochBarrier 已实施并通过其回归；新增 SampleRange/AudioBlock/AudioRequest/AudioResult 与 Audio 类型别名，用编译期断言和样本区间单测验证不包含 VideoResult、FrameRef 或图层载荷
- [ ] 1.2 实现 editor 层 AudioFlow、AudioFlowCompiler 和独立 Sink 骨架，并注册为 PlayerGraph 的第二图参与者；用混合轨测试验证音频增量编译复用未受影响链，VideoFlow 节点与输出不变
- [ ] 1.3 修改 DraftLoader/PlayerContent 让音频 clip 保留 TrackKind、SourceId、source 区间、speed、reverse、offline 并进入统一 Timeline；运行 draft_loader 测试验证旧草稿无需迁移、音频轨不进入视频链且既有宽容加载不变

## 2. Source、解码与格式转换阶段

- [ ] 2.1 实现 AudioSourceStage：按 AudioRequest 的 SourceId、消费者、逻辑游标和 epoch 经 SharedPacketSource/SourceGate 取音频包，显式缓存计划只读 PCM；用共享 MP4 测试验证不另开 reader、旧 epoch 不取包且视频读取位置不被无上下文操作改变
- [ ] 2.2 实现 AudioDecodeStage 的 FFmpeg 软件解码、实例复用、planar float32 输出和 flush/drain；用真实 AAC 测试验证样本数/时间戳一致，seek 后无残留且公共阶段头无 libav 类型
- [ ] 2.3 实现 AudioConvertStage 并补齐 SampleConverter 所需的 drain：支持采样率、声道布局、planar/interleaved 与动态比率；用已知扫频和脉冲样本验证转换时长、边界 drain、比率微调与无爆音，设备回调内无转换

## 3. warp、时间伸缩与倒放

- [ ] 3.1 实现统一 `map_audio_warp_range` 和 AudioClipRequest 样本区间映射，组合素材速度与 Transport 速度；验证 2 倍素材在 5 秒时间线输出 5 秒并消耗 10 秒源样本，节点不自行读取 speed
- [ ] 3.2 实现 TimeStretchStage 的固定窗长/hop 变速不变调和延迟上报；用 0.5x/2x 参考信号验证输出时长、基频与原始一致、延迟参与聚合，显式变调重采样只由图参数启用
- [ ] 3.3 实现 reverse 缓存区间的反向消费、块内反序与跨块窗对齐；用已知 PCM 验证正反区间互为镜像、无重复/遗漏、块边界无突跳且全局播放头始终向前
- [ ] 3.4 将 speed 突变、片段切换和源不连续接入 AudioFlow reset/epoch barrier；用 1.0→2.0 与正倒放相邻测试验证 TimeStretch/重采样历史不跨段复用，旧 epoch 样本不进入混音或 ring

## 4. 效果、混音与静音

- [ ] 4.1 实现 AudioEffectStage 的增益、淡入淡出、限幅和参数快照/延迟查询；用参数轨迹测试验证后续区间生效、无全局状态读取且效果可重放
- [ ] 4.2 实现 AudioMixStage 的多轨样本对齐与声明的防削波策略；用不同完成顺序和空区间输入验证混音确定性、总样本数与调度无关
- [ ] 4.3 实现 mute/solo 的等长显式静音区间，允许跳过上游工作但混音仍补静音；验证静音不改拓扑/延迟/epoch，变速静音时长按时间线计算，全静音离线路径仍产出有效等长样本

## 5. 实时、离线 Sink 与延迟

- [ ] 5.1 实现有界 SpscAudioRingBuffer 与 AudioOutputStage：预渲染侧写 interleaved float32，回调侧只读、部分拷贝、欠载填静音和原子统计；用分配/锁计数与并发测试验证回调无分配、无锁、无等待、无容器访问
- [ ] 5.2 实现实时预渲染 Sink 的水位驱动、10–20ms 分块、部分写余量和 epoch 原子发布；用可控 Mock 设备验证预填、欠载、代次变化填静音以及 reset 均在回调外完成
- [ ] 5.3 实现离线 AudioSink 的样本区间推进、效果预卷与尾部裁剪；用带 20ms 延迟效果和非整帧区间验证未就绪不以静音冒充、输出严格对齐且总长度不变
- [ ] 5.4 实现 AudioLatencyAggregator 聚合设备、效果和呈现延迟；用 mock 延迟源验证呈现时刻排期及 TimeStretch 延迟被纳入，不引入主从修正调度职责
- [ ] 5.5 用同一时间线和参数轨迹分别跑实时预渲染与离线 Sink，覆盖 0.5x/2x、reverse、效果和全静音；逐样本验证除设备欠载填充外一致，节点中无 Sink 类型分支
- [ ] 5.6 实现统一时间线时钟接入与漂移补偿：实时预渲染按墙钟时间线位置计算目标样本区间，以 ring 水位长期趋势估计 ppm 偏差并经 swr 动态比率补偿（上限 ±0.3%）；用注入 ±100ppm 偏差的 Mock 时钟验证不触发 seek/epoch、补偿比率有界、无爆音与样本重复
- [ ] 5.7 离线 Sink 以名义时钟（样本序号 × 1/采样率）推进，不读墙钟；验证重复导出逐样本一致、样本数与时间线严格相等

## 6. 有界 PCM 缓存准备

- [ ] 6.1 实现 AudioClipCache/准备计划的 ClipId/SourceId 索引、设备格式协商与默认 256 MiB 总预算；用小预算、缺失源和不支持装配测试验证错误可诊断、旧缓存不被部分新缓存污染
- [ ] 6.2 在停播 prepare 期经 SourceGate 正向 seek/read/decode/drain 并精确裁剪 PCM，所有退出路径复位本地 Source 消费者；用真实 AAC 验证只有一个 reader、样本来自媒体且缓存替换前后视频位置正确
- [ ] 6.3 将首版正放/倒放预览计划接到 AudioSourceStage 缓存路径；用真实 MP4/Mock 端到端测试验证播放期容器 read/seek/flush 计数为零、正倒放均非静音且 reverse 统计大于零

## 7. PlayerGraph 与播放生命周期

- [ ] 7.1 扩展 MediaFlowEditor/player 的可选 IAudioOutput 注入并装配 AudioFlow；用 Mock 设备验证无设备时纯视频兼容、无音频 clip 不打开设备、声明音频后的设备/缓存失败显式返回错误
- [ ] 7.2 在 driver 接通 play/tick/pause/resume/seek/speed/stop/shutdown，tick 按统一时间线位置推进：resume 重锚预填但不伪造 epoch，seek/speed 走统一 barrier，自然结束 drain 尾音；用可控 Mock 验证旧样本不输出且析构后无回调
- [ ] 7.3 将 set_volume/set_mute 作为 driver command 作用于后续 AudioRequest；验证 0.5 增益和等长静音生效、视频与播放头继续推进，reader、图和 PCM 缓存均不重建
- [ ] 7.4 暴露缓存字节、decoded/push/nonzero/reverse、播放期容器读取、underrun 和最后 epoch 统计；用单视频+单音频、前正后倒真实 MP4/Mock 验证统计与实际提交一致且无错误

## 8. Windows 默认设备后端

- [ ] 8.1 新增 `platform/windows_audio` 的 PIMPL IAudioOutput 实现和独立 CMake target，完成默认 endpoint、shared-mode 格式协商及 open/start/stop/close；构建预览并扫描公共头，验证 WASAPI 不进入 core/editor/pipeline 或移动端目标
- [ ] 8.2 实现设备线程持有 COM/WASAPI 对象和 event-driven render loop，按 padding 调无锁 fill 并提供原子诊断；用真实设备与错误注入验证回调计数、欠载静音、真实错误返回及 close 唤醒/join 后无回调

## 9. 可运行预览与自动验证

- [ ] 9.1 扩展预览媒体探测和草稿生成，含音轨素材自动加入引用同 asset 的音频轨；分别运行含音轨与纯视频输入，验证前者装配音频、后者正常纯视频且不报错
- [ ] 9.2 实现 `--audio-self-test <output-dir>`，以隔离进程调用 FFmpeg CLI 生成约 4 秒 H.264/AAC 媒体和前正后倒草稿；用 ffprobe 与草稿断言验证真实双流、同 asset 和第二段 reverse=true，测试音不直接注入输出
- [ ] 9.3 实现 `--run-ms` 自动退出、机器可读汇总和自测退出码，成功要求设备启动且 decoded/push/nonzero/reverse/callback 均大于零、缓存路径播放期容器读取为零；验证成功与设备失败路径并明确统计不代替人工听感

## 10. 回归与真实运行

- [ ] 10.1 运行完整媒体单测、视频导出和桌面预览构建，执行 libav/Windows SDK 依赖扫描及 `git diff --check`；验证 audio-export 既有 AudioEncoder 1.1–1.3 测试继续通过且无纯视频回归
- [ ] 10.2 运行 `mediaflow_windows_preview.exe --audio-self-test build/preview/audio-self-test --run-ms 9000 --fps 25 --size 640x360`，确认自动退出、真实默认设备回调与正倒放统计满足契约；保存统计并提供同命令供用户人工试听
