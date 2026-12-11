// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

#include <utility>

#include "mediaflow/core/runtime/frame_ref.hpp"
#include "mediaflow/core/runtime/exec_result.hpp"

namespace mediaflow::core {

struct VideoResult {
  ExecStatus status = ExecStatus::missing;
  FrameRef frame;
  ExecError error = ExecError::none;

  static VideoResult success(FrameRef frame) {
    return VideoResult{ExecStatus::ok, std::move(frame), ExecError::none};
  }

  static VideoResult missing() { return {}; }

  static VideoResult no_material() {
    return VideoResult{ExecStatus::no_material, {}, ExecError::none};
  }

  static VideoResult end_of_stream() {
    return VideoResult{ExecStatus::end_of_stream, {}, ExecError::none};
  }

  static VideoResult end_of_file() {
    return VideoResult{ExecStatus::end_of_file, {}, ExecError::none};
  }

  static VideoResult skipped() {
    return VideoResult{ExecStatus::skipped, {}, ExecError::none};
  }

  static VideoResult cancelled() {
    return VideoResult{ExecStatus::cancelled, {}, ExecError::none};
  }

  static VideoResult failed(ExecError error) {
    return VideoResult{ExecStatus::failed, {}, error};
  }
};

}  // namespace mediaflow::core
