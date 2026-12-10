// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/platform/atomic_file.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <string>

namespace mediaflow::core {

Status atomic_replace_file(const std::filesystem::path& staged_path,
                           const std::filesystem::path& target_path) noexcept {
  const std::wstring src_w = staged_path.wstring();
  const std::wstring dst_w = target_path.wstring();
  if (MoveFileExW(src_w.c_str(), dst_w.c_str(),
                  MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
    return ErrorCode::container_write_failed;
  }
  return {};
}

}  // namespace mediaflow::core
