# MediaFlow 内部源码目录收拢

## Context

当前 `engine/core/include/mediaflow/core/...` 与 `engine/core/src/...` 将同一个内部类的头文件和实现分到两套目录，例如 `local_serial_queue.hpp` 与 `local_serial_queue.cpp` 相距较远，不利于浏览和维护。

核实后，仓库没有 `install()`、`export()`、包配置或公共头文件交付规则；测试也是同仓库内部消费者。因此，现有 `include/` 并不构成 MediaFlow 编辑引擎的公共 API 边界。

根据你的选择，本次同时移除不必要的 `engine/` 层级，将当前所有实现收拢到项目根目录的 `src/mediaflow/`。只调整文件位置和构建配置，不改变命名空间、类接口、include 写法或运行行为。

## 目标布局

```text
src/mediaflow/
  CMakeLists.txt
  core/
    CMakeLists.txt
    coroutine/
      frame_allocator.hpp
      frame_allocator.cpp
      task.hpp
      ...
    executor/
      local_serial_queue.hpp
      local_serial_queue.cpp
      thread_name.hpp
      thread_name_windows.cpp
      ...
    runtime/
      stage.hpp
      stage.cpp
      ...
    language.hpp
    language.cpp
    version.hpp
    version.cpp
  hal/
    CMakeLists.txt
    hal.hpp
  platform/
    CMakeLists.txt
```

同一类的 `.hpp/.cpp` 位于同一目录，现有 `#include "mediaflow/core/..."` 和 `#include "mediaflow/hal/..."` 全部保持不变。这样无需批量修改源码与测试中的 include，也保留清晰的模块归属。

## 实施步骤

1. **迁移 core 内部代码**
   - 将 `engine/core/include/mediaflow/core/` 下的 22 个头文件与 `engine/core/src/` 下的 14 个实现文件、私有 `thread_name.hpp` 合并移动到 `src/mediaflow/core/` 对应目录。
   - 将 `engine/core/CMakeLists.txt` 移到 `src/mediaflow/core/CMakeLists.txt`。
   - 仅移动代码文件，不修改类、命名空间、测试和 include 字符串。

2. **迁移 HAL、platform 与模块入口**
   - 将 `engine/hal/include/mediaflow/hal/hal.hpp` 移到 `src/mediaflow/hal/hal.hpp`，HAL 的 CMakeLists 移到同目录。
   - 将 `engine/platform/CMakeLists.txt` 移到 `src/mediaflow/platform/CMakeLists.txt`；当前没有平台源码需要迁移。
   - 将 `engine/CMakeLists.txt` 移到 `src/mediaflow/CMakeLists.txt`，保留 `add_subdirectory(core/hal/platform)`，并更新分层注释。
   - 修改根 [CMakeLists.txt](file:///E:/work/NodeGraph/CMakeLists.txt)：`add_subdirectory(engine)` 改为 `add_subdirectory(src/mediaflow)`。
   - 更新 platform CMake 注释中对旧 `engine/hal` 路径的描述。

3. **更新构建包含路径和源文件路径**
   - core CMake 的源文件改为模块本地路径，例如 `executor/local_serial_queue.cpp`、`runtime/flow.cpp`，包括各平台 `thread_name_*.cpp`。
   - core、hal 的 include root 均设为 `${PROJECT_SOURCE_DIR}/src`，分别保留 `PUBLIC`、`INTERFACE`，让同仓目标与测试继续使用原有 include 写法。
   - `PUBLIC/INTERFACE` 在这里仅传播编译使用要求，不构成对外 API 承诺。
   - `tests/CMakeLists.txt` 和测试源码无需修改。

4. **同步静态检查与 IDE 配置**
   - 修改 [StaticAnalysis.cmake](file:///E:/work/NodeGraph/cmake/StaticAnalysis.cmake)：递归源文件匹配改为 `${PROJECT_SOURCE_DIR}/src/mediaflow/*.cpp`。
   - 修改 [.clang-tidy](file:///E:/work/NodeGraph/.clang-tidy)：`HeaderFilterRegex` 的 `engine` 改为 `src`，继续覆盖内部头与测试。
   - 修改 [.vscode/c_cpp_properties.json](file:///E:/work/NodeGraph/.vscode/c_cpp_properties.json)：两个旧 includePath 合并为 `${workspaceFolder}/src`，browse path 中的 `engine` 改为 `src`。
   - `.clangd` 继续使用构建目录的编译数据库，无需调整；根目录与 `build/host` 的 `compile_commands.json` 由构建重新生成，不手工编辑。

5. **更新现有文档并清理旧目录**
   - 更新 [.trae/documents/executor-debug-thread-names.md](file:///E:/work/NodeGraph/.trae/documents/executor-debug-thread-names.md) 中旧头文件、私有实现和 CMake 路径。
   - 确认源码和有效配置不再引用旧 `engine/` 路径后，移除空置的整个 `engine/` 目录。
   - OpenSpec 与 tests 中没有旧路径引用，无需修改。

## 后续公共 API 边界

将来出现经过评审、需要交付给编辑引擎使用者的稳定接口时，再单独建立公共 `include/mediaflow/...`，让公开目标只传播该目录，内部 `src` 作为私有包含路径，并配套安装、导出和版本策略。本次不提前创建空公共 API 层。

## 验证

1. 重新配置并构建：`cmake -S . -B build/host`，随后 `cmake --build build/host`。
2. 运行 `ctest --test-dir build/host --output-on-failure`，并确认全量单元测试仍为 39/39 通过。
3. 对迁移后的 `local_serial_queue.cpp` 和 `flow.cpp` 运行 clangd 检查，要求 0 errors。
4. 如环境存在 clang-tidy，运行 `static-check`，确认递归匹配覆盖新目录。
5. 确认整个旧 `engine/` 目录已移除，编译数据库使用 `${PROJECT_SOURCE_DIR}/src`，源码与有效配置没有残留旧路径。
