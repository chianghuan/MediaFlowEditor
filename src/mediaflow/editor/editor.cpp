// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/editor/editor.hpp"

#include <algorithm>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "mediaflow/draft/draft_loader.hpp"
#include "mediaflow/draft/draft_path.hpp"
#include "mediaflow/editor/editor_runtime.hpp"
#include "mediaflow/editor/exporter.hpp"
#include "mediaflow/editor/grabber.hpp"
#include "mediaflow/editor/player.hpp"
#include "mediaflow/editor/player_graph.hpp"
#include "mediaflow/editor/surface.hpp"
#include "mediaflow/platform/common/cpu_renderer.hpp"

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

// 可切换底层渲染代理：使 VideoPipeline 内的渲染求值器始终绑定稳定地址，
// 预览态可透明委托给外部 VideoSurface::renderer()，切离预览（Export）时无缝切回内置离屏
// DesktopCpuRenderer，彻底消除外部 Surface 销毁后的悬空风险且无需重建解码与合成链。
class MediaFlowEditor::RendererProxy final : public hal::IRenderer {
 public:
  class ContextProxy final : public hal::IGpuContext {
   public:
    explicit ContextProxy(RendererProxy& owner) noexcept : owner_(owner) {}

    core::SerialExecutor& executor() noexcept override { return owner_.active().context().executor(); }

    core::FrameBufferPool& texture_pool(const hal::TextureDescriptor& descriptor) override {
      return owner_.active().context().texture_pool(descriptor);
    }

    Expected<hal::ImportedTexture> import_texture(const hal::ExternalTexture& external) override {
      return owner_.active().context().import_texture(external);
    }

   private:
    RendererProxy& owner_;
  };

  // 合成能力同样需要拦截：切换外部/内部渲染器时要重放缓存的输出配置。
  class CompositorProxy final : public hal::ICompositorRenderer {
   public:
    explicit CompositorProxy(RendererProxy& owner) noexcept : owner_(owner) {}

    hal::RendererCapabilities query_capabilities() const noexcept override {
      return owner_.active().compositor_renderer()->query_capabilities();
    }

    Status configure(const hal::RendererConfig& config) override {
      owner_.last_config_ = config;
      owner_.has_config_ = true;
      return owner_.active().compositor_renderer()->configure(config);
    }

    core::Task<Expected<hal::RenderResult>> render(const hal::RenderRequest& request,
                                                   const core::VideoToken& token) override {
      return owner_.active().compositor_renderer()->render(request, token);
    }

    std::chrono::nanoseconds latency() const noexcept override {
      return owner_.active().compositor_renderer()->latency();
    }

   private:
    RendererProxy& owner_;
  };

  RendererProxy() : context_proxy_(*this), compositor_proxy_(*this) {}

  void bind_external(hal::IRenderer* external) noexcept {
    external_ = external;
    // 切换目标渲染器时若已有缓存配置，立即同步配置以保证首次渲染即处于 configured 态。
    if (has_config_) {
      static_cast<void>(active().compositor_renderer()->configure(last_config_));
    }
  }

  void bind_internal() noexcept {
    external_ = nullptr;
    if (has_config_) {
      static_cast<void>(internal_.compositor_renderer()->configure(last_config_));
    }
  }

  void release_internal_resources() noexcept { internal_.release_resources(); }

  hal::IGpuContext& context() noexcept override { return context_proxy_; }

  hal::ICompositorRenderer* compositor_renderer() noexcept override { return &compositor_proxy_; }

  hal::IColorConvertRenderer* color_convert_renderer() noexcept override {
    return active().color_convert_renderer();
  }

 private:
  hal::IRenderer& active() noexcept {
    if (external_ != nullptr) {
      return *external_;
    }
    return internal_;
  }
  const hal::IRenderer& active() const noexcept {
    if (external_ != nullptr) {
      return *external_;
    }
    return internal_;
  }

  platform::common::DesktopCpuRenderer internal_;
  hal::IRenderer* external_ = nullptr;
  ContextProxy context_proxy_;
  CompositorProxy compositor_proxy_;
  hal::RendererConfig last_config_{};
  bool has_config_ = false;
};

MediaFlowEditor::MediaFlowEditor(EditorConfig config)
    : config_(std::move(config)),
      runtime_(std::make_shared<EditorRuntime>()),
      renderer_proxy_(std::make_shared<RendererProxy>()),
      player_(std::unique_ptr<MediaFlowPlayer>(new MediaFlowPlayer())),
      exporter_(std::unique_ptr<MediaFlowExporter>(new MediaFlowExporter())),
      grabber_(std::unique_ptr<MediaFlowGrabber>(new MediaFlowGrabber())) {
  runtime_->decode_session_soft_limit = config_.decode_session_soft_limit;
}

Expected<std::unique_ptr<MediaFlowEditor>> MediaFlowEditor::create(EditorConfig config) {
  if (config.asset_opener == nullptr) {
    return ErrorCode::invalid_argument;
  }
  auto editor = std::unique_ptr<MediaFlowEditor>(new MediaFlowEditor(std::move(config)));
  return editor;
}

MediaFlowEditor::~MediaFlowEditor() { static_cast<void>(release_resources()); }

Expected<std::unique_ptr<MediaFlowEditor>> MediaFlowEditor::clone() const {
  auto copy = std::unique_ptr<MediaFlowEditor>(new MediaFlowEditor(config_));
  copy->content_ = content_;
  copy->warnings_ = warnings_;
  copy->track_order_ = track_order_;
  copy->loaded_ = loaded_;
  copy->runtime_->metrics = runtime_->metrics;
  copy->runtime_->decode_session_soft_limit = runtime_->decode_session_soft_limit;
  runtime_->backends.copy_to(copy->runtime_->backends);
  if (core::EffectParamsVersion::Snapshot snap = runtime_->params.acquire()) {
    auto cloned_params = std::make_shared<core::EffectParams>(*snap);
    copy->runtime_->params.publish(std::move(cloned_params));
  }
  return copy;
}

Status MediaFlowEditor::load(std::string_view json) {
  if (target_ == EditorTarget::exporter && exporter_->running()) {
    return ErrorCode::invalid_argument;
  }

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
  if (target_ == EditorTarget::player) {
    if (const Status rebuilt = player_->rebuild(next); !rebuilt.ok()) {
      return rebuilt;
    }
  } else if (shared_graph_) {
    // 处于空闲或已停导出态但保留了热图：增量编译更新共享图。
    if (!shared_graph_->compile(next).ok()) {
      return ErrorCode::invalid_argument;
    }
  }

  content_ = std::move(next);
  track_order_ = std::move(result.track_order);
  warnings_ = std::move(result.warnings);
  loaded_ = true;

  auto params = std::make_shared<core::EffectParams>(std::move(result.effect_params));
  runtime_->params.publish(std::move(params));
  if (target_ == EditorTarget::grabber) {
    grabber_->update_content(content_);
  }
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

Status MediaFlowEditor::ensure_shared_graph(VideoSurface* surface, bool need_audio) {
  if (surface != nullptr) {
    renderer_proxy_->bind_external(&surface->renderer());
  } else {
    renderer_proxy_->bind_internal();
  }

  const bool has_audio_clips = !content_.audio_timeline().clips().empty();
  const bool want_audio = need_audio || has_audio_clips;

  if (shared_graph_ && want_audio && !shared_graph_has_audio_) {
    // 之前以无音频方式建图，但新形态需要音频图：先拆旧图释放各阶段缓存纹理，再清理内置渲染器池。
    shared_graph_->shutdown();
    shared_graph_.reset();
    renderer_proxy_->release_internal_resources();
    shared_graph_has_audio_ = false;
  }

  if (!shared_graph_) {
    shared_graph_ = std::make_shared<PlayerGraph>(*runtime_, *renderer_proxy_, surface, want_audio,
                                                  AudioPipelineConfig{}, renderer_proxy_);
    shared_graph_has_audio_ = want_audio;
    if (!shared_graph_->compile(content_).ok()) {
      shared_graph_->shutdown();
      shared_graph_.reset();
      shared_graph_has_audio_ = false;
      return ErrorCode::invalid_argument;
    }
  }
  return {};
}

Status MediaFlowEditor::attach_player_impl(VideoSurface& surface, hal::IAudioOutput* audio_output,
                                           std::shared_ptr<VideoSurface> surface_owner,
                                           std::shared_ptr<hal::IAudioOutput> audio_output_owner,
                                           PlayerConfig config, bool restore_bookmark) {
  if (!loaded_) {
    return ErrorCode::not_ready;
  }
  if (target_ != EditorTarget::none || !config.fps.valid()) {
    return ErrorCode::invalid_argument;
  }

  runtime_->clock.set_fps(config.fps);
  surface.set_fill_mode(config.fill_mode);

  const bool need_audio = (audio_output != nullptr);
  if (const Status graph_ok = ensure_shared_graph(&surface, need_audio); !graph_ok.ok()) {
    return graph_ok;
  }

  const Status activated =
      player_->activate(runtime_, surface, content_, shared_graph_, audio_output,
                        std::move(surface_owner), std::move(audio_output_owner),
                        config_.drain_timeout, config_.refresh_timeout);
  if (!activated.ok()) {
    return activated;
  }
  target_ = EditorTarget::player;

  if (restore_bookmark && has_preview_bookmark_) {
    // 即使原书签在 0ms，也必须显式 seek 复位经 Exporter/Grabber 移动过的共享源游标并刷新首帧。
    const std::chrono::nanoseconds clamped =
        std::clamp(preview_bookmark_playhead_, std::chrono::nanoseconds::zero(), content_.duration);
    static_cast<void>(player_->seek(clamped));
  }
  return {};
}

Status MediaFlowEditor::attach_surface(VideoSurface& surface, hal::IAudioOutput* audio_output,
                                       PlayerConfig config) {
  return attach_player_impl(surface, audio_output, nullptr, nullptr, config,
                            /*restore_bookmark=*/false);
}

Status MediaFlowEditor::attach_surface(std::shared_ptr<VideoSurface> surface,
                                       std::shared_ptr<hal::IAudioOutput> audio_output,
                                       PlayerConfig config) {
  if (surface == nullptr) {
    return ErrorCode::invalid_argument;
  }
  VideoSurface& surface_ref = *surface;
  hal::IAudioOutput* audio_ptr = audio_output.get();
  return attach_player_impl(surface_ref, audio_ptr, std::move(surface), std::move(audio_output),
                            config, /*restore_bookmark=*/false);
}

Status MediaFlowEditor::attach_exporter(ExportConfig config) {
  if (!loaded_) {
    return ErrorCode::not_ready;
  }
  if (target_ != EditorTarget::none) {
    return ErrorCode::invalid_argument;
  }
  if (config.video.enabled && !config.video.fps.valid()) {
    return ErrorCode::invalid_argument;
  }
  if (config.video.enabled) {
    runtime_->clock.set_fps(config.video.fps);
  }

  const bool need_audio = config.audio.enabled && !content_.audio_timeline().clips().empty();
  if (const Status graph_ok = ensure_shared_graph(/*surface=*/nullptr, need_audio);
      !graph_ok.ok()) {
    return graph_ok;
  }

  ++retarget_epoch_;
  const Status activated =
      exporter_->activate(runtime_, shared_graph_, content_, std::move(config), retarget_epoch_);
  if (!activated.ok()) {
    return activated;
  }
  target_ = EditorTarget::exporter;
  return {};
}

Status MediaFlowEditor::attach_grabber(GrabberConfig config) {
  if (!loaded_) {
    return ErrorCode::not_ready;
  }
  if (target_ != EditorTarget::none) {
    return ErrorCode::invalid_argument;
  }

  if (const Status graph_ok = ensure_shared_graph(/*surface=*/nullptr, /*need_audio=*/false);
      !graph_ok.ok()) {
    return graph_ok;
  }

  ++retarget_epoch_;
  const Status activated =
      grabber_->activate(runtime_, shared_graph_, content_, std::move(config), retarget_epoch_);
  if (!activated.ok()) {
    return activated;
  }
  target_ = EditorTarget::grabber;
  return {};
}

Status MediaFlowEditor::detach_target() {
  if (target_ == EditorTarget::none) {
    return {};
  }
  if (target_ == EditorTarget::player) {
    preview_bookmark_playhead_ = player_->snapshot().playhead;
    has_preview_bookmark_ = true;
    const bool gpu_graph = (renderer_proxy_->color_convert_renderer() != nullptr);
    const Status st = player_->shutdown(/*preserve_shared_graph=*/!gpu_graph);
    if (gpu_graph) {
      shared_graph_.reset();
      shared_graph_has_audio_ = false;
    }
    renderer_proxy_->bind_internal();
    target_ = EditorTarget::none;
    return st;
  }
  if (target_ == EditorTarget::grabber) {
    const Status st = grabber_->deactivate();
    if (!st.ok()) {
      return st;
    }
    target_ = EditorTarget::none;
    return {};
  }
  // EditorTarget::exporter
  const Status st = exporter_->deactivate();
  if (!st.ok()) {
    return st;
  }
  target_ = EditorTarget::none;
  return {};
}

Status MediaFlowEditor::release_resources() {
  Status status{};
  if (target_ == EditorTarget::player) {
    status = player_->shutdown(/*preserve_shared_graph=*/false);
    target_ = EditorTarget::none;
  } else if (target_ == EditorTarget::exporter) {
    if (exporter_->running()) {
      static_cast<void>(exporter_->cancel());
    }
    status = exporter_->deactivate();
    target_ = EditorTarget::none;
  } else if (target_ == EditorTarget::grabber) {
    status = grabber_->deactivate();
    target_ = EditorTarget::none;
  }
  if (status.error() == ErrorCode::timeout) {
    // 在途协程已转交后台收尸线程：绝不在调用线程强拆共享图或改写渲染代理，仅交出本侧引用。
    shared_graph_.reset();
    shared_graph_has_audio_ = false;
    renderer_proxy_ = std::make_shared<RendererProxy>();
    return status;
  }
  // 先拆共享图，使图内阶段（如 ImageSourceStage 缓存）先把纹理句柄归还给存活的渲染器池，
  // 随后再清理内置渲染器纹理池。
  if (shared_graph_) {
    shared_graph_->shutdown();
    shared_graph_.reset();
  }
  renderer_proxy_->bind_internal();
  renderer_proxy_->release_internal_resources();
  shared_graph_has_audio_ = false;
  return status;
}

Status MediaFlowEditor::detach_surface() {
  if (target_ != EditorTarget::player) {
    return {};
  }
  return release_resources();
}

Status MediaFlowEditor::retarget_to_exporter(ExportConfig config) {
  if (!loaded_) {
    return ErrorCode::not_ready;
  }
  if (target_ == EditorTarget::exporter && exporter_->running()) {
    return ErrorCode::invalid_argument;
  }
  if (target_ != EditorTarget::none) {
    if (const Status detached = detach_target(); !detached.ok()) {
      return detached;
    }
  }
  return attach_exporter(std::move(config));
}

Status MediaFlowEditor::retarget_to_grabber(GrabberConfig config) {
  if (!loaded_) {
    return ErrorCode::not_ready;
  }
  if (target_ == EditorTarget::exporter && exporter_->running()) {
    return ErrorCode::invalid_argument;
  }
  if (target_ != EditorTarget::none) {
    if (const Status detached = detach_target(); !detached.ok()) {
      return detached;
    }
  }
  return attach_grabber(std::move(config));
}

Status MediaFlowEditor::retarget_to_player(VideoSurface& surface, hal::IAudioOutput* audio_output,
                                           PlayerConfig config) {
  if (!loaded_) {
    return ErrorCode::not_ready;
  }
  if (target_ == EditorTarget::exporter && exporter_->running()) {
    return ErrorCode::invalid_argument;
  }
  if (target_ != EditorTarget::none) {
    if (const Status detached = detach_target(); !detached.ok()) {
      return detached;
    }
  }
  return attach_player_impl(surface, audio_output, nullptr, nullptr, config,
                            /*restore_bookmark=*/true);
}

Status MediaFlowEditor::retarget_to_player(std::shared_ptr<VideoSurface> surface,
                                           std::shared_ptr<hal::IAudioOutput> audio_output,
                                           PlayerConfig config) {
  if (!loaded_) {
    return ErrorCode::not_ready;
  }
  if (surface == nullptr) {
    return ErrorCode::invalid_argument;
  }
  if (target_ == EditorTarget::exporter && exporter_->running()) {
    return ErrorCode::invalid_argument;
  }
  if (target_ != EditorTarget::none) {
    if (const Status detached = detach_target(); !detached.ok()) {
      return detached;
    }
  }
  VideoSurface& surface_ref = *surface;
  hal::IAudioOutput* audio_ptr = audio_output.get();
  return attach_player_impl(surface_ref, audio_ptr, std::move(surface), std::move(audio_output),
                            config, /*restore_bookmark=*/true);
}

}  // namespace mediaflow::editor
