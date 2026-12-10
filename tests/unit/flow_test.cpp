// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <cstddef>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/executor/serial_executor.hpp"
#include "mediaflow/core/executor/thread_pool_executor.hpp"
#include "mediaflow/core/runtime/video_flow.hpp"
#include "support/coroutine_test_support.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::BufferHandle;
using mediaflow::core::Executor;
using mediaflow::core::FrameBufferPool;
using mediaflow::core::FrameRef;
using mediaflow::core::VideoFlowBuilder;
using mediaflow::core::FlowError;
using mediaflow::core::InlineExecutor;
using mediaflow::core::VideoStage;
using mediaflow::core::StageError;
using mediaflow::core::VideoResult;
using mediaflow::core::StageStatus;
using mediaflow::core::SerialExecutor;
using mediaflow::core::Task;
using mediaflow::core::ThreadPoolExecutor;
using mediaflow::core::VideoToken;
using mediaflow::core::TokenId;
using mediaflow::core::byte_buffer_traits;

FrameBufferPool& test_frame_pool() {
  static FrameBufferPool pool(byte_buffer_traits(sizeof(int)), 16);
  return pool;
}

FrameRef make_frame(int value) {
  BufferHandle handle = test_frame_pool().acquire();
  *handle.as<int>() = value;
  return FrameRef(std::move(handle));
}

class StubStage final : public VideoStage {
 public:
  StubStage(std::string_view name, Executor& executor, FrameRef frame = {})
      : VideoStage(name, executor), frame_(std::move(frame)) {}

  int calls = 0;
  bool entered_on_executor = false;
  bool returned_on_executor = false;
  TokenId observed_token = 0;

 protected:
  Task<VideoResult> on_execute(const VideoToken& token) override {
    ++calls;
    observed_token = token.context.id;
    entered_on_executor = executor().is_current();
    if (inputs().empty()) {
      co_return VideoResult::success(frame_);
    }

    VideoResult result = co_await execute_input(0, token);
    returned_on_executor = executor().is_current();
    co_return result;
  }

 private:
  FrameRef frame_;
};

class JoinStubStage final : public VideoStage {
 public:
  JoinStubStage(std::string_view name, Executor& executor, FrameRef frame)
      : VideoStage(name, executor), frame_(std::move(frame)) {}

  std::vector<const void*> received;

 protected:
  Task<VideoResult> on_execute(const VideoToken& token) override {
    for (std::size_t index = 0; index < inputs().size(); ++index) {
      VideoResult result = co_await execute_input(index, token);
      received.push_back(result.frame.payload());
    }
    co_return VideoResult::success(frame_);
  }

 private:
  FrameRef frame_;
};

}  // namespace

TEST(RuntimeFlow, BuildsAndExecutesPersistentDag) {
  ThreadPoolExecutor pool(2);
  SerialExecutor source_strand(pool);
  SerialExecutor processing_strand(pool);
  FrameRef frame = make_frame(42);

  VideoFlowBuilder builder;
  auto& source = builder.add_stage<StubStage>("source", source_strand, frame);
  auto& transform = builder.add_stage<StubStage>("transform", processing_strand);
  auto& sink = builder.add_stage<StubStage>("sink", processing_strand);
  EXPECT_EQ(builder.connect(source, transform), FlowError::none);
  EXPECT_EQ(builder.connect(transform, sink), FlowError::none);
  EXPECT_EQ(builder.set_output(sink), FlowError::none);

  auto built = builder.build();
  ASSERT_TRUE(built.ok());
  EXPECT_EQ(built.flow.stage_count(), static_cast<std::size_t>(3));
  EXPECT_EQ(built.flow.output(), &sink);
  ASSERT_EQ(transform.inputs().size(), static_cast<std::size_t>(1));
  EXPECT_EQ(transform.inputs()[0], &source);
  ASSERT_EQ(sink.inputs().size(), static_cast<std::size_t>(1));
  EXPECT_EQ(sink.inputs()[0], &transform);

  VideoToken token;
  token.context.id = 17;
  token.context.epoch = 3;
  token.timeline_ts = std::chrono::milliseconds(40);
  VideoResult result = mediaflow::test::wait_on(processing_strand, built.flow.execute(token));
  EXPECT_EQ(result.status, StageStatus::ok);
  EXPECT_EQ(result.frame.payload(), frame.payload());
  EXPECT_EQ(source.calls, 1);
  EXPECT_EQ(transform.calls, 1);
  EXPECT_EQ(sink.calls, 1);
  EXPECT_EQ(source.observed_token, static_cast<TokenId>(17));
  EXPECT_TRUE(source.entered_on_executor);
  EXPECT_TRUE(transform.entered_on_executor);
  EXPECT_TRUE(transform.returned_on_executor);
  EXPECT_TRUE(sink.entered_on_executor);
  EXPECT_TRUE(sink.returned_on_executor);
}

TEST(RuntimeVideoFlowBuilder, RejectsInvalidTopology) {
  InlineExecutor executor;
  StubStage external("external", executor);

  VideoFlowBuilder builder;
  auto& source = builder.add_stage<StubStage>("source", executor);
  auto& transform = builder.add_stage<StubStage>("transform", executor);
  auto& sink = builder.add_stage<StubStage>("sink", executor);

  EXPECT_EQ(builder.connect(source, transform), FlowError::none);
  EXPECT_EQ(builder.connect(transform, sink), FlowError::none);
  EXPECT_EQ(builder.connect(source, transform), FlowError::duplicate_input);
  EXPECT_EQ(builder.connect(sink, source), FlowError::cycle);
  EXPECT_EQ(builder.connect(source, external), FlowError::unknown_stage);
  EXPECT_EQ(builder.set_output(external), FlowError::unknown_stage);

  auto missing_output = builder.build();
  EXPECT_EQ(missing_output.error, FlowError::no_output);
  VideoResult result = mediaflow::core::sync_wait(missing_output.flow.execute(VideoToken{}));
  EXPECT_EQ(result.status, StageStatus::failed);
  EXPECT_EQ(result.error, StageError::invalid_flow);
}

TEST(RuntimeFlow, PreservesMultiInputConnectionOrder) {
  InlineExecutor executor;
  FrameRef first_frame = make_frame(1);
  FrameRef second_frame = make_frame(2);
  FrameRef output_frame = make_frame(3);

  VideoFlowBuilder builder;
  auto& first = builder.add_stage<StubStage>("first", executor, first_frame);
  auto& second = builder.add_stage<StubStage>("second", executor, second_frame);
  auto& join = builder.add_stage<JoinStubStage>("join", executor, output_frame);
  EXPECT_EQ(builder.connect(first, join), FlowError::none);
  EXPECT_EQ(builder.connect(second, join), FlowError::none);
  EXPECT_EQ(builder.set_output(join), FlowError::none);

  auto built = builder.build();
  ASSERT_TRUE(built.ok());
  VideoResult result = mediaflow::core::sync_wait(built.flow.execute(VideoToken{}));
  EXPECT_EQ(result.status, StageStatus::ok);
  EXPECT_EQ(result.frame.payload(), output_frame.payload());
  ASSERT_EQ(join.received.size(), static_cast<std::size_t>(2));
  EXPECT_EQ(join.received[0], first_frame.payload());
  EXPECT_EQ(join.received[1], second_frame.payload());
}
