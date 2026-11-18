#pragma once

// 播放器图装配（design D3/D6）：按轨道建解码链，末端合成并接预览汇点。

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "mediaflow/core/runtime/flow_compiler.hpp"
#include "mediaflow/core/runtime/preview_sink_stage.hpp"
#include "mediaflow/editor/content.hpp"
#include "mediaflow/editor/editor_runtime.hpp"
#include "mediaflow/pipeline/video_frame.hpp"

namespace mediaflow::ffmpeg {
class MultiStreamReader;
}  // namespace mediaflow::ffmpeg

namespace mediaflow::pipeline {
class DemuxStage;
class IEncodedPacketSource;
}  // namespace mediaflow::pipeline

namespace mediaflow::editor {

class VideoSurface;

// 单轨运行时：独占读取源与解码探测结果，跨重编译复用。
// 地址稳定性由 std::map 的节点保证：解码配置持有指向 parameter_sets 的视图。
struct TrackRuntime {
  std::unique_ptr<ffmpeg::MultiStreamReader> reader;
  std::unique_ptr<pipeline::IEncodedPacketSource> packets;
  std::unique_ptr<pipeline::DemuxStage> demux;
  std::vector<std::vector<std::uint8_t>> parameter_sets;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::string codec_name;
  // 探测得到的解码输出布局；decoded_width 为 0 表示尚未准备。
  std::uint32_t decoded_width = 0;
  std::uint32_t decoded_height = 0;
  pipeline::PixelLayout pixel_layout = pipeline::PixelLayout::rgba8;
};

class PlayerGraph {
 public:
  PlayerGraph(EditorRuntime& runtime, VideoSurface& surface);
  ~PlayerGraph();

  PlayerGraph(const PlayerGraph&) = delete;
  PlayerGraph& operator=(const PlayerGraph&) = delete;

  // 首次构建或按内容结构增量重建；轨道链按 TrackId 复用。
  core::FlowUpdateResult compile(const PlayerContent& content);

  core::Flow& flow() noexcept { return compiler_.flow(); }
  core::PreviewSinkStage* sink() const noexcept { return sink_; }

 private:
  core::Stage* create_chain(core::FlowBuilder& builder, core::TrackId track);
  core::Stage* create_compositor(core::FlowBuilder& builder,
                                 const std::vector<core::TrackId>& tracks);
  core::Stage* create_sink(core::FlowBuilder& builder, core::Stage& compositor);

  // 打开轨道读取源并探测解码输出布局；成功后可重复调用（已准备则直接返回）。
  core::Status prepare_track(TrackRuntime& runtime, const SourceEntry& source);

  EditorRuntime& runtime_;
  VideoSurface& surface_;
  const PlayerContent* content_ = nullptr;
  // 必须先于 compiler_ 声明：阶段析构时需要读取源仍然存活。
  std::map<core::TrackId, TrackRuntime> tracks_;
  core::FlowCompiler compiler_;
  core::PreviewSinkStage* sink_ = nullptr;
};

}  // namespace mediaflow::editor
