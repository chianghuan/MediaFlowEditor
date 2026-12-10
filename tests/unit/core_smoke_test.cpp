// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/language.hpp"
#include "mediaflow/core/version.hpp"
#include "mediaflow/hal/hal.hpp"
#include "support/test_framework.hpp"

TEST(CoreSmoke, VersionIsReported) {
  EXPECT_FALSE(mediaflow::core::version().empty());
  EXPECT_EQ(mediaflow::core::version(), std::string_view{"0.1.0"});
}

TEST(CoreSmoke, CoroutinePrerequisiteIsAvailable) {
  EXPECT_TRUE(mediaflow::core::kCoroutineAvailable);
}

TEST(CoreSmoke, HalLayerIsReachableFromCoreTarget) {
  EXPECT_EQ(std::string_view{mediaflow::hal::kLayerName}, std::string_view{"hal"});
}
