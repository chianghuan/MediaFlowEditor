#pragma once

#include <string_view>

namespace mediaflow::core::detail {

// 设置当前线程在平台调试器中的名称。名称约定为 ASCII，平台超限时安全截断。
void set_current_thread_name(std::string_view name) noexcept;

}  // namespace mediaflow::core::detail
