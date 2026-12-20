# 启动链
main 线程
├─ EventLoop loop;                       // 构造：threadId、poller_、TimerQueue、eventfd、wakeupChannel_
├─ TcpServer server(&loop, 8080, 4);     // 构造：socket()/bind()/listen()、threadPool_
├─ server.start();
│   ├─ threadPool_->start();
│   │    └─ 4 × EventLoopThread::startLoop()
│   │         ├─ 创建 std::thread → threadFunc()
│   │         │    ├─ EventLoop loop;     // 子线程自己的 sub loop
│   │         │    └─ loop.loop();        // 阻塞在子线程的 epoll_wait
│   │         └─ 主线程等到 loop_ 就绪后返回
│   ├─ acceptChannel_ = make_unique<Channel>(loop_, listenFd_);
│   ├─ acceptChannel_->setReadCallback([]{ handleAccept(); });   // 只登记，不执行
│   └─ acceptChannel_->enableReading();
│        └─ loop_->updateChannel() → poller_.update() → epoll_ctl(ADD)
└─ loop.loop();
     └─ runOnce() → poller_.poll(-1) → epoll_wait()

### 要点
1. EventLoop 不是一个，是每个线程一个。
2. acceptChannel_ 不是构造函数创建的，是 TcpServer::start() 里才创建的
   客户端连接时发生的是它的回调 handleAccept 被执行
3. TcpConnection 是 handleAccept 收到客户端之后才创建的，但启动阶段它还不存在
4. start() 不创建连接。
   start() 只做两件事：起线程池、创建 acceptChannel_ 并 enableReading()。
   客户端连上来后，base 线程的 handleAccept() 里 accept4 才拿到 fd、创建 TcpConnection
   连接是在 base 线程创建，再 ioLoop->runInLoop([raw]{ raw->start(); }) 交给 sub。


# 读链
epoll_wait 返回
→ EpollPoller::poll：把 revents_ 非 0 的 Channel 放进 active_
→ EventLoop::runOnce：遍历 active_，ch->handleEvent()
→ Channel::handleEvent：看 revents_
     └─ EPOLLIN → readCallback_()
→ TcpConnection::handleRead
     └─ while (true)
          in_.readFd(fd, &err)
          ├─ n > 0  → messageCallback_(this, in_)  // 可能多次
          ├─ n == 0 → handleClose(); return
          ├─ EAGAIN → break
          └─ 其他   → handleClose(); return
→ process_frames(in_, out_)
     ├─ 不够一帧 → return，字节留在 in_
     └─ 够一帧   → retrieve 后处理，继续循环

## 要点
1. events_：我关注什么。enableReading() 把 EPOLLIN 写进 events_，然后 epoll_ctl 告诉内核。
2. revents_：内核这次实际告诉我发生了什么。epoll_wait 返回后由 EpollPoller::poll 填进每个 Channel。
3. active_：这次 revents_ 非 0 的 Channel* 列表。
4. readFd 返回 0 不是“正好读完”，是对端关闭连接（FIN）
5. handleAccept 每来一个新连接，复制一份 messageCallback_ 。所以每个连接都能拿到同一个业务函数。


# 写回链
send(data)
 ├─ if (closed_) return
 ├─ out_.append(data)
 └─ tryFlush()
      while (out_.readableBytes() > 0)
        n = write(fd, out_.peek(), out_.readableBytes())
        ├─ n > 0        → out_.retrieve(n); continue
        ├─ n == 0       → enableWriting(); return   // 防御
        ├─ EAGAIN       → enableWriting(); return   // 数据留在 out_
        ├─ EINTR        → continue
        └─ 其他错误      → forceClose(); return
      循环结束（out_ 空）
        └─ if (isWriting()) disableWriting()

## 要点
1. append 保证数据不会丢，tryFlush 只负责尽力发。out_ 是“待发队列”，不是“已经发出去”。
   write 是非阻塞的，可能只写一部分，也可能直接 EAGAIN；
   send(data) 的 data 可能是临时对象，函数一返回就没了；
   先把全部数据复制进 out_（归连接所有），tryFlush 只负责“能发多少发多少”，没发完的下次接着发。
2. write：-1 && EAGAIN 说明内核发送缓冲区满了，一个字节都没写进去	
   out_ 里还有货，但内核暂时不收。要先订阅 EPOLLOUT，等内核能收了再调 handleWrite → tryFlush。


# 关闭链

## 要点
1. removeConnection() 是 handleClose() 里 ConnCloseCallback_(this) 的回调 
   handleClose() 运行在连接所属的 sub loop 线程
   直接 conns_.erase(fd)——那会让 io 线程去改 base 线程的 map。
2. loop_->queueInLoop([this, fd] { conns_.erase(fd); });
   这里的 loop_ 是 base loop。这个 lambda 最终在 base 线程的 doPendingFunctors() 里执行。
   conns_ 归 TcpServer 对象所有，但它的线程域只有 base loop。
3. 先摘 epoll，再关闭 fd


# 结构链

## 要点
1. TcpConnection/Channel/Buffer 不是“纯 sub 对象”，是 base 构造 → io 使用 → base 销毁。         
   EventLoopThread 则是跨边界对象。
2. 心跳在 base 线程遍历 conns_，会在 base 线程调 conn->send()，
   而 send() 会改 out_、可能 enableWriting() 改 Channel::events_——这些属于 io 线程
   base 线程只负责“挑连接”，对每个连接向它自己的 ioLoop->runInLoop(...) 投递发送任务
   或把心跳定时器直接挂在每个连接自己的 ioLoop 里。
3. 声明顺序 threadPool_ 在前、conns_ 在后，就是为了让 conns_ 先死
   如果 threadPool_ 先析构：子线程退出 → 子线程栈上的 EventLoop/EpollPoller 析构 → 
   然后 conns_ 析构 → ~TcpConnection → channel_.disableAll() → 访问已经销毁的 poller → UAF
4. 只有两处跨线程，而且都走 functor 投递。
   base → io：runInLoop(start)
   io → base：queueInLoop(erase)


# 卡片

<!-->
## 卡片：
- 现象：
- 我原来以为：
- 证据：
- 结论/修复：
- 还能怎么讲：
<-->

## 卡片：EPOLLET 丢失
- 现象：grep 找不到 epollet
- 我原来以为：封装 channel 和 epollpoller 之后用的是 et
- 证据：channel 里获取 events 没有加上 et，其他地方也没有
- 结论/修复：小实验证明 et/lt 不一样，EpollPoller::update 里 ev.events = ch->events() | EPOLLET
- 还能怎么讲：et 和 lt 的对比和搭配

## 卡片：跨线程 start 被 abort
- 现象：直接在 mianloop 的 tcpserver::handleaccept 调用连接的 channel::start 跨线程连接运行非法
- 我原来以为：跨线程连接无伤大雅
- 证据：被 ioloop 的 channel::update 添加检查逻辑 isinloopthread 检测到并 abort 
- 结论/修复：runinloop 检查逻辑 当前线程就是 loop 线程 → 直接执行；不是 → queueInLoop + wakeup
- 还能怎么讲：不同线程同时读写 events 和 revents 相互更新导致 ub

## 卡片：write 完成 ≠ 连接关闭
- 现象：tryFlush 末尾的 disableWriting() 改成 handleClose()，客户端收到第一条回显后连接断，第二条发不出去
- 我原来以为：out_ 写空 = 这次交互结束 = 可以关连接
- 证据：write 完成只说明 out_ 空了；连接关闭应该是 readFd 返回 0（FIN）或错误
- 结论/修复：写完 disableWriting() 退订 EPOLLOUT；关闭走 handleClose 链
- 还能怎么讲：写完成 / 读 0 是两条独立事件线
   
## 卡片：write 可能只写一部分
- 现象：一次 write 返回值小于 out_.readableBytes()，剩余数据还在 out_。
- 我原来以为：write 要么全写，要么失败。
- 证据：非阻塞 socket 的发送缓冲区有限，write 返回 n < 请求长度。
- 结论/修复：out_.retrieve(n) 后继续循环；EAGAIN 就 enableWriting() 等 EPOLLOUT；写空再 disableWriting()。
- 还能怎么讲：out_ 是待发队列，write 是“能搬多少搬多少”。

## 卡片：addTimer / cancel / reset 的时机 
TcpConnection 构造函数是在 base 线程里跑的（handleAccept 里 make_unique）。
如果在构造函数里 addTimer，TimerQueue::addTimer 的 assert(loop_->isInLoopThread()) 
会直接 abort。
正确位置是 TcpConnection::start() 里 addTimer

活动时（读到数据）→ cancel 旧定时器 + 重新 add，这是 reset。
过期时 → 不是 reset，是 forceClose() 关闭连接。

handleClose() 里要取消定时器，不是 wakeup

## 卡片：捕获 this 不是“天然安全”
TimerQueue::handleExpired 里 active_.find(id) 只能证明定时器还在，不能证明连接对象还活着。
如果连接已经析构、但定时器没 cancel，回调里的 this 就是悬空的。

安全的前提是：
所有正常关闭路径都经过 handleClose()，在 ioLoop 里先 cancelTimer，
再让 base 线程 conns_.erase 析构对象。
这样定时器一定先死，this 不会在析构后还被回调。

## 卡片：空闲连接 60 秒
- 现象：连接建立后无数据，到点自动关闭；每次读到数据都会重置。
- 我原来以为：定时器该挂在 TcpServer 上。
- 证据：日志 reset id=1..6；最后一帧后 5 秒触发 timeout。
- 结论/修复：TcpConnection 持 TimerId；start 时 add，读到数据 cancel+add，handleClose cancel；超时 forceClose。
- 还能怎么讲：定时器属于连接的生命周期，不属于 server；捕获 this 的安全前提是“close 一定先 cancel”。

## 卡片：“理论 4 倍”只是上限，实际受三件事压着
bench 和 server 同机 4 核：bench 自己也在抢 CPU，sub loop 是 runnable 但排不到核，不是“在 epoll_wait 里闲着”。
echo 是系统调用密集型：每帧至少 read + write 两次 syscall，内核网络栈的成本不会随线程数线性下降。
单连接只能吃一个 sub loop：如果压测是单连接，4 线程本来就不会提升；只有多连接且分散到多个 sub loop，才有并行度。

## 卡片：主从 Reactor 的真正收益
把“共享”变成“不共享”
一条连接固定在一个 loop/线程，连接内的 Buffer、Channel、closed_、读写状态都不需要锁；
跨线程只有两处：base→io 的 start、io→base 的 erase，都用 functor 投递。

代价：
单连接只能用一个核，热点连接会压死一个 sub loop。
round-robin 分配不看负载，可能不均。
收益是“无锁 + 可推理”，不是 QPS 线性扩展。

## 卡片：threadPool_->start() 在 acceptChannel_->enableReading() 之前
是为了防止 listenfd 先可读、handleAccept 里 getNextLoop() 时 loops_ 是空的，
退化成 baseLoop，所有连接又跑回 main 线程。

## 卡片：“写完 disableWriting 是因为会一直空转”——这是 LT 下的说法
ET，不会每轮都通知。更准确说：
退订 EPOLLOUT，告诉 epoll 我不再关心写事件，避免多余通知、状态干净；LT 下才会空转。

## 卡片：主线程每 10 秒遍历所有连接发心跳
心跳在 base 线程，conns_ 的删除也是排队回 base 的 doPendingFunctors，不会在遍历中间执行；map 本身安全。
真正坏的是：你在 base 线程拿 TcpConnection* 去调 conn->send()。
send() 会改 out_、可能 enableWriting() 改 Channel::events_——这些是 io 线程的私有状态。
加锁 conns_ 救不了；拷贝一份裸指针也救不了（对象可能已经死了）

修法：base 只负责点名；对每个连接 ioLoop->runInLoop([...]{ conn->send(heartbeat); })，
并用 weak_ptr/连接 id 保证生命周期；或者给每个连接在自己的 ioLoop 里挂 10 秒定时器。

## 卡片：handleClose 定时器回调捕获 this 的安全前提
如果 handleClose 不 cancel，连接析构后定时器才触发，回调里的 this 就是悬空的。
TimerQueue 里 active_.find(id) 只能证明定时器还在，不能证明对象还活着。

安全前提：handleClose 在 ioLoop 里先 cancelTimer，再让 base 的 conns_.erase 析构对象；
handleIdleTimeout 里先把 idleTimerId_ = 0 再 forceClose，避免重复 cancel。

## 卡片：TIME_WAIT 不可缩短	
2MSL 不可改；SO_REUSEADDR 只管 bind；tcp_tw_reuse 只对客户端

## 卡片：半包靠切包发现	
半包不会触发事件，靠定时器/心跳超时



# 模拟问题

## 所有技术题都按这四层答：
① 一句话结论     ← 先给答案，别铺垫
② 机制/流程      ← 它怎么工作的（3 句以内）
③ 你的选择+理由   ← 为什么这么做，有没有数据
④ 边界/坑        ← 这一步是区分度

## 设计题的万能框架（记住这四步）：
1. 谁触发、在哪个线程（定位）
2. 数据属于谁（生命周期）
3. 并发/顺序风险（竞态）
4. 失败模式（慢、满、死）


## 第一轮
### Q1 用三句话介绍你这个项目。不要提「学了什么」，只说「做了什么、达到什么」。
<!-->
自我介绍要回答三个问题——这是什么、解决什么问题、做到什么程度。而不是只说一遍"有什么零件"。
<-->
这是一个 C++17 写的 TCP 服务器，实现的是<主从 Reactor >架构：main loop 只负责 accept，把连接分给 4 个 IO 线程，每条连接的生命周期<固定在一个线程里>，所以<连接内部完全无锁>。 
业务上它是一个带长度前缀协议的 echo 服务，我主要做了三块：基于 epoll ET 的事件循环、自研的 Buffer 和切包逻辑、以及跨线程任务投递。 
规模大概 3000 行，压测< 200 并发连接 >下 7.3 万 QPS，4 线程 8.8 万。

### Q2 epoll 的 LT 和 ET 有什么区别？你的服务器用哪个？为什么？
LT 是默认模式，只要 fd 上还有数据，每次 epoll_wait 都会返回它，所以可以不读完。
ET 只在状态变化时通知一次——新数据到达才触发，没读完的旧数据不会再次通知，所以必须循环读到 EAGAIN。 
我用 ET，因为能显著减少 epoll_wait 的返回次数。我实测过同样的 1MB 传输，ET 是 3 次 wait，LT 是 267 次。 代价是代码必须严格循环。
我做过一个反面实验：故意只读一次就 break，结果 1MB 只收到 4096 字节——数据没丢，躺在内核接收缓冲区里，但对端不再发新数据的话，它就永远在那里不会通知。

### Q3 你的 Buffer 里 kCheapPrepend 是干什么的？为什么是 8 而不是 0？
kCheapPrepend 是"留出来的廉价前缀空间"。retrieve 只会移动 readerIndex，不回收内存；
当写空间不够、需要 memmove 时，ensureWritableBytes 会把数据搬到 begin() + 8 的位置，于是 readerIndex 前面永远有 8 字节空闲。 
这样要往数据前面塞 4 字节长度头时，直接写进这 8 字节就行，不用再搬一次内存。8 的选择是能放下常见小头部，又不浪费。

### Q4 客户端发来一个 4 字节长度字段 = 0xFFFFFFFF 的帧。从 read 到连接关闭，完整说一遍你的服务器会做什么。
handleRead 里循环 readFd 到 EAGAIN，然后调 process_frames。 
process_frames 先检查 readable >= 4，不够就返回 true 等更多数据；够了就按大端解出长度。  body 时就判断 len > 10MB，超了直接返回 false——不等 body。因为声明 4GB 的客户端要么是攻击要么是 bug。 
返回 false 后，handleRead 调 forceClose，走标准关闭链：disableAll 摘 epoll → closeCallback 通知 server → queueInLoop 延迟 erase → 析构里 close(fd)。 
全程不回任何数据，直接断开。

### Q5 现在要加一个功能：每秒给所有在线连接推送一条消息。你会怎么改？需要注意什么？
<!-->
这题是设计题，不是八股题。
<-->
首先定位：谁来遍历连接？conns_ 在 base loop，但连接属于各个 IO loop。 最直觉的做法是在 base loop 每秒遍历 conns_，对每个连接 conn->loop()->runInLoop([conn]{ conn->send(msg); })。
但这里有三个坑： 一是裸指针悬空——排队期间连接可能被关闭并 erase，闭包执行时就是 UAF。得用 shared_ptr/weak_ptr，或者保证关闭时从推送名单里摘掉。 
二是批量跨线程投递的开销——1000 个连接每秒就是 1000 次加锁 + 1000 次 eventfd 唤醒。 
三是遍历时不能删——虽然推送不改 conns_，但如果有连接在回调里关闭，erase 会等到 doPendingFunctors 才执行，这一轮是安全的。

更好的设计是每个 IO loop 自己维护一份连接列表：accept 时把连接注册到目标 loop 的列表里，关闭时移除，然后每个 loop 的 TimerQueue 各自挂一个 1 秒周期定时器，只遍历本 loop 的连接。 
这样零跨线程、零锁，代价是每个 loop 多一个容器。 
还要加一条：out_ 超过高水位线（比如 4MB）的连接跳过或直接断开，防止慢客户端把内存吃光。

## 空闲连接
### 1
定时器挂在 TcpConnection 还是 TcpServer？为什么？
### 2
什么时候 addTimer？什么时候 cancel + 重新 addTimer（reset）？读事件、写事件、连接关闭分别怎么处理？
### 3
TcpConnection 怎么拿到 TimerQueue？是给 EventLoop 加 runAfter / cancelTimer 门面，还是暴露 timerQueue()？
### 4
超时回调捕获 this 安全吗？如果连接先析构、定时器后触发，怎么防 UAF？
### 5
addTimer / cancel 在哪个线程执行？需要 runInLoop 吗？

## 压测
### 1
单线程 7.3 万 QPS、4 线程 8.8 万，为什么不是 4 倍？
### 2
文档说“bench 和 server 共享 4 核，sub loop 有 42% 时间拿不到 CPU”，这句话具体怎么解释这 20% 的提升？
### 3
如果 server 独占 2 核、bench 在另一台机器，为什么预期是 1.5–1.8 倍，而不是 4 倍？
### 4
主从 Reactor 的真正收益，如果不是 QPS，那是什么？
### 5
面试官问“你这个服务器 QPS 多少”，你怎么回答才不虚？

## 模拟
### 1
TcpServer::start() 里为什么 threadPool_->start() 必须在 acceptChannel_->enableReading() 之前？反过来会怎样？
### 2
conns_ 为什么不需要锁？如果加“主线程每 10 秒遍历所有连接发心跳”，会破坏哪个不变量？怎么修？
### 3
ET 模式下 handleRead 为什么必须循环读到 EAGAIN？如果只读一次，1MB 数据会发生什么？
### 4
tryFlush() 里 write 返回 EAGAIN，和返回一个小于 readableBytes() 的正数，分别怎么处理？写完为什么 disableWriting()？
### 5
空闲 60 秒定时器挂在 TcpConnection 还是 TcpServer？handleClose 里为什么要 cancel？捕获 this 的安全前提是什么？

## 线程
### 1 
EventLoopThread 的构造函数在哪个线程运行？EventLoop 为什么必须在 threadFunc() 里构造，不能在 EventLoopThread 的构造函数里构造？
### 2
startLoop() 为什么要用条件变量等 loop_ 非空？如果直接 return loop_ 会怎样？
### 3
startLoop() 返回后，子线程在做什么？主线程拿到的 EventLoop* 指向的对象在栈上还是堆上？它什么时候析构？
### 4
EventLoopThreadPool::getNextLoop() 为什么可以无锁做 next_++？如果从别的线程调会怎样？numThreads == 0 为什么必须退化成 baseLoop_？
### 5
EventLoopThread 析构时 loop->quit() 和 thread_.join() 的顺序为什么不能反？

## 读写
### 1
Buffer 的 readIndex_ / writeIndex_ 各表示什么？retrieve(n) 为什么只改 readIndex_，不把数据往前 memmove？
### 2
readFd 为什么用 readv 两块 iovec？为什么不直接 read 一次？vec[0] 和 vec[1] 分别是什么？
### 3
readFd 返回 >0、0、-1/EAGAIN 时，handleRead 分别怎么处理？
### 4
process_frames 里为什么先 in.peek() 读长度，之后还要 retrieve(4 + len)？如果先 retrieve(4) 再 peek() 会怎样？半包时剩在 in_ 的字节下次怎么继续？
### 5
Buffer 的 ensureWritableBytes / makeSpace 大概做什么？为什么预留 kCheapPrepend = 8？

## 封装
### 1
EpollPoller::update() 为什么先试 EPOLL_CTL_MOD，失败且 errno == ENOENT 才 EPOLL_CTL_ADD？如果先 ADD 会怎样？
### 2
epoll_event.data.ptr = ch 比 data.fd 省了什么？代价是什么（对象生命周期）？
### 3
Channel::handleEvent() 为什么顺序是 ERR → HUP → IN → OUT？为什么 ERR/HUP 要 return，IN 不 return，OUT 单独判断？
### 4
events_ == 0 时为什么直接 remove(ch)？如果直接 epoll_ctl(MOD, events=0) 会怎样？
### 5
EPOLLRDHUP 和 EPOLLPRI 为什么归到读回调？EPOLLERR/EPOLLHUP 为什么不用注册也会来？

## loop
### 1
runOnce() 顺序是 poll → handleEvent → handleExpired → doPendingFunctors。如果 doPendingFunctors 放到 handleEvent 之前会怎样？
### 2
为什么 handleExpired 必须在 handleEvent 之后？
### 3
nextTimeoutMs() 为什么必须在 poll() 之前算？它返回 -1 表示什么？
### 4
pendingFunctors_ 为什么要 swap 到临时 vector 再执行，而不是锁着执行？
### 5
active_ 为什么每轮 clear()？poll() 的 active 参数是复用还是新建？

## Timer
### 1
handleExpired() 为什么必须“两阶段”：先收集并 index_.erase，再执行回调？如果边遍历边执行会怎样？
### 2
cancel(id) 为什么是 active_.find(id) + index_.equal_range(expireMs) 按 id 匹配，而不是 index_.erase(expireMs)？
### 3
handleExpired 里为什么要 Timer t = it->second 先拷贝一份，而不是直接 it->second.cb()？
### 4
周期定时器重插时 base = max(nowMs(), t.expireMs) 的两个分支各是什么目的？
### 5
addTimer / cancel / handleExpired 为什么都 assert(loop_->isInLoopThread())？从别的线程调 addTimer 具体会坏在哪？
