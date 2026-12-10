// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 语言与运行时前提检查。任何核心头文件都应能安全包含本头文件。
//
// 约束：
// 1. 需要 C++20 与标准协程支持。
// 2. 禁止异常跨越 co_await 边界；协程与平台回调边界统一用错误码/expected
//    传递失败，避免依赖异常表（Android 侧可能以 -fno-exceptions 编译）。

#if !defined(__cpp_impl_coroutine) || __cpp_impl_coroutine < 201902L
#error "mediaflow 需要 C++20 协程支持"
#endif

#if !defined(__cplusplus) || __cplusplus < 202002L
#error "mediaflow 需要 C++20"
#endif

namespace mediaflow::core {

// 供单元测试引用的编译期能力标记，同时验证头文件可被独立包含。
inline constexpr bool kCoroutineAvailable = true;

}  // namespace mediaflow::core
