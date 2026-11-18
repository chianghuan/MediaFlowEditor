# 平台后端层：iOS / Android / 测试用 null 后端的实现目录。
#
# 本变更（runtime-frame-graph）只交付平台无关框架，后端实现与真机验证留待后续变更。
# 新增后端时在此目录下建立子目录并在本文件 add_subdirectory()，同时保持：
#   - 后端只实现 mediaflow/hal 中的接口，不向上层暴露平台类型；
#   - 通过工厂/注册机制装配，核心层不出现平台相关 #ifdef。
add_library(mediaflow_platform INTERFACE)

add_library(mediaflow::platform ALIAS mediaflow_platform)

target_link_libraries(mediaflow_platform INTERFACE mediaflow::hal)

if(MEDIAFLOW_BUILD_DESKTOP_PREVIEW AND WIN32)
  add_subdirectory(desktop_preview)
endif()
