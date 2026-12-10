// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <string>
#include <string_view>

#include "mediaflow/draft/draft_asset.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::ErrorCode;
using mediaflow::core::Expected;
using mediaflow::core::SourceId;
using mediaflow::draft::AssetOpener;

// 假实现：按 id 模拟宿主探测结果，并记录加载器传入的参数。
class FakeAssetOpener final : public AssetOpener {
 public:
  Expected<SourceId> open(std::string_view asset_id, std::string_view path) override {
    ++calls;
    last_asset_id.assign(asset_id);
    last_path.assign(path);
    if (asset_id == "missing") {
      return ErrorCode::container_open_failed;
    }
    return SourceId{42};
  }

  int calls = 0;
  std::string last_asset_id;
  std::string last_path;
};

}  // namespace

TEST(DraftAsset, OpensAssetThroughInjectedOpener) {
  FakeAssetOpener opener;

  const auto opened = opener.open("a1", "/project/media/a.mp4");
  ASSERT_TRUE(opened.has_value());
  EXPECT_EQ(opened.value(), SourceId{42});
  EXPECT_EQ(opener.calls, 1);
  EXPECT_EQ(opener.last_asset_id, std::string("a1"));
  EXPECT_EQ(opener.last_path, std::string("/project/media/a.mp4"));
}

TEST(DraftAsset, ReportsOpenFailureWithoutThrowing) {
  FakeAssetOpener opener;

  const auto opened = opener.open("missing", "/project/media/none.mp4");
  EXPECT_FALSE(opened.has_value());
  EXPECT_EQ(opened.error(), ErrorCode::container_open_failed);
}
