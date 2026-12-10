// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/ffmpeg/encoded_packet.hpp"

#include <cstddef>
#include <utility>

extern "C" {
#include <libavcodec/packet.h>
#include <libavutil/error.h>
}

namespace mediaflow::ffmpeg {
namespace {

// AVPacket 的引用计数所有者：最后一个 EncodedPacket 引用销毁时归还缓冲区。
// 拷贝 EncodedPacket 只复制 shared_ptr，不触发这里。
struct PacketOwner {
  AVPacket* packet = nullptr;

  ~PacketOwner() {
    if (packet != nullptr) {
      av_packet_unref(packet);
      av_packet_free(&packet);
    }
  }
};

std::shared_ptr<const void> make_owner(AVPacket* packet) {
  return std::shared_ptr<const void>(
      new PacketOwner{packet},
      [](const void* owner) { delete static_cast<const PacketOwner*>(owner); });
}

}  // namespace

core::Expected<EncodedPacket> adopt_native_packet(const void* native_packet) {
  if (native_packet == nullptr) {
    return core::ErrorCode::invalid_argument;
  }

  const auto* source = static_cast<const AVPacket*>(native_packet);
  if (source->data == nullptr || source->size <= 0) {
    return core::ErrorCode::invalid_argument;
  }

  // 复制包结构并增加一次底层缓冲引用；payload 字节不拷贝。
  AVPacket* owned = av_packet_alloc();
  if (owned == nullptr) {
    return core::ErrorCode::container_read_failed;
  }
  if (av_packet_ref(owned, source) < 0) {
    av_packet_free(&owned);
    return core::ErrorCode::container_read_failed;
  }

  EncodedPacket packet;
  packet.data = std::span<const std::uint8_t>(
      owned->data, static_cast<std::size_t>(owned->size));
  packet.owner = make_owner(owned);
  return packet;
}

}  // namespace mediaflow::ffmpeg
