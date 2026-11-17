## 0. 前置约定

- 编码格式矩阵：仅 AAC-LC；采样率与声道数跟随工程音频格式（默认 48kHz / 立体声）。
- 导出默认挂载音频支路；「仅视频导出」只能通过显式配置表达。
- 交错默认开启；关闭时由装配层保证每流递增。
- 执行约定：每完成一项任务后暂停，交付实现与验证结果供 review，确认后再继续下一项。
- 构建前置：沿用 ffmpeg-container 的 FFmpeg 5.0+ 动态库（`avcodec` / `avutil` / `swresample`）。

## 1. FFmpeg 音频编码后端

- [ ] 1.1 新增 `ffmpeg/audio_encoder.hpp/.cpp`：`AudioEncoder` 封装 `AVCodecContext`（AAC-LC），对外暴露 `configure/submit/next_packet/flush/reset/close` 与 `stream_params()`；头文件不得出现 libav 类型。验证：`Grep "<libav" ffmpeg/audio_encoder.hpp` 无命中；单个静态测试程序可编码 1 秒静音并解码回来。
- [ ] 1.2 实现 `stream_params()`：从编码器上下文导出采样率、声道数、AudioSpecificConfig（extradata）与帧时长，填充 `AudioStreamParams`。验证：用 mux 侧读回的 `codecpar` 与编码阶段给出的参数逐项比对一致。
- [ ] 1.3 在 `core/error.hpp` 的音频段（300-399）新增 `audio_encode_failed`、`audio_encode_config_unsupported` 并补 `error_message` 文案；实现编码器错误映射：打开失败 → `audio_encode_config_unsupported`，提交/编码失败 → `audio_encode_failed`，并把 `av_strerror` 文本写入当前 token 的 trace。验证：用不支持的采样率与人为破坏的上下文各触发一次，断言错误码与 trace 内容；错误码不与既有段重值。

## 2. AudioEncodeStage

- [ ] 2.1 实现 `configure/submit/next_packet`：输入 interleaved float32，pts 由已提交样本数推导，拒绝调用方指定 pts。验证：连续提交 3 段不等长样本，断言输出包 pts 严格线性递增且与样本数一致。
- [ ] 2.2 实现 `flush`：冲出发送延迟内的尾帧，导出结束前必须调用。验证：提交非 1024 整数倍样本后 flush，输出总样本数与提交数一致（补齐样本为静音）。
- [ ] 2.3 实现 `reset`：epoch/seek 变更后清空编码器内部状态。验证：两段不相关信号之间 reset，第二段首包不包含前一段残留。
- [ ] 2.4 全静音编码：连续提交零值样本时仍然正常编码，不得跳过或省略输出。验证：全静音 1 秒提交后输出包数与同长度正弦信号一致，且解码回读为有效音频流。

## 3. AudioExportSink

- [ ] 3.1 实现离线音频汇点：按导出窗口的样本区间向音频图请求数据并送入编码阶段，无设备时钟、无欠载填静音。验证：以 10ms 区间推进 1 秒，产出样本数与时间线一致；音频图未就绪时以协程挂起而非填静音。
- [ ] 3.2 复用 audio-pipeline 的预卷与尾部裁剪：带延迟效果时输出长度不变。验证：带 20ms 延迟效果的用例，输出时长与无效果用例一致。
- [ ] 3.3 尾部补齐：不足一个编码帧时用静音补齐后编码，容器时长按时间线写入。验证：非整帧时长的用例，输出音频时长与视频时长差小于一个编码帧。

## 4. 导出图装配与交错

- [ ] 4.1 装配导出图：视频链与音频链并行推进，音频包与视频包提交同一个 `MuxStage`，音频 `AudioStreamParams` 显式传入。验证：默认导出产出含一条视频流与一条音频流的 MP4，`ffprobe` 可读到两条流且时长一致。
- [ ] 4.2 交错策略：默认 `interleave=true`；`interleave=false` 时装配层按「先视频全部、后音频全部」提交。验证：两种模式输出包数一致、每流时间戳严格递增、均可被 `ffprobe` 正常解析。
- [ ] 4.3 仅视频导出：显式关闭音频支路时只建视频流，且不改变既有视频导出行为。验证：同参数下与未接入音频支路前的视频输出逐帧比对一致。
- [ ] 4.4 共享读取器：导出期音频与视频共用同一 `MultiStreamReader`，不得另开文件句柄。验证：装配层断言只有一个读取器实例；seek 后两路从同一位置继续。
- [ ] 4.5 端到端失败语义：音频编码或封装失败时导出返回显式错误，不产出「成功但缺音频」的文件。验证：注入编码失败，断言返回错误码且输出文件不被当作成功产物。

## 5. 回归与边界

- [ ] 5.1 全静音端到端：所有轨道静音时导出仍含有效音频流，时长与视频对齐。验证：`ffprobe` 断言存在音频流且时长差小于一个编码帧。
- [ ] 5.2 依赖边界检查：`core` / `hal` / `platform` 不含 libav 头，音频编码不新增平台接口。验证：`Grep` 无命中；`cmake` 链接命令中 libav 只出现在 `mediaflow_ffmpeg`。
- [ ] 5.3 音画对齐回归：导出 10 秒时间线，音频流与视频流时长差小于一个编码帧；重复导出结果稳定。验证：连续两次导出比对包数与时长。
