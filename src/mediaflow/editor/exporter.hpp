// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 离线导出控制面（docs/export.md）：
//
// - MediaFlowExporter 是 MediaFlowEditor 内置的终身稳定门面（地址永不改变，跨 retarget 零悬空）；
// - 非激活态下不持有任何编码器、封装器或导出线程；调用 start() 返回 ErrorCode::not_ready，
//   但 snapshot() 安全保留最近一次导出的终态快照（completed / cancelled / failed）；
// - 写入同目录 .part 临时文件，编码器 flush 排空 -> write_trailer -> close 释放文件句柄 ->
//   同卷原子重命名覆盖目标路径，彻底杜绝残缺 MP4 或破坏已有同名文件。

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/clock_source.hpp"
#include "mediaflow/editor/content.hpp"
#include "mediaflow/editor/present_geometry.hpp"
#include "mediaflow/hal/media_info.hpp"
#include "mediaflow/hal/video_encoder.hpp"

namespace mediaflow::editor {

struct EditorRuntime;
class MediaFlowEditor;
class PlayerGraph;

// 供 UI / CLI 使用的清晰度档位纯计算助手：以短边对齐目标档位，按草稿 canvas 宽高比推导偶数宽高。
enum class ResolutionPreset : std::uint8_t {
  match_canvas = 0,
  p480,
  p720,
  p1080,
  p1440_2k,
  p2160_4k,
};

struct ExportSize {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
};

ExportSize resolve_export_size(ResolutionPreset preset, std::uint32_t canvas_width,
                               std::uint32_t canvas_height) noexcept;

struct VideoRateControl {
  hal::VideoRateControlMode mode = hal::VideoRateControlMode::preset_auto;
  hal::VideoQualityPreset quality_preset = hal::VideoQualityPreset::high;
  // constant_quality 模式下使用：归一化画质 [0.0, 1.0]（1.0 最高，编码后端内部映射 CRF/QP）。
  float quality = 0.8F;
  // vbr / cbr 模式下使用（64 位防止 4K/8K All-Intra 高码率溢出 uint32）。
  std::uint64_t target_bitrate_bps = 0;
  // vbr 峰值码率上限；为 0 时默认按 target_bitrate_bps * 1.5 设置 VBV 上限。
  std::uint64_t max_bitrate_bps = 0;
};

struct ExportVideoOptions {
  bool enabled = true;  // false 时支持纯音频导出（如 .m4a）
  hal::VideoCodec codec = hal::VideoCodec::h264;
  hal::VideoProfile profile = hal::VideoProfile::auto_select;
  hal::EncoderSpeedPreset speed_preset = hal::EncoderSpeedPreset::balanced;

  // 输出分辨率单一真值：
  // - width == 0 && height == 0（默认）：沿用草稿 canvas 宽高（偶数对齐）；
  // - 单边为 0：按草稿 canvas 比例等比推算另一边（偶数对齐）；
  // - 双边 > 0（须为偶数）：输出指定宽高，比例不符时在送编码器前一步按 fill_mode 重采样。
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  FillMode fill_mode = FillMode::aspect_fit;
  // 导出帧率（默认 30/1）：挂载或 retarget 到 Exporter 时同步更新 EditorRuntime::clock(num, den)。
  core::RationalFps fps{30, 1};

  VideoRateControl rate_control{};

  // GOP 结构：keyframe_interval == 0 表示 All-Intra（全 I 帧）；默认 2 秒一个关键帧。
  std::chrono::milliseconds keyframe_interval{2000};
  // B 帧上限：< 0 表示按编码器与 profile 默认（通常为 2）；设为 0 禁用 B 帧。
  int max_b_frames = -1;
  bool closed_gop = true;

  // 输出色彩空间（同时写入码流 VUI 与容器 colr box）；默认 BT.709 / SDR / Limited / 8-bit。
  hal::ColorInfo color{hal::ColorPrimaries::bt709, hal::TransferFunction::sdr,
                       hal::MatrixCoefficients::bt709, hal::ColorRange::limited,
                       hal::BitDepth::bit8};

  std::string preferred_backend;        // 空串：优先 BackendRegistry 硬编
  bool allow_software_fallback = true;  // 硬编不可用时允许回落 FFmpeg 软编
};

enum class AudioExportCodec : std::uint8_t {
  aac_lc = 0,
  pcm_s16le,
  pcm_f32le,
};

struct ExportAudioOptions {
  bool enabled = true;  // false 或草稿无有效音轨时仅封装单视频流
  AudioExportCodec codec = AudioExportCodec::aac_lc;
  std::uint32_t sample_rate = 48000;
  std::uint32_t channel_count = 2;
  std::uint32_t bitrate_bps = 192000;
};

struct ExportContainerOptions {
  std::string format = "mp4";  // "mp4" / "mov" / "m4a"
  bool fast_start = true;      // MP4/MOV 将 moov 索引前置支持流式秒开
  std::vector<std::pair<std::string, std::string>> metadata;
};

struct ExportConfig {
  std::string output_path;
  ExportContainerOptions container{};
  ExportVideoOptions video{};
  ExportAudioOptions audio{};
  // 导出时间线区间；export_out <= 0 表示导出至草稿总时长 duration()。
  std::chrono::nanoseconds export_in{0};
  std::chrono::nanoseconds export_out{0};
};

enum class ExportState : std::uint8_t {
  idle = 0,
  running,
  completed,
  cancelled,
  failed,
};

struct ExportSnapshot {
  ExportState state = ExportState::idle;
  std::uint64_t committed_frames = 0;
  std::uint64_t total_frames = 0;
  std::uint64_t bytes_written = 0;
  std::chrono::nanoseconds exported_pts{0};
  std::chrono::nanoseconds export_duration{0};
  std::chrono::nanoseconds draft_duration{0};
  double progress = 0.0;
  std::string active_video_backend;
  core::Status error{};
};

class MediaFlowExporter {
 public:
  using ProgressCallback = std::function<void(const ExportSnapshot&)>;

  ~MediaFlowExporter();

  MediaFlowExporter(const MediaFlowExporter&) = delete;
  MediaFlowExporter& operator=(const MediaFlowExporter&) = delete;

  // 注册或清除进度回调（在内部锁外触发；门面跨 retarget 常驻，已注册回调保持有效）。
  void set_progress_callback(ProgressCallback callback);

  // 异步启动导出驱动；若传入非空 on_progress 则覆盖当前进度回调。
  // 非激活态返回 not_ready；重复启动返回 invalid_argument。
  core::Status start(ProgressCallback on_progress = {});

  // 请求取消并打断在途任务，等待安全排空后清理残缺临时文件。
  core::Status cancel();

  // 阻塞等待导出结束（completed / cancelled / failed），返回最终状态。
  core::Status wait();

  // 跨线程只读进度快照。
  ExportSnapshot snapshot() const;

  bool active() const noexcept;
  bool running() const noexcept;

 private:
  friend class MediaFlowEditor;

  class Impl;
  MediaFlowExporter();

  core::Status activate(std::shared_ptr<EditorRuntime> runtime, std::shared_ptr<PlayerGraph> graph,
                        PlayerContent content, ExportConfig config, std::uint64_t epoch);
  // 退出导出态：若正在 running 返回 invalid_argument（防误触掐断导出）；
  // 否则等待工作线程收束、卸下导出 Sink 并立即释放全部编码/封装资源，保留终态快照。
  core::Status deactivate();

  std::unique_ptr<Impl> impl_;
};

}  // namespace mediaflow::editor
