#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/core/runtime/flow_builder.hpp"
#include "mediaflow/core/runtime/token_pump.hpp"
#include "mediaflow/core/timeline/frame_table.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::byte_buffer_traits;
using mediaflow::core::Executor;
using mediaflow::core::FixedIntervalClock;
using mediaflow::core::FlowBuilder;
using mediaflow::core::FlowBuildResult;
using mediaflow::core::FlowError;
using mediaflow::core::FrameBufferPool;
using mediaflow::core::FrameRef;
using mediaflow::core::InlineExecutor;
using mediaflow::core::Stage;
using mediaflow::core::StageResult;
using mediaflow::core::StageStatus;
using mediaflow::core::Task;
using mediaflow::core::Token;
using mediaflow::core::TokenAdmission;
using mediaflow::core::TokenId;
using mediaflow::core::TokenPump;
using mediaflow::core::TokenPumpConfig;
using mediaflow::core::TrackId;

// 每次执行取一个池化帧，用于验证在途帧数受槽位容量约束。
class FrameSourceStage final : public Stage {
 public:
  FrameSourceStage(std::string_view name, Executor& executor, FrameBufferPool& pool, int value)
      : Stage(name, executor), pool_(pool), value_(value) {}

 protected:
  Task<StageResult> on_execute(const Token&) override {
    auto handle = pool_.acquire();
    *handle.as<int>() = value_;
    co_return StageResult::success(FrameRef(std::move(handle)));
  }

 private:
  FrameBufferPool& pool_;
  int value_;
};

}  // namespace

TEST(TokenPump, WarmupPreRollsCapacityMinusOne) {
  TokenAdmission admission(3);
  FixedIntervalClock clock(25);

  std::vector<Token> tokens;
  std::vector<TokenAdmission::Slot> slots;
  TokenPump pump(admission, clock, [&](Token token, TokenAdmission::Slot slot) {
    tokens.push_back(std::move(token));
    slots.push_back(std::move(slot));
  });

  TokenPumpConfig config;
  config.epoch = 7;
  config.speed = 1.5;
  config.active_tracks = {0, 2};

  EXPECT_EQ(pump.start(config), static_cast<std::size_t>(2));
  EXPECT_TRUE(pump.running());
  EXPECT_EQ(admission.in_flight(), static_cast<std::size_t>(2));
  EXPECT_EQ(pump.issued(), static_cast<std::size_t>(2));
  EXPECT_EQ(pump.next_index(), TokenId{2});

  ASSERT_EQ(tokens.size(), static_cast<std::size_t>(2));
  EXPECT_EQ(tokens[0].id, TokenId{0});
  EXPECT_EQ(tokens[0].timeline_ts, std::chrono::nanoseconds::zero());
  EXPECT_EQ(tokens[1].id, TokenId{1});
  EXPECT_EQ(tokens[1].timeline_ts, std::chrono::milliseconds(40));
  EXPECT_EQ(tokens[1].epoch, std::uint64_t{7});
  EXPECT_NEAR(tokens[1].speed, 1.5, 1e-9);
  EXPECT_EQ(tokens[1].active_tracks, (std::vector<TrackId>{0, 2}));

  // warmup 不等待完成；重复 start 不再发放。
  EXPECT_EQ(pump.start(config), static_cast<std::size_t>(0));
}

TEST(TokenPump, SlotBackpressureDropsFramesWithoutBlocking) {
  TokenAdmission admission(2);
  FixedIntervalClock clock(20);  // 20fps = 50ms

  std::size_t peak_in_flight = 0;
  std::vector<Token> tokens;
  std::vector<TokenAdmission::Slot> slots;
  TokenPump pump(admission, clock, [&](Token token, TokenAdmission::Slot slot) {
    peak_in_flight = std::max(peak_in_flight, admission.in_flight());
    tokens.push_back(std::move(token));
    slots.push_back(std::move(slot));
  });

  EXPECT_EQ(pump.start(TokenPumpConfig{}), static_cast<std::size_t>(1));
  EXPECT_TRUE(pump.pump());
  EXPECT_EQ(admission.in_flight(), static_cast<std::size_t>(2));

  // 槽位已满：时钟继续前进，该帧被丢弃且调用不阻塞。
  EXPECT_FALSE(pump.pump());
  EXPECT_EQ(pump.dropped(), static_cast<std::size_t>(1));
  EXPECT_EQ(pump.next_index(), TokenId{3});
  EXPECT_EQ(admission.in_flight(), static_cast<std::size_t>(2));

  // 下游归还一个槽位后补发；被跳过的时间点不补回。
  slots[0].release();
  EXPECT_EQ(admission.in_flight(), static_cast<std::size_t>(1));
  EXPECT_TRUE(pump.pump());
  ASSERT_EQ(tokens.size(), static_cast<std::size_t>(3));
  EXPECT_EQ(tokens.back().id, TokenId{3});
  EXPECT_EQ(tokens.back().timeline_ts, std::chrono::milliseconds(150));
  EXPECT_TRUE(peak_in_flight <= admission.capacity());
}

TEST(TokenPump, SingleSlotSkipsWarmup) {
  TokenAdmission admission(1);
  FixedIntervalClock clock(25);
  std::vector<TokenAdmission::Slot> slots;
  TokenPump pump(admission, clock, [&](Token, TokenAdmission::Slot slot) {
    slots.push_back(std::move(slot));
  });

  EXPECT_EQ(pump.start(TokenPumpConfig{}), static_cast<std::size_t>(0));
  EXPECT_TRUE(pump.pump());
  EXPECT_EQ(slots.size(), static_cast<std::size_t>(1));
  EXPECT_FALSE(pump.pump());
  EXPECT_EQ(pump.dropped(), static_cast<std::size_t>(1));
}

TEST(TokenPump, ClosedAdmissionStopsPumping) {
  TokenAdmission admission(2);
  FixedIntervalClock clock(25);
  std::size_t issued = 0;
  TokenPump pump(admission, clock,
                 [&](Token, TokenAdmission::Slot) { ++issued; });

  admission.close();
  EXPECT_EQ(pump.start(TokenPumpConfig{}), static_cast<std::size_t>(0));
  EXPECT_FALSE(pump.running());
  EXPECT_FALSE(pump.pump());
  EXPECT_EQ(issued, static_cast<std::size_t>(0));
  EXPECT_EQ(pump.dropped(), static_cast<std::size_t>(0));
}

TEST(TokenPump, StopHaltsFurtherTokens) {
  TokenAdmission admission(2);
  FixedIntervalClock clock(25);
  std::size_t issued = 0;
  TokenPump pump(admission, clock,
                 [&](Token, TokenAdmission::Slot) { ++issued; });

  EXPECT_EQ(pump.start(TokenPumpConfig{}), static_cast<std::size_t>(1));
  pump.stop();
  EXPECT_FALSE(pump.running());
  EXPECT_FALSE(pump.pump());
  EXPECT_EQ(issued, static_cast<std::size_t>(1));
}

TEST(TokenPump, RestartRebasesFrameIndexAndKeepsCadence) {
  using namespace std::chrono;

  TokenAdmission admission(3);
  FixedIntervalClock clock(25);  // 40ms/帧

  std::vector<Token> tokens;
  std::vector<TokenAdmission::Slot> slots;
  TokenPump pump(admission, clock, [&](Token token, TokenAdmission::Slot slot) {
    tokens.push_back(std::move(token));
    slots.push_back(std::move(slot));
  });

  TokenPumpConfig config;
  config.epoch = 1;
  EXPECT_EQ(pump.start(config), static_cast<std::size_t>(2));
  pump.stop();
  ASSERT_EQ(tokens.size(), static_cast<std::size_t>(2));

  // 停泵后释放旧会话在途槽位，新会话才能重新预卷。
  slots.clear();
  EXPECT_EQ(admission.in_flight(), static_cast<std::size_t>(0));

  // 以帧号 10 重定基准：帧号与时间戳都从该处续起，统计量保持累计。
  config.epoch = 2;
  EXPECT_EQ(pump.restart(config, TokenId{10}), static_cast<std::size_t>(2));
  EXPECT_TRUE(pump.running());
  EXPECT_EQ(pump.next_index(), TokenId{12});
  EXPECT_TRUE(pump.pump());
  EXPECT_EQ(pump.next_index(), TokenId{13});
  EXPECT_EQ(pump.issued(), static_cast<std::size_t>(5));

  ASSERT_EQ(tokens.size(), static_cast<std::size_t>(5));
  EXPECT_EQ(tokens[2].id, TokenId{10});
  EXPECT_EQ(tokens[2].timeline_ts, milliseconds(400));
  EXPECT_EQ(tokens[3].id, TokenId{11});
  EXPECT_EQ(tokens[3].timeline_ts, milliseconds(440));
  EXPECT_EQ(tokens[4].id, TokenId{12});
  EXPECT_EQ(tokens[4].timeline_ts, milliseconds(480));
  EXPECT_EQ(tokens[4].epoch, std::uint64_t{2});

  // 帧号严格递增无重复；会话内时间戳按同一帧间隔连续。
  for (std::size_t index = 1; index < tokens.size(); ++index) {
    EXPECT_TRUE(tokens[index].id > tokens[index - 1].id);
  }
  EXPECT_EQ(tokens[1].timeline_ts - tokens[0].timeline_ts, clock.frame_interval());
  EXPECT_EQ(tokens[3].timeline_ts - tokens[2].timeline_ts, clock.frame_interval());
  EXPECT_EQ(tokens[4].timeline_ts - tokens[3].timeline_ts, clock.frame_interval());
}

TEST(TokenPump, RestartFromSameIndexStartsNewSession) {
  TokenAdmission admission(1);
  FixedIntervalClock clock(25);
  std::vector<Token> tokens;
  std::vector<TokenAdmission::Slot> slots;
  TokenPump pump(admission, clock, [&](Token token, TokenAdmission::Slot slot) {
    tokens.push_back(std::move(token));
    slots.push_back(std::move(slot));
  });

  EXPECT_EQ(pump.start(TokenPumpConfig{}), static_cast<std::size_t>(0));
  EXPECT_TRUE(pump.pump());
  slots.clear();

  // 停止后以帧号 0 重开（循环语义）：帧号与时间戳回到起点。
  pump.stop();
  EXPECT_EQ(pump.restart(TokenPumpConfig{}, TokenId{0}), static_cast<std::size_t>(0));
  EXPECT_TRUE(pump.pump());
  ASSERT_EQ(tokens.size(), static_cast<std::size_t>(2));
  EXPECT_EQ(tokens[1].id, TokenId{0});
  EXPECT_EQ(tokens[1].timeline_ts, std::chrono::nanoseconds::zero());
}

TEST(FixedIntervalClock, RationalFrameTimesDoNotDrift) {
  using namespace std::chrono;

  FixedIntervalClock clock30(30);
  EXPECT_EQ(clock30.timestamp(0), nanoseconds::zero());
  EXPECT_EQ(clock30.timestamp(1), nanoseconds(33'333'333));
  EXPECT_EQ(clock30.timestamp(300), seconds(10));
  EXPECT_EQ(clock30.timestamp(108000), hours(1));
  EXPECT_EQ(clock30.frame_interval(), nanoseconds(33'333'333));

  // NTSC 29.97fps：按帧独立取整，30'000 帧恰好是 1001 秒。
  FixedIntervalClock ntsc(30000, 1001);
  EXPECT_EQ(ntsc.timestamp(1), nanoseconds(33'366'666));
  EXPECT_EQ(ntsc.timestamp(30000), seconds(1001));
}

TEST(FixedIntervalClock, AdjacentTokenTimesUseExactRationalCadence) {
  using namespace std::chrono;

  constexpr struct Rate {
    std::uint32_t numerator;
    std::uint32_t denominator;
  } rates[] = {{1, 1}, {24, 1}, {24000, 1001}, {30000, 1001}, {60000, 1001}, {1000, 1}};

  for (const Rate rate : rates) {
    FixedIntervalClock clock(rate.numerator, rate.denominator);
    for (std::uint64_t index = 0; index < 256; ++index) {
      const auto expected = [](std::uint64_t frame, Rate value) {
        return nanoseconds(static_cast<nanoseconds::rep>(
            frame * value.denominator * 1'000'000'000ULL / value.numerator));
      };
      const nanoseconds current = expected(index, rate);
      const nanoseconds next = expected(index + 1, rate);
      EXPECT_EQ(clock.timestamp(index), current);
      EXPECT_EQ(clock.timestamp(index + 1) - clock.timestamp(index), next - current);
    }
  }
}

TEST(FixedIntervalClock, BoundarySelectsNewFrame) {
  using namespace std::chrono;

  const std::vector<mediaflow::core::FrameEntry> frames{
      {nanoseconds::zero(), seconds(10)},
      {seconds(10), nanoseconds(33'333'333)},
  };

  FixedIntervalClock clock(30);
  EXPECT_EQ(mediaflow::core::select_frame(frames, clock.timestamp(300)),
            static_cast<std::size_t>(1));

  // 旧实现按 33'333'333ns 累加，10s 处只有 9'999'999'900ns，会错选前一帧。
  EXPECT_EQ(mediaflow::core::select_frame(frames, nanoseconds(9'999'999'900)),
            static_cast<std::size_t>(0));
}

TEST(TokenPump, InFlightFramesBoundedBySlotCapacity) {
  InlineExecutor executor;
  FrameBufferPool pool(byte_buffer_traits(sizeof(int)), 8);
  FlowBuilder builder;
  auto& source = builder.add_stage<FrameSourceStage>("source", executor, pool, 1);
  EXPECT_EQ(builder.set_output(source), FlowError::none);
  FlowBuildResult built = builder.build();
  EXPECT_TRUE(built.ok());
  mediaflow::core::Flow flow = std::move(built.flow);

  TokenAdmission admission(3);
  FixedIntervalClock clock(25);

  std::vector<FrameRef> frames;
  std::vector<TokenAdmission::Slot> slots;
  std::size_t peak_live = 0;
  TokenPump pump(admission, clock, [&](Token token, TokenAdmission::Slot slot) {
    const StageResult result = mediaflow::core::sync_wait(flow.execute(token));
    EXPECT_EQ(result.status, StageStatus::ok);
    frames.push_back(result.frame);
    slots.push_back(std::move(slot));
    peak_live = std::max(peak_live, pool.live_count());
  });

  // 预卷 2 个、再补 1 个即达到容量上限；随后无槽可用。
  EXPECT_EQ(pump.start(TokenPumpConfig{}), static_cast<std::size_t>(2));
  EXPECT_EQ(pool.live_count(), static_cast<std::size_t>(2));
  EXPECT_TRUE(pump.pump());
  EXPECT_EQ(pool.live_count(), static_cast<std::size_t>(3));
  EXPECT_FALSE(pump.pump());
  EXPECT_EQ(pump.dropped(), static_cast<std::size_t>(1));

  // 在途帧峰值不超过槽位容量，即内存上界 = K × 单帧尺寸。
  EXPECT_TRUE(peak_live <= admission.capacity());

  // 下游完成后归还全部槽位与帧，池回到零在途。
  slots.clear();
  frames.clear();
  EXPECT_EQ(admission.in_flight(), static_cast<std::size_t>(0));
  EXPECT_EQ(pool.live_count(), static_cast<std::size_t>(0));
}
