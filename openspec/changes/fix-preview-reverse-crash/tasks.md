# 任务清单：修复 08 倒放草稿预览崩溃（C 栈溢出）

- [x] 1. 在 `src/mediaflow/pipeline/video_decode_stage.cpp` 的匿名命名空间新增
      `kMaxInlinePacketsBeforeYield = 32` 与「总是挂起」的 `RescheduleAwaiter`
      （`schedule_on` 在 `is_current()` 时不挂起，无法切断恢复链）。
- [x] 2. 在 `VideoDecodeStage::on_execute()` 的取包主循环中增加 `inline_packets` 计数，
      每 32 包 `co_await RescheduleAwaiter{executor()}` 一次，随后复查 token 取消。
- [x] 3. 在 `tests/unit/video_decode_stage_test.cpp` 新增回归用例
      `LongSingleTokenDecodePeriodicallyYieldsExecutor`：单 token 解码 1024 包，
      用 `CountingExecutor` 断言发生至少 32 次投递；`FakeSource::seek_to_start`
      模拟关键帧定位后仍需顺序补齐的真实容器行为。
- [x] 4. 构建 preview target：`cmake --build build --target mediaflow_windows_preview`（零告警）。
- [x] 5. 构建并运行单元测试：`mediaflow_unit_tests` 全量 458 项 0 失败。
- [x] 6. 用 `tests/data/drafts/08-preview-reverse-edit.json` 实机运行 16s 与 24s：
      进程存活、无崩溃、日志无解码错误，覆盖 5–10s 的 bbb 倒放 clip。
- [x] 7. 清理本次调试产物（gdb.log、reverse_live.log、fix_run*.log 等），`git diff --check` 通过。
