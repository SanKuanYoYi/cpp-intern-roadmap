# 参考

【0:00 – 0:30】是什么（30 秒）
“这是我用 C++17 从裸 socket 一路写起来的一个 TCP 服务器。
架构是主从 Reactor：一个 main 线程专门 accept，N 个 IO 线程各自跑一个 epoll_wait，连接按 round-robin 分给 IO 线程，之后这条连接的所有事件都只在它那一个线程里处理。
全程 epoll ET 模式 + 非阻塞 IO，没有用任何网络库。”

（停 1 秒。让面试官消化“主从 Reactor”这个词。）

【0:30 – 1:30】数据怎么走（60 秒）
“一条连接进来：main 线程 accept 拿到 fd，从线程池里 getNextLoop 拿一个 IO 线程，然后把 start() 通过 runInLoop 投递到那个线程——是投递 functor，不是直接操作对象。因为 epoll_ctl(ADD) 一完成，fd 随时可能触发事件，如果 base 线程还在写 Channel 的成员，就和 IO 线程抢了。

之后数据到了：epoll_wait 返回，Channel::handleEvent 分发到 handleRead，读进 Buffer——ET 模式下必须循环读到 EAGAIN。然后按 4 字节大端长度前缀切包，处理半包粘包，凑够一帧就调业务回调。

写回的时候，如果 out 缓冲区是空的，能直接写就直写；写不完就挂 EPOLLOUT，等下次可写再继续。排空之后立刻 disableWriting，否则水平触发会一直通知你。”

（这段是本项目的核心，语速可以稍快，但“投递 functor 不投对象指针”和“循环读到 EAGAIN”这两个词必须清楚。）

【1:30 – 2:30】三个我踩过的坑（60 秒）
“三个我觉得值得说的：

第一，ET 模式必须读干净。 我做过实验：把读循环注释掉，发 1MB 数据，服务端只收到 4096 字节就不动了——因为 ET 只在状态变化时通知一次，你不读干净，剩下的数据永远不会再通知你。

第二，连接不能在回调里立刻删。 我最早是直接在 handleClose 里 delete this，结果回调栈帧回到上层还要访问成员，直接 UAF。后来改成 shared_ptr + weak_ptr：回调里先拿到 shared_ptr 保命，删除只是从连接表摘掉，对象等最后一个 shared_ptr 释放才真正析构。

第三，跨线程唤醒。 我用 eventfd 做门铃，queueInLoop 投递任务后写 8 字节。我试过注释掉这次写——任务永远不执行，因为 epoll_wait 正阻塞着，没有任何事件能叫醒它。用 eventfd 而不是 pipe，是因为它就是个计数器，多次写会合并成一次读，不会像 pipe 那样写满。”

（“我做过实验”“我试过注释掉”—— 这两句是重点，说的时候加重语气。）

【2:30 – 3:00】数据 + 反思（30 秒）
“压测数据：200 并发连接、单线程 7.3 万 QPS、平均延迟 2.7 毫秒；扩到 4 个 IO 线程是 8.8 万 QPS。

有意思的是只涨了 20%。我用 pidstat -u -t 看每个线程：base 线程 CPU 是 0%——说明 accept 早就完成了，round-robin 分配是生效的；而四个 IO 线程各 30% 左右、%wait 有 40% 多。

更关键的是 80% 的 CPU 耗在内核态。所以瓶颈不是我的代码——是 read/write 的 syscall 次数和协议栈拷贝。这也是我下一步想优化的方向：io_uring，或者 SO_REUSEPORT 多进程。”

（结束。不要加“大概就是这样”。停住，等提问。）

# 顺讲稿

这是一个 C++17 高性能主从 Reactor 服务器。
有一个 mainLoop，负责 accept 和分配连接；有多个 subLoop，负责连接的 IO 业务。
每个连接固定在一个 loop/线程内，连接内无锁；
跨线程只需要 main 向 io 投递 start、io 向 main 投递 erase 两处 functor。

读数据采用 EPOLLET 边缘触发模式：同一批数据只产生一次边沿通知，不是“一辈子只通知一次”，
所以一次 EPOLLIN 里必须循环读到 EAGAIN，把数据读干净。
协议采用长度前缀：数据帧中先说明帧长度 len，并检查非法长度、半包/粘包情况，再对照 len 收 body 主体。
Buffer 使用读写指针，并带栈区备用读等设计。

服务器启动后，mainLoop 先构造 EventLoop 和 TcpServer，完成各自构造函数。
TcpServer 构造时创建 listenFd_ 和 threadPool_ 对象；
随后调用 server.start()，其中 threadPool_->start() 才真正创建 N 个 EventLoopThread 并起线程，各 subLoop 开始 loop 阻塞等待事件。
之后 TcpServer 创建 acceptChannel、绑定回调并 enableReading，最后 mainLoop 调用 loop() 开始处理事件。

对于一个连接，mainLoop accept 之后，handleAccept 创建 TcpConnection 实体并绑定回调，再跨线程投递给 subLoop。
subLoop 响应 TcpConnection::start()：enableReading 更新读事件，并挂 60 秒空闲定时器；
每读到数据就 cancel 并重新 add 定时器；超时 forceClose；handleClose 里 cancel 定时器。
然后进入 handleRead 读回调处理，循环读，交给同一指向的 processFrames 处理；打包完再 send：先放到 out 里，后 tryFlush 发，循环写出。
之后如果出错/FIN 就 forceClose 关闭连接，调用关闭回调 removeConnection 登记到队列，一轮结束后执行关闭链。

曾遇到过以为开的是 ET 模式，结果从封装了 Channel 和 TcpConnection 之后忘了修改；
grep 找不到之后证实，然后进行了 ET/LT 下的循环读/非循环读，理解了两者的逻辑和区别，
最后在 EpollPoller::update() 里补上 EPOLLET：
// ev.events = ch->events() | EPOLLET;
不是在“获取连接的事件时”补，而是在 EpollPoller::update() 设置事件时补。

单线程 200 并发连接下有 7.3 万 QPS，扩展至四线程有 8.8 万 QPS，提升 20%+。
主要受到压测端和服务器端同机、IO 读/写系统调用开销、负载可能不均匀等影响；
sub loop 有 42% 时间拿不到 CPU；单连接只能吃一个 sub loop，所以 4 线程对单连接没有帮助。
主从 Reactor 的主要收益是把不共享逻辑隔离，连接内无锁，生命周期和职责区域清晰。