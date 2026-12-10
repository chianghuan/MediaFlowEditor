// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/detached.hpp"
#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/executor/thread_pool_executor.hpp"
#include "mediaflow/core/runtime/epoch_source.hpp"
#include "mediaflow/core/runtime/token_admission.hpp"
#include "mediaflow/pipeline/packet_prefetch.hpp"
#include "support/test_framework.hpp"

namespace {

namespace core = mediaflow::core;
namespace hal = mediaflow::hal;

using mediaflow::core::ErrorCode;
using mediaflow::hal::EncodedPacket;
using mediaflow::hal::StreamKind;
using mediaflow::pipeline::IEncodedPacketSource;
using mediaflow::pipeline::PacketPrefetcher;
using mediaflow::pipeline::SourcePacket;
using mediaflow::pipeline::SourceReadContext;

std::chrono::nanoseconds ms(std::int64_t value) {
  return std::chrono::milliseconds(value);
}

SourcePacket make_packet(std::int64_t pts_ms) {
  EncodedPacket encoded;
  encoded.pts = ms(pts_ms);
  encoded.dts = encoded.pts;
  encoded.kind = StreamKind::video;
  return SourcePacket{encoded, false};
}

// 顺序源：只由 IO 执行器访问内部读取位置；记录最后一次 next() 所在线程。
class OrderedSource final : public IEncodedPacketSource {
 public:
  explicit OrderedSource(std::vector<std::int64_t> pts_ms) : pts_(std::move(pts_ms)) {}

  core::Expected<SourcePacket> next(const SourceReadContext& context, StreamKind /*kind*/) override {
    {
      std::lock_guard<std::mutex> lock(thread_mutex_);
      last_thread_ = std::this_thread::get_id();
      last_context_ = context;
    }
    if (index_ >= pts_.size()) {
      return ErrorCode::container_eof;
    }
    return make_packet(pts_[index_++]);
  }

  core::Status seek(const SourceReadContext& context, std::chrono::nanoseconds timeline_ts) override {
    ++seek_calls;
    last_seek = timeline_ts;
    last_seek_context = context;
    index_ = 0;
    while (index_ < pts_.size() && ms(pts_[index_]) < timeline_ts) {
      ++index_;
    }
    return {};
  }

  core::Status flush(const SourceReadContext& /*context*/) override {
    ++flush_calls;
    return {};
  }

  std::thread::id last_thread() {
    std::lock_guard<std::mutex> lock(thread_mutex_);
    return last_thread_;
  }

  SourceReadContext last_context() {
    std::lock_guard<std::mutex> lock(thread_mutex_);
    return last_context_;
  }

  int seek_calls = 0;
  int flush_calls = 0;
  std::chrono::nanoseconds last_seek{0};
  SourceReadContext last_seek_context{};

 private:
  std::vector<std::int64_t> pts_;
  std::size_t index_ = 0;
  std::mutex thread_mutex_;
  std::thread::id last_thread_;
  SourceReadContext last_context_{};
};

// 阻塞源：读请求先登记上下文，由测试放行后才返回，用来观察在途读的归属代次。
class BlockingSource final : public IEncodedPacketSource {
 public:
  core::Expected<SourcePacket> next(const SourceReadContext& context,
                                    StreamKind /*kind*/) override {
    std::unique_lock<std::mutex> lock(mutex_);
    contexts_.push_back(context);
    entered_cv_.notify_all();
    release_cv_.wait(lock, [this] { return released_; });
    if (delivered_ >= 8) {
      return ErrorCode::container_eof;
    }
    return make_packet(10 * delivered_++);
  }

  core::Status seek(const SourceReadContext& /*context*/,
                    std::chrono::nanoseconds /*timeline_ts*/) override {
    return {};
  }

  core::Status flush(const SourceReadContext& /*context*/) override { return {}; }

  void wait_calls(std::size_t count) {
    std::unique_lock<std::mutex> lock(mutex_);
    entered_cv_.wait(lock, [&] { return contexts_.size() >= count; });
  }

  void release() {
    std::lock_guard<std::mutex> lock(mutex_);
    released_ = true;
    release_cv_.notify_all();
  }

  std::vector<SourceReadContext> contexts() {
    std::lock_guard<std::mutex> lock(mutex_);
    return contexts_;
  }

 private:
  std::mutex mutex_;
  std::condition_variable entered_cv_;
  std::condition_variable release_cv_;
  bool released_ = false;
  int delivered_ = 0;
  std::vector<SourceReadContext> contexts_;
};

}  // namespace

TEST(PacketPrefetcher, KeepsCacheFilledAheadOfConsumption) {
  OrderedSource source({0, 10, 20, 30, 40, 50, 60, 70});

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  PacketPrefetcher prefetch(source, io, consumer,
                            PacketPrefetcher::Config{StreamKind::video, 4});

  const auto first = core::sync_wait(prefetch.next());
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(first.value().packet.pts, ms(0));
  // 消费一包后缓存立刻补满：IO 始终跑在解码前面。
  EXPECT_EQ(prefetch.cached(), 4u);
  EXPECT_EQ(prefetch.in_flight(), 0u);
}

TEST(PacketPrefetcher, SeekDropsCacheAndReadsFromNewPosition) {
  OrderedSource source({0, 10, 20, 30, 40, 50, 60, 70});
  core::InlineExecutor io;
  core::InlineExecutor consumer;
  PacketPrefetcher prefetch(source, io, consumer,
                            PacketPrefetcher::Config{StreamKind::video, 4});

  ASSERT_TRUE(core::sync_wait(prefetch.next()).has_value());
  ASSERT_TRUE(core::sync_wait(prefetch.seek(ms(50))).ok());
  EXPECT_EQ(source.seek_calls, 1);
  EXPECT_EQ(source.last_seek, ms(50));

  const auto packet = core::sync_wait(prefetch.next());
  ASSERT_TRUE(packet.has_value());
  EXPECT_EQ(packet.value().packet.pts, ms(50));
  // seek 后只剩 60/70 两包，读到 EOF 后不再补位。
  EXPECT_EQ(prefetch.cached(), 2u);
}

TEST(PacketPrefetcher, FlushDropsCachedPackets) {
  OrderedSource source({0, 10, 20, 30, 40, 50, 60, 70});
  core::InlineExecutor io;
  core::InlineExecutor consumer;
  PacketPrefetcher prefetch(source, io, consumer,
                            PacketPrefetcher::Config{StreamKind::video, 2});

  ASSERT_TRUE(core::sync_wait(prefetch.next()).has_value());
  EXPECT_EQ(prefetch.cached(), 2u);

  ASSERT_TRUE(core::sync_wait(prefetch.flush()).ok());
  EXPECT_EQ(source.flush_calls, 1);

  // 缓存旧包已丢弃；从源当前位置继续。
  const auto packet = core::sync_wait(prefetch.next());
  ASSERT_TRUE(packet.has_value());
  EXPECT_EQ(packet.value().packet.pts, ms(30));
}

TEST(PacketPrefetcher, DrainsCacheThenReportsEof) {
  OrderedSource source({0, 10});
  core::InlineExecutor io;
  core::InlineExecutor consumer;
  PacketPrefetcher prefetch(source, io, consumer,
                            PacketPrefetcher::Config{StreamKind::video, 4});

  const auto first = core::sync_wait(prefetch.next());
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(first.value().packet.pts, ms(0));

  const auto second = core::sync_wait(prefetch.next());
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(second.value().packet.pts, ms(10));

  const auto eof = core::sync_wait(prefetch.next());
  ASSERT_FALSE(eof.has_value());
  EXPECT_EQ(eof.error(), ErrorCode::container_eof);
}

TEST(PacketPrefetcher, ReadsRunOnIoExecutorNotConsumerThread) {
  // 单包源 + 容量 2：读完即 EOF，预读不会继续补位，便于安全等待在途读结束。
  OrderedSource source({0});
  core::ThreadPoolExecutor io_pool(1, "prefetchIo");
  core::InlineExecutor consumer;
  PacketPrefetcher prefetch(source, io_pool, consumer,
                            PacketPrefetcher::Config{StreamKind::video, 2});

  std::mutex mutex;
  std::condition_variable done_cv;
  bool done = false;
  std::int64_t received = -1;
  const std::thread::id caller = std::this_thread::get_id();

  // consumer 在等待 IO 时挂起；读取由 pool 线程完成，恢复后写回结果。
  // 注意：不可用捕获临时 lambda 构造协程（临时闭包在分号处析构导致捕获悬垂），参数按显式形参传入协程帧。
  (void)core::spawn([](PacketPrefetcher& pf, std::mutex& mtx, std::condition_variable& cv,
                       bool& flag, std::int64_t& out) -> core::Task<void> {
    core::Expected<SourcePacket> packet = co_await pf.next();
    {
      std::lock_guard<std::mutex> lock(mtx);
      out = packet ? packet.value().packet.pts.count() : -1;
      flag = true;
    }
    cv.notify_one();
  }(prefetch, mutex, done_cv, done, received));

  {
    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(done_cv.wait_for(lock, std::chrono::seconds(5), [&] { return done; }));
    EXPECT_EQ(received, ms(0).count());
  }
  // 容器读发生在 IO 线程，而不是发起调用的消费线程。
  EXPECT_TRUE(source.last_thread() != caller);

  // 析构前等在途读全部结束，避免 IO 线程继续访问已销毁的 source。
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (prefetch.in_flight() != 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  EXPECT_EQ(prefetch.in_flight(), 0u);
}

TEST(PacketPrefetcher, SetEpochDropsInFlightReadAndRebindsContext) {
  BlockingSource source;
  core::ThreadPoolExecutor io_pool(1, "prefetchEpochIo");
  core::InlineExecutor consumer;
  PacketPrefetcher prefetch(source, io_pool, consumer,
                            PacketPrefetcher::Config{StreamKind::video, 1,
                                                     SourceReadContext{7, 0}});

  std::mutex mutex;
  std::condition_variable done_cv;
  bool done = false;
  std::int64_t received = -1;

  // 注意：不可用捕获临时 lambda 构造协程（临时闭包在分号处析构导致捕获悬垂），参数按显式形参传入协程帧。
  (void)core::spawn([](PacketPrefetcher& pf, std::mutex& mtx, std::condition_variable& cv,
                       bool& flag, std::int64_t& out) -> core::Task<void> {
    core::Expected<SourcePacket> packet = co_await pf.next();
    {
      std::lock_guard<std::mutex> lock(mtx);
      out = packet ? packet.value().packet.pts.count() : -1;
      flag = true;
    }
    cv.notify_one();
  }(prefetch, mutex, done_cv, done, received));

  // 第一次读已在源内阻塞；发布新代次后旧读结果必须作废。
  source.wait_calls(1);
  prefetch.set_epoch(5);
  source.release();

  {
    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(done_cv.wait_for(lock, std::chrono::seconds(5), [&] { return done; }));
    // 旧读的 pts 0 被丢弃，交付的是新代次读到的那一包。
    EXPECT_EQ(received, ms(10).count());
  }

  // 请求时与完成时的代次都参与校验：旧事务没有重新入队，新事务使用新代次。
  const std::vector<SourceReadContext> contexts = source.contexts();
  ASSERT_TRUE(contexts.size() >= 2);
  EXPECT_EQ(contexts[0].consumer, 7u);
  EXPECT_EQ(contexts[0].epoch, 0u);
  EXPECT_EQ(contexts[1].epoch, 5u);
  EXPECT_TRUE(prefetch.cached() <= 1u);

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (prefetch.in_flight() != 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  EXPECT_EQ(prefetch.in_flight(), 0u);
}

TEST(PacketPrefetcher, AbortWakesSuspendedConsumerAndRecoversOnRestart) {
  BlockingSource source;
  core::ThreadPoolExecutor io_pool(1, "prefetchAbortIo");
  core::InlineExecutor consumer;
  PacketPrefetcher prefetch(source, io_pool, consumer,
                            PacketPrefetcher::Config{StreamKind::video, 1,
                                                     SourceReadContext{9, 0}});

  std::mutex mutex;
  std::condition_variable done_cv;
  bool done = false;
  ErrorCode result_error = ErrorCode::none;

  (void)core::spawn([](PacketPrefetcher& pf, std::mutex& mtx, std::condition_variable& cv,
                       bool& flag, ErrorCode& out_err) -> core::Task<void> {
    core::Expected<SourcePacket> packet = co_await pf.next();
    {
      std::lock_guard<std::mutex> lock(mtx);
      out_err = packet ? ErrorCode::none : packet.error();
      flag = true;
    }
    cv.notify_one();
  }(prefetch, mutex, done_cv, done, result_error));

  // 消费者正挂在 co_await *waiter，底层源仍阻塞；abort() 必须立刻唤醒消费者返回 cancelled。
  source.wait_calls(1);
  prefetch.abort();

  {
    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(done_cv.wait_for(lock, std::chrono::seconds(2), [&] { return done; }));
    EXPECT_TRUE(result_error == ErrorCode::cancelled);
  }

  // 放行源并 restart 后，预读器恢复正常工作。
  source.release();
  prefetch.restart();
  core::Expected<SourcePacket> recovered = core::sync_wait(prefetch.next());
  ASSERT_TRUE(recovered.has_value());

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (prefetch.in_flight() != 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  EXPECT_EQ(prefetch.in_flight(), 0u);
}

namespace {

// 模拟真实 TrackVideoPacketSource：
// - 可先阻塞首读；
// - context.epoch < min_epoch 时直接返回 ErrorCode::cancelled；
// - 或者当 force_cancel_first 为真时，首读直接返回 ErrorCode::cancelled。
class EpochCancelBlockingSource final : public IEncodedPacketSource {
 public:
  core::Expected<SourcePacket> next(const SourceReadContext& context,
                                    StreamKind /*kind*/) override {
    std::unique_lock<std::mutex> lock(mutex_);
    const std::size_t call_index = calls_.fetch_add(1, std::memory_order_acq_rel);
    entered_cv_.notify_all();
    if (block_first_ && call_index == 0) {
      release_cv_.wait(lock, [this] { return released_; });
    }
    if (force_cancel_first_ && call_index == 0) {
      return ErrorCode::cancelled;
    }
    if (context.epoch < min_epoch_) {
      return ErrorCode::cancelled;
    }
    if (delivered_ >= 8) {
      return ErrorCode::container_eof;
    }
    return make_packet(10 * ++delivered_);
  }

  core::Status seek(const SourceReadContext& /*context*/,
                    std::chrono::nanoseconds /*timeline_ts*/) override {
    return {};
  }

  core::Status flush(const SourceReadContext& /*context*/) override { return {}; }

  void set_force_cancel_first(bool value) {
    std::lock_guard<std::mutex> lock(mutex_);
    force_cancel_first_ = value;
  }

  void set_min_epoch(std::uint64_t epoch) {
    std::lock_guard<std::mutex> lock(mutex_);
    min_epoch_ = epoch;
  }

  bool wait_calls(std::size_t count) {
    std::unique_lock<std::mutex> lock(mutex_);
    return entered_cv_.wait_for(
        lock, std::chrono::seconds(3),
        [this, count] { return calls_.load(std::memory_order_acquire) >= count; });
  }

  void release() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      released_ = true;
    }
    release_cv_.notify_all();
  }

  std::size_t calls() const noexcept { return calls_.load(std::memory_order_acquire); }

 private:
  std::mutex mutex_;
  std::condition_variable entered_cv_;
  std::condition_variable release_cv_;
  bool block_first_ = true;
  bool force_cancel_first_ = false;
  bool released_ = false;
  std::uint64_t min_epoch_ = 0;
  std::atomic<std::size_t> calls_{0};
  std::int64_t delivered_ = 0;
};

}  // namespace

TEST(PacketPrefetcher, SourceCancelledWakesSuspendedConsumerWithoutHanging) {
  EpochCancelBlockingSource source;
  source.set_force_cancel_first(true);
  core::ThreadPoolExecutor io_pool(1, "prefetchCancelWakeIo");
  core::InlineExecutor consumer;
  PacketPrefetcher prefetch(source, io_pool, consumer,
                            PacketPrefetcher::Config{StreamKind::video, 1,
                                                     SourceReadContext{1, 0}});

  std::mutex mutex;
  std::condition_variable done_cv;
  bool done = false;
  ErrorCode err = ErrorCode::none;

  (void)core::spawn([](PacketPrefetcher& pf, std::mutex& mtx, std::condition_variable& cv,
                       bool& flag, ErrorCode& out_err) -> core::Task<void> {
    core::Expected<SourcePacket> pkt = co_await pf.next();
    {
      std::lock_guard<std::mutex> lock(mtx);
      out_err = pkt ? ErrorCode::none : pkt.error();
      flag = true;
    }
    cv.notify_one();
  }(prefetch, mutex, done_cv, done, err));

  ASSERT_TRUE(source.wait_calls(1));
  source.release();

  {
    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(done_cv.wait_for(lock, std::chrono::seconds(2), [&] { return done; }));
    EXPECT_TRUE(err == ErrorCode::cancelled);
  }

  // 瞬态 cancelled 不污染永久 error，后续拉包恢复正常。
  core::Expected<SourcePacket> next_pkt = core::sync_wait(prefetch.next());
  ASSERT_TRUE(next_pkt.has_value());
  EXPECT_EQ(next_pkt.value().packet.pts.count(), ms(10).count());

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (prefetch.in_flight() != 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  EXPECT_EQ(prefetch.in_flight(), 0u);
}

TEST(PacketPrefetcher, SetEpochWithSourceReturningCancelledDoesNotHang) {
  EpochCancelBlockingSource source;
  core::ThreadPoolExecutor io_pool(1, "prefetchEpochCancelIo");
  core::InlineExecutor consumer;
  PacketPrefetcher prefetch(source, io_pool, consumer,
                            PacketPrefetcher::Config{StreamKind::video, 1,
                                                     SourceReadContext{3, 0}});

  std::mutex mutex;
  std::condition_variable done_cv;
  bool done = false;
  std::int64_t received = -1;

  (void)core::spawn([](PacketPrefetcher& pf, std::mutex& mtx, std::condition_variable& cv,
                       bool& flag, std::int64_t& out) -> core::Task<void> {
    core::Expected<SourcePacket> pkt = co_await pf.next();
    {
      std::lock_guard<std::mutex> lock(mtx);
      out = pkt ? pkt.value().packet.pts.count() : -1;
      flag = true;
    }
    cv.notify_one();
  }(prefetch, mutex, done_cv, done, received));

  // 首读在源内阻塞；源先升代次使旧读返回 ErrorCode::cancelled，同时 prefetch.set_epoch(5)。
  ASSERT_TRUE(source.wait_calls(1));
  source.set_min_epoch(5);
  prefetch.set_epoch(5);
  source.release();

  {
    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(done_cv.wait_for(lock, std::chrono::seconds(2), [&] { return done; }));
    EXPECT_EQ(received, ms(10).count());
  }

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (prefetch.in_flight() != 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  EXPECT_EQ(prefetch.in_flight(), 0u);
}

TEST(PacketPrefetcher, DestructorSkipsQueuedReadOnceWithoutTouchingSource) {
  EpochCancelBlockingSource source;
  core::ThreadPoolExecutor io_pool(1, "prefetchStopSkipIo");
  core::InlineExecutor consumer;
  std::optional<PacketPrefetcher> prefetch;
  prefetch.emplace(source, io_pool, consumer,
                   PacketPrefetcher::Config{StreamKind::video, 4, SourceReadContext{4, 0}});

  std::mutex mutex;
  std::condition_variable done_cv;
  bool done = false;
  ErrorCode err = ErrorCode::none;

  (void)core::spawn([](PacketPrefetcher& pf, std::mutex& mtx, std::condition_variable& cv,
                       bool& flag, ErrorCode& out_err) -> core::Task<void> {
    core::Expected<SourcePacket> pkt = co_await pf.next();
    {
      std::lock_guard<std::mutex> lock(mtx);
      out_err = pkt ? ErrorCode::none : pkt.error();
      flag = true;
    }
    cv.notify_one();
  }(*prefetch, mutex, done_cv, done, err));

  // capacity=4 已往单线程 io_pool 塞入 4 个 read_once；第 1 个正阻塞，后 3 个排队等待。
  ASSERT_TRUE(source.wait_calls(1));
  prefetch.reset();  // 析构置 stopped=true 并唤醒 waiter

  {
    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(done_cv.wait_for(lock, std::chrono::seconds(2), [&] { return done; }));
    EXPECT_TRUE(err == ErrorCode::cancelled);
  }

  source.release();
  // 在单线程 io_pool 上做一次屏障，确保后面排队的 3 个 read_once 都已轮转完毕。
  core::sync_wait([&]() -> core::Task<void> {
    co_await core::schedule_on(io_pool);
    co_return;
  }());

  // 后面排队的 3 个 read_once 在入口判 stopped 短路，绝不得再调用 source.next()。
  EXPECT_EQ(source.calls(), std::size_t{1});
}

TEST(PacketPrefetcher, NextRespectsCancelViewImmediately) {
  OrderedSource source({0, 33, 66});
  core::InlineExecutor io;
  core::InlineExecutor consumer;
  PacketPrefetcher prefetch(source, io, consumer,
                            PacketPrefetcher::Config{StreamKind::video, 2,
                                                     SourceReadContext{5, 1}});

  core::EpochSource epochs(1);
  core::TokenAdmission admission(2);
  const std::uint64_t next_epoch = epochs.seek(admission);
  EXPECT_TRUE(next_epoch > 1u);

  core::Expected<SourcePacket> cancelled =
      core::sync_wait(prefetch.next(epochs.view(), /*cancel_epoch=*/1));
  ASSERT_FALSE(cancelled.has_value());
  EXPECT_TRUE(cancelled.error() == ErrorCode::cancelled);

  core::Expected<SourcePacket> active =
      core::sync_wait(prefetch.next(epochs.view(), /*cancel_epoch=*/next_epoch));
  ASSERT_TRUE(active.has_value());
  EXPECT_EQ(active.value().packet.pts.count(), ms(0).count());
}
