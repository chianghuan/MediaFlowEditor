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
  std::lock_guard<std::mutex> lock(state_->mutex);
  if (state_->context.epoch == epoch) {
    return;
  }
  state_->context.epoch = epoch;
  // 旧代次的在途读与缓存全部作废；等待者由 seek 重新补充。
  ++state_->generation;
  state_->cache.clear();
}

void PacketPrefetcher::restart() {
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    // 旧代次的在途读与缓存全部作废；新代次从 barrier 落点重新填充。
    ++state_->generation;
    state_->cache.clear();
    state_->eof = false;
    state_->aborted = false;
    state_->error = ErrorCode::none;
    state_->seeking = false;
  }
  arm(state_);
}

void PacketPrefetcher::abort() noexcept {
  std::shared_ptr<core::CallbackAwaiter> waiter;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->aborted = true;
    ++state_->generation;
    state_->cache.clear();
    waiter = std::move(state_->waiter);
  }
  if (waiter) {
    waiter->complete();
  }
}

void PacketPrefetcher::clear_abort() noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->aborted = false;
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
  // 只碰容器的地方：必须运行在 IO 执行器上。
  core::Expected<SourcePacket> result = state->source->next(context, state->kind);

  std::shared_ptr<core::CallbackAwaiter> waiter;
  bool refill = false;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->in_flight > 0) {
      --state->in_flight;
    }
    // 完成时双重校验：代次或读取代次变化都说明结果属于旧事务。
    // 旧事务只丢弃结果，不污染新代次缓存；下面仍会唤醒等待者，
    // 让它按新代次重新补位，避免容量 1 时单在途读永久挂起。
    const bool stale = state->stopped || state->aborted || generation != state->generation ||
                       context.epoch != state->context.epoch;
    // cancelled 表示 barrier 主动打断在途读：不是错误，也不能写入 eof/error；
    // 后续 seek/flush 会重新补位，因此这里不唤醒等待者，避免立刻空转重读。
    const bool aborted = !result && result.error() == ErrorCode::cancelled;
    if (!stale && !aborted) {
      if (!result) {
        if (result.error() == ErrorCode::container_eof) {
          state->eof = true;
        } else {
          state->error = result.error();
        }
      } else {
        state->cache.push_back(std::move(result.value()));
        refill = true;
      }
    }
    if (!aborted) {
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

core::Task<core::Expected<SourcePacket>> PacketPrefetcher::next() {
  for (;;) {
    std::optional<SourcePacket> ready;
    std::shared_ptr<core::CallbackAwaiter> waiter;
    ErrorCode failure = ErrorCode::none;
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      if (state_->stopped || state_->aborted) {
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
