# 具体阶段实现层：把 core 的 BasicStage 契约与 hal 的编解码接口装配起来。
#
# 本层依赖 core + hal，反过来 hal 与 core 都不得依赖本层：
#   - core   平台无关运行时（BasicStage / RequestContext / 取消 / 时间线）
#   - hal    纯虚接口与描述结构（IVideoDecoder、EncodedPacket 等）
#   - pipeline  连接二者的具体阶段（ScrubDecodeStage、DemuxStage 等）
#
# 当前落地 scrub 解码策略、视频链首三阶段与来源预热：
#   scrub_planner     拖动解码策略（不依赖 hal）
#   packet_prefetch   容器读的异步预读缓存（IO 与解码并行）
#   demux_stage       容器解复用（只依赖 hal 的包抽象）
#   frame_reorder     解码产物按 pts 呈现重排
#   video_decode_stage 视频解码（实例持久复用、flush、失败映射）
#   upload_stage      解码产物导入 GPU
#   session_budget    解码会话预算与仲裁
#   source_prewarm    来源切换的有界预热

add_library(mediaflow_pipeline STATIC
  scrub_planner.cpp
  packet_prefetch.cpp
  demux_stage.cpp
  frame_reorder.cpp
  video_decode_stage.cpp
  upload_stage.cpp
  session_budget.cpp
  source_prewarm.cpp
  video_frame.cpp
  color_convert_stage.cpp
  transform_stage.cpp
  transition_stage.cpp
  compositor_stage.cpp
  video_encode_stage.cpp
  muxer_stage.cpp
  video_effect_stage.cpp
)

add_library(mediaflow::pipeline ALIAS mediaflow_pipeline)

target_include_directories(mediaflow_pipeline PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_compile_features(mediaflow_pipeline PUBLIC cxx_std_20)
target_link_libraries(mediaflow_pipeline PUBLIC mediaflow::core mediaflow::hal)

mediaflow_set_project_options(mediaflow_pipeline)
