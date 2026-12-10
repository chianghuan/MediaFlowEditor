// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 单素材轻量感知提取工具（面向 AI Agent 与 NLE 素材库）：
//
// - extract_frame / extract_frames / extract_contact_sheet：
//   统一复用 MediaFlowEditor + MediaFlowGrabber（含 ColorConvert / Compositor / 未来 GPU 合成），
//   支持 exact（精确解码）与 nearest_keyframe（仅解最近 1 个关键帧，10~50x 提速）两种模式，
//   并可选传入宿主 BackendRegistry 自动启用平台硬解与原生图片编解码后端（WIC / ImageIO / VideoToolbox）；
// - extract_keyframes：顺序扫描容器，跳过全部 P/B 帧，仅解码并导出关键帧（带 min_interval 与 max_frames 限流）；
// - extract_audio：只订阅音频流跳过视频解码，快速提取为 WAV（如 16kHz 单声道 PCM 供 ASR）或 M4A（AAC）。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "mediaflow/core/backend/backend_registry.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/editor/exporter.hpp"
#include "mediaflow/editor/grabber.hpp"

namespace mediaflow::editor {

enum class FrameExtractMode : std::uint8_t {
  exact = 0,
  nearest_keyframe,
};

struct ExtractedFrameInfo {
  std::string path;
  std::chrono::nanoseconds pts{0};
  std::uint32_t width = 0;
  std::uint32_t height = 0;
};

struct KeyframeExtractOptions {
  GrabSaveOptions save{};
  // 扫描区间；end <= 0 表示扫描到素材末尾。
  std::chrono::nanoseconds start{0};
  std::chrono::nanoseconds end{0};
  // 相邻输出关键帧的最小时间间隔（防止 All-Intra / ProRes 素材爆盘）。
  std::chrono::nanoseconds min_interval{std::chrono::milliseconds(500)};
  // 最多输出关键帧张数上限（0 表示不限，推荐保持有界上限）。
  std::size_t max_frames = 64;
};

enum class AudioExtractFormat : std::uint8_t {
  wav_pcm_s16le = 0,
  wav_pcm_f32le,
  m4a_aac,
};

struct ExtractAudioOptions {
  AudioExtractFormat format = AudioExtractFormat::wav_pcm_s16le;
  // 输出采样率与声道数；0 表示沿用源音频参数（ASR 推荐 16000 / 1）。
  std::uint32_t sample_rate = 16000;
  std::uint32_t channel_count = 1;
  std::uint32_t bitrate_bps = 192000;  // 仅 m4a_aac 使用
  // 可选裁剪区间；end <= 0 表示提取到素材结尾。
  std::chrono::nanoseconds start{0};
  std::chrono::nanoseconds end{0};
};

// 单素材快速音频提取（只读音频流，不解码视频）。
core::Status extract_audio(std::string_view media_path, std::string_view output_path,
                           const ExtractAudioOptions& options = {});

// 单素材单帧截图（统一走 Editor + Grabber，支持 exact 或 nearest_keyframe 模式）。
core::Status extract_frame(std::string_view media_path, std::chrono::nanoseconds pts,
                           std::string_view output_path, const GrabSaveOptions& options = {},
                           FrameExtractMode mode = FrameExtractMode::exact,
                           const core::BackendRegistry* backends = nullptr);

// 单素材批量抽帧（统一走 Editor + Grabber，支持 exact 或 nearest_keyframe 模式）。
core::Expected<std::vector<std::string>> extract_frames(
    std::string_view media_path, const std::vector<std::chrono::nanoseconds>& timestamps,
    std::string_view output_dir, std::string_view prefix = "frame_",
    const GrabSaveOptions& options = {}, FrameExtractMode mode = FrameExtractMode::exact,
    const core::BackendRegistry* backends = nullptr);

// 单素材网格拼图（统一走 Editor + Grabber，支持 exact 或 nearest_keyframe 模式）。
core::Status extract_contact_sheet(std::string_view media_path, std::string_view output_path,
                                   const ContactSheetOptions& options = {},
                                   FrameExtractMode mode = FrameExtractMode::exact,
                                   const core::BackendRegistry* backends = nullptr);

// 单素材全关键帧扫描导出（跳过全部 P/B 帧，优先使用注册的平台硬解，回落 FFmpeg 软解）。
core::Expected<std::vector<ExtractedFrameInfo>> extract_keyframes(
    std::string_view media_path, std::string_view output_dir,
    std::string_view prefix = "keyframe_", const KeyframeExtractOptions& options = {},
    const core::BackendRegistry* backends = nullptr);

}  // namespace mediaflow::editor
