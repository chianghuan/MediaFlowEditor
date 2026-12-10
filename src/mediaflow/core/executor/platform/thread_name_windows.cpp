// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "../thread_name.hpp"

#include <windows.h>

#include <cstring>

namespace mediaflow::core::detail {

void set_current_thread_name(std::string_view name) noexcept {
  if (name.empty()) {
    return;
  }

  // 动态解析使旧 Windows 也能运行；不使用仅特定调试器识别的 RaiseException 协议。
  using SetThreadDescriptionFunction = HRESULT(WINAPI*)(HANDLE, PCWSTR);
  static const auto set_description = [] {
    const FARPROC address =
        GetProcAddress(GetModuleHandleW(L"Kernel32.dll"), "SetThreadDescription");
    SetThreadDescriptionFunction function = nullptr;
    static_assert(sizeof(function) == sizeof(address));
    if (address != nullptr) {
      std::memcpy(&function, &address, sizeof(function));
    }
    return function;
  }();
  if (set_description == nullptr) {
    return;
  }

  wchar_t buffer[256];
  const std::size_t length = name.size() < 255 ? name.size() : 255;
  for (std::size_t index = 0; index < length; ++index) {
    buffer[index] = static_cast<unsigned char>(name[index]);
  }
  buffer[length] = L'\0';
  (void)set_description(GetCurrentThread(), buffer);
}

}  // namespace mediaflow::core::detail
