// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/platform/apple/apple_backends.hpp"

#include <memory>
#include <string>

#include "mediaflow/hal/video_decoder.hpp"
#include "mediaflow/platform/apple/imageio_image_decoder.hpp"
#include "mediaflow/platform/apple/imageio_image_encoder.hpp"
#include "mediaflow/platform/apple/videotoolbox_decoder.hpp"

namespace mediaflow::platform::apple {

core::Status register_apple_backends(core::BackendRegistry& registry) {
  using core::BackendKind;
  using Result = core::Expected<std::unique_ptr<core::Backend>>;

  if (const core::Status s = registry.register_backend(
          BackendKind::decoder, std::string(kVideoToolboxDecoderName), []() -> Result {
            return Result(std::make_unique<hal::VideoDecoderBackend>(
                std::string(kVideoToolboxDecoderName),
                std::make_unique<VideoToolboxVideoDecoder>()));
          });
      !s.ok()) {
    return s;
  }

  if (const core::Status s = registry.register_backend(
          BackendKind::image_decoder, std::string(kImageIOImageDecoderName),
          []() -> Result { return Result(std::make_unique<ImageIOImageDecoder>()); });
      !s.ok()) {
    return s;
  }

  return registry.register_backend(
      BackendKind::image_encoder, std::string(kImageIOImageEncoderName),
      []() -> Result { return Result(std::make_unique<ImageIOImageEncoder>()); });
}

}  // namespace mediaflow::platform::apple
