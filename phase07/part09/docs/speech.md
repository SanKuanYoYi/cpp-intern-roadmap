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