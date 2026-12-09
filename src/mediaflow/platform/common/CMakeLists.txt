# 跨平台参考与软渲染实现（无任何 OS SDK 依赖）。

add_library(mediaflow_platform_common STATIC
  cpu_renderer.cpp
  test_pattern_source.cpp
)

add_library(mediaflow::platform_common ALIAS mediaflow_platform_common)

target_include_directories(mediaflow_platform_common PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(mediaflow_platform_common
  PUBLIC mediaflow::core mediaflow::hal mediaflow::pipeline)
mediaflow_set_project_options(mediaflow_platform_common)
