// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 单素材轻量感知提取工具（面向 AI Agent 与 NLE 素材库）：
//
// - extract_frame / extract_frames / extract_contact_sheet：
//   * FrameExtractMode::exact（默认）：精确解码到目标时间戳；
//   * FrameExtractMode::nearest_keyframe：仅解码目标前最近的关键帧（1 包出 1 帧，速度提升 10~50x），
//     并在网格拼图上印出真实关键帧 PTS；
// - extract_keyframes：顺序扫描容器，跳过全部非关键帧包，仅解码并导出关键帧（天然近似分镜表），
//   内置 min_interval 与 max_frames 双保险防止 All-Intra 素材爆盘；
// - extract_audio：只订阅音频流，跳过全部视频解码，将素材音频快速提取为 WAV（如 16kHz 单声道
//   PCM 供 ASR/Whisper 识别）或 M4A（AAC），支持可选起止裁剪区间与 .part 原子落盘。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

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
  // 相邻输出关键帧的最小时间间隔（防止 All-Intra / ProRes 素材每帧均为 I 帧导致爆盘）。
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

// 单素材单帧截图（支持 exact 精确解码或 nearest_keyframe 极速关键帧模式）。
core::Status extract_frame(std::string_view media_path, std::chrono::nanoseconds pts,
                           std::string_view output_path, const GrabSaveOptions& options = {},
                           FrameExtractMode mode = FrameExtractMode::exact);

// 单素材批量抽帧（支持 exact 或 nearest_keyframe 模式）。
core::Expected<std::vector<std::string>> extract_frames(
    std::string_view media_path, const std::vector<std::chrono::nanoseconds>& timestamps,
    std::string_view output_dir, std::string_view prefix = "frame_",
    const GrabSaveOptions& options = {}, FrameExtractMode mode = FrameExtractMode::exact);

// 单素材网格拼图（nearest_keyframe 模式下极速只解关键帧，时间码显示真实关键帧 PTS）。
core::Status extract_contact_sheet(std::string_view media_path, std::string_view output_path,
                                   const ContactSheetOptions& options = {},
                                   FrameExtractMode mode = FrameExtractMode::exact);

// 单素材全关键帧扫描导出（跳过全部 P/B 帧，返回每张输出文件的路径与真实 PTS）。
core::Expected<std::vector<ExtractedFrameInfo>> extract_keyframes(
    std::string_view media_path, std::string_view output_dir,
    std::string_view prefix = "keyframe_", const KeyframeExtractOptions& options = {});

}  // namespace mediaflow::editor
