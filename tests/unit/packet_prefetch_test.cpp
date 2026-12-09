#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/detached.hpp"
#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/executor/thread_pool_executor.hpp"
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
  (void)core::spawn([&]() -> core::Task<void> {
    core::Expected<SourcePacket> packet = co_await prefetch.next();
    {
      std::lock_guard<std::mutex> lock(mutex);
      received = packet ? packet.value().packet.pts.count() : -1;
      done = true;
    }
    done_cv.notify_one();
  }());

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

  (void)core::spawn([&]() -> core::Task<void> {
    core::Expected<SourcePacket> packet = co_await prefetch.next();
    {
      std::lock_guard<std::mutex> lock(mutex);
      received = packet ? packet.value().packet.pts.count() : -1;
      done = true;
    }
    done_cv.notify_one();
  }());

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

  (void)core::spawn([&]() -> core::Task<void> {
    core::Expected<SourcePacket> packet = co_await prefetch.next();
    {
      std::lock_guard<std::mutex> lock(mutex);
      result_error = packet ? ErrorCode::none : packet.error();
      done = true;
    }
    done_cv.notify_one();
  }());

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
