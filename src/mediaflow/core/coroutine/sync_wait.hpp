#pragma once

// sync_wait：把 Task 同步跑到完成，仅供单元测试与同步桥接使用。
//
// 限制：只有当任务不依赖外部事件（I/O、平台回调、定时器）时才能用。
// 真实运行时由 Executor + token pump 驱动，不得在热点路径使用本函数。

#include <cstdio>
#include <exception>
#include <type_traits>
#include <utility>

#include "mediaflow/core/coroutine/task.hpp"

namespace mediaflow::core {

template <class T>
T sync_wait(Task<T> task) {
  typename Task<T>::handle_type handle = task.release();
  if (!handle) {
    std::fprintf(stderr, "sync_wait: 传入了无效 Task\n");
    std::terminate();
  }

  handle.resume();
  if (!handle.done()) {
    std::fprintf(stderr, "sync_wait: 任务挂起且无外部事件可推进，请改用执行器驱动\n");
    handle.destroy();
    std::terminate();
  }

  if constexpr (std::is_void_v<T>) {
    handle.destroy();
  } else {
    T value = handle.promise().result();
    handle.destroy();
    return value;
  }
}

}  // namespace mediaflow::core
