// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/pipeline/source_prewarm.hpp"

#include <iterator>
#include <utility>

namespace mediaflow::pipeline {

SourcePrewarmController::Entry::Entry(PrewarmLevel level_value,
                                      std::unique_ptr<IPrewarmSession> session_value,
                                      DecodeSessionBudget::Lease lease_value)
    : level(level_value), session(std::move(session_value)), lease(std::move(lease_value)) {}

SourcePrewarmController::Entry::~Entry() {
  if (session) {
    session->close();
  }
}

SourcePrewarmController::SourcePrewarmController(DecodeSessionBudget& budget,
                                                 SessionFactory factory,
                                                 std::chrono::nanoseconds lookahead_window)
    : budget_(budget), factory_(std::move(factory)), lookahead_window_(lookahead_window) {}

SourcePrewarmController::~SourcePrewarmController() = default;

PrewarmOutcome SourcePrewarmController::prewarm(const PrewarmRequest& request) {
  // 预算侧可能已撤销预热；先回收失效条目，避免把已关闭的会话当成有效预热。
  prune_revoked();

  PrewarmOutcome outcome;
  if (request.level == PrewarmLevel::none) {
    return outcome;
  }
  const int dir = request.direction < 0 ? -1 : 1;
  const std::chrono::nanoseconds signed_dist =
      dir > 0 ? (request.boundary - request.now) : (request.now - request.boundary);
  if (signed_dist < std::chrono::nanoseconds::zero()) {
    // 边界已过：走正常切换，不做投机预热。
    return outcome;
  }
  if (signed_dist > lookahead_window_) {
    // 只预热 lookahead 窗口内最近的边界。
    return outcome;
  }

  if (const auto existing = entries_.find(request.boundary); existing != entries_.end()) {
    if (existing->second.level >= request.level) {
      outcome.achieved = existing->second.level;
      return outcome;
    }
    // 需要升级：先释放旧会话，再按新等级重建。
    entries_.erase(existing);
  }

  std::unique_ptr<IPrewarmSession> session = factory_();
  if (!session) {
    return outcome;
  }

  PrewarmLevel achieved = PrewarmLevel::none;
  if (request.level >= PrewarmLevel::container) {
    if (!session->open_container().ok()) {
      return outcome;
    }
    achieved = PrewarmLevel::container;
  }

  DecodeSessionBudget::Lease lease;
  if (request.level == PrewarmLevel::decoder) {
    core::Expected<DecodeSessionBudget::Lease> acquired =
        budget_.acquire(SessionClass::prewarm);
    if (!acquired) {
      // 预算不足：先撤销沿当前方向更远的预热，但不能挤占更近的边界。
      outcome.revoked_other = revoke_farther(request.boundary, dir);
      acquired = budget_.acquire(SessionClass::prewarm);
    }
    if (acquired) {
      if (session->configure_decoder().ok()) {
        lease = std::move(acquired.value());
        achieved = PrewarmLevel::decoder;
      }
      // configure 失败：acquired 析构归还会话，保留 L0。
    }
    outcome.degraded = achieved != PrewarmLevel::decoder;
  }

  outcome.achieved = achieved;
  entries_.emplace(request.boundary,
                   Entry{achieved, std::move(session), std::move(lease)});
  return outcome;
}

void SourcePrewarmController::cancel(std::chrono::nanoseconds boundary) noexcept {
  entries_.erase(boundary);
}

void SourcePrewarmController::cancel_all() noexcept { entries_.clear(); }

PrewarmLevel SourcePrewarmController::level_at(std::chrono::nanoseconds boundary) {
  prune_revoked();
  const auto found = entries_.find(boundary);
  if (found == entries_.end()) {
    return PrewarmLevel::none;
  }
  return found->second.level;
}

std::size_t SourcePrewarmController::count() {
  prune_revoked();
  return entries_.size();
}

void SourcePrewarmController::prune_revoked() {
  for (auto entry = entries_.begin(); entry != entries_.end();) {
    // L0 不占会话，没有租约；L1 的租约失效即表示已被预算撤销。
    if (entry->second.level == PrewarmLevel::decoder && !entry->second.lease.valid()) {
      entry = entries_.erase(entry);
    } else {
      ++entry;
    }
  }
}

std::vector<DecodeSessionBudget::Lease> SourcePrewarmController::reserve_transition_pair(
    bool allow_overshoot) {
  std::vector<DecodeSessionBudget::Lease> leases;
  leases.reserve(2);
  for (int index = 0; index < 2; ++index) {
    core::Expected<DecodeSessionBudget::Lease> lease =
        budget_.acquire(SessionClass::overlap_transition, allow_overshoot);
    if (!lease) {
      // 不足两路：已获取的会话立即归还，转场降级为边界处正常切换。
      leases.clear();
      return {};
    }
    leases.push_back(std::move(lease.value()));
  }
  return leases;
}

bool SourcePrewarmController::revoke_farther(std::chrono::nanoseconds boundary, int direction) {
  bool revoked = false;
  while (!entries_.empty()) {
    if (direction >= 0) {
      auto farthest = std::prev(entries_.end());
      if (farthest->first <= boundary) {
        break;
      }
      entries_.erase(farthest);
    } else {
      auto farthest = entries_.begin();
      if (farthest->first >= boundary) {
        break;
      }
      entries_.erase(farthest);
    }
    revoked = true;
  }
  return revoked;
}

}  // namespace mediaflow::pipeline
