## 0. 前置约定

- 首个容器矩阵：MP4 / MOV（长度前缀比特流）+ MKV（起始码比特流）；TS 容器延后到扩展矩阵。音频编码矩阵首个迭代只要求 AAC-LC。该范围足以覆盖 spec 中「按容器要求转换比特流格式」的要求。
- 音频与视频共享同一个读取器实例，不得各自打开文件；两图只消费自己类别的包。
- `container_eof` 作为独立错误码落在容器段（500-599），不借用其他段的语义。
- 软编 fallback 的编码器选型不在本 change 内决定。
- 执行约定：每完成一项任务后暂停，交付实现与验证结果供 review，确认后再继续下一项。
- 构建前置：开发机需安装 FFmpeg 5.0+ 动态库（`avformat` / `avcodec` / `avutil` / `swresample`），头文件可用。Windows 开发机使用 MSYS2 UCRT64 的 FFmpeg 9.0.1（同目录 g++ 构建）。
- 测试素材：不向仓库提交二进制。集成测试从环境变量 `MEDIAFLOW_TEST_MEDIA` 读取媒体路径，未设置时跳过并打印原因；YUV 输出目录由 `MEDIAFLOW_TEST_OUTPUT_DIR` 指定，默认构建目录下 `test_output`。

## 1. 构建骨架与错误码

- [x] 1.1 新增 `src/mediaflow/ffmpeg/CMakeLists.txt`：`find_package(FFMPEG QUIET)`（CONFIG 优先、pkg-config 回退），命中时创建 `mediaflow_ffmpeg` STATIC 目标与 `mediaflow::ffmpeg` 别名并私有链接 `avformat`/`avcodec`/`avutil`/`swresample`，未命中时输出 `message(WARNING ...)` 且不创建目标。验证：无 FFmpeg 环境下重新配置只产生告警且其余目标可构建；有 FFmpeg 时目标生成成功，链接命令含 swresample 且不含 swscale。
- [x] 1.2 在 `src/mediaflow/CMakeLists.txt` 挂载 ffmpeg 子目录（条件挂载，未命中时不 `add_subdirectory`）。验证：`cmake --build` 全绿，且 `cmake --graphviz` 或链接命令中 `core`/`hal`/`platform` 均未出现 `avformat`/`avcodec`/`avutil`。
- [x] 1.3 在 `core/error.hpp` 新增容器段错误码：`container_open_failed=500`、`container_seek_failed=501`、`container_read_failed=502`、`container_write_failed=503`、`mux_pts_not_monotonic=504`、`container_eof=505`，并补 `error_message` 文案。验证：`error_trace_test` 扩展断言新增错误码文案非空且不与其他段重值。

## 2. 数据面：EncodedPacket

- [x] 2.1 新增 `ffmpeg/encoded_packet.hpp`：`span<const uint8_t> data`、`pts`/`dts`（`std::chrono::nanoseconds`）、`stream_index`、`kind`（`StreamKind`）、`is_key_frame`、`contains_parameter_sets`、`parameter_sets_offset`、`bitstream_format` 枚举与 `shared_ptr<const void> owner`，头文件不得出现任何 libav 头。验证：单独编译该头通过；`Grep "<libav" ffmpeg/encoded_packet.hpp` 无命中。
- [x] 2.2 实现 `ffmpeg/encoded_packet.cpp`：从 `AVPacket` 构造时对底层缓冲持有引用、owner 的自定义 deleter 释放引用、值拷贝语义（仅增加引用计数）与空 `data` 校验。验证：单测用计数 deleter 断言「拷贝 N 次后全部销毁只释放一次」；空 `data` 构造返回参数错误。
- [x] 2.3 把 `hal/encoded_packet.hpp` 中的 `EncodedPacket` 定义迁移为包含 `mediaflow/ffmpeg/encoded_packet.hpp`，并同步 mock 解码器与测试辅助的最少改动（新字段走默认值）。验证：全量单测保持通过，且 `mediaflow_hal_mock` 的链接命令不含 ffmpeg 目标。

## 3. 时间基与参数集

- [x] 3.1 新增 `ffmpeg/time_base.hpp/.cpp`：`AVRational ↔ nanoseconds` 双向换算，`AV_NOPTS_VALUE` 走兜底并在 trace 记录一次。验证：单测覆盖 `1/1000`、`1/90000`、负时间戳、`AV_NOPTS_VALUE` 四类输入，换算往返误差不超过一个刻度。
- [x] 3.2 新增 `ffmpeg/timestamp_unwrapper.hpp/.cpp`：每流独立展开原始 DTS（原点归一、模回绕、按 DTS 跟踪、不连续阈值与重基），输出 0 起严格递增的纳秒时间。验证：单测覆盖 33 位回绕、32 位微秒回绕、编码器重置为 0、负起点四类输入，断言展开后 DTS 严格递增且回绕处无回退；纪元用例断言首包归一到 0。
- [x] 3.3 新增 `ffmpeg/parameter_sets.hpp/.cpp`：优先解析 `codecpar->extradata`（AVCC/HVCC）分段为 `[SPS,PPS]` 或 `[VPS,SPS,PPS]`，extradata 为空时扫描首个关键帧的 AnnexB 起始码提取。验证：单测对两种来源的样本输出相同的分段序列与顺序，且带内来源的包被标记偏移。

## 4. MultiStreamReader（共享多流读取）

- [x] 4.1 实现 `MultiStreamReader::open/close/info`：打开文件、`avformat_find_stream_info`、枚举全部流并填入 `StreamInfo`（视频宽高/编码名/参数集；音频采样率/声道数/编码名/AudioSpecificConfig/每帧时长），记录首个视频流与首个音频流的 `stream_index`。验证：对同时含 H.264/AAC 的 MP4 断言两类元信息正确；打开不存在路径返回 `container_open_failed` 且 trace 含 `av_strerror` 文本。
- [x] 4.2 实现 `next_packet(StreamKind)` 协程与按流分流：`av_read_frame` 读到的包按 `stream_index → StreamKind` 投递到每流有界队列，`next_packet(kind)` 只取该流队列；未请求类别的包计入 trace 的跳过计数；某类别无流或读尽时返回 `container_eof`。验证：单测分别以 video 与 audio 拉取同一文件，两路包序列各自与 `ffprobe -show_packets` 对应流顺序一致，且视频序列 `pts` 可非单调。
- [x] 4.3 实现「视频消费慢不阻塞音频」：各流队列独立，慢的一路不阻塞另一路取包；全程不丢包。预算按已确认的取舍只作为压力信号（超限计数并告警，不阻塞、不丢包），不做硬性内存上限。验证：构造视频侧人为延迟消费的用例，断言同期音频取包吞吐不下降、且全程无丢包（包总数与源一致）。
- [x] 4.4 实现 `seek/flush`：`av_seek_frame(..., AVSEEK_FLAG_BACKWARD)` 定位、清空全部流队列、递增每流 epoch、重置 EOF。验证：seek 到两个关键帧之间后，两路下一次读取的首包均不晚于目标；flush 后此前未消费的包不再出现，且等待中的消费者收到「已 flush」结果。
- [x] 4.5 补齐失败路径：解析失败映射 `container_read_failed`、seek 失败映射 `container_seek_failed`，并把底层原因写入当前 token 的 trace。验证：对截断/损坏样本断言错误码与 trace 内容。
- [x] 4.6 普通 seek 的前向续读：读取器记录每类最后交付的呈现时间，`seek(target, {forward_ok, max_forward_span})` 在目标不早于所有已交付位置、未 EOF 且跨度允许时不执行容器 seek、不递增 epoch，返回 `SeekOutcome::continued`；默认 `reposition` 保持旧行为。验证：前向小步 seek 返回 `continued` 且 epoch 不变；跨度超限、后退、EOF、默认模式均返回 `repositioned`；GOP 级判定仍由上层 planner 负责。
- [x] 4.7 比特流格式按流标注：优先按 `codecpar->extradata` 首字节判断（`1` → avcc，起始码 → annexb），缺失时才退回容器名推断；`EncodedPacket.bitstream_format` 取该流的值。验证：MP4 素材声明的格式与首包字节布局一致（非起始码 → avcc）；MKV 写出后读回声明为 avcc。

## 5. MuxStage

- [x] 5.1 实现 `open_output/write_header/write_trailer/close`：以 `StreamParams` 变体（视频/音频）配置多路 `codecpar`，不调用 `avcodec_open2`，头尾各一次，头尾之间才允许逐包写入；无音频参数时退化为仅视频流。验证：写出含视频+音频的 MP4 后，`ffprobe` 读回的分辨率/编码/采样率/声道数/时长为预期值；仅视频用例行为不变。
- [x] 5.2 实现 `submit_packet`：**按流**维护 `last_pts_[stream_index]`，拒绝同流乱序与相同 pts（返回 `mux_pts_not_monotonic`），跨流不要求全局有序；状态机拒绝「未写头先写包」返回 `container_write_failed`，拒绝后仍可继续写入合法包。验证：单流 100ms/80ms/120ms 与相同 pts 序列的单测；音视频交替提交（音频 0ms、视频 0ms）不被误拒；未写头用例断言无部分输出。
- [x] 5.3 实现交错选项：`interleave=true` 走 `av_interleaved_write_frame`，`false` 走 `av_write_frame`；选项在 `open_output` 固定。验证：两种模式各写一份 MP4，读回包数一致；非交错模式下调用方按流分组写入可成功，且每流 pts 仍严格递增。
- [x] 5.4 实现比特流格式适配：视频包按 `bitstream_format` 统一为起始码格式（长度前缀就地改写为起始码，非法序列拒绝），`codecpar` extradata 同样按起始码拼接，单个文件内不混用；音频包不做转换。目标容器最终布局由容器库（`AVFMT_FLAG_AUTO_BSF`）决定，实测 MP4 与 MKV 均存长度前缀。验证：长度前缀输入写入 MP4/MKV 后读回包数一致且可被 `ffmpeg` 解码器接受；音频包字节与输入一致；声明格式与字节不符的包被拒绝且不产生部分输出。
- [x] 5.5 实现 trailer 后落盘：`write_trailer` 后立即 flush，使未调用 `close` 前输出文件即可被外部完整读取。验证：写完 trailer 但不 close，另一进程读回包数与写入数量一致。

## 6. SampleConverter（平面/交错与采样格式）

- [x] 6.1 实现 `SampleConverter::configure/convert/max_output_frames/reset`：内部持 `SwrContext`，头文件不出现 libav 类型；`convert` 使用调用方提供的输出缓冲，不在内部按块分配。验证：单测覆盖 planar f32 → interleaved f32、interleaved f32 → planar f32、44.1k → 48k、单声道→立体声四类输入；交错/平面互换逐样本误差 ≤1e-6，重采样首块输出帧数多于输入且不超过 `max_output_frames`（首块含约 17 帧滤波器延迟，留待后续调用输出），单声道→立体声按 swresample 等功率规则各声道为输入的 1/√2。
- [x] 6.2 实现 `reset`：seek/flush 时清空重采样内部状态。验证：连续两段不相关信号之间调用 `reset`，第二段输出与新建转换器逐样本一致（差值 ≤1e-5）。

## 7. 集成与回归

- [x] 7.1 新增容器直通集成测试：`MultiStreamReader` 读 MP4，视频包与音频包分别按流写入 MKV，不经解码。验证：两路输出包数分别与输入对应流包数一致，每流 `pts`/`dts` 严格递增；文件由 `MultiStreamReader` 重新打开并完整解析（等价于 `ffprobe` 可解析）。音频只覆盖封装器当前支持的 AAC，其余编码走纯视频直通。
- [x] 7.2 新增参数集衔接测试：把 `StreamInfo::video.parameter_sets` 赋给 `DecoderConfig.parameter_sets` 后调用解码器 `configure`；strict 模式下缺失视频参数集返回 `missing_parameter_sets`。验证：普通与 strict 两种语义下 `configure` 均返回成功。音频方面本 change 明确不实现音频解码后端（proposal 的 Non-Goals），因此只校验 ASC 作为单条非空附属数据原样交付，不构造音频解码配置。
- [x] 7.3 依赖边界与回归检查：确认 `core` / `hal` / `platform` 无 libav 头与链接，且 `swresample` 只出现在 `ffmpeg` 目标；容器测试在 `FFMPEG_FOUND` 为假时不注册。验证：`Grep` 无命中（`hal` / `pipeline` 的 `libav` 只出现在注释）；有 FFmpeg 时 291 项、无 FFmpeg 时 224 项单测全部通过。

## 8. 软解码与裸 YUV 输出

- [x] 8.1 新增 `ffmpeg/soft_video_decoder.hpp/.cpp` 的会话生命周期：`query_capabilities` / `configure` / `flush` / `latency`。`configure` 按 `DecoderConfig.selected_capabilities.codec` 查找解码器，用 `parameter_sets` 拼 AnnexB extradata 打开 `AVCodecContext`，并用 `get_format` 把输出固定为平面 YUV。验证：`configure` 成功；未知编码名返回 `unsupported_format`；`strict` 语义下缺失参数集返回 `missing_parameter_sets`。
- [x] 8.2 实现 `submit_packet` / `retrieve`：包入队后同步 `send_packet`/`receive_frame`；`bitstream_format == avcc` 的包在提交前做长度前缀→起始码转换（长度 4 字节）。验证：同一批包分别按长度前缀（MP4 原样）与起始码（测试侧转换后声明 annexb）两条路径解码，帧数、pts 序列与布局一致。补充实测：MP4 与 MKV 都把视频存成长度前缀，因此不能靠容器类型构造起始码路径。
- [x] 8.3 实现帧落地与布局：按实际像素格式建立 `YuvLayout`（宽、高、格式、每样本字节、各平面大小），用 `FrameBufferPool` 分配紧凑缓冲，解码后逐行拷贝去除行填充；暴露 `layout()` 与 `copy_yuv()`。验证：`make_yuv_layout` 的 8bit/10bit/奇数尺寸/NV12 平面大小等于 `宽×高×系数`；端到端用例中 `copy_yuv` 写出的字节数等于各平面大小之和。
- [x] 8.4 新增端到端测试「读容器 → 软解 → 写裸 YUV」：经 `MultiStreamReader` 取视频包提交解码器，将每帧写成 `test_output/frame_%04d.yuv`。验证：未设置 `MEDIAFLOW_TEST_MEDIA` 时跳过；设置时帧数大于 0、每个文件大小为布局总和、序列中至少一帧 Y 平面不是单一值（片头可能是纯黑帧）。用例只写前 60 帧，避免整片裸 YUV 占用数 GB 磁盘。
- [x] 8.5 依赖边界复查：软解码后端只存在于 `mediaflow_ffmpeg`；`hal` / `pipeline` 头文件与链接不出现 libav；软解码与容器测试在 `FFMPEG_FOUND` 为假时全部不注册。验证：`hal` / `pipeline` 的 `libav` 命中只在注释里；测试源只在 `MEDIAFLOW_FFMPEG_FOUND` 分支注册。

## 9. 软音频解码与 MP3 直通（追加，见 design D10b）

- [x] 9.1 新增 `ffmpeg/soft_audio_decoder.hpp/.cpp`：MP3/AAC → 平面 float32，同步驱动与视频软解同构；MP3 无 extradata，AAC 的 ASC 原样注入；解码器给出非 FLTP 时返回 `unsupported_format`，不做隐式格式转换。验证：空/未知编码名分别返回 `invalid_argument` / `unsupported_format`；未配置提交返回 `not_ready`，非音频包与空包返回 `invalid_argument`；flush 后队列清空。
- [x] 9.2 新增 `tests/unit/soft_audio_decoder_test.cpp` 端到端用例：从 `MEDIAFLOW_TEST_MEDIA` 取前 60 个音频包解码，断言采样率/声道数与流元信息一致、样本为有限值且落在 float PCM 范围内、pts 不回退、样本总时长与时间戳跨度误差不超过两帧。验证：MP3 与 AAC 素材各跑一遍均通过。
- [x] 9.3 MuxStage 支持 MP3 直通：`hal::AudioCodec` 增加 `mp3`，映射 `AV_CODEC_ID_MP3`、`frame_size = 1152`、不合成 ASC；`audio_params_from` 按流编码名选择封装参数。验证：MP3 素材下原 5 项失败用例转绿（容器直通、跨流同时间戳、交错/非交错包数、读取器元信息、seek 双流回卷）；MP3 素材 295 项、AAC 素材 295 项全通过。
