#pragma once

#include "mediaflow/core/runtime/audio_request.hpp"
#include "mediaflow/core/runtime/stage.hpp"

namespace mediaflow::core {

using AudioStage = BasicStage<AudioRequest, AudioResult>;

}  // namespace mediaflow::core
