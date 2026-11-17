add_library(mediaflow_test_support INTERFACE)
target_include_directories(mediaflow_test_support INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(mediaflow_test_support INTERFACE mediaflow::core mediaflow::hal)

add_executable(mediaflow_unit_tests
  support/test_main.cpp
  unit/audio_output_test.cpp
  unit/audio_effect_test.cpp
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
  unit/error_trace_test.cpp
  unit/executor_test.cpp
  unit/serial_executor_test.cpp
  unit/frame_allocator_test.cpp
  unit/frame_ref_test.cpp
  unit/flow_test.cpp
  unit/flow_compiler_test.cpp
  unit/lifecycle_test.cpp
  unit/platform_queue_executor_test.cpp
  unit/renderer_test.cpp
  unit/timer_executor_test.cpp
  unit/token_admission_test.cpp
  unit/token_pump_test.cpp
  unit/track_join_test.cpp
  unit/thread_name_test.cpp
  unit/video_decoder_test.cpp
)

target_link_libraries(mediaflow_unit_tests PRIVATE mediaflow_test_support mediaflow_hal_mock)
mediaflow_set_project_options(mediaflow_unit_tests)

add_test(NAME mediaflow_unit_tests COMMAND mediaflow_unit_tests)
