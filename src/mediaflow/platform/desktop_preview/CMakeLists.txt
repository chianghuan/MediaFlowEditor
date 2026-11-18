add_library(mediaflow_desktop_preview STATIC
  desktop_renderer.cpp
  desktop_window.cpp
  desktop_surface.cpp
  test_pattern_source.cpp
)

target_include_directories(mediaflow_desktop_preview PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(mediaflow_desktop_preview
  PUBLIC mediaflow::core mediaflow::hal mediaflow::pipeline mediaflow::editor
  PRIVATE user32 gdi32)
target_compile_definitions(mediaflow_desktop_preview PRIVATE
  UNICODE _UNICODE WINVER=0x0A00 _WIN32_WINNT=0x0A00)
mediaflow_set_project_options(mediaflow_desktop_preview)
