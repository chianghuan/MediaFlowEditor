// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/backend/backend_registry.hpp"

#include <utility>

namespace mediaflow::core {

std::string_view backend_kind_name(BackendKind kind) noexcept {
  switch (kind) {
    case BackendKind::decoder:
      return "decoder";
    case BackendKind::renderer:
      return "renderer";
    case BackendKind::encoder:
      return "encoder";
    case BackendKind::audio_device:
      return "audio_device";
    case BackendKind::image_decoder:
      return "image_decoder";
    case BackendKind::image_encoder:
      return "image_encoder";
  }
  return "unknown";
}

Status BackendRegistry::register_backend(BackendKind kind, std::string name,
                                         BackendFactory factory) {
  if (name.empty() || !factory) {
    return ErrorCode::invalid_argument;
  }

  std::lock_guard<std::mutex> lock(mutex_);
  auto result = factories_.emplace(Key{kind, std::move(name)}, std::move(factory));
  if (!result.second) {
    return ErrorCode::duplicate_registration;
  }
  return {};
}

bool BackendRegistry::unregister_backend(BackendKind kind, std::string_view name) {
  std::lock_guard<std::mutex> lock(mutex_);
  return factories_.erase(Key{kind, std::string(name)}) > 0;
}

bool BackendRegistry::supports(BackendKind kind, std::string_view name) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return factories_.find(Key{kind, std::string(name)}) != factories_.end();
}

std::vector<BackendInfo> BackendRegistry::available(BackendKind kind) const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<BackendInfo> result;
  for (const auto& entry : factories_) {
    if (entry.first.first == kind) {
      result.push_back(BackendInfo{kind, entry.first.second});
    }
  }
  return result;
}

Expected<std::unique_ptr<Backend>> BackendRegistry::create(BackendKind kind,
                                                           std::string_view name) const {
  BackendFactory factory;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto iterator = factories_.find(Key{kind, std::string(name)});
    if (iterator == factories_.end()) {
      return ErrorCode::not_registered;
    }
    factory = iterator->second;
  }

  // 工厂可能在创建期间回调注册表，因此锁外调用。
  Expected<std::unique_ptr<Backend>> backend = factory();
  if (!backend.has_value()) {
    return backend.error();
  }
  if (!backend.value()) {
    return ErrorCode::backend_creation_failed;
  }
  return backend;
}

void BackendRegistry::copy_to(BackendRegistry& target) const {
  if (&target == this) {
    return;
  }
  std::map<Key, BackendFactory> snapshot;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    snapshot = factories_;
  }
  std::lock_guard<std::mutex> dst_lock(target.mutex_);
  for (const auto& [key, factory] : snapshot) {
    target.factories_.try_emplace(key, factory);
  }
}

}  // namespace mediaflow::core
