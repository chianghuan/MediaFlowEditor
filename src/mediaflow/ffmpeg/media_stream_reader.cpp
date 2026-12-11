// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/ffmpeg/media_stream_reader.hpp"
#include "mediaflow/ffmpeg/color_mapping.hpp"
#include "mediaflow/ffmpeg/display_orientation.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <deque>
#include <utility>

#include "mediaflow/ffmpeg/parameter_sets.hpp"
#include "mediaflow/ffmpeg/time_base.hpp"
#include "mediaflow/ffmpeg/timestamp_unwrapper.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/mathematics.h>
}

namespace mediaflow::ffmpeg {
namespace {

constexpr std::size_t kKindCount = 4;

std::string error_text(int error) {
  char buffer[AV_ERROR_MAX_STRING_SIZE] = {};
  av_strerror(error, buffer, sizeof(buffer));
  return std::string(buffer);
}

std::chrono::nanoseconds rational_to_nanoseconds(AVRational rate) noexcept {
  if (rate.num <= 0 || rate.den <= 0) {
    return std::chrono::nanoseconds{0};
  }
  return std::chrono::nanoseconds{std::int64_t{1'000'000'000} * rate.den / rate.num};
}

std::size_t packet_footprint(const EncodedPacket& packet) noexcept {
  return packet.data.size() + packet.side_data.size() * sizeof(SideDataEntry) +
         sizeof(EncodedPacket);
}

}  // namespace

class MediaStreamReader::Impl {
 public:
  explicit Impl(ReaderOptions options) : options_(std::move(options)) {}
  ~Impl() { close(); }

  core::Expected<ContainerInfo> open(const std::string& path) {
    close();

    AVFormatContext* format = nullptr;
    int result = avformat_open_input(&format, path.c_str(), nullptr, nullptr);
    if (result < 0) {
      log_error("avformat_open_input", result);
      return core::ErrorCode::container_open_failed;
    }
    format_ = format;
    // 安装打断回调：barrier 定位前可打断阻塞在 IO 上的 av_read_frame。
    format_->interrupt_callback.callback = &Impl::interrupt_callback;
    format_->interrupt_callback.opaque = &abort_;

    result = avformat_find_stream_info(format_, nullptr);
    if (result < 0) {
      log_error("avformat_find_stream_info", result);
      close();
      return core::ErrorCode::container_open_failed;
    }

    const std::string format_name =
        format_->iformat != nullptr && format_->iformat->name != nullptr
            ? std::string(format_->iformat->name)
            : std::string{};
    // 容器名只作为兜底：MKV 同样可能存 avcC，真实布局以流级 extradata 为准。
    container_format_ = format_name.find("mp4") != std::string::npos ||
                                format_name.find("mov") != std::string::npos
                            ? BitstreamFormat::avcc
                            : BitstreamFormat::annexb;

    if (format_->duration != AV_NOPTS_VALUE && format_->duration > 0) {
      info_.duration = std::chrono::nanoseconds{
          av_rescale(format_->duration, 1'000'000'000, AV_TIME_BASE)};
    }

    streams_.reserve(format_->nb_streams);
    info_.streams.clear();
    fill_streams();
    // 素材时间轴零点 = 容器呈现起点：编辑列表可裁掉开头（start_time > 0），
    // B 帧预滚与编码器 priming 也可能让首帧 pts 为负。
    origin_ = resolve_origin();
    fill_video_keyframes();
    io_interrupted_.store(false, std::memory_order_relaxed);

    std::fill(std::begin(has_kind_), std::end(has_kind_), false);
    for (const auto& state : streams_) {
      const bool subscribed =
          (options_.subscribed_kinds & (1U << static_cast<unsigned>(state.kind))) != 0;
      if (!subscribed) {
        // 未订阅的流不产生包：既避免无界积压，也避免误以为存在可用包。
        if (format_->streams != nullptr &&
            static_cast<unsigned>(state.index) < format_->nb_streams) {
          format_->streams[state.index]->discard = AVDISCARD_ALL;
        }
        continue;
      }
      has_kind_[static_cast<std::size_t>(state.kind)] = true;
    }
    return info_;
  }

  core::Status seek(std::chrono::nanoseconds timeline_ts) {
    return reposition(timeline_ts);
  }

  core::Expected<SeekOutcome> seek(std::chrono::nanoseconds timeline_ts, SeekOptions options) {
    if (format_ == nullptr) {
      return core::ErrorCode::container_seek_failed;
    }
    // 前向续读：所有已交付位置都必须不晚于目标，否则会漏掉已消费点与目标之间的包。
    // 跨度以最落后的已交付位置为基准，交给调用方按 GOP 预算约束。
    if (options.mode == SeekMode::forward_ok && !eof_) {
      bool ahead = true;
      std::optional<std::chrono::nanoseconds> earliest;
      for (std::size_t i = 0; i < kKindCount; ++i) {
        if (!has_kind_[i] || !last_delivered_[i].has_value()) {
          continue;
        }
        const std::chrono::nanoseconds position = *last_delivered_[i];
        if (timeline_ts < position) {
          ahead = false;
          break;
        }
        if (!earliest.has_value() || position < *earliest) {
          earliest = position;
        }
      }
      const bool within_span =
          !earliest.has_value() || options.max_forward_span.count() <= 0 ||
          timeline_ts - *earliest <= options.max_forward_span;
      if (ahead && within_span) {
        return SeekOutcome::continued;
      }
    }

    const core::Status status = reposition(timeline_ts);
    if (!status.ok()) {
      return status.error();
    }
    return SeekOutcome::repositioned;
  }

  core::Status flush() {
    if (format_ == nullptr) {
      return {};
    }
    avformat_flush(format_);
    clear_queues();
    eof_ = false;
    io_interrupted_.store(false, std::memory_order_relaxed);
    ++stats_.seek_count;
    ++epoch_;
    reset_delivered_positions();
    for (auto& state : streams_) {
      state.reanchor_pending = true;
    }
    return {};
  }

  core::Expected<EncodedPacket> next_packet(StreamKind kind) {
    const auto index = static_cast<std::size_t>(kind);
    if (format_ == nullptr) {
      return core::ErrorCode::container_read_failed;
    }
    if (!has_kind_[index]) {
      return core::ErrorCode::container_eof;
    }
    if (!queues_[index].empty()) {
      return pop(kind);
    }
    if (eof_) {
      return core::ErrorCode::container_eof;
    }

    while (true) {
      if (!queues_[index].empty()) {
        return pop(kind);
      }
      if (eof_) {
        return core::ErrorCode::container_eof;
      }
      // 硬预算：本类别已空但其它已订阅类别的积压达到上限，停止读取并让上游
      // 背压等待（消费掉积压后才能继续），不再「告警后继续」造成无界内存。
      if (queued_bytes() >= options_.memory_budget) {
        ++stats_.budget_overruns;
        return core::ErrorCode::not_ready;
      }

      AVPacket* native = av_packet_alloc();
      if (native == nullptr) {
        return core::ErrorCode::container_read_failed;
      }
      const int result = av_read_frame(format_, native);
      if (result < 0) {
        av_packet_free(&native);
        if (result == AVERROR_EOF) {
          eof_ = true;
          return core::ErrorCode::container_eof;
        }
        if (result == AVERROR_EXIT) {
          // barrier 主动打断：不是 EOF，也不是硬错误，交给上游按取消收束；
          // 标记 IO 已中断，确保后续定位走硬 seek 重新同步解复用器内部状态。
          io_interrupted_.store(true, std::memory_order_relaxed);
          return core::ErrorCode::cancelled;
        }
        log_error("av_read_frame", result);
        return core::ErrorCode::container_read_failed;
      }

      ++stats_.packets_read;
      enqueue(native);
      av_packet_unref(native);
      av_packet_free(&native);
    }
  }

  void close() noexcept {
    if (format_ != nullptr) {
      avformat_close_input(&format_);
      format_ = nullptr;
    }
    clear_queues();
    reset_delivered_positions();
    streams_.clear();
    info_ = ContainerInfo{};
    eof_ = false;
    epoch_ = 0;
    origin_ = std::chrono::nanoseconds{0};
    video_keyframes_.clear();
    io_interrupted_.store(false, std::memory_order_relaxed);
    std::fill(std::begin(has_kind_), std::end(has_kind_), false);
  }

  const ContainerInfo& info() const noexcept { return info_; }
  const ReaderStats& stats() const noexcept { return stats_; }
  const core::KeyframeIndex& video_keyframes() const noexcept { return video_keyframes_; }
  std::uint64_t epoch() const noexcept { return epoch_; }

  void set_abort(bool abort) noexcept { abort_.store(abort, std::memory_order_relaxed); }
  bool aborting() const noexcept { return abort_.load(std::memory_order_relaxed); }
  bool io_interrupted() const noexcept { return io_interrupted_.load(std::memory_order_relaxed); }

 private:
  // libav 的打断回调：返回非 0 让阻塞中的容器 IO 立即返回 AVERROR_EXIT。
  static int interrupt_callback(void* opaque) noexcept {
    const auto* flag = static_cast<std::atomic<bool>*>(opaque);
    return flag->load(std::memory_order_relaxed) ? 1 : 0;
  }

  struct StreamState {
    int index = -1;
    StreamKind kind = StreamKind::video;
    Rational time_base{1, 1000};
    VideoCodec video_codec = VideoCodec::h264;
    bool has_video_codec = false;
    BitstreamFormat bitstream_format = BitstreamFormat::annexb;
    bool reanchor_pending = false;
    std::int64_t first_raw_dts = 0;
    // 首包 dts 到素材时间轴零点的偏移：仅在容器缺 pts 时用 dts 兜底。
    std::chrono::nanoseconds dts_to_timeline{0};
    // 容器给出的流起点（可能为负或大于 0）；format 起点缺失时作为兜底。
    std::optional<std::chrono::nanoseconds> start_time;
    std::unique_ptr<TimestampUnwrapper> unwrapper;
    ParameterSetStore parameter_sets;
    std::vector<std::uint8_t> extradata;
  };

  void fill_streams() {
    for (unsigned i = 0; i < format_->nb_streams; ++i) {
      AVStream* stream = format_->streams[i];
      if (stream == nullptr || stream->codecpar == nullptr) {
        continue;
      }
      const AVCodecParameters* parameters = stream->codecpar;
      StreamKind kind;
      if (parameters->codec_type == AVMEDIA_TYPE_VIDEO) {
        kind = StreamKind::video;
      } else if (parameters->codec_type == AVMEDIA_TYPE_AUDIO) {
        kind = StreamKind::audio;
      } else {
        continue;
      }

      StreamState state;
      state.index = static_cast<int>(i);
      state.kind = kind;
      state.time_base = Rational{stream->time_base.num, stream->time_base.den};
      if (stream->start_time != AV_NOPTS_VALUE) {
        const auto start = to_nanoseconds(stream->start_time, state.time_base);
        if (start.has_value()) {
          state.start_time = start->value;
        }
      }

      StreamInfo info;
      info.stream_index = static_cast<std::uint8_t>(i);
      info.kind = kind;

      std::chrono::nanoseconds nominal = options_.nominal_interval;
      if (kind == StreamKind::video) {
        info.video.width = static_cast<std::uint32_t>(std::max(parameters->width, 0));
        info.video.height = static_cast<std::uint32_t>(std::max(parameters->height, 0));
        const DisplayOrientation orientation = resolve_stream_orientation(stream);
        info.video.rotation_cw = orientation.rotation_cw;
        info.video.flip_horizontal = orientation.flip_horizontal;
        const auto [sar_num, sar_den] = resolve_stream_sar(format_, stream);
        info.video.sar_num = sar_num;
        info.video.sar_den = sar_den;
        info.video.codec_name = codec_name(parameters->codec_id);
        info.video.color = extract_av_color_info(
            parameters->color_primaries, parameters->color_trc, parameters->color_space,
            parameters->color_range, static_cast<AVPixelFormat>(parameters->format));
        state.has_video_codec = parameters->codec_id == AV_CODEC_ID_H264 ||
                                parameters->codec_id == AV_CODEC_ID_HEVC;
        state.video_codec = parameters->codec_id == AV_CODEC_ID_HEVC ? VideoCodec::hevc
                                                                     : VideoCodec::h264;
        state.bitstream_format =
            detect_bitstream_format(parameters, container_format_);
        if (state.has_video_codec && parameters->extradata != nullptr &&
            parameters->extradata_size > 0) {
          state.parameter_sets.parse_extradata(
              std::span<const std::uint8_t>(
                  parameters->extradata,
                  static_cast<std::size_t>(parameters->extradata_size)),
              state.video_codec);
        }
        info.video.parameter_sets = state.parameter_sets.sets();
        if (nominal.count() == 0) {
          nominal = rational_to_nanoseconds(stream->avg_frame_rate);
        }
      } else {
        info.audio.sample_rate =
            static_cast<std::uint32_t>(std::max(parameters->sample_rate, 0));
        info.audio.channel_count =
            static_cast<std::uint32_t>(std::max(parameters->ch_layout.nb_channels, 0));
        info.audio.codec_name = codec_name(parameters->codec_id);
        if (parameters->extradata != nullptr && parameters->extradata_size > 0) {
          state.extradata.assign(parameters->extradata,
                                 parameters->extradata + parameters->extradata_size);
          info.audio.parameter_sets.emplace_back(state.extradata.data(),
                                                 state.extradata.size());
        }
        info.audio.frame_duration = audio_frame_duration(parameters);
        if (nominal.count() == 0) {
          nominal = info.audio.frame_duration;
        }
      }

      TimestampUnwrapperConfig config;
      config.time_base = state.time_base;
      config.wrap_bits = options_.wrap_bits;
      config.nominal_interval = nominal;
      state.unwrapper = std::make_unique<TimestampUnwrapper>(config);

      streams_.push_back(std::move(state));
      info_.streams.push_back(std::move(info));

      const auto public_index = static_cast<std::uint8_t>(i);
      if (kind == StreamKind::video && !info_.video_stream_index.has_value()) {
        info_.video_stream_index = public_index;
      } else if (kind == StreamKind::audio && !info_.audio_stream_index.has_value()) {
        info_.audio_stream_index = public_index;
      }
    }
  }

  // 从容器内存索引表（如 MP4 stss）零 IO 提取主视频流关键帧时间戳，供同 GOP 前向续解判定。
  void fill_video_keyframes() {
    video_keyframes_.clear();
    if (format_ == nullptr || !info_.video_stream_index.has_value()) {
      return;
    }
    const unsigned stream_idx = info_.video_stream_index.value();
    if (stream_idx >= format_->nb_streams || format_->streams[stream_idx] == nullptr) {
      return;
    }
    AVStream* stream = format_->streams[stream_idx];
    const Rational tb{stream->time_base.num, stream->time_base.den};
    if (tb.num <= 0 || tb.den <= 0) {
      return;
    }
    const int count = avformat_index_get_entries_count(stream);
    if (count <= 0) {
      return;
    }
    std::vector<core::Keyframe> keyframes;
    keyframes.reserve(static_cast<std::size_t>(std::min(count, 4096)));
    for (int i = 0; i < count; ++i) {
      const AVIndexEntry* entry = avformat_index_get_entry(stream, i);
      if (entry == nullptr || (entry->flags & AVINDEX_KEYFRAME) == 0 ||
          entry->timestamp == AV_NOPTS_VALUE) {
        continue;
      }
      const auto ts = to_nanoseconds(entry->timestamp, tb);
      if (!ts.has_value()) {
        continue;
      }
      keyframes.push_back(core::Keyframe{ts->value - origin_,
                                         entry->pos >= 0 ? static_cast<std::uint64_t>(entry->pos)
                                                         : 0ULL});
    }
    video_keyframes_.assign(std::move(keyframes));
  }

  // 素材时间轴零点：容器呈现起点。编辑列表裁掉开头时大于 0；B 帧预滚 /
  // 编码器 priming 时可能为负。以 format 级起点为准，缺失时取各流起点最小值。
  std::chrono::nanoseconds resolve_origin() const noexcept {
    if (format_ != nullptr && format_->start_time != AV_NOPTS_VALUE) {
      return std::chrono::nanoseconds{
          av_rescale(format_->start_time, 1'000'000'000, AV_TIME_BASE)};
    }
    std::optional<std::chrono::nanoseconds> earliest;
    for (const StreamState& state : streams_) {
      if (!state.start_time.has_value()) {
        continue;
      }
      if (!earliest.has_value() || *state.start_time < *earliest) {
        earliest = state.start_time;
      }
    }
    return earliest.value_or(std::chrono::nanoseconds{0});
  }

  // 比特流布局以流级 extradata 为准：avcC/hvcC 以版本号 1 开头，
  // 带内参数集则以起始码开头。两者都不是时退回容器名推断。
  static BitstreamFormat detect_bitstream_format(const AVCodecParameters* parameters,
                                                 BitstreamFormat fallback) noexcept {
    const std::uint8_t* extradata = parameters->extradata;
    const int size = parameters->extradata_size;
    if (extradata == nullptr || size <= 0) {
      return fallback;
    }
    if (extradata[0] == 1) {
      return BitstreamFormat::avcc;
    }
    if (size >= 3 && extradata[0] == 0 && extradata[1] == 0 &&
        (extradata[2] == 1 || (extradata[2] == 0 && size >= 4 && extradata[3] == 1))) {
      return BitstreamFormat::annexb;
    }
    return fallback;
  }

  static std::string codec_name(AVCodecID codec) {
    const char* name = avcodec_get_name(codec);
    return name != nullptr ? std::string(name) : std::string{};
  }

  static std::chrono::nanoseconds audio_frame_duration(
      const AVCodecParameters* parameters) noexcept {
    int samples = parameters->frame_size;
    if (samples <= 0 && parameters->codec_id == AV_CODEC_ID_AAC) {
      samples = 1024;
    }
    if (samples <= 0 || parameters->sample_rate <= 0) {
      return std::chrono::nanoseconds{0};
    }
    return std::chrono::nanoseconds{std::int64_t{samples} * 1'000'000'000 /
                                    parameters->sample_rate};
  }

  StreamState* find_state(int stream_index) noexcept {
    for (auto& state : streams_) {
      if (state.index == stream_index) {
        return &state;
      }
    }
    return nullptr;
  }

  void enqueue(AVPacket* native) {
    StreamState* state = find_state(native->stream_index);
    if (state == nullptr) {
      ++stats_.packets_skipped;
      return;
    }
    auto adopted = adopt_native_packet(native);
    if (!adopted) {
      return;  // flush 占位包等空负载：不进入数据面
    }

    EncodedPacket packet = std::move(adopted.value());
    packet.stream_index = static_cast<std::uint8_t>(state->index);
    packet.kind = state->kind;
    packet.is_key_frame = (native->flags & AV_PKT_FLAG_KEY) != 0;
    packet.bitstream_format = state->bitstream_format;

    std::int64_t raw_dts = native->dts != AV_NOPTS_VALUE ? native->dts : native->pts;
    if (raw_dts == AV_NOPTS_VALUE) {
      raw_dts = 0;
    }

    if (!state->unwrapper->started()) {
      state->first_raw_dts = raw_dts;
      const auto first_dts = to_nanoseconds(raw_dts, state->time_base);
      state->dts_to_timeline = first_dts.has_value()
                                   ? first_dts->value - origin_
                                   : std::chrono::nanoseconds{0};
    } else if (state->reanchor_pending) {
      state->reanchor_pending = false;
      const std::int64_t delta = raw_dts - state->first_raw_dts;
      const auto timeline = to_nanoseconds(delta, state->time_base);
      state->unwrapper->rebase(raw_dts, timeline.has_value() ? timeline->value
                                                             : std::chrono::nanoseconds{0});
    }

    const UnwrappedTimestamp unwrapped = state->unwrapper->unwrap(raw_dts);
    packet.dts = unwrapped.value;
    if (unwrapped.discontinuity) {
      ++stats_.discontinuities;
      options_.tracer.logf(core::LogLevel::warn, core::TraceContext{},
                           "stream %d: timestamp discontinuity at raw dts %lld",
                           state->index, static_cast<long long>(raw_dts));
    }

    if (native->pts != AV_NOPTS_VALUE) {
      const auto pts = to_nanoseconds(native->pts, state->time_base);
      // 素材时间 = 容器时间 - 呈现起点；音频流用同一零点，保持音画相对关系。
      packet.pts = pts.has_value() ? pts->value - origin_
                                   : packet.dts + state->dts_to_timeline;
    } else {
      packet.pts = packet.dts + state->dts_to_timeline;
    }
    // 负 pts 合法：B 帧的解码顺序可早于呈现起点，编辑列表也允许素材在时间轴
    // 零点之前保留预滚样本；截断为 0 会改变帧的真实位置。

    // 无 extradata 的流：首个关键帧内提取参数集，并标记偏移供解码器使用。
    if (state->kind == StreamKind::video && state->has_video_codec &&
        state->parameter_sets.empty() && state->bitstream_format == BitstreamFormat::annexb &&
        packet.is_key_frame) {
      const auto scan = state->parameter_sets.scan_annexb(packet.data, state->video_codec);
      if (scan.found) {
        packet.contains_parameter_sets = true;
        packet.parameter_sets_offset = scan.offset;
      }
    }

    const auto index = static_cast<std::size_t>(state->kind);
    queue_bytes_[index] += packet_footprint(packet);
    queues_[index].push_back(std::move(packet));
  }

  EncodedPacket pop(StreamKind kind) {
    const auto index = static_cast<std::size_t>(kind);
    EncodedPacket packet = std::move(queues_[index].front());
    queues_[index].pop_front();
    queue_bytes_[index] -= packet_footprint(packet);
    last_delivered_[index] = packet.pts;
    return packet;
  }

  // 真实容器跳转：清空全部缓冲并递增 epoch，下游必须重置解码器。
  core::Status reposition(std::chrono::nanoseconds timeline_ts) {
    if (format_ == nullptr) {
      return core::ErrorCode::container_seek_failed;
    }
    // timeline_ts 是素材时间轴时刻（0 = 素材呈现起点），容器定位要叠加起点偏移。
    const std::chrono::nanoseconds container_ts = timeline_ts + origin_;
    const std::int64_t target = av_rescale_q(container_ts.count(),
                                             AVRational{1, 1'000'000'000},
                                             AV_TIME_BASE_Q);
    const int result = av_seek_frame(format_, -1, target, AVSEEK_FLAG_BACKWARD);
    if (result < 0) {
      if (result == AVERROR_EXIT) {
        return core::ErrorCode::cancelled;
      }
      log_error("av_seek_frame", result);
      return core::ErrorCode::container_seek_failed;
    }
    clear_queues();
    eof_ = false;
    io_interrupted_.store(false, std::memory_order_relaxed);
    ++stats_.seek_count;
    ++epoch_;
    reset_delivered_positions();
    for (auto& state : streams_) {
      state.reanchor_pending = true;
    }
    return {};
  }

  void reset_delivered_positions() noexcept { last_delivered_.fill(std::nullopt); }

  std::size_t queued_bytes() const noexcept {
    return queue_bytes_[0] + queue_bytes_[1] + queue_bytes_[2] + queue_bytes_[3];
  }

  void clear_queues() noexcept {
    for (auto& queue : queues_) {
      queue.clear();
    }
    queue_bytes_.fill(0);
  }

  void log_error(const char* operation, int error) const {
    options_.tracer.logf(core::LogLevel::error, core::TraceContext{}, "container: %s failed: %s",
                         operation, error_text(error).c_str());
  }

  ReaderOptions options_;
  AVFormatContext* format_ = nullptr;
  ContainerInfo info_;
  std::vector<StreamState> streams_;
  std::array<std::deque<EncodedPacket>, kKindCount> queues_;
  std::array<std::size_t, kKindCount> queue_bytes_{};
  // 每类最近一次交付包的呈现时间；用于判断前向定位能否直接续读。
  std::array<std::optional<std::chrono::nanoseconds>, kKindCount> last_delivered_{};
  std::array<bool, kKindCount> has_kind_{};
  // 由容器名推断的兜底格式；视频流会再按 extradata 实际内容覆盖。
  BitstreamFormat container_format_ = BitstreamFormat::annexb;
  bool eof_ = false;
  ReaderStats stats_;
  std::uint64_t epoch_ = 0;
  // 素材时间轴零点在容器时间轴上的位置（ns）；对外包时间戳统一减去该值。
  std::chrono::nanoseconds origin_{0};
  core::KeyframeIndex video_keyframes_;
  // 打断标志：由 SourceGate 在 barrier 定位前置位，可跨线程读写。
  std::atomic<bool> abort_{false};
  std::atomic<bool> io_interrupted_{false};
};

MediaStreamReader::MediaStreamReader(ReaderOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

MediaStreamReader::~MediaStreamReader() = default;

core::Expected<ContainerInfo> MediaStreamReader::open(const std::string& path) {
  return impl_->open(path);
}

core::Status MediaStreamReader::seek(std::chrono::nanoseconds timeline_ts) {
  return impl_->seek(timeline_ts);
}

core::Expected<SeekOutcome> MediaStreamReader::seek(std::chrono::nanoseconds timeline_ts,
                                                    SeekOptions options) {
  return impl_->seek(timeline_ts, options);
}

core::Task<core::Expected<EncodedPacket>> MediaStreamReader::next_packet(StreamKind kind) {
  co_return impl_->next_packet(kind);
}

core::Status MediaStreamReader::flush() { return impl_->flush(); }

void MediaStreamReader::set_abort(bool abort) noexcept { impl_->set_abort(abort); }

bool MediaStreamReader::aborting() const noexcept { return impl_->aborting(); }

void MediaStreamReader::close() noexcept { impl_->close(); }

const ContainerInfo& MediaStreamReader::info() const noexcept { return impl_->info(); }

const ReaderStats& MediaStreamReader::stats() const noexcept { return impl_->stats(); }

const core::KeyframeIndex& MediaStreamReader::video_keyframes() const noexcept {
  return impl_->video_keyframes();
}

std::uint64_t MediaStreamReader::epoch() const noexcept { return impl_->epoch(); }

bool MediaStreamReader::io_interrupted() const noexcept { return impl_->io_interrupted(); }

}  // namespace mediaflow::ffmpeg
