# 平台抽象层（HAL）：只允许出现纯虚接口、描述结构与错误码声明。
# 该层不得包含任何平台 SDK 头文件；平台差异通过后端实现 + 能力查询暴露。
#
# 库拆分：
#   mediaflow_hal        INTERFACE  —— 纯接口头文件（IVideoDecoder、IRenderer 等）
#   mediaflow_hal_mock   STATIC    —— null/mock 后端实现（供单元测试 & 缺省后端链接）

add_library(mediaflow_hal INTERFACE)
add_library(mediaflow::hal ALIAS mediaflow_hal)
target_include_directories(mediaflow_hal INTERFACE ${PROJECT_SOURCE_DIR}/src)
target_compile_features(mediaflow_hal INTERFACE cxx_std_20)
target_link_libraries(mediaflow_hal INTERFACE mediaflow_core)

# mock / null 后端实现。
add_library(mediaflow_hal_mock STATIC
  mock/mock_video_decoder.cpp
  mock/mock_renderer.cpp
  mock/mock_video_encoder.cpp
  mock/mock_audio_output.cpp
  mock/mock_audio_effect.cpp
  mock/mock_muxer.cpp
  mock/mock_backends.cpp
)

target_include_directories(mediaflow_hal_mock PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_compile_features(mediaflow_hal_mock PUBLIC cxx_std_20)
target_link_libraries(mediaflow_hal_mock PUBLIC mediaflow::hal mediaflow_core)

add_library(mediaflow::hal::mock ALIAS mediaflow_hal_mock)
