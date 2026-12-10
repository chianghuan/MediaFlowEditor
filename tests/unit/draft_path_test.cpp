// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <string>

#include "mediaflow/draft/draft_path.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::ErrorCode;
using mediaflow::draft::PathResolver;

}  // namespace

TEST(DraftPath, ResolvesRelativePathUnderBase) {
  const PathResolver resolver("/project");

  const auto resolved = resolver.resolve("media/a.mp4");
  ASSERT_TRUE(resolved.has_value());
  EXPECT_EQ(resolved.value(), std::string("/project/media/a.mp4"));
}

TEST(DraftPath, DoesNotDuplicateTrailingSeparator) {
  const PathResolver resolver("/project/");

  const auto resolved = resolver.resolve("media/a.mp4");
  ASSERT_TRUE(resolved.has_value());
  EXPECT_EQ(resolved.value(), std::string("/project/media/a.mp4"));
}

TEST(DraftPath, RejectsDriveLetter) {
  const PathResolver resolver("/project");

  const auto resolved = resolver.resolve("C:\\media\\a.mp4");
  EXPECT_FALSE(resolved.has_value());
  EXPECT_EQ(resolved.error(), ErrorCode::invalid_argument);
}

TEST(DraftPath, RejectsAbsolutePath) {
  const PathResolver resolver("/project");

  const auto resolved = resolver.resolve("/abs/a.mp4");
  EXPECT_FALSE(resolved.has_value());
  EXPECT_EQ(resolved.error(), ErrorCode::invalid_argument);
}

TEST(DraftPath, RejectsBackslashSeparator) {
  const PathResolver resolver("/project");

  const auto resolved = resolver.resolve("media\\a.mp4");
  EXPECT_FALSE(resolved.has_value());
  EXPECT_EQ(resolved.error(), ErrorCode::invalid_argument);
}

TEST(DraftPath, RejectsEmptyPath) {
  const PathResolver resolver("/project");

  const auto resolved = resolver.resolve("");
  EXPECT_FALSE(resolved.has_value());
  EXPECT_EQ(resolved.error(), ErrorCode::invalid_argument);
}
