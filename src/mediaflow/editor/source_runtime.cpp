// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/editor/source_runtime.hpp"

#include <utility>

namespace mediaflow::editor {
namespace {

ffmpeg::ReaderOptions reader_options(const SourceOpenOptions& options) {
  ffmpeg::ReaderOptions translated;
  translated.subscribed_kinds = options.kinds;
  translated.memory_budget = options.memory_budget;
  return translated;
}

// 生产适配：把 ffmpeg::MediaStreamReader 收敛到 editor 的读取器契约。
class MediaStreamReaderAdapter final : public SourceReader {
 public:
  explicit MediaStreamReaderAdapter(const SourceOpenOptions& options)
      : reader_(reader_options(options)) {}

  core::Expected<ffmpeg::ContainerInfo> open(const std::string& path) override {
    return reader_.open(path);
  }

  void close() noexcept override { reader_.close(); }

  const ffmpeg::ContainerInfo& info() const noexcept override { return reader_.info(); }

  core::Task<core::Expected<ffmpeg::EncodedPacket>> next_packet(
      ffmpeg::StreamKind kind) override {
    return reader_.next_packet(kind);
  }

  core::Status seek(std::chrono::nanoseconds timeline_ts) override {
    return reader_.seek(timeline_ts);
  }

  core::Status flush() override { return reader_.flush(); }

  std::uint64_t epoch() const noexcept override { return reader_.epoch(); }

  void abort_reads(bool abort) noexcept override { reader_.set_abort(abort); }

 private:
  ffmpeg::MediaStreamReader reader_;
};

}  // namespace

SourceRuntime::SourceRuntime(core::SourceId id, std::string path,
                             std::unique_ptr<SourceReader> reader)
    : id_(id), path_(std::move(path)), reader_(std::move(reader)), gate_(*reader_) {}

SourceRuntime::~SourceRuntime() { close(); }

core::Status SourceRuntime::open() {
  if (open_) {
    return {};
  }
  core::Expected<ffmpeg::ContainerInfo> opened = reader_->open(path_);
  if (!opened) {
    return opened.error();
  }
  open_ = true;
  return {};
}

void SourceRuntime::close() noexcept {
  if (!open_) {
    return;
  }
  reader_->close();
  open_ = false;
}

SourceRuntimeRegistry::SourceRuntimeRegistry(SourceReaderFactory factory)
    : factory_(std::move(factory)) {}

SourceRuntimeRegistry::~SourceRuntimeRegistry() { close_all(); }

core::Expected<SourceRuntime*> SourceRuntimeRegistry::acquire(core::SourceId id,
                                                              const std::string& path,
                                                              const SourceOpenOptions& options) {
  const auto existing = runtimes_.find(id);
  if (existing != runtimes_.end()) {
    return existing->second.get();
  }

  std::unique_ptr<SourceReader> reader;
  if (factory_) {
    reader = factory_(options);
  } else {
    reader = std::make_unique<MediaStreamReaderAdapter>(options);
  }
  if (reader == nullptr) {
    return core::ErrorCode::backend_creation_failed;
  }

  auto runtime = std::make_unique<SourceRuntime>(id, std::move(path), std::move(reader));
  if (const core::Status opened = runtime->open(); !opened.ok()) {
    // 失败直接销毁，不留下半初始化 Source；修正输入后 acquire 会重新尝试。
    return opened.error();
  }

  SourceRuntime* raw = runtime.get();
  runtimes_.emplace(id, std::move(runtime));
  ++stats_.opens;
  return raw;
}

SourceRuntime* SourceRuntimeRegistry::find(core::SourceId id) noexcept {
  const auto found = runtimes_.find(id);
  return found == runtimes_.end() ? nullptr : found->second.get();
}

const SourceRuntime* SourceRuntimeRegistry::find(core::SourceId id) const noexcept {
  const auto found = runtimes_.find(id);
  return found == runtimes_.end() ? nullptr : found->second.get();
}

void SourceRuntimeRegistry::close(core::SourceId id) noexcept {
  const auto found = runtimes_.find(id);
  if (found == runtimes_.end()) {
    return;
  }
  found->second->close();
  runtimes_.erase(found);
  ++stats_.closes;
}

void SourceRuntimeRegistry::close_all() noexcept {
  for (auto& entry : runtimes_) {
    entry.second->close();
    ++stats_.closes;
  }
  runtimes_.clear();
}

}  // namespace mediaflow::editor
