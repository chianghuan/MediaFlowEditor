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

  core::Expected<SourcePacket> next(StreamKind /*kind*/) override {
    {
      std::lock_guard<std::mutex> lock(thread_mutex_);
      last_thread_ = std::this_thread::get_id();
    }
    if (index_ >= pts_.size()) {
      return ErrorCode::container_eof;
    }
    return make_packet(pts_[index_++]);
  }

  core::Status seek(std::chrono::nanoseconds timeline_ts) override {
    ++seek_calls;
    last_seek = timeline_ts;
    index_ = 0;
    while (index_ < pts_.size() && ms(pts_[index_]) < timeline_ts) {
      ++index_;
    }
    return {};
  }

  core::Status flush() override {
    ++flush_calls;
    return {};
  }

  std::thread::id last_thread() {
    std::lock_guard<std::mutex> lock(thread_mutex_);
    return last_thread_;
  }

  int seek_calls = 0;
  int flush_calls = 0;
  std::chrono::nanoseconds last_seek{0};

 private:
  std::vector<std::int64_t> pts_;
  std::size_t index_ = 0;
  std::mutex thread_mutex_;
  std::thread::id last_thread_;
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
