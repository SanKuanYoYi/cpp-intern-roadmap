主从 Reactor 高性能 TCP 服务器
C++17 / epoll(ET) / 主从 Reactor / 多 IO 线程 / 定时器 —— 从裸 socket 手写实现，不依赖任何网络库。

架构
main thread (base loop)
  EventLoop baseLoop
    ├─ EpollPoller
    ├─ TimerQueue
    └─ wakeupChannel_ (eventfd)
  TcpServer
    ├─ listenFd_ / acceptChannel_ → handleAccept
    ├─ conns_ (map<int, unique_ptr<TcpConnection>>)
    └─ EventLoopThreadPool
         ├─ EventLoopThread #0 → 子线程 EventLoop (subLoop 0)
         │    ├─ EpollPoller
         │    ├─ TimerQueue
         │    └─ wakeupChannel_ (eventfd)
         ├─ EventLoopThread #1 → 子线程 EventLoop (subLoop 1)
         └─ ...

base → io : ioLoop->runInLoop([raw]{ raw->start(); })
io → base : loop_->queueInLoop([this, fd]{ conns_.erase(fd); })


一条连接的一生
对于一个连接，mainLoop accept 之后，handleAccept 创建 TcpConnection 实体并绑定回调，再跨线程投递给 subLoop。

subLoop 响应 TcpConnection::start()：enableReading 更新读事件，并挂 60 秒空闲定时器；每读到数据就 cancel 并重新 add 定时器；超时 forceClose；handleClose 里 cancel 定时器。

然后进入 handleRead 读回调处理，循环读，交给 messageCallback_ 指向的 process_frames 处理；打包完再 send：先放到 out 里，后 tryFlush 发，循环写出。

之后如果出错/FIN 就 forceClose 关闭连接，调用关闭回调 removeConnection 登记到队列，一轮结束后执行关闭链。

快速开始
依赖：Linux（epoll）、g++ ≥ 9（C++17）、CMake ≥ 3.10

git clone <your-repo> && cd cpp-intern-roadmap/phase07/part09

cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j

./build/server 8080 4

printf '\x00\x00\x00\x04ping' | nc 127.0.0.1 8080 | xxd
#00000004 70696e67


python3 test/frame_client.py # 协议功能测试（4 个 case）
g++ -O2 -std=c++17 -pthread test/bench.cpp -o build/bench
./build/bench 127.0.0.1 8080 200 10 # 200 连接压 10 秒

关键设计与踩坑
曾遇到过以为开的是 ET 模式，从封装了 Channel 和 EpollPoller 之后忘了修改。在 EpollPoller::update() 里补上 EPOLLET：ev.events = ch->events() | EPOLLET;。

ET 下一次 EPOLLIN 只产生一个边沿，handleRead 必须循环读到 EAGAIN；只读一次，剩余数据没有新边沿，会永远卡在内核缓冲区。

runInLoop 判断当前线程是不是这个 loop 的线程：是就直接执行，不是就 queueInLoop 排队并唤醒。关闭逻辑都排队等到一轮结束后再统一销毁避免 uaf。TcpConnection 持有 TimerId，用 TimerQueue 做 60 秒空闲超时

压测
单线程 200 并发连接下有 7.3 万 QPS，扩展至四线程有 8.8 万 QPS，提升 20%+。sub loop 有 42% 时间拿不到 CPU；单连接只能吃一个 sub loop。

主要受到压测端和服务器端同机、IO 读/写系统调用开销、负载可能不均匀等影响；
主从 Reactor 的主要收益是"把共享变成不共享"：连接固定线程后，连接内无锁。

已知边界 / TODO
仅支持 Linux epoll；没有跨平台。

协议只有长度前缀 echo；没有 HTTP / TLS。

单连接只能用一个 sub loop；round-robin 不看负载，热点连接会压满一个核。

定时器用 multimap，O(log n)；连接数极大时可考虑时间轮。

压测是 bench 与 server 同机 4 核，数字不能直接横向比较。

正常 close 路径是安全的，但 server shutdown 时 conns_ 在 base 线程批量析构、定时器可能还挂着——要彻底安全需要 weak_ptr 或保证先 close 再析构。