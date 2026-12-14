# 主从 Reactor 高性能 TCP 服务器

C++17 / epoll(ET) / 主从 Reactor / 多 IO 线程 / 定时器 —— 从裸 socket 手写实现，不依赖任何网络库。

- 200 并发连接 **8.8 万 QPS**，平均往返延迟 **2.28 ms**（单机 loopback，见 [压测报告](docs/bench.md)）
- ET 模式循环读到 `EAGAIN`，1MB 数据零丢失；4 字节长度前缀协议，完整处理半包/粘包
- 主从 Reactor：连接固定归属一个 IO 线程，**连接内部路径零锁**，跨线程只投递 functor

## 特性

| 模块 | 实现要点 |
|---|---|
| **IO 多路复用** | `epoll` **ET 模式** + 非阻塞 fd，`EPOLLIN / EPOLLOUT / EPOLLRDHUP` 全事件覆盖 |
| **Reactor 分层** | `EventLoop` → `Poller(epoll)` → `Channel(fd + 回调)`，事件回调与 fd 解耦 |
| **主从多线程** | `EventLoopThreadPool`，N 个 IO 线程，accept 后 round-robin 分配，**固定归属** |
| **Buffer** | 读写双指针 + `prepend` 预留，读时一次 `readv` 利用栈上备用区，减少扩容 |
| **协议** | 4 字节大端长度前缀，处理半包/粘包，超长帧直接断连 |
| **写缓冲** | 写不完挂 `EPOLLOUT`，缓冲区排空后立刻 `disableWriting`（避免 LT 抖动） |
| **跨线程投递** | `eventfd` 门铃 + `queueInLoop`；`runInLoop` 自动分流（同线程同步 / 跨线程异步） |
| **连接生命周期** | `shared_ptr<TcpConnection>` + `weak_ptr` 回指，回调持有期间对象不会被销毁 |
| **定时器** | `multimap` 时间有序索引 + `unordered_map` id 索引，支持任意延迟 / 周期 / 精确取消 |
| **RAII** | fd、epoll 注册、线程 join 全部自动管理，无手工 `close` 路径 |

## 架构

```
                          ┌──────────────────────────────┐
                          │         main thread          │
                          │  EventLoop (baseLoop)        │
                          │   ├─ epoll_wait              │
                          │   ├─ Acceptor (listen fd)    │
                          │   └─ EventLoopThreadPool     │
                          └───────────┬──────────────────┘
                                      │ accept() + round-robin
          ┌──────────────┬────────────┴───────────┬──────────────┐
          ▼              ▼                        ▼              ▼
    ┌───────────┐  ┌───────────┐            ┌───────────┐  ┌───────────┐
    │ IO loop 1 │  │ IO loop 2 │    ...     │ IO loop 3 │  │ IO loop 4 │
    │ epoll_wait│  │ epoll_wait│            │ epoll_wait│  │ epoll_wait│
    ├───────────┤  ├───────────┤            ├───────────┤  ├───────────┤
    │ TcpConn×k │  │ TcpConn×k │            │ TcpConn×k │  │ TcpConn×k │
    └───────────┘  └───────────┘            └───────────┘  └───────────┘
          ▲              ▲                        ▲              ▲
          └──────────────┴── queueInLoop ─────────┴──────────────┘
                     (eventfd 唤醒，只投 functor，不投对象指针)
```

单条连接内部（全程无锁）：

```
 fd ──► Channel ──► epoll(ET)
          │  events = EPOLLIN | EPOLLOUT | EPOLLRDHUP
          └─ handleEvent()
               ├─ EPOLLIN   ──► Buffer::readFd ──► 按 4B 长度切包 ──► 业务回调
               ├─ EPOLLOUT  ──► Buffer::writeFd（排空后 disableWriting）
               └─ EPOLLRDHUP/ERR ──► handleClose
 写入：send() → out 为空 ? 直接 ::write : 追加到 out
        写不完 → enableWriting() → 等 EPOLLOUT
```

## 快速开始

依赖：Linux（epoll）、g++ ≥ 9（C++17）、CMake ≥ 3.10

```bash
git clone <your-repo> && cd cpp-intern-roadmap/phase07/part09

cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j

ulimit -n 4096                 # ⚠️ 必须在跑 server 的这个终端里设
./build/server 8080 4          # 端口 8080，4 个 IO 线程（0 = 退化单线程）
```

另开终端：

```bash
python3 test/frame_client.py   # 协议功能测试（4 个 case）
g++ -O2 -std=c++17 -pthread test/bench.cpp -o build/bench
./build/bench 127.0.0.1 8080 200 10    # 200 连接压 10 秒
```

```bash
printf '\x00\x00\x00\x04ping' | nc 127.0.0.1 8080 | xxd
# 期望：00000004 70696e67
```

## 压测

机器：`<CPU 型号>` / `<核数>` 逻辑核 / `<内存>` / WSL2 / loopback（bench 与服务端同机）

| 场景 | 连接数 | IO 线程 | QPS | 平均延迟 | 服务端 CPU |
|---|---|---|---|---|---|
| 单连接串行 | 1 | 0 | **61,103** | **16.4 μs** | — |
| 并发 echo | 200 | 0（退化单线程） | **72,930** | 2.74 ms | 99–100%（sys 78–83%，usr 18–21%） |
| 并发 echo | 200 | 4 | **87,713** | 2.28 ms | 124–131%（base 0%，sub 30–34%） |

- 延迟由 Little's Law 反推：`W = 200 / QPS`
- **80% CPU 耗在内核态** → 瓶颈是 syscall 与协议栈拷贝，不是业务代码
- 1 → 4 线程仅提升 20% → 单机内核协议栈与核数是上限

完整方法论与判读见 [docs/bench.md](docs/bench.md)。

## 目录结构

```
phase07/
├── CMakeLists.txt
├── src/
│   ├── EventLoop.{h,cpp}          # 事件循环：epoll_wait + 定时器 + 跨线程任务
│   ├── EventLoopThread.{h,cpp}    # 一线程一 EventLoop，条件变量等待就绪
│   ├── EventLoopThreadPool.{h,cpp}# 主从 Reactor 的线程池，round-robin 分配
│   ├── Poller.{h,cpp}（Epoll）    # epoll 封装：add/mod/del + ET 注册
│   ├── Channel.{h,cpp}            # fd + 关注事件 + 回调，封装 epoll_ctl
│   ├── Buffer.{h,cpp}             # 读写双指针 + readv 栈上备用区
│   ├── TcpConnection.{h,cpp}      # 连接状态机 + 收发 + 写缓冲 + shared_from_this
│   ├── TcpServer.{h,cpp}          # Acceptor + 连接表 + 线程池调度
│   ├── TimerQueue.{h,cpp}         # multimap 定时器
│   └── main.cpp                   # 入口：SIGPIPE 忽略 + 启动
├── test/
│   ├── frame_client.py            # 协议功能测试（正常/半包/粘包/超长帧）
│   ├── buffer_test.cpp            # Buffer 单元测试
│   ├── eventloop_thread_test.cpp  # 跨线程投递验证
│   ├── timer_test.cpp             # 定时器单元测试（一次性/周期/取消/顺序/同毫秒）
│   ├── bench.cpp                  # 压测客户端
│   └── thread_spread.py           # 验证连接在各 IO 线程上的分布
└── docs/
    └── bench.md                   # 压测报告
```

## 设计取舍

| 决策 | 理由 |
|---|---|
| **epoll ET 而非 LT** | 减少重复事件通知；代价是必须读到 `EAGAIN`、必须自己管写缓冲 |
| **连接固定归属 IO 线程** | 用“固定归属”换掉“加锁”：连接内部零锁，跨线程只投 functor |
| **`multimap` 而非堆** | 需要精确取消（连接关闭要撤定时器），堆删不掉中间元素 |
| **`eventfd` 而非 pipe** | 8 字节计数器天然合并多次唤醒，一个 fd 即可 |
| **`shared_ptr` + `weak_ptr`** | 回调执行期间连接不会自我销毁，从根本上消除 UAF |


## 已知边界 / TODO 
- 仅支持 Linux epoll；没有跨平台。
- 协议只有长度前缀 echo；没有 HTTP / TLS。
- 单连接只能用一个 sub loop；round-robin 不看负载，热点连接会压满一个核。
- 定时器用 multimap，O(log n)；连接数极大时可考虑时间轮。
- 压测是 bench 与 server 同机 4 核，数字不能直接横向比较。
- 正常 close 路径是安全的，但 server shutdown 时 conns_ 在 base 线程批量析构、定时器可能还挂着——要彻底安全需要 weak_ptr 或保证先 close 再析构。