// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 片段解码会话：按 ClipId 独立持有 Reader + ClipDemuxer + ClipDecoder。
//
// 每个会话独占一条 IO 执行器与一条解码执行器，彻底隔离同源交叠片段的 seek 抖动；
// 复用 ClipDecoder 的 B 帧重排、倒放、长 GOP 预算与 Scrub 优化能力。

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/executor/executor.hpp"
#include "mediaflow/core/executor/serial_executor.hpp"
#include "mediaflow/core/runtime/render_plan.hpp"
#include "mediaflow/core/runtime/video_token.hpp"
#include "mediaflow/editor/ops/ops.hpp"
#include "mediaflow/ffmpeg/display_orientation.hpp"
#include "mediaflow/ffmpeg/media_stream_reader.hpp"
#include "mediaflow/ffmpeg/soft_video_decoder.hpp"
#include "mediaflow/hal/renderer.hpp"
#include "mediaflow/hal/video_decoder.hpp"
#include "mediaflow/pipeline/clip_decoder.hpp"
#include "mediaflow/pipeline/clip_demuxer.hpp"
#include "mediaflow/pipeline/packet_source.hpp"
#include "mediaflow/pipeline/scrub_planner.hpp"
#include "mediaflow/pipeline/video_frame.hpp"

namespace mediaflow::editor {

hal::ColorInfo resolve_source_color(const hal::ColorInfo& container, const hal::ColorInfo& decoded,
                                    std::uint32_t width, std::uint32_t height) noexcept;

std::optional<pipeline::PixelLayout> pixel_layout_from_decoded(
    hal::DecodedPixelFormat fmt) noexcept;

std::unique_ptr<hal::IVideoDecoder> create_video_decoder(const core::BackendRegistry& backends,
                                                         const std::string& name,
                                                         bool single_thread);

// 让出目标执行器，用于等待已提交的在途 IO 任务收敛。
core::Task<void> yield_executor(core::Executor& exec);

// 单会话独占包源（直接操作本会话私有的 MediaStreamReader）。
class SessionPacketSource final : public pipeline::IEncodedPacketSource {
 public:
  explicit SessionPacketSource(ffmpeg::MediaStreamReader& reader) : reader_(reader) {}

  core::Expected<pipeline::SourcePacket> next(const pipeline::SourceReadContext& context,
                                              hal::StreamKind kind) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (context.epoch < epoch_) {
      return core::ErrorCode::cancelled;
    }
    core::Expected<ffmpeg::EncodedPacket> pkt = core::sync_wait(reader_.next_packet(kind));
    if (!pkt) {
      return pkt.error();
    }
    return pipeline::SourcePacket{std::move(pkt).value(), false};
  }

  core::Status seek(const pipeline::SourceReadContext& context,
                    std::chrono::nanoseconds timeline_ts) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (context.epoch < epoch_) {
      return core::ErrorCode::cancelled;
    }
    reader_.set_abort(false);
    return reader_.seek(timeline_ts);
  }

  core::Status flush(const pipeline::SourceReadContext& context) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (context.epoch < epoch_) {
      return core::ErrorCode::cancelled;
    }
    reader_.set_abort(false);
    return reader_.flush();
  }

  void abort_in_flight() noexcept { reader_.set_abort(true); }
  void clear_abort() noexcept { reader_.set_abort(false); }

  void adopt_epoch(std::uint64_t epoch) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    reader_.set_abort(false);
    epoch_ = epoch;
  }

  core::Status reposition(std::uint64_t epoch, std::chrono::nanoseconds target) {
    std::lock_guard<std::mutex> lock(mutex_);
    reader_.set_abort(false);
    if (const core::Status sought = reader_.seek(target); !sought.ok()) {
      return sought;
    }
    epoch_ = epoch;
    return {};
  }

 private:
  ffmpeg::MediaStreamReader& reader_;
  std::mutex mutex_;
  std::uint64_t epoch_ = 0;
};

// 同源探测元数据：同一路径文件的解码像素格式 / 分辨率 / VUI 色彩 / 首选后端只探测一次，
// 同源后续片段或冷却重开时免去重复创建单线程探测解码器与首帧解码开销。
struct SourceProbeMeta {
  std::string decoder_backend;
  std::uint32_t decoded_width = 0;
  std::uint32_t decoded_height = 0;
  pipeline::PixelLayout layout = pipeline::PixelLayout::yuv420p;
  hal::TextureKind texture_kind = hal::TextureKind::cpu_buffer;
  hal::ColorInfo source_color{};
};

struct SourceProbeCache {
  std::mutex mutex;
  std::unordered_map<std::string, SourceProbeMeta> entries;

  std::optional<SourceProbeMeta> find(const std::string& path) {
    std::lock_guard<std::mutex> lock(mutex);
    const auto it = entries.find(path);
    if (it == entries.end()) {
      return std::nullopt;
    }
    return it->second;
  }

  void store(const std::string& path, SourceProbeMeta meta) {
    std::lock_guard<std::mutex> lock(mutex);
    entries.insert_or_assign(path, std::move(meta));
  }

  void clear() {
    std::lock_guard<std::mutex> lock(mutex);
    entries.clear();
  }
};

// 真实片段解码会话：按 ClipId 独立持有 Reader + ClipDemuxer + ClipDecoder。
class RealClipDecodeSession final : public pipeline::IClipDecodeSession {
 public:
  RealClipDecodeSession(std::string path, const core::BackendRegistry& backends,
                        core::SerialExecutor& io_exec, core::SerialExecutor& decode_exec,
                        std::uint32_t fps_numerator, bool prefer_platform_buffer,
                        SourceProbeCache* probe_cache)
      : path_(std::move(path)),
        backends_(backends),
        io_exec_(io_exec),
        decode_exec_(decode_exec),
        fps_numerator_(fps_numerator),
        prefer_platform_buffer_(prefer_platform_buffer),
        probe_cache_(probe_cache) {}

  ~RealClipDecodeSession() override { close(); }

  core::Status open_container() override {
    if (reader_ != nullptr) {
      return {};
    }
    ffmpeg::ReaderOptions opts;
    opts.subscribed_kinds = 1U << static_cast<unsigned>(hal::StreamKind::video);
    auto reader = std::make_unique<ffmpeg::MediaStreamReader>(opts);
    core::Expected<ffmpeg::ContainerInfo> opened = reader->open(path_);
    if (!opened) {
      return opened.error();
    }
    const ffmpeg::StreamInfo* video = nullptr;
    for (const ffmpeg::StreamInfo& s : opened.value().streams) {
      if (s.kind == hal::StreamKind::video) {
        video = &s;
        break;
      }
    }
    if (video == nullptr) {
      return core::ErrorCode::container_open_failed;
    }
    width_ = video->video.width;
    height_ = video->video.height;
    rotation_cw_ = video->video.rotation_cw;
    flip_horizontal_ = video->video.flip_horizontal;
    sar_num_ = video->video.sar_num;
    sar_den_ = video->video.sar_den;
    codec_name_ = video->video.codec_name;
    source_color_ = video->video.color;
    parameter_sets_.clear();
    parameter_sets_.reserve(video->video.parameter_sets.size());
    for (const std::span<const std::uint8_t> set : video->video.parameter_sets) {
      parameter_sets_.emplace_back(set.begin(), set.end());
    }

    // 优先命中同源路径探测缓存：跳过单线程探测解码器创建与首帧试解（1080p 可省 50~100ms）。
    bool probed = false;
    if (probe_cache_ != nullptr) {
      if (const std::optional<SourceProbeMeta> cached = probe_cache_->find(path_);
          cached.has_value()) {
        decoder_backend_ = cached->decoder_backend;
        decoded_width_ = cached->decoded_width;
        decoded_height_ = cached->decoded_height;
        layout_ = cached->layout;
        texture_kind_ = cached->texture_kind;
        source_color_ = cached->source_color;
        probed = true;
      }
    }

    // 探测首帧像素格式与 VUI 色彩（单线程轻量探测，完即销毁临时探测解码器）。
    if (!probed) {
      std::vector<std::string> candidates;
      for (const core::BackendInfo& info : backends_.available(core::BackendKind::decoder)) {
        candidates.push_back(info.name);
      }
      candidates.emplace_back();

      core::Status last_err = core::ErrorCode::decode_failed;
      for (const std::string& candidate : candidates) {
        auto dec = create_video_decoder(backends_, candidate, /*single_thread=*/true);
        if (!dec) continue;
        if (const core::Status st = dec->configure(build_decoder_config()); !st.ok()) {
          last_err = st;
          continue;
        }
        if (const core::Status rw = reader->seek(std::chrono::nanoseconds::zero()); !rw.ok()) {
          return rw;
        }
        core::VideoToken probe_token;
        std::optional<hal::DecodedFrame> first;
        for (std::size_t i = 0; i < 1024 && !first.has_value(); ++i) {
          auto pkt = core::sync_wait(reader->next_packet(hal::StreamKind::video));
          if (!pkt) {
            if (pkt.error() == core::ErrorCode::container_eof) {
              static_cast<void>(dec->signal_end_of_stream());
              auto drained = core::sync_wait(dec->retrieve(probe_token));
              if (drained && drained.value().frame.valid()) {
                first = std::move(drained.value());
              }
            }
            break;
          }
          if (!dec->submit_packet(pkt.value()).ok()) break;
          auto frame = core::sync_wait(dec->retrieve(probe_token));
          if (frame && frame.value().frame.valid()) {
            first = std::move(frame.value());
          } else if (!frame && frame.error() != core::ErrorCode::not_ready) {
            break;
          }
        }
        if (first.has_value() && first->width > 0 && first->height > 0) {
          const auto mapped = pixel_layout_from_decoded(first->pixel_format);
          if (!mapped.has_value()) {
            last_err = core::ErrorCode::unsupported_format;
            continue;
          }
          decoder_backend_ = candidate;
          decoded_width_ = first->width;
          decoded_height_ = first->height;
          layout_ = *mapped;
          texture_kind_ = first->texture_kind;
          source_color_ = resolve_source_color(video->video.color, first->color, first->width,
                                               first->height);
          if (probe_cache_ != nullptr) {
            probe_cache_->store(path_, SourceProbeMeta{decoder_backend_, decoded_width_,
                                                       decoded_height_, layout_, texture_kind_,
                                                       source_color_});
          }
          probed = true;
          break;
        }
      }
      if (!probed) {
        return last_err;
      }
      if (const core::Status rw = reader->seek(std::chrono::nanoseconds::zero()); !rw.ok()) {
        return rw;
      }
    }
    reader_ = std::move(reader);
    packets_ = std::make_unique<SessionPacketSource>(*reader_);
    return {};
  }

  core::Status configure_decoder() override {
    std::lock_guard<std::mutex> lock(configure_mutex_);
    if (clip_decoder_ != nullptr) {
      return {};
    }
    if (reader_ == nullptr || packets_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    if (demux_ == nullptr) {
      pipeline::ClipDemuxer::Config cfg;
      cfg.consumer = 1;
      demux_ = std::make_unique<pipeline::ClipDemuxer>(*packets_, io_exec_, decode_exec_, cfg);
    }
    auto decoder = create_video_decoder(backends_, decoder_backend_, /*single_thread=*/false);
    if (!decoder) {
      decoder = std::make_unique<ffmpeg::FFmpegSoftVideoDecoder>();
    }
    pipeline::ClipDecoderConfig decode_cfg;
    decode_cfg.decoder = build_decoder_config();
    clip_decoder_ = std::make_unique<pipeline::ClipDecoder>(
        "fg.clip_decode", decode_exec_, std::move(decoder), *demux_, std::move(decode_cfg));
    return {};
  }

  void on_handoff_to_clip(core::ClipId /*new_clip_id*/) noexcept override {
    // ClipDecoder::decode 检测到 request.clip_id 变化时会自动 flush + seek 新区间。
  }

  void close() noexcept override {
    if (packets_ != nullptr) {
      packets_->abort_in_flight();
    }
    if (demux_ != nullptr) {
      demux_->abort(/*preserve_cache=*/false);
      if (demux_->in_flight() > 0) {
        core::sync_wait(yield_executor(io_exec_));
      }
    }
    clip_decoder_.reset();
    demux_.reset();
    packets_.reset();
    reader_.reset();
  }

  core::Task<core::VideoResult> decode(const core::ClipDecodeOp& op,
                                       const core::VideoToken& parent_token,
                                       const core::Metrics* metrics) {
    if (clip_decoder_ == nullptr) {
      co_return core::VideoResult::failed(core::ExecError::execution_failed);
    }
    clip_decoder_->set_metrics(metrics);
    core::ClipRequest req;
    req.track = op.track_id;
    req.clip_id = op.clip_id;
    req.source = op.source_id;
    req.layer = op.layer;
    req.source_ts = op.source_ts;
    req.source_in = op.source_in;
    req.source_out = op.source_out;
    req.speed = op.speed;
    req.reversed = op.reversed;
    co_return co_await clip_decoder_->decode(parent_token, req);
  }

  void fill_meta(DynamicDecodedPacket& dst) const noexcept {
    const ffmpeg::DisplayGeometry geo = ffmpeg::compute_display_geometry(
        decoded_width_, decoded_height_, sar_num_, sar_den_,
        ffmpeg::DisplayOrientation{rotation_cw_, flip_horizontal_});
    dst.kind = texture_kind_;
    dst.layout = layout_;
    dst.width = decoded_width_;
    dst.height = decoded_height_;
    dst.color = source_color_;
    dst.rotation_cw = geo.orientation.rotation_cw;
    dst.flip_horizontal = geo.orientation.flip_horizontal;
    dst.sar_scale_x = geo.sar_scale_x;
    dst.sar_scale_y = geo.sar_scale_y;
  }

  void abort_in_flight(bool permanent) noexcept {
    if (packets_ != nullptr) {
      packets_->abort_in_flight();
    }
    if (demux_ != nullptr) {
      demux_->abort(/*preserve_cache=*/!permanent);
    }
  }

  void quiesce() noexcept {
    continued_epoch_ = 0;
    if (demux_ != nullptr) {
      demux_->abort(/*preserve_cache=*/true);
    }
  }

  void resume() noexcept {
    if (packets_ != nullptr) {
      packets_->clear_abort();
    }
    if (demux_ != nullptr) {
      demux_->clear_abort();
    }
  }

  bool can_continue_sequentially(const core::ClipRequest& request,
                                 const core::ScrubHint& scrub_hint) noexcept {
    if (request.reversed || clip_decoder_ == nullptr || reader_ == nullptr || demux_ == nullptr) {
      scrub_planner_.reset();
      return false;
    }
    if (reader_->io_interrupted() || !demux_->can_continue()) {
      scrub_planner_.reset();
      return false;
    }
    const pipeline::DecodeCursorSnapshot cur = clip_decoder_->cursor_snapshot();
    if (!cur.active || !cur.can_continue_forward || !cur.has_clip || cur.reversed ||
        cur.exhausted || cur.has_evicted || cur.clip_id != request.clip_id ||
        cur.source != request.source || !cur.last_decoded_pts.has_value()) {
      scrub_planner_.reset();
      return false;
    }
    const bool keyframe_jump =
        scrub_hint.active && scrub_hint.accuracy == core::SeekAccuracy::keyframe;
    const std::chrono::nanoseconds lower_bound =
        cur.earliest_cached_pts.has_value() ? *cur.earliest_cached_pts : *cur.last_decoded_pts;
    if (request.source_ts < lower_bound) {
      scrub_planner_.reset();
      return false;
    }
    if (!keyframe_jump && request.source_ts <= *cur.last_decoded_pts) {
      return true;
    }
    scrub_planner_.mark_decoded(*cur.last_decoded_pts);
    core::VideoToken plan_token;
    plan_token.scrub = scrub_hint;
    if (!plan_token.scrub.active) {
      plan_token.scrub.direction = (request.source_ts >= *cur.last_decoded_pts) ? 1 : -1;
    }
    const core::KeyframeIndex& kf = reader_->video_keyframes();
    const pipeline::ScrubPlan plan = scrub_planner_.plan(plan_token, request.source_ts, kf);
    return plan.mode == pipeline::ScrubSeekMode::sequential && !plan.flush;
  }

  core::Status position_for_epoch(std::uint64_t epoch, const core::ClipRequest& request,
                                  const core::ScrubHint& hint, bool force_reposition) {
    if (packets_ == nullptr || demux_ == nullptr) {
      return {};
    }
    demux_->abort(/*preserve_cache=*/true);
    if (demux_->in_flight() > 0) {
      core::sync_wait(yield_executor(io_exec_));
    }
    if (!force_reposition && can_continue_sequentially(request, hint)) {
      continued_epoch_ = epoch;
      packets_->adopt_epoch(epoch);
      return {};
    }
    scrub_planner_.reset();
    continued_epoch_ = 0;
    packets_->abort_in_flight();
    demux_->set_epoch(epoch);
    if (demux_->in_flight() > 0) {
      core::sync_wait(yield_executor(io_exec_));
    }
    return packets_->reposition(epoch, request.source_ts);
  }

  void set_inactive_epoch(std::uint64_t epoch) {
    continued_epoch_ = 0;
    if (demux_ != nullptr) {
      demux_->set_epoch(epoch);
    }
  }

  void reset_local_for_epoch(std::uint64_t epoch, std::chrono::nanoseconds source_ts) {
    if (demux_ == nullptr) {
      return;
    }
    if (continued_epoch_ == epoch) {
      demux_->continue_after_epoch(epoch, source_ts);
    } else {
      demux_->reset_after_reposition(epoch, source_ts);
    }
  }

  std::uint64_t reader_seeks() const noexcept {
    return reader_ != nullptr ? reader_->stats().seek_count : 0;
  }

  std::uint64_t decoder_flushes() const noexcept {
    return clip_decoder_ != nullptr ? clip_decoder_->flush_count() : 0;
  }

 private:
  hal::DecoderConfig build_decoder_config() const {
    hal::DecoderConfig cfg;
    cfg.selected_capabilities.codec =
        codec_name_.empty() ? std::string_view("h264") : std::string_view(codec_name_);
    cfg.selected_capabilities.max_width = 8192;
    cfg.selected_capabilities.max_height = 8192;
    cfg.selected_capabilities.max_session_count = 1;
    cfg.selected_capabilities.supports_adaptive_resolution = true;
    cfg.width = width_;
    cfg.height = height_;
    cfg.fps_numerator = fps_numerator_;
    cfg.fps_denominator = 1;
    cfg.output_color = source_color_;
    cfg.prefer_platform_buffer = prefer_platform_buffer_;
    cfg.parameter_sets.reserve(parameter_sets_.size());
    for (const auto& ps : parameter_sets_) {
      cfg.parameter_sets.emplace_back(ps);
    }
    return cfg;
  }

  std::string path_;
  const core::BackendRegistry& backends_;
  core::SerialExecutor& io_exec_;
  core::SerialExecutor& decode_exec_;
  std::uint32_t fps_numerator_ = 30;
  bool prefer_platform_buffer_ = false;
  SourceProbeCache* probe_cache_ = nullptr;
  std::mutex configure_mutex_;

  std::unique_ptr<ffmpeg::MediaStreamReader> reader_;
  std::unique_ptr<SessionPacketSource> packets_;
  std::unique_ptr<pipeline::ClipDemuxer> demux_;
  std::unique_ptr<pipeline::ClipDecoder> clip_decoder_;

  std::vector<std::vector<std::uint8_t>> parameter_sets_;
  std::string codec_name_;
  std::string decoder_backend_;
  std::uint32_t width_ = 0;
  std::uint32_t height_ = 0;
  std::uint32_t decoded_width_ = 0;
  std::uint32_t decoded_height_ = 0;
  pipeline::PixelLayout layout_ = pipeline::PixelLayout::yuv420p;
  hal::TextureKind texture_kind_ = hal::TextureKind::cpu_buffer;
  hal::ColorInfo source_color_{};
  int rotation_cw_ = 0;
  bool flip_horizontal_ = false;
  std::uint32_t sar_num_ = 1;
  std::uint32_t sar_den_ = 1;
  std::uint64_t continued_epoch_ = 0;
  pipeline::ScrubPlanner scrub_planner_;
};

}  // namespace mediaflow::editor
