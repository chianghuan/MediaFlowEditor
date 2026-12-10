# 编辑器层：草稿 -> 播放器门面（design D1）。
#
# 依赖 core、hal 与 pipeline，并独占 ffmpeg 读取/解码资源；core 保持无 ffmpeg。
# 未找到 FFmpeg 时整体跳过，与 ffmpeg 子树保持一致。

if(NOT MEDIAFLOW_FFMPEG_FOUND)
  message(WARNING "FFmpeg 未找到：跳过 mediaflow_editor，草稿播放能力不可用。")
  return()
endif()

add_library(mediaflow_editor STATIC
  audio_flow.cpp
  bgra_utils.cpp
  editor.cpp
  exporter.cpp
  grabber.cpp
  media_extract.cpp
  media_probe.cpp
  player.cpp
  player_graph.cpp
  source_gate.cpp
  source_runtime.cpp
  epoch_barrier.cpp
  video_flow.cpp
  present_geometry.cpp
)

add_library(mediaflow::editor ALIAS mediaflow_editor)

target_include_directories(mediaflow_editor PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_compile_features(mediaflow_editor PUBLIC cxx_std_20)
target_link_libraries(mediaflow_editor
  PUBLIC mediaflow::core mediaflow::hal mediaflow::pipeline
  PRIVATE mediaflow::ffmpeg mediaflow::platform_common)
mediaflow_set_project_options(mediaflow_editor)
