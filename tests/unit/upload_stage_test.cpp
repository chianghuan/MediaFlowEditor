// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <utility>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/core/runtime/video_flow.hpp"
#include "mediaflow/hal/mock/mock_backends.hpp"
#include "mediaflow/hal/renderer.hpp"
#include "mediaflow/pipeline/upload_stage.hpp"
#include "support/test_framework.hpp"

namespace {

namespace core = mediaflow::core;
namespace hal = mediaflow::hal;

using mediaflow::pipeline::UploadConfig;
using mediaflow::pipeline::UploadStage;

class FrameSourceStage final : public core::VideoStage {
 public:
  FrameSourceStage(core::Executor& executor, core::FrameRef frame)
      : core::VideoStage("frame-source", executor), frame_(std::move(frame)) {}

 protected:
  core::Task<core::VideoResult> on_execute(const core::VideoToken& /*token*/) override {
    co_return core::VideoResult::success(frame_);
  }

 private:
  core::FrameRef frame_;
};

hal::TextureDescriptor rgba8_descriptor() {
  return hal::TextureDescriptor{hal::TextureKind::platform_buffer, hal::PixelFormat::rgba8, 4, 4};
}

UploadConfig make_config(hal::TextureKind input_kind) {
  UploadConfig config;
  config.texture = rgba8_descriptor();
  config.input_kind = input_kind;
  return config;
}

}  // namespace

TEST(UploadStage, ImportsTextureWithoutCopyingFrame) {
  core::InlineExecutor executor;
  core::FrameBufferPool bytes(core::byte_buffer_traits(4 * 4 * 4));
  std::unique_ptr<hal::IRenderer> renderer =
      hal::mediaflow_hal_create_mock_renderer(std::chrono::milliseconds(1));
  hal::IGpuContext& context = renderer->context();

  core::BufferHandle handle = bytes.acquire();
  ASSERT_TRUE(handle.valid());
  std::memset(handle.data(), 0x5a, handle.size());
  const core::FrameRef source_frame{std::move(handle)};
  const void* source_payload = source_frame.payload();

  core::VideoFlowBuilder builder;
  auto& source = builder.add_stage<FrameSourceStage>(executor, source_frame);
  auto& upload = builder.add_stage<UploadStage>("upload", executor, context,
                                                make_config(hal::TextureKind::platform_buffer));
  ASSERT_EQ(builder.connect(source, upload), core::FlowError::none);
  ASSERT_EQ(builder.set_output(upload), core::FlowError::none);

  core::VideoFlowBuildResult built = builder.build();
  ASSERT_TRUE(built.ok());

  core::VideoToken token;
  token.context.epoch = 1;
  const core::VideoResult result = core::sync_wait(built.flow.execute(token));
  ASSERT_EQ(result.status, core::StageStatus::ok);
  ASSERT_TRUE(result.frame.valid());

  const auto* texture = result.frame.as<hal::GpuTexture>();
  ASSERT_TRUE(texture != nullptr);
  // 零拷贝：导入产物直接引用解码载荷，而不是复制出的新字节块。
  EXPECT_TRUE(texture->native_texture == source_payload);
  EXPECT_EQ(texture->width, 4u);
  EXPECT_EQ(texture->height, 4u);
  EXPECT_EQ(texture->kind, hal::TextureKind::platform_buffer);
  EXPECT_EQ(texture->format, hal::PixelFormat::rgba8);
  // 纹理载荷是元数据结构体，payload_size 为 0。
  EXPECT_EQ(result.frame.size(), 0u);

  // 字节池只被源阶段取用一次，导入路径没有额外申请整帧缓冲。
  EXPECT_EQ(bytes.acquired_count(), 1u);
  EXPECT_EQ(bytes.fabricated_count(), 1u);

  core::FrameBufferPool& textures = context.texture_pool(rgba8_descriptor());
  EXPECT_EQ(textures.acquired_count(), 1u);
  EXPECT_EQ(textures.fabricated_count(), 1u);
  // 同一池键必须复用同一个池。
  EXPECT_TRUE(&context.texture_pool(rgba8_descriptor()) == &textures);
}

TEST(UploadStage, ImportedTextureKeepsSourceAliveAfterFlowDestroyed) {
  core::InlineExecutor executor;
  core::FrameBufferPool bytes(core::byte_buffer_traits(4 * 4 * 4), 0);
  std::unique_ptr<hal::IRenderer> renderer =
      hal::mediaflow_hal_create_mock_renderer(std::chrono::milliseconds(1));
  hal::IGpuContext& context = renderer->context();
  core::VideoResult result;
  const void* source_payload = nullptr;

  {
    core::FrameRef source_frame{bytes.acquire()};
    ASSERT_TRUE(source_frame.valid());
    source_payload = source_frame.payload();
    core::VideoFlowBuilder builder;
    auto& source = builder.add_stage<FrameSourceStage>(executor, std::move(source_frame));
    auto& upload = builder.add_stage<UploadStage>(
        "upload", executor, context, make_config(hal::TextureKind::platform_buffer));
    ASSERT_EQ(builder.connect(source, upload), core::FlowError::none);
    ASSERT_EQ(builder.set_output(upload), core::FlowError::none);
    core::VideoFlowBuildResult built = builder.build();
    ASSERT_TRUE(built.ok());

    core::VideoToken token;
    token.context.epoch = 1;
    result = core::sync_wait(built.flow.execute(token));
  }

  ASSERT_EQ(result.status, core::StageStatus::ok);
  ASSERT_TRUE(result.frame.valid());
  const auto* texture = result.frame.as<hal::GpuTexture>();
  ASSERT_TRUE(texture != nullptr);
  EXPECT_TRUE(texture->native_texture == source_payload);
  EXPECT_EQ(bytes.live_count(), std::size_t{1});
}

TEST(UploadStage, ReportsFailureWhenImportPathUnsupported) {
  core::InlineExecutor executor;
  core::FrameBufferPool bytes(core::byte_buffer_traits(4 * 4 * 4));
  std::unique_ptr<hal::IRenderer> renderer =
      hal::mediaflow_hal_create_mock_renderer(std::chrono::milliseconds(1));
  hal::IGpuContext& context = renderer->context();

  const core::FrameRef source_frame{bytes.acquire()};

  core::VideoFlowBuilder builder;
  auto& source = builder.add_stage<FrameSourceStage>(executor, source_frame);
  auto& upload = builder.add_stage<UploadStage>("upload", executor, context,
                                                make_config(hal::TextureKind::cpu_buffer));
  ASSERT_EQ(builder.connect(source, upload), core::FlowError::none);
  ASSERT_EQ(builder.set_output(upload), core::FlowError::none);

  core::VideoFlowBuildResult built = builder.build();
  ASSERT_TRUE(built.ok());

  core::VideoToken token;
  token.context.epoch = 1;
  const core::VideoResult result = core::sync_wait(built.flow.execute(token));
  EXPECT_EQ(result.status, core::StageStatus::failed);
  EXPECT_EQ(result.error, core::StageError::execution_failed);
  // 导入失败不静默拷贝：没有向纹理池取任何缓冲。
  EXPECT_EQ(context.texture_pool(rgba8_descriptor()).acquired_count(), 0u);
}
