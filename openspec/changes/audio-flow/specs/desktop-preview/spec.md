## MODIFIED Requirements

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
- **AND** 预览的 Win32/GDI 头文件只出现在 `platform/desktop_preview`，WASAPI 头文件只出现在 Windows 音频平台后端；平台扫描仅豁免既有 `core/executor/thread_name_*` 线程命名实现

## REMOVED Requirements

### Requirement: 仅视频范围

**Reason**: 桌面预览需要试听真实媒体音轨并验证独立 AudioFlow 的倒放与设备生命周期，仅视频预览已不能满足开发验证目标。

**Migration**: 含音频素材由新增的默认设备输出路径播放；纯视频素材和未注入音频设备的核心播放器仍按既有视频路径工作。

## ADDED Requirements

### Requirement: 音视频预览输出

桌面预览 SHALL 在呈现视频帧的同时，通过默认声音设备输出素材音频。不含音轨的素材 SHALL 继续正常进行纯视频预览；声明了音频片段但设备或解码装配失败时 MUST 明确报错，MUST NOT 静默退化为无声成功。

#### Scenario: 含音频的素材

- **WHEN** 打开同时包含音频与视频的素材且默认设备可用
- **THEN** 窗口呈现视频帧，默认设备输出对应媒体音频，播放控制同时作用于两路

#### Scenario: 纯视频素材

- **WHEN** 打开不含音轨的素材
- **THEN** 预览继续呈现视频，不因没有音频流而报错

### Requirement: 自动音频验证素材与运行统计

Windows 预览 SHALL 提供自动生成测试素材的运行模式，生成包含真实压缩音频的正放与倒放片段，并完整经过草稿加载、共享 Source、音频解码、倒放消费和设备输出路径。

该模式 SHALL 支持非交互自动退出和机器可读统计，至少包含设备打开/启动、实际解码帧数、提交设备的非静音帧数、倒放帧数、设备回调帧数、播放期容器读取、欠载与错误状态。自动成功 MUST 同时要求真实设备启动、媒体非静音样本和倒放样本被提交；MUST NOT 仅凭进程存活或回调次数判定成功。

#### Scenario: 自动正放倒放验证

- **WHEN** 以自动音频验证模式启动预览并覆盖完整正放与倒放时间区间
- **THEN** 进程到时自动退出且解码、非静音、倒放和设备回调统计均大于零
- **THEN** 缓存路径播放期容器读取为零，无解码、缓存或设备错误时进程返回成功，否则返回非零

#### Scenario: 验证证明边界

- **WHEN** 自动统计满足成功条件
- **THEN** 可确认真实媒体样本已提交默认设备且覆盖倒放片段
- **THEN** 人耳实际听感仍需用户试听确认，不以设备统计代替听感声明
