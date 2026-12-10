// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/platform/atomic_file.hpp"

#include <atomic>
#include <chrono>
#include <fstream>
#include <string>

namespace mediaflow::core {

std::filesystem::path utf8_to_path(std::string_view utf8) {
  std::u8string u8;
  u8.reserve(utf8.size());
  for (const char ch : utf8) {
    u8.push_back(static_cast<char8_t>(static_cast<unsigned char>(ch)));
  }
  return std::filesystem::path(std::move(u8));
}

std::string path_to_utf8(const std::filesystem::path& path) {
  const std::u8string u8 = path.u8string();
  std::string out;
  out.reserve(u8.size());
  for (const char8_t ch : u8) {
    out.push_back(static_cast<char>(ch));
  }
  return out;
}

Status atomic_write_file(std::string_view target_utf8_path, std::span<const std::uint8_t> bytes) {
  if (target_utf8_path.empty()) {
    return ErrorCode::invalid_argument;
  }
  const std::filesystem::path target = utf8_to_path(target_utf8_path);
  std::error_code ec;
  if (target.has_parent_path()) {
    std::filesystem::create_directories(target.parent_path(), ec);
    if (ec) {
      return ErrorCode::container_open_failed;
    }
  }

  static std::atomic<std::uint64_t> counter{0};
  const std::uint64_t seq = counter.fetch_add(1, std::memory_order_relaxed);
  const std::string part_str =
      std::string(target_utf8_path) + ".mediaflow." + std::to_string(seq) + ".part";
  const std::filesystem::path part = utf8_to_path(part_str);

  {
    std::ofstream out(part, std::ios::binary | std::ios::trunc);
    if (!out) {
      return ErrorCode::container_open_failed;
    }
    if (!bytes.empty()) {
      out.write(reinterpret_cast<const char*>(bytes.data()),
                static_cast<std::streamsize>(bytes.size()));
    }
    out.flush();
    if (!out.good()) {
      out.close();
      std::filesystem::remove(part, ec);
      return ErrorCode::container_write_failed;
    }
  }

  const Status replaced = atomic_replace_file(part, target);
  if (!replaced.ok()) {
    std::filesystem::remove(part, ec);
    return replaced;
  }
  return {};
}

}  // namespace mediaflow::core
