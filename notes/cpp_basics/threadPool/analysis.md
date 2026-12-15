<!-->
文档解析，供于查看
<-->


# 第一部分

## 为什么需要线程池
先看不用线程池的两个极端写法：

写法 A：每次任务都 std::thread t(f); t.detach();
问题：
线程创建/销毁有开销（栈分配、内核态切换），高频短任务会被创建开销吞掉。
无法限制并发数，任务一多线程暴涨，内存和调度都炸。
detach 后生命周期失控，程序退出时可能还有线程在跑。

写法 B：单线程串行执行
问题：
多核浪费，慢任务阻塞后面的任务。

线程池的本质：预先创建固定数量的 worker 线程，它们循环地从任务队列里取任务执行。
线程复用 + 并发数可控 + 生命周期可控。
一句话概括：
线程池 = 固定 worker 线程 + 任务队列 + 同步机制 + 停止标志


## 四个核心组件
组件	        作用	                        代码里的名字
任务队列	    存放"待执行的可调用对象"	    std::queue<std::function<void()>> tasks_
worker 线程循环	每个线程一个死循环：等任务→取任务→执行	workerLoop() + std::vector<std::thread> workers_
同步机制	    保护队列的互斥锁 + 通知唤醒的条件变量	std::mutex mtx_ + std::condition_variable cv_
停止标志	    告诉 worker "该退出了"	        bool stop_


## 整体数据流
 主线程                       worker 线程（N 个）
 ┌────────┐                   ┌──────────────────────┐
 │ submit │                   │  while(true) {       │
 │  f,args│                   │    wait(cv)          │
 └───┬────┘                   │    取一个 task       │
     │                         │    task()            │
     │ 1. 打包成 task          │  }                   │
     │    (packaged_task)      └──────▲───────────────┘
     ▼                                │
 ┌──────────────┐  2.加锁入队          │ 3.加锁取队首
 │   任务队列    │ ◄──────┐            │
 │  tasks_      │        │            │
 └──────────────┘        │     ┌──────┴───────┐
                         └─────┤  mtx_ + cv_  │
     4. notify_one() ─────────►│  同步机制     │
                               └──────────────┘

submit 是生产者，worker 是消费者，这是标准的生产者-消费者模型。

加锁只保护"入队"和"取队"这两个临界区，任务的执行在锁外做——否则就成了单线程。

notify_one 而不是 notify_all（常规情况）：唤醒一个 worker 去拿一个任务就够；只有停止时才 notify_all。


## 生命周期三阶段
构造          运行中                     析构
 │             │                          │
 ├─ 创建 N 个   ├─ submit 入队             ├─ stop_ = true
 │  worker     ├─ worker 消费             ├─ notify_all 唤醒所有
 │  (卡在 wait) ├─ 有任务就执行            ├─ join 每个 worker
 │             │                          └─ 全部退出后返回
 └─────────────┴──────────────────────────┘

析构阶段最容易出错，也是面试常考：
析构时 worker 可能正卡在 cv_.wait 上，必须 notify_all 把它们叫醒。
叫醒后要决定：队列里剩余任务跑完再退，还是直接丢弃？我们默认跑完（优雅关闭），所以退出条件是 stop_ && tasks_.empty()。

## 返回 std::future

### std::future 是什么，在线程池里干什么用

假设主线程 submit 了一个任务，想让 worker 线程去算 1 + 2，然后主线程要拿到结果 3。问题来了：
任务是异步的：主线程把任务丢进队列就继续往下走了，此刻结果还没算出来。
主线程想要结果时，可能任务还没开始、可能正在算、可能已经算完了。
任务还可能抛异常，这个异常也得传回主线程。

所以需要一个东西，同时满足：
占位：提交任务那一刻就能拿到一个"结果凭证"，哪怕结果还没有。
等待：需要结果时可以阻塞等待，直到任务完成。
取值/取异常：拿到返回值，或者把任务里抛的异常在主线程重新抛出。
一次性：结果只能取一次（取完就作废）。

std::future<T> 就是干这个的。类比：餐厅取餐小票

### 最小用法演示（不涉及线程池）
std::future 不能自己凭空造，必须由某个"承诺方"生产。C++ 里主要有两条路：

路 A：std::async（最简单，先感受一下）
<!-->
#include <future>
#include <iostream>

int compute(int a, int b) { return a + b; }

int main() {
    // 启动一个异步任务，立刻返回 future
    std::future<int> fut = std::async(std::launch::async, compute, 1, 2);

    // 此刻任务可能在另一个线程里算，主线程可以干别的
    std::cout << "doing other work...\n";

    // 需要结果了，阻塞等待并取回
    int r = fut.get();       // r == 3
    std::cout << r << '\n';
}
<-->
std::async 帮你把"开线程 + 跑函数 + 存结果"全包了，返回值就是 future。
但 std::async 每次调用都可能开新线程，这正是线程池要替代的，所以线程池不会内部用 std::async，而是用下面这条更底层的路。

路 B：std::promise + std::packaged_task（线程池用的就是这条）
这两个是 future 的"生产者"，理解它们就理解了线程池的打包机制。

std::promise<T>：一个"承诺将来给值"的盒子。
<!-->
std::promise<int> p;
std::future<int> fut = p.get_future();   // 从 promise 取出 future

// 另一端（可以是别的线程）:
p.set_value(42);        // 兑现承诺，fut 就绪
// 或 p.set_exception(std::make_exception_ptr(...));
<-->

std::packaged_task<R()>：把"一个可调用对象"和"一个 promise/future"绑在一起。
执行这个可调用对象时，自动把返回值（或异常）写进 future。
<!-->
std::packaged_task<int()> task([]{ return 1 + 2; });
std::future<int> fut = task.get_future();   // 先拿 future

task();                 // 执行任务：内部执行 lambda，把 3 写进 fut
int r = fut.get();      // r == 3
<-->

关键特性：packaged_task 在哪个线程执行都行，结果都会正确送到 fut。这正是线程池需要的：
主线程:  submit(f)  ──►  packaged_task  ──►  fut（返回给调用者）
                              │
                              ▼ 塞进任务队列
worker:  从队列取出 packaged_task ──► 执行 task() ──► 结果自动写入 fut

主线程拿到的 fut，和 worker 执行的 packaged_task，是同一个 future 的两端。
主线程调 fut.get() 时如果 worker 还没跑完，就会阻塞等到 worker 调完 task()。
这就是线程池里 future 的全部作用。

### 关键 API 速查
<!-->
std::future<int> fut = ...;

// 1. 阻塞取结果，只能调一次
int r = fut.get();

// 2. 阻塞等待，不取值（get 前可先 wait）
fut.wait();

// 3. 带超时等待，返回枚举
auto st = fut.wait_for(std::chrono::milliseconds(100));
if (st == std::future_status::ready) { /* 结果好了 */ }
else if (st == std::future_status::timeout) { /* 超时，还没好 */ }
// 还有 std::future_status::deferred（任务还没被调度，async 特有）

// 4. 是否还有效（get 过后就无效了）
bool ok = fut.valid();

// 5. 异常：若任务抛异常，get() 会在这里重新抛出
try { fut.get(); } catch (const std::exception& e) { ... }
<-->

