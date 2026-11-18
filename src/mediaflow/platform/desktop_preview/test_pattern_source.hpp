#pragma once

#include <cstdint>
#include <string_view>

#include "mediaflow/core/runtime/stage.hpp"
#include "mediaflow/hal/renderer.hpp"

namespace mediaflow::platform::desktop_preview {

class TestPatternSource final : public core::Stage {
 public:
  TestPatternSource(std::string_view name, core::Executor& executor,
                    hal::IGpuContext& context, std::uint32_t width,
                    std::uint32_t height);

 protected:
  core::Task<core::StageResult> on_execute(const core::Token& token) override;

 private:
  hal::IGpuContext& context_;
  hal::TextureDescriptor descriptor_;
};

}  // namespace mediaflow::platform::desktop_preview
