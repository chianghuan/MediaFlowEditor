#pragma once

// 播放器：编辑器的薄播控面板（design D4/D7/D8/D9）。
//
// 草稿加载 / 更新、图装配、播放器生命周期全部由 MediaFlowEditor 负责；本类只
// 暴露播控命令与只读快照，宿主经 `editor.player()` 取用。
// 播控方法同步返回：内部把命令交给驱动线程执行并等待结果。
// 调用约定：不得从呈现回调或控制执行器内调用，否则会等待自己。

#include <chrono>
#include <memory>

#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/transport.hpp"
#include "mediaflow/editor/content.hpp"

namespace mediaflow::hal {
class IAudioOutput;
}  // namespace mediaflow::hal

namespace mediaflow::editor {

struct EditorRuntime;
class MediaFlowEditor;
class VideoSurface;

class MediaFlowPlayer {
 public:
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

  // 最近一次发布的状态快照（播放头/速率/代次/状态），跨线程只读。
  core::TransportSnapshot snapshot() const;
  bool loop_enabled() const noexcept;
  std::chrono::nanoseconds duration() const noexcept;

 private:
  friend class MediaFlowEditor;

  class Impl;
  explicit MediaFlowPlayer(std::unique_ptr<Impl> impl);

  // 由编辑器在绑定输出面时调用：编译首张图并启动驱动线程。
  static core::Expected<std::unique_ptr<MediaFlowPlayer>> create(
      std::shared_ptr<EditorRuntime> runtime, VideoSurface& surface, PlayerContent content,
      hal::IAudioOutput* audio_output = nullptr,
      std::shared_ptr<VideoSurface> surface_owner = nullptr,
      std::shared_ptr<hal::IAudioOutput> audio_output_owner = nullptr,
      std::chrono::milliseconds drain_timeout = std::chrono::milliseconds{2000},
      std::chrono::milliseconds refresh_timeout = std::chrono::milliseconds{2000});

  // 由编辑器在停止态下按新草稿增量重建；失败时保持旧内容。
  core::Status rebuild(PlayerContent content);

  // 由编辑器在 detach_surface 时显式调用，返回是否同步排空完成（超时兜底转交后台时返回 timeout）。
  core::Status shutdown();

  std::unique_ptr<Impl> impl_;
};

}  // namespace mediaflow::editor
