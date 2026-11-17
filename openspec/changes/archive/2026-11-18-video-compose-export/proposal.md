## Why

解码产物（runtime-stream-core 的轨道链 + video-decode-pipeline 的供给）就位后，视频链还差后半段：颜色转换、几何变换、转场混合、多轨合成、呈现汇点与编码封装导出链。这是「所见即所得」与导出正确性的关键一环——合成必须按图层顺序、导出必须严格有序提交、节点零模式分支。

## What Changes

- 实现 `ColorConvertStage`（YUV→RGB、色彩空间与传递函数）、`TransformStage`（缩放/裁剪/旋转/翻转）、`TransitionStage`（前后片段 A/B 混合）。
- 实现 `CompositorStage`（图层顺序、混合模式、占位帧）。
- 实现 `PreviewSinkStage`（呈现调度与呈现延迟上报）。
- 实现 `VideoEncodeStage` 与 `MuxerStage`（对接编码与封装抽象）。
- 实现基础视频效果阶段（LUT、透明度、模糊中至少一项）。

## Capabilities

### New Capabilities

（无——合成/导出行为契约由 runtime-frame-graph 承载（有序合成、导出有序提交、播放导出路径统一、结果确定性）；本 change 是该契约的节点实现。）

### Modified Capabilities

（无）

## Impact

- 新增 Color/Transform/Transition/Compositor/PreviewSink/Encode/Mux/基础效果阶段实现。
- 依赖 platform-abstraction（渲染、编码、封装接口）、video-decode-pipeline（解码产物）、runtime-stream-core（导出窗口语义）。
- PreviewSinkStage 上报的呈现延迟供 playback-sync 的同步对齐查询；导出链完成「时间线 → 文件」闭环（用 mock 编码/封装）。
