# 修复：08 倒放草稿预览约 6s 黑屏并崩溃

## 1. 现象

使用 `tests/data/drafts/08-preview-reverse-edit.json` 启动预览，时间线约 6s 时主轨黑屏，随后进程崩溃。
崩溃调用栈在 `avcodec_send_packet`、`FFmpegSoftVideoDecoder::retrieve`、`VideoDecodeStage::on_execute`、
`DemuxStage::next` 之间反复交替，并夹杂 `avpriv_split_xiph_headers` / `avpriv_dca_parse_core_frame_header`
等与当前解码路径无关的随机符号。

## 2. 根因（已由代码事实确认）

崩溃类型是 **C 栈溢出**（Windows 上表现为访问违例 + 符号随机化），不是堆损坏，也不是 packet 所有权问题。
证据链：

1. `core/coroutine/task.hpp` 的 `TaskFinalAwaiter::await_suspend`：等待者的 continuation executor 为空或
   已在该执行器上时，直接用 `return continuation;` **对称转移**，父协程在被 await 的子协程栈帧内继续执行。
2. 下列被 await 的对象在常见路径上**从不真正挂起**：
   - `PacketPrefetcher::next()` 命中缓存时 `co_return` 立即完成（`packet_prefetch.cpp:153-187`）；
   - `DemuxStage::next()/fill()` 在预读已就绪时同样即时完成（`demux_stage.cpp:35-96`）；
   - `FFmpegSoftVideoDecoder::retrieve()` 是同步实现，`co_return` 立即完成（`soft_video_decoder.cpp:502-505`）。
3. `VideoDecodeStage::on_execute()` 的取包主循环在一次 token 内最多迭代
   `max_packets_per_token = 4096` 次（`video_decode_stage.hpp:37`），每次迭代至少 `co_await demux_.next()`
   与 `co_await decoder_->retrieve()`。
4. 08 草稿在时间线 5000ms 切到 `v-bg` 的 **bbb 倒放** clip：倒放首次/rollback 会 seek 到
   `min(source_in, source_out)=1000ms`，然后升序解码覆盖到约 6000ms。这一个 token 就要提交数百个包，且全部
   命中预读缓存 → 每次 `co_await` 都不挂起、都对齐转移 → C 栈每迭代累积少量栈帧且不回收 → 栈溢出。

旁证：`video_decode_stage.cpp` 中已有的 `hold = true` 注释写明了「单 token 提交上千个包，同步恢复链会耗尽调用栈」，
说明该失效模式已被注意到，但只处理了重复目标，没有处理栈深度本身。

## 3. 修复方案（决策已定）

在 `VideoDecodeStage::on_execute()` 的取包主循环中引入**周期性真实让出执行器**，切断对称转移造成的栈累积：

- 新增常量（与 `kReorderProbeLimit` 同处，匿名命名空间或类内静态常量）：
  `constexpr std::size_t kMaxInlinePacketsBeforeYield = 32;`
- 在循环内新增局部计数 `inline_packets`，每完成一次「取包 + 提交解码 + 取出可产帧」后 `++inline_packets`；
  当 `inline_packets >= kMaxInlinePacketsBeforeYield` 时：
  ```cpp
  inline_packets = 0;
  co_await RescheduleAwaiter{executor()};   // 总是挂起：投递回本轨 strand，栈随之回收
  ```
  之后继续循环；token 取消检查仍在循环顶部（保持现有语义）。
- 让出用一个本地 awaiter 实现（`await_ready()` 恒为 false，`await_suspend` 投递到执行器）：
  `core::schedule_on` 在 `is_current()` 为真时 `await_ready()` 返回 true，根本不挂起，
  无法切断恢复链，故不能直接复用。
- 让出只发生一次执行器往返，不改变包顺序、帧选择、hold/rollback 语义与日志。

### 明确不做

- 不修改 `max_packets_per_token`（倒放合法地需要单 token 解码数秒内容）。
- 不修改 `PacketPrefetcher` / `DemuxStage` / `MultiStreamReader` 的并发与所有权模型。
- 不引入新线程、新队列或新的锁。
- 不改 `Task` 的对称转移语义（会影响全局性能）。

### 风险与影响面

- 热路径（正常播放每个 token 只解 1–3 个包）永远不到阈值，零额外开销。
- 长解码 token（倒放首帧、seek 后补帧）每 32 包多一次 strand 往返，代价远小于一次解码，可接受。
- `core::schedule_on` 已在 `packet_prefetch.cpp` 中按同样方式使用，无需新增基础设施。

## 4. 验证

1. 构建：`cmake --build build/preview --target mediaflow_windows_preview`（沿用现有配置，`MEDIAFLOW_WARNINGS_AS_ERRORS=ON` 必须零告警）。
2. 复现脚本：`build\preview\apps\windows_preview\mediaflow_windows_preview.exe tests\data\drafts\08-preview-reverse-edit.json`，
   播放越过 6s，确认主轨出现 bbb 倒放画面、窗口左上角时间码持续递增到 10s 以上，进程不退出。
3. 调试器复核：`gdb -batch -ex run -ex "thread apply all bt 12" --args ... 08-preview-reverse-edit.json`，
   确认无 `SIGSEGV`/`EXCEPTION_ACCESS_VIOLATION`。
4. 回归测试：
   - 在 `tests/unit/video_decode_stage_test.cpp` 增加用例：用一个即时返回包、每包产一帧的测试源，
     配置 `max_packets_per_token` 远大于阈值（如 4096），驱动单 token 走完整个片段，断言任务完成且帧序号正确
     ——该用例在未修复时会在默认 1MB 线程栈上溢出（若测试线程栈较大，则至少断言 `schedule_on` 让出被触发）。
   - 运行全量单元测试，确认非媒体用例 0 失败、媒体用例与修复前基线一致。

## 5. 验收标准

- 08 草稿预览从 0s 连续播放至 12s 无黑屏、无崩溃、无 FFmpeg 解码错误日志。
- 新增回归用例通过；原有 `video_decode_stage` 用例全部通过。
- `git diff` 仅涉及 `video_decode_stage.cpp`（必要时的 `.hpp`）与对应测试文件。
