// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/editor/audio_flow.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/runtime/audio_mix_stage.hpp"
#include "mediaflow/ffmpeg/media_stream_reader.hpp"
#include "mediaflow/ffmpeg/sample_converter.hpp"
#include "mediaflow/ffmpeg/soft_audio_decoder.hpp"

namespace mediaflow::editor {
namespace {

using core::AudioBlock;
using core::AudioClipRequest;
using core::AudioFormat;
using core::AudioRequest;
using core::AudioResult;
using core::ErrorCode;
using core::Expected;
using core::StageError;
using core::Status;
using ffmpeg::StreamKind;

// 倒放分段正向解码窗口：每次正向解码 2 秒（48kHz stereo float32 ≈ 768 KB），
// 兼顾任意长素材倒放与极低恒定内存占用。
constexpr std::chrono::nanoseconds kReverseWindowDuration = std::chrono::seconds(2);
// AAC/MP3 等 MDCT 解码器 flush 后前 1~2 帧处于 overlap-add 预热期，seek 时提前预滚 100ms
// 让解码器在进入有效读取区间前完全稳定，消除 seek/倒放切窗时的咔哒爆音。
constexpr std::chrono::nanoseconds kDecoderPrerollMargin = std::chrono::milliseconds(100);
// 正放滑窗跳跃阈值：目标超前或落后超出该值时执行 seek，避免线性空解码。
constexpr std::chrono::nanoseconds kForwardSeekThreshold = std::chrono::milliseconds(250);
// 正放滑窗尾部保留余量（允许轻微回访/重采样边界对齐）。
constexpr std::chrono::nanoseconds kForwardRetainMargin = std::chrono::milliseconds(50);

// 已转换为目标输出格式（planar float32）的连续源时间 PCM 窗口。
struct DecodedPcmWindow {
  AudioFormat format{};
  std::chrono::nanoseconds origin_ts{0};
  std::int64_t trimmed_frames = 0;
  std::size_t frames = 0;
  std::vector<std::vector<float>> channels;  // [channel][frame]
  bool valid = false;

  void clear() {
    trimmed_frames = 0;
    frames = 0;
    for (auto& ch : channels) {
      ch.clear();
    }
    valid = false;
  }

  std::chrono::nanoseconds start_ts() const noexcept {
    if (!valid || !format.valid()) {
      return origin_ts;
    }
    return origin_ts + core::sample_to_time(trimmed_frames, format.sample_rate);
  }

  std::chrono::nanoseconds end_ts() const noexcept {
    if (!valid || !format.valid()) {
      return origin_ts;
    }
    return origin_ts +
           core::sample_to_time(trimmed_frames + static_cast<std::int64_t>(frames),
                                format.sample_rate);
  }

  void ensure_channels(AudioFormat fmt) {
    if (format != fmt || channels.size() != fmt.channel_count) {
      format = fmt;
      channels.assign(fmt.channel_count, {});
      trimmed_frames = 0;
      frames = 0;
      valid = false;
    }
  }

  // channel_stride 是平面缓冲中相邻声道的样本步长（注意：SampleConverter 输出时按
  // out_capacity 而非 out_frames 分段，必须用真实 stride 读取右声道，否则每帧开头串入垃圾样本！）。
  void append_planar(std::chrono::nanoseconds block_pts, const float* planar_data,
                     std::size_t block_frames, std::size_t channel_stride, AudioFormat fmt) {
    if (block_frames == 0 || !fmt.valid()) {
      return;
    }
    ensure_channels(fmt);
    if (!valid) {
      origin_ts = block_pts;
      trimmed_frames = 0;
      valid = true;
    }
    for (std::uint32_t c = 0; c < fmt.channel_count; ++c) {
      const float* src = planar_data + static_cast<std::size_t>(c) * channel_stride;
      channels[c].insert(channels[c].end(), src, src + block_frames);
    }
    frames += block_frames;
  }

  void trim_before(std::chrono::nanoseconds cutoff) {
    const std::chrono::nanoseconds cur_start = start_ts();
    if (!valid || cutoff <= cur_start || !format.valid()) {
      return;
    }
    const std::int64_t drop_samples = core::time_to_sample(cutoff - cur_start, format.sample_rate);
    if (drop_samples <= 0) {
      return;
    }
    const std::size_t to_drop =
        std::min<std::size_t>(static_cast<std::size_t>(drop_samples), frames);
    if (to_drop == 0) {
      return;
    }
    for (auto& ch : channels) {
      ch.erase(ch.begin(), ch.begin() + static_cast<std::ptrdiff_t>(to_drop));
    }
    frames -= to_drop;
    trimmed_frames += static_cast<std::int64_t>(to_drop);
    if (frames == 0) {
      valid = false;
    }
  }

  // 在源时刻 source_ts 处做线性插值采样（超出范围返回 0.0f）。
  float sample_at(std::uint32_t channel, std::chrono::nanoseconds source_ts) const noexcept {
    if (!valid || frames == 0 || channel >= channels.size() || !format.valid()) {
      return 0.0F;
    }
    const long double rel_ns = static_cast<long double>((source_ts - start_ts()).count());
    const long double pos =
        rel_ns * static_cast<long double>(format.sample_rate) / 1'000'000'000.0L;
    if (pos < 0.0L || pos >= static_cast<long double>(frames)) {
      return 0.0F;
    }
    const auto idx0 = static_cast<std::size_t>(pos);
    const std::size_t idx1 = std::min(idx0 + 1, frames - 1);
    const float frac = static_cast<float>(pos - static_cast<long double>(idx0));
    const auto& ch = channels[channel];
    return ch[idx0] * (1.0F - frac) + ch[idx1] * frac;
  }
};

}  // namespace

// 单条音频轨的端到端阶段：独占独立的音频 MediaStreamReader + SoftAudioDecoder + SampleConverter。
// 支持同轨多素材自动切源、正放流式解码、变速重采样以及 2 秒有界滑窗倒放。
class AudioTrackStage final : public core::AudioStage {
 public:
  AudioTrackStage(std::string_view name, core::Executor& executor, core::TrackId track,
                  const SourceTable& sources)
      : core::AudioStage(name, executor), track_(track), sources_(sources) {}

  void abort_in_flight() noexcept {
    std::lock_guard<std::mutex> lock(reader_mutex_);
    if (reader_ != nullptr) {
      reader_->set_abort(true);
    }
  }

  void set_epoch(std::uint64_t epoch) noexcept {
    epoch_.store(epoch, std::memory_order_release);
  }

  void reset_after_barrier(std::uint64_t epoch) noexcept {
    epoch_.store(epoch, std::memory_order_release);
    std::lock_guard<std::mutex> lock(reader_mutex_);
    if (reader_ != nullptr) {
      reader_->set_abort(false);
    }
    needs_reset_.store(true, std::memory_order_release);
  }

 protected:
  core::Task<AudioResult> on_execute(const AudioRequest& request) override {
    if (request.cancelled() || request.context.epoch < epoch_.load(std::memory_order_acquire)) {
      co_return AudioResult::cancelled();
    }
    if (!request.output_format.valid() || request.range.empty()) {
      co_return AudioResult::failed(StageError::invalid_flow);
    }

    if (needs_reset_.exchange(false, std::memory_order_acq_rel) ||
        !have_last_epoch_ || last_epoch_ != request.context.epoch) {
      reset_local_state();
      last_epoch_ = request.context.epoch;
      have_last_epoch_ = true;
    }

    AudioBlock output = AudioBlock::silence(request.output_format, request.range.frames);
    if (request.clips.empty()) {
      co_return AudioResult::success(std::move(output), request.range);
    }

    for (const AudioClipRequest& clip : request.clips) {
      if (request.cancelled()) {
        co_return AudioResult::cancelled();
      }
      if (clip.muted || clip.gain <= 0.0F || clip.output_frames <= 0) {
        continue;
      }
      if (const Status prepared = ensure_source_open(clip.source, request.output_format);
          !prepared.ok()) {
        co_return AudioResult::failed(StageError::execution_failed);
      }
      // 纯视频无音轨素材（如无声录屏/测试视频）：合法输出等长静音，不报错中断。
      if (source_has_no_audio_) {
        continue;
      }

      const Status rendered =
          clip.reversed ? render_reverse_slice(request, clip, output)
                        : render_forward_slice(request, clip, output);
      if (!rendered.ok()) {
        if (rendered.error() == ErrorCode::cancelled) {
          co_return AudioResult::cancelled();
        }
        co_return AudioResult::failed(StageError::execution_failed);
      }
    }

    co_return AudioResult::success(std::move(output), request.range);
  }

 private:
  void reset_local_state() {
    forward_window_.clear();
    reverse_window_.clear();
    eof_ = false;
    if (decoder_configured_) {
      static_cast<void>(decoder_.flush());
    }
    if (converter_configured_) {
      static_cast<void>(converter_.reset());
    }
  }

  Status ensure_source_open(core::SourceId source, AudioFormat target_format) {
    if (active_source_ == source && target_format_ == target_format &&
        (reader_ != nullptr || source_has_no_audio_)) {
      return {};
    }

    const auto it = sources_.find(source);
    if (it == sources_.end()) {
      return ErrorCode::container_open_failed;
    }

    ffmpeg::ReaderOptions options;
    options.subscribed_kinds = 1U << static_cast<unsigned>(StreamKind::audio);
    auto next_reader = std::make_unique<ffmpeg::MediaStreamReader>(options);
    Expected<ffmpeg::ContainerInfo> opened = next_reader->open(it->second.path);
    if (!opened) {
      return opened.error();
    }

    const ffmpeg::StreamInfo* audio = nullptr;
    for (const ffmpeg::StreamInfo& stream : opened.value().streams) {
      if (stream.kind == StreamKind::audio) {
        audio = &stream;
        break;
      }
    }
    if (audio == nullptr || audio->audio.sample_rate == 0 || audio->audio.channel_count == 0) {
      // 视频文件本身不包含音频流：释放读取器并标记无音轨，后续输出静音。
      {
        std::lock_guard<std::mutex> lock(reader_mutex_);
        reader_.reset();
      }
      active_source_ = source;
      target_format_ = target_format;
      source_has_no_audio_ = true;
      forward_window_.clear();
      reverse_window_.clear();
      eof_ = false;
      return {};
    }
    source_has_no_audio_ = false;

    ffmpeg::SoftAudioDecoderConfig dec_cfg;
    dec_cfg.codec = audio->audio.codec_name;
    dec_cfg.parameter_sets = audio->audio.parameter_sets;
    if (const Status dec_ok = decoder_.configure(dec_cfg); !dec_ok.ok()) {
      return dec_ok;
    }
    decoder_configured_ = true;

    if (const Status conv_ok = converter_.configure(
            ffmpeg::SampleFormat::f32_planar, audio->audio.sample_rate, audio->audio.channel_count,
            ffmpeg::SampleFormat::f32_planar, target_format.sample_rate,
            target_format.channel_count);
        !conv_ok.ok()) {
      return conv_ok;
    }
    converter_configured_ = true;

    {
      std::lock_guard<std::mutex> lock(reader_mutex_);
      reader_ = std::move(next_reader);
    }
    active_source_ = source;
    source_sample_rate_ = audio->audio.sample_rate;
    source_channels_ = audio->audio.channel_count;
    target_format_ = target_format;
    forward_window_.clear();
    reverse_window_.clear();
    eof_ = false;
    return {};
  }

  // 从独立音频 Reader 解码一批样本并经 SampleConverter 转为目标格式追加进 window。
  // 返回 true 表示成功解码到新样本或到达 EOF；返回 false 时 error 为具体错误码。
  Status decode_until(const AudioRequest& request, DecodedPcmWindow& window,
                      std::chrono::nanoseconds target_end) {
    while (!eof_ && (!window.valid || window.end_ts() < target_end)) {
      if (request.cancelled() || request.context.epoch < epoch_.load(std::memory_order_acquire)) {
        return ErrorCode::cancelled;
      }

      Expected<ffmpeg::EncodedPacket> pkt =
          core::sync_wait(reader_->next_packet(StreamKind::audio));
      if (!pkt) {
        if (pkt.error() == ErrorCode::container_eof) {
          eof_ = true;
          break;
        }
        return pkt.error();
      }

      if (const Status sub = decoder_.submit_packet(pkt.value()); !sub.ok()) {
        return sub;
      }

      for (;;) {
        Expected<ffmpeg::PcmBlock> decoded = core::sync_wait(decoder_.retrieve(request.context));
        if (!decoded) {
          if (decoded.error() == ErrorCode::not_ready ||
              decoded.error() == ErrorCode::container_eof) {
            break;
          }
          return decoded.error();
        }

        const ffmpeg::PcmBlock& block = decoded.value();
        if (block.frame_count == 0 || !block.samples.valid()) {
          continue;
        }

        // 若码流首帧揭示的真实采样率/声道数与容器头略有不同，动态重配转换器。
        if (block.sample_rate != source_sample_rate_ || block.channel_count != source_channels_) {
          if (const Status reconf = converter_.configure(
                  ffmpeg::SampleFormat::f32_planar, block.sample_rate, block.channel_count,
                  ffmpeg::SampleFormat::f32_planar, target_format_.sample_rate,
                  target_format_.channel_count);
              !reconf.ok()) {
            return reconf;
          }
          source_sample_rate_ = block.sample_rate;
          source_channels_ = block.channel_count;
        }

        const auto* in_ptr = static_cast<const float*>(block.samples.payload());
        if (block.sample_rate == target_format_.sample_rate &&
            block.channel_count == target_format_.channel_count) {
          // 采样率与声道数一致时直接零重采样拷贝 planar float32（无 swr 延迟与步长转换）。
          window.append_planar(block.pts, in_ptr, block.frame_count, block.frame_count,
                               target_format_);
          continue;
        }

        const std::size_t max_out = converter_.max_output_frames(block.frame_count);
        convert_scratch_.resize(max_out * static_cast<std::size_t>(target_format_.channel_count));
        const std::span<const float> in_span(
            in_ptr, block.frame_count * static_cast<std::size_t>(block.channel_count));
        Expected<std::size_t> out_frames =
            converter_.convert(in_span, block.frame_count, convert_scratch_, max_out);
        if (!out_frames) {
          return out_frames.error();
        }
        if (out_frames.value() > 0) {
          // SampleConverter 平面输出按 out_capacity(max_out) 作为声道步长。
          window.append_planar(block.pts, convert_scratch_.data(), out_frames.value(), max_out,
                               target_format_);
        }
      }
    }
    return {};
  }

  Status render_forward_slice(const AudioRequest& request, const AudioClipRequest& clip,
                              AudioBlock& output) {
    const std::chrono::nanoseconds need_start = std::max(std::chrono::nanoseconds::zero(),
                                                         clip.source_start);
    const std::chrono::nanoseconds need_end = std::max(need_start, clip.source_end);

    const bool mode_switched = last_reader_reversed_.has_value() && *last_reader_reversed_;
    const bool need_seek =
        mode_switched || !forward_window_.valid || need_start < forward_window_.start_ts() ||
        need_start > forward_window_.end_ts() + kForwardSeekThreshold;
    if (need_seek) {
      forward_window_.clear();
      eof_ = false;
      static_cast<void>(decoder_.flush());
      static_cast<void>(converter_.reset());
      reader_->set_abort(false);
      const std::chrono::nanoseconds seek_pos =
          need_start > kDecoderPrerollMargin ? (need_start - kDecoderPrerollMargin)
                                             : std::chrono::nanoseconds::zero();
      if (const Status sought = reader_->seek(seek_pos); !sought.ok()) {
        return sought;
      }
      last_reader_reversed_ = false;
    }

    if (const Status dec = decode_until(request, forward_window_, need_end); !dec.ok()) {
      return dec;
    }

    sample_slice_into(forward_window_, clip, output);
    if (need_end > kForwardRetainMargin) {
      forward_window_.trim_before(need_end - kForwardRetainMargin);
    }
    return {};
  }

  // 分段反向窗口倒放：把 [win_start, win_end) 正向解码入 2 秒有界缓存，再反向采样。
  Status render_reverse_slice(const AudioRequest& request, const AudioClipRequest& clip,
                              AudioBlock& output) {
    const std::chrono::nanoseconds need_lo =
        std::max(std::chrono::nanoseconds::zero(), std::min(clip.source_start, clip.source_end));
    const std::chrono::nanoseconds need_hi =
        std::max(need_lo, std::max(clip.source_start, clip.source_end));

    const bool at_file_start = reverse_window_.start_ts() <= std::chrono::milliseconds(5);
    const bool start_covered =
        at_file_start ? (reverse_window_.start_ts() <= need_lo)
                      : (reverse_window_.start_ts() + kDecoderPrerollMargin <= need_lo);
    const bool covered =
        reverse_window_.valid && start_covered && reverse_window_.end_ts() >= need_hi;
    if (!covered) {
      const std::chrono::nanoseconds clip_hi =
          std::max(clip.clip_source_in, clip.clip_source_out);
      const std::chrono::nanoseconds win_end =
          std::min(clip_hi, need_hi + std::chrono::milliseconds(50));
      const std::chrono::nanoseconds raw_start =
          win_end > kReverseWindowDuration ? (win_end - kReverseWindowDuration)
                                           : std::chrono::nanoseconds::zero();
      const std::chrono::nanoseconds target_lo = std::min(need_lo, raw_start);
      // 倒放窗向前多预滚 100ms 给 AAC 解码器完成 MDCT 预热，避免切窗时出现衰减咔哒声。
      const std::chrono::nanoseconds seek_start =
          target_lo > kDecoderPrerollMargin ? (target_lo - kDecoderPrerollMargin)
                                            : std::chrono::nanoseconds::zero();

      reverse_window_.clear();
      eof_ = false;
      static_cast<void>(decoder_.flush());
      static_cast<void>(converter_.reset());
      reader_->set_abort(false);
      if (const Status sought = reader_->seek(seek_start); !sought.ok()) {
        return sought;
      }
      last_reader_reversed_ = true;
      if (const Status dec = decode_until(request, reverse_window_, win_end); !dec.ok()) {
        return dec;
      }
    }

    sample_slice_into(reverse_window_, clip, output);
    return {};
  }

  static void sample_slice_into(const DecodedPcmWindow& window, const AudioClipRequest& clip,
                                AudioBlock& output) {
    const std::uint32_t channels = output.format.channel_count;
    const std::int64_t frames = clip.output_frames;
    const std::int64_t offset = clip.output_offset;
    const long double start_ns = static_cast<long double>(clip.source_start.count());
    const long double span_ns =
        static_cast<long double>((clip.source_end - clip.source_start).count());
    const long double step_ns =
        frames > 0 ? (span_ns / static_cast<long double>(frames)) : 0.0L;
    const long double out_sample_ns =
        output.format.sample_rate > 0
            ? (1'000'000'000.0L / static_cast<long double>(output.format.sample_rate))
            : 0.0L;
    const bool has_fade =
        clip.fade_in.count() > 0 || clip.fade_out.count() > 0;

    for (std::int64_t i = 0; i < frames; ++i) {
      float env = clip.gain;
      if (has_fade) {
        const std::int64_t t_ns =
            clip.slice_timeline_start.count() +
            static_cast<std::int64_t>(out_sample_ns * static_cast<long double>(i));
        if (clip.fade_in.count() > 0) {
          const std::int64_t from_start = t_ns - clip.clip_timeline_start.count();
          if (from_start < clip.fade_in.count()) {
            const float factor = std::clamp(
                static_cast<float>(from_start) / static_cast<float>(clip.fade_in.count()),
                0.0F, 1.0F);
            env *= factor;
          }
        }
        if (clip.fade_out.count() > 0) {
          const std::int64_t to_end = clip.clip_timeline_end.count() - t_ns;
          if (to_end < clip.fade_out.count()) {
            const float factor = std::clamp(
                static_cast<float>(to_end) / static_cast<float>(clip.fade_out.count()),
                0.0F, 1.0F);
            env *= factor;
          }
        }
      }
      const std::chrono::nanoseconds src_ts{
          static_cast<std::int64_t>(start_ns + step_ns * static_cast<long double>(i))};
      for (std::uint32_t c = 0; c < channels; ++c) {
        output.channel_data(c)[offset + i] += window.sample_at(c, src_ts) * env;
      }
    }
  }

  [[maybe_unused]] core::TrackId track_ = 0;
  const SourceTable& sources_;

  std::mutex reader_mutex_;
  std::unique_ptr<ffmpeg::MediaStreamReader> reader_;
  core::SourceId active_source_ = 0;
  bool source_has_no_audio_ = false;
  std::uint32_t source_sample_rate_ = 0;
  std::uint32_t source_channels_ = 0;
  AudioFormat target_format_{};

  ffmpeg::FFmpegSoftAudioDecoder decoder_;
  ffmpeg::SampleConverter converter_;
  bool decoder_configured_ = false;
  bool converter_configured_ = false;
  std::vector<float> convert_scratch_;

  DecodedPcmWindow forward_window_;
  DecodedPcmWindow reverse_window_;
  std::optional<bool> last_reader_reversed_;
  bool eof_ = false;

  std::atomic<std::uint64_t> epoch_{0};
  std::atomic<bool> needs_reset_{false};
  std::uint64_t last_epoch_ = 0;
  bool have_last_epoch_ = false;
};

AudioFlow::AudioFlow(EditorRuntime& runtime, AudioFlowConfig config)
    : runtime_(runtime),
      config_(config),
      ring_(std::make_unique<core::SpscAudioRingBuffer>(config.ring_capacity_frames,
                                                        config.output_format.channel_count)),
      compiler_(std::make_unique<core::AudioFlowCompiler>(
          [this](core::AudioFlowBuilder& builder, core::TrackId track) -> core::AudioStage* {
            return create_chain(builder, track);
          },
          [this](core::AudioFlowBuilder& builder,
                 const std::vector<core::TrackId>& tracks) -> core::AudioStage* {
            return create_mixer(builder, tracks);
          },
          [this](core::AudioFlowBuilder& builder, core::AudioStage& mixer) -> core::AudioStage* {
            return create_sink(builder, mixer);
          })) {}

AudioFlow::AudioFlow(EditorRuntime& runtime, core::IAudioCommitter& committer,
                     AudioFlowConfig config)
    : runtime_(runtime),
      config_(config),
      offline_committer_(&committer),
      compiler_(std::make_unique<core::AudioFlowCompiler>(
          [this](core::AudioFlowBuilder& builder, core::TrackId track) -> core::AudioStage* {
            return create_chain(builder, track);
          },
          [this](core::AudioFlowBuilder& builder,
                 const std::vector<core::TrackId>& tracks) -> core::AudioStage* {
            return create_mixer(builder, tracks);
          },
          [this](core::AudioFlowBuilder& builder, core::AudioStage& mixer) -> core::AudioStage* {
            return create_sink(builder, mixer);
          })) {}

AudioFlow::~AudioFlow() { shutdown(); }

core::Status AudioFlow::attach_realtime_sink() {
  if (!compiler_) {
    return core::ErrorCode::not_ready;
  }
  offline_committer_ = nullptr;
  offline_sink_ = nullptr;
  realtime_sink_ = nullptr;
  if (!ring_) {
    ring_ = std::make_unique<core::SpscAudioRingBuffer>(config_.ring_capacity_frames,
                                                        config_.output_format.channel_count);
  }
  const core::FlowError err = compiler_->replace_sink(
      [this](core::AudioFlowBuilder& builder, core::AudioStage& mixer) -> core::AudioStage* {
        return create_sink(builder, mixer);
      });
  if (err != core::FlowError::none) {
    return core::ErrorCode::invalid_argument;
  }
  realtime_sink_ = static_cast<core::RealtimeAudioSinkStage*>(compiler_->sink());
  compiler_->flow().set_metrics(runtime_.metrics);
  return {};
}

core::Status AudioFlow::attach_offline_sink(core::IAudioCommitter& committer) {
  if (!compiler_) {
    return core::ErrorCode::not_ready;
  }
  offline_committer_ = &committer;
  realtime_sink_ = nullptr;
  offline_sink_ = nullptr;
  ring_.reset();
  const core::FlowError err = compiler_->replace_sink(
      [this](core::AudioFlowBuilder& builder, core::AudioStage& mixer) -> core::AudioStage* {
        return create_sink(builder, mixer);
      });
  if (err != core::FlowError::none) {
    return core::ErrorCode::invalid_argument;
  }
  offline_sink_ = static_cast<core::OfflineAudioSinkStage*>(compiler_->sink());
  compiler_->flow().set_metrics(runtime_.metrics);
  return {};
}

void AudioFlow::detach_sink() noexcept {
  offline_committer_ = nullptr;
  realtime_sink_ = nullptr;
  offline_sink_ = nullptr;
  ring_.reset();
  if (compiler_) {
    static_cast<void>(compiler_->replace_sink({}));
  }
}

void AudioFlow::abort_in_flight() noexcept {
  for (auto& [track, stage] : tracks_) {
    if (stage != nullptr) {
      stage->abort_in_flight();
    }
  }
}

void AudioFlow::shutdown() noexcept {
  for (auto& [track, stage] : tracks_) {
    if (stage != nullptr) {
      stage->abort_in_flight();
    }
  }
  tracks_.clear();
  realtime_sink_ = nullptr;
  offline_sink_ = nullptr;
  compiler_.reset();
}

core::AudioFlowUpdateResult AudioFlow::compile(const PlayerContent& content) {
  content_snapshot_ = content;
  const core::Timeline audio_timeline = content.audio_timeline();

  // 先清理已经被移除的音频轨指针记录，防止悬空。
  std::vector<core::TrackId> keep;
  for (const core::Clip& clip : audio_timeline.clips()) {
    keep.push_back(clip.track);
  }
  for (auto it = tracks_.begin(); it != tracks_.end();) {
    if (std::find(keep.begin(), keep.end(), it->first) == keep.end()) {
      it = tracks_.erase(it);
    } else {
      ++it;
    }
  }

  core::AudioFlowUpdateResult result = compiler_->compile(audio_timeline);
  if (offline_committer_ != nullptr) {
    offline_sink_ = static_cast<core::OfflineAudioSinkStage*>(compiler_->sink());
    realtime_sink_ = nullptr;
  } else if (ring_ != nullptr) {
    realtime_sink_ = static_cast<core::RealtimeAudioSinkStage*>(compiler_->sink());
    offline_sink_ = nullptr;
  } else {
    realtime_sink_ = nullptr;
    offline_sink_ = nullptr;
  }
  compiler_->flow().set_metrics(runtime_.metrics);
  return result;
}

void AudioFlow::quiesce(std::uint64_t epoch, std::chrono::nanoseconds /*target*/) {
  if (ring_ != nullptr) {
    ring_->set_epoch(epoch);
  }
  for (auto& [track, stage] : tracks_) {
    if (stage != nullptr) {
      stage->set_epoch(epoch);
      stage->abort_in_flight();
    }
  }
}

core::Status AudioFlow::position_sources(std::uint64_t epoch, std::chrono::nanoseconds /*target*/) {
  // 音频轨独占 Reader，下一次 on_execute 会根据切片源区间精确 seek，这里只需解除打断标志。
  for (auto& [track, stage] : tracks_) {
    if (stage != nullptr) {
      stage->reset_after_barrier(epoch);
    }
  }
  return {};
}

core::Status AudioFlow::reset_local(std::uint64_t epoch, std::chrono::nanoseconds /*target*/) {
  if (ring_ != nullptr) {
    ring_->reset(epoch);
  }
  for (auto& [track, stage] : tracks_) {
    if (stage != nullptr) {
      stage->reset_after_barrier(epoch);
    }
  }
  return {};
}

void AudioFlow::resume(std::uint64_t /*epoch*/) {}

core::AudioRequest AudioFlow::make_request(core::SampleRange range, std::uint64_t epoch,
                                           core::CancelView cancel, double transport_speed,
                                           float master_gain, bool master_muted) const {
  core::AudioRequest request;
  request.context.epoch = epoch;
  request.context.speed = transport_speed;
  request.context.output_kind =
      offline_committer_ != nullptr ? core::OutputKind::export_ : core::OutputKind::playback;
  request.context.cancel = cancel;
  request.range = range;
  request.output_format = config_.output_format;
  request.clip_plan = true;
  request.master_gain = master_gain;
  request.master_muted = master_muted;

  const core::Timeline audio_timeline = content_snapshot_.audio_timeline();
  request.clips = core::resolve_audio_clip_requests(audio_timeline, range, config_.output_format,
                                                    transport_speed);
  for (const core::AudioClipRequest& clip : request.clips) {
    if (std::find(request.active_tracks.begin(), request.active_tracks.end(), clip.track) ==
        request.active_tracks.end()) {
      request.active_tracks.push_back(clip.track);
    }
  }
  return request;
}

core::AudioStage* AudioFlow::create_chain(core::AudioFlowBuilder& builder, core::TrackId track) {
  const std::string name = "audio.track." + std::to_string(track);
  auto& stage = builder.add_stage<AudioTrackStage>(name, runtime_.audio_track_executor(track),
                                                   track, content_snapshot_.sources);
  tracks_[track] = &stage;
  return &stage;
}

core::AudioStage* AudioFlow::create_mixer(core::AudioFlowBuilder& builder,
                                          const std::vector<core::TrackId>& tracks) {
  return &builder.add_stage<core::AudioMixStage>("audio.mixer", runtime_.audio_mix, tracks);
}

core::AudioStage* AudioFlow::create_sink(core::AudioFlowBuilder& builder, core::AudioStage& mixer) {
  (void)mixer;
  if (offline_committer_ != nullptr) {
    return &builder.add_stage<core::OfflineAudioSinkStage>("audio.offline_sink", runtime_.audio,
                                                           *offline_committer_);
  }
  return &builder.add_stage<core::RealtimeAudioSinkStage>("audio.realtime_sink", runtime_.audio,
                                                          *ring_);
}

}  // namespace mediaflow::editor
