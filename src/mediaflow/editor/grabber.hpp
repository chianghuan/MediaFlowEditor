// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 时间线抽帧截图控制面（MediaFlowGrabber）：
//
// - MediaFlowEditor 内置的第三个终身稳定门面（与 player() / exporter() 并列，跨 retarget 零悬空）；
// - 支持两种使用形态：
//   1. 桌面/Agent 并发：editor.clone() -> attach_grabber()，后台抽帧不中断预览播放；
//   2. 移动端省资源：retarget_to_grabber() 复用已热的 Reader / Decoder / Compositor，
//      抽完后 retarget_to_player() 自动恢复原 playhead；
// - 支持指定目标尺寸（0x0 沿用 canvas；单边为 0 按 canvas 宽高比 aspect-fit 推算另一边；
//   双边非 0 按 fill_mode 缩放），支持输出内存 BGRA8 帧及 PNG / JPEG / BMP / YUV420P 文件，
//   以及面向 AI Agent 视觉检索的带时间码网格拼图（Contact Sheet）。

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "mediaflow/core/error.hpp"
#include "mediaflow/editor/content.hpp"
#include "mediaflow/editor/present_geometry.hpp"
#include "mediaflow/hal/image_encoder.hpp"
#include "mediaflow/hal/media_info.hpp"
#include "mediaflow/hal/renderer.hpp"

namespace mediaflow::editor {

struct EditorRuntime;
class MediaFlowEditor;
class PlayerGraph;

struct GrabSize {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
};

// 根据期望宽高与草稿画布计算最终输出尺寸：
// - req_w == 0 && req_h == 0：沿用 canvas；
// - 单边为 0：按 canvas 宽高比等比推算另一边；
// - 双边 > 0：直接采用期望尺寸（具体画面适配由 FillMode 决定）；
// - align_even == true（如输出 YUV420P）时保证输出为 >= 2 的偶数。
GrabSize resolve_grab_size(std::uint32_t req_width, std::uint32_t req_height,
                           std::uint32_t canvas_width, std::uint32_t canvas_height,
                           bool align_even = false) noexcept;

struct GrabberConfig {
  // 可选：优先使用的图片编码后端名（空串时优先 BackendRegistry，未注册回落 FFmpegSoftImageEncoder）。
  std::string preferred_image_encoder;
};

struct GrabOptions {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  FillMode fill_mode = FillMode::aspect_fit;
  bool align_even = false;
  // 极速关键帧模式：跳过 P/B 帧仅解目标前最近 1 个关键帧，适合快速缩略图与粗看网格。
  bool keyframe_only = false;
};

struct GrabSaveOptions {
  GrabOptions grab{};
  hal::ImageEncodeFormat format = hal::ImageEncodeFormat::png;
  int jpeg_quality = 90;
  hal::ColorInfo color{hal::ColorPrimaries::bt709, hal::TransferFunction::sdr,
                       hal::MatrixCoefficients::bt709, hal::ColorRange::limited,
                       hal::BitDepth::bit8};
};

struct ContactSheetOptions {
  // 若非空则按指定时间戳抽帧；为空则按 [start, end) 均匀采样 columns * rows 帧。
  std::vector<std::chrono::nanoseconds> timestamps;
  std::chrono::nanoseconds start{0};
  std::chrono::nanoseconds end{0};  // <= 0 表示草稿总时长
  std::uint32_t columns = 4;
  std::uint32_t rows = 4;
  std::uint32_t cell_width = 320;
  std::uint32_t cell_height = 0;  // 0 表示按 canvas 宽高比推导
  std::uint32_t padding = 4;
  bool draw_timecode = true;
  bool keyframe_only = false;
  FillMode fill_mode = FillMode::aspect_fit;
  hal::ImageEncodeFormat format = hal::ImageEncodeFormat::jpeg;
  int jpeg_quality = 88;
};

struct GrabbedFrame {
  std::vector<std::uint8_t> pixels;  // BGRA8 紧密排布（size == stride * height）
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::uint32_t stride = 0;
  hal::PixelFormat format = hal::PixelFormat::bgra8;
  std::chrono::nanoseconds pts{0};
};

class MediaFlowGrabber {
 public:
  ~MediaFlowGrabber();

  MediaFlowGrabber(const MediaFlowGrabber&) = delete;
  MediaFlowGrabber& operator=(const MediaFlowGrabber&) = delete;

  bool active() const noexcept;

  // 抓取时间线指定时刻的合成画面（内存 BGRA8）。
  core::Expected<GrabbedFrame> grab(std::chrono::nanoseconds pts,
                                    const GrabOptions& options = {});

  // 抓取并编码保存为 PNG / JPEG / BMP / YUV420P 文件（同目录 .part 原子落盘）。
  core::Status save(std::chrono::nanoseconds pts, std::string_view output_path,
                    const GrabSaveOptions& options = {});

  // 批量抓取多个时间戳并按序号保存到目标目录，返回生成文件路径列表。
  core::Expected<std::vector<std::string>> save_batch(
      const std::vector<std::chrono::nanoseconds>& timestamps, std::string_view output_dir,
      std::string_view prefix = "frame_", const GrabSaveOptions& options = {});

  // 抓取多帧并拼成 N×M 网格拼图（Contact Sheet，可选左上角 5×7 点阵时间码）。
  core::Status save_contact_sheet(std::string_view output_path,
                                  const ContactSheetOptions& options = {});

 private:
  friend class MediaFlowEditor;

  class Impl;
  MediaFlowGrabber();

  core::Status activate(std::shared_ptr<EditorRuntime> runtime, std::shared_ptr<PlayerGraph> graph,
                        PlayerContent content, GrabberConfig config, std::uint64_t epoch);
  void update_content(PlayerContent content);
  core::Status deactivate();

  std::unique_ptr<Impl> impl_;
};

}  // namespace mediaflow::editor
