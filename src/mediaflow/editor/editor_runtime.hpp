// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 编辑器持有的执行器绑定与共享状态（design D7）。
//
// 生命周期：编辑器拥有本结构，且必须比播放器存活更久；播放器只持有引用。

#include <cstdint>
#include <memory>
#include <unordered_map>

#include "mediaflow/core/backend/backend_registry.hpp"
#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/executor/serial_executor.hpp"
#include "mediaflow/core/executor/thread_pool_executor.hpp"
#include "mediaflow/core/executor/timer_executor.hpp"
#include "mediaflow/core/runtime/clock_source.hpp"
#include "mediaflow/core/runtime/effect_params.hpp"
#include "mediaflow/core/runtime/request.hpp"
#include "mediaflow/core/trace/metrics.hpp"
#include "mediaflow/pipeline/session_budget.hpp"

namespace mediaflow::editor {

struct EditorRuntime {
  explicit EditorRuntime(core::RationalFps fps = core::RationalFps{30, 1}) : clock(fps) {}
  explicit EditorRuntime(std::uint32_t fps) : clock(core::RationalFps{fps, 1}) {}

  core::ThreadPoolExecutor pool;
  // 专属音频线程池：与视频重算力软解/倒放/色转物理隔离，杜绝音频预渲染被视频饿死导致欠载破音。
  core::ThreadPoolExecutor audio_pool{2, "mf-audio"};
  // 控制面：仅驱动线程访问 Transport，内联基底保证同步调用不跨线程。
  core::InlineExecutor control_base;
  core::SerialExecutor control{control_base};
  core::SerialExecutor io{pool};
  core::SerialExecutor color{pool};
  core::SerialExecutor render{pool};
  core::SerialExecutor present{pool};
  core::SerialExecutor token{pool};
  core::SerialExecutor audio{audio_pool};
  core::SerialExecutor audio_mix{audio_pool};
  // 预览呈现定时执行器：仅负责把到期回调投递到 present strand，不直接执行渲染。
  // 声明在 present 之后，析构时先停定时器线程再拆 present 与 pool。
  core::TimerExecutor present_timer{present, "mf-present-tmr"};

  // 每条轨道独占一条解码 strand（基底仍是同一个线程池），使各路解码可并行推进；
  // 同一轨多次建链复用同一条 strand，避免重编译时无限增长。
  core::SerialExecutor& track_executor(core::TrackId track) {
    auto it = track_executors_.find(track);
    if (it == track_executors_.end()) {
      it = track_executors_
               .emplace(track, std::make_unique<core::SerialExecutor>(pool))
               .first;
    }
    return *it->second;
  }

  // 每条轨道独占一条容器 IO strand，使多轨预读与 seek 不再串行互锁。
  core::SerialExecutor& track_io_executor(core::TrackId track) {
    auto it = track_io_executors_.find(track);
    if (it == track_io_executors_.end()) {
      it = track_io_executors_
               .emplace(track, std::make_unique<core::SerialExecutor>(pool))
               .first;
    }
    return *it->second;
  }

  // 每条音频轨道独占一条解码 strand，运行在专属 audio_pool 上与视频彻底隔离。
  core::SerialExecutor& audio_track_executor(core::TrackId track) {
    auto it = audio_track_executors_.find(track);
    if (it == audio_track_executors_.end()) {
      it = audio_track_executors_
               .emplace(track, std::make_unique<core::SerialExecutor>(audio_pool))
               .first;
    }
    return *it->second;
  }
  core::FixedIntervalClock clock;
  core::EffectParamsVersion params;
  // 平台能力工厂：宿主在 attach_surface 前注册硬解/渲染等平台后端，未注册时回落 FFmpeg 软解。
  core::BackendRegistry backends;
  // 宿主注入可观测性采集器；VideoFlow::compile 时透传到 Flow。
  core::Metrics* metrics = nullptr;
  // 全局解码会话预算（默认 12 路，clone() 共享同一实例）：
  // playback / transition 必发（先抢占 prewarm，仍满则超发记账）；prewarm / thumbnail 严格封顶。
  std::shared_ptr<pipeline::DecodeSessionBudget> decode_budget =
      std::make_shared<pipeline::DecodeSessionBudget>(12);

  // 声明在 pool 之后：析构时先销毁各轨 strand，再销毁底层线程池。
  std::unordered_map<core::TrackId, std::unique_ptr<core::SerialExecutor>>
      track_executors_;
  std::unordered_map<core::TrackId, std::unique_ptr<core::SerialExecutor>>
      track_io_executors_;
  std::unordered_map<core::TrackId, std::unique_ptr<core::SerialExecutor>>
      audio_track_executors_;
};

}  // namespace mediaflow::editor
