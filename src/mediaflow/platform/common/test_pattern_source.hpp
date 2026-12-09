#pragma once

#include <cstdint>
#include <string_view>

#include "mediaflow/core/runtime/video_stage.hpp"
#include "mediaflow/hal/renderer.hpp"

namespace mediaflow::platform::common {

class TestPatternSource final : public core::VideoStage {
 public:
  TestPatternSource(std::string_view name, core::Executor& executor,
                    hal::IGpuContext& context, std::uint32_t width,
                    std::uint32_t height);

 protected:
  core::Task<core::VideoResult> on_execute(const core::VideoToken& token) override;

 private:
  hal::IGpuContext& context_;
  hal::TextureDescriptor descriptor_;
};

}  // namespace mediaflow::platform::common
