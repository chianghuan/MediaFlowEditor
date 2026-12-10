// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/runtime/epoch_source.hpp"

#include "mediaflow/core/runtime/token_admission.hpp"

namespace mediaflow::core {

EpochSource::EpochSource(std::uint64_t epoch) noexcept : epoch_(epoch), floor_(epoch) {}

std::uint64_t EpochSource::current() const noexcept {
  return epoch_.load(std::memory_order_acquire);
}

std::uint64_t EpochSource::floor() const noexcept {
  return floor_.load(std::memory_order_acquire);
}

std::uint64_t EpochSource::advance() noexcept {
  return epoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
}

std::uint64_t EpochSource::seek(TokenAdmission& admission) noexcept {
  const std::uint64_t next = advance();
  // 先推进代次再抬高 floor：并发取得的旧代次 token 也会落入 epoch < next 的范围。
  // 新代次 token 若在两步之间取得，因 epoch == next 不会被误伤。
  cancel_before(next, admission);
  return next;
}

std::size_t EpochSource::settle(TokenAdmission& admission) noexcept {
  // 不推进代次：已经以当前代次发出的最终落点 token 必须继续有效。
  return cancel_before(current(), admission);
}

std::size_t EpochSource::cancel_before(std::uint64_t epoch,
                                       TokenAdmission& admission) noexcept {
  std::uint64_t previous = floor_.load(std::memory_order_acquire);
  while (epoch > previous &&
         !floor_.compare_exchange_weak(previous, epoch, std::memory_order_acq_rel,
                                       std::memory_order_acquire)) {
  }
  return admission.invalidate_epochs_before(epoch);
}

bool EpochSource::stale(const TokenContext& context) const noexcept {
  return stale(context.epoch);
}

bool EpochSource::stale(std::uint64_t epoch) const noexcept { return epoch < current(); }

bool EpochSource::cancelled(const TokenContext& context) const noexcept {
  return cancelled(context.epoch);
}

bool EpochSource::cancelled(std::uint64_t epoch) const noexcept { return epoch < floor(); }

CancelView EpochSource::view() const noexcept { return CancelView{&epoch_, &floor_}; }

}  // namespace mediaflow::core
