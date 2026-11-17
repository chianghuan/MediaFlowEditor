# Executor 调试线程命名

## Context

当前 `ThreadPoolExecutor`、`TimerExecutor` 和 `LocalSerialQueue` 创建的 `std::thread` 都没有操作系统线程名，调试器中只能看到线程 ID，难以区分 demux、encode、timer 等职责。目标是在线程开始执行任何业务逻辑前设置 debugger 可识别的名称，并允许 Stage 的专用线程使用 `demuxerThread`、`encoderThread` 等精确名称。

`SerialExecutor` 只是可共享底层线程的 strand，`PlatformQueueExecutor` 包装外部队列；二者不拥有线程，因此不提供命名 API，避免误以为 strand 与线程一一对应。

## 实现方案

### 1. 给真正拥有线程的执行器追加可选名称

修改：

- `src/mediaflow/core/executor/thread_pool_executor.hpp`
- `src/mediaflow/core/executor/timer_executor.hpp`
- `src/mediaflow/core/executor/local_serial_queue.hpp`

构造函数按值接收 `std::string thread_name`，保留现有调用：

```cpp
ThreadPoolExecutor(std::size_t count = default_thread_count(),
                   std::string thread_name = "mediaflow");
TimerExecutor(Executor& base, std::string thread_name = "timerThread");
LocalSerialQueue(std::string thread_name = "localQueue");
```

命名规则：

- 单线程池使用原始名称，例如 `ThreadPoolExecutor(1, "demuxerThread")` 对应调试器中的 `demuxerThread`。
- 多线程池使用 `name-0`、`name-1` 等带序号名称。
- Timer 和 LocalSerialQueue 使用配置名称；显式传空字符串时保留系统默认名。
- 头文件注释给出“单线程池 + SerialExecutor 供给专用 Stage”的用法，并说明 strand 不等于线程。
- 名称按值传入并移动进各线程 lambda，由线程函数持有；禁止捕获 `string_view`，消除临时字符串生命周期风险。

### 2. 使用平台原生 debugger 线程名

新增私有声明 `src/mediaflow/core/executor/thread_name.hpp`：

```cpp
void set_current_thread_name(std::string_view name) noexcept;
```

在三个执行器的线程入口最前面调用，再进入原有 `run()` 循环。设置失败不影响执行器功能。

按平台拆分实现，并由 `src/mediaflow/core/CMakeLists.txt` 选择，core C++ 代码不写平台 `#ifdef`：

- `thread_name_windows.cpp`：从 `Kernel32.dll` 动态解析 `SetThreadDescription`，使用当前线程句柄；旧 Windows 没有该符号时安全跳过，不采用仅对特定调试器有效的 `RaiseException` 旧协议。
- `thread_name_apple.cpp`：当前线程调用单参数 `pthread_setname_np`。
- `thread_name_linux.cpp`：Linux/Android 使用 `prctl(PR_SET_NAME)`，避免 Android `pthread_setname_np` 的 API 等级限制。
- `thread_name_stub.cpp`：其他平台 no-op。

名称约定使用 ASCII。各平台用固定大小栈缓冲区并安全截断：Windows 最多 255 字符、Apple 63 字符、Linux/Android 15 字符，命名路径不分配内存、不抛异常。

### 3. 添加 debugger 名称回归测试

新增 `tests/unit/thread_name_test.cpp` 并登记到 `tests/CMakeLists.txt`：

- 在测试辅助代码中按平台读取当前 OS 线程名：Windows 动态解析 `GetThreadDescription`，Apple 使用 `pthread_getname_np`，Linux/Android 使用 `prctl(PR_GET_NAME)`；生产代码不增加仅供测试的 getter。
- 验证 `ThreadPoolExecutor(1, "demuxerThread")` 内执行协程时读取到精确名称，覆盖临时 `std::string` 传入后的生命周期安全。
- 验证 `LocalSerialQueue("encoderThread")` 回调线程名称。
- Timer 复用同一私有命名入口，不为读取其私有线程而扩大公共 API。

## 验证

1. 重新配置并构建 `build/host`，确认原有构造调用无需修改。
2. 运行 `mediaflow_unit_tests.exe ThreadName`，验证平台原生线程名。
3. 运行全量 `mediaflow_unit_tests.exe` 和 `ctest --test-dir build/host --output-on-failure`，确保执行器生命周期、调度和串行语义不回归。
4. 使用 clangd 检查修改文件，保持当前 IDE 配置无新增诊断。

不改变 OpenSpec 任务完成状态，不实现 Stage 自动线程分配，也不修改 `Executor` 公共接口。
