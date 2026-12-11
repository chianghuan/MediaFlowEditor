add_library(mediaflow_core STATIC
  backend/backend_registry.cpp
  coroutine/frame_allocator.cpp
  ../draft/draft_loader.cpp
  ../draft/draft_path.cpp
  executor/local_serial_queue.cpp
  executor/serial_executor.cpp
  executor/thread_pool_executor.cpp
  executor/timer_executor.cpp
  runtime/audio_media_clock.cpp
  runtime/audio_mixer.cpp
  runtime/audio_request.cpp
  runtime/audio_sink.cpp
  runtime/buffer_pool.cpp
  runtime/epoch_source.cpp
  runtime/export_sink.cpp
  runtime/frame_graph_executor.cpp
  runtime/preview_sink.cpp
  runtime/render_plan.cpp
  runtime/keyframe_index.cpp
  runtime/lifecycle.cpp
  runtime/media_clock.cpp
  runtime/playback_clock.cpp
  runtime/spsc_audio_ring.cpp
  runtime/token_admission.cpp
  runtime/token_pump.cpp
  runtime/transport.cpp
  timeline/timeline.cpp
  timeline/frame_table.cpp
  timeline/frame_cursor.cpp
  trace/trace.cpp
  trace/metrics.cpp
  platform/atomic_file.cpp
  language.cpp
  version.cpp
)

if(WIN32)
  target_sources(mediaflow_core PRIVATE
    executor/platform/thread_name_windows.cpp
    platform/atomic_file_windows.cpp
  )
elseif(APPLE)
  target_sources(mediaflow_core PRIVATE
    executor/platform/thread_name_apple.cpp
    platform/atomic_file_posix.cpp
  )
elseif(UNIX)
  target_sources(mediaflow_core PRIVATE
    executor/platform/thread_name_linux.cpp
    platform/atomic_file_posix.cpp
  )
else()
  target_sources(mediaflow_core PRIVATE
    executor/platform/thread_name_stub.cpp
    platform/atomic_file_posix.cpp
  )
endif()

add_library(mediaflow::core ALIAS mediaflow_core)

target_include_directories(mediaflow_core PUBLIC ${PROJECT_SOURCE_DIR}/src)
# vendored 单头按 SYSTEM 包含，避免第三方告警触发 -Werror / /WX。
target_include_directories(mediaflow_core SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party)
mediaflow_set_project_options(mediaflow_core)
