## 1. 构建隔离与骨架

- [x] 1.1 根 `CMakeLists.txt` 增加 `MEDIAFLOW_BUILD_DESKTOP_PREVIEW` 选项（默认 OFF），`platform/CMakeLists.txt` 在「选项开启且 `WIN32`」时才注册 `desktop_preview` 子目录。验证：默认配置下 `cmake --build` 不出现预览目标且现有测试全绿；选项开启但模拟非 Windows 时只输出跳过提示、其余目标正常
- [x] 1.2 建立 `src/mediaflow/platform/desktop_preview/` 静态库 `mediaflow_desktop_preview`（链接 `core`/`hal`/`pipeline`，需要时链接 `ffmpeg`）与 `apps/preview/` 独立可执行 target `mediaflow_windows_preview`，公开头只暴露 `hal`/`core` 类型。验证：`cmake --build <build-dir> --target mediaflow_windows_preview` 可只构建预览及其必要依赖（Makefile 生成器等价于 `make mediaflow_windows_preview`），两个目标可独立构建，且预览可执行目标不出现在产品目标链接列表中
- [x] 1.3 确立目录依赖边界：`desktop_preview` 单向依赖 `core`/`hal`/`pipeline`/`ffmpeg`，上层不得被反向引用。验证：扫描 `windows\.h` 时除既有 `core/executor/thread_name_*` 线程命名平台实现外只在 `platform/desktop_preview` 命中；`core`/`hal`/`pipeline` 不新增预览依赖，其 CMake 依赖中不出现预览目标

## 2. CPU 渲染后端（M1）

- [x] 2.1 实现 `DesktopGpuContext`：按 `(kind,size,format)` 建立 BGRA8 纹理池，traits 同时分配 `GpuTexture` 与像素块，`payload_size=0`、fence 立即完成；`import_texture` 仅接受 `cpu_buffer` 且不拷贝。验证：单测覆盖不同池键不混池、`payload_size` 为 0、导入后帧指针与源指针一致、`native_texture` 导入返回 `unsupported_format`
- [x] 2.2 实现 `DesktopCpuRenderer`：`configure` 只接受 `bgra8`/`rgba8`，`render` 按图层顺序做 `source_over`/`add`/`multiply`、opacity 与从 4x4 矩阵提取的缩放/平移。验证：单测用已知纯色图层比对输出像素（容差内），并验证不支持的输出格式返回 `unsupported_format`
- [x] 2.3 实现 Win32 窗口：注册窗口类、创建窗口、消息循环、处理 `WM_SIZE`/`WM_CLOSE`，启动时设置 per-monitor DPI 感知。验证：手动运行空窗口可正常打开、缩放与关闭，进程退出码为 0，无残留线程

## 3. 呈现与驱动（M1 完成）

- [x] 3.1 实现 `DesktopPresenter`（`IFramePresenter`）：把 `cpu_buffer` 帧拷入后备 DIB、加锁交换缓冲并 `PostMessage` 通知，`WM_PAINT` 用 `StretchDIBits` 绘制。验证：单测验证 two-buffer 交换顺序、非 `cpu_buffer` 载荷返回错误；窗口销毁后 `present` 返回错误而不崩溃
- [x] 3.2 实现预览专用 `TestPatternSource` 阶段（只存在于 `desktop_preview`，不注册进 `BackendRegistry`）。验证：独立运行时窗口显示随时间变化的图卡，帧率与驱动配置一致
- [x] 3.3 在 `apps/preview` 中装配 `TestPatternSource → PreviewSinkStage`，用 `TokenPump` + `FixedIntervalClock` 在独立线程驱动，主线程跑消息循环。验证：窗口连续呈现图卡；点击关闭后 1 秒内进程退出，无卡死或槽位泄漏（TokenAdmission 计数归零）

## 4. 接入真实解码链路（M2，依赖 video-decode-pipeline）

- [x] 4.1 实现预览专用 `PreviewColorStage`：按紧凑布局做 BT.601/709 的 YUV420/422/444 → BGRA 查表转换，支持按输出尺寸降采样；未知布局显式报错。验证：单测用已知色卡输入比对输出（容差内），并验证不支持布局返回错误
- [x] 4.2 用真实素材装配 `DemuxStage → VideoDecodeStage → UploadStage → PreviewColorStage → PreviewSinkStage`。验证：窗口播放素材视频，连续 300 帧不重建解码器实例（复用统计为 1）；播放期间无崩溃、无槽位泄漏
- [x] 4.3 处理素材异常：文件不存在、容器无视频流、首帧解码失败时向 stderr 输出中文原因并返回非零码。验证：三种情况各跑一次，不创建窗口挂死、不静默成功
- [x] 4.4 处理窗口缩放与素材尺寸不一致：绘制按客户区拉伸，帧缓冲尺寸不随窗口变化。验证：缩放窗口过程中画面持续更新且无越界访问（Debug 构建下无断言）

## 5. 接入正式合成与时钟（M3，依赖 video-compose-export、playback-sync）

- [x] 5.1 用正式 `ColorConvertStage` 与 `CompositorStage` 替换 `PreviewColorStage`；若正式阶段经 `IRenderer::render` 提交 YUV 输入，则扩展 `DesktopCpuRenderer` 的输入平面支持（不新增 HAL 接口）。验证：同一素材在 M2 与 M3 下画面一致（同帧抽样比对），预览装配中不再引用 `PreviewColorStage`
- [x] 5.2 用 `Transport` 与固定帧率时钟源替换 `FixedIntervalClock` 的直接驱动，保持同一线程与窗口结构。验证：token 时间戳跟随传输状态推进；关闭窗口时传输停止、在途 token 取消，进程正常退出
- [x] 5.3 删除 `PreviewColorStage` 及其测试，确认预览装配只走正式阶段。验证：全量构建与测试通过，源码中不再存在该阶段的引用

## 6. 回归与边界

- [x] 6.1 以 `MEDIAFLOW_BUILD_DESKTOP_PREVIEW=OFF` 完整构建并跑全部测试。验证：预览目标不存在，测试结果与引入本 change 前一致
- [x] 6.2 平台依赖扫描与移动端影响检查。验证：预览新增的 `windows.h` 等平台头只在 `platform/desktop_preview` 出现，扫描仅豁免既有 `core/executor/thread_name_*`；iOS/Android 目标不链接预览可执行文件及其后端；`core`/`hal`/`pipeline` 头文件不出现桌面平台类型
