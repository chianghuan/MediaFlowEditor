#pragma once

// 素材表与播放内容快照（design D1/D3）。
//
// 素材表只保存调度所需的平台路径：容器尺寸、编码与参数集由各轨道的读取源
// 在装配解码链时探测并自持，避免在加载期重复打开文件。

#include <chrono>
#include <cstdint>
#include <string>
#include <unordered_map>

#include "mediaflow/core/runtime/token.hpp"
#include "mediaflow/core/timeline/timeline.hpp"

namespace mediaflow::editor {

struct SourceEntry {
  std::string path;
};

using SourceTable = std::unordered_map<core::SourceId, SourceEntry>;

// 播放器所需的全部内容，创建/重建时整份拷贝，运行期只读。
struct PlayerContent {
  core::Timeline timeline;
  SourceTable sources;
  std::uint32_t canvas_width = 0;
  std::uint32_t canvas_height = 0;
  std::chrono::nanoseconds duration{0};
};

}  // namespace mediaflow::editor
