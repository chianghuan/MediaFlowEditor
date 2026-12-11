// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// ClipSessionManager：面向 RenderPlan 架构的 5 态有状态解码会话大管家。
//
// 核心设计（融合 Olive 0.2 Dry-Run 经验并补齐其已知短板）：
// 1. 按 ClipId 隔离会话（而非仅按文件路径），从根本上消除 Olive 同源交叠转场
//    共享解码器引发的 seek thrashing；
// 2. 五态生命周期：
//      cold      -> 零资源（默认状态，100 条不重叠轨道零开销）
//      warm_l0   -> 仅打开容器与索引（不计入解码器软上限）
//      warm_l1   -> 已按该片段 SPS/PPS configure 解码器（计入软上限，可按距离淘汰）
//      active    -> 正在被当前帧使用（in_flight > 0，绝不淘汰，必发允许超发）
//      cooldown  -> 离开活跃区后的短暂冷却留存（默认 1.5s，防反拖 Scrub 抖动且支持同源硬切过户）
// 3. 自动同源硬切过户：新片段激活时若发现同 SourceId 的空闲 cooldown 会话，
//    直接零重开、零重配原地接管；若同源旧片段仍在 active（交叠转场），绝不抢占而另开独立会话；
// 4. 三级回收（软上限 + 距离/LRU 淘汰 + 冷却超时）+ 高速 Scrub（keyframe 模式）自动抑制
//    投机 L1 预热，彻底避免句柄/内存膨胀与预热风暴。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/request.hpp"

namespace mediaflow::pipeline {

enum class ClipSessionState : std::uint8_t {
  cold = 0,
  warm_l0,
  warm_l1,
  active,
  cooldown,
};

// 单个片段解码会话的抽象契约（由平台/FFmpeg 装配层实现）。
// 仅暴露 L0/L1/关闭接口；真正解帧在 active 态通过具体派生类型或回调执行（无 token 不解帧）。
class IClipDecodeSession {
 public:
  virtual ~IClipDecodeSession() = default;

  virtual core::Status open_container() = 0;
  virtual core::Status configure_decoder() = 0;
  // 同源硬切过户给新 ClipId 时通知会话重置内部片段状态（不关闭容器、不销毁解码器）。
  virtual void on_handoff_to_clip(core::ClipId /*new_clip_id*/) noexcept {}
  virtual void close() noexcept = 0;
};

struct ClipPrewarmTarget {
  core::ClipId clip_id = 0;
  core::SourceId source_id = 0;
  std::chrono::nanoseconds boundary{0};
  bool is_overlap_transition = false;
};

struct ClipSessionManagerConfig {
  // 解码器软上限（含 active + warm_l1 + cooldown）：
  // active 与进入必达窗口的 overlap_transition 允许超发并如实记账，
  // 投机 warm_l1 与 cooldown 严格服从软上限与 LRU 淘汰。
  std::size_t soft_max_decoders = 12;
  // 非当前活跃帧的纯空闲 cooldown 槽数上限（0 表示不额外限制，仅受 soft_max_decoders 与 TTL 约束）；
  // 编辑器层可按有效视频轨道数动态按比例配置，控制多段切换/Scrub 时的峰值内存。
  std::size_t max_idle_cooldown_sessions = 0;
  // 离开 active 后的冷却保留时长：防 Scrub 来回微调反复开关解码器。
  std::chrono::milliseconds cooldown_ttl{1500};
  // 交叠转场必达窗口：远于此窗口只做 L0，进入此窗口直接升 L1 且不可被淘汰。
  std::chrono::milliseconds overlap_commit_window{400};
};

struct ClipSessionStats {
  std::size_t active_decoders = 0;
  std::size_t warm_l1_decoders = 0;
  std::size_t cooldown_decoders = 0;
  std::size_t warm_l0_containers = 0;
  std::size_t soft_max_decoders = 0;
  std::uint64_t prewarm_hits = 0;
  std::uint64_t cooldown_hits = 0;
  std::uint64_t same_source_handoffs = 0;
  std::uint64_t evictions = 0;

  std::size_t total_open_decoders() const noexcept {
    return active_decoders + warm_l1_decoders + cooldown_decoders;
  }
};

class ClipSessionManager {
 private:
  struct Entry;
  struct Impl;

 public:
  using SessionFactory =
      std::function<std::unique_ptr<IClipDecodeSession>(core::ClipId, core::SourceId)>;
  using WallClock = std::chrono::steady_clock;

  // RAII 活跃会话守卫：持有期间该 ClipSession 处于 active 且不可淘汰，
  // 析构时递减 in_flight；归零后转入 cooldown 并刷新冷却时间戳。
  class ActiveGuard {
   public:
    ActiveGuard() noexcept = default;
    ActiveGuard(ActiveGuard&& other) noexcept;
    ActiveGuard& operator=(ActiveGuard&& other) noexcept;
    ~ActiveGuard();

    ActiveGuard(const ActiveGuard&) = delete;
    ActiveGuard& operator=(const ActiveGuard&) = delete;

    bool valid() const noexcept { return session_ != nullptr; }
    explicit operator bool() const noexcept { return valid(); }
    IClipDecodeSession* get() const noexcept { return session_.get(); }
    IClipDecodeSession* operator->() const noexcept { return session_.get(); }
    core::ClipId clip_id() const noexcept { return clip_id_; }
    void release() noexcept;

   private:
    friend class ClipSessionManager;

    ActiveGuard(std::shared_ptr<Impl> impl, core::ClipId clip_id,
                std::shared_ptr<IClipDecodeSession> session) noexcept;

    std::shared_ptr<Impl> impl_;
    core::ClipId clip_id_ = 0;
    std::shared_ptr<IClipDecodeSession> session_;
  };

  ClipSessionManager(ClipSessionManagerConfig config, SessionFactory factory);
  ~ClipSessionManager();

  ClipSessionManager(const ClipSessionManager&) = delete;
  ClipSessionManager& operator=(const ClipSessionManager&) = delete;

  // 激活指定片段的解码会话（用于本帧真实解码，必达允许超发）：
  // 1. 命中 active / cooldown / warm_l1：直接零重建复用；
  // 2. 命中 warm_l0：复用已开容器，补做 configure_decoder()；
  // 3. 未命中 clip_id 但存在同 SourceId 的空闲 cooldown 会话：零重开原地过户；
  // 4. 全未命中：冷开容器 + configure_decoder()。
  core::Expected<ActiveGuard> acquire_active(
      core::ClipId clip_id, core::SourceId source_id,
      WallClock::time_point now_wall = WallClock::now());

  // 驱动窗口预热与冷却淘汰（可由 Dry-Run RenderPlan 提取的 targets 喂入，支持独立后台线程并发调用）：
  // - active_now_clips：当前播放头所在帧的活跃片段集合，帧间短暂处于 cooldown 时受保护不被当作闲置驱逐；
  // - keyframe_scrub_mode=true（高速拖进度条）时自动抑制投机 L1 预热防预热风暴；
  // - 过期 cooldown 与超出 max_idle_cooldown_sessions 的纯闲置 cooldown 自动按 LRU 关闭回收；
  // - 超软上限时按「未锁定 warm_l1（最远） -> 非活跃 cooldown（最老 LRU）」驱逐。
  void sync_window(WallClock::time_point now_wall, std::chrono::nanoseconds playhead,
                   int direction, const std::vector<ClipPrewarmTarget>& future_targets,
                   bool keyframe_scrub_mode = false,
                   const std::vector<core::ClipId>& active_now_clips = {});

  // 运行期动态调整非活跃 cooldown 槽数上限（如随轨道数按比例更新）。
  void set_max_idle_cooldown_sessions(std::size_t limit) noexcept;

  // 仅回收过期 cooldown（供定时巡检或停播后清理）。
  std::size_t gc_expired(WallClock::time_point now_wall = WallClock::now());

  // 强制关闭全部空闲（非 active）会话。
  void clear_idle() noexcept;

  // 查询某个 ClipId 当前所处 5 态之一。
  ClipSessionState state_of(core::ClipId clip_id) const noexcept;

  // 遍历当前所有已创建的会话快照（供控制面屏障 quiesce/abort/reposition 与统计聚合使用，锁外回调）。
  void for_each_session(
      const std::function<void(core::ClipId, core::SourceId, ClipSessionState,
                               const std::shared_ptr<IClipDecodeSession>&)>& fn) const;

  ClipSessionStats stats() const noexcept;

 private:
  std::shared_ptr<Impl> impl_;
};

}  // namespace mediaflow::pipeline
