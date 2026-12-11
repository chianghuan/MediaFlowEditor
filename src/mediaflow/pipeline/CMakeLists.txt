# 具体管线实现层：把 core 运行时原语与 hal 编解码接口装配起来。
#
# 本层依赖 core + hal，反过来 hal 与 core 都不得依赖本层：
#   - core     平台无关运行时（RenderPlan / FrameGraphExecutor / run_on / RequestContext / 时间线）
#   - hal      纯虚接口与描述结构（IVideoDecoder、EncodedPacket 等）
#   - pipeline 连接二者的具体解码/重排/会话管理/导出编码实现
#
# 主要组件：
#   scrub_planner        拖动解码策略（不依赖 hal）
#   packet_prefetch      容器读的异步预读缓存（IO 与解码并行）
#   demux_stage          容器解复用（只依赖 hal 的包抽象）
#   frame_reorder        解码产物按 pts 呈现重排
#   clip_decoder         无 Stage 壳的视频片段解码器（基于 run_on，实例持久复用、flush、失败映射）
#   clip_session_manager 按 ClipId 的 5 态解码会话生命周期管理器
#   video_encode_stage / muxer_stage 离线导出编码与封装 Stage

# 按目标 CPU 架构隔离 SIMD 像素内核编译单元：
#   - ARM64（macOS/iOS/Android/Linux/Win-ARM64）：编译 pixel_kernels_neon.cpp
#   - x86_64（Windows MSVC/Clang、Linux、macOS-x64）：仅对 pixel_kernels_avx2.cpp 启用 AVX2 编译选项
#   - 其余架构或运行期无 AVX2：自动回落 pixel_kernels_scalar.cpp
string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" mediaflow_arch)
set(mediaflow_simd_sources
  simd/pixel_kernels_dispatch.cpp
  simd/pixel_kernels_scalar.cpp
)
set(mediaflow_simd_arch_define "")
if(mediaflow_arch MATCHES "^(arm64|aarch64)$")
  list(APPEND mediaflow_simd_sources simd/pixel_kernels_neon.cpp)
  set(mediaflow_simd_arch_define MEDIAFLOW_PIXEL_KERNELS_ARCH_NEON=1)
elseif(mediaflow_arch MATCHES "^(x86_64|amd64)$")
  list(APPEND mediaflow_simd_sources simd/pixel_kernels_avx2.cpp)
  set(mediaflow_simd_arch_define MEDIAFLOW_PIXEL_KERNELS_ARCH_AVX2=1)
  if(MSVC)
    set_source_files_properties(simd/pixel_kernels_avx2.cpp PROPERTIES COMPILE_OPTIONS "/arch:AVX2")
  else()
    set_source_files_properties(simd/pixel_kernels_avx2.cpp PROPERTIES COMPILE_OPTIONS "-mavx2")
  endif()
endif()

add_library(mediaflow_pipeline STATIC
  scrub_planner.cpp
  packet_prefetch.cpp
  demux_stage.cpp
  frame_reorder.cpp
  clip_decoder.cpp
  clip_session_manager.cpp
  video_frame.cpp
  video_encode_stage.cpp
  muxer_stage.cpp
  ${mediaflow_simd_sources}
)

if(mediaflow_simd_arch_define)
  set_source_files_properties(simd/pixel_kernels_dispatch.cpp PROPERTIES
      COMPILE_DEFINITIONS "${mediaflow_simd_arch_define}")
endif()

add_library(mediaflow::pipeline ALIAS mediaflow_pipeline)

target_include_directories(mediaflow_pipeline PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_compile_features(mediaflow_pipeline PUBLIC cxx_std_20)
target_link_libraries(mediaflow_pipeline PUBLIC mediaflow::core mediaflow::hal)

mediaflow_set_project_options(mediaflow_pipeline)
