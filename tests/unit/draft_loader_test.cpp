#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>

#include "mediaflow/draft/draft_loader.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::ErrorCode;
using mediaflow::core::Expected;
using mediaflow::core::SourceId;
using mediaflow::draft::AssetOpener;
using mediaflow::draft::LoadResult;
using mediaflow::draft::PathResolver;
using mediaflow::draft::TrackKind;

// 宿主打开器的假实现：按路径模拟探测失败，其余素材返回固定 SourceId。
class FakeOpener final : public AssetOpener {
 public:
  Expected<SourceId> open(std::string_view asset_id, std::string_view path) override {
    last_path.assign(path);
    if (path.find("missing") != std::string_view::npos) {
      return ErrorCode::container_open_failed;
    }
    if (asset_id == "a1") {
      return SourceId{11};
    }
    if (asset_id == "a2") {
      return SourceId{22};
    }
    return SourceId{99};
  }

  std::string last_path;
};

bool has_warning(const LoadResult& result, std::string_view needle) {
  for (const std::string& warning : result.warnings) {
    if (warning.find(needle) != std::string::npos) {
      return true;
    }
  }
  return false;
}

struct Fixture {
  PathResolver paths{"/project"};
  FakeOpener opener;
};

constexpr std::string_view kMinimalDraft = R"json({
  "version": 1,
  "canvas": {"width": 1280, "height": 720},
  "assets": [{"id": "a1", "path": "media/a.mp4"}],
  "tracks": [
    {"id": "t1", "kind": "video", "clips": [
      {"type": "video", "asset": "a1", "layer": 2,
       "timeline": {"start": 0, "end": 3000},
       "source": {"in": 0, "out": 3000}}
    ]}
  ]
})json";

}  // namespace

TEST(DraftLoader, LoadsMinimalDraft) {
  Fixture fixture;
  const auto loaded = mediaflow::draft::load_draft(kMinimalDraft, fixture.paths, fixture.opener);
  ASSERT_TRUE(loaded.has_value());
  const LoadResult& result = loaded.value();

  ASSERT_EQ(result.timeline.clips().size(), static_cast<std::size_t>(1));
  const mediaflow::core::Clip& clip = result.timeline.clips().front();
  EXPECT_EQ(clip.track, result.track_ids.at("t1"));
  EXPECT_EQ(clip.source, SourceId{11});
  EXPECT_EQ(clip.layer, static_cast<std::uint32_t>(2));
  EXPECT_EQ(clip.timeline_start.count(), static_cast<std::int64_t>(0));
  EXPECT_EQ(clip.source_in.count(), static_cast<std::int64_t>(0));
  EXPECT_EQ(clip.source_out.count(), static_cast<std::int64_t>(3'000'000'000));
  EXPECT_EQ(clip.speed, 1.0);
  EXPECT_FALSE(clip.reversed);

  EXPECT_EQ(result.assets.at("a1"), SourceId{11});
  EXPECT_EQ(result.track_kinds.at(clip.track), TrackKind::video);
  ASSERT_EQ(result.track_order.size(), static_cast<std::size_t>(1));
  EXPECT_EQ(result.track_order.front(), clip.track);
  EXPECT_EQ(fixture.opener.last_path, std::string("/project/media/a.mp4"));
}

TEST(DraftLoader, RejectsBrokenStructure) {
  Fixture fixture;

  const auto not_json = mediaflow::draft::load_draft("{ not json", fixture.paths, fixture.opener);
  EXPECT_FALSE(not_json.has_value());
  EXPECT_EQ(not_json.error(), ErrorCode::invalid_argument);

  const auto missing_tracks =
      mediaflow::draft::load_draft(R"json({"canvas": {"width": 10, "height": 10}})json",
                                   fixture.paths, fixture.opener);
  EXPECT_FALSE(missing_tracks.has_value());
  EXPECT_EQ(missing_tracks.error(), ErrorCode::invalid_argument);

  const auto missing_canvas =
      mediaflow::draft::load_draft(R"json({"tracks": []})json", fixture.paths, fixture.opener);
  EXPECT_FALSE(missing_canvas.has_value());
  EXPECT_EQ(missing_canvas.error(), ErrorCode::invalid_argument);

  const auto bad_canvas = mediaflow::draft::load_draft(
      R"json({"canvas": {"width": 0, "height": 10}, "tracks": []})json", fixture.paths,
      fixture.opener);
  EXPECT_FALSE(bad_canvas.has_value());
  EXPECT_EQ(bad_canvas.error(), ErrorCode::invalid_argument);
}

TEST(DraftLoader, IgnoresMistypedOptionalFields) {
  Fixture fixture;
  constexpr std::string_view draft = R"json({
    "version": "one",
    "canvas": {"width": 1280, "height": 720},
    "assets": [{"id": "a1", "path": "media/a.mp4"}],
    "tracks": [
      {"id": "t1", "kind": "video", "clips": [
        {"type": "video", "asset": "a1", "layer": "top", "speed": "fast",
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 0, "out": 1000}}
      ]}
    ]
  })json";

  const auto loaded = mediaflow::draft::load_draft(draft, fixture.paths, fixture.opener);
  ASSERT_TRUE(loaded.has_value());
  const LoadResult& result = loaded.value();

  ASSERT_EQ(result.timeline.clips().size(), static_cast<std::size_t>(1));
  const mediaflow::core::Clip& clip = result.timeline.clips().front();
  EXPECT_EQ(clip.layer, static_cast<std::uint32_t>(0));
  EXPECT_EQ(clip.speed, 1.0);
  EXPECT_TRUE(has_warning(result, "version must be an integer"));
  EXPECT_TRUE(has_warning(result, "layer must be a non-negative integer"));
  EXPECT_TRUE(has_warning(result, "speed must be a number"));
}

TEST(DraftLoader, SkipsZeroLengthClipsAndWindows) {
  Fixture fixture;
  constexpr std::string_view draft = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": [{"id": "a1", "path": "media/a.mp4"}],
    "tracks": [
      {"id": "t1", "kind": "video", "clips": [
        {"type": "video", "asset": "a1",
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 500, "out": 500}},
        {"type": "video", "asset": "a1",
         "timeline": {"start": 1000, "end": 1000},
         "source": {"in": 0, "out": 1000}},
        {"type": "video", "asset": "a1",
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 0, "out": 1000}}
      ]}
    ]
  })json";

  const auto loaded = mediaflow::draft::load_draft(draft, fixture.paths, fixture.opener);
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(loaded.value().timeline.clips().size(), static_cast<std::size_t>(1));
  EXPECT_TRUE(has_warning(loaded.value(), "source.in == source.out"));
  EXPECT_TRUE(has_warning(loaded.value(), "timeline.end <= timeline.start"));
}

TEST(DraftLoader, NormalizesSpeedAndSwapsReversedSourceRange) {
  Fixture fixture;
  constexpr std::string_view draft = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": [{"id": "a1", "path": "media/a.mp4"}],
    "tracks": [
      {"id": "t1", "kind": "video", "clips": [
        {"type": "video", "asset": "a1", "speed": 0,
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 2000, "out": 0}}
      ]}
    ]
  })json";

  const auto loaded = mediaflow::draft::load_draft(draft, fixture.paths, fixture.opener);
  ASSERT_TRUE(loaded.has_value());
  const LoadResult& result = loaded.value();
  ASSERT_EQ(result.timeline.clips().size(), static_cast<std::size_t>(1));

  const mediaflow::core::Clip& clip = result.timeline.clips().front();
  // in > out 被交换；speed<=0 归一化为 1.0；源区间另一端由窗口推导（1000ms × 1.0）。
  EXPECT_EQ(clip.source_in.count(), static_cast<std::int64_t>(0));
  EXPECT_EQ(clip.source_out.count(), static_cast<std::int64_t>(1'000'000'000));
  EXPECT_FALSE(clip.reversed);
  EXPECT_EQ(clip.speed, 1.0);
  EXPECT_TRUE(has_warning(result, "source.in > source.out"));
  EXPECT_TRUE(has_warning(result, "speed <= 0"));
}

TEST(DraftLoader, KeepsSpeedAndDerivesSourceSpanFromWindow) {
  Fixture fixture;

  // 正向：窗口 1000ms、速度 2.0 —— 源区间终点被推导为 2000ms（播少）。
  constexpr std::string_view forward = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": [{"id": "a1", "path": "media/a.mp4"}],
    "tracks": [
      {"id": "t1", "kind": "video", "clips": [
        {"type": "video", "asset": "a1", "speed": 2,
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 0, "out": 5000}}
      ]}
    ]
  })json";

  const auto loaded = mediaflow::draft::load_draft(forward, fixture.paths, fixture.opener);
  ASSERT_TRUE(loaded.has_value());
  ASSERT_EQ(loaded.value().timeline.clips().size(), static_cast<std::size_t>(1));
  const mediaflow::core::Clip& clip = loaded.value().timeline.clips().front();
  EXPECT_EQ(clip.speed, 2.0);
  EXPECT_EQ(clip.source_in.count(), static_cast<std::int64_t>(0));
  EXPECT_EQ(clip.source_out.count(), static_cast<std::int64_t>(2'000'000'000));
  EXPECT_EQ(mediaflow::core::clip_duration(clip).count(),
            static_cast<std::int64_t>(1'000'000'000));

  // 倒放：从 source.out 起反向播放，窗口 1000ms、速度 2.0 —— 终点推导为 1000ms。
  constexpr std::string_view reverse = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": [{"id": "a1", "path": "media/a.mp4"}],
    "tracks": [
      {"id": "t1", "kind": "video", "clips": [
        {"type": "video", "asset": "a1", "speed": 2, "reverse": true,
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 0, "out": 3000}}
      ]}
    ]
  })json";

  const auto reversed = mediaflow::draft::load_draft(reverse, fixture.paths, fixture.opener);
  ASSERT_TRUE(reversed.has_value());
  ASSERT_EQ(reversed.value().timeline.clips().size(), static_cast<std::size_t>(1));
  const mediaflow::core::Clip& reversed_clip = reversed.value().timeline.clips().front();
  EXPECT_EQ(reversed_clip.speed, 2.0);
  EXPECT_TRUE(reversed_clip.reversed);
  EXPECT_EQ(reversed_clip.source_in.count(), static_cast<std::int64_t>(3'000'000'000));
  EXPECT_EQ(reversed_clip.source_out.count(), static_cast<std::int64_t>(1'000'000'000));
  EXPECT_EQ(mediaflow::core::clip_duration(reversed_clip).count(),
            static_cast<std::int64_t>(1'000'000'000));
}

TEST(DraftLoader, TranslatesReverseAndMilliseconds) {
  Fixture fixture;
  constexpr std::string_view draft = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": [{"id": "a1", "path": "media/a.mp4"}],
    "tracks": [
      {"id": "t1", "kind": "video", "clips": [
        {"type": "video", "asset": "a1", "reverse": true,
         "timeline": {"start": 1234, "end": 4234},
         "source": {"in": 0, "out": 3000}}
      ]}
    ]
  })json";

  const auto loaded = mediaflow::draft::load_draft(draft, fixture.paths, fixture.opener);
  ASSERT_TRUE(loaded.has_value());
  const LoadResult& result = loaded.value();
  ASSERT_EQ(result.timeline.clips().size(), static_cast<std::size_t>(1));

  const mediaflow::core::Clip& clip = result.timeline.clips().front();
  EXPECT_EQ(clip.timeline_start.count(), static_cast<std::int64_t>(1'234'000'000));
  EXPECT_EQ(clip.source_in.count(), static_cast<std::int64_t>(3'000'000'000));
  EXPECT_EQ(clip.source_out.count(), static_cast<std::int64_t>(0));
  EXPECT_TRUE(clip.reversed);
  EXPECT_EQ(clip.speed, 1.0);
}

TEST(DraftLoader, PreservesTrackOrderAndAssignsStableIds) {
  Fixture fixture;
  constexpr std::string_view draft = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": [],
    "tracks": [
      {"id": "t2", "kind": "video"},
      {"id": "t1", "kind": "video"},
      {"id": "t3", "kind": "audio"}
    ]
  })json";

  const auto loaded = mediaflow::draft::load_draft(draft, fixture.paths, fixture.opener);
  ASSERT_TRUE(loaded.has_value());
  const LoadResult& result = loaded.value();

  ASSERT_EQ(result.track_order.size(), static_cast<std::size_t>(3));
  EXPECT_EQ(result.track_order[0], result.track_ids.at("t2"));
  EXPECT_EQ(result.track_order[1], result.track_ids.at("t1"));
  EXPECT_EQ(result.track_order[2], result.track_ids.at("t3"));
  EXPECT_EQ(result.track_kinds.at(result.track_ids.at("t3")), TrackKind::audio);
  EXPECT_TRUE(has_warning(result, "audio pipeline is not connected"));

  // 同一份草稿再次加载得到相同 id（与数组顺序无关的确定性映射）。
  const auto again = mediaflow::draft::load_draft(draft, fixture.paths, fixture.opener);
  ASSERT_TRUE(again.has_value());
  for (const auto& [draft_id, track] : result.track_ids) {
    EXPECT_EQ(again.value().track_ids.at(draft_id), track);
  }
}

TEST(DraftLoader, TranslatesTransformAttachment) {
  Fixture fixture;
  constexpr std::string_view draft = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": [{"id": "a1", "path": "media/a.mp4"}],
    "tracks": [
      {"id": "t1", "kind": "video", "clips": [
        {"type": "video", "asset": "a1",
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 0, "out": 1000},
         "attachments": [
           {"type": "transform",
            "scale": {"x": 0.5, "y": 0.5},
            "translate": {"x": 0.5, "y": 0}}
         ]}
      ]}
    ]
  })json";

  const auto loaded = mediaflow::draft::load_draft(draft, fixture.paths, fixture.opener);
  ASSERT_TRUE(loaded.has_value());
  const LoadResult& result = loaded.value();
  ASSERT_EQ(result.timeline.clips().size(), static_cast<std::size_t>(1));

  const mediaflow::core::Clip& clip = result.timeline.clips().front();
  const mediaflow::core::LayerTransform* transform =
      result.effect_params.find(clip.track, clip.id);
  ASSERT_TRUE(transform != nullptr);
  EXPECT_NEAR(transform->translate_x, 640.0, 1e-9);
  EXPECT_NEAR(transform->translate_y, 0.0, 1e-9);
  EXPECT_NEAR(transform->scale_x, 0.5, 1e-9);
  EXPECT_NEAR(transform->scale_y, 0.5, 1e-9);
}

TEST(DraftLoader, IgnoresUnknownAttachmentAndKeepsClip) {
  Fixture fixture;
  constexpr std::string_view draft = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": [{"id": "a1", "path": "media/a.mp4"}],
    "tracks": [
      {"id": "t1", "kind": "video", "clips": [
        {"type": "video", "asset": "a1",
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 0, "out": 1000},
         "attachments": [{"type": "blur"}]}
      ]}
    ]
  })json";

  const auto loaded = mediaflow::draft::load_draft(draft, fixture.paths, fixture.opener);
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(loaded.value().timeline.clips().size(), static_cast<std::size_t>(1));
  EXPECT_TRUE(has_warning(loaded.value(), "unknown attachment 'blur'"));
  EXPECT_EQ(loaded.value().effect_params.size(), static_cast<std::size_t>(0));
}

TEST(DraftLoader, KeepsClipOfflineWhenAssetCannotBeOpened) {
  Fixture fixture;
  constexpr std::string_view draft = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": [{"id": "a9", "path": "media/missing.mp4"}],
    "tracks": [
      {"id": "t1", "kind": "video", "clips": [
        {"type": "video", "asset": "a9",
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 0, "out": 1000}}
      ]}
    ]
  })json";

  const auto loaded = mediaflow::draft::load_draft(draft, fixture.paths, fixture.opener);
  ASSERT_TRUE(loaded.has_value());
  // 片段保留在时间线上，时长不因素材缺失而归零。
  ASSERT_EQ(loaded.value().timeline.clips().size(), static_cast<std::size_t>(1));
  EXPECT_TRUE(loaded.value().timeline.clips().front().offline);
  EXPECT_EQ(loaded.value().timeline.duration().count(), static_cast<std::int64_t>(1'000'000'000));
  EXPECT_EQ(loaded.value().assets.size(), static_cast<std::size_t>(0));
  EXPECT_TRUE(has_warning(loaded.value(), "cannot open"));
  EXPECT_TRUE(has_warning(loaded.value(), "kept offline"));
  EXPECT_EQ(mediaflow::core::resolve_clip_requests(loaded.value().timeline,
                                                  std::chrono::milliseconds{500})
                .size(),
            static_cast<std::size_t>(0));
}

TEST(DraftLoader, SkipsClipTypeMismatchAndRejectsInvalidPaths) {
  Fixture fixture;
  constexpr std::string_view draft = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": [
      {"id": "a1", "path": "C:\\media\\a.mp4"},
      {"id": "a2", "path": "media/a.mp4"}
    ],
    "tracks": [
      {"id": "t1", "kind": "audio", "clips": [
        {"type": "video", "asset": "a2",
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 0, "out": 1000}}
      ]}
    ]
  })json";

  const auto loaded = mediaflow::draft::load_draft(draft, fixture.paths, fixture.opener);
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(loaded.value().timeline.clips().size(), static_cast<std::size_t>(0));
  EXPECT_EQ(loaded.value().assets.count("a1"), static_cast<std::size_t>(0));
  EXPECT_TRUE(has_warning(loaded.value(), "must be a relative POSIX path"));
  EXPECT_TRUE(has_warning(loaded.value(), "missing or mismatched type"));
}

TEST(DraftLoader, ParsesAudioClipsWithoutAddingThemToTimeline) {
  Fixture fixture;
  constexpr std::string_view draft = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": [{"id": "a1", "path": "media/a.mp4"}, {"id": "a2", "path": "media/b.m4a"}],
    "tracks": [
      {"id": "t1", "kind": "video", "clips": [
        {"type": "video", "asset": "a1",
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 0, "out": 1000}}
      ]},
      {"id": "t2", "kind": "audio", "clips": [
        {"type": "audio", "asset": "a2",
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 0, "out": 1000},
         "attachments": [{"type": "transform", "scale": {"x": 2, "y": 2}}]}
      ]}
    ]
  })json";

  const auto loaded = mediaflow::draft::load_draft(draft, fixture.paths, fixture.opener);
  ASSERT_TRUE(loaded.has_value());
  const LoadResult& result = loaded.value();

  EXPECT_EQ(result.timeline.clips().size(), static_cast<std::size_t>(1));
  ASSERT_EQ(result.track_order.size(), static_cast<std::size_t>(2));
  EXPECT_EQ(result.track_kinds.at(result.track_ids.at("t2")), TrackKind::audio);
  EXPECT_TRUE(has_warning(result, "audio pipeline is not connected"));
  EXPECT_TRUE(has_warning(result, "transform on audio clip ignored"));
}

TEST(DraftLoader, KeepsHalfOpenClipBoundaries) {
  Fixture fixture;
  constexpr std::string_view draft = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": [{"id": "a1", "path": "media/a.mp4"}],
    "tracks": [
      {"id": "t1", "kind": "video", "clips": [
        {"type": "video", "asset": "a1",
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 0, "out": 1000}},
        {"type": "video", "asset": "a1",
         "timeline": {"start": 1000, "end": 2000},
         "source": {"in": 1000, "out": 2000}}
      ]}
    ]
  })json";

  const auto loaded = mediaflow::draft::load_draft(draft, fixture.paths, fixture.opener);
  ASSERT_TRUE(loaded.has_value());
  const LoadResult& result = loaded.value();
  ASSERT_EQ(result.timeline.clips().size(), static_cast<std::size_t>(2));

  const auto track = result.track_ids.at("t1");
  const auto before = result.timeline.query_track(track, std::chrono::nanoseconds{999'999'999});
  ASSERT_EQ(before.clips.size(), static_cast<std::size_t>(1));
  EXPECT_EQ(before.clips.front().clip->source_in.count(), static_cast<std::int64_t>(0));

  const auto at_boundary =
      result.timeline.query_track(track, std::chrono::nanoseconds{1'000'000'000});
  ASSERT_EQ(at_boundary.clips.size(), static_cast<std::size_t>(1));
  EXPECT_EQ(at_boundary.clips.front().clip->source_in.count(),
            static_cast<std::int64_t>(1'000'000'000));
}

TEST(DraftLoader, SmokeThreeSecondDraftWithTwoVideoTracks) {
  Fixture fixture;
  constexpr std::string_view draft = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": [
      {"id": "a1", "path": "media/main.mp4"},
      {"id": "a2", "path": "media/pip.mp4"},
      {"id": "a3", "path": "media/music.m4a"}
    ],
    "tracks": [
      {"id": "v-overlay", "kind": "video", "clips": [
        {"type": "video", "asset": "a2", "layer": 1, "reverse": true,
         "timeline": {"start": 0, "end": 3000},
         "source": {"in": 0, "out": 3000},
         "attachments": [{"type": "transform",
                          "scale": {"x": 0.5, "y": 0.5},
                          "translate": {"x": 0.5, "y": 0}}]}
      ]},
      {"id": "v-main", "kind": "video", "clips": [
        {"type": "video", "asset": "a1", "layer": 0,
         "timeline": {"start": 0, "end": 3000},
         "source": {"in": 0, "out": 3000}}
      ]},
      {"id": "a-music", "kind": "audio", "clips": [
        {"type": "audio", "asset": "a3",
         "timeline": {"start": 0, "end": 3000},
         "source": {"in": 0, "out": 3000}}
      ]}
    ]
  })json";

  const auto loaded = mediaflow::draft::load_draft(draft, fixture.paths, fixture.opener);
  ASSERT_TRUE(loaded.has_value());
  const LoadResult& result = loaded.value();

  // 三条轨道、顺序与草稿一致，其中一条是音频。
  ASSERT_EQ(result.track_order.size(), static_cast<std::size_t>(3));
  EXPECT_EQ(result.track_order[0], result.track_ids.at("v-overlay"));
  EXPECT_EQ(result.track_order[1], result.track_ids.at("v-main"));
  EXPECT_EQ(result.track_order[2], result.track_ids.at("a-music"));
  EXPECT_EQ(result.track_kinds.at(result.track_ids.at("a-music")), TrackKind::audio);

  // 两条视频轨各一个片段，音频片段不进入时间线。
  ASSERT_EQ(result.timeline.clips().size(), static_cast<std::size_t>(2));
  EXPECT_EQ(result.timeline.duration().count(), static_cast<std::int64_t>(3'000'000'000));
  EXPECT_TRUE(has_warning(result, "audio pipeline is not connected"));

  const auto overlay_track = result.track_ids.at("v-overlay");
  bool found_reversed = false;
  for (const mediaflow::core::Clip& clip : result.timeline.clips()) {
    if (clip.track != overlay_track) {
      continue;
    }
    found_reversed = true;
    EXPECT_TRUE(clip.reversed);
    EXPECT_EQ(clip.source_in.count(), static_cast<std::int64_t>(3'000'000'000));
    EXPECT_EQ(clip.source_out.count(), static_cast<std::int64_t>(0));
    EXPECT_EQ(clip.layer, static_cast<std::uint32_t>(1));

    const mediaflow::core::LayerTransform* transform =
        result.effect_params.find(clip.track, clip.id);
    ASSERT_TRUE(transform != nullptr);
    EXPECT_NEAR(transform->translate_x, 640.0, 1e-9);
    EXPECT_NEAR(transform->translate_y, 0.0, 1e-9);
    EXPECT_NEAR(transform->scale_x, 0.5, 1e-9);
  }
  EXPECT_TRUE(found_reversed);
}
