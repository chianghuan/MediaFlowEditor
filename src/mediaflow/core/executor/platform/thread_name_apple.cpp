// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "../thread_name.hpp"

#include <pthread.h>

namespace mediaflow::core::detail {

void set_current_thread_name(std::string_view name) noexcept {
  if (name.empty()) {
    return;
  }

  char buffer[64];
  const std::size_t length = name.size() < 63 ? name.size() : 63;
  for (std::size_t index = 0; index < length; ++index) {
    buffer[index] = name[index];
  }
  buffer[length] = '\0';
  (void)pthread_setname_np(buffer);
}

}  // namespace mediaflow::core::detail
