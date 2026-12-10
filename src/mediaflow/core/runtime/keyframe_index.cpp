// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/runtime/keyframe_index.hpp"

#include <algorithm>
#include <utility>

namespace mediaflow::core {

void KeyframeIndex::clear() noexcept { keyframes_.clear(); }

bool KeyframeIndex::empty() const noexcept { return keyframes_.empty(); }

std::size_t KeyframeIndex::size() const noexcept { return keyframes_.size(); }

bool KeyframeIndex::add(Keyframe keyframe) {
  if (!keyframes_.empty() && keyframe.pts <= keyframes_.back().pts) {
    return false;
  }
  keyframes_.push_back(keyframe);
  return true;
}

void KeyframeIndex::assign(std::vector<Keyframe> keyframes) {
  std::stable_sort(keyframes.begin(), keyframes.end(),
                   [](const Keyframe& lhs, const Keyframe& rhs) { return lhs.pts < rhs.pts; });

  // 相同 PTS 只保留首次出现项：不依赖排序实现，结果可复现。
  std::vector<Keyframe> unique;
  unique.reserve(keyframes.size());
  for (const Keyframe& keyframe : keyframes) {
    if (unique.empty() || keyframe.pts != unique.back().pts) {
      unique.push_back(keyframe);
    }
  }
  keyframes_ = std::move(unique);
}

std::optional<Keyframe> KeyframeIndex::at_or_before(std::chrono::nanoseconds pts) const {
  const auto it = std::upper_bound(
      keyframes_.begin(), keyframes_.end(), pts,
      [](std::chrono::nanoseconds target, const Keyframe& keyframe) {
        return target < keyframe.pts;
      });
  if (it == keyframes_.begin()) {
    return std::nullopt;
  }
  return *(it - 1);
}

std::optional<Keyframe> KeyframeIndex::first_after(std::chrono::nanoseconds pts) const {
  const auto it = std::upper_bound(
      keyframes_.begin(), keyframes_.end(), pts,
      [](std::chrono::nanoseconds target, const Keyframe& keyframe) {
        return target < keyframe.pts;
      });
  if (it == keyframes_.end()) {
    return std::nullopt;
  }
  return *it;
}

std::optional<Keyframe> KeyframeIndex::nearest(std::chrono::nanoseconds pts) const {
  if (keyframes_.empty()) {
    return std::nullopt;
  }

  const auto it = std::lower_bound(
      keyframes_.begin(), keyframes_.end(), pts,
      [](const Keyframe& keyframe, std::chrono::nanoseconds target) {
        return keyframe.pts < target;
      });
  if (it == keyframes_.begin()) {
    return *it;
  }
  if (it == keyframes_.end()) {
    return keyframes_.back();
  }

  const Keyframe& after = *it;
  const Keyframe& before = *(it - 1);
  const std::chrono::nanoseconds before_distance = pts - before.pts;
  const std::chrono::nanoseconds after_distance = after.pts - pts;
  // 等距取更早的一项，避免相同输入产生不同选择。
  return after_distance < before_distance ? after : before;
}

}  // namespace mediaflow::core
