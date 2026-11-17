## 0. 前置约定

- 首个容器矩阵：MP4 / MOV（长度前缀比特流）+ MKV（起始码比特流）；TS 容器延后到扩展矩阵。音频编码矩阵首个迭代只要求 AAC-LC。该范围足以覆盖 spec 中「按容器要求转换比特流格式」的要求。
- 音频与视频共享同一个读取器实例，不得各自打开文件；两图只消费自己类别的包。
- `container_eof` 作为独立错误码落在容器段（500-599），不借用其他段的语义。
- 软编 fallback 的编码器选型不在本 change 内决定。
- 执行约定：每完成一项任务后暂停，交付实现与验证结果供 review，确认后再继续下一项。
- 构建前置：开发机需安装 FFmpeg 5.0+ 动态库（`avformat` / `avcodec` / `avutil` / `swresample`），头文件可用。

## 1. 构建骨架与错误码

- [ ] 1.1 新增 `src/mediaflow/ffmpeg/CMakeLists.txt`：`find_package(FFMPEG QUIET)`（CONFIG 优先、pkg-config 回退），命中时创建 `mediaflow_ffmpeg` STATIC 目标与 `mediaflow::ffmpeg` 别名并私有链接 `avformat`/`avcodec`/`avutil`/`swresample`，未命中时输出 `message(WARNING ...)` 且不创建目标。验证：无 FFmpeg 环境下重新配置只产生告警且其余目标可构建；有 FFmpeg 时目标生成成功，链接命令含 swresample 且不含 swscale。
- [ ] 1.2 在 `src/mediaflow/CMakeLists.txt` 挂载 ffmpeg 子目录（条件挂载，未命中时不 `add_subdirectory`）。验证：`cmake --build` 全绿，且 `cmake --graphviz` 或链接命令中 `core`/`hal`/`platform` 均未出现 `avformat`/`avcodec`/`avutil`。
- [ ] 1.3 在 `core/error.hpp` 新增容器段错误码：`container_open_failed=500`、`container_seek_failed=501`、`container_read_failed=502`、`container_write_failed=503`、`mux_pts_not_monotonic=504`、`container_eof=505`，并补 `error_message` 文案。验证：`error_trace_test` 扩展断言新增错误码文案非空且不与其他段重值。

## 2. 数据面：EncodedPacket

- [ ] 2.1 新增 `ffmpeg/encoded_packet.hpp`：`span<const uint8_t> data`、`pts`/`dts`（`std::chrono::nanoseconds`）、`stream_index`、`kind`（`StreamKind`）、`is_key_frame`、`contains_parameter_sets`、`parameter_sets_offset`、`bitstream_format` 枚举与 `shared_ptr<const void> owner`，头文件不得出现任何 libav 头。验证：单独编译该头通过；`Grep "<libav" ffmpeg/encoded_packet.hpp` 无命中。
- [ ] 2.2 实现 `ffmpeg/encoded_packet.cpp`：从 `AVPacket` 构造时对底层缓冲持有引用、owner 的自定义 deleter 释放引用、值拷贝语义（仅增加引用计数）与空 `data` 校验。验证：单测用计数 deleter 断言「拷贝 N 次后全部销毁只释放一次」；空 `data` 构造返回参数错误。
- [ ] 2.3 把 `hal/encoded_packet.hpp` 中的 `EncodedPacket` 定义迁移为包含 `mediaflow/ffmpeg/encoded_packet.hpp`，并同步 mock 解码器与测试辅助的最少改动（新字段走默认值）。验证：全量单测保持通过，且 `mediaflow_hal_mock` 的链接命令不含 ffmpeg 目标。

## 3. 时间基与参数集

- [ ] 3.1 新增 `ffmpeg/time_base.hpp/.cpp`：`AVRational ↔ nanoseconds` 双向换算，`AV_NOPTS_VALUE` 走兜底并在 trace 记录一次。验证：单测覆盖 `1/1000`、`1/90000`、负时间戳、`AV_NOPTS_VALUE` 四类输入，换算往返误差不超过一个刻度。
- [ ] 3.2 新增 `ffmpeg/timestamp_unwrapper.hpp/.cpp`：每流独立展开原始 DTS（原点归一、模回绕、按 DTS 跟踪、不连续阈值与重基），输出 0 起严格递增的纳秒时间。验证：单测覆盖 33 位回绕、32 位微秒回绕、编码器重置为 0、负起点四类输入，断言展开后 DTS 严格递增且回绕处无回退；纪元用例断言首包归一到 0。
- [ ] 3.3 新增 `ffmpeg/parameter_sets.hpp/.cpp`：优先解析 `codecpar->extradata`（AVCC/HVCC）分段为 `[SPS,PPS]` 或 `[VPS,SPS,PPS]`，extradata 为空时扫描首个关键帧的 AnnexB 起始码提取。验证：单测对两种来源的样本输出相同的分段序列与顺序，且带内来源的包被标记偏移。

## 4. MultiStreamReader（共享多流读取）

- [ ] 4.1 实现 `MultiStreamReader::open/close/info`：打开文件、`avformat_find_stream_info`、枚举全部流并填入 `StreamInfo`（视频宽高/编码名/参数集；音频采样率/声道数/编码名/AudioSpecificConfig/每帧时长），记录首个视频流与首个音频流的 `stream_index`。验证：对同时含 H.264/AAC 的 MP4 断言两类元信息正确；打开不存在路径返回 `container_open_failed` 且 trace 含 `av_strerror` 文本。
- [ ] 4.2 实现 `next_packet(StreamKind)` 协程与按流分流：`av_read_frame` 读到的包按 `stream_index → StreamKind` 投递到每流有界队列，`next_packet(kind)` 只取该流队列；未请求类别的包计入 trace 的跳过计数；某类别无流或读尽时返回 `container_eof`。验证：单测分别以 video 与 audio 拉取同一文件，两路包序列各自与 `ffprobe -show_packets` 对应流顺序一致，且视频序列 `pts` 可非单调。
- [ ] 4.3 实现「视频消费慢不阻塞音频」：在总内存预算内允许单流队列溢出投放，预算耗尽时暂停读取而非丢包；音频包优先入队。验证：构造视频侧人为延迟消费的用例，断言同期音频取包吞吐不下降、且全程无丢包（包总数与源一致）。
- [ ] 4.4 实现 `seek/flush`：`av_seek_frame(..., AVSEEK_FLAG_BACKWARD)` 定位、清空全部流队列、递增每流 epoch、重置 EOF。验证：seek 到两个关键帧之间后，两路下一次读取的首包均不晚于目标；flush 后此前未消费的包不再出现，且等待中的消费者收到「已 flush」结果。
- [ ] 4.5 补齐失败路径：解析失败映射 `container_read_failed`、seek 失败映射 `container_seek_failed`，并把底层原因写入当前 token 的 trace。验证：对截断/损坏样本断言错误码与 trace 内容。

## 5. MuxStage

- [ ] 5.1 实现 `open_output/write_header/write_trailer/close`：以 `StreamParams` 变体（视频/音频）配置多路 `codecpar`，不调用 `avcodec_open2`，头尾各一次，头尾之间才允许逐包写入；无音频参数时退化为仅视频流。验证：写出含视频+音频的 MP4 后，`ffprobe` 读回的分辨率/编码/采样率/声道数/时长为预期值；仅视频用例行为不变。
- [ ] 5.2 实现 `submit_packet`：**按流**维护 `last_pts_[stream_index]`，拒绝同流乱序与相同 pts（返回 `mux_pts_not_monotonic`），跨流不要求全局有序；状态机拒绝「未写头先写包」返回 `container_write_failed`，拒绝后仍可继续写入合法包。验证：单流 100ms/80ms/120ms 与相同 pts 序列的单测；音视频交替提交（音频 0ms、视频 0ms）不被误拒；未写头用例断言无部分输出。
- [ ] 5.3 实现交错选项：`interleave=true` 走 `av_interleaved_write_frame`，`false` 走 `av_write_frame`；选项在 `open_output` 固定。验证：两种模式各写一份 MP4，读回包数一致；非交错模式下调用方按流分组写入可成功，且每流 pts 仍严格递增。
- [ ] 5.4 实现比特流格式适配：按目标容器对视频包选择 `h264_mp4toannexb` / `hevc_mp4toannexb` 或保持长度前缀，单个文件内不混用；音频包不做 bsf 转换。验证：长度前缀输入写入 MKV 后读回并可被解码器接受；MP4 输出保持长度前缀；音频包字节与输入一致。
- [ ] 5.5 实现 trailer 后落盘：`write_trailer` 后立即 flush，使未调用 `close` 前输出文件即可被外部完整读取。验证：写完 trailer 但不 close，另一进程读回包数与写入数量一致。

## 6. SampleConverter（平面/交错与采样格式）

- [ ] 6.1 实现 `SampleConverter::configure/convert/max_output_frames/reset`：内部持 `SwrContext`，头文件不出现 libav 类型；`convert` 使用调用方提供的输出缓冲，不在内部按块分配。验证：单测覆盖 planar f32 → interleaved f32、interleaved f32 → planar f32、44.1k → 48k、单声道→立体声四类输入，往返误差与时长在声明容差内。
- [ ] 6.2 实现 `reset`：seek/flush 时清空重采样内部状态。验证：连续两段不相关信号之间调用 `reset`，第二段首样本无由第一段插值历史引入的瞬态（对比未 reset 的用例）。

## 7. 集成与回归

- [ ] 7.1 新增容器直通集成测试：`MultiStreamReader` 读 MP4，视频包与音频包分别按流写入 MKV，不经解码。验证：两路输出包数分别与输入对应流包数一致，每流 `pts` 严格递增，`ffprobe` 可正常解析。
- [ ] 7.2 新增参数集衔接测试：把 `StreamInfo::video.parameter_sets` 赋给 `DecoderConfig.parameter_sets` 后调用 mock 解码器 `configure`；把 `AudioStreamInfo.parameter_sets`（ASC）传给音频解码配置。验证：两处 `configure` 均返回成功；strict 模式下缺失视频参数集返回 `missing_parameter_sets`。
- [ ] 7.3 依赖边界与回归检查：确认 `core` / `hal` / `platform` 无 libav 头与链接，且 `swresample` 只出现在 `ffmpeg` 目标；容器测试在 `FFMPEG_FOUND` 为假时不注册。验证：`Grep` 无命中；`ctest` 在两种配置下均通过（有 FFmpeg 全跑，无 FFmpeg 跳过容器用例）。
