if(NOT TARGET mediaflow::ffmpeg)
  message(FATAL_ERROR "MEDIAFLOW_BUILD_DESKTOP_PREVIEW 需要 FFmpeg 容器与软解码支持")
endif()

add_executable(mediaflow_macos_preview main.cpp)
set_target_properties(mediaflow_macos_preview PROPERTIES
  OUTPUT_NAME mediaflow_macos_preview)
target_link_libraries(mediaflow_macos_preview PRIVATE
  mediaflow::platform_macos mediaflow::editor mediaflow::ffmpeg)
mediaflow_set_project_options(mediaflow_macos_preview)
