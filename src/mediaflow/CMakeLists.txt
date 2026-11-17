# MediaFlow 内部分三层：
#   core     平台无关核心：时间映射、流运行时、调度与同步，不含任何平台 SDK 头文件
#   hal      平台抽象接口：解码/渲染/音频/编码等纯虚接口与描述结构，仅头文件
#   platform 平台后端：iOS / Android / 测试用 null 后端的实现，通过工厂注册给上层
add_subdirectory(core)
add_subdirectory(hal)
add_subdirectory(platform)
