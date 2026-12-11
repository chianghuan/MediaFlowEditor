// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 视频图装配单元：按轨道建解码链，末端合成并接预览汇点。
//
// 读取策略：每条视频轨独占独立的视频 MediaStreamReader（仅订阅 video 流，音频流在
// 容器层 AVDISCARD_ALL 丢弃），彻底消除多轨及音视频之间的游标争抢与 seek 读放大。

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "mediaflow/core/runtime/export_sink_stage.hpp"
#include "mediaflow/core/runtime/preview_sink_stage.hpp"
#include "mediaflow/core/runtime/video_flow.hpp"
#include "mediaflow/editor/content.hpp"
#include "mediaflow/editor/editor_runtime.hpp"
#include "mediaflow/editor/epoch_barrier.hpp"
#include "mediaflow/hal/renderer.hpp"
#include "mediaflow/pipeline/scrub_planner.hpp"
#include "mediaflow/pipeline/session_budget.hpp"
#include "mediaflow/pipeline/video_frame.hpp"

namespace mediaflow::ffmpeg {
class MediaStreamReader;
}  // namespace mediaflow::ffmpeg

namespace mediaflow::pipeline {
class DemuxStage;
class IEncodedPacketSource;
class VideoDecodeStage;
}  // namespace mediaflow::pipeline

namespace mediaflow::editor {

class VideoSurface;
class TrackVideoPacketSource;

// 单轨运行时：本链独占的容器读取器、取包器、Demux 与解码探测结果，跨重编译复用。
// 地址稳定性由 std::map 的节点保证：解码配置持有指向 parameter_sets 的视图。
struct TrackRuntime {
  core::SourceId source = 0;
  // 声明顺序：reader 先构造、后析构，保证 packets / demux 析构期间 reader 仍存活。
  std::unique_ptr<ffmpeg::MediaStreamReader> reader;
  std::unique_ptr<TrackVideoPacketSource> packets;
  std::unique_ptr<pipeline::DemuxStage> demux;
  // 指向当前已编译图中的 VideoDecodeStage（非拥有，编译/销毁时同步维护）。
  pipeline::VideoDecodeStage* decode = nullptr;
  // 若非 0 且等于当前屏障 epoch，表示本轨该代次走同 GOP 前向续解（免 seek/flush）。
  std::uint64_t continued_epoch = 0;
  // 每轨独立拖动解码策略器：结合 KeyframeIndex 决策顺序续解或跳关键帧。
  pipeline::ScrubPlanner scrub_planner;
  std::vector<std::vector<std::uint8_t>> parameter_sets;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  int rotation_cw = 0;
  bool flip_horizontal = false;
  std::uint32_t sar_num = 1;
  std::uint32_t sar_den = 1;
  std::string codec_name;
  // 探测阶段选定的解码器后端名（空串表示使用内建 FFmpeg 软解）。
  std::string decoder_backend;
  // 探测得到的解码输出布局、纹理形态与源色彩描述；decoded_width 为 0 表示尚未准备。
  std::uint32_t decoded_width = 0;
  std::uint32_t decoded_height = 0;
  pipeline::PixelLayout pixel_layout = pipeline::PixelLayout::rgba8;
  hal::TextureKind decoded_texture_kind = hal::TextureKind::cpu_buffer;
  hal::ColorInfo source_color{hal::ColorPrimaries::bt709, hal::TransferFunction::sdr,
                              hal::MatrixCoefficients::bt709, hal::ColorRange::limited,
                              hal::BitDepth::bit8};

  TrackRuntime();
  ~TrackRuntime();
  TrackRuntime(TrackRuntime&&) noexcept;
  TrackRuntime& operator=(TrackRuntime&&) noexcept;
};

class VideoFlow final : public FlowEpochParticipant {
 public:
  // 渲染器与输出形态解耦构造：预览/导出共享前半段解码与合成链，末端 Sink 可原位热替换。
  VideoFlow(EditorRuntime& runtime, hal::IRenderer& renderer,
            core::IFramePresenter* preview_presenter = nullptr,
            pipeline::SessionClass session_class = pipeline::SessionClass::playback);
  // 兼容既有单测与旧路径：从 VideoSurface 取用其渲染器并绑定预览呈现面。
  VideoFlow(EditorRuntime& runtime, VideoSurface& surface);
  ~VideoFlow() override;

  VideoFlow(const VideoFlow&) = delete;
  VideoFlow& operator=(const VideoFlow&) = delete;

  // 首次构建或按内容结构增量重建；轨道链按 TrackId 复用。
  core::VideoFlowUpdateResult compile(const PlayerContent& content);

  // 末端 Sink 原位热替换（不销毁任何轨道 Reader / Decoder / ColorConvert / Upload / Compositor）。
  core::Status attach_preview_sink(core::IFramePresenter& presenter);
  core::Status attach_export_sink(
      core::IFrameCommitter& committer,
      core::ExportSinkStage::TransparentFrameFactory transparent_frame = {});
  void detach_sink() noexcept;

  // 控制面停止请求后调用；先拆阶段并收束预读 IO，再关闭各轨独占 Reader，可重复调用。
  void shutdown() noexcept;

  // 主动打断全链路在途阻塞读与预读等待（可跨线程调用）；
  // permanent=true 时一并永久中止预览汇点（仅用于停机拆除，运行期 Seek 传 false）。
  void abort_in_flight(bool permanent = false) noexcept;

  core::VideoFlow& flow() noexcept { return compiler_->flow(); }
  core::PreviewSinkStage* sink() const noexcept { return sink_; }
  core::ExportSinkStage* export_sink() const noexcept { return export_sink_; }
  std::size_t track_count() const noexcept { return tracks_.size(); }
  std::uint64_t total_reader_seeks() const noexcept;
  std::uint64_t total_decoder_flushes() const noexcept;

  // ---- FlowEpochParticipant -------------------------------------------
  void quiesce(std::uint64_t epoch, std::chrono::nanoseconds target) override;
  core::Status reset_local(std::uint64_t epoch, std::chrono::nanoseconds target) override;
  void resume(std::uint64_t epoch) override;

  // 为下一次代次屏障定位注入 Scrub 策略提示（由 position_sources 消费后自动复位）。
  void set_scrub_hint(core::ScrubHint hint) noexcept { scrub_hint_ = hint; }

  // 新代次落点经时间线解析到各活动视频轨：由 ScrubPlanner 结合关键帧索引决策续解或定位 Reader。
  core::Status position_sources(std::uint64_t epoch, std::chrono::nanoseconds target,
                                bool force_reposition = false);

 private:
  core::VideoStage* create_chain(core::VideoFlowBuilder& builder, core::TrackId track);
  core::VideoStage* create_compositor(core::VideoFlowBuilder& builder,
                                      const std::vector<core::TrackId>& tracks);
  core::VideoStage* create_sink(core::VideoFlowBuilder& builder, core::VideoStage& compositor);

  // 为本轨打开独占视频 Reader 并探测解码输出布局；成功后可重复调用。
  core::Status prepare_track(TrackRuntime& runtime, core::TrackId track, core::SourceId source,
                             const SourceEntry& entry);

  EditorRuntime& runtime_;
  hal::IRenderer& renderer_;
  core::IFramePresenter* preview_presenter_ = nullptr;
  pipeline::SessionClass session_class_ = pipeline::SessionClass::playback;
  // 内容快照：编译期建链与运行期 barrier 定位都需要解析轨道时刻。
  PlayerContent content_snapshot_;
  // 必须先于 compiler_ 声明：阶段析构时需要读取源仍然存活。
  std::map<core::TrackId, TrackRuntime> tracks_;
  std::unique_ptr<core::VideoFlowCompiler> compiler_;
  core::PreviewSinkStage* sink_ = nullptr;
  core::ExportSinkStage* export_sink_ = nullptr;
  core::ScrubHint scrub_hint_{};
};

}  // namespace mediaflow::editor
