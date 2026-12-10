// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/pipeline/packet_prefetch.hpp"

#include <mutex>
#include <optional>
#include <utility>

#include "mediaflow/core/coroutine/callback_awaiter.hpp"
#include "mediaflow/core/coroutine/detached.hpp"

namespace mediaflow::pipeline {

namespace {

using core::ErrorCode;

}  // namespace

struct PacketPrefetcher::State {
  std::mutex mutex;
  std::deque<SourcePacket> cache;
  std::shared_ptr<core::CallbackAwaiter> waiter;
  std::uint64_t generation = 0;
  std::size_t in_flight = 0;
  bool seeking = false;
  bool eof = false;
  bool stopped = false;
  bool aborted = false;
  // 当前代次读被底层源直接打断返回 cancelled 时的一次性唤醒标记（不污染永久 error）。
  bool cancelled_once = false;
  // 是否曾丢弃已从底层读取的包（清缓存/丢弃过期在途包/底层读被中途打断）；
  // 为 true 时禁止同 GOP 续解，强制硬 seek 重建流连续性。
  bool stream_dropped = false;
  ErrorCode error = ErrorCode::none;

  IEncodedPacketSource* source = nullptr;
  core::Executor* io_executor = nullptr;
  core::Executor* consumer_executor = nullptr;
  hal::StreamKind kind = hal::StreamKind::video;
  std::size_t capacity = 8;
  SourceReadContext context{};
};

PacketPrefetcher::PacketPrefetcher(IEncodedPacketSource& source, core::Executor& io_executor,
                                   core::Executor& consumer_executor, Config config)
    : state_(std::make_shared<State>()) {
  state_->source = &source;
  state_->io_executor = &io_executor;
  state_->consumer_executor = &consumer_executor;
  state_->kind = config.kind;
  state_->context = config.context;
  // 容量 0 等价于 1：至少要有一路在途读，否则无法前进。
  state_->capacity = config.capacity == 0 ? 1 : config.capacity;
}

void PacketPrefetcher::set_epoch(std::uint64_t epoch) {
  std::shared_ptr<core::CallbackAwaiter> waiter;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->context.epoch == epoch) {
      return;
    }
    state_->context.epoch = epoch;
    // 旧代次的在途读与缓存全部作废；同时唤醒挂起等待者按新代次重 arm，避免 0 在途时挂死。
    ++state_->generation;
    if (!state_->cache.empty()) {
      state_->stream_dropped = true;
    }
    state_->cache.clear();
    state_->cancelled_once = false;
    if (!state_->seeking) {
      waiter = std::move(state_->waiter);
    }
  }
  if (waiter) {
    waiter->complete();
  }
}

void PacketPrefetcher::continue_epoch(std::uint64_t epoch) {
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->context.epoch = epoch;
    state_->aborted = false;
    state_->cancelled_once = false;
  }
  arm(state_);
}

bool PacketPrefetcher::can_continue() const noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return !state_->stopped && !state_->stream_dropped && !state_->seeking &&
         state_->error == ErrorCode::none && state_->in_flight == 0;
}

void PacketPrefetcher::restart() {
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    // 旧代次的在途读与缓存全部作废；新代次从 barrier 落点重新填充。
    ++state_->generation;
    state_->cache.clear();
    state_->eof = false;
    state_->aborted = false;
    state_->cancelled_once = false;
    state_->stream_dropped = false;
    state_->error = ErrorCode::none;
    state_->seeking = false;
  }
  arm(state_);
}

void PacketPrefetcher::abort(bool preserve_cache) noexcept {
  std::shared_ptr<core::CallbackAwaiter> waiter;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->aborted = true;
    state_->cancelled_once = false;
    if (!preserve_cache) {
      ++state_->generation;
      if (!state_->cache.empty()) {
        state_->stream_dropped = true;
      }
      state_->cache.clear();
    }
    waiter = std::move(state_->waiter);
  }
  if (waiter) {
    waiter->complete();
  }
}

void PacketPrefetcher::clear_abort() noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->aborted = false;
  state_->cancelled_once = false;
}

PacketPrefetcher::~PacketPrefetcher() {
  std::shared_ptr<core::CallbackAwaiter> waiter;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->stopped = true;
    state_->aborted = true;
    ++state_->generation;
    state_->cache.clear();
    waiter = std::move(state_->waiter);
  }
  if (waiter) {
    waiter->complete();
  }
}

void PacketPrefetcher::arm(const std::shared_ptr<State>& state) {
  std::size_t start = 0;
  std::uint64_t generation = 0;
  SourceReadContext context{};
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->stopped || state->aborted || state->seeking || state->eof ||
        state->error != ErrorCode::none) {
      return;
    }
    const std::size_t queued = state->cache.size() + state->in_flight;
    if (queued >= state->capacity) {
      return;
    }
    start = state->capacity - queued;
    generation = state->generation;
    context = state->context;
    state->in_flight += start;
  }

  // 不能在持锁时投递：InlineExecutor 会同步执行 read_once，造成自锁。
  for (std::size_t index = 0; index < start; ++index) {
    core::dispatch_on(*state->io_executor, read_once(state, generation, context));
  }
}

core::Task<void> PacketPrefetcher::read_once(std::shared_ptr<State> state,
                                             std::uint64_t generation,
                                             SourceReadContext context) {
  // 入口先加锁校验停机与代次：已停机/已打断/已过期任务直接短路，绝不解引用可能正在拆除的 source，
  // 也避免队列中积压的旧 generation 任务浪费容器读。
  {
    bool skip = false;
    std::shared_ptr<core::CallbackAwaiter> early_waiter;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      skip = state->stopped || state->aborted || state->seeking ||
             generation != state->generation || context.epoch != state->context.epoch;
      if (skip) {
        if (state->in_flight > 0) {
          --state->in_flight;
        }
        if (!state->seeking) {
          early_waiter = std::move(state->waiter);
        }
      }
    }
    if (early_waiter) {
      early_waiter->complete();
    }
    if (skip) {
      co_return;
    }
  }

  // 只碰容器的地方：必须运行在 IO 执行器上。
  core::Expected<SourcePacket> result = state->source->next(context, state->kind);

  std::shared_ptr<core::CallbackAwaiter> waiter;
  bool refill = false;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->in_flight > 0) {
      --state->in_flight;
    }
    // 完成时双重校验：停机、打断、代数或代次变化都说明结果属于旧事务，必须妥善处理。
    const bool same_stream = !state->stopped && generation == state->generation &&
                             context.epoch == state->context.epoch;
    const bool source_cancelled = !result && result.error() == ErrorCode::cancelled;
    if (same_stream && !state->aborted) {
      if (source_cancelled) {
        // 当前代次读被底层源直接打断：标记一次性取消并唤醒等待者，
        // 绝不能在 in_flight 归零后把消费者永远晾在 waiter 上。
        state->cancelled_once = true;
        state->stream_dropped = true;
      } else if (!result) {
        if (result.error() == ErrorCode::container_eof) {
          state->eof = true;
        } else {
          state->error = result.error();
        }
      } else {
        state->cache.push_back(std::move(result.value()));
        refill = true;
      }
    } else if (same_stream && state->aborted) {
      // preserve_cache=true 的软打断期间，在途读若完整返回下一包则无损收入缓存（不续 arm）；
      // 若底层读被中断或失败，则标记可能丢包，后续强制硬 seek 重建流连续性。
      if (result) {
        state->cache.push_back(std::move(result.value()));
      } else if (result.error() == ErrorCode::container_eof) {
        state->eof = true;
      } else {
        state->stream_dropped = true;
      }
    } else if (result || source_cancelled) {
      state->stream_dropped = true;
    }
    // 只要不在 seek/flush 过程中，一律唤醒挂起的等待者重新求值：
    // - stopped / aborted / cancelled_once -> next() 立即返回 cancelled；
    // - 代次已切新 -> next() 醒来按新代次重 arm()，彻底杜绝假死。
    if (!state->seeking) {
      waiter = std::move(state->waiter);
    }
  }

  if (waiter) {
    waiter->complete();
  }
  if (refill) {
    arm(state);
  }
  co_return;
}

core::Task<core::Expected<SourcePacket>> PacketPrefetcher::next(core::CancelView cancel,
                                                                std::uint64_t cancel_epoch) {
  for (;;) {
    if (cancel.cancelled(cancel_epoch)) {
      co_return ErrorCode::cancelled;
    }
    std::optional<SourcePacket> ready;
    std::shared_ptr<core::CallbackAwaiter> waiter;
    ErrorCode failure = ErrorCode::none;
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      if (state_->stopped || state_->aborted) {
        failure = ErrorCode::cancelled;
      } else if (state_->cancelled_once) {
        state_->cancelled_once = false;
        failure = ErrorCode::cancelled;
      } else if (!state_->cache.empty()) {
        ready.emplace(std::move(state_->cache.front()));
        state_->cache.pop_front();
      } else if (state_->eof) {
        failure = ErrorCode::container_eof;
      } else if (state_->error != ErrorCode::none) {
        failure = state_->error;
      } else {
        if (!state_->waiter) {
          state_->waiter = std::make_shared<core::CallbackAwaiter>(state_->consumer_executor);
        }
        waiter = state_->waiter;
      }
    }

    if (ready) {
      // 消费掉一包后立刻补位，让下一次取包尽量命中缓存。
      arm(state_);
      co_return std::move(*ready);
    }
    if (failure != ErrorCode::none) {
      co_return failure;
    }

    arm(state_);
    co_await *waiter;
  }
}

core::Task<core::Status> PacketPrefetcher::seek(std::chrono::nanoseconds timeline_ts) {
  SourceReadContext context{};
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    ++state_->generation;
    state_->seeking = true;
    state_->aborted = false;
    state_->cancelled_once = false;
    state_->stream_dropped = false;
    state_->cache.clear();
    state_->eof = false;
    state_->error = ErrorCode::none;
    context = state_->context;
  }

  co_await core::schedule_on(*state_->io_executor);
  const core::Status status = state_->source->seek(context, timeline_ts);
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->seeking = false;
    state_->stream_dropped = false;
    // 清除 seek 执行前误入缓存的旧位置包。
    state_->cache.clear();
  }
  co_await core::schedule_on(*state_->consumer_executor);

  if (status.ok()) {
    arm(state_);
  }
  co_return status;
}

core::Task<core::Status> PacketPrefetcher::flush() {
  SourceReadContext context{};
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    ++state_->generation;
    state_->seeking = true;
    state_->aborted = false;
    state_->cancelled_once = false;
    state_->stream_dropped = false;
    state_->cache.clear();
    state_->eof = false;
    state_->error = ErrorCode::none;
    context = state_->context;
  }

  co_await core::schedule_on(*state_->io_executor);
  const core::Status status = state_->source->flush(context);
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->seeking = false;
    state_->stream_dropped = false;
    state_->cache.clear();
  }
  co_await core::schedule_on(*state_->consumer_executor);

  if (status.ok()) {
    arm(state_);
  }
  co_return status;
}

std::size_t PacketPrefetcher::cached() const noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->cache.size();
}

std::size_t PacketPrefetcher::in_flight() const noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->in_flight;
}

}  // namespace mediaflow::pipeline
