# FFmpeg 容器与软解码子树。
#
# 本目录是项目中唯一允许 #include <libav*> 并链接 av* / swresample 的位置。
# 许可证约束：只允许动态链接（LGPL），禁止 swscale 与 GPL 组件。
# 未找到 FFmpeg 时整体跳过本目标并告警，其余模块照常构建。

find_package(FFMPEG QUIET)

if(NOT FFMPEG_FOUND)
  message(WARNING
    "FFmpeg 未找到（需要 libavformat>=59 / libavcodec>=59 / libavutil>=57 / libswresample>=4）："
    "跳过 mediaflow_ffmpeg，容器读写与软解码不可用。")
  set(MEDIAFLOW_FFMPEG_FOUND OFF CACHE INTERNAL "FFmpeg 容器层是否可用")
  return()
endif()

set(MEDIAFLOW_FFMPEG_FOUND ON CACHE INTERNAL "FFmpeg 容器层是否可用")
# 测试需要直接构造原生包来验证所有权语义，这里把 FFmpeg 头目录显式导出给测试目标。
set(MEDIAFLOW_FFMPEG_INCLUDE_DIRS "${FFMPEG_INCLUDE_DIRS}" CACHE INTERNAL "FFmpeg 头文件目录")

add_library(mediaflow_ffmpeg STATIC
  audio_encoder.cpp
  display_orientation.cpp
  encoded_packet.cpp
  file_probe.cpp
  media_stream_reader.cpp
  muxer.cpp
  parameter_sets.cpp
  sample_converter.cpp
  soft_audio_decoder.cpp
  soft_image_decoder.cpp
  soft_image_encoder.cpp
  soft_video_decoder.cpp
  soft_video_encoder.cpp
  time_base.cpp
  timestamp_unwrapper.cpp
)
add_library(mediaflow::ffmpeg ALIAS mediaflow_ffmpeg)

target_include_directories(mediaflow_ffmpeg PUBLIC ${PROJECT_SOURCE_DIR}/src)
# FFMPEG::FFMPEG 是导入目标，其头目录按 SYSTEM 处理，避免第三方头告警触发 -Werror。
target_link_libraries(mediaflow_ffmpeg
  PUBLIC mediaflow_core
  PRIVATE FFMPEG::FFMPEG)
target_compile_definitions(mediaflow_ffmpeg PUBLIC MEDIAFLOW_HAS_FFMPEG=1)
if(MEDIAFLOW_BUILD_TESTS)
  target_compile_definitions(mediaflow_ffmpeg PUBLIC MEDIAFLOW_AUDIO_ENCODER_TESTING=1)
endif()
mediaflow_set_project_options(mediaflow_ffmpeg)
