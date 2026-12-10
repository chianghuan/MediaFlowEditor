## Purpose

定义可持久化、跨端传输的 NLE 草稿 JSON 契约，以及把草稿直接翻译为运行时时间线、资源映射与渲染参数快照的行为约定，使移动端编辑器与桌面预览/导出共享同一套剪辑语义。

## Requirements

### Requirement: 草稿文档结构

草稿 MUST 是一个 JSON 对象，包含 `version`、`canvas`、`assets`、`tracks` 四个顶层字段。`canvas` MUST 提供 `width` 与 `height`（正整数像素）。草稿 MUST NOT 包含帧率或采样率；这两项由播放/导出配置决定。所有时间字段 MUST 为整数毫秒。加载器 MUST 忽略未知字段，MUST NOT 因字段顺序改变行为。

#### Scenario: 最小草稿加载

- **WHEN** 加载包含 `version`、`canvas`、`assets`、`tracks` 的合法草稿
- **THEN** 得到翻译产物，画布尺寸与毫秒时间保持原值

#### Scenario: 缺少输出参数不影响加载

- **WHEN** 草稿未提供帧率或采样率
- **THEN** 加载成功，输出参数由播放/导出配置另行决定

#### Scenario: 字段顺序无关

- **WHEN** 同一份草稿以不同字段顺序书写
- **THEN** 两次加载得到语义等价的翻译产物

### Requirement: 轨道标识与顺序

每条轨道 MUST 声明稳定的 `id`、`kind`（`video` 或 `audio`）。`id` MUST 由生产端生成且跨读取保持不变，加载器 MUST NOT 用数组下标推导或覆盖 `id`。`tracks` 数组顺序 MUST 作为界面回显顺序原样保留，加载器 MUST NOT 排序或重排。草稿被再次序列化时 MUST 按原数组顺序与等价字段值写出，使读取、写回、再读取得到等价结果。每个片段 MUST 声明 `type`：视频轨允许 `video` 与 `image`（静态图片），音频轨允许 `audio`。静态图片片段无需提供 `source` 区间且默认静音不生成音频轨。片段 MUST 通过 `asset` 引用 `assets` 中的素材 id。渲染层级 MUST 由片段 `layer` 决定，MUST NOT 由轨道数组顺序或 `id` 推导。

#### Scenario: 轨道顺序原样保留

- **WHEN** 草稿中轨道依次为 `t2`、`t1`、`t3`，且 `id` 与字母序无关
- **THEN** 翻译产物的轨道顺序仍为 `t2`、`t1`、`t3`，界面按时序回显

#### Scenario: 顺序与层级解耦

- **WHEN** 轨道 `t2` 排在 `t1` 之前，但 `t1` 上片段的 `layer` 大于 `t2` 上片段的 `layer`
- **THEN** 合成时 `t1` 的画面覆盖 `t2`

#### Scenario: 写回保持顺序

- **WHEN** 一份轨道顺序为 `t2`、`t1`、`t3` 的草稿被读取后写回
- **THEN** 写回文件中的轨道顺序仍为 `t2`、`t1`、`t3`，再次读取得到等价产物

#### Scenario: 轨道与片段类型不匹配

- **WHEN** 音频轨道中出现 `type` 为 `video` 的片段
- **THEN** 该片段被跳过并记录警告，草稿其余部分正常加载

### Requirement: 素材路径

`assets[].path` MUST 为 POSIX 风格的相对路径（使用 `/` 分隔），相对于草稿所在资源根目录解析。路径 MUST NOT 使用盘符、绝对路径或 Windows 反斜杠形式。基址拼接 MUST 由独立于模型层的路径解析步骤完成，解析结果再交给宿主提供的资源打开步骤；模型与解析层 MUST NOT 直接访问平台文件系统。

#### Scenario: 相对路径解析

- **WHEN** 资源根为 `/project`，素材路径为 `media/a.mp4`
- **THEN** 路径解析步骤产出 `/project/media/a.mp4`

#### Scenario: 跨平台基址注入

- **WHEN** 同一草稿在 Android 上以应用私有目录为资源根加载
- **THEN** 相对路径按该基址拼接，草稿内容不需要任何改动

#### Scenario: 非相对路径

- **WHEN** 素材路径为 `C:\media\a.mp4` 或以 `/` 开头的绝对路径
- **THEN** 该路径不被接受，相关片段不参与构建并记录警告

### Requirement: 片段时间与倒放

`timeline.start`、`timeline.end`、`source.in`、`source.out` MUST 为整数毫秒，时间区间 MUST 为下闭开 `[start, end)`。`source.in` MUST 小于 `source.out`，用于确定取用起点并判定方向；实际取用的素材长度由时间线窗口与 `speed` 推导。`reverse` MUST 是显式的布尔值，缺省为 `false`。`reverse` 为 `true` 时，片段在时间线上从 `source.out` 向 `source.in` 反向播放。`speed` MUST 原样保留；片段时长 MUST 等于 `timeline.end - timeline.start`，源区间另一端 MUST 由窗口与速度推导，因此实际播放的素材长度 MAY 多于或少于草稿声明的 `source` 区间。

#### Scenario: 正向播放

- **WHEN** 片段 `source.in=0`、`source.out=3000`、`reverse=false`
- **THEN** 时间线起点对应素材 0ms，终点对应素材 3000ms，播放方向为正向

#### Scenario: 反向播放

- **WHEN** 片段 `source.in=0`、`source.out=3000`、`reverse=true`
- **THEN** 时间线起点对应素材 3000ms，终点对应素材 0ms，播放方向为反向

#### Scenario: 相邻片段边界

- **WHEN** 片段 A 的 `timeline.end` 等于片段 B 的 `timeline.start`
- **THEN** 时间线时刻恰为边界时只有 B 处于活动状态

### Requirement: 变换附件

片段 MAY 携带 `transform` 附件，`scale` MUST 相对素材原生像素（`1.0` 等于原始尺寸），`translate` MUST 归一化到画布（`0..1`，原点左上）。翻译时 `translate` MUST 按 `canvas` 换算为像素，`scale` MUST 原样保留。未知附件类型 MUST 被忽略，且 MUST NOT 导致加载失败。音频片段上的 `transform` MUST 被忽略。

#### Scenario: 归一化位置换算

- **WHEN** 画布为 1280x720，`transform.translate = {x: 0.5, y: 0}`
- **THEN** 渲染参数中图层左上角位于画布坐标 (640, 0)

#### Scenario: 原生像素缩放

- **WHEN** `transform.scale = {x: 0.5, y: 0.5}`，素材原始尺寸为 640x480
- **THEN** 图层呈现尺寸为 320x240

#### Scenario: 未知附件

- **WHEN** 片段带有 `type` 为 `blur` 的附件
- **THEN** 该附件被忽略，片段与其余附件正常加载

### Requirement: 宽容加载

加载器 MUST NOT 因单个片段或附件的语义异常拒绝整份草稿。无法表达的片段 MUST 被跳过；可修复的值 MUST 被归一化；出现异常时 MUST 记录警告并随产物返回。素材不可用的片段 MUST NOT 被丢弃：MUST 以离线标记保留其时间窗口，且不产生素材请求，避免整份草稿时长归零。仅当 JSON 语法错误、缺少 `canvas` 或缺少 `tracks` 时，加载 MUST 失败且不产生构建结果。

#### Scenario: 跳过零长度片段

- **WHEN** 片段 `source.in` 等于 `source.out`，或 `timeline.end` 小于等于 `timeline.start`
- **THEN** 该片段被跳过，其余部分正常加载，并产生警告

#### Scenario: 修正非法速度

- **WHEN** 片段 `speed` 小于等于 0 或缺失
- **THEN** 该片段按 `speed=1.0` 加载

#### Scenario: 修正反向区间

- **WHEN** 片段 `source.in` 大于 `source.out`
- **THEN** 加载器交换两者，保留 `reverse` 原值，并产生警告

#### Scenario: 缺失素材

- **WHEN** 片段引用的素材 id 不存在，或资源打开步骤失败
- **THEN** 该片段以离线标记保留在时间线上，占用原时间窗口但不产生素材请求；加载成功并产生警告

#### Scenario: 结构损坏

- **WHEN** 输入不是合法 JSON，或缺少 `tracks`
- **THEN** 加载返回错误，不产生部分产物

### Requirement: 翻译为运行时产物

加载 MUST 直接产出运行时产物，MUST NOT 引入与草稿重复的内存文档模型。毫秒 MUST 精确转换为纳秒（乘以 1,000,000）；`reverse` MUST 映射为反向播放并交换源区间起止；片段的活动窗口 MUST 等于 `[timeline.start, timeline.end)`。产物 MUST 包含素材与轨道映射及轨道显示顺序。翻译 MUST NOT 修改输入草稿。视频片段（`type: "video"`）、静态图片片段（`type: "image"`）与音频片段（`type: "audio"`）均进入统一 `Timeline`；音频轨与视频伴随音频（`volume > 0`）由 `AudioFlow` 消费，静态图片片段标记 `is_image = true` 并由 `ImageSourceStage` 单次解码缓存纹理。

#### Scenario: 倒放片段翻译

- **WHEN** 片段 `source.in=0`、`source.out=3000`、`reverse=true`
- **THEN** 运行时片段的源区间起点为 3000ms、终点为 0ms，并标记为反向

#### Scenario: 毫秒转换

- **WHEN** 片段 `timeline.start=1234` 毫秒
- **THEN** 运行时时间线起点为 1,234,000,000 纳秒

#### Scenario: 静态图片片段翻译

- **WHEN** 视频轨包含 `type: "image"` 且仅指定 `timeline: {start: 500, end: 5500}`（无 `source`）
- **THEN** 加载成功无告警，`is_image=true`、`volume=0`、活动窗口为 `[500ms, 5500ms)`

### Requirement: 渲染参数版本

渲染类参数 MUST 以不可变版本表示，MUST NOT 存放在时间线片段上，MUST NOT 由多个阶段各自读取。合成阶段 MUST 是唯一读取与应用参数的节点：它在每拍开始时读取一次版本，与同一版本的片段计划一起生成本拍副本，并在汇合后把轨道帧物化为图层样本。轨道链 MUST NOT 包含逐轨参数包装阶段；解码、色彩转换、上传等阶段 MUST NOT 读取渲染参数。未被版本覆盖的片段 MUST 使用单位变换。

#### Scenario: 单点读取

- **WHEN** 同一 token 经过解码阶段与合成阶段
- **THEN** 解码只使用本拍副本中的片段计划，合成只使用同一副本中的那一版参数，不存在两步各读一次的情况

#### Scenario: 帧物化为图层

- **WHEN** 轨道链止于上传阶段，输出只有帧、没有图层样本
- **THEN** 合成阶段为该轨道生成一个图层样本，`track`、`clip`、`layer` 取自本拍片段计划

#### Scenario: 缺省参数

- **WHEN** 片段没有 `transform` 附件
- **THEN** 合成阶段对其使用单位变换

### Requirement: 参数与结构两类更新

参数类更新 MUST 通过原子替换版本生效，MUST NOT 取消在途 token，MUST NOT 重建图；尚未进入合成阶段的 token MUST 使用新版本，已经过的 MUST 按各自读取的版本完成。结构类更新（轨道或片段增删、片段边界变化）MUST 递增代次并丢弃在途 token，MUST 复用既有轨道链，仅对新增或移除的轨道建链/拆链。仅改变渲染参数 MUST NOT 触发建链、拆链或解码资源重建。

#### Scenario: 拖动变换不打断播放

- **WHEN** 播放中修改某片段的 `transform` 并连续替换版本
- **THEN** 在途 token 不被取消，已过合成阶段的帧按旧版本完成，尚未到的使用新版本，不发生换代次或建链

#### Scenario: 新增轨道只建一条链

- **WHEN** 在已有两条视频轨的基础上新增一条视频轨
- **THEN** 仅为新轨道创建链，既有两条轨道的链与阶段实例被复用

#### Scenario: 重排轨道不触发重建

- **WHEN** 仅调整 `tracks` 数组顺序而 `id` 与片段不变
- **THEN** 轨道显示顺序更新，既有轨道链全部复用

### Requirement: 平台无关

草稿层 MUST 属于平台无关层，MUST NOT 包含平台 SDK 头文件，MUST NOT 依赖平台相关的路径或时间实现。平台差异 MUST 只通过宿主注入的资源打开步骤体现。

#### Scenario: 核心库构建

- **WHEN** 草稿层被编译进不含平台 SDK 的核心库
- **THEN** 加载与翻译功能仍可用，路径按 POSIX 规则处理
