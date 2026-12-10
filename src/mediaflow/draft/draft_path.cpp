// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/draft/draft_path.hpp"

namespace mediaflow::draft {
namespace {

using core::ErrorCode;

// 草稿路径必须是 POSIX 风格相对路径：非空、不以 `/` 开头、不含反斜杠与盘符冒号。
bool is_relative_posix_path(std::string_view path) noexcept {
  if (path.empty() || path.front() == '/') {
    return false;
  }
  return path.find('\\') == std::string_view::npos &&
         path.find(':') == std::string_view::npos;
}

}  // namespace

Expected<std::string> PathResolver::resolve(std::string_view relative_path) const {
  if (!is_relative_posix_path(relative_path)) {
    return ErrorCode::invalid_argument;
  }
  if (base_dir_.empty()) {
    return std::string(relative_path);
  }

  std::string resolved;
  resolved.reserve(base_dir_.size() + 1 + relative_path.size());
  resolved.append(base_dir_);
  if (resolved.back() != '/') {
    resolved.push_back('/');
  }
  resolved.append(relative_path);
  return resolved;
}

}  // namespace mediaflow::draft
