// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

#include <utility>
#include <vector>

#include "mediaflow/core/runtime/frame_ref.hpp"
#include "mediaflow/core/runtime/layer_sample.hpp"
#include "mediaflow/core/runtime/stage_result.hpp"

namespace mediaflow::core {

struct VideoResult {
  StageStatus status = StageStatus::missing;
  FrameRef frame;
  std::vector<LayerSample> samples;
  StageError error = StageError::none;

  static VideoResult success(FrameRef frame) {
    return VideoResult{StageStatus::ok, std::move(frame), {}, StageError::none};
  }

  static VideoResult success(std::vector<LayerSample> samples) {
    if (samples.size() > kMaxLayerSamples) {
      return failed(StageError::too_many_samples);
    }
    VideoResult result;
    result.status = StageStatus::ok;
    result.samples = std::move(samples);
    return result;
  }

  static VideoResult missing() { return {}; }

  static VideoResult no_material() {
    return VideoResult{StageStatus::no_material, {}, {}, StageError::none};
  }

  static VideoResult end_of_stream() {
    return VideoResult{StageStatus::end_of_stream, {}, {}, StageError::none};
  }

  static VideoResult end_of_file() {
    return VideoResult{StageStatus::end_of_file, {}, {}, StageError::none};
  }

  static VideoResult skipped() {
    return VideoResult{StageStatus::skipped, {}, {}, StageError::none};
  }

  static VideoResult cancelled() {
    return VideoResult{StageStatus::cancelled, {}, {}, StageError::none};
  }

  static VideoResult failed(StageError error) {
    return VideoResult{StageStatus::failed, {}, {}, error};
  }
};

}  // namespace mediaflow::core
