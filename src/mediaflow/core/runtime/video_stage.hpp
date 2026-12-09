#pragma once

#include "mediaflow/core/runtime/stage.hpp"
#include "mediaflow/core/runtime/video_token.hpp"
#include "mediaflow/core/runtime/video_result.hpp"

namespace mediaflow::core {

using VideoStage = BasicStage<VideoToken, VideoResult>;

}  // namespace mediaflow::core
