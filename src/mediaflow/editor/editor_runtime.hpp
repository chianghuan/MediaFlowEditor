#pragma once

// 编辑器持有的执行器绑定与共享状态（design D7）。
//
// 生命周期：编辑器拥有本结构，且必须比播放器存活更久；播放器只持有引用。

#include <cstdint>

#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/executor/serial_executor.hpp"
#include "mediaflow/core/executor/thread_pool_executor.hpp"
#include "mediaflow/core/runtime/clock_source.hpp"
#include "mediaflow/core/runtime/effect_params.hpp"

namespace mediaflow::editor {

struct EditorRuntime {
  explicit EditorRuntime(std::uint32_t fps) : clock(fps) {}

  core::ThreadPoolExecutor pool;
  // 控制面：仅驱动线程访问 Transport，内联基底保证同步调用不跨线程。
  core::InlineExecutor control_base;
  core::SerialExecutor control{control_base};
  core::SerialExecutor io{pool};
  core::SerialExecutor decode{pool};
  core::SerialExecutor color{pool};
  core::SerialExecutor render{pool};
  core::SerialExecutor present{pool};
  core::SerialExecutor token{pool};
  core::FixedIntervalClock clock;
  core::EffectParamsVersion params;
};

}  // namespace mediaflow::editor
