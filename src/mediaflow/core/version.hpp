#pragma once

#include <string_view>

namespace mediaflow::core {

// 引擎核心版本号，形如 "0.1.0"。
std::string_view version() noexcept;

}  // namespace mediaflow::core
