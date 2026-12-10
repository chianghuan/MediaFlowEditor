// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <memory>

#include "mediaflow/core/runtime/effect_params.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::EffectParams;
using mediaflow::core::EffectParamsVersion;
using mediaflow::core::LayerTransform;

LayerTransform transform_of(double scale, double x, double y) {
  return LayerTransform{scale, scale, x, y};
}

}  // namespace

TEST(EffectParams, FindsEntryByTrackAndClip) {
  EffectParams params;
  params.set(1, 100, transform_of(2.0, 10.0, 20.0));
  params.set(1, 101, transform_of(0.5, 0.0, 0.0));

  EXPECT_EQ(params.size(), static_cast<std::size_t>(2));

  const LayerTransform* first = params.find(1, 100);
  ASSERT_TRUE(first != nullptr);
  EXPECT_NEAR(first->scale_x, 2.0, 1e-9);
  EXPECT_NEAR(first->translate_x, 10.0, 1e-9);
  EXPECT_NEAR(first->translate_y, 20.0, 1e-9);

  // 同一轨道不同片段各自独立。
  const LayerTransform* second = params.find(1, 101);
  ASSERT_TRUE(second != nullptr);
  EXPECT_NEAR(second->scale_x, 0.5, 1e-9);
}

TEST(EffectParams, ReturnsNullForUncoveredKey) {
  EffectParams params;
  params.set(1, 100, transform_of(1.0, 0.0, 0.0));

  EXPECT_TRUE(params.find(2, 100) == nullptr);
  EXPECT_TRUE(params.find(1, 999) == nullptr);
}

TEST(EffectParamsVersion, ReplacesVersionAndKeepsOldSnapshotAlive) {
  EffectParamsVersion version;
  // 未发布：等价于全部单位变换。
  EXPECT_TRUE(version.acquire() == nullptr);

  auto first = std::make_shared<EffectParams>();
  first->set(1, 100, transform_of(2.0, 10.0, 20.0));
  version.publish(first);

  const EffectParamsVersion::Snapshot before = version.acquire();
  ASSERT_TRUE(before != nullptr);
  EXPECT_NEAR(before->find(1, 100)->scale_x, 2.0, 1e-9);

  auto second = std::make_shared<EffectParams>();
  second->set(1, 100, transform_of(0.5, 30.0, 40.0));
  version.publish(second);

  // 新读取拿到新版本；旧快照仍完整可用（在途 token 继续持有它）。
  EXPECT_NEAR(version.acquire()->find(1, 100)->scale_x, 0.5, 1e-9);
  EXPECT_NEAR(before->find(1, 100)->scale_x, 2.0, 1e-9);

  // 发布空版本恢复「无参数」。
  version.publish(nullptr);
  EXPECT_TRUE(version.acquire() == nullptr);
}
