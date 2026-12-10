// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

#include "mediaflow/core/runtime/audio_request.hpp"
#include "mediaflow/core/runtime/stage.hpp"

namespace mediaflow::core {

using AudioStage = BasicStage<AudioRequest, AudioResult>;

}  // namespace mediaflow::core
