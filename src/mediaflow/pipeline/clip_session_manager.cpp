// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/pipeline/clip_session_manager.hpp"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <limits>
#include <unordered_set>
#include <utility>

namespace mediaflow::pipeline {

struct ClipSessionManager::Entry {
  core::ClipId clip_id = 0;
  core::SourceId source_id = 0;
  ClipSessionState state = ClipSessionState::cold;
  std::shared_ptr<IClipDecodeSession> session;
  std::size_t in_flight = 0;
  bool overlap_committed = false;
  std::chrono::nanoseconds boundary{0};
  WallClock::time_point last_used{};
};

struct ClipSessionManager::Impl {
  Impl(ClipSessionManagerConfig cfg, SessionFactory fac)
      : config(cfg), factory(std::move(fac)) {}

  ~Impl() {
    std::vector<std::shared_ptr<IClipDecodeSession>> to_close;
    {
      std::lock_guard<std::mutex> lock(mutex);
      to_close.reserve(entries.size());
      for (auto& [id, entry] : entries) {
        if (entry.session) {
          to_close.push_back(std::move(entry.session));
        }
      }
      entries.clear();
    }
    for (auto& sess : to_close) {
      sess->close();
    }
  }

  std::size_t open_decoders_locked() const noexcept {
    std::size_t count = 0;
    for (const auto& [id, entry] : entries) {
      if (entry.state == ClipSessionState::active ||
          entry.state == ClipSessionState::warm_l1 ||
          entry.state == ClipSessionState::cooldown) {
        ++count;
      }
    }
    return count;
  }

  static bool is_pinned(core::ClipId clip_id,
                        const std::vector<core::ClipId>* pinned_clips) noexcept {
    if (pinned_clips == nullptr) {
      return false;
    }
    return std::find(pinned_clips->begin(), pinned_clips->end(), clip_id) != pinned_clips->end();
  }

  // 驱逐 1 个最适合腾出名额的非 active 解码器（先踢最远未锁定 warm_l1，再踢最老非置顶 cooldown）。
  // 返回被驱逐需在锁外 close() 的会话。
  std::shared_ptr<IClipDecodeSession> evict_one_locked(
      std::chrono::nanoseconds playhead, bool allow_evict_cooldown,
      core::ClipId protect_clip = 0, const std::vector<core::ClipId>* pinned_clips = nullptr) {
    // 1. 优先驱逐未锁定的 warm_l1 中距 playhead 最远的条目。
    auto farthest_warm = entries.end();
    std::int64_t farthest_dist = -1;
    for (auto it = entries.begin(); it != entries.end(); ++it) {
      const Entry& e = it->second;
      if (e.clip_id == protect_clip || e.state != ClipSessionState::warm_l1 ||
          e.overlap_committed || is_pinned(e.clip_id, pinned_clips)) {
        continue;
      }
      const std::int64_t dist = std::llabs((e.boundary - playhead).count());
      if (dist > farthest_dist) {
        farthest_dist = dist;
        farthest_warm = it;
      }
    }
    if (farthest_warm != entries.end()) {
      auto evicted = std::move(farthest_warm->second.session);
      entries.erase(farthest_warm);
      ++evictions;
      return evicted;
    }

    if (!allow_evict_cooldown) {
      return nullptr;
    }

    // 2. 其次按 LRU 驱逐最久未使用的非置顶空闲 cooldown 条目。
    auto oldest_cool = entries.end();
    for (auto it = entries.begin(); it != entries.end(); ++it) {
      const Entry& e = it->second;
      if (e.clip_id == protect_clip || e.state != ClipSessionState::cooldown || e.in_flight > 0 ||
          is_pinned(e.clip_id, pinned_clips)) {
        continue;
      }
      if (oldest_cool == entries.end() || e.last_used < oldest_cool->second.last_used) {
        oldest_cool = it;
      }
    }
    if (oldest_cool != entries.end()) {
      auto evicted = std::move(oldest_cool->second.session);
      entries.erase(oldest_cool);
      ++evictions;
      return evicted;
    }
    return nullptr;
  }

  // 按 max_idle_cooldown_sessions 裁剪超出上限的纯闲置 cooldown 条目（不驱逐 pinned_clips）。
  void trim_idle_cooldown_locked(const std::vector<core::ClipId>* pinned_clips,
                                 std::vector<std::shared_ptr<IClipDecodeSession>>& to_close) {
    if (config.max_idle_cooldown_sessions == 0) {
      return;
    }
    for (;;) {
      std::size_t idle_count = 0;
      auto oldest_idle = entries.end();
      for (auto it = entries.begin(); it != entries.end(); ++it) {
        const Entry& e = it->second;
        if (e.state == ClipSessionState::cooldown && e.in_flight == 0 &&
            !is_pinned(e.clip_id, pinned_clips)) {
          ++idle_count;
          if (oldest_idle == entries.end() || e.last_used < oldest_idle->second.last_used) {
            oldest_idle = it;
          }
        }
      }
      if (idle_count <= config.max_idle_cooldown_sessions || oldest_idle == entries.end()) {
        break;
      }
      if (oldest_idle->second.session) {
        to_close.push_back(std::move(oldest_idle->second.session));
      }
      entries.erase(oldest_idle);
      ++evictions;
    }
  }

  ClipSessionManagerConfig config;
  SessionFactory factory;
  mutable std::mutex mutex;
  std::condition_variable open_cv;
  std::unordered_set<core::ClipId> opening_clips;
  std::unordered_map<core::ClipId, Entry> entries;
  std::uint64_t prewarm_hits = 0;
  std::uint64_t cooldown_hits = 0;
  std::uint64_t same_source_handoffs = 0;
  std::uint64_t evictions = 0;
};

ClipSessionManager::ActiveGuard::ActiveGuard(std::shared_ptr<Impl> impl, core::ClipId clip_id,
                                             std::shared_ptr<IClipDecodeSession> session) noexcept
    : impl_(std::move(impl)), clip_id_(clip_id), session_(std::move(session)) {}

ClipSessionManager::ActiveGuard::ActiveGuard(ActiveGuard&& other) noexcept
    : impl_(std::move(other.impl_)),
      clip_id_(std::exchange(other.clip_id_, 0)),
      session_(std::move(other.session_)) {}

ClipSessionManager::ActiveGuard& ClipSessionManager::ActiveGuard::operator=(
    ActiveGuard&& other) noexcept {
  if (this != &other) {
    release();
    impl_ = std::move(other.impl_);
    clip_id_ = std::exchange(other.clip_id_, 0);
    session_ = std::move(other.session_);
  }
  return *this;
}

ClipSessionManager::ActiveGuard::~ActiveGuard() { release(); }

void ClipSessionManager::ActiveGuard::release() noexcept {
  if (!session_) {
    return;
  }
  auto impl = std::move(impl_);
  const core::ClipId id = std::exchange(clip_id_, 0);
  session_.reset();
  if (!impl) {
    return;
  }
  std::lock_guard<std::mutex> lock(impl->mutex);
  const auto it = impl->entries.find(id);
  if (it == impl->entries.end()) {
    return;
  }
  Entry& entry = it->second;
  if (entry.in_flight > 0) {
    --entry.in_flight;
  }
  if (entry.in_flight == 0 && entry.state == ClipSessionState::active) {
    entry.state = ClipSessionState::cooldown;
    entry.overlap_committed = false;
    entry.last_used = WallClock::now();
  }
}

ClipSessionManager::ClipSessionManager(ClipSessionManagerConfig config, SessionFactory factory)
    : impl_(std::make_shared<Impl>(config, std::move(factory))) {}

ClipSessionManager::~ClipSessionManager() = default;

core::Expected<ClipSessionManager::ActiveGuard> ClipSessionManager::acquire_active(
    core::ClipId clip_id, core::SourceId source_id, WallClock::time_point now_wall) {
  std::shared_ptr<IClipDecodeSession> session;
  bool need_open = false;
  bool need_configure = false;
  std::vector<std::shared_ptr<IClipDecodeSession>> evicted_to_close;

  {
    std::unique_lock<std::mutex> lock(impl_->mutex);
    // 若后台 mf-prewarm 线程正在打开同一个 clip_id，等待其完成即可直接命中复用，避免重复开文件与探测。
    impl_->open_cv.wait(lock, [this, clip_id]() {
      return impl_->opening_clips.find(clip_id) == impl_->opening_clips.end();
    });
    if (auto it = impl_->entries.find(clip_id); it != impl_->entries.end()) {
      Entry& entry = it->second;
      if (entry.state == ClipSessionState::warm_l1) {
        ++impl_->prewarm_hits;
      } else if (entry.state == ClipSessionState::warm_l0) {
        ++impl_->prewarm_hits;
        need_configure = true;
      } else if (entry.state == ClipSessionState::cooldown) {
        ++impl_->cooldown_hits;
      }
      entry.state = ClipSessionState::active;
      ++entry.in_flight;
      entry.last_used = now_wall;
      session = entry.session;
    } else {
      // 未命中 clip_id：优先检查是否存在同 SourceId 的空闲 cooldown 会话（同源硬切零重开过户）。
      // 注意：同源交叠转场时旧片段仍在 active (in_flight > 0)，绝不会被过户抢走！
      auto handoff_it = impl_->entries.end();
      for (auto cand = impl_->entries.begin(); cand != impl_->entries.end(); ++cand) {
        const Entry& e = cand->second;
        if (e.state == ClipSessionState::cooldown && e.in_flight == 0 &&
            e.source_id == source_id && e.session != nullptr) {
          if (handoff_it == impl_->entries.end() || e.last_used > handoff_it->second.last_used) {
            handoff_it = cand;
          }
        }
      }
      if (handoff_it != impl_->entries.end()) {
        session = std::move(handoff_it->second.session);
        impl_->entries.erase(handoff_it);
        session->on_handoff_to_clip(clip_id);
        Entry next;
        next.clip_id = clip_id;
        next.source_id = source_id;
        next.state = ClipSessionState::active;
        next.session = session;
        next.in_flight = 1;
        next.last_used = now_wall;
        impl_->entries.emplace(clip_id, std::move(next));
        ++impl_->same_source_handoffs;
      } else {
        // 新建会话前若已达软上限，先驱逐非 active 会话腾名额；若全是 active 则允许必发超发。
        while (impl_->open_decoders_locked() >= impl_->config.soft_max_decoders) {
          auto ev = impl_->evict_one_locked(std::chrono::nanoseconds{0},
                                            /*allow_evict_cooldown=*/true, clip_id);
          if (!ev) {
            break;
          }
          evicted_to_close.push_back(std::move(ev));
        }
        impl_->opening_clips.insert(clip_id);
        need_open = true;
        need_configure = true;
      }
    }
  }

  struct OpeningGuard {
    std::shared_ptr<Impl> impl;
    core::ClipId id = 0;
    bool armed = false;
    void finish() noexcept {
      if (!armed) return;
      armed = false;
      {
        std::lock_guard<std::mutex> lock(impl->mutex);
        impl->opening_clips.erase(id);
      }
      impl->open_cv.notify_all();
    }
    ~OpeningGuard() { finish(); }
  } open_guard{impl_, clip_id, need_open};

  for (auto& ev : evicted_to_close) {
    ev->close();
  }

  if (need_open) {
    if (!impl_->factory) {
      return core::ErrorCode::backend_creation_failed;
    }
    std::unique_ptr<IClipDecodeSession> created = impl_->factory(clip_id, source_id);
    if (!created) {
      return core::ErrorCode::backend_creation_failed;
    }
    session = std::shared_ptr<IClipDecodeSession>(std::move(created));
    if (const core::Status opened = session->open_container(); !opened.ok()) {
      session->close();
      return opened.error();
    }
  }

  if (need_configure) {
    if (const core::Status configured = session->configure_decoder(); !configured.ok()) {
      if (need_open) {
        session->close();
      } else {
        // 原来是 warm_l0 升级失败：回退回 warm_l0，避免滞留无效 active 状态。
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (auto it = impl_->entries.find(clip_id); it != impl_->entries.end()) {
          if (it->second.in_flight > 0) --it->second.in_flight;
          if (it->second.in_flight == 0) {
            it->second.state = ClipSessionState::warm_l0;
          }
        }
      }
      return configured.error();
    }
  }

  if (need_open) {
    std::shared_ptr<IClipDecodeSession> discard_to_close;
    {
      std::lock_guard<std::mutex> lock(impl_->mutex);
      if (auto it = impl_->entries.find(clip_id); it != impl_->entries.end()) {
        // 后台预热线程在冷开期间并发插入了同一 clip_id：
        // 若已 active 则复用并关闭本地副本；否则替换掉非 active 预热副本并在锁外关闭。
        if (it->second.state == ClipSessionState::active && it->second.session != nullptr) {
          discard_to_close = std::move(session);
          session = it->second.session;
          ++it->second.in_flight;
          it->second.last_used = now_wall;
        } else {
          discard_to_close = std::move(it->second.session);
          it->second.session = session;
          it->second.source_id = source_id;
          it->second.state = ClipSessionState::active;
          it->second.in_flight = 1;
          it->second.overlap_committed = false;
          it->second.last_used = now_wall;
        }
      } else {
        Entry next;
        next.clip_id = clip_id;
        next.source_id = source_id;
        next.state = ClipSessionState::active;
        next.session = session;
        next.in_flight = 1;
        next.last_used = now_wall;
        impl_->entries.emplace(clip_id, std::move(next));
      }
    }
    open_guard.finish();
    if (discard_to_close != nullptr) {
      discard_to_close->close();
    }
  }

  return ActiveGuard(impl_, clip_id, std::move(session));
}

void ClipSessionManager::set_max_idle_cooldown_sessions(std::size_t limit) noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->config.max_idle_cooldown_sessions = limit;
}

void ClipSessionManager::sync_window(WallClock::time_point now_wall,
                                     std::chrono::nanoseconds playhead, int direction,
                                     const std::vector<ClipPrewarmTarget>& future_targets,
                                     bool keyframe_scrub_mode,
                                     const std::vector<core::ClipId>& active_now_clips) {
  static_cast<void>(gc_expired(now_wall));

  {
    std::vector<std::shared_ptr<IClipDecodeSession>> trimmed;
    {
      std::lock_guard<std::mutex> lock(impl_->mutex);
      impl_->trim_idle_cooldown_locked(&active_now_clips, trimmed);
    }
    for (auto& sess : trimmed) {
      sess->close();
    }
  }

  const int dir = direction < 0 ? -1 : 1;

  // 高速 Scrub（keyframe 模式）：禁止投机 L1 预热，避免鼠标扫过几十个片段引发预热风暴，
  // 并及时回收多余的非 active 解码器。
  if (keyframe_scrub_mode) {
    std::vector<std::shared_ptr<IClipDecodeSession>> to_close;
    {
      std::lock_guard<std::mutex> lock(impl_->mutex);
      while (impl_->open_decoders_locked() > impl_->config.soft_max_decoders) {
        auto ev = impl_->evict_one_locked(playhead, /*allow_evict_cooldown=*/true, 0,
                                          &active_now_clips);
        if (!ev) break;
        to_close.push_back(std::move(ev));
      }
    }
    for (auto& ev : to_close) ev->close();
    return;
  }

  for (const ClipPrewarmTarget& target : future_targets) {
    const std::chrono::nanoseconds signed_dist =
        dir > 0 ? (target.boundary - playhead) : (playhead - target.boundary);
    const bool in_overlap_commit =
        target.is_overlap_transition && signed_dist >= std::chrono::nanoseconds::zero() &&
        signed_dist <= impl_->config.overlap_commit_window;
    const bool want_l1 = !target.is_overlap_transition || in_overlap_commit;

    std::shared_ptr<IClipDecodeSession> existing_l0_session;
    bool already_satisfied = false;
    bool need_new_session = false;
    std::vector<std::shared_ptr<IClipDecodeSession>> evicted_to_close;

    {
      std::lock_guard<std::mutex> lock(impl_->mutex);
      if (impl_->opening_clips.find(target.clip_id) != impl_->opening_clips.end()) {
        already_satisfied = true;
      } else if (auto it = impl_->entries.find(target.clip_id); it != impl_->entries.end()) {
        Entry& e = it->second;
        e.boundary = target.boundary;
        if (e.state == ClipSessionState::active || e.state == ClipSessionState::cooldown) {
          already_satisfied = true;
        } else if (e.state == ClipSessionState::warm_l1) {
          if (in_overlap_commit) {
            e.overlap_committed = true;
          }
          already_satisfied = true;
        } else if (e.state == ClipSessionState::warm_l0) {
          if (!want_l1) {
            already_satisfied = true;
          } else {
            existing_l0_session = e.session;
          }
        }
      } else {
        impl_->opening_clips.insert(target.clip_id);
        need_new_session = true;
      }

      if (!already_satisfied && want_l1) {
        // 若达软上限：尝试腾出名额；非必达投机预热只能踢比自己更远的 warm_l1 或旧 cooldown。
        while (impl_->open_decoders_locked() >= impl_->config.soft_max_decoders) {
          auto ev = impl_->evict_one_locked(playhead, /*allow_evict_cooldown=*/true,
                                            target.clip_id, &active_now_clips);
          if (!ev) {
            break;
          }
          evicted_to_close.push_back(std::move(ev));
        }
      }
    }

    struct PrewarmOpenGuard {
      std::shared_ptr<Impl> impl;
      core::ClipId id = 0;
      bool armed = false;
      void finish() noexcept {
        if (!armed) return;
        armed = false;
        {
          std::lock_guard<std::mutex> lock(impl->mutex);
          impl->opening_clips.erase(id);
        }
        impl->open_cv.notify_all();
      }
      ~PrewarmOpenGuard() { finish(); }
    } prewarm_open_guard{impl_, target.clip_id, need_new_session};

    for (auto& ev : evicted_to_close) {
      ev->close();
    }

    if (already_satisfied) {
      continue;
    }

    std::shared_ptr<IClipDecodeSession> session = existing_l0_session;
    if (need_new_session) {
      if (!impl_->factory) {
        continue;
      }
      auto created = impl_->factory(target.clip_id, target.source_id);
      if (!created) {
        continue;
      }
      session = std::shared_ptr<IClipDecodeSession>(std::move(created));
      if (!session->open_container().ok()) {
        session->close();
        continue;
      }
    }

    bool can_open_l1 = want_l1;
    if (want_l1 && !in_overlap_commit) {
      std::lock_guard<std::mutex> lock(impl_->mutex);
      if (impl_->open_decoders_locked() >= impl_->config.soft_max_decoders) {
        // 预算已被 active / 必达转场占满：普通预热优雅降级保留 L0，绝不超发！
        can_open_l1 = false;
      }
    }

    ClipSessionState achieved = ClipSessionState::warm_l0;
    if (can_open_l1 && session->configure_decoder().ok()) {
      achieved = ClipSessionState::warm_l1;
    }

    std::shared_ptr<IClipDecodeSession> discard_to_close;
    {
      std::lock_guard<std::mutex> lock(impl_->mutex);
      if (auto it = impl_->entries.find(target.clip_id); it != impl_->entries.end()) {
        if (it->second.state == ClipSessionState::warm_l0 &&
            achieved == ClipSessionState::warm_l1 && !need_new_session) {
          it->second.state = ClipSessionState::warm_l1;
          it->second.overlap_committed = in_overlap_commit;
          it->second.boundary = target.boundary;
          it->second.last_used = now_wall;
        } else if (need_new_session) {
          discard_to_close = std::move(session);
        }
      } else {
        Entry next;
        next.clip_id = target.clip_id;
        next.source_id = target.source_id;
        next.state = achieved;
        next.session = std::move(session);
        next.overlap_committed = (achieved == ClipSessionState::warm_l1) && in_overlap_commit;
        next.boundary = target.boundary;
        next.last_used = now_wall;
        impl_->entries.emplace(target.clip_id, std::move(next));
      }
    }
    prewarm_open_guard.finish();
    if (discard_to_close != nullptr) {
      discard_to_close->close();
    }
  }
}

std::size_t ClipSessionManager::gc_expired(WallClock::time_point now_wall) {
  std::vector<std::shared_ptr<IClipDecodeSession>> to_close;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (auto it = impl_->entries.begin(); it != impl_->entries.end();) {
      const Entry& e = it->second;
      if (e.state == ClipSessionState::cooldown && e.in_flight == 0 &&
          (now_wall - e.last_used) >= impl_->config.cooldown_ttl) {
        if (e.session) {
          to_close.push_back(std::move(it->second.session));
        }
        it = impl_->entries.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (auto& sess : to_close) {
    sess->close();
  }
  return to_close.size();
}

void ClipSessionManager::clear_idle() noexcept {
  std::vector<std::shared_ptr<IClipDecodeSession>> to_close;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (auto it = impl_->entries.begin(); it != impl_->entries.end();) {
      if (it->second.state != ClipSessionState::active && it->second.in_flight == 0) {
        if (it->second.session) {
          to_close.push_back(std::move(it->second.session));
        }
        it = impl_->entries.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (auto& sess : to_close) {
    sess->close();
  }
}

ClipSessionState ClipSessionManager::state_of(core::ClipId clip_id) const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  const auto it = impl_->entries.find(clip_id);
  return it == impl_->entries.end() ? ClipSessionState::cold : it->second.state;
}

void ClipSessionManager::for_each_session(
    const std::function<void(core::ClipId, core::SourceId, ClipSessionState,
                             const std::shared_ptr<IClipDecodeSession>&)>& fn) const {
  if (!fn) {
    return;
  }
  struct Snapshot {
    core::ClipId clip_id;
    core::SourceId source_id;
    ClipSessionState state;
    std::shared_ptr<IClipDecodeSession> session;
  };
  std::vector<Snapshot> snap;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    snap.reserve(impl_->entries.size());
    for (const auto& [id, e] : impl_->entries) {
      if (e.session) {
        snap.push_back(Snapshot{e.clip_id, e.source_id, e.state, e.session});
      }
    }
  }
  for (const Snapshot& s : snap) {
    fn(s.clip_id, s.source_id, s.state, s.session);
  }
}

ClipSessionStats ClipSessionManager::stats() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  ClipSessionStats s;
  s.soft_max_decoders = impl_->config.soft_max_decoders;
  s.prewarm_hits = impl_->prewarm_hits;
  s.cooldown_hits = impl_->cooldown_hits;
  s.same_source_handoffs = impl_->same_source_handoffs;
  s.evictions = impl_->evictions;
  for (const auto& [id, e] : impl_->entries) {
    switch (e.state) {
      case ClipSessionState::active:
        ++s.active_decoders;
        break;
      case ClipSessionState::warm_l1:
        ++s.warm_l1_decoders;
        break;
      case ClipSessionState::cooldown:
        ++s.cooldown_decoders;
        break;
      case ClipSessionState::warm_l0:
        ++s.warm_l0_containers;
        break;
      case ClipSessionState::cold:
        break;
    }
  }
  return s;
}

}  // namespace mediaflow::pipeline
