<!-->
文档解析，供于查看
<-->


# 第一部分：全局地图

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

# 第二部分：submit 与任务打包

这是线程池的"入口"，也是最容易在面试里被追问细节的一块。
<!-->
template <class F, class... Args>
auto submit(F&& f, Args&&... args)
    -> std::future<std::invoke_result_t<F, Args...>>
{
    using R = std::invoke_result_t<F, Args...>;

    auto task = std::make_shared<std::packaged_task<R()>>(
        std::bind(std::forward<F>(f), std::forward<Args>(args)...)
    );
    std::future<R> fut = task->get_future();

    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (stop_) throw std::runtime_error("submit on stopped ThreadPool");
        tasks_.emplace([task]() { (*task)(); });
    }
    cv_.notify_one();
    return fut;
}
<-->

## 逐字拆函数签名
<!-->
template <class F, class... Args>
auto submit(F&& f, Args&&... args)
    -> std::future<std::invoke_result_t<F, Args...>>
<-->
### 模板参数 F 和 Args...
因为你要支持 submit(f, a1, a2, ...) 这种"变长参数"，所以：
F 是那个"任务函数"的类型（可以是 lambda、函数指针、仿函数……）
Args... 是"要传给 f 的那些参数"的类型包

### F&& f, Args&&... args 是万能引用（forwarding reference）
这两个 && 不是右值引用，而是万能引用（因为左边是模板参数 F/Args）。含义是：
如果调用方传左值，F&& 折叠成 F&，你拿到引用，零拷贝
如果调用方传右值，F&& 折叠成 F&&，你可以 std::forward 把它 move 出去

配合函数体里的 std::forward<F>(f) 和 std::forward<Args>(args)...，实现完美转发：
调用方怎么传，你就怎么传给 std::bind/packaged_task，不多一次拷贝。

这是现代 C++ 工厂/包装函数的标配写法，不这么写的话你传 std::move(heavy_obj) 进来会被按值拷贝一次。

### 返回类型 std::future<std::invoke_result_t<F, Args...>>
std::invoke_result_t<F, Args...>
等价于 decltype(std::invoke(std::declval<F>(), std::declval<Args>()...))——
"如果用 f(args...) 调用，返回类型是什么"。

## std::bind 在干什么
<!-->
std::bind(std::forward<F>(f), std::forward<Args>(args)...)
<-->
packaged_task<R()> 这个模板要求包进去的可调用对象是无参的（签名是 R()），
因为它内部就按"调一次、拿结果"的模型设计的。
而用户 submit(f, 1, 2) 传进来的是带参数的 f，不能直接塞进去。std::bind 干的事就是：
把 f 和 1, 2 提前绑定成一个"无参可调用对象"，等以后调它时，等价于调 f(1, 2)。

举例：
<!-->
auto g = std::bind([](int a, int b){ return a + b; }, 1, 2);
g();   // 等价于 ([](int a, int b){ return a + b; })(1, 2) → 3
<-->
所以 bind 是"参数预绑定"的适配器。
C++17 用 lambda + std::apply 替代 std::bind——那个版本能正确完美转发、支持 move-only 参数。
bind 版是"能跑、能面试、够用"的经典写法。

## 为什么 packaged_task 要包成 shared_ptr
std::packaged_task 是标准库模板，用函数签名作模板参数，不是用类型。
<R()> 是函数类型 R(void)：表示"一个无参、返回 R 的可调用对象"。

std::packaged_task<R()> 是 move-only 类型（拷贝构造函数被删除了）。为什么？
因为它持有 promise/future 的共享状态，拷贝它就意味着复制一份 future 语义，没意义。

packaged_task 的使用场景：// tasks_.emplace([task]() { (*task)(); });
这里需要做两件事，每一步都要求"可拷贝"：
1. std::function<void()> 要求被包装的可调用对象是可拷贝的
2. lambda 捕获列表默认按拷贝，如果写 [task] 捕获一个 move-only 对象，编译不过。
那为什么不用 std::move 把 packaged_task 直接 move 进 std::function？
// tasks_.emplace(std::move(task));   // ❌ 编译不过
因为 std::function 的构造要求 Callable 满足 CopyConstructible，packaged_task 不满足。（C++23 才有 std::move_only_function）。

解决办法：用 shared_ptr 包一层。
// auto task = std::make_shared<std::packaged_task<R()>>(...);
shared_ptr 是可拷贝的（拷贝只是增加引用计数）
lambda 捕获 [task] 拷贝的是 shared_ptr 这个指针，合法
实际任务的"所有权"由 shared_ptr 管理，不会复制 packaged_task 本身
任务执行完、shared_ptr 引用计数归零时，packaged_task 自动销毁

### 核心结论：
packaged_task 是 move-only，而 std::function（C++23 之前）要求 Callable 可拷贝，
所以用 shared_ptr 把 move-only 变成"看起来可拷贝"——拷贝 shared_ptr 只是复制指针，
底层 packaged_task 只有一份。

## 为什么队列里存 std::function<void()>
std::queue 里所有元素类型必须统一。但用户的 submit 可能是返回类型不同
std::function<void()> 是 C++ 里最通用的"无参无返回可调用对象"容器。
无论任务原本返回 int 还是 void，一旦被 packaged_task 包装执行：
返回值自动写进 future（调用者从 future 拿）
packaged_task::operator() 本身返回 void
所以对队列来说，所有任务执行完的效果都是 void()，用 std::function<void()> 一视同仁。

std::function<void()> 内部擦除了 lambda 的具体类型，只保留"无参、无返回、可调用"这个接口。
worker 取出来只管 task()，不需要知道 R 是什么。

## get_future() 为什么必须在入队前调
<!-->
std::future<R> fut = task->get_future();   // ← 先拿 future
tasks_.emplace([task]() { (*task)(); });   // ← 再入队
return fut;
<-->

packaged_task::get_future() 只能调一次，调两次会抛 future_error（future_already_retrieved）。

入队意味着所有权转移，worker 可能立刻执行并销毁它
worker 可能在 get_future() 之前就已经执行了 set_value()，两个线程同时触碰 promise 的内部字段 → 数据竞争，未定义行为。

一旦入队，worker 可能立刻把任务跑完。如果跑完了你才 get_future，虽然 C++ 标准允许
（get_future 在 task 执行后、reset 前仍然可以调），但逻辑上就绕了一圈：
任务已经跑完你可能都不知道结果存哪了——因为 future 得先拿到手才知道去哪个 future 读。

更重要的：fut 是返回给调用者的凭证。逻辑上必须"先拿凭证、再投任务"，
否则调用者拿到的就不是一个合法的（已被检索过的）future。

## 锁的粒度与 notify_one 的位置
<!-->
{
    std::lock_guard<std::mutex> lk(mtx_);       // ← 锁
    if (stop_) throw std::runtime_error(...);   // ← 检查停止
    tasks_.emplace([task]() { (*task)(); });    // ← 入队（临界区）
}                                                // ← 解锁（作用域结束）
cv_.notify_one();                                // ← 锁外唤醒
<-->
① get_future() 在锁外：它只碰 packaged_task 自己的状态，跟队列无关，不需要锁。

② 只在"入队"这个临界区加锁：队列是共享资源，必须保护；外面怎么着都行。

③ notify_one 放在锁外：
这是经典优化（"notify outside lock"）。虽然放锁内也对，但有两个问题：
worker 被唤醒后要先抢锁，而锁还在提交者手里，worker 白等一轮上下文切换
放锁外，worker 被唤醒时锁已经释放，直接能拿

④ notify_one 而不是 notify_all：我们只加了一个任务，唤醒一个 worker 去拿就行。
notify_all 会惊群，让 N-1 个 worker 空跑一趟抢锁发现没活干再回去睡——浪费。

停止时才用 notify_all（析构那块讲），因为要让所有 worker 都醒来检查停止条件。

## 走一个完整例子 + 一个常见坑
### 例：
pool.submit([](int a, int b){ return a + b; }, 1, 2)

模板推导	                             F = 匿名 lambda 类型，Args = {int, int}
R = invoke_result_t<F, int, int>	    int
std::bind(lambda, 1, 2)	                一个无参可调用对象 g，g() == 3
make_shared<packaged_task<int()>>(g)	包好，内部挂着一个 future 共享状态
task->get_future()	                    拿到 future<int>，可稍后取 3
tasks_.emplace([task](){ (*task)(); })	std::function<void()> 入队
cv_.notify_one()	                    叫醒一个 worker
return fut	                            调用者拿到 future<int>
worker 取到任务 → 执行 (*task)()	     packaged_task 内部调 g()，得 3，写入 future
调用者 fut.get()	                    若 worker 已完成，立即得 3；否则阻塞等到 worker 完成

### 常见坑
坑 1：std::bind 拷贝参数
<!-->
pool.submit([](std::unique_ptr<int> p){ ... }, std::make_unique<int>(5));  // ❌ 编译不过
<-->
因为 bind 内部按值保存 unique_ptr 会拷贝失败。这是 C++17 版（第六块）要解决的问题。

坑 2：bind 绑定了 this 或引用，生命周期管理靠人
bind 保存的是参数的拷贝（除非你用 std::ref）。
如果用户传的是悬空引用，后台任务跑的时候可能已经失效。

坑 3：stop_ 和异常
在锁内抛异常会不会有问题？不会——lock_guard 析构时自动解锁，异常传播出去是安全的。
但抛异常会破坏"future 契约"——调用方没拿到 future


# 第三部分：worker 循环 + 同步机制
<!-->
void workerLoop() {
    while (true) {
        std::function<void()> task;
        {
            std::unique_lock<std::mutex> lk(mtx_);
            cv_.wait(lk, [this] { return stop_ || !tasks_.empty(); });

            if (stop_ && tasks_.empty()) return;

            task = std::move(tasks_.front());
            tasks_.pop();
        }   // ← 锁在这里释放
        try {
            task();   // ← 锁外执行
        } catch (...) {
        }
    }
}
<-->

## 整体骨架 —— 为什么是 while(true) + 一个花括号作用域
{ ... } 这个花括号块不的唯一目的：
让 unique_lock 在块结束时自动析构 → 自动解锁，从而保证 task() 是在没有持有锁的状态下执行的。

如果你把 task() 写在 { ... } 里面、锁还没放就执行：
后果是致命的：整个线程池退化成单线程串行——
worker A 执行任务时锁没放，其他 worker 全卡在 wait/抢锁上，队列也入不了（submit 也要锁）。

"取任务在锁内，执行任务在锁外" 是线程池并发性的根本保证。

## 为什么必须用 unique_lock 而不是 lock_guard
std::condition_variable::wait 的内部动作是：
解锁（这样别的线程才能抢锁干活、才能 notify）、阻塞等通知、醒来后重新加锁
这三步要求它能够临时解锁再重新上锁——而 lock_guard 一旦构造就锁死了，没法临时解锁。

## wait 为什么必须持锁调用
wait 内部:
  [你持有 lk] → 检查谓词 → 解锁 lk → 阻塞 → 被唤醒 → 重新加锁 lk → 返回
为什么"检查谓词"和"解锁"之间必须原子？线程 W、S
如果"检查谓词"和"解锁睡眠"之间有空隙，S 在空隙里 submit 任务并 notify_one——
但 W 还没进入睡眠，notify 会丢失，然后 W 解完锁就睡了，永远等不到这次 notify → 丢唤醒。

mutex 序列化保证了：
W 在检查谓词时持锁 → S 想入队必须等锁
W 解锁的瞬间进入"即将睡"的原子区
S 拿到锁入队后 notify → W 已被注册在等待队列里，能收到

这就是为什么 wait 必须持锁——mutex 保护了"检查谓词 + 进入等待"这个复合动作的原子性。

## 退出条件 if (stop_ && tasks_.empty()) return;
我们的选择是优雅关闭，原因：
析构时上层期望的是"线程池安全消失"，已经提交的任务不该莫名丢掉
（比如你 submit 了一个"写文件"任务，池在它执行前析构了，数据就丢了）。
用户想"等所有任务跑完再 shutdown"的常见诉求，在析构语义里得到满足。

## try { task(); } catch (...) {} —— 兜底而不是兜错

## 为什么不会死锁/丢唤醒

### Q1：会不会丢唤醒？
不会。丢唤醒的唯一窗口是"worker 检查完谓词为 false、但还没真正睡"时 submit 来 notify。
而这个窗口被 mutex 封死了：
worker 检查谓词时持锁，submit 的"入队"需要锁 → submit 进不来
worker 解锁进入等待的瞬间是原子的，submit 入队后 notify → worker 已经在等待队列 → 收到

Q2：会不会死锁？
锁的获取顺序固定、无嵌套：
mtx_ 只保护队列
任何线程最多持 mtx_ 一个锁

唯一可能的死锁场景：worker 执行 task() 时，用户任务代码内部调 pool.submit(...) 
然后同步等 future.get()，而所有 worker 都被这样的任务占满 → 自死锁。
<!-->
// 经典死锁（用户误用，不是线程池的锅）
pool.submit([&]{
    auto f = pool.submit([]{ return 1; });   // 往队列再塞一个
    return f.get();                          // 同步等它——但没空闲 worker 了
});
<-->

# 第四部分：析构与优雅关闭
<!-->
~ThreadPool() {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        stop_ = true;
    }
    cv_.notify_all();
    for (auto& t : workers_) {
        if (t.joinable()) t.join();
    }
}
<-->
## 三步的顺序为什么不能乱
析构做了三件事，顺序是强制的：
① 加锁置 stop_ = true
② notify_all() 唤醒所有 worker
③ 逐个 join()

如果 ② 在 ① 之前
<!-->
// ❌ 错误示范
cv_.notify_all();      // 唤醒 worker
{
    lock_guard lk(mtx_);
    stop_ = true;
}
<-->
worker 被叫醒后重新加锁检查谓词 stop_ || !tasks_.empty()：
如果此时队列空且 stop_ 还是 false（因为 ① 还没执行到），谓词为 false → worker 又睡回去了
然后主线程才置 stop_ = true，但已经没有再 notify → worker 永远等不到唤醒 → join 死锁

如果 ③ 在 ② 之前
<!-->
// ❌ 错误示范
for (auto& t : workers_) t.join();   // 先 join，worker 还卡在 wait 上
cv_.notify_all();                     // 永远到不了这行
<-->
join 会阻塞到 worker 退出，但 worker 正卡在 cv_.wait 上等通知 → join 永远返回不了 → 死锁。

必须：① 置 stop_ → ② notify_all → ③ join

## 为什么 ① 要加锁，而 ② 不用加锁
worker 是在持锁状态下读 stop_ 的。如果主线程不加锁直接写 stop_ = true：
数据竞争：一个线程无锁写、另一个线程持锁读（持锁读不保护对面的写），C++ 内存模型下是 UB
可见性：编译器/CPU 可能把 stop_ = true 重排到 notify 之后，或 worker 永远看不到新值

cv_.notify_all() 是线程安全的、可以不持锁调用。
标准明确说 notify 可以在锁内也可以锁外。放锁外有性能收益（前面第二块讲过）

## 为什么是 bool stop_ 不是 std::atomic<bool>
面试经典追问。很多人会条件反射说"多线程共享变量用 atomic"，但这里用普通 bool 才是对的。

原因 1：读写都在锁内，mutex 已经保证了互斥和可见性
两边都在 mtx_ 保护下，没有数据竞争，mutex 提供了 happens-before。
加 atomic 是冗余的（原子操作还有性能开销，虽然在这个频率下可忽略）。

原因 2：atomic + cv 反而更容易写出 bug
如果写 std::atomic<bool> stop_ 就"以为不用加锁"，可能会无锁写，产生经典的丢唤醒竞态
mutex 不仅是保护数据，还保护了"检查谓词 + 进入等待"这个复合动作的原子性。
把 stop_ 改成 atomic 而去掉锁就破坏了这个原子性。
如果非要用 atomic 又保留锁，那 atomic 就是纯冗余。

## if (t.joinable()) 的必要性
在这个实现里，理论上每个 t 都是 joinable 的——因为我们没 detach、没 join 过、没 move。
所以这个 if 是防御性的：
如果未来加了个 shutdown() 方法，可能会先 join 一半
如果有人写错代码重复析构
硬编码惯例：能加就加，成本为 0，防未来引入 bug

## 析构期间并发 submit 会怎样
场景：主线程调用 ~ThreadPool 的同时，另一个线程还在调 submit。

析构的 stop_ = true 在锁内做，先完成
线程 B 拿锁时看到 stop_ == true → 抛 runtime_error
或者线程 B 在 stop_ = true 之前已经入队完成 → 任务正常会被 worker 执行（因为 join 前队列跑空），析构等这个任务执行完

问题： 析构函数正在运行时，用户不应该再调用线程池的任何方法。
这是 C++ 的通用规则（对象生命周期结束期间不能再使用）。所以：
严格语义：用户保证析构期间没有并发 submit，这是前提
我们的 if (stop_) throw 是"力所能及的防御"：能在 submit 真正撞上时给个明确错误而不是 UB
真正的绝对安全做不到——对象析构期间使用是 UB，线程池无法在所有情况下检测。

生产级线程池通常不把关闭逻辑全塞进析构，而是提供显式接口


# 第五部分：异常处理、边界情况与完整测试

## hardware_concurrency() 返回 0 的坑
它主要用来返回一个 unsigned int 值，表示系统上可以同时执行不阻塞线程的 大概数量。
std::thread::hardware_concurrency() 只是建议值，标准明确说它可能返回 0

返回 0 的后果：workers_.reserve(0) 没问题，但循环 for (size_t i = 0; i < 0; ++i) 
一个 worker 都不创建 → 线程池创建成功但永远不干活 → submit 的任务永远卡在队列里，future.get() 永远阻塞。
兜底：if (n == 0) n = 1;——至少保证有 1 个 worker。

用 hardware_concurrency() 做默认值不是绝对最优。生产环境常见做法是"2×核数"
（因为任务可能 IO 阻塞，多留线程），或者干脆要求用户显式传。
也可以考虑 std::max(1u, std::thread::hardware_concurrency())

## submit 在停止后调用的两种设计
行为：直接抛异常，调用方拿不到 future。
另一种设计：返回一个"已携带异常"的 future

C++ 惯例：能进 future 的异常尽量进 future。这样调用方只在一处 get() 处理所有错误
但：submit 抛异常也有道理——你根本没"成功提交一个任务"，谈不上"任务失败"。

## 任务本身抛异常 → 走 future，不影响 worker
关键问题：worker 里 task() 执行用户代码，用户代码抛异常怎么办？
答案：packaged_task 已经把用户异常捕获并写进 future 了。
task() 不会向外抛用户异常（用户异常被吞进 future 了）。worker 的 try/catch(...) 只是防"其他意外"

用户函数抛异常
  ↓
packaged_task::operator() 捕获
  ↓
写入 future（set_exception）
  ↓
worker 的 task() 正常返回（不抛）
  ↓
调用方 fut.get() 时重新抛出
  ↓
调用方 catch

这是用 packaged_task 的核心收益之一——线程池内不需要关心异常类型，统一交给 future 传播。

## future.get() 的几个边界行为
行为 1：任务没跑完，get() 阻塞 ———— 这是设计好的——get() 是同步点。
行为 2：get() 只能调一次 ———— 调用方负责只调一次。可以先用 fut.valid() 检查
行为 3：get() 不阻塞如果任务已完成
行为 4：future 析构不等待任务完成
任务不会因此取消——packaged_task 还在队列/shared_ptr 还在，worker 会照跑，只是没人取结果
如果想让任务跑完再走，必须显式 fut.get() 或 fut.wait()。
async 返回的 future 在析构时会阻塞等结果

## 边界情况清单
面试可能会问"还有哪些坑"，一次性列全：

边界 1：pool(0) 空线程池 ———— 必须兜底 n≥1。

边界 2：提交的 lambda 捕获了悬空引用
线程池不负责生命周期管理——用户 capture 的生命周期由用户保证。常见解决：
传值捕获（[=] / [x]）/ shared_ptr 共享数据 / std::bind 绑定值（bind 默认按值存）

边界 3：任务本身是 move-only
// pool.submit([p = std::make_unique<int>(5)]{ return *p; });
这能跑，因为 packaged_task 内部存这个 lambda（捕获 unique_ptr），lambda 本身 move-only，
但 packaged_task 也是 move-only —— 我们用 shared_ptr 包了它，所以没事。

pool.submit([](std::unique_ptr<int> p){ return *p; },
            std::make_unique<int>(5));
编译不过——因为 std::bind 会拷贝 unique_ptr。std::bind 局限，第六块用 std::apply 解决。

# 面试版回答提纲：
线程池 = worker 线程 + 任务队列 + mutex/cv + stop 标志。
submit 用 packaged_task 打包（shared_ptr 包它因为 move-only 塞不进 std::function），
任务队列存 std::function<void()> 做类型擦除，get_future 拿凭证返回给调用方，加锁入队、锁外 notify_one。
worker 循环 wait(lk, stop_||!empty)，锁内取任务、锁外执行，退出条件 stop_ && empty。
析构三步：置 stop_（加锁）→ notify_all → join。
异常走 packaged_task → future → 调用方 get() 重新抛出，worker 不受影响。


# 高频追问速查表（背下来）
追问	一句话回答
为什么 packaged_task 要用 shared_ptr 包？	
它是 move-only，std::function 要求可拷贝，shared_ptr 拷贝只是复制指针

队列为什么存 std::function<void()>？	
类型擦除，统一不同返回类型的任务，worker 只管 task()

wait 为什么带谓词？	
等价 while(!pred) wait，对抗虚假唤醒 + 防止抢空队列

为什么必须用 unique_lock？	
wait 要"解锁→睡→重锁"，lock_guard 不支持中途解锁

为什么 task() 在锁外？	
锁内执行会让整个池退化成串行，失去并发性

为什么 notify_one 不是 notify_all？	
一个任务唤醒一个 worker，all 会惊群

notify_one 为什么放锁外？	
worker 醒来直接能抢锁，减少空等；放锁内也不会错但效率略差

析构三步顺序？	
① 加锁置 stop_ → ② notify_all → ③ join。反了会丢唤醒或死锁

stop_ 为什么不用 atomic<bool>？	
读写都在 mutex 下，mutex 已保证互斥和可见性；核心是 stop_||!empty 联合判断要原子，只能靠锁

任务抛异常怎么办？	
packaged_task 捕获写进 future；worker 不受影响；调用方 get() 重新抛出

join 为什么不会死锁？	
worker 退出条件 stop_ && empty，队列跑空必退；用户任务死循环除外

hardware_concurrency() 返回 0 怎么办？	
标准允许，兜底 if (n == 0) n = 1;

停止后再 submit？	
抛异常；也可以返回 set_exception 的 future，看契约设计

worker 里嵌套 submit+get？	
死锁风险，用户应避免；线程池不负责

std::bind 有什么坑？	
会拷贝参数，move-only 参数编译失败；C++17 可用 lambda+apply 替代


# 可能被追问"能不能改进"时的答法
面试官如果说"这个实现有什么问题"，别慌，主动列几条：

std::bind 不能转发 move-only 参数 → C++17 可用 std::apply + std::invoke 版

没有显式 shutdown() API → 生产版会拆出来，做到幂等

线程数固定，不适应 IO 阻塞任务 → 可以上动态扩缩容或 work stealing

没有任务优先级 → 队列换成 priority_queue

析构期间并发 submit 是 UB → 严格契约要求用户保证，或用 shared_ptr + weak_ptr 做生命周期保护