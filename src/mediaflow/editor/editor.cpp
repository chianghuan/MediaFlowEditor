#include "mediaflow/editor/editor.hpp"

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "mediaflow/draft/draft_loader.hpp"
#include "mediaflow/draft/draft_path.hpp"
#include "mediaflow/editor/editor_runtime.hpp"
#include "mediaflow/editor/player.hpp"
#include "mediaflow/editor/surface.hpp"

namespace mediaflow::editor {
namespace {

using core::ErrorCode;
using core::Expected;
using core::SourceId;
using core::Status;

// 把宿主打开器包一层：草稿层只需要 SourceId，编辑器还需要 SourceId -> 路径，
// 供轨道工厂创建各自独占的读取源。
class PathRecordingOpener final : public draft::AssetOpener {
 public:
  explicit PathRecordingOpener(draft::AssetOpener& host) : host_(host) {}

  Expected<SourceId> open(std::string_view asset_id, std::string_view path) override {
    Expected<SourceId> opened = host_.open(asset_id, path);
    if (!opened) {
      return opened.error();
    }
    sources_[opened.value()] = SourceEntry{std::string(path)};
    return opened;
  }

  SourceTable take_sources() { return std::move(sources_); }

 private:
  draft::AssetOpener& host_;
  SourceTable sources_;
};

}  // namespace

MediaFlowEditor::MediaFlowEditor(EditorConfig config)
    : config_(std::move(config)), runtime_(std::make_shared<EditorRuntime>()) {}

Expected<std::unique_ptr<MediaFlowEditor>> MediaFlowEditor::create(EditorConfig config) {
  if (config.asset_opener == nullptr) {
    return ErrorCode::invalid_argument;
  }
  auto editor = std::unique_ptr<MediaFlowEditor>(new MediaFlowEditor(std::move(config)));
  return editor;
}

MediaFlowEditor::~MediaFlowEditor() { static_cast<void>(detach_surface()); }

Status MediaFlowEditor::load(std::string_view json) {
  draft::PathResolver paths(config_.resource_root);
  PathRecordingOpener opener(*config_.asset_opener);
  Expected<draft::LoadResult> loaded = draft::load_draft(json, paths, opener);
  if (!loaded) {
    // 结构错误：此前加载的画布、时间线与参数一律保持原状。
    return loaded.error();
  }

  draft::LoadResult& result = loaded.value();
  PlayerContent next;
  next.timeline = std::move(result.timeline);
  next.sources = opener.take_sources();
  next.track_kinds.reserve(result.track_kinds.size());
  for (const auto& [track, kind] : result.track_kinds) {
    next.track_kinds.emplace(track, kind == draft::TrackKind::audio ? TrackKind::audio
                                                                    : TrackKind::video);
  }
  next.canvas_width = result.canvas_width;
  next.canvas_height = result.canvas_height;
  next.duration = next.timeline.duration();

  // 播放中不接受新内容；rebuild 自身也会拒绝并保持旧图。
  if (player_ != nullptr) {
    if (const Status rebuilt = player_->rebuild(next); !rebuilt.ok()) {
      return rebuilt;
    }
  }

  content_ = std::move(next);
  track_order_ = std::move(result.track_order);
  warnings_ = std::move(result.warnings);
  loaded_ = true;

  auto params = std::make_shared<core::EffectParams>(std::move(result.effect_params));
  runtime_->params.publish(std::move(params));
  return {};
}

core::EffectParamsVersion& MediaFlowEditor::effect_params() noexcept { return runtime_->params; }

const core::EffectParamsVersion& MediaFlowEditor::effect_params() const noexcept {
  return runtime_->params;
}

void MediaFlowEditor::set_metrics(core::Metrics* metrics) noexcept {
  runtime_->metrics = metrics;
}

core::BackendRegistry& MediaFlowEditor::backends() noexcept { return runtime_->backends; }

const core::BackendRegistry& MediaFlowEditor::backends() const noexcept {
  return runtime_->backends;
}

Status MediaFlowEditor::attach_surface(VideoSurface& surface, hal::IAudioOutput* audio_output,
                                       PlayerConfig config) {
  if (!loaded_) {
    return ErrorCode::not_ready;
  }
  if (player_ != nullptr || !config.fps.valid()) {
    return ErrorCode::invalid_argument;
  }

  runtime_->clock.set_fps(config.fps);
  surface.set_fill_mode(config.fill_mode);
  Expected<std::unique_ptr<MediaFlowPlayer>> created = MediaFlowPlayer::create(
      runtime_, surface, content_, audio_output, nullptr, nullptr, config_.drain_timeout,
      config_.refresh_timeout);
  if (!created) {
    return created.error();
  }
  player_ = std::move(created).value();
  return {};
}

Status MediaFlowEditor::attach_surface(std::shared_ptr<VideoSurface> surface,
                                       std::shared_ptr<hal::IAudioOutput> audio_output,
                                       PlayerConfig config) {
  if (!loaded_) {
    return ErrorCode::not_ready;
  }
  if (player_ != nullptr || surface == nullptr || !config.fps.valid()) {
    return ErrorCode::invalid_argument;
  }

  runtime_->clock.set_fps(config.fps);
  surface->set_fill_mode(config.fill_mode);
  VideoSurface& surface_ref = *surface;
  hal::IAudioOutput* audio_ptr = audio_output.get();
  Expected<std::unique_ptr<MediaFlowPlayer>> created = MediaFlowPlayer::create(
      runtime_, surface_ref, content_, audio_ptr, std::move(surface), std::move(audio_output),
      config_.drain_timeout, config_.refresh_timeout);
  if (!created) {
    return created.error();
  }
  player_ = std::move(created).value();
  return {};
}

Status MediaFlowEditor::detach_surface() {
  if (player_ == nullptr) {
    return {};
  }
  // 先显式执行安全停机并取回排空结果（超时转交后台收尸时返回 timeout），再释放面板对象。
  const Status status = player_->shutdown();
  player_.reset();
  return status;
}

}  // namespace mediaflow::editor
