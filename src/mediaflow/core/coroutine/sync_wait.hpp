// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// sync_wait：把 Task 同步跑到完成，语义等同 std::thread::join。
//
// 与 std::thread::join 对称：阻塞当前线程，直到 Task 在任意 Executor 上完成。
// 无论 Task 是 inline 完成还是跨线程挂起再恢复，sync_wait 都能正确等待。
//
// 死锁风险（与 join 相同，由调用方负责避免）：
//   - sync_wait 所在线程正好是 Task 需要在其上运行的唯一执行器（如单线程池）
//   - Task 等待 sync_wait 线程持有的锁或资源
//
// 实现原理：
//   promise 里有 sync_waiter_ 字段。sync_wait 先把栈上的 SyncWaiterBase
//   指针设入 promise，再 resume Task。如果 Task 在第一次 resume 内完成
//   （inline），final_suspend 会 notify → done=true → cv.wait 立刻返回。
//   如果 Task 挂起到其他 Executor，sync_wait 阻塞在 cv.wait，Task 完成时
//   final_suspend 会 notify → cv 唤醒 → sync_wait 取结果返回。

#include <cstdio>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <type_traits>
#include <utility>

#include "mediaflow/core/coroutine/task.hpp"

namespace mediaflow::core {

template <class T>
T sync_wait(Task<T> task) {
  using handle_type = typename Task<T>::handle_type;

  handle_type handle = task.release();
  if (!handle) {
    std::fprintf(stderr, "sync_wait: 传入了无效 Task\n");
    std::terminate();
  }

  // 栈上同步原语；必须在 resume 之前设入，避免竞争窗口。
  detail::SyncWaiterBase waiter;
  handle.promise().set_sync_waiter(&waiter);

  handle.resume();

  // 必须无条件经由 waiter.mtx 同步等待 waiter.done：
  // 不可用 handle.done() 跳过加锁，否则跨线程完成时 handle.done() 在 final_suspend 之前
  // 即变为 true，会导致本线程提前销毁协程帧和栈上 waiter（而工作线程仍在执行 notify）。
  {
    std::unique_lock<std::mutex> lk(waiter.mtx);
    waiter.cv.wait(lk, [&waiter] { return waiter.done; });
  }

  // 此时 handle 必然 done——要么 inline 完成，要么 cv 被 final_suspend 唤醒。
  if constexpr (std::is_void_v<T>) {
    handle.destroy();
  } else {
    T value = handle.promise().result();
    handle.destroy();
    return value;
  }
}

}  // namespace mediaflow::core
