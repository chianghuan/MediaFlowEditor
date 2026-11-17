# 静态检查入口：cmake --build <build-dir> --target static-check
# 依赖 compile_commands.json，因此顶层已开启 CMAKE_EXPORT_COMPILE_COMMANDS。
find_program(MEDIAFLOW_CLANG_TIDY NAMES clang-tidy)

if(MEDIAFLOW_CLANG_TIDY)
  file(GLOB_RECURSE MEDIAFLOW_STATIC_CHECK_SOURCES CONFIGURE_DEPENDS
    "${PROJECT_SOURCE_DIR}/src/mediaflow/*.cpp"
  )
  add_custom_target(static-check
    COMMAND ${MEDIAFLOW_CLANG_TIDY} -p "${PROJECT_BINARY_DIR}" --quiet ${MEDIAFLOW_STATIC_CHECK_SOURCES}
    COMMENT "运行 clang-tidy 静态检查"
    VERBATIM
  )
else()
  add_custom_target(static-check
    COMMAND ${CMAKE_COMMAND} -E echo "未找到 clang-tidy，跳过静态检查"
  )
endif()
