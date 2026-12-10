// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/draft/draft_loader.hpp"

// 异常可能被关闭（Android -fno-exceptions）：解析一律走非抛出重载，字段访问
// 全部经过本文件的类型检查助手。
#if !defined(__cpp_exceptions) && !defined(__EXCEPTIONS) && !defined(_CPPUNWIND)
#define JSON_NOEXCEPTION 1
#endif

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace mediaflow::draft {
namespace {

using core::Clip;
using core::ClipId;
using core::ErrorCode;
using core::LayerTransform;
using core::Timestamp;
using nlohmann::json;

struct Canvas {
  std::int64_t width = 0;
  std::int64_t height = 0;
};

// ---------- 字段助手：先检查类型再取值，禁止未检查的 get/at ----------

const json* find_field(const json& object, const char* key) {
  if (!object.is_object()) {
    return nullptr;
  }
  const auto it = object.find(key);
  return it == object.end() ? nullptr : &*it;
}

std::optional<std::int64_t> read_int(const json& object, const char* key) {
  const json* value = find_field(object, key);
  if (value == nullptr) {
    return std::nullopt;
  }
  if (value->is_number_unsigned()) {
    const auto raw = value->get<std::uint64_t>();
    if (raw > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
      return std::nullopt;
    }
    return static_cast<std::int64_t>(raw);
  }
  if (!value->is_number_integer()) {
    return std::nullopt;
  }
  return value->get<std::int64_t>();
}

std::optional<double> read_number(const json& object, const char* key) {
  const json* value = find_field(object, key);
  if (value == nullptr || !value->is_number()) {
    return std::nullopt;
  }
  return value->get<double>();
}

std::optional<std::string> read_string(const json& object, const char* key) {
  const json* value = find_field(object, key);
  if (value == nullptr || !value->is_string()) {
    return std::nullopt;
  }
  return value->get<std::string>();
}

std::optional<bool> read_bool(const json& object, const char* key) {
  const json* value = find_field(object, key);
  if (value == nullptr || !value->is_boolean()) {
    return std::nullopt;
  }
  return value->get<bool>();
}

Timestamp ms_to_ns(std::int64_t ms) noexcept {
  return Timestamp{static_cast<std::int64_t>(ms * 1'000'000)};
}

// FNV-1a 32 位：把生产端的字符串轨道 id 映射为运行时 TrackId。
// 同一字符串在任何加载中得到相同值；结果 0 被跳过（运行时以 0 作缺省）。
TrackId hash_track_id(std::string_view text) noexcept {
  std::uint32_t hash = 2166136261U;
  for (const unsigned char byte : text) {
    hash ^= byte;
    hash *= 16777619U;
  }
  return hash;
}

// ---------- transform 附件 ----------

void read_xy(const json& object, const char* key, double fallback, std::string_view label,
             std::vector<std::string>& warnings, double& x, double& y) {
  const json* value = find_field(object, key);
  if (value == nullptr) {
    x = fallback;
    y = fallback;
    return;
  }
  if (!value->is_object()) {
    warnings.push_back(std::string(label) + ": transform." + key + " must be an object; ignored");
    x = fallback;
    y = fallback;
    return;
  }
  const auto read_component = [&](const char* component, double& out) {
    const json* field = find_field(*value, component);
    if (field == nullptr) {
      out = fallback;
    } else if (field->is_number()) {
      out = field->get<double>();
    } else {
      warnings.push_back(std::string(label) + ": transform." + key + "." + component +
                         " must be a number; using default");
      out = fallback;
    }
  };
  read_component("x", x);
  read_component("y", y);
}

// 把 transform 附件翻译为像素制 LayerTransform：translate 按画布换算，scale 原样。
LayerTransform read_transform(const json& attachment, const Canvas& canvas,
                              std::string_view label, std::vector<std::string>& warnings) {
  LayerTransform transform;
  double translate_x = 0.0;
  double translate_y = 0.0;
  read_xy(attachment, "scale", 1.0, label, warnings, transform.scale_x, transform.scale_y);
  read_xy(attachment, "translate", 0.0, label, warnings, translate_x, translate_y);
  transform.translate_x = translate_x * static_cast<double>(canvas.width);
  transform.translate_y = translate_y * static_cast<double>(canvas.height);
  return transform;
}

// 返回片段唯一一个 transform 附件（没有则 nullopt）。音频片段上的 transform 被忽略。
std::optional<LayerTransform> read_transform_attachment(
    const json& clip_object, TrackKind kind, const Canvas& canvas, std::string_view label,
    std::vector<std::string>& warnings) {
  const json* attachments = find_field(clip_object, "attachments");
  if (attachments == nullptr) {
    return std::nullopt;
  }
  if (!attachments->is_array()) {
    warnings.push_back(std::string(label) + ": attachments must be an array; ignored");
    return std::nullopt;
  }

  std::optional<LayerTransform> result;
  for (std::size_t index = 0; index < attachments->size(); ++index) {
    const json& attachment = (*attachments)[index];
    const auto type = attachment.is_object() ? read_string(attachment, "type") : std::nullopt;
    if (!type) {
      warnings.push_back(std::string(label) + ": attachment #" + std::to_string(index) +
                         " has no type; ignored");
      continue;
    }
    if (*type != "transform") {
      warnings.push_back(std::string(label) + ": unknown attachment '" + *type + "' ignored");
      continue;
    }
    if (kind == TrackKind::audio) {
      warnings.push_back(std::string(label) + ": transform on audio clip ignored");
      continue;
    }
    if (result) {
      warnings.push_back(std::string(label) + ": duplicate transform attachment ignored");
      continue;
    }
    result = read_transform(attachment, canvas, label, warnings);
  }
  return result;
}

// ---------- 片段翻译 ----------

void load_clip(const json& clip_object, std::size_t index, TrackId track,
               std::string_view track_id, TrackKind kind, float track_volume, bool track_muted,
               const Canvas& canvas, const std::unordered_map<std::string, SourceId>& assets,
               LoadResult& result, ClipId& next_clip_id) {
  const std::string label =
      "track '" + std::string(track_id) + "' clip #" + std::to_string(index);

  if (!clip_object.is_object()) {
    result.warnings.push_back(label + ": not an object; skipped");
    return;
  }

  // type 必须与所属轨道一致；视频轨同时允许 "video" 与 "image" 静态图片片段。
  const auto type = read_string(clip_object, "type");
  const bool is_image = (kind == TrackKind::video && type && std::string_view(*type) == "image");
  const bool valid_type =
      type && ((kind == TrackKind::video &&
                (std::string_view(*type) == "video" || std::string_view(*type) == "image")) ||
               (kind == TrackKind::audio && std::string_view(*type) == "audio"));
  if (!valid_type) {
    result.warnings.push_back(label + ": missing or mismatched type; skipped");
    return;
  }

  // 素材引用必须在成功打开的素材表中；打不开不丢片段，标记离线保留时间线窗口。
  const auto asset_id = read_string(clip_object, "asset");
  if (!asset_id) {
    result.warnings.push_back(label + ": missing asset; skipped");
    return;
  }
  const auto asset_it = assets.find(*asset_id);
  const bool offline = asset_it == assets.end();
  if (offline) {
    result.warnings.push_back(label + ": asset '" + *asset_id +
                              "' is unavailable; clip kept offline");
  }

  // 时间线窗口：[start, end)。
  const json* timeline_object = find_field(clip_object, "timeline");
  if (timeline_object == nullptr || !timeline_object->is_object()) {
    result.warnings.push_back(label + ": timeline must be an object; skipped");
    return;
  }
  const auto start = read_int(*timeline_object, "start");
  const auto end = read_int(*timeline_object, "end");
  if (!start || !end) {
    result.warnings.push_back(label + ": timeline.start/end must be integers; skipped");
    return;
  }
  if (*start < 0) {
    result.warnings.push_back(label + ": timeline.start < 0; skipped");
    return;
  }
  if (*end <= *start) {
    result.warnings.push_back(label + ": timeline.end <= timeline.start; skipped");
    return;
  }

  // 源区间：静态图片无需 source 字段，直接以时间线窗口作为区间；音视频必须提供 source.in/out。
  std::int64_t source_begin = 0;
  std::int64_t source_end = *end - *start;
  if (!is_image) {
    const json* source_object = find_field(clip_object, "source");
    if (source_object == nullptr || !source_object->is_object()) {
      result.warnings.push_back(label + ": source must be an object; skipped");
      return;
    }
    const auto in = read_int(*source_object, "in");
    const auto out = read_int(*source_object, "out");
    if (!in || !out) {
      result.warnings.push_back(label + ": source.in/out must be integers; skipped");
      return;
    }
    if (*in == *out) {
      result.warnings.push_back(label + ": source.in == source.out; skipped");
      return;
    }
    source_begin = *in;
    source_end = *out;
    if (source_begin > source_end) {
      std::swap(source_begin, source_end);
      result.warnings.push_back(label + ": source.in > source.out; swapped");
    }
  }

  bool reversed = false;
  if (!is_image && find_field(clip_object, "reverse") != nullptr) {
    const auto value = read_bool(clip_object, "reverse");
    if (value) {
      reversed = *value;
    } else {
      result.warnings.push_back(label + ": reverse must be boolean; using false");
    }
  }

  double speed = 1.0;
  if (!is_image && find_field(clip_object, "speed") != nullptr) {
    const auto value = read_number(clip_object, "speed");
    if (!value) {
      result.warnings.push_back(label + ": speed must be a number; using 1.0");
    } else if (*value <= 0.0) {
      result.warnings.push_back(label + ": speed <= 0; using 1.0");
    } else {
      speed = *value;
    }
  }

  std::uint32_t layer = 0;
  if (find_field(clip_object, "layer") != nullptr) {
    const auto value = read_int(clip_object, "layer");
    if (!value || *value < 0 ||
        static_cast<std::uint64_t>(*value) > std::numeric_limits<std::uint32_t>::max()) {
      result.warnings.push_back(label + ": layer must be a non-negative integer; using 0");
    } else {
      layer = static_cast<std::uint32_t>(*value);
    }
  }

  const auto transform =
      read_transform_attachment(clip_object, kind, canvas, label, result.warnings);

  // 速度优先：草稿 speed 原样保留；片段时长取时间线窗口，源区间另一端按
  // 「窗口 × 速度」推导。窗口与源区间不一致时，实际播多播少由解码层按素材边界收敛。
  const Timestamp window_ns = ms_to_ns(*end - *start);
  const double span_value = static_cast<double>(window_ns.count()) * speed;
  if (!(span_value >= 1.0) ||
      span_value > static_cast<double>(std::numeric_limits<std::int64_t>::max())) {
    result.warnings.push_back(label + ": timeline window is too short for the given speed; skipped");
    return;
  }
  const auto span_ns = static_cast<std::int64_t>(std::llround(span_value));

  const Timestamp source_start = ms_to_ns(reversed ? source_end : source_begin);
  const Timestamp source_in = source_start;
  const Timestamp source_out =
      Timestamp{source_start.count() + (reversed ? -span_ns : span_ns)};

  float volume = 1.0F;
  if (const json* vol_field = find_field(clip_object, "volume"); vol_field != nullptr) {
    if (vol_field->is_number()) {
      const double raw = vol_field->get<double>();
      if (!std::isfinite(raw) || raw <= 0.0) {
        volume = 0.0F;
      } else {
        volume = static_cast<float>(raw);
      }
    } else {
      result.warnings.push_back(label + ": volume must be a number; using default 1.0");
    }
  }
  if (const json* mute_field = find_field(clip_object, "mute"); mute_field != nullptr) {
    if (mute_field->is_boolean()) {
      if (mute_field->get<bool>()) {
        volume = 0.0F;
      }
    } else {
      result.warnings.push_back(label + ": mute must be a boolean; ignored");
    }
  }

  if (track_muted) {
    volume = 0.0F;
  } else {
    volume *= track_volume;
  }

  Timestamp fade_in{0};
  if (const json* field = find_field(clip_object, "fade_in"); field != nullptr) {
    const auto ms = read_int(clip_object, "fade_in");
    if (ms && *ms >= 0) {
      fade_in = ms_to_ns(*ms);
    } else {
      result.warnings.push_back(label + ": fade_in must be a non-negative integer; ignored");
    }
  }
  Timestamp fade_out{0};
  if (const json* field = find_field(clip_object, "fade_out"); field != nullptr) {
    const auto ms = read_int(clip_object, "fade_out");
    if (ms && *ms >= 0) {
      fade_out = ms_to_ns(*ms);
    } else {
      result.warnings.push_back(label + ": fade_out must be a non-negative integer; ignored");
    }
  }

  Clip clip;
  clip.id = next_clip_id;
  clip.track = track;
  clip.source = offline ? SourceId{0} : asset_it->second;
  clip.layer = layer;
  clip.timeline_start = ms_to_ns(*start);
  clip.source_in = source_in;
  clip.source_out = source_out;
  clip.speed = speed;
  clip.reversed = reversed;
  clip.volume = is_image ? 0.0F : volume;
  clip.fade_in = is_image ? Timestamp{0} : fade_in;
  clip.fade_out = is_image ? Timestamp{0} : fade_out;
  clip.offline = offline;
  clip.is_image = is_image;

  const core::Status added = result.timeline.add_clip(clip);
  if (!added.ok()) {
    result.warnings.push_back(label + ": timeline rejected clip; skipped");
    return;
  }

  if (transform) {
    result.effect_params.set(track, clip.id, *transform);
  }
  ++next_clip_id;
}

// ---------- 素材与轨道 ----------

void load_assets(const json& root, const PathResolver& paths, AssetOpener& opener,
                 LoadResult& result) {
  const json* assets = find_field(root, "assets");
  if (assets == nullptr) {
    result.warnings.push_back("assets missing; treated as empty");
    return;
  }
  if (!assets->is_array()) {
    result.warnings.push_back("assets must be an array; treated as empty");
    return;
  }

  for (std::size_t index = 0; index < assets->size(); ++index) {
    const json& asset = (*assets)[index];
    const std::string label = "asset #" + std::to_string(index);
    if (!asset.is_object()) {
      result.warnings.push_back(label + ": not an object; skipped");
      continue;
    }
    const auto id = read_string(asset, "id");
    if (!id || id->empty()) {
      result.warnings.push_back(label + ": missing or empty id; skipped");
      continue;
    }
    if (result.assets.count(*id) != 0) {
      result.warnings.push_back("asset '" + *id + "': duplicate id; skipped");
      continue;
    }
    const auto path = read_string(asset, "path");
    if (!path) {
      result.warnings.push_back("asset '" + *id + "': missing or invalid path; skipped");
      continue;
    }
    const auto resolved = paths.resolve(*path);
    if (!resolved) {
      result.warnings.push_back("asset '" + *id + "': path must be a relative POSIX path");
      continue;
    }
    const auto opened = opener.open(*id, resolved.value());
    if (!opened) {
      result.warnings.push_back("asset '" + *id + "': cannot open '" + resolved.value() + "'");
      continue;
    }
    result.assets.emplace(*id, opened.value());
  }
}

struct TrackSpec {
  std::string id;
  TrackKind kind = TrackKind::video;
  float volume = 1.0F;
  bool muted = false;
  const json* clips = nullptr;
};

// 为字符串轨道 id 分配稳定 TrackId：先按 id 字典序排序再探测冲突，
// 使结果只取决于 id 集合，与 tracks[] 数组顺序无关。
std::unordered_map<std::string, TrackId> assign_track_ids(
    const std::vector<TrackSpec>& specs) {
  std::vector<std::string> ids;
  ids.reserve(specs.size());
  for (const TrackSpec& spec : specs) {
    ids.push_back(spec.id);
  }
  std::sort(ids.begin(), ids.end());

  std::unordered_set<TrackId> used;
  std::unordered_map<std::string, TrackId> assigned;
  assigned.reserve(ids.size());
  for (const std::string& id : ids) {
    TrackId value = hash_track_id(id);
    while (value == 0 || used.count(value) != 0) {
      ++value;
    }
    used.insert(value);
    assigned.emplace(id, value);
  }
  return assigned;
}

void load_tracks(const json& root, const Canvas& canvas, LoadResult& result) {
  const json* tracks = find_field(root, "tracks");
  if (tracks == nullptr || !tracks->is_array()) {
    return;  // 调用方已在结构检查中拒绝。
  }

  std::vector<TrackSpec> specs;
  specs.reserve(tracks->size());
  std::unordered_set<std::string> seen;
  for (std::size_t index = 0; index < tracks->size(); ++index) {
    const json& track = (*tracks)[index];
    const std::string label = "track #" + std::to_string(index);
    if (!track.is_object()) {
      result.warnings.push_back(label + ": not an object; skipped");
      continue;
    }
    const auto id = read_string(track, "id");
    if (!id || id->empty()) {
      result.warnings.push_back(label + ": missing or empty id; skipped");
      continue;
    }
    if (!seen.insert(*id).second) {
      result.warnings.push_back("track '" + *id + "': duplicate id; skipped");
      continue;
    }
    const auto kind = read_string(track, "kind");
    TrackSpec spec;
    spec.id = *id;
    if (kind && *kind == "video") {
      spec.kind = TrackKind::video;
    } else if (kind && *kind == "audio") {
      spec.kind = TrackKind::audio;
    } else {
      result.warnings.push_back("track '" + *id + "': unknown kind; skipped");
      continue;
    }
    if (const json* vol_field = find_field(track, "volume"); vol_field != nullptr) {
      if (vol_field->is_number()) {
        const double raw = vol_field->get<double>();
        spec.volume = (!std::isfinite(raw) || raw <= 0.0) ? 0.0F : static_cast<float>(raw);
      } else {
        result.warnings.push_back("track '" + *id + "': volume must be a number; using 1.0");
      }
    }
    if (const json* mute_field = find_field(track, "mute"); mute_field != nullptr) {
      if (mute_field->is_boolean()) {
        spec.muted = mute_field->get<bool>();
      } else {
        result.warnings.push_back("track '" + *id + "': mute must be a boolean; ignored");
      }
    }
    spec.clips = find_field(track, "clips");
    specs.push_back(std::move(spec));
  }

  const std::unordered_map<std::string, TrackId> assigned = assign_track_ids(specs);

  ClipId next_clip_id = 1;
  for (const TrackSpec& spec : specs) {
    const TrackId track = assigned.at(spec.id);
    result.track_ids.emplace(spec.id, track);
    result.track_kinds.emplace(track, spec.kind);
    // tracks[] 原顺序即界面回显顺序，不排序。
    result.track_order.push_back(track);

    if (spec.clips == nullptr) {
      continue;
    }
    if (!spec.clips->is_array()) {
      result.warnings.push_back("track '" + spec.id + "': clips must be an array; ignored");
      continue;
    }
    for (std::size_t index = 0; index < spec.clips->size(); ++index) {
      load_clip((*spec.clips)[index], index, track, spec.id, spec.kind, spec.volume, spec.muted,
                canvas, result.assets, result, next_clip_id);
    }
  }
}

void check_version(const json& root, LoadResult& result) {
  if (find_field(root, "version") == nullptr) {
    result.warnings.push_back("version missing; assuming 1");
    return;
  }
  const auto version = read_int(root, "version");
  if (!version) {
    result.warnings.push_back("version must be an integer; assuming 1");
    return;
  }
  if (*version > 1) {
    result.warnings.push_back("draft version " + std::to_string(*version) +
                              " is newer than supported version 1; loading anyway");
  } else if (*version < 1) {
    result.warnings.push_back("draft version " + std::to_string(*version) +
                              " is invalid; assuming 1");
  }
}

}  // namespace

Expected<LoadResult> load_draft(std::string_view text, const PathResolver& paths,
                                AssetOpener& opener) {
  const json root = json::parse(text.begin(), text.end(), nullptr, false);
  if (root.is_discarded() || !root.is_object()) {
    return ErrorCode::invalid_argument;
  }

  const json* canvas_object = find_field(root, "canvas");
  if (canvas_object == nullptr || !canvas_object->is_object()) {
    return ErrorCode::invalid_argument;
  }
  const auto width = read_int(*canvas_object, "width");
  const auto height = read_int(*canvas_object, "height");
  if (!width || !height || *width <= 0 || *height <= 0) {
    return ErrorCode::invalid_argument;
  }

  const json* tracks = find_field(root, "tracks");
  if (tracks == nullptr || !tracks->is_array()) {
    return ErrorCode::invalid_argument;
  }

  LoadResult result;
  check_version(root, result);
  result.canvas_width = static_cast<std::uint32_t>(*width);
  result.canvas_height = static_cast<std::uint32_t>(*height);

  Canvas canvas;
  canvas.width = *width;
  canvas.height = *height;

  load_assets(root, paths, opener, result);
  load_tracks(root, canvas, result);
  return Expected<LoadResult>(std::move(result));
}

}  // namespace mediaflow::draft
