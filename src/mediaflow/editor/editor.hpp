#pragma once

// 编辑器总对象（design D1/D8）。
//
// 编辑器是宿主的主要操作对象：持有环境（执行器绑定、帧率、参数版本）与已加载
// 内容，负责草稿的加载/更新以及播放器生命周期；播放器只是附着在编辑器上的薄
// 播控面板，经 `player()` 访问。
//
// 线程契约：`load` / `attach_surface` / `detach_surface` 属于控制面调用，不得
// 在呈现回调内执行；只读访问器与播控面板可在任意线程调用。

#include <cassert>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "mediaflow/core/backend/backend_registry.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/effect_params.hpp"
#include "mediaflow/core/runtime/request.hpp"
#include "mediaflow/core/trace/metrics.hpp"
#include "mediaflow/draft/draft_asset.hpp"
#include "mediaflow/editor/content.hpp"
#include "mediaflow/editor/player.hpp"

namespace mediaflow::hal {
class IAudioOutput;
}  // namespace mediaflow::hal

namespace mediaflow::editor {

struct EditorRuntime;
class MediaFlowPlayer;
class VideoSurface;

struct EditorConfig {
  // 资源根目录：草稿里的相对路径一律拼接到它下面。
  std::string resource_root;
  // 宿主提供的素材打开能力；必须非空，且存活期不短于编辑器。
  draft::AssetOpener* asset_opener = nullptr;
  // 停播、Seek、重建与析构时的在途排空超时上限；<= 0 时回落到默认值 2000ms。
  std::chrono::milliseconds drain_timeout{2000};
  // 暂停态单帧刷新的等待超时上限；<= 0 时回落到默认值 2000ms。
  std::chrono::milliseconds refresh_timeout{2000};
};

class MediaFlowEditor {
 public:
  // 建立环境；未加载草稿时时间线时长为零，不创建播放器。
  static core::Expected<std::unique_ptr<MediaFlowEditor>> create(EditorConfig config);

  ~MediaFlowEditor();

  MediaFlowEditor(const MediaFlowEditor&) = delete;
  MediaFlowEditor& operator=(const MediaFlowEditor&) = delete;

  // 加载或更新草稿：编辑器是草稿操作的主体。
  // 失败（含语法错误、已绑定播放器正在播放）时不改变已加载内容与参数。
  // 已绑定播放器且处于非播放态时，按新内容增量重建图。
  core::Status load(std::string_view json);

  bool loaded() const noexcept { return loaded_; }
  std::uint32_t canvas_width() const noexcept { return content_.canvas_width; }
  std::uint32_t canvas_height() const noexcept { return content_.canvas_height; }
  std::chrono::nanoseconds duration() const noexcept { return content_.duration; }

  // 最近一次成功加载的非致命告警。
  const std::vector<std::string>& warnings() const noexcept { return warnings_; }
  // 轨道显示顺序（草稿 tracks[] 原顺序）。
  const std::vector<core::TrackId>& track_order() const noexcept { return track_order_; }

  // 渲染参数版本：合成阶段每拍取用一次，替换版本不重建图。
  core::EffectParamsVersion& effect_params() noexcept;
  const core::EffectParamsVersion& effect_params() const noexcept;

  // 绑定输出面（以及可选的音频输出设备与预览目标配置）并创建唯一的播控面板。
  // 未加载草稿、已绑定或帧率非法时返回错误。输出面与音频设备必须比编辑器存活更久。
  core::Status attach_surface(VideoSurface& surface, hal::IAudioOutput* audio_output = nullptr,
                              PlayerConfig config = {});

  // 共享所有权重载：当停机排空因极端驱动卡死超时转交后台回收时，同时保活输出面与音频设备，
  // 直到在途协程彻底退出后再安全析构，宿主无需等待即可释放自身引用。
  core::Status attach_surface(std::shared_ptr<VideoSurface> surface,
                              std::shared_ptr<hal::IAudioOutput> audio_output = nullptr,
                              PlayerConfig config = {});

  // 停止驱动、全链路打断并等待在途工作归零、调用输出面拆除回调并销毁图。未绑定时为空操作。
  // 若排空超时，会转交独立后台线程等待在途协程彻底退出后再安全拆除，并返回 ErrorCode::timeout。
  core::Status detach_surface();

  bool surface_attached() const noexcept { return player_ != nullptr; }

  // 薄播控面板；仅在 surface_attached() 为真时有效。
  MediaFlowPlayer& player() noexcept {
    assert(player_ != nullptr);
    return *player_;
  }
  const MediaFlowPlayer& player() const noexcept {
    assert(player_ != nullptr);
    return *player_;
  }

  // 宿主注入可观测性采集器：非空时所有 stage 自动打点；必须在 attach_surface
  // 之前设置（或在 detach 后重建图之前），下次 compile 时透传到 Flow。
  void set_metrics(core::Metrics* metrics) noexcept;

  // 平台能力注册表：宿主在 attach_surface 前注册硬解/渲染等平台后端（如 Apple VideoToolbox）。
  core::BackendRegistry& backends() noexcept;
  const core::BackendRegistry& backends() const noexcept;

 private:
  explicit MediaFlowEditor(EditorConfig config);

  EditorConfig config_;
  // 使用 shared_ptr：停机排空若遇到极端卡死转交后台回收，可保证线程池与执行器活到最后一个在途协程退出。
  std::shared_ptr<EditorRuntime> runtime_;
  PlayerContent content_;
  std::vector<std::string> warnings_;
  std::vector<core::TrackId> track_order_;
  bool loaded_ = false;
  std::unique_ptr<MediaFlowPlayer> player_;
};

}  // namespace mediaflow::editor
