// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/pipeline/image_source_stage.hpp"

#include <utility>

namespace mediaflow::pipeline {

namespace {

using core::StageError;
using core::VideoResult;

}  // namespace

ImageSourceStage::ImageSourceStage(std::string_view name, core::Executor& executor,
                                   hal::IGpuContext& context,
                                   std::vector<std::unique_ptr<hal::IImageDecoder>> decoders,
                                   std::unordered_map<core::SourceId, std::string> source_paths,
                                   hal::ImageDecodeOptions decode_options)
    : core::VideoStage(name, executor),
      context_(context),
      decoders_(std::move(decoders)),
      source_paths_(std::move(source_paths)),
      decode_options_(decode_options) {}

core::Task<VideoResult> ImageSourceStage::on_execute(const core::VideoToken& token) {
  if (token.cancelled()) {
    co_return VideoResult::cancelled();
  }
  if (token.expired_for_playback()) {
    co_return VideoResult::skipped();
  }
  if (token.clips.empty()) {
    co_return VideoResult::no_material();
  }

  const core::ClipRequest& request = token.clips.front();
  if (const auto cached = cache_.find(request.source); cached != cache_.end()) {
    co_return VideoResult::success(cached->second.texture);
  }

  const auto path_it = source_paths_.find(request.source);
  if (path_it == source_paths_.end() || path_it->second.empty()) {
    co_return VideoResult::failed(StageError::execution_failed);
  }

  core::Expected<hal::DecodedImage> decoded(core::ErrorCode::unsupported_format);
  for (const auto& decoder : decoders_) {
    if (!decoder) {
      continue;
    }
    decoded = decoder->decode_file(path_it->second, decode_options_);
    if (decoded) {
      break;
    }
  }
  if (!decoded || !decoded.value().frame.valid()) {
    co_return VideoResult::failed(StageError::execution_failed);
  }

  hal::DecodedImage image = std::move(decoded.value());
  hal::ExternalTexture external;
  external.native_handle = image.frame.payload();
  external.kind = hal::TextureKind::cpu_buffer;
  external.format = image.format;
  external.width = image.width;
  external.height = image.height;
  external.color = image.color;
  external.owner = image.frame;

  core::Expected<hal::ImportedTexture> imported = context_.import_texture(external);
  if (!imported || !imported.value().frame.valid()) {
    co_return VideoResult::failed(StageError::execution_failed);
  }

  CachedEntry entry;
  entry.texture = std::move(imported.value().frame);
  entry.width = image.width;
  entry.height = image.height;
  core::FrameRef output = entry.texture;
  cache_.emplace(request.source, std::move(entry));
  co_return VideoResult::success(std::move(output));
}

}  // namespace mediaflow::pipeline
