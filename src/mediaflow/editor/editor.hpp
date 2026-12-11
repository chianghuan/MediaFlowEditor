// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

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
#include "mediaflow/editor/exporter.hpp"
#include "mediaflow/editor/grabber.hpp"
#include "mediaflow/editor/player.hpp"
#include "mediaflow/pipeline/session_budget.hpp"

namespace mediaflow::hal {
class IAudioOutput;
}  // namespace mediaflow::hal

namespace mediaflow::editor {

struct EditorRuntime;
class MediaFlowExporter;
class MediaFlowGrabber;
class MediaFlowPlayer;
class PlayerGraph;
class VideoSurface;

enum class EditorTarget : std::uint8_t {
  none = 0,
  player,
  exporter,
  grabber,
};

struct EditorConfig {
  // 资源根目录：草稿里的相对路径一律拼接到它下面。
  std::string resource_root;
  // 宿主提供的素材打开能力；必须非空，且存活期不短于编辑器。
  draft::AssetOpener* asset_opener = nullptr;
  // 停播、Seek、重建与析构时的在途排空超时上限；<= 0 时回落到默认值 2000ms。
  std::chrono::milliseconds drain_timeout{2000};
  // 暂停态单帧刷新的等待超时上限；<= 0 时回落到默认值 2000ms。
  std::chrono::milliseconds refresh_timeout{2000};
  // 解码会话软预算上限（仅在 shared_decode_budget 为空时生效）：
  // 限制 prewarm / thumbnail 并发并作为 playback / transition 的抢占水位。
  std::size_t decode_session_budget = 12;
  // 可选：多个独立 Editor 共享同一份全局解码会话预算。
  std::shared_ptr<pipeline::DecodeSessionBudget> shared_decode_budget = nullptr;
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

  // 查询当前解码会话预算水位（active / prewarmed / budget）。
  pipeline::DecodeSessionBudget::Watermarks decode_session_watermarks() const noexcept;
  std::shared_ptr<pipeline::DecodeSessionBudget> decode_session_budget() const noexcept;

  // 渲染参数版本：合成阶段每拍取用一次，替换版本不重建图。
  core::EffectParamsVersion& effect_params() noexcept;
  const core::EffectParamsVersion& effect_params() const noexcept;

  // 轻量克隆：仅复制草稿拓扑、当前 EffectParams 快照与 BackendRegistry，
  // 返回处于 EditorTarget::none 且零重资源的新实例（供桌面端边播边后台导出）。
  core::Expected<std::unique_ptr<MediaFlowEditor>> clone() const;

  EditorTarget current_target() const noexcept { return target_; }

  // 绑定输出面（以及可选的音频输出设备与预览目标配置）并激活播控面板。
  // 未加载草稿、已绑定或帧率非法时返回错误。输出面与音频设备必须比编辑器存活更久。
  core::Status attach_surface(VideoSurface& surface, hal::IAudioOutput* audio_output = nullptr,
                              PlayerConfig config = {});

  // 共享所有权重载：当停机排空因极端驱动卡死超时转交后台回收时，同时保活输出面与音频设备，
  // 直到在途协程彻底退出后再安全析构，宿主无需等待即可释放自身引用。
  core::Status attach_surface(std::shared_ptr<VideoSurface> surface,
                              std::shared_ptr<hal::IAudioOutput> audio_output = nullptr,
                              PlayerConfig config = {});

  // 挂载导出目标并激活导出门面（要求当前处于 EditorTarget::none 且已加载草稿）。
  core::Status attach_exporter(ExportConfig config);

  // 挂载抽帧截图目标并激活 grabber() 门面（要求当前处于 EditorTarget::none 且已加载草稿）。
  core::Status attach_grabber(GrabberConfig config = {});

  // 卸下当前输出目标（Player 解绑外部 Surface/Audio；Exporter 立即释放 Encoder/Muxer；
  // Grabber 卸下抓取 Sink），保留底层已热的 Reader / Decoder / Compositor 图供快速 retarget。
  core::Status detach_target();

  // 彻底卸载当前目标并销毁全部底层 Reader / Decoder / 帧缓冲池（如移动端退后台、关闭工程）。
  core::Status release_resources();

  // 兼容既有接口：若当前为预览态则执行彻底释放（排空、回调 on_flow_destroy 并销毁图）。
  core::Status detach_surface();

  // 原位形态切换（移动端主路径：复用热 Reader / Decoder / Compositor，不重复创建硬解会话；
  // 切回 player 时自动恢复离开 player 时记录的 playhead 书签）。
  core::Status retarget_to_exporter(ExportConfig config);
  core::Status retarget_to_grabber(GrabberConfig config = {});
  core::Status retarget_to_player(VideoSurface& surface, hal::IAudioOutput* audio_output = nullptr,
                                  PlayerConfig config = {});
  core::Status retarget_to_player(std::shared_ptr<VideoSurface> surface,
                                  std::shared_ptr<hal::IAudioOutput> audio_output = nullptr,
                                  PlayerConfig config = {});

  bool surface_attached() const noexcept { return target_ == EditorTarget::player; }

  // 终身稳定控制门面（与 Editor 同寿，跨 retarget 引用永不悬空；非激活态操作返回 not_ready）。
  MediaFlowPlayer& player() noexcept { return *player_; }
  const MediaFlowPlayer& player() const noexcept { return *player_; }
  MediaFlowExporter& exporter() noexcept { return *exporter_; }
  const MediaFlowExporter& exporter() const noexcept { return *exporter_; }
  MediaFlowGrabber& grabber() noexcept { return *grabber_; }
  const MediaFlowGrabber& grabber() const noexcept { return *grabber_; }

  // 宿主注入可观测性采集器：非空时所有 stage 自动打点；必须在 attach_surface
  // 之前设置（或在 detach 后重建图之前），下次 compile 时透传到 Flow。
  void set_metrics(core::Metrics* metrics) noexcept;

  // 平台能力注册表：宿主在 attach_surface 前注册硬解/渲染等平台后端（如 Apple VideoToolbox）。
  core::BackendRegistry& backends() noexcept;
  const core::BackendRegistry& backends() const noexcept;

 private:
  class RendererProxy;
  explicit MediaFlowEditor(EditorConfig config);
  core::Status ensure_shared_graph(VideoSurface* surface, bool need_audio);
  core::Status attach_player_impl(VideoSurface& surface, hal::IAudioOutput* audio_output,
                                  std::shared_ptr<VideoSurface> surface_owner,
                                  std::shared_ptr<hal::IAudioOutput> audio_output_owner,
                                  PlayerConfig config, bool restore_bookmark);

  EditorConfig config_;
  // 使用 shared_ptr：停机排空若遇到极端卡死转交后台回收，可保证线程池与执行器活到最后一个在途协程退出。
  std::shared_ptr<EditorRuntime> runtime_;
  std::shared_ptr<RendererProxy> renderer_proxy_;
  std::shared_ptr<PlayerGraph> shared_graph_;
  bool shared_graph_has_audio_ = false;
  PlayerContent content_;
  std::vector<std::string> warnings_;
  std::vector<core::TrackId> track_order_;
  bool loaded_ = false;
  EditorTarget target_ = EditorTarget::none;
  std::uint64_t retarget_epoch_ = 1;
  bool has_preview_bookmark_ = false;
  std::chrono::nanoseconds preview_bookmark_playhead_{0};
  std::unique_ptr<MediaFlowPlayer> player_;
  std::unique_ptr<MediaFlowExporter> exporter_;
  std::unique_ptr<MediaFlowGrabber> grabber_;
};

}  // namespace mediaflow::editor
