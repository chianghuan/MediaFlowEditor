// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 汇点输出端抽象（design D13）。
//
// 播放与导出的模式差异只体现在汇点实现与图组成上：节点不得读取
// output_kind 做分支。两个接口都同步调用，由汇点阶段在其所属执行器上执行。

#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/frame_ref.hpp"
#include "mediaflow/core/runtime/video_token.hpp"

namespace mediaflow::core {

// 播放呈现端：平台渲染后端或测试 mock 实现。不得阻塞播放时钟。
class IFramePresenter {
 public:
  virtual ~IFramePresenter() = default;

  virtual Status present(const VideoToken& token, const FrameRef& frame) = 0;
};

// 导出提交端：编码 / 封装装配层实现。汇点保证按时间递增顺序调用。
class IFrameCommitter {
 public:
  virtual ~IFrameCommitter() = default;

  virtual Status commit(const VideoToken& token, const FrameRef& frame) = 0;

  // 断点续导前调用：确保已提交帧与检查点已持久化。汇点不自动调用，
  // 由控制面在 abort 后、读取检查点之前显式调用。
  virtual Status flush() { return {}; }
};

}  // namespace mediaflow::core
