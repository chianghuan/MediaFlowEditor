// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 单素材轻量感知提取工具（面向 AI Agent 与 NLE 素材库）：
//
// - extract_frames / extract_contact_sheet：无需手写草稿，直接对单个视频/图片素材按时间戳抽帧
//   或生成带时间码的网格拼图（支持 PNG / JPEG / BMP / YUV420P 与指定尺寸）；
// - extract_audio：只订阅音频流，跳过全部视频解码，将素材音频快速提取为 WAV（如 16kHz 单声道
//   PCM 供 ASR/Whisper 识别）或 M4A（AAC），支持可选起止裁剪区间与 .part 原子落盘。

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "mediaflow/core/error.hpp"
#include "mediaflow/editor/exporter.hpp"
#include "mediaflow/editor/grabber.hpp"

namespace mediaflow::editor {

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

// 单素材单帧截图（复用 MediaFlowGrabber，支持 PNG / JPEG / BMP / YUV420P 与尺寸规则）。
core::Status extract_frame(std::string_view media_path, std::chrono::nanoseconds pts,
                           std::string_view output_path, const GrabSaveOptions& options = {});

// 单素材批量抽帧。
core::Expected<std::vector<std::string>> extract_frames(
    std::string_view media_path, const std::vector<std::chrono::nanoseconds>& timestamps,
    std::string_view output_dir, std::string_view prefix = "frame_",
    const GrabSaveOptions& options = {});

// 单素材网格拼图（Contact Sheet）。
core::Status extract_contact_sheet(std::string_view media_path, std::string_view output_path,
                                   const ContactSheetOptions& options = {});

}  // namespace mediaflow::editor
