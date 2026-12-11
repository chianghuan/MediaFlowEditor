// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/ffmpeg/muxer.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/codec_id.h>
#include <libavcodec/packet.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/mathematics.h>
#include <libavutil/pixfmt.h>
}

namespace mediaflow::ffmpeg {
namespace {

constexpr std::int64_t kNanosecondsPerSecond = 1'000'000'000;
constexpr std::int32_t kAacFrameSamples = 1024;
constexpr std::int32_t kMp3FrameSamples = 1152;

std::string error_text(int error) {
  char buffer[AV_ERROR_MAX_STRING_SIZE] = {};
  av_strerror(error, buffer, sizeof(buffer));
  return std::string(buffer);
}

constexpr AVRational kNanosecondsTimeBase{1, kNanosecondsPerSecond};

// AAC-LC 采样率索引表（ISO/IEC 14496-3）。
int aac_frequency_index(std::uint32_t sample_rate) noexcept {
  static constexpr std::array<std::uint32_t, 13> kRates{
      96000, 88200, 64000, 48000, 44100, 32000, 24000,
      22050, 16000, 12000, 11025, 8000,  7350};
  for (std::size_t i = 0; i < kRates.size(); ++i) {
    if (kRates[i] == sample_rate) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

// 缺少 AudioSpecificConfig 时按 AAC-LC 合成最小 ASC。
bool build_aac_asc(std::uint32_t sample_rate, std::uint32_t channel_count,
                   std::vector<std::uint8_t>& out) {
  const int index = aac_frequency_index(sample_rate);
  if (index < 0 || channel_count == 0 || channel_count > 7) {
    return false;
  }
  const std::uint16_t asc = static_cast<std::uint16_t>(
      (2U << 11) | (static_cast<std::uint16_t>(index) << 7) |
      (static_cast<std::uint16_t>(channel_count) << 3));
  out = {static_cast<std::uint8_t>(asc >> 8), static_cast<std::uint8_t>(asc & 0xFF)};
  return true;
}

// 参数集按 AnnexB 拼接为 extradata；libavformat 在写头时按容器要求转成
// avcC / hvcC。空参数集返回空缓冲，由调用方决定是否允许。
std::vector<std::uint8_t> build_annexb_extradata(
    const std::vector<std::span<const std::uint8_t>>& parameter_sets) {
  std::size_t total = 0;
  for (const auto& set : parameter_sets) {
    total += 4 + set.size();
  }
  std::vector<std::uint8_t> bytes;
  bytes.reserve(total);
  for (const auto& set : parameter_sets) {
    bytes.insert(bytes.end(), {0x00, 0x00, 0x00, 0x01});
    bytes.insert(bytes.end(), set.begin(), set.end());
  }
  return bytes;
}

bool attach_extradata(AVCodecParameters* parameters, std::span<const std::uint8_t> bytes) {
  if (bytes.empty()) {
    return true;
  }
  auto* buffer = static_cast<std::uint8_t*>(
      av_mallocz(bytes.size() + AV_INPUT_BUFFER_PADDING_SIZE));
  if (buffer == nullptr) {
    return false;
  }
  std::memcpy(buffer, bytes.data(), bytes.size());
  parameters->extradata = buffer;
  parameters->extradata_size = static_cast<int>(bytes.size());
  return true;
}

AVCodecID video_codec_id(hal::VideoCodec codec) noexcept {
  switch (codec) {
    case hal::VideoCodec::h264:
      return AV_CODEC_ID_H264;
    case hal::VideoCodec::hevc:
      return AV_CODEC_ID_HEVC;
    case hal::VideoCodec::av1:
      return AV_CODEC_ID_AV1;
  }
  return AV_CODEC_ID_NONE;
}

AVPixelFormat pixel_format(hal::BitDepth depth) noexcept {
  return depth == hal::BitDepth::bit10 ? AV_PIX_FMT_YUV420P10LE : AV_PIX_FMT_YUV420P;
}

AVCodecID audio_codec_id(hal::AudioCodec codec) noexcept {
  switch (codec) {
    case hal::AudioCodec::aac:
      return AV_CODEC_ID_AAC;
    case hal::AudioCodec::mp3:
      return AV_CODEC_ID_MP3;
  }
  return AV_CODEC_ID_NONE;
}

AVColorPrimaries color_primaries(hal::ColorPrimaries primaries) noexcept {
  switch (primaries) {
    case hal::ColorPrimaries::bt709:
      return AVCOL_PRI_BT709;
    case hal::ColorPrimaries::bt601:
      return AVCOL_PRI_SMPTE170M;
    case hal::ColorPrimaries::display_p3:
      return AVCOL_PRI_SMPTE432;
    case hal::ColorPrimaries::bt2020:
      return AVCOL_PRI_BT2020;
    case hal::ColorPrimaries::unspecified:
      return AVCOL_PRI_UNSPECIFIED;
  }
  return AVCOL_PRI_UNSPECIFIED;
}

AVColorTransferCharacteristic color_transfer(hal::TransferFunction transfer) noexcept {
  switch (transfer) {
    case hal::TransferFunction::sdr:
      return AVCOL_TRC_BT709;
    case hal::TransferFunction::srgb:
      return AVCOL_TRC_IEC61966_2_1;
    case hal::TransferFunction::linear:
      return AVCOL_TRC_LINEAR;
    case hal::TransferFunction::pq:
      return AVCOL_TRC_SMPTE2084;
    case hal::TransferFunction::hlg:
      return AVCOL_TRC_ARIB_STD_B67;
    case hal::TransferFunction::unspecified:
      return AVCOL_TRC_UNSPECIFIED;
  }
  return AVCOL_TRC_UNSPECIFIED;
}

AVColorSpace color_space(hal::MatrixCoefficients matrix) noexcept {
  switch (matrix) {
    case hal::MatrixCoefficients::bt709:
      return AVCOL_SPC_BT709;
    case hal::MatrixCoefficients::bt601:
      return AVCOL_SPC_SMPTE170M;
    case hal::MatrixCoefficients::bt2020_ncl:
      return AVCOL_SPC_BT2020_NCL;
    case hal::MatrixCoefficients::smpte2085:
      return AVCOL_SPC_SMPTE2085;
    case hal::MatrixCoefficients::identity:
    case hal::MatrixCoefficients::unspecified:
      // identity 表示 RGB 直通，但默认构造也是 identity；未显式声明色彩时
      // 标成 UNSPECIFIED，避免把普通 YUV 误标为 RGB。
      return AVCOL_SPC_UNSPECIFIED;
  }
  return AVCOL_SPC_UNSPECIFIED;
}

AVColorRange color_range(hal::ColorRange range) noexcept {
  switch (range) {
    case hal::ColorRange::limited:
      return AVCOL_RANGE_MPEG;
    case hal::ColorRange::full:
      return AVCOL_RANGE_JPEG;
    case hal::ColorRange::unspecified:
      return AVCOL_RANGE_UNSPECIFIED;
  }
  return AVCOL_RANGE_UNSPECIFIED;
}

// 视频时间基取 1/fps，由帧时长反推；无效帧时长退化为 1/30。
AVRational video_time_base(std::chrono::nanoseconds frame_duration) noexcept {
  if (frame_duration.count() <= 0) {
    return AVRational{1, 30};
  }
  const double fps = static_cast<double>(kNanosecondsPerSecond) /
                     static_cast<double>(frame_duration.count());
  const auto rounded = static_cast<int>(std::llround(fps));
  return AVRational{1, std::max(1, rounded)};
}

std::int64_t rescale_to(const AVRational& target, std::chrono::nanoseconds value) noexcept {
  return av_rescale_q(value.count(), kNanosecondsTimeBase, target);
}

// 把 4 字节长度前缀就地改写为起始码（00 00 00 01）。
// 两种布局的每个 NALU 位置完全一致，因此不需要搬移数据；
// 返回 false 表示数据并非合法的长度前缀序列，调用方不得写出该包。
bool length_prefixed_to_annexb(std::uint8_t* data, std::size_t size) noexcept {
  std::size_t position = 0;
  while (position < size) {
    if (size - position < 4) {
      return false;
    }
    const std::size_t length = (static_cast<std::size_t>(data[position]) << 24) |
                               (static_cast<std::size_t>(data[position + 1]) << 16) |
                               (static_cast<std::size_t>(data[position + 2]) << 8) |
                               static_cast<std::size_t>(data[position + 3]);
    position += 4;
    if (length == 0 || length > size - position) {
      return false;
    }
    data[position - 4] = 0;
    data[position - 3] = 0;
    data[position - 2] = 0;
    data[position - 1] = 1;
    position += length;
  }
  return position == size;
}

}  // namespace

class MuxStage::Impl {
 public:
  explicit Impl(core::TokenTracer tracer) : tracer_(std::move(tracer)) {}
  ~Impl() { close(); }

  core::Status open(const std::string& path, std::string_view format,
                    std::span<const hal::StreamParams> streams,
                    const hal::MuxOptions& options);
  core::Status write_header();
  core::Status submit_packet(const EncodedPacket& packet);
  core::Status write_trailer();
  void close() noexcept;

  bool opened() const noexcept { return format_ != nullptr; }
  bool header_written() const noexcept { return header_written_; }
  bool trailer_written() const noexcept { return trailer_written_; }

 private:
  struct StreamState {
    hal::StreamKind kind = hal::StreamKind::video;
    std::chrono::nanoseconds frame_duration{0};
    bool has_last_dts = false;
    std::chrono::nanoseconds last_dts{0};
    std::int64_t duration_ticks = 0;
  };

  core::Status fail(const char* operation, int error) {
    tracer_.logf(core::LogLevel::error, core::TraceContext{}, "mux: %s failed: %s", operation,
                 error_text(error).c_str());
    return core::ErrorCode::container_write_failed;
  }

  core::Status reject(const char* reason) {
    tracer_.logf(core::LogLevel::warn, core::TraceContext{}, "mux: %s", reason);
    return core::ErrorCode::invalid_argument;
  }

  core::Status configure_video(AVStream* stream, const hal::VideoStreamParams& parameters);
  core::Status configure_audio(AVStream* stream, const hal::AudioStreamParams& parameters);
  void refresh_durations() noexcept;

  core::TokenTracer tracer_;
  AVFormatContext* format_ = nullptr;
  std::vector<StreamState> streams_;
  std::optional<BitstreamFormat> video_input_format_;
  bool header_written_ = false;
  bool trailer_written_ = false;
  bool interleave_ = true;
  bool fast_start_ = false;
};

core::Status MuxStage::Impl::configure_video(AVStream* stream,
                                             const hal::VideoStreamParams& parameters) {
  AVCodecParameters* codecpar = stream->codecpar;
  codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
  codecpar->codec_id = video_codec_id(parameters.codec);
  codecpar->width = static_cast<int>(parameters.width);
  codecpar->height = static_cast<int>(parameters.height);
  codecpar->format = pixel_format(parameters.color.bit_depth);
  codecpar->color_primaries = color_primaries(parameters.color.primaries);
  codecpar->color_trc = color_transfer(parameters.color.transfer);
  codecpar->color_space = color_space(parameters.color.matrix);
  codecpar->color_range = color_range(parameters.color.range);

  const std::vector<std::uint8_t> extradata = build_annexb_extradata(parameters.parameter_sets);
  if (!attach_extradata(codecpar, extradata)) {
    return core::ErrorCode::container_write_failed;
  }

  const AVRational time_base = video_time_base(parameters.frame_duration);
  stream->time_base = time_base;
  stream->avg_frame_rate = AVRational{time_base.den, time_base.num};
  stream->r_frame_rate = stream->avg_frame_rate;
  return {};
}

core::Status MuxStage::Impl::configure_audio(AVStream* stream,
                                             const hal::AudioStreamParams& parameters) {
  AVCodecParameters* codecpar = stream->codecpar;
  codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
  codecpar->codec_id = audio_codec_id(parameters.codec);
  codecpar->sample_rate = static_cast<int>(parameters.sample_rate);
  av_channel_layout_default(&codecpar->ch_layout, static_cast<int>(parameters.channel_count));

  if (parameters.codec == hal::AudioCodec::mp3) {
    // MP3 直通：不带 ASC，帧边界由码流自身界定。
    codecpar->frame_size = kMp3FrameSamples;
    if (!parameters.extradata.empty() && !attach_extradata(codecpar, parameters.extradata)) {
      return core::ErrorCode::container_write_failed;
    }
    stream->time_base = AVRational{1, static_cast<int>(parameters.sample_rate)};
    return {};
  }

  codecpar->frame_size = kAacFrameSamples;
#ifdef AV_PROFILE_AAC_LOW
  codecpar->profile = AV_PROFILE_AAC_LOW;
#else
  codecpar->profile = FF_PROFILE_AAC_LOW;  // FFmpeg 6.1 之前使用 FF_ 前缀
#endif

  if (!parameters.extradata.empty()) {
    if (!attach_extradata(codecpar, parameters.extradata)) {
      return core::ErrorCode::container_write_failed;
    }
  } else {
    std::vector<std::uint8_t> asc;
    if (!build_aac_asc(parameters.sample_rate, parameters.channel_count, asc)) {
      tracer_.logf(core::LogLevel::warn, core::TraceContext{},
                   "mux: AAC parameters need extradata or a supported sample rate/channel count");
      return core::ErrorCode::unsupported_format;
    }
    if (!attach_extradata(codecpar, asc)) {
      return core::ErrorCode::container_write_failed;
    }
  }

  stream->time_base = AVRational{1, static_cast<int>(parameters.sample_rate)};
  return {};
}

core::Status MuxStage::Impl::open(const std::string& path, std::string_view format,
                                  std::span<const hal::StreamParams> streams,
                                  const hal::MuxOptions& mux_options) {
  if (format_ != nullptr) {
    return reject("open called while already opened");
  }
  if (streams.empty()) {
    return reject("no streams requested");
  }
  for (const hal::StreamParams& parameters : streams) {
    if (parameters.kind == hal::StreamKind::video) {
      if (parameters.video.width == 0 || parameters.video.height == 0) {
        return reject("video width/height must be non-zero");
      }
      if (parameters.video.codec == hal::VideoCodec::av1) {
        tracer_.logf(core::LogLevel::warn, core::TraceContext{}, "mux: AV1 is not supported yet");
        return core::ErrorCode::unsupported_format;
      }
    } else if (parameters.kind == hal::StreamKind::audio) {
      if (parameters.audio.sample_rate == 0 || parameters.audio.channel_count == 0 ||
          parameters.audio.channel_count > 8) {
        return reject("audio sample rate/channel count is invalid");
      }
    } else {
      return reject("only video and audio streams can be muxed");
    }
  }

  // FFmpeg 中 .m4a 音频容器对应的 muxer 短名为 "ipod"；统一在此映射，上层可直接传 "m4a"。
  const std::string format_name = (format == "m4a") ? std::string("ipod") : std::string(format);
  if (avformat_alloc_output_context2(&format_, nullptr, format_name.c_str(), path.c_str()) < 0 ||
      format_ == nullptr) {
    format_ = nullptr;
    return reject("unknown output container format");
  }
#ifdef AVFMT_FLAG_AUTO_BSF
  // 由 libavformat 按 muxer 的请求自动插入比特流过滤器（例如 AnnexB → AVCC），
  // 避免在封装层重复实现格式适配。
  format_->flags |= AVFMT_FLAG_AUTO_BSF;
#endif

  streams_.reserve(streams.size());
  for (const hal::StreamParams& parameters : streams) {
    AVStream* stream = avformat_new_stream(format_, nullptr);
    if (stream == nullptr) {
      close();
      return fail("avformat_new_stream", AVERROR(ENOMEM));
    }
    StreamState state;
    state.kind = parameters.kind;
    core::Status status;
    if (parameters.kind == hal::StreamKind::video) {
      status = configure_video(stream, parameters.video);
      state.frame_duration = parameters.video.frame_duration;
    } else {
      status = configure_audio(stream, parameters.audio);
      state.frame_duration = parameters.audio.frame_duration;
    }
    if (!status.ok()) {
      close();
      return status;
    }
    streams_.push_back(state);
  }
  refresh_durations();

  if ((format_->oformat->flags & AVFMT_NOFILE) == 0) {
    const int result = avio_open(&format_->pb, path.c_str(), AVIO_FLAG_WRITE);
    if (result < 0) {
      const core::Status status = fail("avio_open", result);
      close();
      return status;
    }
  }

  interleave_ = mux_options.interleave;
  fast_start_ = mux_options.fast_start;
  for (const auto& [key, value] : mux_options.metadata) {
    if (!key.empty()) {
      av_dict_set(&format_->metadata, key.c_str(), value.c_str(), 0);
    }
  }
  return {};
}

core::Status MuxStage::Impl::write_header() {
  if (format_ == nullptr) {
    return core::ErrorCode::not_ready;
  }
  if (header_written_) {
    return reject("write_header called twice");
  }
  AVDictionary* options = nullptr;
  if (fast_start_) {
    av_dict_set(&options, "movflags", "+faststart", 0);
  }
  const int result = avformat_write_header(format_, options != nullptr ? &options : nullptr);
  av_dict_free(&options);
  if (result < 0) {
    return fail("avformat_write_header", result);
  }
  header_written_ = true;
  // muxer 可能在写头时改写流时间基，按最终值重算每包时长。
  refresh_durations();
  return {};
}

void MuxStage::Impl::refresh_durations() noexcept {
  for (std::size_t i = 0; i < streams_.size(); ++i) {
    const AVStream* stream = format_->streams[i];
    StreamState& state = streams_[i];
    if (state.kind == hal::StreamKind::audio && state.frame_duration.count() <= 0) {
      state.duration_ticks = kAacFrameSamples;
      continue;
    }
    state.duration_ticks = rescale_to(stream->time_base, state.frame_duration);
  }
}

core::Status MuxStage::Impl::submit_packet(const EncodedPacket& packet) {
  if (format_ == nullptr || !header_written_) {
    // 规范要求：未写文件头就写包返回容器写入失败，且不产生部分输出。
    return core::ErrorCode::container_write_failed;
  }
  if (trailer_written_) {
    return reject("submit_packet called after write_trailer");
  }
  const std::size_t stream_index = packet.stream_index;
  if (stream_index >= streams_.size()) {
    return reject("packet stream_index is out of range");
  }
  StreamState& state = streams_[stream_index];
  if (state.kind != packet.kind) {
    return reject("packet kind does not match its stream parameters");
  }
  // 同流按解码序（DTS）严格递增校验：兼容含 B 帧的合法重排码流，同时拒绝乱序/重复包。
  if (packet.pts < packet.dts) {
    tracer_.logf(core::LogLevel::warn, core::TraceContext{},
                 "mux: stream %u packet pts < dts", packet.stream_index);
    return core::ErrorCode::mux_pts_not_monotonic;
  }
  if (state.has_last_dts && packet.dts <= state.last_dts) {
    tracer_.logf(core::LogLevel::warn, core::TraceContext{},
                 "mux: stream %u dts is not strictly increasing", packet.stream_index);
    return core::ErrorCode::mux_pts_not_monotonic;
  }
  if (packet.kind == hal::StreamKind::video) {
    if (!video_input_format_.has_value()) {
      video_input_format_ = packet.bitstream_format;
    } else if (*video_input_format_ != packet.bitstream_format) {
      return reject("mixed bitstream formats in one output file");
    }
  }

  AVStream* stream = format_->streams[stream_index];
  AVPacket* native = av_packet_alloc();
  if (native == nullptr) {
    return fail("av_packet_alloc", AVERROR(ENOMEM));
  }
  if (av_new_packet(native, static_cast<int>(packet.data.size())) < 0) {
    av_packet_free(&native);
    return fail("av_new_packet", AVERROR(ENOMEM));
  }
  if (!packet.data.empty()) {
    std::memcpy(native->data, packet.data.data(), packet.data.size());
  }
  // 视频统一以 AnnexB 提交给容器库，由容器按自身需要转成 AVCC；
  // extradata 同样是 AnnexB，两者必须一致，否则 muxer 会静默丢包。
  if (packet.kind == hal::StreamKind::video &&
      packet.bitstream_format != BitstreamFormat::annexb) {
    if (!length_prefixed_to_annexb(native->data, static_cast<std::size_t>(native->size))) {
      av_packet_free(&native);
      return reject("video packet is not a valid length-prefixed bitstream");
    }
  }
  native->pts = rescale_to(stream->time_base, packet.pts);
  native->dts = rescale_to(stream->time_base, packet.dts);
  native->duration = state.duration_ticks;
  native->stream_index = static_cast<int>(stream_index);
  native->flags = packet.is_key_frame ? AV_PKT_FLAG_KEY : 0;

  const int result = interleave_ ? av_interleaved_write_frame(format_, native)
                                 : av_write_frame(format_, native);
  av_packet_free(&native);
  if (result < 0) {
    return fail(interleave_ ? "av_interleaved_write_frame" : "av_write_frame", result);
  }

  state.last_dts = packet.dts;
  state.has_last_dts = true;
  return {};
}

core::Status MuxStage::Impl::write_trailer() {
  if (format_ == nullptr || !header_written_) {
    return core::ErrorCode::not_ready;
  }
  if (trailer_written_) {
    return reject("write_trailer called twice");
  }
  const int result = av_write_trailer(format_);
  if (result < 0) {
    return fail("av_write_trailer", result);
  }
  // trailer 写出后立即落盘，使关闭前输出文件即可被外部完整读取。
  if (format_->pb != nullptr) {
    avio_flush(format_->pb);
  }
  trailer_written_ = true;
  return {};
}

void MuxStage::Impl::close() noexcept {
  if (format_ != nullptr) {
    if (format_->pb != nullptr) {
      avio_closep(&format_->pb);
    }
    avformat_free_context(format_);
    format_ = nullptr;
  }
  streams_.clear();
  video_input_format_.reset();
  header_written_ = false;
  trailer_written_ = false;
  interleave_ = true;
  fast_start_ = false;
}

MuxStage::MuxStage(core::TokenTracer tracer)
    : impl_(std::make_unique<Impl>(std::move(tracer))) {}

MuxStage::~MuxStage() = default;

core::Status MuxStage::open(const std::string& path, std::string_view format,
                            std::span<const hal::StreamParams> streams,
                            const hal::MuxOptions& options) {
  return impl_->open(path, format, streams, options);
}

core::Status MuxStage::write_header() { return impl_->write_header(); }

core::Status MuxStage::submit_packet(const EncodedPacket& packet) {
  return impl_->submit_packet(packet);
}

core::Status MuxStage::write_trailer() { return impl_->write_trailer(); }

void MuxStage::close() noexcept { impl_->close(); }

bool MuxStage::opened() const noexcept { return impl_->opened(); }

bool MuxStage::header_written() const noexcept { return impl_->header_written(); }

bool MuxStage::trailer_written() const noexcept { return impl_->trailer_written(); }

}  // namespace mediaflow::ffmpeg
