#pragma once

// 压缩包数据契约（demux / decoder / encoder / mux 之间唯一流转的压缩数据单位）。
//
// 位置说明：
//   本头是 HAL 数据面公共类型，供解码、编码、封装接口共用，不含任何平台 SDK 头。
//   ffmpeg-container 落地时会把本类型迁至 ffmpeg/encoded_packet.hpp，并补
//   dts / bitstream_format / parameter_sets_offset / owner 字段（见该 change 的 D2）。
//
// 约束：
// 1. data 与 side_data 都是视图，调用方保证在接收方使用期间有效（容器层用引用计数所有者承接）。
// 2. side_data 必须跨 demux → decode → compose → encode → mux 全链路透传，任意环节丢弃视为缺陷。
// 3. kind + stream_index 共同标识包归属；封装器按 stream_index 做每流有序校验。

#include <chrono>
#include <cstdint>
#include <span>

#include "mediaflow/hal/media_info.hpp"

namespace mediaflow::hal {

// 流类别。用于读取器按类分流、压缩包路由与封装器的流参数变体。
enum class StreamKind : std::uint8_t {
  video = 0,
  audio,
  subtitle,
  data,
};

// 压缩包：容器原生字节的零拷贝视图 + 时间与路由元信息。
struct EncodedPacket {
  std::span<const std::uint8_t> data;   // 压缩比特流（NAL 单元或完整包）
  std::chrono::nanoseconds pts{0};      // 呈现时间戳（基于项目时间轴）
  std::uint8_t stream_index = 0;        // 容器内流序号；封装器据此做每流有序校验
  StreamKind kind = StreamKind::video;  // 流类别，离开读取器后仍可无歧义路由
  bool is_key_frame = false;            // 是否关键帧（flush / seek 判定用）
  // 这个包本身是否携带参数集（SPS/PPS/VPS）。
  // 某些码流格式把参数集嵌入关键帧前面的 NAL，用这个 flag 让后端识别。
  bool contains_parameter_sets = false;
  // 每包附属元数据：HDR 静态元数据、Dolby Vision RPU 等。
  std::span<const SideDataEntry> side_data;
};

}  // namespace mediaflow::hal
