// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "../thread_name.hpp"

namespace mediaflow::core::detail {

void set_current_thread_name(std::string_view name) noexcept {
  (void)name;
}

}  // namespace mediaflow::core::detail
