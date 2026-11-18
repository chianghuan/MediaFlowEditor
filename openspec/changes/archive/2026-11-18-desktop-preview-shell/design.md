## Context

动机见 `proposal.md`。当前状态决定实现方式：

- `hal` 已有 `IRenderer`（含 `IGpuContext`、`GpuTexture`、fence 约定）、`IVideoDecoder`、`IFramePresenter`；`core` 已有 `Stage`/`Flow`/`TokenPump`/`FixedIntervalClock` 与 `PreviewSinkStage`。
- `ffmpeg` 软解输出紧凑平面 YUV（`yuv420p` 等），项目因许可证禁止 swscale，宁可视色转换只能由 CPU 代码完成。
- `platform/` 目前只有 CMake 占位，没有任何后端；仓库没有任何可执行入口。
- `video-decode-pipeline`（Demux/Decode/Upload）、`video-compose-export`（ColorConvert/Compositor）、`playback-sync`（Transport/CFR）尚未实现，预览装配必须允许分阶段接入。

硬约束：核心/抽象/阶段层不得新增预览平台 SDK 依赖与散落 `#ifdef`；预览的 Win32/GDI 实现只能存在于 `platform/desktop_preview`，并由构建选项隔离。`core/executor/thread_name_*` 是既有线程命名平台实现，作为扫描例外保留，不属于本变更新增的预览后端。

## Goals / Non-Goals

**Goals:**

- 提供一个默认可关闭、只在桌面开发机构建的预览可执行程序，能把帧真正画到窗口上。
- 以现有 HAL 接口实现 CPU 渲染后端与呈现端，不新增 HAL 接口、不改核心语义。
- 让预览外壳在正式阶段（解码/合成/时钟）尚未落地时也能先验证窗口与呈现路径。

**Non-Goals:**

- 音频输出、音画同步、音频设备后端。
- GPU 渲染、硬件解码、macOS/Linux 后端。
- 编辑交互（时间线 UI、seek 控件、多轨操作）、导出、性能调优指标。
- 把预览用的过渡阶段提升为正式实现或注册进 `BackendRegistry`。

## Decisions

### D1 目录与依赖方向

```
apps/preview/                          # 可执行入口：参数解析、窗口、驱动
src/mediaflow/platform/desktop_preview/ # 静态库：窗口、CPU 渲染后端、呈现、过渡阶段
```

- 依赖方向单向：`apps/preview` → `platform/desktop_preview` → `core`/`hal`/`pipeline`/`ffmpeg`。
- `desktop_preview` 的公开头只暴露 `hal`/`core` 类型（如返回 `std::unique_ptr<hal::IRenderer>` 的工厂与窗口配置），不向上层泄漏 Win32 类型。
- 预览新增的 Win32 头文件只出现在该子目录的 `.cpp` 内；扫描时仅豁免既有 `core/executor/thread_name_*` 线程命名平台实现，其余位置不得新增 `windows.h`、`windowsx.h` 等依赖。

替代方案：WinForm/.NET 子进程 + 共享内存传帧。被否：引入第二套运行时、跨进程/跨语言拷贝与构建集成成本都高于 Win32 + GDI 位图，而本期只需要「把一张 BGRA 图贴到窗口」。

### D2 构建隔离

- 根 `CMakeLists.txt` 新增 `option(MEDIAFLOW_BUILD_DESKTOP_PREVIEW "构建桌面预览程序（仅开发用，仅 Windows）" OFF)`，仅在 `MEDIAFLOW_BUILD_DESKTOP_PREVIEW AND WIN32` 时接入 `apps/preview`。
- `platform/CMakeLists.txt` 在相同条件下 `add_subdirectory(desktop_preview)`，产出 `mediaflow_desktop_preview` 静态库；`apps/preview` 注册独立可执行 target `mediaflow_windows_preview`，输出同名 `.exe`，入口只负责窗口启动与装配。
- 不增加额外 custom target；可执行 target 本身就是独立 make target。开启选项后可通过 `cmake --build <build-dir> --target mediaflow_windows_preview` 仅构建预览及其必要依赖，Makefile 生成器下等价命令为 `make mediaflow_windows_preview`。
- 选项开启但非 Windows：输出一条 `message(STATUS ...)` 后跳过，其余目标照常构建。
- 预览目标不被任何产品目标链接；关闭选项时不注册预览 target，CMake 图与当前完全一致。

替代方案：用源码内 `#ifdef _WIN32` 包裹整个后端。被否：那正是项目禁止的散落分支；平台选择属于构建层，源码不感知。

### D3 CPU 渲染后端

`DesktopCpuRenderer` 实现 `IRenderer`，`DesktopGpuContext` 实现 `IGpuContext`：

- **纹理池**：每个 `(kind, size, format)` 一个池；traits 分配 `GpuTexture` 元数据 + 一块 `width*height*4` 的 BGRA8 像素，`native_texture` 指向像素块，`payload_size = 0`（遵循 D17：几何从结构体读）。`completion_fence = 0`（CPU 路径立即完成）。
- **执行器**：与 mock 后端一致，`InlineExecutor` + `SerialExecutor`；`render` 在调用线程同步完成，不额外开线程，也不加锁（由渲染阶段单线程访问）。
- **configure**：接受 `bgra8` / `rgba8`，其余返回 `unsupported_format`；输出池按配置的池键建立。
- **render**：按图层数组顺序从下到上合成，支持 `source_over` / `add` / `multiply`、`opacity`，以及从列主序 4x4 矩阵提取的 2D 缩放与平移（最近邻采样）；输出统一为 `bgra8`（GDI 32bpp 直接可用，避免呈现时再转一次）。
- **import_texture**：只接受 `cpu_buffer`，包装指针生成帧视图、不拷贝——这是软解 YUV 帧零拷贝进入渲染层的通道；同时持有 `ExternalTexture::owner`，保证上游局部帧释放后源载荷仍存活。`native_texture` / `platform_buffer` 返回 `unsupported_format`，由调用方显式降级。

不新增 HAL 接口。若 `video-compose-export` 的 `ColorConvertStage` 通过 `IRenderer::render` 提交 YUV→RGBA 转换，则本后端在 M3 扩展 `render` 对输入平面的支持，接口保持不变。

### D4 呈现：DIB 双缓冲 + 消息通知

`DesktopPresenter` 实现 `IFramePresenter`：

- `present(token, frame)` 校验载荷为 `cpu_buffer` 且格式可显示，把像素拷贝到后备 DIB 段（呈现层唯一一次整帧拷贝），加锁交换前后台缓冲，`PostMessage(WM_APP_PRESENT)`，立即返回。
- UI 线程在 `WM_PAINT` 中用 `StretchDIBits`（`HALFTONE` 缩放）把前台 DIB 画到窗口；窗口缩放只影响绘制，不改变帧缓冲尺寸。
- 呈现失败（格式不支持、无窗口）返回错误码而非崩溃；`PreviewSinkStage` 的截止时间跳过逻辑照常生效。

替代方案：播放线程直接 `GetDC` + 绘制。被否：窗口有线程亲和，且绘制节奏会被消息循环拖住，违反「呈现不阻塞时钟」；双缓冲只多一次拷贝，换来确定性。

### D5 线程与驱动

- 主线程持有窗口并跑消息循环；播放驱动在独立线程上，使用 `core::TokenPump` + `core::FixedIntervalClock`，每 tick `sync_wait(flow.execute(token))`，token 截止时间 = 当前 + 一帧间隔。
- `WM_CLOSE` 置停止标志并 `PostQuitMessage`，主线程 join 驱动线程后再销毁 `Flow` 与渲染器；窗口销毁后任何 `present` 都返回错误而非访问悬空句柄。
- `playback-sync` 落地后把 `FixedIntervalClock` 替换为 `Transport`，驱动形状不变。

不在预览里自建第二套时间语义——否则预览与产品播放会出现两套节拍定义。

### D6 分三个里程碑接入，共用同一套外壳

| 里程碑 | 装配 | 前置依赖 |
| --- | --- | --- |
| M1 | `TestPatternSource → PreviewSinkStage`（合成图卡） | 无 |
| M2 | `DemuxStage → VideoDecodeStage → UploadStage → PreviewColorStage → PreviewSinkStage` | `video-decode-pipeline` |
| M3 | 替换为 `ColorConvertStage → CompositorStage`，`Transport` 驱动 | `video-compose-export`、`playback-sync` |

M1 让窗口、纹理池、呈现与退出路径立即可验证；M2/M3 只替换 flow 装配，窗口与后端不返工。

### D7 预览专用过渡阶段

- `TestPatternSource` 与 `PreviewColorStage` 只存在于 `platform/desktop_preview`，是 `core::Stage` 的派生类，不注册进 `BackendRegistry`，不被 `pipeline` 引用。
- `PreviewColorStage` 用查表法做 BT.601/709 的 YUV420→BGRA（无 swscale），并支持按窗口尺寸降采样输出。
- M3 完成后删除 `PreviewColorStage`，避免与正式 `ColorConvertStage` 长期双实现；删除任务写进 tasks。

### D8 启动与错误

- 命令行：`mediaflow_windows_preview <素材路径>`；可选 `--fps <n>` 覆盖驱动帧率、`--size <WxH>` 覆盖输出尺寸。
- 打开失败、无视频流、解码首帧失败：向 stderr 打一条中文错误并返回非零码，不弹对话框、不进入消息循环。
- 本期不做 seek / 暂停 UI；关闭窗口即退出。

### D9 零拷贝导入的源帧所有权

M2 实机验证发现：`UploadStage` 的局部上游 `FrameRef` 在下游消费导入纹理前释放；当解码池保留列表已满时，源 YUV 缓冲会被立即销毁，形成悬空指针。为避免复制整帧或引入预览专用保活阶段，`ExternalTexture` 增加可选 `core::FrameRef owner`，`UploadStage` 传入上游帧，导入后端随纹理元数据持有该所有者。所有者允许随池化元数据保留至复用或后端销毁，但不得早于导入帧释放；这是加法式生命周期修复，不改变纹理格式、池键或渲染行为。

## Risks / Trade-offs

- [1080p 每帧 CPU 合成 + 拷贝开销] → M1 即可用 `--size` 降采样；`StretchDIBits` 只放大到窗口尺寸，不逐帧重建 DIB。
- [预览专用色彩阶段与正式 `ColorConvertStage` 行为漂移] → 严格限定在 dev-only 子目录并保留 M3 删除任务；不与正式阶段共享命名或注册。
- [Win32 高 DPI 下画面模糊] → 启动时设置 per-monitor DPI 感知，绘制按客户区尺寸拉伸；不引入布局系统。
- [关闭选项后的构建未被验证] → 每次交付同时跑一次 `MEDIAFLOW_BUILD_DESKTOP_PREVIEW=OFF` 构建，确认目标不存在且测试全绿。
- [软解 YUV 的平面布局与呈现假设不一致] → 只接受 `yuv420p`/`yuv422p`/`yuv444p` 紧凑布局，其余格式明确报错，不猜测步长。
