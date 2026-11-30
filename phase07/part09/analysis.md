<!-->
文档解析，供于查看
<-->


# T 16

### 一句话
给 EventLoop 配一个“闹钟管理员”（TimerQueue）：你告诉它“X 毫秒后叫我”，
它负责在 epoll_wait 醒来的那一刻，把所有已经到点的回调叫起来；
同时支持“这个闹钟我不要了”（cancel）。

### 它要解决的问题（业务动机）
触发源	                场景	                    结果
EPOLLIN + read()==0	对端正常 close() / 进程退出	    你收到 FIN，能感知
EPOLLHUP/ERR	    RST、网线断	                    内核报错，你能感知
什么都没有	    对端拔网线 / 进程冻住 / 机器断电	 你的 fd 永远占着，内存永远不释放

正常断开：
  客户端 FIN ──→ 服务器 read()==0 ──→ 关连接 ✅
拔网线：
  客户端 ============静默============ 服务器：我怎么知道？❌


所以标准做法是：服务器自己记账，超过 N 秒没收到任何数据，就主动踢掉。
这就是 T16 的全部意义——不是“加个功能”，而是补上 fd 生命周期的最后一道闸。

### 拆成三块任务
层次	要解决什么	产出
1. 数据结构	怎么存一堆“到期时间 + 回调”，支持快速取最近、支持中间删除	TimerQueue.h
2. 时间源	谁来驱动？epoll_wait 的 timeout 参数从哪来	nextTimeoutMs()
3. 集成	挂在 EventLoop::runOnce 的哪个位置	EventLoop 改两行

### 解释任务（概念先行）

1. 数据结构选型的本质
方案	插入	删除任意	取最早	生活类比	本项目的致命伤
priority_queue（堆）	O(log n)	❌ 不支持	O(1)	一叠按时间码好的卡片，只有最上面能看	连接
关闭要撤销定时器，堆里挖不出来，只能“惰性删除”——堆顶取出来发现已作废就丢掉。代码变绕，且内存会堆积

std::multimap	O(log n)	O(log n)	O(1)	按叫醒时间排好的闹钟架，任意一格都能抽走	
（本项目选它）

时间轮	O(1)	O(1)	O(1)	洗衣机旋钮 / 时钟表盘	
精度低、实现复杂；本项目连接数才几百，用不上

为什么不用 unordered_map？ 因为你需要“最近到期的那个”。哈希表无序，每次都要 O(n) 扫一遍找最小值
——而 nextTimeoutMs() 是在每一轮 epoll_wait 之前都要调用的，等于把 O(n) 塞进了热路径。

为什么不用 std::map？ 同一毫秒可能有两个定时器（比如两个连接同时超时），
map 会互相覆盖，必须用 multimap。

2. “索引 + 存储分离”是核心设计
multimap<int64_t, uint64_t>  index_   →  图书馆的「按到期时间排的书目卡片」
                                           卡片很小：只有 (时间戳, 编号)
                                           作用：一眼看到"最早就到期的是谁"

unordered_map<uint64_t, Timer> active_ →  图书馆的「书库」
                                           书架很大：完整内容（时间、周期、编号、回调）
                                           作用：拿着编号瞬间取到书

为什么不全塞进 multimap？
角度	                只用一个 multimap<int64_t, Timer>	            分离成两个容器
单个索引元素大小	    Timer 含 std::function（32 字节起）+ 3 个 int64	    16 字节
树节点重排（红黑树旋转）时	要搬整个 Timer	只搬两个整数
cancel(id) 找元素	    要遍历整棵树比对 id → O(n)	                    哈希查 → O(1)
erase 时	            同 key 冲突处理更麻烦	                       索引和存储分别精确删

这个手法在工程里极常见，名字叫 index + storage 分离，或者叫 handle 机制


# TimerQueue

# TimerQueue.h
这个类里 loop_ 一次都没被使用（构造时存进来，然后再也没读过）。
这不是笔误，是预留接口——正确写法应该用它做线程断言

### 禁用 delete 拷贝
拷贝一份 TimerQueue 会导致：两套 nextId_ 各自递增 → id 冲突 → cancel 打错目标；
两套 multimap 指向同一批回调 → 同一个回调触发两次。定时器管理器的身份是“全局唯一记账本”，不可复制

### addTimer
参数	类型	为什么这个类型	细节
cb	TimerCallback（按值）	调用方可以 std::move 进来，避免拷贝	必须按值；如果按 const&，内部还得再拷一份
delayMs	int64_t	毫秒；用 int 会在 >24 天时溢出	正数是延迟，不是绝对时间——绝对时间由内部 nowMs() + delayMs 算
intervalMs	int64_t，默认 0	0 是哨兵值，表示“一次性”	用 0 而不是 -1 或 std::optional，是 C 风格的简洁选择。语义上“0 周期 = 不重复”，能自洽
返回	uint64_t	句柄，供 cancel 用	用户只当不透明 token 用，绝不解析

为什么 nextId_ 从 1 开始？
因为 0 可以留作“无效 id / 空句柄”的哨兵。于是 cancel(0) 天然安全（active_.find(0) 找不到，
直接 return），调用方也不用特别判断“我有没有设过定时器”。.

### cancel
返回 void 而不是 bool，是一个有意的设计取舍：
方案	好处	坏处
void（教程选）	调用方不用处理“没找到”	无法区分“取消成功”和“本来就没了”
bool	可诊断	调用方 90% 场景直接忽略返回值，白写

工程上 void + 幂等（对已不存在的 id 调用不报错、不崩）更实用。
所以实现里第一句必须是 if (it == active_.end()) return;。

### nextTimeoutMs / handleExpired
函数	谁调用	频率	复杂度要求
nextTimeoutMs()	EventLoop::runOnce → poller_.poll(...)	每轮	必须 O(1)，就一次 index_.begin()
handleExpired()	EventLoop::runOnce → poll 之后	每轮	只处理到期的，均摊 O(k log n)，k = 到期数量

const 修饰 nextTimeoutMs 是必须的语义声明：“我只查不改”。这既是自文档，也让编译器帮你保证

返回值 int 而不是 int64_t：因为下游 epoll_wait 的 timeout 参数就是 int。但这里埋了一个溢出坑，

### Timer 结构体
字段	用处	如果少了会怎样
expireMs	周期定时器重插时算新的到期时间；cancel 时用来定位 multimap 里的条目	cancel 无法知道该删 index_ 的哪个 key —— 这是索引/存储分离必须付出的冗余
intervalMs	handleExpired 判断“要不要重插”	无法区分一次性/周期
id	冗余存一份，便于回调里拿到自己	回调想 cancel 自己时拿不到 id
cb	真正的动作	—

### private：成员变量
成员	解析
nowMs()	private 辅助函数。返回值 int64_t 与 expireMs 对齐
loop_	目前完全没用。预留：正确的 addTimer 应该在非 loop 线程时自动 queueInLoop，或用它做断言。
nextId_ = 1	类内初始化（C++11），避免构造函数里再写一遍
index_	key = 到期毫秒，value = id。有序。注释明确了方向：“按时间有序”，所以 begin() 是最早到期的
active_	key = id，value = Timer（完整副本）。无序哈希，O(1) 查找


# TimeQueue.cpp

### cancel 的实现
multimap::erase(key) 按 key 删除，会删掉该时间点上的所有元素

index_ 内容：
  1700000000100 → id=3   （连接 A 的超时）
  1700000000100 → id=7   （连接 B 的超时）
  1700000000200 → id=9

cancel(3)  →  index_.erase(1700000000100)
           →  两个都删了！id=7 的索引没了，但 active_[7] 还在
           →  连接 B 的定时器变成"僵尸"：
               active_ 里有，index_ 里没有 → 永远不会触发，也永远不会被清理

正确写法精确到 (key, id)

### nextTimeoutMs 的 static_cast<int> 可能溢出
加 0 和 INT_MAX 判断
epoll_wait 睡满 INT_MAX 毫秒（约 24 天）后自然醒来，handleExpired 会重新算一次。
不会漏触发，只是多醒一次。这比“截断成负数导致永不触发”好

### 周期定时器用 now + intervalMs，会 busy-loop
假设：intervalMs = 50，但回调本身耗时 60ms。
t=0     定时器到期，now=0，执行 cb（耗时 60ms）
t=60    重插 expireMs = 0 + 50 = 50  ← 已经过期了！
t=60    下一轮 handleExpired：50 <= 60 → 立刻再次触发
        → 每轮 loop 都触发一次 → CPU 打满

策略	写法	语义	风险
固定间隔（教程）	now + intervalMs	每次回调结束到下次触发固定间隔	interval < 回调耗时时，退化成每轮都触发
固定频率	expireMs + intervalMs（原 expireMs）	每 intervalMs 触发一次，不因回调耗时漂移	回调慢时会连续补触发，同样可能打满
防堆积（推荐）	max(now, expireMs) + intervalMs	尽量不漂移，但绝不堆积	  无

### 线程安全问题：loop_ 存了却没用
addTimer / cancel 现在没有任何线程检查。而 T14 已经明确：一条连接只在自己 ioLoop 线程里操作。

如果某个业务线程拿着 TcpConnection* 想“延长超时”，直接调 timerQueue_->addTimer(...)：
io 线程：  正在遍历 index_ / active_（handleExpired）
业务线程： 往 multimap 里 emplace
结果：     红黑树旋转过程中被并发修改 → 内存损坏 / 段错误

姿势 A：断言“只能在自己的线程调”（最省事，符合 T14 的约定）
姿势 B：自动跨线程投递（更友好，但要处理“id 怎么同步返回”这个难题）

### cpp 的结构总结
函数	谁调	干什么	复杂度	关键动作
TimerQueue(loop)	EventLoop 构造	存 loop_ 指针	O(1)	assert(loop != nullptr)
~TimerQueue()	EventLoop 析构	只报警，不跑回调	O(1)	绝不执行残留 cb
nowMs()	内部	取单调毫秒	O(1)	steady_clock
addTimer	业务代码	双容器各插一条	O(log n)	先存储后索引 + 异常回滚
cancel	业务代码	双容器各删一条	O(log n)	equal_range 精确匹配 id
nextTimeoutMs	runOnce 每轮	算出 epoll_wait 该睡多久	O(1)	index_.begin() + clamp
handleExpired	runOnce 每轮	跑到期回调，重插周期	O(k log n)	两阶段 + 拷贝 Timer

点	一句话理由	违反了会怎样
①	两阶段处理（先摘索引、再跑回调）	回调里会 addTimer / cancel，边遍历边执行 → 迭代器失效	红黑树旋转中访问 → 段错误 / 死循环
②	Timer t = it->second 拷贝	回调可能 cancel(id) → active_.erase(it) → it 悬空	UAF，回调返回时读已释放内存
③	equal_range 而不是 erase(key)	multimap::erase(key) 会删掉所有同 key 元素	同毫秒到期的另一个定时器变僵尸
④	重插前 active_.find(id) 重查	回调可能已经把“自己”删了	往已释放的节点写 → UAF，或复活一个已取消的定时器

所以所有写入顺序都是「先动 active_，再动 index_」
场景	处理
addTimer 中 index_.emplace 失败	回滚 active_.erase(id)，抛出去
cancel 中 index_ 找不到对应条目	忽略，继续 erase active_（幂等）
handleExpired 先从 index_ 摘、回调里可能从 active_ 删	靠 active_.find 兜住中间态
~TimerQueue 时两边不一致	无所谓，整个对象要没了


### 问题
1. 为什么用 multimap 不用 priority_queue：

因为需要撤销。连接关闭时要取消它的超时定时器，而 priority_queue 只能访问堆顶，删不掉中间元素。
用堆就得配一个 cancelled 集合做惰性删除——取出来的元素先查表看是不是已作废，作废就丢。
这样内存只增不减（除非定期重建堆），代码也更绕。multimap 的删除是 O(log n)，且天然有序，
begin() 就是最近到期，所以 nextTimeoutMs() 是 O(1)。这个场景定时器数量是几百到几千，
multimap 完全够用。时间轮适合海量定时器且对精度要求不高，这里用不上。

2. cancel 为什么不能直接 index_.erase(expireMs)」：

因为 multimap::erase(key) 是按 key 删除，会删掉所有同 key 的元素。
如果两个定时器恰好同一毫秒到期，取消其中一个会把另一个的索引也删掉——
那个定时器就变成“active_ 里有、index_ 里没有”的僵尸：永远不触发，也永远不释放。
正确做法是先用 equal_range(expireMs) 拿到这个 key 的所有条目，再按 value（id）匹配，找到精确的那个用迭代器删除。
更优雅的替代是直接用 std::set<std::pair<int64_t, uint64_t>>，因为 pair 天然唯一，erase({time, id}) 就精确了。

3. handleExpired 里为什么要 Timer t = it->second 拷贝」：

因为回调里可能 cancel 自己。如果我直接写 it->second.cb()，在 cb 内部调 cancel(id) 就会 
active_.erase(it)，it 立刻悬空，回调返回后再访问 it->second 就是已释放内存上的读——UB。
先拷贝一份到栈上，回调怎么折腾 active_ 都不影响栈上这份。代价是一次 std::function 的拷贝。
之后重插前还要用 active_.find(id) 重新查一次，因为回调可能已经把自己删了，找不到就重插


# EventLoop 改动解析
改动一：EventLoop.h 加 include
改动二：加成员，位置在 poller_ 之后
改动三：初始化列表
改动四：runOnce() —— 核心就两行

执行顺序的时间轴
┌─ runOnce() ─────────────────────────────────────────────────────────┐
│                                                                     │
│  ① nextTimeoutMs()  →  epoll_wait(最多睡这么久)                      │
│                        ↑ 被 eventfd 叫醒 / 被 IO 事件唤醒 / 睡够      │
│                                                                     │
│  ② for activeChannels_: handleEvent()   ← IO 事件的优先级最高        │
│      · accept 新连接                                                 │
│      · read 数据 → 业务回调                                          │
│      · write 缓冲区                                                 │
│                                                                     │
│  ③ timerQueue_.handleExpired()          ← 时间到期                   │
│      · 踢掉超时连接                                                  │
│                                                                     │
│  ④ doPendingFunctors()                  ← 跨线程投递的任务（收尾）    │
│      · queueInLoop 进来的东西                                        │
│      · 定时器回调里 queueInLoop 的东西（本轮就能执行，不用再等）        │
│                                                                     │
└─────────────────────────────────────────────────────────────────────┘

为什么这个位置	理由
handleExpired 在 handleEvent 之后	
真实数据优先于超时。同一轮里客户端刚好发来数据、且超时定时器也到期，应该先处理数据

handleExpired 在 doPendingFunctors 之前	定时器回调里常写 queueInLoop([]{ ... }) 或 closeLater。不用白等一轮 epoll_wait（还得靠 eventfd 唤醒，多一次 syscall）

doPendingFunctors 永远在最后	
它可能销毁对象、关闭连接、改动 activeChannels_ 里的 Channel 状态。放最后，本轮的遍历都做完了，随便改

nextTimeoutMs() 在 poll 之前	它算的就是“这次 poll 该睡多久”。放别处没有意义

# timer_test.cpp
EventLoop 规定："谁构造我，谁就必须跑我的 loop()。"

┌──────────────────────────────────────────────────────────────────┐
│  main 线程 (loop 线程)                                            │
│                                                                  │
│  EventLoop loop;          ← threadId_ = 主线程                    │
│  TimerQueue tq(&loop);    ← assert: 主线程 ✅                     │
│  loop.loop():                                                    │
│    while (!quit_) {                                              │
│      runOnce():                                                  │
│        poll(nextTimeoutMs)         ← 睡,直到有事件/超时/被唤醒       │
│        for ch: handleEvent()       ← 包括 wakeupChannel          │
│        timeerQueue_.handleExpired() ← 内置定时器 (本测试不用)       │
│        doPendingFunctors():                                      │
│          执行 driver 投递的 tq.handleExpired()                     │
│          执行 checker 投递的 tq.addTimer(...)                     │
│    }                                                             │
└──────────────────────────────────────────────────────────────────┘
             ▲                              ▲
             │ runInLoop                    │ runInLoop
             │ (入队 + eventfd 唤醒)         │
    ┌────────┴────────┐            ┌────────┴────────┐
    │ driver 线程      │            │ checker 线程     │
    │                  │            │                  │
    │ while running:   │            │ case 1: addTimer │
    │   runInLoop(     │            │ case 2: 周期     │
    │     handleExpired│            │ case 3: cancel   │
    │   )              │            │ case 4: 顺序     │
    │   sleep 1ms      │            │ loop.quit()      │
    └──────────────────┘            └──────────────────┘

### 先看全景：为什么是"三线程"结构
主线程                          driver 线程                  checker 线程
   │                                │                            │
   │  EventLoop loop;               │                            │
   │  TimerQueue tq(&loop);         │                            │
   │                                │                            │
   │  loop.loop() ──阻塞在此─────────┼────────────────────────────┤
   │    │                           │                            │
   │    │ runOnce():                 │ 每 1ms 循环:               │ 跑四个 case:
   │    │  poll()                    │  runInLoop(tq.handle       │  runInLoop(addTimer)
   │    │  handleEvent()             │            Expired)        │  sleep 150/200ms
   │    │  timeerQueue_              │                            │  读 atomic
   │    │    .handleExpired() ◄──────┘                            │  loop.quit()
   │    │  doPendingFunctors()   ◄───────────────────────────────┘
   │    │
   │    └─ 反复循环，直到 quit_
   │
   └─ loop.loop() 返回

角色	干什么	为什么必须是它
主线程	构造 EventLoop + 跑 loop.loop()	EventLoop 约定「构造线程 == loop 线程」，两件事必须在同一个线程
driver 线程	每 1ms 投递 tq.handleExpired()	TimerQueue 不是内置 timeerQueue_，不会自动被 tick，必须有人"按时去看表"
checker 线程	注册定时器 + sleep + 断言	主线程已经死在 loop() 里动不了，得有个旁人来测

### ① 构造 —— 只在主线程动
EventLoop loop;         // 主线程构造 → loop 记下 "我是主线程造的"
TimerQueue tq(&loop);   // 也是主线程 → assert(loop_->isInLoopThread()) 通过

### ② driver —— 定时器的"心跳"
为什么需要 driver？ 因为 TimerQueue 到点后不会自己跳起来。
它只是把"哪个 id 该触发了"算出来，真正"触发"这件事得靠人调用 handleExpired()。

为什么用 runInLoop？因为 handleExpired() 内部有：
// assert(loop_->isInLoopThread() && "handleExpired 必须在 loop 线程调用");
runInLoop 的作用是：driver 线程只负责"下单"，真正的活交给 loop 线程做。

### ③ Case 1 —— 一次性定时器
t=0ms   checker: runInLoop(addTimer(cb, 100))
        → 主线程执行 tq.addTimer → index_ 里多了 (t+100, id=1)
t=100ms driver 的某一轮 tick: tq.handleExpired() 发现 (t+100) <= now
        → 执行 cb → fired1 = true
t=150ms checker 醒来: 读 fired1 → true ✅

为什么 sleep 150ms 而不是 100ms？ 要留余量。定时器可能是 105ms 才触发
（因为 driver 每 1ms 才看一眼，最坏有 1ms 误差 + 事件队列延迟）。150 = 100 + 50 余量，稳。

atomic<bool> 为什么必要？ fired1 = true 写在主线程，fired1.load() 读在 checker 线程。
没有 atomic 就是数据竞争，编译器可能缓存旧值、可能重排指令，结果不可预测。atomic 保证跨线程可见。

### ④ Case 2 —— 周期定时器
t=0ms    checker: addTimer(cb, 50, 50) → 首次 50ms 后触发,间隔 50ms
t=50ms   触发 #1, count=1, 重插到 t=100
t=100ms  触发 #2, count=2, 重插到 t=150
t=150ms  触发 #3, count=3, 重插到 t=200
t=200ms  checker 醒来, 读 count=3, cancel

为什么断言 >= 3 而不是 == 4？
边界处 t=200 那一轮可能刚到也可能没到
定时器精度还受 driver 1ms 抖动影响
用"下限"断言更稳：只要证明"确实在周期地跑"

为什么最后要 cancel？ 否则 ~TimerQueue 会发现残留，打印警告"析构时仍有 1 个未取消的定时器"。

为什么 id2 用 atomic？ addTimer 在主线程执行（通过 runInLoop），返回值 id2 = ... 
也是在主线程写的。checker 线程要读它，所以必须 atomic。

### ⑤ Case 3 —— 取消后不该触发
addTimer 和 cancel 是同一个 runInLoop 里连着的。

如果 cancel 实现有 bug（比如用了 index_.erase(expireMs) 而不是精确匹配 id），就会：
删掉 index_ 里的条目 ✅
但 active_ 里还留着 Timer → 变成"僵尸"
之后 handleExpired 从 index_ 看不到它 → 永远不触发 → 反而碰巧 PASS

这个 case 主要验证"cancel 之后真的不触发"。它测不出"僵尸定时器泄漏"。那个要靠 case 2 之后 ~TimerQueue 的残留警告来看。

### ⑥ Case 4 —— 顺序，但故意乱注册
t=0ms     三个定时器入表:
          index_ = { t+10 → id2, t+20 → id3, t+30 → id1 }
          (multimap 自动按时间排好)
          
t=10ms    handleExpired: 摘出 id2 → 执行 cb → o10 = ++seq = 1
t=20ms    handleExpired: 摘出 id3 → 执行 cb → o20 = ++seq = 2
t=30ms    handleExpired: 摘出 id1 → 执行 cb → o30 = ++seq = 3

注册顺序是 30 → 10 → 20，但期望触发顺序是 10 → 20 → 30。这就在证明：
TimerQueue 按 expireMs 排序触发，不依赖注册顺序。

seq 是什么？ 一个共享计数器，用 ++seq 记录"第几个触发"。
o10=1 意味着"10ms 那个第一个触发"。三个都对齐，就证明顺序对。

### ⑦ 收尾 —— 干净地退出
① checker 调 quit → loop_ 标记退出 → 主线程 runOnce 的 while 检查时退出
② 主线程 loop.loop() 返回
③ 主线程 checker.join() → 等 checker 线程彻底结束
④ 主线程 running=false → driver 下轮循环条件不成立
⑤ 主线程 driver.join() → 等 driver 结束
⑥ main 返回 → 析构顺序: tq → loop (逆序)


# 问题
Q1 为什么 nextTimeoutMs() 在"没有定时器"时返回 -1，而不是 0 或某个大数？返回 0 会怎样？

Q2 如果 1000 个连接每个都有一个 60 秒超时定时器，multimap 里就有 1000 个节点。每秒 handleExpired 要做什么操作？复杂度多少？和"每秒遍历 1000 个连接检查时间戳"相比，哪个好？在什么规模下会反过来？

Q3 时间轮（timing wheel）在这个场景下比 multimap 好在哪？为什么 muduo 用 timerfd 而不用 epoll_wait 的 timeout 参数？

Q4 你的定时器现在只在 loop 线程里 addTimer。如果从别的线程调 addTimer，会发生什么？需要加什么？

Q5 如果回调里执行了 sleep(2)，会影响其他定时器的精度吗？为什么？怎么修？