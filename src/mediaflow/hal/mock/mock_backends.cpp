// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/hal/mock/mock_backends.hpp"

#include <chrono>
#include <memory>
#include <string>
#include <utility>

#include "mediaflow/hal/mock/mock_audio_output.hpp"
#include "mediaflow/hal/mock/mock_video_encoder.hpp"

namespace mediaflow::hal {

namespace {

template <class Interface>
std::unique_ptr<core::Backend> wrap(core::BackendKind kind, std::unique_ptr<Interface> backend) {
  return std::make_unique<MockBackendAdapter<Interface>>(kind, std::move(backend));
}

}  // namespace

core::Status register_mock_backends(core::BackendRegistry& registry) {
  using core::BackendKind;
  using Result = core::Expected<std::unique_ptr<core::Backend>>;

  const std::string name(kMockBackendName);

  auto decoder_factory = []() -> Result {
    return Result(wrap(BackendKind::decoder, mediaflow_hal_create_mock_video_decoder(
                                                  std::chrono::milliseconds(2))));
  };
  auto renderer_factory = []() -> Result {
    return Result(wrap(BackendKind::renderer, mediaflow_hal_create_mock_renderer(
                                                  std::chrono::milliseconds(2))));
  };
  auto encoder_factory = []() -> Result {
    return Result(wrap(BackendKind::encoder, std::make_unique<MockVideoEncoder>()));
  };
  auto audio_factory = []() -> Result {
    return Result(wrap(BackendKind::audio_device, std::make_unique<MockAudioOutput>()));
  };

  core::Status status =
      registry.register_backend(BackendKind::decoder, name, std::move(decoder_factory));
  if (!status.ok()) return status;

  status = registry.register_backend(BackendKind::renderer, name, std::move(renderer_factory));
  if (!status.ok()) return status;

  status = registry.register_backend(BackendKind::encoder, name, std::move(encoder_factory));
  if (!status.ok()) return status;

  return registry.register_backend(BackendKind::audio_device, name, std::move(audio_factory));
}

}  // namespace mediaflow::hal
