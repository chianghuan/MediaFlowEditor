// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/platform/windows/windows_backends.hpp"

#include <memory>
#include <string>

#include "mediaflow/platform/windows/wic_image_decoder.hpp"

namespace mediaflow::platform::windows {

core::Status register_windows_backends(core::BackendRegistry& registry) {
  using core::BackendKind;
  using Result = core::Expected<std::unique_ptr<core::Backend>>;

  return registry.register_backend(
      BackendKind::image_decoder, std::string(kWicImageDecoderName),
      []() -> Result { return Result(std::make_unique<WicImageDecoder>()); });
}

}  // namespace mediaflow::platform::windows
