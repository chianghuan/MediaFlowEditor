## Why

核心链路目前只能靠单元测试间接验证，没有任何可运行的程序能把解码/合成结果呈现到屏幕上，开发期每次确认画面都只能靠看测试断言。需要一个最小桌面预览外壳，作为当前开发阶段的观察窗口；产品目标是 iOS / Android，桌面预览仅为开发便利，必须与产品代码隔离且不进入移动端产物。

## What Changes

- 新增桌面预览可执行程序：Win32 窗口 + CPU 软件呈现（GDI 位图），仅呈现视频。
- 新增 `platform/desktop_preview` 平台后端：CPU 版 `IRenderer` / `IGpuContext` 与 `IFramePresenter`，全部平台 SDK 引用收敛在该子目录。
- 新增构建选项 `MEDIAFLOW_BUILD_DESKTOP_PREVIEW`（默认 OFF）；未开启或非 Windows 平台时不产生任何预览目标，核心/抽象/阶段层构建产物不变。
- 预览装配复用既有 Stage / Token 契约（Demux → Decode → Upload → 色彩 → 合成 → PreviewSink），不直接调用 FFmpeg API；预览专用阶段只在本切换器内，作为正式阶段落地前的过渡。
- 音频输出与音画同步不在本期范围（后置）。

## Capabilities

### New Capabilities

- `desktop-preview`: 开发期桌面预览外壳的行为契约——窗口呈现、可选构建与平台隔离、开发期限定、仅视频范围。

### Modified Capabilities

（无——预览只消费既有能力，不改变 `runtime-frame-graph`、`playback-clock` 等现有行为。）

## Impact

- 新增 `src/mediaflow/platform/desktop_preview/`（Win32 窗口、CPU 渲染后端、DIB 呈现、预览专用过渡阶段）与 `apps/preview/`（可执行入口）；`platform/CMakeLists.txt`、根 `CMakeLists.txt` 各增加一段受选项保护的子目录注册。
- 依赖 `video-decode-pipeline`（Demux/Decode/Upload）、`video-compose-export`（ColorConvert/Compositor）、`playback-sync`（Transport/CFR 时钟）；在这些完成前，预览外壳以测试图卡先行验证窗口与呈现路径。
- 除为零拷贝导入补充源帧所有权外，不修改 core / hal / pipeline 的既有接口与行为；该修复仅在 `ExternalTexture` 增加可选 `FrameRef` 所有者，并由 `UploadStage` 传递。移动端后端、GPU 渲染、导出、编辑交互均不受影响。
