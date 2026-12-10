// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/language.hpp"

namespace mediaflow::core {

// 该翻译单元只用于验证 C++20 协程前提检查在库目标上生效。
static_assert(kCoroutineAvailable);

}  // namespace mediaflow::core
