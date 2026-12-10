cmake_minimum_required(VERSION 3.25)

project(MediaFlow VERSION 0.1.0 LANGUAGES CXX)

# 单配置生成器（Ninja / Unix Makefiles）未显式传 CMAKE_BUILD_TYPE 时默认启用 RelWithDebInfo（-O2 -g），
# 避免误用 -O0 无优化编译导致 CPU 像素处理与实时播放严重卡顿。
if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE "RelWithDebInfo" CACHE STRING
      "Choose the type of build (Debug, Release, RelWithDebInfo, MinSizeRel)." FORCE)
endif()

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(MEDIAFLOW_BUILD_TESTS "构建单元测试" ON)
option(MEDIAFLOW_WARNINGS_AS_ERRORS "把编译警告视为错误" ON)
option(MEDIAFLOW_BUILD_DESKTOP_PREVIEW "构建桌面预览程序（仅开发用，支持 Windows / macOS）" OFF)

if(MEDIAFLOW_BUILD_DESKTOP_PREVIEW AND APPLE AND NOT IOS)
  enable_language(OBJCXX)
endif()

include(ProjectOptions)
include(StaticAnalysis)

add_subdirectory(src/mediaflow)

if(MEDIAFLOW_BUILD_DESKTOP_PREVIEW)
  if(WIN32)
    add_subdirectory(apps/windows_preview)
  elseif(APPLE AND NOT IOS)
    add_subdirectory(apps/macos_preview)
  else()
    message(STATUS "桌面预览仅支持 Windows / macOS，跳过桌面预览目标。")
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
