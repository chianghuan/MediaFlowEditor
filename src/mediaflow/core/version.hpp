// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

#include <string_view>

namespace mediaflow::core {

// 引擎核心版本号，形如 "0.1.0"。
std::string_view version() noexcept;

}  // namespace mediaflow::core
