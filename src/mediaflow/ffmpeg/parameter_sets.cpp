// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/ffmpeg/parameter_sets.hpp"

#include <array>
#include <cstddef>
#include <utility>

namespace mediaflow::ffmpeg {
namespace {

std::uint16_t read_u16(std::span<const std::uint8_t> bytes, std::size_t offset) noexcept {
  return static_cast<std::uint16_t>((static_cast<std::uint16_t>(bytes[offset]) << 8) |
                                    bytes[offset + 1]);
}

bool starts_with_start_code(std::span<const std::uint8_t> bytes) noexcept {
  if (bytes.size() >= 4 && bytes[0] == 0 && bytes[1] == 0 && bytes[2] == 0 &&
      bytes[3] == 1) {
    return true;
  }
  return bytes.size() >= 3 && bytes[0] == 0 && bytes[1] == 0 && bytes[2] == 1;
}

// 返回起始码长度；不是起始码返回 0。
std::size_t start_code_length(std::span<const std::uint8_t> bytes,
                              std::size_t position) noexcept {
  if (position + 4 <= bytes.size() && bytes[position] == 0 && bytes[position + 1] == 0 &&
      bytes[position + 2] == 0 && bytes[position + 3] == 1) {
    return 4;
  }
  if (position + 3 <= bytes.size() && bytes[position] == 0 && bytes[position + 1] == 0 &&
      bytes[position + 2] == 1) {
    return 3;
  }
  return 0;
}

int h264_nal_type(std::span<const std::uint8_t> nal) noexcept {
  return nal.empty() ? -1 : (nal[0] & 0x1F);
}

int hevc_nal_type(std::span<const std::uint8_t> nal) noexcept {
  return nal.empty() ? -1 : ((nal[0] >> 1) & 0x3F);
}

}  // namespace

void ParameterSetStore::clear() noexcept {
  storage_.clear();
  views_.clear();
  source_ = ParameterSetSource::none;
}

void ParameterSetStore::commit(VideoCodec codec,
                               std::span<const std::uint8_t> vps,
                               std::span<const std::uint8_t> sps,
                               std::span<const std::uint8_t> pps,
                               ParameterSetSource source,
                               bool set_vps) {
  clear();
  source_ = source;

  const std::array<std::pair<bool, std::span<const std::uint8_t>>, 3> ordered{{
      {codec == VideoCodec::hevc && set_vps && !vps.empty(), vps},
      {!sps.empty(), sps},
      {!pps.empty(), pps},
  }};

  storage_.reserve(ordered.size());
  for (const auto& [present, bytes] : ordered) {
    if (!present) {
      continue;
    }
    storage_.emplace_back(bytes.begin(), bytes.end());
  }
  views_.reserve(storage_.size());
  for (const auto& bytes : storage_) {
    views_.emplace_back(bytes.data(), bytes.size());
  }
}

core::Status ParameterSetStore::parse_extradata(std::span<const std::uint8_t> extradata,
                                                VideoCodec codec) {
  clear();
  if (extradata.empty()) {
    return {};
  }

  if (starts_with_start_code(extradata)) {
    const InBandScan scan = scan_annexb(extradata, codec);
    if (scan.found) {
      source_ = ParameterSetSource::extradata;
    }
    return {};
  }

  if (extradata.size() < 5 || extradata[0] != 1) {
    return core::ErrorCode::invalid_argument;
  }

  std::span<const std::uint8_t> vps;
  std::span<const std::uint8_t> sps;
  std::span<const std::uint8_t> pps;

  if (codec == VideoCodec::h264) {
    // avcC: [0]=1, [4] 低两位 = lengthSize-1, [5] 低五位 = SPS 数。
    if (extradata.size() < 7) {
      return core::ErrorCode::invalid_argument;
    }
    std::size_t position = 6;
    const std::size_t sps_count = extradata[5] & 0x1F;
    for (std::size_t i = 0; i < sps_count; ++i) {
      if (position + 2 > extradata.size()) {
        return core::ErrorCode::invalid_argument;
      }
      const std::size_t length = read_u16(extradata, position);
      position += 2;
      if (position + length > extradata.size()) {
        return core::ErrorCode::invalid_argument;
      }
      if (sps.empty()) {
        sps = extradata.subspan(position, length);
      }
      position += length;
    }
    if (position + 1 > extradata.size()) {
      return core::ErrorCode::invalid_argument;
    }
    const std::size_t pps_count = extradata[position];
    position += 1;
    for (std::size_t i = 0; i < pps_count; ++i) {
      if (position + 2 > extradata.size()) {
        return core::ErrorCode::invalid_argument;
      }
      const std::size_t length = read_u16(extradata, position);
      position += 2;
      if (position + length > extradata.size()) {
        return core::ErrorCode::invalid_argument;
      }
      if (pps.empty()) {
        pps = extradata.subspan(position, length);
      }
      position += length;
    }
  } else {
    // hvcC: [22] = 数组个数；每个数组为 1 字节类型 + 2 字节数量 + 若干 [2 字节长度 + NAL]。
    if (extradata.size() < 23) {
      return core::ErrorCode::invalid_argument;
    }
    std::size_t position = 23;
    const std::size_t array_count = extradata[22];
    for (std::size_t array = 0; array < array_count; ++array) {
      if (position + 3 > extradata.size()) {
        return core::ErrorCode::invalid_argument;
      }
      const int nal_type = extradata[position] & 0x3F;
      const std::size_t nal_count = read_u16(extradata, position + 1);
      position += 3;
      for (std::size_t i = 0; i < nal_count; ++i) {
        if (position + 2 > extradata.size()) {
          return core::ErrorCode::invalid_argument;
        }
        const std::size_t length = read_u16(extradata, position);
        position += 2;
        if (position + length > extradata.size()) {
          return core::ErrorCode::invalid_argument;
        }
        const auto bytes = extradata.subspan(position, length);
        if (nal_type == 32 && vps.empty()) {
          vps = bytes;
        } else if (nal_type == 33 && sps.empty()) {
          sps = bytes;
        } else if (nal_type == 34 && pps.empty()) {
          pps = bytes;
        }
        position += length;
      }
    }
  }

  commit(codec, vps, sps, pps, ParameterSetSource::extradata, true);
  return {};
}

ParameterSetStore::InBandScan ParameterSetStore::scan_annexb(
    std::span<const std::uint8_t> packet, VideoCodec codec) {
  clear();

  std::span<const std::uint8_t> vps;
  std::span<const std::uint8_t> sps;
  std::span<const std::uint8_t> pps;
  std::size_t first_offset = 0;
  bool have_offset = false;

  std::size_t position = 0;
  while (position < packet.size()) {
    const std::size_t code_length = start_code_length(packet, position);
    if (code_length == 0) {
      ++position;
      continue;
    }
    const std::size_t nal_start = position + code_length;
    std::size_t nal_end = nal_start;
    while (nal_end < packet.size() && start_code_length(packet, nal_end) == 0) {
      ++nal_end;
    }
    const auto nal = packet.subspan(nal_start, nal_end - nal_start);
    const int type = codec == VideoCodec::h264 ? h264_nal_type(nal) : hevc_nal_type(nal);

    const bool is_vps = codec == VideoCodec::hevc && type == 32;
    const bool is_sps = type == (codec == VideoCodec::h264 ? 7 : 33);
    const bool is_pps = type == (codec == VideoCodec::h264 ? 8 : 34);
    if ((is_vps && vps.empty()) || (is_sps && sps.empty()) || (is_pps && pps.empty())) {
      if (is_vps) {
        vps = nal;
      } else if (is_sps) {
        sps = nal;
      } else {
        pps = nal;
      }
      if (!have_offset) {
        first_offset = position;
        have_offset = true;
      }
    }
    position = nal_end;
  }

  if (sps.empty() && pps.empty() && vps.empty()) {
    return InBandScan{false, 0};
  }

  commit(codec, vps, sps, pps, ParameterSetSource::in_band, codec == VideoCodec::hevc);
  return InBandScan{true, static_cast<std::uint32_t>(first_offset)};
}

}  // namespace mediaflow::ffmpeg
