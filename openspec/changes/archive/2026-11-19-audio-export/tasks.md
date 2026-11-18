## 0. 前置约定

- 编码格式矩阵：仅 AAC-LC；采样率与声道数跟随工程音频格式（默认 48kHz / 立体声）。
- 构建前置：沿用 ffmpeg-container 的 FFmpeg 5.0+ 动态库（`avcodec` / `avutil` / `swresample`）。
- 原 2.x–5.x 的 AudioEncodeStage、AudioExportSink、导出装配与端到端任务已全部废弃，不属于本 change 的交付范围。

## 1. FFmpeg 音频编码后端

- [x] 1.1 新增 `ffmpeg/audio_encoder.hpp/.cpp`：`AudioEncoder` 封装 `AVCodecContext`（AAC-LC），对外暴露 `configure/submit/next_packet/flush/reset/close` 与 `stream_params()`；头文件不得出现 libav 类型。验证：`Grep "<libav" ffmpeg/audio_encoder.hpp` 无命中；单个静态测试程序可编码 1 秒静音并解码回来。
- [x] 1.2 实现 `stream_params()`：从编码器上下文导出采样率、声道数、AudioSpecificConfig（extradata）与帧时长，填充 `AudioStreamParams`。验证：用 mux 侧读回的 `codecpar` 与编码阶段给出的参数逐项比对一致。
- [x] 1.3 在 `core/error.hpp` 的音频段（300-399）新增 `audio_encode_failed`、`audio_encode_config_unsupported` 并补 `error_message` 文案；实现编码器错误映射：打开失败 → `audio_encode_config_unsupported`，提交/编码失败 → `audio_encode_failed`，并把 `av_strerror` 文本写入当前 token 的 trace。验证：用不支持的采样率与人为破坏的上下文各触发一次，断言错误码与 trace 内容；错误码不与既有段重值。
