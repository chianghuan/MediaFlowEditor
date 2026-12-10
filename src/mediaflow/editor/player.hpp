// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 播放器：编辑器的薄播控面板（design D4/D7/D8/D9）。
//
// 草稿加载 / 更新、图装配、播放器生命周期全部由 MediaFlowEditor 负责；本类只
// 暴露播控命令与只读快照，宿主经 `editor.player()` 取用。
// 播控方法同步返回：内部把命令交给驱动线程执行并等待结果。
// 调用约定：不得从呈现回调或控制执行器内调用，否则会等待自己。

#include <chrono>
#include <functional>
#include <memory>
#include <mutex>

#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/clock_source.hpp"
#include "mediaflow/core/runtime/transport.hpp"
#include "mediaflow/editor/content.hpp"
#include "mediaflow/editor/present_geometry.hpp"

namespace mediaflow::hal {
class IAudioOutput;
}  // namespace mediaflow::hal

namespace mediaflow::editor {

struct EditorRuntime;
class MediaFlowEditor;
class PlayerGraph;
class VideoSurface;

// 预览目标配置：与 ExportVideoOptions 对称持有输出帧率（有理数）与视口填充模式。
struct PlayerConfig {
  core::RationalFps fps{30, 1};
  FillMode fill_mode = FillMode::aspect_fit;
};

// 预览进度快照：由引擎在状态或播头变化时于内部锁外推送；自然播到片尾保证发出 progress == 1.0。
struct PlayerProgress {
  std::chrono::nanoseconds playhead{0};
  std::chrono::nanoseconds duration{0};
  double progress = 0.0;
  core::TransportState state = core::TransportState::stopped;
};

class MediaFlowPlayer {
 public:
  using ProgressCallback = std::function<void(const PlayerProgress&)>;

  ~MediaFlowPlayer();

  MediaFlowPlayer(const MediaFlowPlayer&) = delete;
  MediaFlowPlayer& operator=(const MediaFlowPlayer&) = delete;

  core::Status play();
  core::Status pause();
  core::Status seek(std::chrono::nanoseconds position);
  core::Status stop();
  core::Status set_loop(bool enabled);

  // 音量与静音控制：影响后续 AudioRequest 的混音增益，不改变播放状态或代次。
  core::Status set_volume(float volume);
  core::Status set_mute(bool mute);

  // 注册或清除进度回调（在内部锁外去重触发，播到片尾自然结束保证发出 progress == 1.0）。
  void set_progress_callback(ProgressCallback callback);

  // 最近一次发布的状态快照（播放头/速率/代次/状态），跨线程只读（非激活态返回冻结快照，永不悬空）。
  core::TransportSnapshot snapshot() const;
  bool loop_enabled() const noexcept;
  std::chrono::nanoseconds duration() const noexcept;
  bool active() const noexcept;

 private:
  friend class MediaFlowEditor;

  class Impl;
  MediaFlowPlayer();
  explicit MediaFlowPlayer(std::unique_ptr<Impl> impl);

  // 由编辑器在附着/切回预览时激活：复用或构建共享图并启动驱动线程，自动恢复门面持久参数与回调。
  core::Status activate(std::shared_ptr<EditorRuntime> runtime, VideoSurface& surface,
                        PlayerContent content, std::shared_ptr<PlayerGraph> shared_graph,
                        hal::IAudioOutput* audio_output = nullptr,
                        std::shared_ptr<VideoSurface> surface_owner = nullptr,
                        std::shared_ptr<hal::IAudioOutput> audio_output_owner = nullptr,
                        std::chrono::milliseconds drain_timeout = std::chrono::milliseconds{2000},
                        std::chrono::milliseconds refresh_timeout = std::chrono::milliseconds{2000});

  // 由编辑器在停止态下按新草稿增量重建；失败时保持旧内容。
  core::Status rebuild(PlayerContent content);

  // 由编辑器在 detach_target / retarget / detach_surface 时调用；
  // preserve_shared_graph=true 时仅卸下预览 Sink 与外部设备，保留热 Reader/Decoder 图供导出复用。
  core::Status shutdown(bool preserve_shared_graph = false);

  mutable std::mutex facade_mutex_;
  std::unique_ptr<Impl> impl_;
  core::TransportSnapshot frozen_snapshot_{};
  std::chrono::nanoseconds frozen_duration_{0};
  ProgressCallback saved_progress_callback_;
  float saved_volume_ = 1.0F;
  bool saved_muted_ = false;
  bool saved_loop_ = false;
};

}  // namespace mediaflow::editor
