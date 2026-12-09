# MediaFlow Coroutine 与 Executor 使用指南

本文基于当前 `src/mediaflow/core/coroutine`、`src/mediaflow/core/executor` 和 `runtime/Stage` 的实现，说明公开接口、调度语义、典型用法及注意事项。

项目使用 C++20，相关类型均位于 `mediaflow::core` 命名空间。下文示例默认有以下声明，并省略不相关的 include：

```cpp
using namespace mediaflow::core;
```

## 0. 零基础入门：从第一个 Task 开始

这一章不要求任何协程基础。建议按顺序实际运行每个例子，先不要接触原始 `coroutine_handle`、帧所有权或平台适配。

### 0.1 先把几个名字翻译成人话

| 名字 | 入门阶段可以这样理解 |
| --- | --- |
| `Task<int>` | 一张“执行后会产生一个 `int`”的待执行工单 |
| `Task<void>` | 一张“执行后只表示完成，不产生值”的工单 |
| `co_return` | 协程里的 `return` |
| `co_await task` | 先等这张工单完成，再拿结果继续往下走 |
| `Executor` | 决定工单交给哪个线程或队列执行的人 |
| `schedule_on(pool)` | “我接下来的代码请去 pool 上执行” |
| `await_on(owner, child)` | “我等 child 完成，之后让我回 owner 继续” |
| `sync_wait` | 在当前调用线程直接运行一个**不会真正异步等待**的小任务，并取回结果；从 `main` 调用时就是主线程 |
| `dispatch_on` | 把一张 `Task<void>` 工单交给 Executor，完成后自动回收 |

普通函数和协程函数放在一起看：

```cpp
int ordinary_answer() {
  return 42;
}

Task<int> coroutine_answer() {
  co_return 42;
}
```

二者最明显的区别是返回类型和 `co_return`。还有一个暂时看不见、但非常重要的区别：**调用普通函数会立即执行；调用返回 `Task` 的协程函数只会创建任务，函数体暂不执行。**

### 0.2 第一个程序：不碰线程池，只在主线程运行

这是最小完整程序。它只使用 `Task` 和 `sync_wait`，不需要 Executor。

```cpp
#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/coroutine/task.hpp"

#include <iostream>
#include <utility>

using namespace mediaflow::core;

Task<int> answer() {
  std::cout << "3. answer 函数体现在才运行\n";
  co_return 42;
}

int main() {
  std::cout << "1. 准备创建 Task\n";

  auto task = answer();
  std::cout << "2. Task 已创建，但函数体尚未运行\n";

  const int result = sync_wait(std::move(task));
  std::cout << "4. 得到结果 " << result << '\n';
}
```

输出为：

```text
1. 准备创建 Task
2. Task 已创建，但函数体尚未运行
3. answer 函数体现在才运行
4. 得到结果 42
```

逐行理解：

1. `auto task = answer();` 只创建任务，所以不会立刻打印第 3 行。这叫**惰性启动**。
2. `Task<int>` 不是 `int`，不能把 `task` 直接当数字使用。
3. `sync_wait(std::move(task))` 在当前线程启动任务。这里从 `main` 调用，所以任务在主线程运行。
4. `answer()` 里的 `co_return 42` 产生结果，`sync_wait` 把这个 `int` 返回给 `main`。
5. `std::move` 表示把任务所有权交给 `sync_wait`；移动后不要再使用原来的 `task`。

这里的 `co_return` 并没有让当前代码“异步”起来。整个任务没有等待线程、定时器或外部回调，因此可以在主线程一次运行到底。

### 0.3 第二个程序：一个 Task 等待另一个 Task

实际代码通常不是把所有逻辑写进一个协程，而是让大任务组合小任务。

```cpp
#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/coroutine/task.hpp"

#include <iostream>
#include <utility>

using namespace mediaflow::core;

Task<int> add(int lhs, int rhs) {
  co_return lhs + rhs;
}

Task<int> program() {
  // 等 add(2, 3) 返回 5，再继续执行下一行。
  const int first = co_await add(2, 3);

  // 等 add(5, 4) 返回 9。
  const int second = co_await add(first, 4);

  co_return second * 2;
}

int main() {
  const int result = sync_wait(program());
  std::cout << result << '\n';
}
```

输出为 `18`。

这里的调用关系是：

```text
main
  └─ sync_wait(program)
       └─ program
            ├─ co_await add(2, 3) → 5
            ├─ co_await add(5, 4) → 9
            └─ co_return 18
```

需要特别建立两个直觉：

- `co_await` 的顺序语义是“等它完成再继续”，**不等于切换线程**。这个例子的所有代码仍在主线程完成。
- `co_await` 只能写在协程函数里，不能直接写在普通 `main()` 里。`main()` 使用 `sync_wait` 或其他顶层驱动入口。

如果等待的是一个已经具名的 Task，需要移动它：

```cpp
Task<int> program_with_named_task() {
  auto task = add(2, 3);
  const int value = co_await std::move(task);
  co_return value;
}
```

下面这种写法不能编译，因为 `Task` 禁止拷贝，等待操作会消费它：

```cpp
// auto task = add(2, 3);
// const int value = co_await task;  // 错误：需要 std::move(task)
```

### 0.4 第三个程序：把 `Task<void>` 交给线程池

现在第一次引入 Executor。`ThreadPoolExecutor pool(1)` 表示创建一个只有一条工作线程的线程池。

`sync_wait` 现在支持"等任意 Executor 上的任务完成"（语义同 `std::thread::join`），但这个入门程序特意用 C++20 的 `std::latch` 来展示 detached dispatch 和线程池的基本交互。两者都是合法的同步等待手段，区别是：
- `sync_wait` 阻塞调用线程直到 Task 完成，写起来最简洁，但**如果在单线程池的唯一工作线程上调用 sync_wait 等待本线程应该运行的任务，会死锁**（与 `std::thread::join` 对称）。
- `std::latch` / `std::future` 是显式的跨线程同步原语，更灵活。

```cpp
#include "mediaflow/core/coroutine/detached.hpp"
#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/executor/thread_pool_executor.hpp"

#include <cassert>
#include <iostream>
#include <latch>

using namespace mediaflow::core;

Task<void> worker(ThreadPoolExecutor& pool, std::latch& done) {
  assert(pool.is_current());
  std::cout << "worker 在 pool 上运行\n";

  done.count_down();
  co_return;
}

int main() {
  std::latch done(1);
  ThreadPoolExecutor pool(1, "demoPool");

  // 把任务交给 pool；dispatch_on 立即返回，不等待 worker 完成。
  dispatch_on(pool, worker(pool, done));

  // 主线程在这里等待，不会提前退出并销毁 pool/done。
  done.wait();
  std::cout << "main 收到完成通知\n";
}
```

输出为：

```text
worker 在 pool 上运行
main 收到完成通知
```

这一例只需要掌握四件事：

1. `Task<void>` 没有结果值，所以函数末尾写 `co_return;`。
2. `dispatch_on(pool, ...)` 是顶层提交入口，任务由 pool 启动，完成后自动销毁。
3. `dispatch_on` 不等待完成，所以示例用 `latch` 防止 `main` 提前退出。
4. `latch` 只是为了让示例程序安全退出；正式运行时通常由父 Task、TokenPump 或应用生命周期统一管理，不需要每次手工创建 latch。

### 0.5 第四个程序：任务先在主线程开始，再切到线程池

上一个例子由 pool 直接启动。为了看清 `schedule_on` 的作用，这次用 `spawn` 让任务先从主线程开始。

```cpp
#include "mediaflow/core/coroutine/detached.hpp"
#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/executor/thread_pool_executor.hpp"

#include <cassert>
#include <iostream>
#include <latch>

using namespace mediaflow::core;

Task<void> worker(ThreadPoolExecutor& pool, std::latch& done) {
  // spawn 从主线程启动，因此此时还不在 pool 上。
  assert(!pool.is_current());
  std::cout << "A. 先在主线程执行\n";

  co_await schedule_on(pool);

  // schedule_on 返回后，后续代码已经在 pool 上。
  assert(pool.is_current());
  std::cout << "B. 切到 pool 后执行\n";

  done.count_down();
  co_return;
}

int main() {
  std::latch done(1);
  ThreadPoolExecutor pool(1, "demoPool");

  // 立即在主线程运行到第一个真实挂起点：schedule_on(pool)。
  spawn(worker(pool, done));

  done.wait();
}
```

输出为：

```text
A. 先在主线程执行
B. 切到 pool 后执行
```

关键时间线：

```text
主线程调用 spawn
  → 执行 A
  → 遇到 co_await schedule_on(pool)
  → 当前协程挂起，spawn 调用已经返回
pool 工作线程恢复这个协程
  → 执行 B
  → 任务完成并自动销毁
```

所以 `schedule_on` 的准确含义是：**切换当前协程挂起点之后的代码，不会反过来改变之前代码的运行线程。**

这里故意使用 `spawn` 而不是 `dispatch_on(pool, ...)`。如果直接交给 pool，A 也会在 pool 上执行，就观察不到这次切换了。

### 0.6 第五个程序：子任务去计算池，父任务等待后回 owner

这是理解 `schedule_on` 和 `await_on` 分工的最小完整例子。它使用两个独立线程池，确保能真实观察到执行器切换：

- `owner`：父任务所属的逻辑串行执行器。
- `compute_pool`：子任务执行计算的地方。

```cpp
#include "mediaflow/core/coroutine/detached.hpp"
#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/executor/serial_executor.hpp"
#include "mediaflow/core/executor/thread_pool_executor.hpp"

#include <cassert>
#include <iostream>
#include <latch>

using namespace mediaflow::core;

Task<int> produce(ThreadPoolExecutor& compute_pool) {
  // 子任务自己决定去哪个 Executor。
  co_await schedule_on(compute_pool);
  assert(compute_pool.is_current());

  std::cout << "2. 子任务在 compute_pool 计算\n";
  co_return 42;
}

Task<void> consume(
    SerialExecutor& owner,
    ThreadPoolExecutor& compute_pool,
    std::latch& done) {
  co_await schedule_on(owner);
  assert(owner.is_current());
  std::cout << "1. 父任务在 owner 上开始\n";

  // produce 自己去 compute_pool；await_on 负责让父任务回 owner。
  const int value = co_await await_on(owner, produce(compute_pool));

  assert(owner.is_current());
  assert(value == 42);
  std::cout << "3. 子任务完成，父任务回到 owner\n";

  done.count_down();
  co_return;
}

int main() {
  std::latch done(1);
  ThreadPoolExecutor owner_pool(1, "ownerPool");
  SerialExecutor owner(owner_pool);
  ThreadPoolExecutor compute_pool(1, "computePool");

  spawn(consume(owner, compute_pool, done));
  done.wait();
}
```

输出为：

```text
1. 父任务在 owner 上开始
2. 子任务在 compute_pool 计算
3. 子任务完成，父任务回到 owner
```

把这一行拆开看：

```cpp
const int value = co_await await_on(owner, produce(compute_pool));
```

- `produce(compute_pool)` 创建子任务，但此时尚未执行。
- `produce()` 内部的 `schedule_on(compute_pool)` 让**子任务**去计算池。
- `await_on(owner, ...)` 让**父任务**在子任务完成后回 owner。
- `co_await` 等待整个过程，并把子任务的 `42` 赋给 `value`。

如果删掉 `produce()` 内的 `schedule_on(compute_pool)`，子任务就会从父任务当前的 owner 上下文开始执行；`await_on` 不会替它选择计算池。

### 0.7 新手最容易写错的五件事

**错误一：在 Task 自己运行的线程池上调用 `sync_wait` 等它。**

`sync_wait` 语义等同 `std::thread::join`——能等任何 Executor 上的任务完成，但如果你在该 Executor 的**唯一工作线程**上调用它，就会死锁：

```cpp
Task<int> async_work(ThreadPoolExecutor& pool) {
  co_await schedule_on(pool);
  co_return 42;
}

// 在主线程调用：合法。sync_wait 阻塞主线程，pool 线程跑完任务后 cv 唤醒主线程。
const int result = sync_wait(async_work(pool));  // OK

// 在 pool 的唯一工作线程内部调用：死锁。
// pool 线程阻塞在 sync_wait，没人执行被 sync_wait 阻塞的任务。
// 和 std::thread::join 完全对称。
// Task<int> foo() {
//   co_await schedule_on(pool);
//   sync_wait(async_work(pool));  // 💀 死锁
// }
```

`sync_wait` 只会在下述情况直接 `std::terminate`：
- 传入了空 Task（`sync_wait(Task<int>{})`）
- Task promise 的协程体里 unhandled exception 没捕获（所有 Task 都这样，不是 sync_wait 特有）

**错误二：在普通 `main()` 里直接 `co_await`。**

```cpp
// int main() {
//   const int value = co_await add(1, 2);  // 错误：main 不是协程
// }
```

普通函数只能通过 `sync_wait`、`spawn`、`dispatch_on` 等顶层入口启动任务。

**错误三：以为创建 Task 就已经运行。**

```cpp
auto task = answer();  // 只创建，不运行
```

需要有 `co_await`、`sync_wait`、`spawn` 或 `dispatch_on` 这样的驱动动作。

**错误四：以为 `await_on(pool, child)` 会把 child 送到 pool。**

它只决定父任务等待后的恢复位置。child 仍要自己 `schedule_on`，或者由 `Stage::execute()` 等入口负责切换。

**错误五：主线程提前退出，任务还在使用局部变量。**

```cpp
// 不推荐：main 可能在 worker 使用 done/pool 之前就已经返回。
// dispatch_on(pool, worker(pool, done));
// return 0;
```

本教程用 `latch` 等待，并让 `latch` 比 pool 活得更久。正式代码也必须明确任务、Executor、引用参数和同步对象的生命周期。

### 0.8 学完入门例子后，按这个顺序继续

| 下一步需求 | 阅读章节 |
| --- | --- |
| 想理解 Task 的完整所有权规则 | 第 2 章 |
| 想分清 `schedule_on` 和 `await_on` | 第 2.3、3 章 |
| 想启动没有返回值的后台任务 | 第 4 章 |
| 想同时等待多个任务 | 第 6 章 |
| 想给 Stage 状态选择执行器 | 第 7.3、7.4 节 |
| 想让异步任务回主线程/UI 线程 | 第 7.6 节完整示例 |
| 想等待平台异步回调 | 第 8 章 |
| 想处理 seek 或取消 | 第 9 章 |
| 想理解性能帧池 | 最后再读第 10 章 |

下面的章节转为接口手册，会对入门例子中的规则给出更完整的定义和边界条件。

## 1. 核心模型

这套基础设施可以概括为五句话：

1. `Task<T>` 是有返回值、惰性启动、只能移动且只能消费一次的协程任务。
2. `Executor` 决定协程句柄在哪里 `resume()`，但不拥有协程帧，也不负责 `destroy()`。
3. `schedule_on(executor)` 切换的是**当前协程**后续代码的执行位置。
4. `await_on(executor, task)` 和 `when_all_on(executor, tasks)` 指定的是**父协程等待完成后的恢复位置**，不会替子任务选择执行器。
5. `SerialExecutor` 是逻辑 strand：同一 strand 不并发执行，但协程挂起后允许其他任务进入，因此不能把一段跨 `co_await` 的操作当成原子事务。

典型调用链如下：

```text
创建 Task（尚未执行）
    ↓ co_await / spawn / dispatch_on
开始执行
    ↓ co_await schedule_on(pool)
在线程池上执行 CPU 工作
    ↓ co_await await_on(stage_strand, child)
子任务完成后，父协程回到 stage_strand
    ↓
继续访问阶段拥有的可变状态
```

## 2. `Task<T>`：结构化异步任务

源码：[task.hpp](../src/mediaflow/core/coroutine/task.hpp)

### 2.1 接口与语义

| 接口 | 含义 |
| --- | --- |
| `Task<T>` / `Task<void>` | 协程返回类型，分别产生值或只表达完成 |
| `Task(Task&&)` / 移动赋值 | 转移协程帧所有权；禁止拷贝 |
| `operator co_await() &&` | 等待任务并把帧所有权转给 awaiter，因此右值才能直接等待 |
| `valid()` | 是否仍持有有效协程帧 |
| `release()` | 交出原始句柄，调用方接管全部生命周期；普通业务代码不应使用 |
| `await_on(executor, std::move(task))` | 等待子任务，并要求完成后在指定执行器上恢复父协程 |

基本性质：

- **惰性启动**：调用协程函数只创建帧，函数体不会立即运行。
- **单次消费**：等待或 `sync_wait` 后，原 `Task` 不再拥有帧。
- **RAII 回收**：从未启动的 `Task` 被析构时直接销毁帧，函数体不会执行。
- **对称转移**：子任务完成后默认直接恢复等待者，避免协程调用链不断加深栈。
- **异常不传播**：协程体内未捕获异常会进入 `unhandled_exception()` 并直接 `std::terminate()`。

### 2.2 基本示例

```cpp
Task<int> add(int lhs, int rhs) {
  co_return lhs + rhs;
}

Task<int> calculate() {
  const int first = co_await add(2, 3);
  const int second = co_await add(first, 4);
  co_return second * 2;
}

// 仅用于这种不依赖外部事件的同步任务；详见 sync_wait 一节。
const int result = sync_wait(calculate());  // 18
```

等待一个具名任务时需要移动它：

```cpp
auto task = add(2, 3);
const int value = co_await std::move(task);

// 错误：Task 的 co_await 只接受右值。
// const int value = co_await task;
```

### 2.3 `await_on`：等待子任务，再回到所属执行器

```cpp
Task<int> compute_on_pool(ThreadPoolExecutor& pool) {
  co_await schedule_on(pool);
  co_return 42;
}

Task<int> consume_on_strand(SerialExecutor& strand, ThreadPoolExecutor& pool) {
  co_await schedule_on(strand);

  const int value = co_await await_on(strand, compute_on_pool(pool));

  // 即使子任务在线程池线程完成，这里仍回到 strand。
  co_return strand.is_current() ? value : -1;
}
```

这里有两条独立调度决策：

- `compute_on_pool()` 内的 `schedule_on(pool)` 让**子任务**去线程池执行。
- `await_on(strand, ...)` 让**父协程**在子任务完成后回到 strand。

只有第二条不会让子任务自动运行到 strand 或 pool 上。

`executor` 以引用/指针形式保存在等待关系中，必须存活到子任务完成且父协程恢复之后。

## 3. 当前协程切换：`schedule_on`

源码：[executor.hpp](../src/mediaflow/core/executor/executor.hpp)

```cpp
co_await schedule_on(executor);
```

行为如下：

- 如果 `executor.is_current()` 已为 `true`，不挂起、不入队，直接继续。
- 否则挂起当前协程，并把当前句柄 `post()` 给目标执行器。
- 返回后，后续代码就在目标执行器上下文中运行。

它不会创建新任务，也不改变任何已创建子任务的执行位置。

### `schedule_on` 与 `await_on` 的区别

| 需求 | 接口 |
| --- | --- |
| 把当前协程接下来的代码切到另一个执行器 | `co_await schedule_on(target)` |
| 等一个子任务完成，并让当前协程回到自己的执行器 | `co_await await_on(owner, std::move(child))` |
| 等一组子任务完成，并回到自己的执行器 | `co_await when_all_on(owner, std::move(children))` |
| 等平台回调完成，并回到自己的执行器 | `CallbackAwaiter callback{&owner}; co_await callback;` |

## 4. 无主任务：`spawn`、`dispatch_on` 与 `to_dispatch`

源码：[detached.hpp](../src/mediaflow/core/coroutine/detached.hpp)

这些接口只用于 `Task<void>`，适合日志通知、控制命令、后台维护等不需要返回值的 fire-and-forget 工作。能由父协程 `co_await` 时，仍应优先使用结构化 `Task`，不要无必要地脱离生命周期。

| 接口 | 启动时机 | 执行位置 | 帧回收 |
| --- | --- | --- | --- |
| `spawn(task)` | 调用时立即启动 | 先在调用线程运行到首个挂起点 | 完成后自动销毁 |
| `dispatch_on(executor, task)` | 被目标执行器恢复时才启动 | 目标执行器 | 完成后自动销毁 |
| `std::move(task).to_dispatch()` | 创建惰性自毁调度单元 | 由调用方随后恰好 `post()` 一次 | 完成后自动销毁 |

```cpp
Task<void> set_flag(bool& flag) {
  flag = true;
  co_return;
}

bool immediate = false;
bool posted = false;
ThreadPoolExecutor pool(1);

// 立即在调用线程开始执行；这个任务没有挂起点，调用返回时已完成。
spawn(set_flag(immediate));

// 保持惰性，之后由 pool 的工作线程启动。
dispatch_on(pool, set_flag(posted));

// 此作用域中 pool 先于两个 flag 析构，会排空任务并 join。
```

注意：`spawn` 的“立即启动”只表示运行到第一个挂起点，不代表调用返回前一定完成。`dispatch_on` 也不会等待任务完成。

普通业务代码优先使用 `dispatch_on`，不要手工操作 `to_dispatch().handle`。如果确实使用底层接口：

- 句柄必须恰好投递一次；不投递会泄漏，重复投递会产生未定义行为。
- 投递后不得再手工 `resume()` 或 `destroy()`。

## 5. 同步桥接：`sync_wait`

源码：[sync_wait.hpp](../src/mediaflow/core/coroutine/sync_wait.hpp)

```cpp
const int value = sync_wait(add(2, 3));
```

`sync_wait` **不是通用的异步阻塞等待器**。它只做一次 `resume()`，随后要求协程已经完成：

- 适用于纯计算、不会真正挂起的任务和单元测试。
- 如果任务等待线程切换、定时器、I/O 或平台回调，它会销毁句柄并 `std::terminate()`。
- 不得在播放、渲染、导出或其他生产热点路径使用。

测试中需要把异步任务交给执行器并同步等待结果时，可使用现有测试辅助函数 `mediaflow::test::wait_on`；它位于 [coroutine_test_support.hpp](../tests/support/coroutine_test_support.hpp)，不是生产 API。

## 6. 并发汇聚：`when_all` 与 `when_all_on`

源码：[when_all.hpp](../src/mediaflow/core/coroutine/when_all.hpp)

```cpp
Task<std::vector<T>> when_all(std::vector<Task<T>> tasks);
Task<std::vector<T>> when_all_on(Executor& executor, std::vector<Task<T>> tasks);
```

语义：

- 启动所有子任务并等待全部完成。
- 返回值顺序与输入任务顺序一致，与完成顺序无关。
- 空输入立即返回空数组。
- 子任务自己的错误由各自的结果值表达；`when_all` 不处理错误，也不自动取消其他任务。
- `when_all_on` 只额外指定父协程的恢复执行器，不给子任务统一分配执行器。

简单示例：

```cpp
Task<int> value_on_pool(ThreadPoolExecutor& pool, int value) {
  co_await schedule_on(pool);
  co_return value;
}

Task<std::vector<int>> load_values(ThreadPoolExecutor& pool, Executor& owner) {
  co_await schedule_on(owner);

  std::vector<Task<int>> tasks;
  tasks.push_back(value_on_pool(pool, 1));
  tasks.push_back(value_on_pool(pool, 2));
  tasks.push_back(value_on_pool(pool, 3));

  co_return co_await when_all_on(owner, std::move(tasks));
  // 结果始终为 {1, 2, 3}，且这里已回到 owner。
}
```

### 不等于自动并行

子任务会按数组顺序开始，并各自运行到第一个真实挂起点。因此：

- 子任务切换到不同工作线程并挂起后，后续执行可以并行。
- 如果某个子任务执行阻塞 I/O、`sleep_for` 或长时间纯 CPU 循环而不挂起，它会卡住启动循环中的当前线程。
- 要获得并行性，应把重工作切到合适的执行器，并把平台异步操作转换成真正可挂起的 awaiter。

当前模板适用于带结果值的同类型 `Task<T>`；不要把它用于 `Task<void>`，也不要把它当成异构任务元组或超时/取消组合器。

## 7. Executor 接口与实现

### 7.1 最小抽象

源码：[executor.hpp](../src/mediaflow/core/executor/executor.hpp)

```cpp
class Executor {
 public:
  virtual ~Executor() = default;
  virtual void post(std::coroutine_handle<> handle) = 0;
  virtual bool is_current() const = 0;
};
```

`post()` 的核心约定是接管一次协程恢复，而不是接管帧所有权：

- 不拥有句柄，不负责销毁帧。
- 同一次待恢复的句柄只能投递一次，不能重复并发投递。
- `Task` awaiter、自毁包装或高级调用方分别承担帧回收责任。
- 不要假设 `post()` 一定“稍后才执行”：`InlineExecutor` 会立即恢复，已停止的线程池也会在调用线程内联恢复。

`is_current()` 表达的是**逻辑执行上下文**，不一定等于某个固定 OS 线程。

### 7.2 实现选择

| 类型 | 用途 | 关键语义 |
| --- | --- | --- |
| `InlineExecutor` | 单线程测试、确定无需跳转的快速路径 | `post()` 立即 `resume()`；`is_current()` 永远为 `true` |
| `ThreadPoolExecutor` | demux、解析、计算、上传准备等可并行工作 | 多工作线程共享队列，不保证任务串行或完成顺序 |
| `SerialExecutor` | Stage 或服务可变状态的 strand | 同一 strand FIFO 且不并发；不同 strand 可共享底层池并行 |
| `PlatformQueueExecutor` | 平台解码/渲染串行队列适配 | 把恢复投递到 `CallbackQueue`，核心不依赖平台 SDK |
| `TimerExecutor` | 延迟、截止时间、重试 | 到期后只投递到底层执行器，不在定时器线程恢复业务协程 |
| `LocalSerialQueue` | host 测试和本地串行回调队列 | 单线程 FIFO、不重入，析构前排空已接受回调 |

当前源码没有独立的 `RenderExecutor` 类型；设计文档中的这个名称不能直接当作已实现的 C++ 接口使用。渲染队列目前可经 `CallbackQueue` / `PlatformQueueExecutor` 适配。

### 7.3 `ThreadPoolExecutor`

源码：[thread_pool_executor.hpp](../src/mediaflow/core/executor/thread_pool_executor.hpp)

```cpp
explicit ThreadPoolExecutor(
    std::size_t thread_count = default_thread_count(),
    std::string thread_name = "mediaflow");

std::size_t thread_count() const noexcept;
static std::size_t default_thread_count() noexcept;
```

- 构造参数为 `0` 时仍会创建一个工作线程。
- 默认线程数为 `hardware_concurrency() - 1`，最少为 1。
- 析构时停止接受普通入队，排空已入队句柄并 join 工作线程。
- 停止后再次 `post()` 会在调用线程内联恢复，避免句柄无人接管。
- 队列取出有先后，不代表多个工作线程上的业务执行和完成有同样顺序。

专用 Stage 可以使用单线程池加 strand，形成清晰的归属和调试名称：

```cpp
ThreadPoolExecutor demux_pool(1, "demuxerThread");
SerialExecutor demux_strand(demux_pool);

ThreadPoolExecutor encoder_pool(1, "encoderThread");
SerialExecutor encoder_strand(encoder_pool);
```

多线程池的线程名会追加 `-0`、`-1` 等序号；空名称保留系统默认名。线程名只用于调试，不提供线程亲和或优先级保证。

### 7.4 `SerialExecutor`：状态归属与可重入

源码：[serial_executor.hpp](../src/mediaflow/core/executor/serial_executor.hpp)

```cpp
explicit SerialExecutor(Executor& base) noexcept;
Executor& base() const noexcept;
```

同一 strand 的保证是“不并发执行恢复片段”，不是“整个协程函数不可重入”：

```cpp
Task<void> Service::update() {
  co_await schedule_on(strand_);
  state_ = State::loading;

  co_await load_something();  // 挂起期间，strand_ 可以执行另一个 update()。

  // 此时其他调用可能已经修改 state_。
  state_ = State::ready;
}
```

因此：

- 跨调用的共享状态只在不挂起的短临界区内读写。
- 一次操作需要跨挂起点保存的中间状态，优先放在协程帧局部变量中。
- 如需版本一致性，可配合 epoch 或序号检查，不要假设 strand 会自动阻止重入。
- 不得拿着 `std::mutex` 的锁跨 `co_await`；恢复后可能位于另一个 OS 线程，也会阻塞同 strand 的其他工作。
- 底层 `base` 必须比 strand 及其尚未完成的调度工作活得更久。

### 7.5 平台队列：`CallbackQueue` 与 `PlatformQueueExecutor`

源码：[callback_queue.hpp](../src/mediaflow/core/executor/callback_queue.hpp)、[platform_queue_executor.hpp](../src/mediaflow/core/executor/platform_queue_executor.hpp)、[local_serial_queue.hpp](../src/mediaflow/core/executor/local_serial_queue.hpp)

```cpp
class CallbackQueue {
 public:
  virtual void dispatch(std::function<void()> work) = 0;
  virtual bool is_current() const = 0;
};

explicit PlatformQueueExecutor(CallbackQueue& queue) noexcept;
```

平台后端只需适配串行队列，例如 VideoToolbox callback queue、MediaCodec Handler 或 GCD serial queue。核心层看到的是统一 `Executor`。

注意：

- 串行队列不承诺所有回调都落在同一个 OS 线程上。
- `PlatformQueueExecutor` 每次投递会构造一个 `std::function`，当前定位不是逐帧最热路径。
- 包装器引用外部队列，队列必须比包装器和未完成工作活得更久。
- `LocalSerialQueue` 析构会排空已接受回调，但停止后 `dispatch()` 会直接丢弃新回调；关停前必须先停掉生产者。
- `LocalSerialQueue::pending()` 仅供测试诊断。

### 7.6 主线程队列适配：完整 host 示例

主线程不会因为是“主线程”就自动成为 Executor。异步主线程任务需要两个部分：

1. 一个能从其他线程接收工作的主线程队列。
2. 主线程主动运行事件循环，取出工作并调用它；`PlatformQueueExecutor` 投递的工作最终会恢复对应协程句柄。

下面给出一个不依赖平台 SDK 的最小实现。构造 `MainThreadQueue` 的线程就是主线程；`dispatch()` 可由任意线程调用，`run_one()` 只能由主线程事件循环调用。

```cpp
#include "mediaflow/core/coroutine/detached.hpp"
#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/executor/callback_queue.hpp"
#include "mediaflow/core/executor/platform_queue_executor.hpp"
#include "mediaflow/core/executor/thread_pool_executor.hpp"

#include <cassert>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

class MainThreadQueue final : public CallbackQueue {
 public:
  // 必须在主线程构造，记录主线程身份。
  MainThreadQueue() : main_thread_id_(std::this_thread::get_id()) {}

  // 工作线程和主线程都可以投递。
  void dispatch(std::function<void()> work) override {
    {
      std::lock_guard lock(mutex_);
      queue_.push_back(std::move(work));
    }
    cv_.notify_one();
  }

  bool is_current() const override {
    return std::this_thread::get_id() == main_thread_id_;
  }

  // 主线程事件循环反复调用；队列空时挂起等待，不占 CPU。
  void run_one() {
    assert(is_current());

    std::function<void()> work;
    {
      std::unique_lock lock(mutex_);
      cv_.wait(lock, [this] { return !queue_.empty(); });
      work = std::move(queue_.front());
      queue_.pop_front();
    }

    // 不在队列锁内恢复协程，避免重入时死锁。
    work();
  }

 private:
  std::thread::id main_thread_id_;
  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<std::function<void()>> queue_;
};
```

再把它包装成 `PlatformQueueExecutor`，就能在协程中显式回到主线程：

```cpp
Task<void> background_then_main(
    ThreadPoolExecutor& pool,
    Executor& main_executor,
    bool& finished) {
  co_await schedule_on(pool);
  assert(pool.is_current());

  // 在线程池完成解析、计算等后台工作。

  co_await schedule_on(main_executor);
  assert(main_executor.is_current());

  // 回到主线程后更新 UI 或其他主线程独占状态。
  finished = true;
  co_return;
}

int main() {
  bool finished = false;
  MainThreadQueue main_queue;
  PlatformQueueExecutor main_executor(main_queue);
  ThreadPoolExecutor pool(1, "compute");

  // 投递时任务尚未执行，由主线程事件循环第一次恢复它。
  dispatch_on(
      main_executor,
      background_then_main(pool, main_executor, finished));

  // 实际 UI 程序通常已有自己的主循环；这里用循环模拟它。
  while (!finished) {
    main_queue.run_one();
  }

  // finished 只在主线程读写；此时整个任务已经完成并自毁。
}
```

执行顺序为：

```text
主线程 run_one()
  → 启动 background_then_main()
  → schedule_on(pool)，协程挂起
线程池执行后台工作
  → schedule_on(main_executor)，向 main_queue 投递恢复
主线程 run_one()
  → 恢复协程，更新主线程状态，任务完成
```

如果 Apple、Android 或 Windows UI 框架已经提供主线程事件循环，就不需要 `run_one()`。平台后端只需把 `dispatch()` 转发到对应主循环，并正确实现 `is_current()`：

```cpp
class PlatformMainQueue final : public CallbackQueue {
 public:
  void dispatch(std::function<void()> work) override {
    // 示意接口：替换为平台后端真实的主线程投递函数。
    platform_post_to_main([work = std::move(work)]() mutable {
      work();
    });
  }

  bool is_current() const override {
    // 示意接口：例如平台 isMainThread，或比较保存的主线程 id。
    return platform_is_main_thread();
  }
};
```

其中 `platform_post_to_main()` 可以分别映射到 Apple 主 GCD queue、Android 主线程 `Looper/Handler` 或 Windows UI Dispatcher。平台 SDK 调用只应出现在平台后端适配器中，核心代码仍只依赖 `CallbackQueue`。

注意：

- `InlineExecutor` 只在当前调用线程内联恢复，不具备主线程亲和性。
- `LocalSerialQueue` 会创建私有线程，也不能代替主线程队列。
- 主线程事件循环不运行，投递给它的协程就永远不会恢复。
- 上述 host 示例为突出适配机制，未提供停止接口；生产实现还需要停止唤醒、已接受任务排空、生产者关停和队列析构策略，不能在仍有协程等待恢复时销毁队列。

### 7.7 `TimerExecutor`

源码：[timer_executor.hpp](../src/mediaflow/core/executor/timer_executor.hpp)

```cpp
explicit TimerExecutor(Executor& base, std::string thread_name = "timerThread");

Awaiter sleep_for(std::chrono::nanoseconds delay);
Awaiter sleep_until(std::chrono::steady_clock::time_point deadline);
Handle post_after(std::chrono::nanoseconds delay, std::coroutine_handle<> handle);
Handle schedule_after(std::chrono::nanoseconds delay, std::function<void()> callback);
```

常用方式是让定时器的底层执行器就是 Stage 的 strand：

```cpp
ThreadPoolExecutor pool(2);
SerialExecutor stage_strand(pool);
TimerExecutor timer(stage_strand);

Task<bool> delayed_work() {
  co_await schedule_on(stage_strand);
  co_await timer.sleep_for(std::chrono::milliseconds(50));
  co_return stage_strand.is_current();  // true
}
```

语义和限制：

- 使用 `steady_clock`，不受系统时间调整影响；负延迟按零处理。
- 到期顺序按截止时间排列，同截止时间按投递顺序排列。
- 到期后调用 `base.post(handle)`，业务代码不会在定时器私有线程上运行。
- `TimerExecutor::post()` 本身不延迟，只是立即转发给底层执行器。
- `Handle::cancel()` 只保证尚未到期的定时器不再触发；已经到期并正在投递的不能撤回。
- `Handle::valid()` 只表示句柄仍持有定时项且未取消，**不表示定时器仍待触发**；触发后它仍可能为 `true`。
- `Handle` 析构会取消定时项，但不会销毁原始协程帧。
- 定时器析构不会像线程池一样排空所有未来定时项；销毁前必须确保没有仍依赖它的挂起协程。

`post_after()` 是原始协程句柄接口，取消一个尚未触发的原始句柄后，调用方仍需按自己的所有权协议销毁该帧；当需要无协程帧泄漏风险的延迟回调调度时（如 `PreviewSinkStage` 的短切片时钟节律驱动），可使用 `schedule_after(delay, callback)`；普通协程等待优先使用 `co_await sleep_for/sleep_until`。

`TimerExecutor` 也不是现成的“给任意 Task 加超时”的组合器。仅把解码任务和定时任务放进 `when_all` 仍会等待两者全部完成；真正的操作超时需要额外的竞争、取消和结果回收协议。

## 8. 平台回调桥接：`CallbackAwaiter`

源码：[callback_awaiter.hpp](../src/mediaflow/core/coroutine/callback_awaiter.hpp)

```cpp
explicit CallbackAwaiter(Executor* resume_executor = nullptr) noexcept;
void complete() noexcept;
bool completed() const noexcept;
```

典型用途是把一次性平台异步回调转换为协程等待：

```cpp
Task<bool> wait_platform_callback(SerialExecutor& strand, CallbackQueue& queue) {
  co_await schedule_on(strand);

  CallbackAwaiter callback{&strand};
  queue.dispatch([&callback] {
    // 真实项目中，这里先保存平台结果，再通知完成。
    callback.complete();
  });

  co_await callback;
  co_return strand.is_current();
}
```

它处理了完成与挂起的竞态：

- `complete()` 可在任意线程调用。
- 先 `complete()`、后 `co_await` 不会卡住。
- 只有第一次 `complete()` 有效，后续调用被忽略。
- 指定了恢复执行器且回调不在该执行器上时，通过 `post()` 切回；否则在 `complete()` 的调用路径上直接恢复。

生命周期要求非常重要：

- awaiter 通常作为协程局部变量，平台回调只捕获它的引用，因此必须保证回调发生时协程和 awaiter 仍存活。
- 当前 awaiter 没有注销/取消平台请求的接口。接入平台 API 时，应保证每个请求最终恰好回调一次，或由外层先注销回调再允许协程帧销毁。
- 它只传递“完成”事件，不保存结果或错误；结果需要由外层请求状态保存，并在 `complete()` 前发布。
- 若构造时传入 `nullptr`，挂起后的恢复会直接发生在回调线程上，不能用它访问属于 strand 的非线程安全状态。

## 9. 协作式取消

源码：[cancellation.hpp](../src/mediaflow/core/coroutine/cancellation.hpp)

| 类型/接口 | 作用 |
| --- | --- |
| `CancellationSource` | 取消源，持有共享状态，禁止拷贝 |
| `source.token()` | 获取可复制的 `CancellationToken` |
| `source.cancel()` | 一次性取消并恢复所有取消等待者，重复调用无效 |
| `token.is_cancelled()` | 主动检查取消状态 |
| `co_await token.when_cancelled()` | 已取消则立即继续，否则挂起到取消发生 |
| `token.valid()` | 是否关联了取消状态；默认空 token 不视为已取消 |

```cpp
Task<bool> wait_cancel_on_strand(CancellationToken token, SerialExecutor& strand) {
  co_await token.when_cancelled();

  // cancel() 会在调用线程直接恢复等待者，因此显式回到状态所属 strand。
  co_await schedule_on(strand);
  co_return token.is_cancelled();
}
```

当前取消是协作式的，不会自动停止正在运行的 CPU 循环，也不会自动取消平台解码、定时器或 `when_all` 的子任务。

未来接入 seek/参数突变时，建议：

- 用 Transport epoch 作为权威代际，并为对应调用链传播匹配的 token。
- 在 `co_await` 前后及长循环的适当位置检查取消/epoch。
- 过期 token 尽快返回明确结果，不继续产生副作用。
- token 槽位、帧池引用等资源用 RAII 或统一收尾路径归还；取消不能绕过槽位释放。
- 外部回调恢复后如需访问 Stage 状态，显式 `schedule_on(stage_executor)` 切回。

## 10. 协程帧池

源码：[frame_allocator.hpp](../src/mediaflow/core/coroutine/frame_allocator.hpp)

`Task` 和自毁驱动帧通过项目分配器创建。`CoroutineFramePool` 按 256、512、1024、2048、4096 字节的 size class 缓存块，每类最多保留 64 块；未绑定池或无法复用时回退到堆分配。

```cpp
Task<int> twice(int value) {
  co_return value * 2;
}

CoroutineFramePool pool;
{
  FramePoolScope scope(pool);
  auto task = twice(21);             // 在绑定池的线程上创建帧。
  const int value = sync_wait(std::move(task));
  (void)value;
}                                    // 帧归还 pool。
```

使用边界：

- `FramePoolScope` 绑定的是**当前线程的 thread_local 池**，影响的是该线程上发生的协程帧创建，不会随协程自动传播到其他执行器。
- 应在 TokenPump 等外层同步发起作用域中，于创建任务前建立 scope；不要把它当作可能跨线程恢复的协程局部对象跨 `co_await` 使用。
- 帧可以跨线程归还，但帧头记录来源池，因此 pool 必须比所有来源于它的存活帧活得更久。
- “稳态零堆分配”以完成预热、帧大小落入支持范围且池中有可复用块为前提，不是每次分配都绝对不走堆。
- `heap_allocation_count()`、`pooled_allocation_count()`、`retained_block_count()` 和 `detail::live_coroutine_frames()` 主要用于测试与诊断。

## 11. 与 Stage/Flow 的配合及未来需求示例

### 11.1 单输入 Stage：不要重复手写入口调度

当前 [stage.hpp](../src/mediaflow/core/runtime/stage.hpp) 中的 `BasicStage<TokenT, Result>` 已经把执行器切换、硬取消短路检查与 `Metrics` 分阶段耗时打点收敛在唯一非虚入口：

```cpp
Task<Result> BasicStage::execute(const TokenT& token) {
  if (token.context.cancelled()) {
    co_return Result::cancelled();
  }
  co_await schedule_on(executor_);
  if (token.context.cancelled()) {
    co_return Result::cancelled();
  }
  PhaseTimer wall(metrics_);
  Result result = co_await await_on(executor_, on_execute(token));
  wall.record(WaitPhase::wall, name_, token.context);
  if (token.context.cancelled()) {
    co_return Result::cancelled();
  }
  co_return result;
}
```

因此派生 Stage（如 `VideoStage` / `AudioStage`）的 `on_execute()` 从所属执行器开始；单上游拉取使用 `execute_input()`，它会在上游完成后回到本 Stage 并自动记录 `upstream` 耗时与检查取消：

```cpp
class PassthroughStage final : public VideoStage {
 public:
  using VideoStage::VideoStage;

 protected:
  Task<VideoResult> on_execute(const VideoToken& token) override {
    co_return co_await execute_input(0, token);
  }
};
```

派生类不需要在 `on_execute()` 开头再切一次 executor，也不应绕过 `execute_input()` 后忘记恢复所属 strand。

### 11.2 多轨并行产出、有序合成

未来 Compositor 可以并行拉取多个上游，再按图层顺序消费结果：

```cpp
Task<std::vector<StageResult>> load_two_layers(
    Stage& base,
    Stage& overlay,
    Executor& compositor_executor,
    const Token& token) {
  co_await schedule_on(compositor_executor);

  std::vector<Task<StageResult>> tasks;
  tasks.push_back(base.execute(token));     // 结果下标 0：底图
  tasks.push_back(overlay.execute(token));  // 结果下标 1：叠层

  co_return co_await when_all_on(compositor_executor, std::move(tasks));
}
```

每个上游 `Stage::execute()` 自行切换到所属执行器；汇合后回到合成器执行器。结果数组保持输入顺序，但 GPU pass 仍应由合成 Stage 按图层顺序串行提交。单轨 `missing/failed` 的处理策略应由 Stage 显式决定，而不是由 `when_all` 丢弃整组结果。

### 11.3 平台解码回调

未来 DecodeSession 可以把平台输出回调桥接为 `CallbackAwaiter{&decode_strand}`，平台回调线程只保存结果并调用 `complete()`，协程回到 decode strand 后再修改会话状态。

若平台要求回调进入指定 Handler/queue，则用 `PlatformQueueExecutor` 统一调度入口；不要从核心 Stage 直接包含 VideoToolbox、MediaCodec 等平台 SDK 头文件。

### 11.4 延迟重试和播放 deadline

- 延迟重试：使用 `co_await timer.sleep_for(delay)`，底层 executor 选择 Stage strand。
- 绝对调度：把 `Token::deadline` 转换为 `steady_clock` 语义后使用 `sleep_until`。
- 播放超时：不能只靠 sleep 自动取消解码；需要另行设计取消竞争、平台请求注销、结果丢弃和 token 槽位回收。
- 导出严格按 pts 输出的职责属于 sink/固定窗口机制，不应用定时器代替排序与背压。

### 11.5 控制服务与热路径 Stage

- `Transport/FlowController`、每轨 `DecodeSession` 等低频服务，可在公开协程方法入口 `schedule_on(strand_)`，采用 actor-lite 状态归属。
- 热路径 Stage 保持持久对象和纯组合调用，不要为每个 token 再套通用 actor 邮箱。
- 音频实时回调继续只调用同步 `render()`；不得在该回调中创建/恢复协程、等待 executor、加锁或分配内存。

## 12. 常见坑与检查清单

### 12.1 原始句柄导致泄漏或重复销毁

不推荐：

```cpp
executor.post(task.release());
```

如果之后没有额外的完成通知和 `destroy()` 协议，普通 `Task` 完成后帧会残留。无主 `Task<void>` 应写为：

```cpp
dispatch_on(executor, std::move(task));
```

`release()`、`to_dispatch()` 和 `post_after()` 都是高级所有权接口；测试中的手工 `resume()/destroy()` 不应直接复制到业务代码。

### 12.2 引用捕获的生命周期短于任务

协程参数、`CallbackAwaiter`、平台结果、同步对象和 executor 经常以引用方式被捕获。`dispatch_on` 返回不代表任务完成，线程池析构也不能让等待外部事件的任务凭空完成。

关停时应按以下顺序思考：

1. 停止 TokenPump、平台回调和其他新任务生产者。
2. 协作取消并完成/回收所有在途任务，确保没有无人推进的挂起点。
3. 销毁定时器、strand、平台包装器及其底层执行器，让已接受工作排空并 join。
4. 最后销毁任务引用的业务状态、同步对象和协程帧池。

仅依赖局部变量“声明顺序相反所以析构安全”是不够的，必须先消除异步引用。

### 12.3 把 `await_on` 当成子任务调度器

```cpp
co_await await_on(pool, child());
```

这行只保证**父协程**回 pool；`child()` 从当前上下文开始执行。如果子任务需要去 pool，应在子任务内部 `schedule_on(pool)`，或由它自己的 Stage/包装器负责切换。

### 12.4 把 strand 当成跨挂起点互斥锁

同一 strand 的任务不会并行，但会在 `co_await` 处交错。共享状态的检查—修改—挂起—继续使用不是一个原子操作。使用局部状态、短临界区和 epoch 校验，禁止持锁跨 `co_await`。

### 12.5 忽略取消的恢复线程

`CancellationSource::cancel()` 会在调用线程直接恢复取消等待者。等待取消之后如果要访问 strand 状态，应显式 `co_await schedule_on(strand)`；不能假设 `await_on` 会自动作用于一个并非 `Task` 的取消 awaiter。

### 12.6 用 `sync_wait` 等待真正异步任务

`sync_wait(flow.execute(token))` 只要发生线程切换或平台等待就会终止进程。生产路径交给 Executor/TokenPump 驱动；测试异步执行器时使用测试专用 `wait_on`。

### 12.7 依赖异常穿过 `co_await`

当前 `Task`、自毁任务和 strand 内部驱动都采用异常即终止策略。业务失败应返回 `StageResult`、错误码或项目后续提供的结果类型；不要依赖 `try/catch` 在父协程捕获子协程异常。

### 12.8 误读 `InlineExecutor::is_current()`

它始终返回 `true`，只表示“可以内联继续”，不证明当前位于某个专属线程，也不提供任何串行安全。不要把它用于需要真实线程/队列归属的断言。

### 12.9 关停语义不一致

- `ThreadPoolExecutor`：排空已入队项；停止后新 `post()` 内联执行。
- `LocalSerialQueue`：排空已接受回调；停止后新 `dispatch()` 静默丢弃。
- `TimerExecutor`：停止私有线程，不负责把所有未来等待者跑到完成。
- 平台队列：关停行为由具体 `CallbackQueue` 适配器决定。

因此不能用一种统一的“析构就会自动收尾”假设处理所有执行器。

## 13. 快速选型

| 需求 | 推荐接口 |
| --- | --- |
| 有返回值的异步步骤 | 返回 `Task<T>`，由父协程 `co_await` |
| 当前代码切到计算池/平台队列 | `co_await schedule_on(executor)` |
| 异步任务回到主线程/UI 线程 | 主线程 `CallbackQueue` + `PlatformQueueExecutor`，并由主线程事件循环驱动 |
| 子任务结束后回 Stage strand | `co_await await_on(strand, child())` |
| 多上游并行产出并有序汇合 | `co_await when_all_on(strand, std::move(tasks))` |
| 一次性平台回调转协程 | `CallbackAwaiter{&strand}` |
| 后台无主 `Task<void>` | 优先 `dispatch_on`；确实需要立即内联启动时用 `spawn` |
| 延迟或绝对时间恢复 | `TimerExecutor::sleep_for/sleep_until` |
| Stage/DecodeSession 可变状态隔离 | `SerialExecutor`，同时处理挂起点可重入 |
| seek/参数突变作废在途工作 | epoch + `CancellationToken` + 主动检查 + RAII 资源回收 |
| 纯同步任务单元测试 | `sync_wait` |
| 执行器异步任务单元测试 | 测试专用 `mediaflow::test::wait_on` |

## 14. 参考实现与测试

- 基础 Task、惰性启动、嵌套等待：[coroutine_task_test.cpp](../tests/unit/coroutine_task_test.cpp)
- Inline/线程池与自毁投递：[executor_test.cpp](../tests/unit/executor_test.cpp)
- strand 顺序、共享池、返回所属执行器：[serial_executor_test.cpp](../tests/unit/serial_executor_test.cpp)
- 平台队列和回调早完成竞态：[platform_queue_executor_test.cpp](../tests/unit/platform_queue_executor_test.cpp)
- 定时、取消、顺序和 strand 恢复：[timer_executor_test.cpp](../tests/unit/timer_executor_test.cpp)
- 帧池复用和跨线程归还：[frame_allocator_test.cpp](../tests/unit/frame_allocator_test.cpp)
