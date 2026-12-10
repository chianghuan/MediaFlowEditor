#include "mediaflow/platform/apple/apple_backends.hpp"

#include <memory>
#include <string>

#include "mediaflow/hal/video_decoder.hpp"
#include "mediaflow/platform/apple/videotoolbox_decoder.hpp"

namespace mediaflow::platform::apple {

core::Status register_apple_backends(core::BackendRegistry& registry) {
  using core::BackendKind;
  using Result = core::Expected<std::unique_ptr<core::Backend>>;

  return registry.register_backend(
      BackendKind::decoder, std::string(kVideoToolboxDecoderName), []() -> Result {
        return Result(std::make_unique<hal::VideoDecoderBackend>(
            std::string(kVideoToolboxDecoderName), std::make_unique<VideoToolboxVideoDecoder>()));
      });
}

}  // namespace mediaflow::platform::apple
