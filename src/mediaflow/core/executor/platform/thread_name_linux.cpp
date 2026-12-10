// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "../thread_name.hpp"

#include <sys/prctl.h>

namespace mediaflow::core::detail {

void set_current_thread_name(std::string_view name) noexcept {
  if (name.empty()) {
    return;
  }

  // Linux/Android 的 comm 名称最多 15 字节，另留一个 NUL。
  char buffer[16];
  const std::size_t length = name.size() < 15 ? name.size() : 15;
  for (std::size_t index = 0; index < length; ++index) {
    buffer[index] = name[index];
  }
  buffer[length] = '\0';
  (void)prctl(PR_SET_NAME, buffer, 0, 0, 0);
}

}  // namespace mediaflow::core::detail
