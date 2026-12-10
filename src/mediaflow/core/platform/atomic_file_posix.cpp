// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/platform/atomic_file.hpp"

#include <system_error>

namespace mediaflow::core {

Status atomic_replace_file(const std::filesystem::path& staged_path,
                           const std::filesystem::path& target_path) noexcept {
  std::error_code ec;
  std::filesystem::rename(staged_path, target_path, ec);
  if (ec) {
    return ErrorCode::container_write_failed;
  }
  return {};
}

}  // namespace mediaflow::core
