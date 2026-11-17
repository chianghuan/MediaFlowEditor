## 6. 视频阶段（一）：素材供给

- [x] 6.1 实现 `DemuxStage`（容器解复用），验证可输出指定时间范围的压缩包，且不连续事件会清空预读并触发段重建
  - 文件：`src/mediaflow/pipeline/demux_stage.{hpp,cpp}`
  - 接口：`IEncodedPacketSource`（`next/seek/flush`，包携带 `discontinuity` 标记）、`SourcePacket`、`DemuxRange`、`DemuxStage`
  - 行为：按 `[start, end)` 过滤并按解码顺序输出；有界预读；不连续时清空预读、`segment()` 递增；`seek()` 清空状态并递增段号
  - 验证：`tests/unit/demux_stage_test.cpp`（范围过滤、预读清空、段号重建）
- [x] 6.2 实现包预读与重排缓冲，验证 B 帧素材按呈现顺序产出
  - 文件：`src/mediaflow/pipeline/frame_reorder.{hpp,cpp}`
  - 接口：`FrameReorderBuffer`（`push/mark_end/take_for/clear`，按 pts 有序）；解码器按呈现顺序输出，本层不做重排深度猜测，安全点仅取决于「已解出的最大 pts 是否到达目标」
  - 验证：`tests/unit/demux_stage_test.cpp` 用构造的 dts/pts 乱序流断言输出呈呈现顺序
- [x] 6.3 实现 `VideoDecodeStage`（对接视频解码接口，实例跨帧复用），用 mock 解码器验证连续 300 帧无实例重建
  - 文件：`src/mediaflow/pipeline/video_decode_stage.{hpp,cpp}`
  - 接口：构造注入 `std::unique_ptr<hal::IVideoDecoder>` 与 `DemuxStage&`，阶段持久持有解码器；`configure` 只做一次
  - 行为：按 dts 顺序取包提交，解码产物经 `FrameReorderBuffer` 按 pts 释放；每个 token 产出至多一帧
  - 验证：`tests/unit/video_decode_stage_test.cpp`（300 帧、configure 一次、实例地址不变）
- [x] 6.4 实现解码失败与 flush 处理，验证 seek 后解码器状态干净
  - 文件：同上
  - 行为：提交/取帧失败映射 `StageStatus::failed`；epoch 变更与不连续事件均 `decoder.flush()` + 重排缓冲清空，并让 `DemuxStage` 重新定位/重建段；单轨失败不销毁解码器
  - 验证：同测试文件（失败映射、epoch 变更 flush、不连续 flush、flush 后首帧正确）
- [x] 6.5 实现 `UploadStage` 与纹理缓存（基于渲染抽象），用 mock 渲染器验证不触发整帧拷贝
  - 文件：`src/mediaflow/pipeline/upload_stage.{hpp,cpp}`
  - 接口：构造注入 `hal::IGpuContext&` 与纹理描述/色彩；输出 `GpuTexture` 载荷
  - 行为：优先 `import_texture` 零拷贝导入；导入失败返回错误码，不静默整帧拷贝；纹理池按 `(kind, size, format)` 由上下文缓存
  - 验证：`tests/unit/upload_stage_test.cpp`（`native_texture` 与解码载荷指针相同、未创建字节池）
- [x] 6.6 实现来源切换与有界预热：L0/L1 预热、全局会话预算、转场优先与预热撤销；用 mock 会话验证预算不足时保留跨轨叠加转场所需会话并撤销预热，且无 token 不解帧
  - 文件：`src/mediaflow/pipeline/session_budget.{hpp,cpp}`、`src/mediaflow/pipeline/source_prewarm.{hpp,cpp}`
  - 接口：`SessionClass`、`DecodeSessionBudget`（RAII `Lease`、`revoke_prewarmed`、watermarks）、`SourcePrewarmController`（L0/L1、lookahead 窗口、工厂创建会话）
  - 行为：转场/播放可撤销预热，缩略图只用剩余预算；L1 才占会话，预算不足先撤销更远的预热再降级 L0；预热路径不存在解帧调用
  - 验证：`tests/unit/source_prewarm_test.cpp`（转场优先并撤销预热、最近边界保留、降级 L0、无解码调用、watermarks）

## 7. IO 与解码并行（网络文件源）

- [x] 7.1 新增 `PacketPrefetcher`：容器读固定到独立 IO 执行器，向有界缓存预读；缓存未命中时挂起协程，而不是阻塞解码线程
  - 文件：`src/mediaflow/pipeline/packet_source.hpp`、`src/mediaflow/pipeline/packet_prefetch.{hpp,cpp}`
  - 接口：`SourcePacket`/`IEncodedPacketSource` 从 demux 拆出；`PacketPrefetcher(source, io_executor, consumer_executor, Config{kind, capacity})`、`Task<Expected<SourcePacket>> next()`、`Task<Status> seek/flush`、`cached()/in_flight()`
  - 行为：FIFO 保持解码顺序；缓存深度即内存上界与背压；seek/flush 递增代次作废在途读、期间不补预读；所有源调用只发生在 IO strand 上
  - 验证：`tests/unit/packet_prefetch_test.cpp`（预读深度、seek 清缓存、flush、EOF、跨线程读取）
- [x] 7.2 `DemuxStage` 改为异步取包并接入预读缓存
  - 文件：`src/mediaflow/pipeline/demux_stage.{hpp,cpp}`
  - 接口：构造注入 io/consumer 执行器；`next()`/`seek()` 返回 `core::Task`；`Config` 增加 `prefetch_capacity`
  - 行为：范围过滤、不连续清空预读、段号重建保持不变；预读不跨不连续点
  - 验证：更新 `tests/unit/demux_stage_test.cpp`
- [x] 7.3 `VideoDecodeStage` 用 `await_on(executor())` 等待 demux，保证 IO 与解码重叠且恢复后仍在解码 strand
  - 文件：`src/mediaflow/pipeline/video_decode_stage.cpp`
  - 验证：更新 `tests/unit/video_decode_stage_test.cpp`
- [x] 7.4 把「网络文件源下 IO 必须与解码并行」写入设计存档
  - 文件：`openspec/changes/video-decode-pipeline/design.md`

## 验证

- 配置并构建 `build/`，运行 `mediaflow_unit_tests`（可加过滤）与 `ctest`。
- 全部通过后勾选 6.1–7.4，并用 `openspec status --change video-decode-pipeline` 汇报。
