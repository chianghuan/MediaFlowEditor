// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 跨平台文件原子落盘与 UTF-8 路径原语（由 core/platform 按构建目标分文件实现）：
//
// - 消除 editor / ffmpeg / pipeline 中的 #ifdef _WIN32 与 <windows.h>；
// - Windows 底层走 MoveFileExW(REPLACE_EXISTING | WRITE_THROUGH)，POSIX 走原子 rename。

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>

#include "mediaflow/core/error.hpp"

namespace mediaflow::core {

std::filesystem::path utf8_to_path(std::string_view utf8);
std::string path_to_utf8(const std::filesystem::path& path);

// 同卷原子替换：将已关闭句柄的临时文件 staged_path 覆盖到 target_path。
// 失败时不会删除 staged_path，由调用方按需清理。
Status atomic_replace_file(const std::filesystem::path& staged_path,
                           const std::filesystem::path& target_path) noexcept;

// 将字节序列写入同目录 .part 临时文件，刷新关闭后再原子替换目标文件；失败自动清理残余 .part。
Status atomic_write_file(std::string_view target_utf8_path, std::span<const std::uint8_t> bytes);

}  // namespace mediaflow::core
