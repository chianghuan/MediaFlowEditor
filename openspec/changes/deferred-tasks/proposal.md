## Why

部分实施任务依赖尚未定型的子系统（demux / decoder 接口、帧池、可等待的准入路径），无法在所属 change 内闭环。需要一个显式的挂起池记录这些任务及其阻塞依赖，避免在已完成的 change 里留下无法执行的任务项，也避免把「推迟」误读成「已完成」。

## What Changes

- 建立 deferred 任务池：每项任务写明来源 change、阻塞依赖与恢复条件。
- 从 `runtime-stream-core` 迁入 5.10 未落地部分：admit 等待采集、槽位 / 解码会话 / demux 队列 / 帧池水位。
- 后续其他 change 中同类挂起项统一记录于此，不再各自遗留未完成任务。

## Capabilities

（无。本 change 不改变任何行为契约，仅登记推迟的实现任务；`.openspec.yaml` 设置 `skip_specs: true`。）

## Impact

- 无代码改动，仅影响任务跟踪。
- 来源：`runtime-stream-core`；后续可能追加 `ffmpeg-container`、`video-decode-pipeline`、`playback-sync` 的挂起项。
