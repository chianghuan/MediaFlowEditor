// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 宿主注入的资源打开步骤（design D3 第二段）。
//
// 草稿层不碰平台文件系统：PathResolver 给出平台路径后，由宿主实现本接口完成
// 「探测 + 建源」，把素材登记为运行时 SourceId。失败返回错误码，不抛异常。
// 加载器对同一素材只调用一次，并把成功结果复用于引用它的全部片段。

#include <string_view>

#include "mediaflow/core/error.hpp"
#include "mediaflow/core/timeline/timeline.hpp"  // SourceId

namespace mediaflow::draft {

using core::Expected;
using core::SourceId;

class AssetOpener {
 public:
  virtual ~AssetOpener() = default;

  // asset_id 是草稿中的素材 id（用于日志与去重），path 是 PathResolver 的产物。
  // 成功返回 SourceId；失败返回错误码（如 container_open_failed）。
  virtual Expected<SourceId> open(std::string_view asset_id,
                                  std::string_view path) = 0;
};

}  // namespace mediaflow::draft
