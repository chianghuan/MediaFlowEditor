// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

#include "mediaflow/core/runtime/audio_stage.hpp"
#include "mediaflow/core/runtime/flow.hpp"
#include "mediaflow/core/runtime/flow_builder.hpp"
#include "mediaflow/core/runtime/flow_compiler.hpp"

namespace mediaflow::core {

using AudioFlowGraph = BasicFlow<AudioRequest, AudioResult>;
using AudioFlowBuilder = BasicFlowBuilder<AudioRequest, AudioResult>;
using AudioFlowBuildResult = BasicFlowBuildResult<AudioRequest, AudioResult>;
using AudioFlowCompiler = BasicFlowCompiler<AudioRequest, AudioResult>;
using AudioFlowUpdateResult = BasicFlowUpdateResult<AudioRequest, AudioResult>;

}  // namespace mediaflow::core
