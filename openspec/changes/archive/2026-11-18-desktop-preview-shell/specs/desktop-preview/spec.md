## Purpose

定义开发期桌面预览外壳的行为边界：在桌面平台以窗口呈现运行时视频链产出的帧，仅供开发观察，不进入产品产物、不改变核心播放语义。

## ADDED Requirements

### Requirement: 预览窗口呈现

桌面预览可执行程序 SHALL 在窗口中按视频帧的时序呈现运行时图输出的帧，作为开发期观察画面的唯一入口。

#### Scenario: 播放时呈现

- **WHEN** 预览程序以有效素材启动且视频链产出帧
- **THEN** 窗口按帧时序显示这些帧，画面内容与链输出一致
- **THEN** 窗口尺寸与标题反映素材的实际尺寸与名称

#### Scenario: 暂无可呈现帧

- **WHEN** 视频链尚未产出可呈现帧或当前时刻无素材
- **THEN** 窗口保持打开并显示空白或占位画面，进程不退出、不崩溃

#### Scenario: 呈现不阻塞时钟

- **WHEN** 呈现耗时超过一帧间隔
- **THEN** 允许跳过该帧的呈现并继续推进后续帧，播放时钟不因呈现而阻塞

#### Scenario: 正常退出

- **WHEN** 用户关闭预览窗口
- **THEN** 播放驱动在有限时间内停止，在途帧与纹理资源被释放，进程正常退出

### Requirement: 可选构建与平台隔离

桌面预览 MUST 通过显式构建选项启用，默认不构建；其平台相关实现 MUST 与其他层隔离。

#### Scenario: 默认构建不受影响

- **WHEN** 未开启桌面预览构建选项
- **THEN** 不产生预览可执行目标，核心层、抽象层与阶段层的构建产物与行为不变

#### Scenario: 独立构建 Windows 预览目标

- **GIVEN** 在 Windows 配置时开启 `MEDIAFLOW_BUILD_DESKTOP_PREVIEW`
- **WHEN** 仅请求构建 `mediaflow_windows_preview` target
- **THEN** 生成 `mediaflow_windows_preview.exe`，且构建范围仅限该目标及其必要依赖
- **AND** 使用 Makefile 生成器时可通过 `make mediaflow_windows_preview` 请求同一目标
- **AND** 预览可执行目标不被任何产品目标链接

#### Scenario: 不支持的平台

- **WHEN** 在非 Windows 平台开启桌面预览构建选项
- **THEN** 构建跳过预览目标并给出提示，其余目标照常构建

#### Scenario: 平台依赖不扩散

- **WHEN** 检查核心层、抽象层与阶段层源码
- **THEN** 本变更不在其中新增桌面平台 SDK 头文件，也不新增以平台为条件的散落编译分支
- **AND** 预览的 Win32/GDI 头文件只出现在 `platform/desktop_preview`；平台扫描仅豁免既有 `core/executor/thread_name_*` 线程命名实现

### Requirement: 开发期限定

桌面预览 SHALL 仅作为开发工具存在，MUST NOT 进入移动端产物，也 MUST NOT 改变核心播放的时间语义。

#### Scenario: 移动端构建不引用预览

- **WHEN** 为 iOS 或 Android 构建产品产物
- **THEN** 产物不链接预览可执行程序及其平台后端

#### Scenario: 核心语义不被改写

- **WHEN** 关闭预览构建选项或移除预览目录
- **THEN** 核心播放、合成与导出行为与引入预览前完全一致

### Requirement: 仅视频范围

本期桌面预览 SHALL 只呈现视频；音频输出与音画同步不属本期范围。

#### Scenario: 含音频的素材

- **WHEN** 打开同时包含音频与视频的素材
- **THEN** 预览只呈现视频帧，不输出音频，也不因缺少音频输出而报错
