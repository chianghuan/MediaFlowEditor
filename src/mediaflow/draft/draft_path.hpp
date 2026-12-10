// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 草稿资源路径解析（design D3 第一段）。
//
// 草稿的 assets[].path 是 POSIX 风格相对路径；跨端运行时需要拼上宿主的资源根。
// 这一步只做字符串处理与合法性检查，不访问文件系统，也不判断平台：
//   - 拒绝盘符（含 `:`）、绝对路径（以 `/` 开头）与反斜杠；
//   - 基址与相对路径统一以 `/` 拼接（Win32 同样接受 `/` 作为分隔符）。
// 探测与建源由宿主注入的 AssetOpener 完成（见 draft_asset.hpp）。

#include <string>
#include <string_view>
#include <utility>

#include "mediaflow/core/error.hpp"

namespace mediaflow::draft {

using core::Expected;

class PathResolver {
 public:
  explicit PathResolver(std::string base_dir) : base_dir_(std::move(base_dir)) {}

  // 合法时返回拼接后的平台路径；否则返回 ErrorCode::invalid_argument。
  Expected<std::string> resolve(std::string_view relative_path) const;

  const std::string& base_dir() const noexcept { return base_dir_; }

 private:
  std::string base_dir_;
};

}  // namespace mediaflow::draft
