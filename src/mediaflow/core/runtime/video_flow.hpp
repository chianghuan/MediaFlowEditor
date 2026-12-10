// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

#include "mediaflow/core/runtime/flow_builder.hpp"
#include "mediaflow/core/runtime/flow_compiler.hpp"
#include "mediaflow/core/runtime/video_stage.hpp"

namespace mediaflow::core {

using VideoFlow = BasicFlow<VideoToken, VideoResult>;
using VideoFlowBuildResult = BasicFlowBuildResult<VideoToken, VideoResult>;
using VideoFlowBuilder = BasicFlowBuilder<VideoToken, VideoResult>;
using VideoFlowUpdateResult = BasicFlowUpdateResult<VideoToken, VideoResult>;
using VideoFlowCompiler = BasicFlowCompiler<VideoToken, VideoResult>;

}  // namespace mediaflow::core
