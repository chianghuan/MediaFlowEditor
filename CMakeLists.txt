cmake_minimum_required(VERSION 3.25)

project(MediaFlow VERSION 0.1.0 LANGUAGES CXX)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(MEDIAFLOW_BUILD_TESTS "构建单元测试" ON)
option(MEDIAFLOW_WARNINGS_AS_ERRORS "把编译警告视为错误" ON)
option(MEDIAFLOW_BUILD_DESKTOP_PREVIEW "构建桌面预览程序（仅开发用，仅 Windows）" OFF)

include(ProjectOptions)
include(StaticAnalysis)

add_subdirectory(src/mediaflow)

if(MEDIAFLOW_BUILD_DESKTOP_PREVIEW)
  if(WIN32)
    add_subdirectory(apps/windows_preview)
  else()
    message(STATUS "桌面预览仅支持 Windows，跳过 mediaflow_windows_preview。")
  endif()
endif()

if(MEDIAFLOW_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

# 语言服务器（clangd / IDE 内置 C++ 索引）只在工作区根目录找 compile_commands.json，
# 这里在每次构建时同步一份，避免索引使用默认 C++17 导致 <coroutine> 不可用。
if(CMAKE_EXPORT_COMPILE_COMMANDS)
  add_custom_target(export_compile_commands ALL
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_BINARY_DIR}/compile_commands.json"
            "${CMAKE_SOURCE_DIR}/compile_commands.json"
    COMMENT "Syncing compile_commands.json to project root for language servers"
    VERBATIM)
endif()
