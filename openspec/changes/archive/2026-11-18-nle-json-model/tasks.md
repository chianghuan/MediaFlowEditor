## 1. 依赖与构建接入

- [x] 1.1 在 `third_party/nlohmann/` 引入固定版本的 `json.hpp` 单头与 MIT 许可证，并在文件头注明版本；验证：文件存在且仅被 `draft_loader.cpp` 包含
- [x] 1.2 在 `src/mediaflow/core/CMakeLists.txt` 追加 `../draft/draft_loader.cpp` 与 `../draft/draft_path.cpp`，以 `SYSTEM` 方式私有包含 `third_party`，不新增库目标；验证：CMake 配置与构建通过，且没有第三方告警触发 `/WX` 或 `-Werror`

## 2. 路径与资源接入

- [x] 2.1 实现 `PathResolver(base_dir, POSIX 相对路径) -> 平台路径`：拒绝盘符、绝对路径与反斜杠，纯函数、不访问文件系统；验证：单测覆盖 `media/a.mp4`、`C:\media\a.mp4`、`/abs/a.mp4`、`media\a.mp4` 四种输入
- [x] 2.2 定义宿主注入的 `AssetOpener` 接口（资源 id + 平台路径 -> `SourceId` 或失败），加载器只调用该接口；验证：单测用假实现返回成功/失败，断言片段进入或退出构建并产生警告

## 3. 加载与翻译

- [x] 3.1 实现结构解析：顶层 `version` / `canvas` / `assets` / `tracks`，语法错误或缺少 `tracks` 返回错误；验证：单测覆盖合法最小草稿、非法 JSON、缺少 `tracks` 三种输入
- [x] 3.2 实现字段读取助手（类型检查 + 缺省值 + 警告），禁止未检查的 `get`/`at`；验证：单测覆盖类型错误字段被忽略或取缺省值且不崩溃
- [x] 3.3 实现宽容语义：类型不匹配片段、`in == out`、`end <= start`、未知轨道/片段类型跳过；`speed <= 0` 按 1.0；`in > out` 交换并告警；未知 attachment 忽略；验证：每个分支至少一个单测断言产物与警告内容
- [x] 3.4 实现轨道解析：稳定 `id`、`kind`、`tracks` 顺序原样保留到 `TrackOrder`，不排序、不用下标生成 id；验证：单测用乱序且非字母序的 id，断言顺序与 id 均不变
- [x] 3.5 实现片段翻译：毫秒乘 1,000,000 转纳秒、`reverse` 交换源区间并置 `reversed`、`layer` 原样进入请求；验证：单测断言 1234ms 对应 1,234,000,000ns，以及倒放片段的 `source_in/source_out/reversed`
- [x] 3.6 实现渲染参数版本：`transform` 的 `translate` 按画布换算为像素、`scale` 原样保留、音频片段忽略 `transform`、未知附件不影响产物；验证：单测断言 1280x720 画布下 `translate{0.5,0}` 得到 (640,0)，`scale{0.5,0.5}` 原样保留
- [x] 3.7 确认翻译产物的时间线语义沿用现有实现（活动窗口 `[start,end)`、同刻只有后一片段活动）；验证：单测查询边界时刻，断言只有后一片段返回

## 4. 运行时契约

- [x] 4.1 定义 `EffectParams`（按 `(track, clip_id)` 索引）与控制面可原子替换的版本源，未发布版本等价于单位变换；验证：单测替换版本后读到新表，旧表仍有效且生命周期正确
- [x] 4.2 `EffectStage` 在 `on_execute()` 入口读取一次版本，把「ok、只有帧、无样本」的轨道物化为 `LayerSample`（`track/clip/layer` 取自本拍副本），参数在 `on_render()` 应用；验证：单测断言上游只返回帧时仍得到正确层数与 `layer`，且不同版本产出不同变换矩阵
- [x] 4.3 参数更新路径：控制面原子替换版本，不换代次；验证：单测在两次执行之间替换版本，断言已过合成阶段的帧保持旧值、尚未进入的使用新值，且 `FlowCompiler` 复用计数不变
- [x] 4.4 结构更新路径：轨道/片段增删递增代次并调用增量编译；验证：单测新增一条轨道后，`FlowUpdateResult.created_tracks == 1` 且 `reused_tracks` 等于原轨道数（`flow_compiler_test.cpp` 的 `AddsAndRemovesOnlyAffectedChains` 已覆盖）
- [x] 4.5 删除 `PreviewTrackStage`，预览两路的 `scale/translate` 改由版本源提供；验证：两路画面的位置与缩放与删除前一致，轨道链末端只剩上传阶段

## 5. 测试与集成

- [x] 5.1 把新增单测加入现有测试目标，使用 `draft_loader` 过滤运行；验证：`mediaflow_unit_tests` 全部通过
- [x] 5.2 全量构建（含告警即错误）通过；验证：`cmake --build` 目标 `mediaflow_windows_preview` 与测试目标均成功
- [x] 5.3 用一份三秒草稿做冒烟：两条视频轨 + 一条音轨、含倒放与 `transform`；验证：单测断言轨道数、显示顺序、片段数、倒放方向、画布换算与音频告警
