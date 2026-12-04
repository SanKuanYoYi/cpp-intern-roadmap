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