// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/editor/media_extract.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/platform/atomic_file.hpp"
#include "mediaflow/draft/draft_asset.hpp"
#include "mediaflow/editor/editor.hpp"
#include "mediaflow/editor/media_probe.hpp"
#include "mediaflow/ffmpeg/audio_encoder.hpp"
#include "mediaflow/ffmpeg/multi_stream_reader.hpp"
#include "mediaflow/ffmpeg/muxer.hpp"
#include "mediaflow/ffmpeg/sample_converter.hpp"
#include "mediaflow/ffmpeg/soft_audio_decoder.hpp"

namespace mediaflow::editor {

namespace {

using core::ErrorCode;
using core::Expected;
using core::SourceId;
using core::Status;

std::string escape_json(std::string_view text) {
  std::string out;
  out.reserve(text.size() + 8);
  for (const char ch : text) {
    if (ch == '\\' || ch == '"') {
      out.push_back('\\');
    }
    out.push_back(ch);
  }
  return out;
}

Status atomic_replace_path(const std::filesystem::path& staged,
                           const std::filesystem::path& target) {
  const Status replaced = core::atomic_replace_file(staged, target);
  if (!replaced.ok()) {
    std::error_code ec;
    std::filesystem::remove(staged, ec);
  }
  return replaced;
}

class SingleFileOpener final : public draft::AssetOpener {
 public:
  Expected<SourceId> open(std::string_view /*asset_id*/, std::string_view resolved_path) override {
    if (!std::filesystem::exists(core::utf8_to_path(resolved_path))) {
      return ErrorCode::container_open_failed;
    }
    return SourceId{1};
  }
};

struct GrabSession {
  SingleFileOpener opener;
  std::unique_ptr<MediaFlowEditor> editor;
};

Expected<std::unique_ptr<GrabSession>> open_single_asset_grabber(std::string_view media_path) {
  if (media_path.empty()) {
    return ErrorCode::invalid_argument;
  }
  const Expected<MediaProbe> probed = probe_media(media_path);
  if (!probed) {
    return probed.error();
  }
  const MediaProbe& info = probed.value();
  if (!info.has_video() || info.width == 0 || info.height == 0) {
    return ErrorCode::unsupported_format;
  }

  const std::filesystem::path abs_path = std::filesystem::absolute(core::utf8_to_path(media_path));
  const std::string root = core::path_to_utf8(abs_path.parent_path());
  const std::string filename = escape_json(core::path_to_utf8(abs_path.filename()));

  const std::int64_t end_ms =
      info.kind == MediaKind::image
          ? 1000
          : std::max<std::int64_t>(
                100, std::chrono::duration_cast<std::chrono::milliseconds>(info.duration).count());

  std::string draft_json;
  if (info.kind == MediaKind::image) {
    draft_json = R"json({"version":1,"canvas":{"width":)json" + std::to_string(info.width) +
                 R"json(,"height":)json" + std::to_string(info.height) +
                 R"json(},"assets":[{"id":"a","path":")json" + filename +
                 R"json("}],"tracks":[{"id":"v1","kind":"video","clips":[{"type":"image","asset":"a","timeline":{"start":0,"end":)json" +
                 std::to_string(end_ms) + R"json(}}]}]})json";
  } else {
    draft_json = R"json({"version":1,"canvas":{"width":)json" + std::to_string(info.width) +
                 R"json(,"height":)json" + std::to_string(info.height) +
                 R"json(},"assets":[{"id":"a","path":")json" + filename +
                 R"json("}],"tracks":[{"id":"v1","kind":"video","clips":[{"type":"video","asset":"a","volume":0,"timeline":{"start":0,"end":)json" +
                 std::to_string(end_ms) + R"json(},"source":{"in":0,"out":)json" +
                 std::to_string(end_ms) + R"json(}}]}]})json";
  }

  auto session = std::make_unique<GrabSession>();
  Expected<std::unique_ptr<MediaFlowEditor>> created =
      MediaFlowEditor::create(EditorConfig{root, &session->opener});
  if (!created) {
    return created.error();
  }
  session->editor = std::move(created.value());
  if (const Status loaded = session->editor->load(draft_json); !loaded.ok()) {
    return loaded.error();
  }
  if (const Status attached = session->editor->attach_grabber(); !attached.ok()) {
    return attached.error();
  }
  return session;
}

}  // namespace

Status extract_audio(std::string_view media_path, std::string_view output_path,
                     const ExtractAudioOptions& options) {
  if (media_path.empty() || output_path.empty() || options.start < std::chrono::nanoseconds::zero()) {
    return ErrorCode::invalid_argument;
  }
  if (options.end > std::chrono::nanoseconds::zero() && options.end <= options.start) {
    return ErrorCode::invalid_argument;
  }

  ffmpeg::ReaderOptions reader_opts;
  reader_opts.subscribed_kinds = 1U << static_cast<unsigned>(hal::StreamKind::audio);
  ffmpeg::MultiStreamReader reader(reader_opts);
  Expected<ffmpeg::ContainerInfo> opened = reader.open(std::string(media_path));
  if (!opened) {
    return opened.error();
  }

  const ffmpeg::ContainerInfo& container = opened.value();
  if (!container.audio_stream_index.has_value()) {
    return ErrorCode::unsupported_format;
  }
  const ffmpeg::StreamInfo* audio_stream = nullptr;
  for (const ffmpeg::StreamInfo& s : container.streams) {
    if (s.kind == hal::StreamKind::audio && s.stream_index == container.audio_stream_index.value()) {
      audio_stream = &s;
      break;
    }
  }
  if (audio_stream == nullptr || audio_stream->audio.sample_rate == 0 ||
      audio_stream->audio.channel_count == 0) {
    return ErrorCode::unsupported_format;
  }

  ffmpeg::FFmpegSoftAudioDecoder decoder;
  ffmpeg::SoftAudioDecoderConfig dec_cfg;
  dec_cfg.codec = audio_stream->audio.codec_name;
  dec_cfg.parameter_sets = audio_stream->audio.parameter_sets;
  if (const Status cfg_st = decoder.configure(dec_cfg); !cfg_st.ok()) {
    return cfg_st;
  }

  const std::uint32_t out_rate =
      options.sample_rate > 0 ? options.sample_rate : audio_stream->audio.sample_rate;
  const std::uint32_t out_ch =
      options.channel_count > 0 ? options.channel_count : audio_stream->audio.channel_count;

  ffmpeg::SampleConverter converter;
  if (const Status conv_st = converter.configure(
          ffmpeg::SampleFormat::f32_planar, audio_stream->audio.sample_rate,
          audio_stream->audio.channel_count, ffmpeg::SampleFormat::f32_interleaved, out_rate,
          out_ch);
      !conv_st.ok()) {
    return conv_st;
  }

  if (options.start > std::chrono::nanoseconds::zero()) {
    static_cast<void>(reader.seek(options.start));
  }

  const std::filesystem::path target_path = core::utf8_to_path(output_path);
  std::error_code ec;
  if (target_path.has_parent_path()) {
    std::filesystem::create_directories(target_path.parent_path(), ec);
    if (ec) {
      return ErrorCode::container_open_failed;
    }
  }
  const std::filesystem::path staged_path = core::utf8_to_path(
      std::string(output_path) + ".mediaflow.part." +
      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));

  const bool is_m4a = (options.format == AudioExtractFormat::m4a_aac);
  const bool is_f32 = (options.format == AudioExtractFormat::wav_pcm_f32le);

  std::ofstream wav_file;
  std::uint8_t wav_hdr[44]{};
  std::uint64_t wav_data_bytes = 0;

  std::unique_ptr<ffmpeg::AudioEncoder> aac_encoder;
  std::unique_ptr<ffmpeg::MuxStage> muxer;
  std::vector<float> aac_pending;
  constexpr std::size_t kAacFrameSamples = 1024;

  if (is_m4a) {
    aac_encoder = std::make_unique<ffmpeg::AudioEncoder>();
    ffmpeg::AudioEncoderConfig enc_cfg;
    enc_cfg.sample_rate = out_rate;
    enc_cfg.channel_count = out_ch;
    enc_cfg.bitrate = options.bitrate_bps;
    if (const Status st = aac_encoder->configure(enc_cfg); !st.ok()) {
      return st;
    }
    Expected<hal::AudioStreamParams> params = aac_encoder->stream_params();
    if (!params) {
      return params.error();
    }
    hal::StreamParams sp;
    sp.kind = hal::StreamKind::audio;
    sp.audio = params.value();
    muxer = std::make_unique<ffmpeg::MuxStage>();
    hal::MuxOptions mux_opts;
    mux_opts.fast_start = true;
    if (const Status st = muxer->open(core::path_to_utf8(staged_path), "m4a",
                                      std::span<const hal::StreamParams>(&sp, 1), mux_opts);
        !st.ok()) {
      std::filesystem::remove(staged_path, ec);
      return st;
    }
    if (const Status st = muxer->write_header(); !st.ok()) {
      muxer->close();
      std::filesystem::remove(staged_path, ec);
      return st;
    }
  } else {
    wav_file.open(staged_path, std::ios::binary | std::ios::trunc);
    if (!wav_file) {
      return ErrorCode::container_open_failed;
    }
    wav_file.write(reinterpret_cast<const char*>(wav_hdr), sizeof(wav_hdr));
  }

  std::vector<float> resampled;
  std::vector<std::int16_t> pcm16;
  core::TokenContext tok_ctx;

  auto flush_aac_chunks = [&](bool flush_partial) -> Status {
    while (aac_pending.size() >= kAacFrameSamples * out_ch ||
           (flush_partial && !aac_pending.empty())) {
      const std::size_t frames =
          std::min<std::size_t>(kAacFrameSamples, aac_pending.size() / out_ch);
      const std::size_t sample_count = frames * out_ch;
      if (const Status st = aac_encoder->submit(
              std::span<const float>(aac_pending.data(), sample_count), frames, tok_ctx);
          !st.ok()) {
        return st;
      }
      aac_pending.erase(aac_pending.begin(),
                        aac_pending.begin() + static_cast<std::ptrdiff_t>(sample_count));
      for (;;) {
        Expected<ffmpeg::EncodedPacket> pkt = aac_encoder->next_packet(tok_ctx);
        if (!pkt) {
          if (pkt.error() == ErrorCode::not_ready) break;
          return pkt.error();
        }
        pkt.value().stream_index = 0;
        if (const Status st = muxer->submit_packet(pkt.value()); !st.ok()) {
          return st;
        }
      }
    }
    return {};
  };

  auto emit_pcm_block = [&](const ffmpeg::PcmBlock& block) -> Status {
    if (block.frame_count == 0 || !block.samples.valid()) {
      return {};
    }
    const std::chrono::nanoseconds block_dur(
        static_cast<std::int64_t>(block.frame_count) * 1'000'000'000LL /
        static_cast<std::int64_t>(block.sample_rate));
    const std::chrono::nanoseconds block_end = block.pts + block_dur;
    if (block_end <= options.start) {
      return {};
    }
    if (options.end > std::chrono::nanoseconds::zero() && block.pts >= options.end) {
      return ErrorCode::container_eof;
    }

    const std::size_t max_out = std::max<std::size_t>(converter.max_output_frames(block.frame_count),
                                                      1U);
    resampled.resize(max_out * out_ch);
    const std::span<const float> planar_in(block.samples.as<float>(),
                                           block.frame_count * block.channel_count);
    Expected<std::size_t> got = converter.convert(planar_in, block.frame_count, resampled, max_out);
    if (!got) {
      return got.error();
    }
    std::size_t out_frames = got.value();
    std::size_t skip_frames = 0;
    if (block.pts < options.start) {
      const auto delta_ns = (options.start - block.pts).count();
      skip_frames = static_cast<std::size_t>(
          std::min<std::int64_t>(static_cast<std::int64_t>(out_frames),
                                 delta_ns * static_cast<std::int64_t>(out_rate) / 1'000'000'000LL));
    }
    if (options.end > std::chrono::nanoseconds::zero() && block_end > options.end) {
      const auto keep_ns = std::max<std::int64_t>(0, (options.end - block.pts).count());
      const auto max_keep = static_cast<std::size_t>(
          keep_ns * static_cast<std::int64_t>(out_rate) / 1'000'000'000LL);
      out_frames = std::min(out_frames, max_keep);
    }
    if (skip_frames >= out_frames) {
      return {};
    }
    const std::size_t keep_frames = out_frames - skip_frames;
    const float* start_ptr = resampled.data() + skip_frames * out_ch;
    const std::size_t total_samples = keep_frames * out_ch;

    if (is_m4a) {
      aac_pending.insert(aac_pending.end(), start_ptr, start_ptr + total_samples);
      return flush_aac_chunks(/*flush_partial=*/false);
    }
    if (is_f32) {
      const std::size_t bytes = total_samples * sizeof(float);
      wav_file.write(reinterpret_cast<const char*>(start_ptr), static_cast<std::streamsize>(bytes));
      wav_data_bytes += bytes;
    } else {
      pcm16.resize(total_samples);
      for (std::size_t i = 0; i < total_samples; ++i) {
        const float clamped = std::clamp(start_ptr[i], -1.0F, 1.0F);
        pcm16[i] = static_cast<std::int16_t>(std::lrint(clamped * 32767.0F));
      }
      const std::size_t bytes = total_samples * sizeof(std::int16_t);
      wav_file.write(reinterpret_cast<const char*>(pcm16.data()),
                     static_cast<std::streamsize>(bytes));
      wav_data_bytes += bytes;
    }
    return wav_file.good() ? Status{} : Status(ErrorCode::container_write_failed);
  };

  Status run_status{};
  bool reached_end = false;
  while (!reached_end && run_status.ok()) {
    Expected<ffmpeg::EncodedPacket> pkt = core::sync_wait(reader.next_packet(hal::StreamKind::audio));
    if (!pkt) {
      if (pkt.error() == ErrorCode::container_eof) {
        break;
      }
      run_status = pkt.error();
      break;
    }
    if (const Status sub = decoder.submit_packet(pkt.value()); !sub.ok()) {
      run_status = sub;
      break;
    }
    for (;;) {
      Expected<ffmpeg::PcmBlock> block = core::sync_wait(decoder.retrieve(tok_ctx));
      if (!block) {
        if (block.error() == ErrorCode::not_ready || block.error() == ErrorCode::container_eof) {
          break;
        }
        run_status = block.error();
        break;
      }
      const Status em = emit_pcm_block(block.value());
      if (em.error() == ErrorCode::container_eof) {
        reached_end = true;
        break;
      }
      if (!em.ok()) {
        run_status = em;
        break;
      }
    }
  }

  if (is_m4a) {
    if (run_status.ok()) {
      run_status = flush_aac_chunks(/*flush_partial=*/true);
    }
    if (run_status.ok()) {
      run_status = aac_encoder->flush();
      if (run_status.ok()) {
        for (;;) {
          Expected<ffmpeg::EncodedPacket> pkt = aac_encoder->next_packet(tok_ctx);
          if (!pkt) {
            if (pkt.error() == ErrorCode::not_ready || pkt.error() == ErrorCode::container_eof) {
              break;
            }
            run_status = pkt.error();
            break;
          }
          pkt.value().stream_index = 0;
          if (const Status st = muxer->submit_packet(pkt.value()); !st.ok()) {
            run_status = st;
            break;
          }
        }
      }
    }
    if (run_status.ok()) {
      run_status = muxer->write_trailer();
    }
    muxer->close();
    muxer.reset();
    aac_encoder.reset();
  } else {
    if (run_status.ok()) {
      const std::uint16_t bits = is_f32 ? 32U : 16U;
      const std::uint16_t fmt_tag = is_f32 ? 3U : 1U;
      const auto data_u32 = static_cast<std::uint32_t>(
          std::min<std::uint64_t>(wav_data_bytes, 0xFFFFFFFFULL - 36ULL));
      const std::uint32_t riff_size = 36U + data_u32;
      const std::uint32_t fmt_size = 16U;
      const auto ch_u16 = static_cast<std::uint16_t>(out_ch);
      const auto block_align = static_cast<std::uint16_t>(out_ch * (bits / 8U));
      const std::uint32_t byte_rate = out_rate * block_align;
      std::memcpy(wav_hdr + 0, "RIFF", 4);
      std::memcpy(wav_hdr + 4, &riff_size, 4);
      std::memcpy(wav_hdr + 8, "WAVE", 4);
      std::memcpy(wav_hdr + 12, "fmt ", 4);
      std::memcpy(wav_hdr + 16, &fmt_size, 4);
      std::memcpy(wav_hdr + 20, &fmt_tag, 2);
      std::memcpy(wav_hdr + 22, &ch_u16, 2);
      std::memcpy(wav_hdr + 24, &out_rate, 4);
      std::memcpy(wav_hdr + 28, &byte_rate, 4);
      std::memcpy(wav_hdr + 32, &block_align, 2);
      std::memcpy(wav_hdr + 34, &bits, 2);
      std::memcpy(wav_hdr + 36, "data", 4);
      std::memcpy(wav_hdr + 40, &data_u32, 4);
      wav_file.seekp(0, std::ios::beg);
      wav_file.write(reinterpret_cast<const char*>(wav_hdr), sizeof(wav_hdr));
      wav_file.flush();
      if (!wav_file.good()) {
        run_status = ErrorCode::container_write_failed;
      }
    }
    wav_file.close();
  }

  if (!run_status.ok()) {
    std::filesystem::remove(staged_path, ec);
    return run_status;
  }
  return atomic_replace_path(staged_path, target_path);
}

Status extract_frame(std::string_view media_path, std::chrono::nanoseconds pts,
                     std::string_view output_path, const GrabSaveOptions& options) {
  Expected<std::unique_ptr<GrabSession>> session = open_single_asset_grabber(media_path);
  if (!session) {
    return session.error();
  }
  return session.value()->editor->grabber().save(pts, output_path, options);
}

Expected<std::vector<std::string>> extract_frames(
    std::string_view media_path, const std::vector<std::chrono::nanoseconds>& timestamps,
    std::string_view output_dir, std::string_view prefix, const GrabSaveOptions& options) {
  Expected<std::unique_ptr<GrabSession>> session = open_single_asset_grabber(media_path);
  if (!session) {
    return session.error();
  }
  return session.value()->editor->grabber().save_batch(timestamps, output_dir, prefix, options);
}

Status extract_contact_sheet(std::string_view media_path, std::string_view output_path,
                             const ContactSheetOptions& options) {
  Expected<std::unique_ptr<GrabSession>> session = open_single_asset_grabber(media_path);
  if (!session) {
    return session.error();
  }
  return session.value()->editor->grabber().save_contact_sheet(output_path, options);
}

}  // namespace mediaflow::editor
