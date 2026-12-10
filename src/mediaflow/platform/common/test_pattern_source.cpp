// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/platform/common/test_pattern_source.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace mediaflow::platform::common {

TestPatternSource::TestPatternSource(std::string_view name, core::Executor& executor,
                                     hal::IGpuContext& context, std::uint32_t width,
                                     std::uint32_t height)
    : core::VideoStage(name, executor),
      context_(context),
      descriptor_{hal::TextureKind::cpu_buffer, hal::PixelFormat::bgra8, width, height} {}

core::Task<core::VideoResult> TestPatternSource::on_execute(const core::VideoToken& token) {
  if (!inputs().empty()) {
    co_return core::VideoResult::failed(core::StageError::invalid_flow);
  }
  if (token.cancelled()) {
    co_return core::VideoResult::cancelled();
  }

  core::BufferHandle handle = context_.texture_pool(descriptor_).acquire();
  if (!handle.valid()) {
    co_return core::VideoResult::failed(core::StageError::execution_failed);
  }
  auto* texture = handle.as<hal::GpuTexture>();
  if (texture == nullptr || texture->native_texture == nullptr) {
    co_return core::VideoResult::failed(core::StageError::execution_failed);
  }
  auto* pixels = static_cast<std::uint8_t*>(const_cast<void*>(texture->native_texture));
  if (pixels == nullptr) {
    co_return core::VideoResult::failed(core::StageError::execution_failed);
  }

  constexpr std::array<std::array<std::uint8_t, 4>, 8> kBars{{
      {255, 255, 255, 255}, {0, 255, 255, 255}, {255, 0, 255, 255},
      {255, 255, 0, 255},   {0, 0, 255, 255},   {0, 255, 0, 255},
      {255, 0, 0, 255},     {0, 0, 0, 255},
  }};
  const std::uint32_t width = descriptor_.width;
  const std::uint32_t height = descriptor_.height;
  const std::int64_t period = static_cast<std::int64_t>(width) + 80;
  const std::int64_t block_x =
      static_cast<std::int64_t>((token.context.id * 5) % period) - 80;
  const std::uint32_t block_y = (token.context.id * 3) % (height + 40);

  for (std::uint32_t y = 0; y < height; ++y) {
    for (std::uint32_t x = 0; x < width; ++x) {
      const std::size_t bar = static_cast<std::size_t>(x) * kBars.size() / width;
      const auto color = kBars[bar];
      const std::size_t index = (static_cast<std::size_t>(y) * width + x) * 4;
      pixels[index] = color[0];
      pixels[index + 1] = color[1];
      pixels[index + 2] = color[2];
      pixels[index + 3] = color[3];

      const bool in_block = static_cast<std::int64_t>(x) >= block_x &&
                            static_cast<std::int64_t>(x) < block_x + 80 &&
                            y + 40 >= block_y && y + 40 < block_y + 40;
      if (in_block) {
        pixels[index] = 255;
        pixels[index + 1] = 255;
        pixels[index + 2] = 255;
      }
    }
  }

  texture->completion_fence = 0;
  texture->color.transfer = hal::TransferFunction::sdr;
  texture->color.matrix = hal::MatrixCoefficients::identity;
  texture->color.range = hal::ColorRange::full;
  texture->color.bit_depth = hal::BitDepth::bit8;
  co_return core::VideoResult::success(core::FrameRef(std::move(handle)));
}

}  // namespace mediaflow::platform::common
