// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 平台抽象层锚点头文件：标记「平台无关核心」与「平台后端」之间的边界。
//
// 规则：
// 1. 本层只声明接口与数据结构，不包含任何平台 SDK 头文件。
// 2. 平台差异只能通过能力查询（backend capability）暴露，禁止在核心代码里写 #ifdef。
// 3. 上层通过后端工厂/注册机制获取实现，不直接依赖具体后端类型。

namespace mediaflow::hal {

inline constexpr const char* kLayerName = "hal";

}  // namespace mediaflow::hal
