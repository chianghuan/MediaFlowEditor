## Why

引擎目前只有运行时时间线（`core::Timeline`），缺少可持久化、可跨端传输的剪辑文档层。移动端编辑器需要产出草稿，桌面预览与后续导出需要消费同一份草稿；没有统一模型时，时间语义、倒放方向、图层参数只能散落在各端实现里。

本 change 定义 NLE 草稿的 JSON 契约与加载路径：草稿不经过任何中间文档对象，加载即翻译为运行时时间线条目、资源映射与渲染参数快照，再由现有 `FlowCompiler` 增量建图。

## What Changes

- 新增 `src/mediaflow/draft/`，源文件并入现有 `mediaflow_core`，**不新增静态库目标**；vendored 的 `nlohmann/json.hpp` 单头只在一个 TU 内包含。
- **不引入 `Draft`/`Track`/`Clip` 等中间文档结构**：解析直接产出构建结果——`core::Timeline` 片段、`asset id -> SourceId` 与 `TrackId -> kind` 两张映射、`TrackId -> 显示序号` 顺序表、不可变渲染参数快照、警告列表。
- 草稿时间统一为**整数毫秒**，翻译边界一次换算为 `std::chrono::nanoseconds`；不携带帧率与采样率。
- 顶层 `canvas{width,height}` 仅用于 `transform` 的坐标换算；`translate` 归一化到画布，`scale` 相对素材原生像素。
- `source.in/out` 始终升序；倒放由显式 `reverse` 布尔表达，翻译时交换源区间并置 `reversed`。
- 每条轨道带生成端给出的稳定 `id`（随机串或 hash），**不由数组下标推导**；`tracks[]` 数组顺序 MUST 原样保留，作为界面回显顺序，加载器不排序、不按 id 重排。渲染层级由片段 `layer` 决定，与轨道显示顺序解耦。
- 渲染类参数（当前为 `transform`）不进入 `Clip`，也不由各阶段各自读取：翻译期组装成不可变 `EffectParams`，由控制面以可原子替换的版本发布；**`EffectStage` 是唯一切面**——在每拍入口读取一次版本，把汇合到的轨道帧物化为图层样本，并在同一节点应用参数。参数编辑只换版本指针，下一拍生效，不取消在途 token、不重建图。
- 轨道链不再包含逐轨参数包装阶段：链止于上传，`track/clip/layer` 与参数都由 `EffectStage` 在汇合时确定；预览里的 `PreviewTrackStage` 删除。
- 结构类变更（轨道/片段增删、边界变化）走 epoch 换代 + 现有 `FlowCompiler::compile()` 增量复用。
- 素材路径为 POSIX 相对路径；跨平台的基址拼接抽成独立的 `PathResolver`（纯函数），文件打开/探测由宿主注入的 `AssetOpener` 完成。
- 加载采用宽容策略：未知类型跳过或忽略并记录警告；`in == out`、`end <= start` 的片段跳过；`speed <= 0` 按 1.0；不做跨字段强校验。
- 不实现保存：引擎只消费草稿，草稿的序列化归生产端。字段顺序不构成契约。

## Capabilities

### New Capabilities

- `nle-draft-model`: 草稿 JSON 契约、宽容加载、路径解析、到运行时时间线与渲染参数快照的翻译规则，以及参数/结构两类更新语义。

### Modified Capabilities

（无）

## Impact

- 新增代码：`src/mediaflow/draft/`（`draft_loader.*`、`draft_path.*`、`render_params.hpp`）与 `core/runtime/render_params.hpp`。
- 修改代码：`core/runtime/effect_stage.*`（入口读取版本、物化图层样本、应用参数）、`pipeline/compositor_stage.*`（按 `(track, clip_id)` 生成渲染层）、`apps/preview/main.cpp`（删除 `PreviewTrackStage`）；`Token` 结构不变。
- 新增依赖：`third_party/nlohmann/json.hpp`（MIT，vendored 固定版本）与许可证说明；以 `SYSTEM` 方式包含，避免 `/WX` 与 `-Werror` 误报。
- 构建：`src/mediaflow/core/CMakeLists.txt` 追加草稿源文件；不新增库目标。
- 测试：新增 `tests/unit/draft_loader_test.cpp`，覆盖加载、倒放翻译、轨道顺序、路径解析、容错分支、参数快照与增量更新语义。
- 平台约束：草稿层不包含任何平台 SDK 头文件、不引入平台 `#ifdef`；解析入口不依赖异常跨边界传播。
