add_library(mediaflow_test_support INTERFACE)
target_include_directories(mediaflow_test_support INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(mediaflow_test_support INTERFACE mediaflow::core mediaflow::hal)

add_executable(mediaflow_unit_tests
  support/test_main.cpp
  unit/audio_output_test.cpp
  unit/audio_effect_test.cpp
  unit/cancellation_flow_test.cpp
  unit/timeline_test.cpp
  unit/frame_table_test.cpp
  unit/frame_cursor_test.cpp
  unit/mock_video_encoder_test.cpp
  unit/mock_backends_test.cpp
  unit/muxer_test.cpp
  unit/backend_registry_test.cpp
  unit/core_smoke_test.cpp
  unit/coroutine_smoke_test.cpp
  unit/coroutine_task_test.cpp
  unit/demux_stage_test.cpp
  unit/draft_asset_test.cpp
  unit/draft_loader_test.cpp
  unit/draft_path_test.cpp
  unit/packet_prefetch_test.cpp
  unit/effect_stage_test.cpp
  unit/epoch_cancel_test.cpp
  unit/error_trace_test.cpp
  unit/output_sink_test.cpp
  unit/paced_pipeline_test.cpp
  unit/executor_test.cpp
  unit/serial_executor_test.cpp
  unit/frame_allocator_test.cpp
  unit/frame_ref_test.cpp
  unit/flow_test.cpp
  unit/flow_compiler_test.cpp
  unit/keyframe_index_test.cpp
  unit/lifecycle_test.cpp
  unit/observability_test.cpp
  unit/platform_queue_executor_test.cpp
  unit/renderer_test.cpp
  unit/effect_params_test.cpp
  unit/scrub_planner_test.cpp
  unit/timer_executor_test.cpp
  unit/token_admission_test.cpp
  unit/token_pump_test.cpp
  unit/track_fallback_test.cpp
  unit/track_join_test.cpp
  unit/transport_test.cpp
  unit/thread_name_test.cpp
  unit/upload_stage_test.cpp
  unit/video_decoder_test.cpp
  unit/video_decode_stage_test.cpp
  unit/source_prewarm_test.cpp
  unit/color_convert_stage_test.cpp
  unit/transform_stage_test.cpp
  unit/transition_stage_test.cpp
  unit/compositor_stage_test.cpp
  unit/video_encode_mux_stage_test.cpp
  unit/video_effect_stage_test.cpp
)

target_link_libraries(mediaflow_unit_tests PRIVATE mediaflow_test_support mediaflow::pipeline mediaflow_hal_mock)
target_compile_definitions(mediaflow_unit_tests PRIVATE
  MEDIAFLOW_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
mediaflow_set_project_options(mediaflow_unit_tests)

target_sources(mediaflow_unit_tests PRIVATE
  unit/desktop_renderer_test.cpp
)
target_link_libraries(mediaflow_unit_tests PRIVATE mediaflow::platform_common)

if(MEDIAFLOW_BUILD_DESKTOP_PREVIEW AND WIN32)
  target_sources(mediaflow_unit_tests PRIVATE
    unit/desktop_window_test.cpp
    unit/wic_image_decoder_test.cpp
    unit/win32_display_color_test.cpp
  )
  target_link_libraries(mediaflow_unit_tests PRIVATE mediaflow::platform_windows)
elseif(MEDIAFLOW_BUILD_DESKTOP_PREVIEW AND APPLE AND NOT IOS)
  target_sources(mediaflow_unit_tests PRIVATE
    unit/macos_window_test.cpp
  )
  target_link_libraries(mediaflow_unit_tests PRIVATE mediaflow::platform_macos)
endif()

if(TARGET mediaflow::platform_vulkan)
  target_sources(mediaflow_unit_tests PRIVATE
    unit/vulkan_renderer_test.cpp
  )
  target_link_libraries(mediaflow_unit_tests PRIVATE mediaflow::platform_vulkan)
endif()

# 容器与软解码用例只在检测到 FFmpeg 时注册；无 FFmpeg 环境下核心模块测试照常运行。
if(MEDIAFLOW_FFMPEG_FOUND)
  target_sources(mediaflow_unit_tests PRIVATE
    unit/audio_encoder_test.cpp
    unit/encoded_packet_test.cpp
    unit/media_stream_reader_test.cpp
    unit/mux_test.cpp
    unit/parameter_sets_test.cpp
    unit/sample_converter_test.cpp
    unit/soft_audio_decoder_test.cpp
    unit/soft_video_decoder_test.cpp
    unit/soft_video_encoder_test.cpp
    unit/time_mapping_test.cpp
  )
  # 容器测试直接构造原生包验证所有权；FFmpeg 头按 SYSTEM 引入，避免触发 -Werror。
  target_include_directories(mediaflow_unit_tests SYSTEM PRIVATE ${MEDIAFLOW_FFMPEG_INCLUDE_DIRS})
  target_link_libraries(mediaflow_unit_tests PRIVATE mediaflow::ffmpeg)

  # 编辑器层依赖 ffmpeg 读取/解码，其用例随 ffmpeg 一起注册。
  target_sources(mediaflow_unit_tests PRIVATE
    unit/audio_flow_test.cpp
    unit/display_orientation_test.cpp
    unit/editor_test.cpp
    unit/exporter_test.cpp
    unit/grabber_and_extract_test.cpp
    unit/present_geometry_test.cpp
    unit/soft_image_decoder_test.cpp
    unit/source_gate_test.cpp
    unit/source_runtime_test.cpp
    unit/epoch_barrier_test.cpp
    unit/video_surface_test.cpp
  )
  target_link_libraries(mediaflow_unit_tests PRIVATE mediaflow::editor)

  if(APPLE)
    target_sources(mediaflow_unit_tests PRIVATE
      unit/videotoolbox_decoder_test.cpp
      unit/metal_renderer_test.cpp
    )
    target_link_libraries(mediaflow_unit_tests PRIVATE mediaflow::platform_apple)
  endif()
endif()

add_test(NAME mediaflow_unit_tests COMMAND mediaflow_unit_tests)
# 软解端到端用例把裸 YUV 写到这里；未设置时用例退回系统临时目录。
set_tests_properties(mediaflow_unit_tests PROPERTIES
  ENVIRONMENT "MEDIAFLOW_TEST_OUTPUT_DIR=${CMAKE_BINARY_DIR}/test_output"
  WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
