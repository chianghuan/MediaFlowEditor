// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/editor/clip_decode_session.hpp"

namespace mediaflow::editor {

hal::ColorInfo resolve_source_color(const hal::ColorInfo& container, const hal::ColorInfo& decoded,
                                    std::uint32_t width, std::uint32_t height) noexcept {
  hal::ColorInfo out = container;
  if (out.primaries == hal::ColorPrimaries::unspecified &&
      decoded.primaries != hal::ColorPrimaries::unspecified) {
    out.primaries = decoded.primaries;
  }
  if (out.transfer == hal::TransferFunction::unspecified &&
      decoded.transfer != hal::TransferFunction::unspecified) {
    out.transfer = decoded.transfer;
  }
  if ((out.matrix == hal::MatrixCoefficients::unspecified ||
       out.matrix == hal::MatrixCoefficients::identity) &&
      decoded.matrix != hal::MatrixCoefficients::unspecified &&
      decoded.matrix != hal::MatrixCoefficients::identity) {
    out.matrix = decoded.matrix;
  }
  if (out.range == hal::ColorRange::unspecified && decoded.range != hal::ColorRange::unspecified) {
    out.range = decoded.range;
  }
  if (out.bit_depth == hal::BitDepth::unknown && decoded.bit_depth != hal::BitDepth::unknown) {
    out.bit_depth = decoded.bit_depth;
  }
  if (out.range == hal::ColorRange::unspecified) {
    out.range = hal::ColorRange::limited;
  }
  if (out.matrix == hal::MatrixCoefficients::unspecified ||
      out.matrix == hal::MatrixCoefficients::identity) {
    out.matrix = (width >= 1280U || height >= 720U) ? hal::MatrixCoefficients::bt709
                                                    : hal::MatrixCoefficients::bt601;
  }
  if (out.primaries == hal::ColorPrimaries::unspecified) {
    switch (out.matrix) {
      case hal::MatrixCoefficients::bt601:
        out.primaries = hal::ColorPrimaries::bt601;
        break;
      case hal::MatrixCoefficients::bt2020_ncl:
        out.primaries = hal::ColorPrimaries::bt2020;
        break;
      default:
        out.primaries = hal::ColorPrimaries::bt709;
        break;
    }
  }
  if (out.transfer == hal::TransferFunction::unspecified) {
    out.transfer = hal::TransferFunction::sdr;
  }
  if (out.bit_depth == hal::BitDepth::unknown) {
    out.bit_depth = hal::BitDepth::bit8;
  }
  return out;
}

std::optional<pipeline::PixelLayout> pixel_layout_from_decoded(
    hal::DecodedPixelFormat fmt) noexcept {
  switch (fmt) {
    case hal::DecodedPixelFormat::nv12:
      return pipeline::PixelLayout::nv12;
    case hal::DecodedPixelFormat::yuv420p:
      return pipeline::PixelLayout::yuv420p;
    case hal::DecodedPixelFormat::yuv422p:
      return pipeline::PixelLayout::yuv422p;
    case hal::DecodedPixelFormat::yuv444p:
      return pipeline::PixelLayout::yuv444p;
    case hal::DecodedPixelFormat::yuv420p10le:
    case hal::DecodedPixelFormat::unknown:
      return std::nullopt;
  }
  return std::nullopt;
}

std::unique_ptr<hal::IVideoDecoder> create_video_decoder(const core::BackendRegistry& backends,
                                                         const std::string& name,
                                                         bool single_thread) {
  if (!name.empty()) {
    auto created = backends.create(core::BackendKind::decoder, name);
    if (created && created.value() != nullptr) {
      if (auto* adapter = dynamic_cast<hal::VideoDecoderBackend*>(created.value().get());
          adapter != nullptr) {
        if (auto dec = adapter->take_decoder()) {
          return dec;
        }
      }
    }
    return nullptr;
  }
  ffmpeg::SoftDecoderOptions opts;
  if (single_thread) {
    opts.thread_count = 1;
  }
  return std::make_unique<ffmpeg::FFmpegSoftVideoDecoder>(opts);
}

core::Task<void> yield_executor(core::Executor& exec) {
  co_await core::schedule_on(exec);
  co_return;
}

}  // namespace mediaflow::editor
