if(NOT TARGET mediaflow::ffmpeg)
  message(FATAL_ERROR "MEDIAFLOW_BUILD_DESKTOP_PREVIEW 需要 FFmpeg 容器与软解码支持")
endif()

add_executable(mediaflow_windows_preview main.cpp)
set_target_properties(mediaflow_windows_preview PROPERTIES
  OUTPUT_NAME mediaflow_windows_preview)
target_link_libraries(mediaflow_windows_preview PRIVATE
  mediaflow::platform_windows mediaflow::editor mediaflow::ffmpeg)
if(MINGW)
  target_link_options(mediaflow_windows_preview PRIVATE -municode)
endif()
mediaflow_set_project_options(mediaflow_windows_preview)
