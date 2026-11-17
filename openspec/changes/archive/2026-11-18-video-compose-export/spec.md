# video-compose-export 实施规格（6.6–6.12）

本文件把 design.md 的决策落到可执行的文件级改动与验收步骤。任务清单以
[tasks.md](tasks.md) 为准；每完成一项即把对应 `- [ ]` 改为 `- [x]`。

## 1. 已收口的设计决策

### D-A 像素帧形态与验证基线

`pipeline` 层新增紧凑像素帧描述 `VideoFrameFormat`（`PixelLayout::rgba8` /
`yuv420p` / `yuv422p` / `yuv444p` / `nv12`，8bit，payload 为按平面紧排的字节）。
色彩转换、几何变换、转场、基础效果都在这套 CPU 参考帧上实现：它们是确定性
基线，可用已知色卡与参考帧做容差验证；GPU 合成仍经 `hal::IRenderer`。
所有阶段不读 `token.output_kind`，批次差异只由参数与图组成表达（D14）。

### D-B 转场参数通道（原 Open Question 收口）

转场参数（起止时间、时长、模式）走**阶段参数通道**，在装配期由构造函数注入；
不进入 token。理由：参数只在编辑期变化（变化时重建/重配链），token 需在所有
轨道间保持同一份小对象，且转场进度可由 `token.timeline_ts` 纯函数推导。
每 token 的进度 `progress(ts)` 是确定性的，不缓存。

### D-C 合成与效果

- `CompositorStage` 继承 `core::EffectStage`：基类等齐轨道并按
  `(layer, track, clip_id)` 排序，派生类只把有序图层一次性交给
  `IRenderer::render()`（GPU pass 串行、fence 随 `GpuTexture` 流转）。
- 失败轨道的占位帧由 `CompositorStage::on_placeholder()` 从渲染器输出纹理池
  取得，占位策略仍由 `TrackFallbackConfig` 显式声明。
- 基础效果阶段只做纯函数处理（LUT 最近邻 + 透明度），不缓存跨帧状态，
  因此参数轨迹相同即输出相同帧（D14 第 3 条）。

### D-D 编码与封装所有权

`VideoEncodeStage` 持有 `hal::IVideoEncoder&`，`MuxerStage` 持有
`hal::IMuxer&`，二者**都不拥有**后端实例；实例由导出装配层持有，装配层负责
`open` / `write_header` / `write_trailer`。`MuxerStage::finish()` 仅作为装配层
可选的 trailer 入口（幂等）。编码器由 `VideoEncodeStage::prepare()` 配置并
经 `stream_params()` 交给装配层装配封装器，视频链不独占封装器生命周期。

### D-E 呈现延迟上报

`core::PreviewSinkStage` 新增 `present_latency()`：从 token 进入汇点到
`IFramePresenter::present()` 返回的耗时，仅在成功呈现后更新；`skipped` /
`cancelled` 不更新。同步模块（playback-sync）据此读取 `present_latency`。
迟到帧仍由 deadline 在汇点跳过，节点层不丢帧。

## 2. 文件级改动

### 2.1 共享帧布局（新增）

- `src/mediaflow/pipeline/video_frame.hpp` / `.cpp`
  - `enum class PixelLayout`
  - `struct VideoFrameFormat { PixelLayout layout; std::uint32_t width, height; hal::ColorInfo color; }`
  - `frame_byte_size()`、`plane_count()`、`plane_width()`、`plane_height()`、
    `plane_row_bytes()`、`plane_offset()`、`is_rgb_layout()`
  - 只接受 8bit；非 8bit 由各阶段显式失败（`StageError::execution_failed`）。

### 2.2 6.6 ColorConvertStage（新增）

- `color_convert_stage.hpp/.cpp`
  - `ColorConvertConfig { VideoFrameFormat input; VideoFrameFormat output; }`，
    `output.layout == rgba8` 且宽高与输入一致（缩放归 TransformStage）。
  - YUV→RGB：limited/full 范围、BT.601/BT.709/BT.2020-NCL 矩阵、最近邻色度上采样；
    `output.color.transfer == linear` 时对 RGB 做 sRGB EOTF，其它非 SDR 传递函数
    显式失败（HDR 公式不在本 change 范围）。
  - `rgba8` 输入按恒等矩阵直通（仅拷贝到输出池）。
  - 输出帧 `color` 取 `config_.output.color`。

### 2.3 6.7 TransformStage（新增）

- `transform_stage.hpp/.cpp`
  - `TransformConfig { VideoFrameFormat frame; double scale_x=1, scale_y=1;
    std::uint32_t crop_x=0, crop_y=0, crop_width=0, crop_height=0;
    int rotation_degrees=0; bool flip_horizontal=false, flip_vertical=false; }`
  - 处理顺序固定：裁剪 → 最近邻缩放 → 翻转 → 顺时针旋转（0/90/180/270）。
  - 只接受 `rgba8`；`crop_width/height == 0` 表示到边界；非法参数显式失败。

### 2.4 6.8 TransitionStage（新增）

- `transition_stage.hpp/.cpp`
  - `TransitionMode { cross_dissolve }`；
    `TransitionConfig { VideoFrameFormat frame; std::chrono::nanoseconds start, duration;
    TransitionMode mode; }`
  - 两个输入：0=A，1=B。`progress(ts)` = clamp((ts-start)/duration, 0, 1)；
    start 前输出 A，end 后输出 B，区间内逐像素 `A*(1-a)+B*a`（含 alpha）。
  - 任一路 `missing` 时返回 `missing`（转场需要两段素材）；失败原样上抛。

### 2.5 6.9 CompositorStage（新增）

- `compositor_stage.hpp/.cpp`
  - `CompositorConfig { hal::RendererConfig renderer; std::uint32_t placeholder_layer = 0; }`
  - 构造：`(name, executor, std::vector<TrackId> tracks, hal::IRenderer&, CompositorConfig,
    core::TrackFallbackConfig = {})`。
  - 首次渲染前 `renderer.configure()`，失败 `failed(execution_failed)`。
  - `on_render`：把 `OrderedLayers` 映射为 `RenderLayer`（transform 由
    `LayerTransform` 生成列主序 4x4，opacity=alpha，blend=source_over），一次
    `render()`；空图层返回 `missing` 且不调用渲染器。
  - `on_placeholder`：从 `renderer.context().texture_pool(config.renderer.output)`
    取纹理作为占位层，`track/clip` 取自失败轨道。

### 2.6 6.10 PreviewSinkStage（修改）

- `src/mediaflow/core/runtime/preview_sink_stage.hpp/.cpp`
  - 新增 `std::chrono::nanoseconds present_latency() const noexcept` 与
    `std::size_t presented() const noexcept`；成功呈现后按 `now_()` 差值更新。
- 测试追加到 `tests/unit/output_sink_test.cpp`（无需改 CMake）。

### 2.7 6.11 VideoEncodeStage + MuxerStage（新增）

- `video_encode_stage.hpp/.cpp`
  - `struct EncodedPacketFrame { hal::EncodedPacket packet; }`（池化载荷，供下游读取）。
  - `VideoEncodeStage(name, executor, hal::IVideoEncoder&, VideoEncodeConfig)`：
    `prepare()` 配置编码器并缓存 `stream_params()`；`on_execute` 提交上游帧
    （pts=`token.timeline_ts`）后 `retrieve_packet()`；`not_ready/invalid_argument`
    返回 `missing`（不丢帧、不重排），其它错误显式失败；成功则把包写入池化载荷返回。
  - 新增诊断：`submitted()`、`emitted()`。
- `muxer_stage.hpp/.cpp`
  - `MuxerStage(name, executor, hal::IMuxer&)`：拉取上游，读取 `EncodedPacketFrame`
    后 `submit_packet()`；乱序由封装器结构性拒绝并映射为 `failed`；
    `finish()` 调 `write_trailer()` 且幂等（装配层也可自行写 trailer）。

### 2.8 6.12 基础效果（新增）

- `video_effect_stage.hpp/.cpp`
  - `Lut3D { std::uint32_t size; std::vector<std::uint8_t> rgb; }`（r 变化最快）
  - `VideoEffectParams { double opacity = 1.0; std::shared_ptr<const Lut3D> lut; }`
  - 输入/输出 `rgba8`；LUT 最近邻查表，`alpha = round(a * opacity)`；无跨帧状态，
    `set_params()` 后同一输入必得同一输出。

### 2.9 mock 渲染器诊断（修改 HAL mock）

- 新增 `src/mediaflow/hal/mock/mock_renderer.hpp`：声明 `MockRenderer` 与
  `MockRenderCall { std::vector<RenderLayer> layers; pts; epoch; }`，提供
  `render_count()`、`calls()`、`last_call()`、`fail_next(core::ErrorCode)` 与
  `MockRenderer* mock_renderer(IRenderer&)`（dynamic_cast）。
- `mock_renderer.cpp` 改为实现该头；不改动 `IRenderer` 接口。

## 3. 构建与验收

1. `src/mediaflow/pipeline/CMakeLists.txt` 追加 8 个源文件：
   `video_frame.cpp`、`color_convert_stage.cpp`、`transform_stage.cpp`、
   `transition_stage.cpp`、`compositor_stage.cpp`、`video_encode_stage.cpp`、
   `muxer_stage.cpp`、`video_effect_stage.cpp`。
2. `tests/CMakeLists.txt` 追加 6 个测试文件：
   `color_convert_stage_test.cpp`、`transform_stage_test.cpp`、
   `transition_stage_test.cpp`、`compositor_stage_test.cpp`、
   `video_encode_mux_stage_test.cpp`、`video_effect_stage_test.cpp`
   （PreviewSink 用例追加到既有 `output_sink_test.cpp`）。
3. 每项完成后：`cmake --build build` → `build\tests\mediaflow_unit_tests.exe`
   （当前基线 320 项 0 失败）→ 勾选 tasks.md 对应项。
4. 全部完成后 `ctest --test-dir build` 复验；建议随后 `/opsx-archive`。

## 4. 验收点对照

| 任务 | 验证方式 |
| --- | --- |
| 6.6 | BT.709 limited/full 已知色卡（黑/白/纯红/纯蓝）→ RGBA 容差 ±4；linear 输出验证 EOTF；pq 输出显式失败 |
| 6.7 | 2x2 小图翻转/90°/180° 精确像素；2x 最近邻缩放；裁剪矩形；非法旋转失败 |
| 6.8 | t=start/+1/3/+2/3/end 的 alpha 与像素连续变化；区间外等于 A/B；单侧 missing → missing |
| 6.9 | 故意乱序完成的 3 轨道 → mock 记录的图层顺序等于 `(layer,track,clip)` 全序；占位/跳过策略；空图层不渲染；渲染错误 → failed |
| 6.10 | 注入时钟：成功呈现后 `present_latency()` 等于预期差值且可重复查询；skipped/cancelled 不更新 |
| 6.11 | MockVideoEncoder+MockMuxer：N 个 token → N 个包、每流 pts 严格递增、`last_pts + frame_duration` 时长正确、`finish()` 后 trailer 已写 |
| 6.12 | LUT 与透明度结果精确匹配；两次相同参数运行字节一致；改参再回退后字节一致 |

## 5. 需要确认

上述决策（D-A CPU 参考帧基线、D-B 转场参数走阶段参数通道、D-D 编码/封装实例
由装配层持有）确认后即按本规格执行 tasks.md 6.6–6.12。
