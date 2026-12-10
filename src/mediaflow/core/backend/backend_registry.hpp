// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 能力查询与后端工厂注册（design：能力查询与后端工厂注册）。
//
// 规则：
// 1. 核心层只认识 Backend 接口与 BackendKind，不依赖任何平台后端类型。
// 2. 平台差异经能力查询暴露，禁止散落的 #ifdef。
// 3. 未注册能力返回明确错误码（not_registered），不得崩溃。
//
// 能力查询（supports/available）在图编译期使用，不在 token 热路径查询。

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mediaflow/core/error.hpp"

namespace mediaflow::core {

enum class BackendKind : std::uint8_t {
  decoder,
  renderer,
  encoder,
  audio_device,
  image_decoder,
  image_encoder,
};

std::string_view backend_kind_name(BackendKind kind) noexcept;

// 平台无关后端基类：核心只持有该接口，具体实现由平台层提供。
class Backend {
 public:
  Backend() = default;
  Backend(const Backend&) = delete;
  Backend& operator=(const Backend&) = delete;

  virtual ~Backend() = default;

  virtual BackendKind kind() const noexcept = 0;
  virtual std::string_view name() const noexcept = 0;
};

// 工厂：创建失败应返回错误码；返回空指针视为 backend_creation_failed。
using BackendFactory = std::function<Expected<std::unique_ptr<Backend>>()>;

struct BackendInfo {
  BackendKind kind;
  std::string name;
};

class BackendRegistry {
 public:
  BackendRegistry() = default;

  BackendRegistry(const BackendRegistry&) = delete;
  BackendRegistry& operator=(const BackendRegistry&) = delete;

  // 注册一个能力 key。重复注册返回 duplicate_registration 且保留原工厂。
  Status register_backend(BackendKind kind, std::string name, BackendFactory factory);

  bool unregister_backend(BackendKind kind, std::string_view name);

  // 能力查询：该能力是否可用。
  bool supports(BackendKind kind, std::string_view name) const;

  // 能力查询：某类后端的全部可用能力（按名称排序）。
  std::vector<BackendInfo> available(BackendKind kind) const;

  // 创建后端实例；未注册返回 not_registered，工厂失败原样传递错误码。
  Expected<std::unique_ptr<Backend>> create(BackendKind kind, std::string_view name) const;

  // 把当前已注册的后端工厂浅拷贝到目标注册表（供 MediaFlowEditor::clone 继承平台能力）。
  void copy_to(BackendRegistry& target) const;

 private:
  using Key = std::pair<BackendKind, std::string>;

  mutable std::mutex mutex_;
  std::map<Key, BackendFactory> factories_;
};

}  // namespace mediaflow::core
