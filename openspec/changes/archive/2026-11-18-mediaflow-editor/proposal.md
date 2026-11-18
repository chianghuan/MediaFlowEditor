## Why

目前唯一能播起草稿的路径是 [apps/preview/main.cpp](file:///e:/work/NodeGraph/apps/preview/main.cpp)：700 余行把执行器、解码链、合成、参数发布、时钟推进与停机逻辑写死在一个 `wmain` 里，任何上层（包括未来的移动端）都无法复用。NLE 草稿模型已经落地，但引擎还没有一个「给一份草稿和一个输出面就能播」的对象边界。

## What Changes

- 新增 `MediaFlowEditor` 总对象：接收资源基址、`AssetOpener` 与输出帧率，加载 NLE 草稿字符串后持有 `Timeline`、轨道顺序与 `EffectParamsVersion`。
- 新增 `Player`：编辑器的薄播控面板，支持 `play` / `pause` / `seek` / `stop` / `set_loop`；由编辑器在绑定输出面时创建，宿主经 `editor.player()` 访问，单 Editor 至多一个。
- 新增 `VideoSurface` 平台抽象：提供视口尺寸、渲染设备与 `present`，由平台实现负责把画布尺寸的合成结果缩放上屏，并在 Flow 析构前释放纹理池。
- 合成输出固定为草稿 `canvas` 尺寸；surface 仅负责缩放呈现，保证 `translate` 的归一化语义在任意窗口尺寸下一致。
- 为 `TokenPump` 补充会话重定基准能力，使暂停恢复、seek 与循环可以在同一时钟上重新起泵。
- 音频接口以空实现预留（`set_volume` / `set_mute`），待 audio-pipeline 落地后填充。
- 用 `MediaFlowEditor` + `Player` + 桌面 `VideoSurface` 重写 `apps/preview`，删除手工装配、首帧预检与画中画特例。
- 不在本轮实现：scrub（另开 scrub optimization change）、音频管线、播放中热更新草稿、多 player、导出。

## Capabilities

### New Capabilities

- `mediaflow-editor`: 编辑器总对象与播放器门面，覆盖初始化与草稿加载、播放器生命周期、传输语义（播放/暂停/seek/停止/循环/自然结束）、输出面契约与销毁顺序。

### Modified Capabilities

<!-- 无跨字段需求变更；本轮不改动既有 capability 的 requirement 文本。 -->

## Impact

- 新增 `src/mediaflow/editor/`（`editor`、`player`、`surface`、图工厂）与目标 `mediaflow_editor`，链接 core、ffmpeg 与 pipeline；`mediaflow_core` 保持无 ffmpeg 依赖。
- 修改 `core/runtime/token_pump`：增加按起始帧号重定基准的能力（纯新增接口，既有调用不受影响）。
- 修改 `apps/preview/main.cpp`：改为 Editor/Player 的薄外壳，删除约 500 行装配代码。
- 新增桌面 `VideoSurface` 实现（窗口 + CPU 渲染器 + 缩放呈现），位于 `platform/desktop_preview/`。
- 新增单元测试：假 surface 驱动状态机、循环与自然结束；构建与预览冒烟。
