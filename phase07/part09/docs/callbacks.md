# 回调表
| # | 回调成员 | 类型（定义） | 实际函数（定义） | set 处 | invoke 处 | 触发条件 | 线程域 |
|---|---|---|---|---|---|---|---|
| 1 | `acceptChannel_->readCallback_` | `EventCallback`（`Channel.h`） | `TcpServer::handleAccept`（`TcpServer.cpp`） | `TcpServer::start()` 里的 `setReadCallback([this]{ handleAccept(); })` | `Channel::handleEvent()` → `readCallback_()` | listen fd 上 `EPOLLIN`（新连接到达） | **base loop**（`acceptChannel_` 挂在 `loop_` 上） |
| 2 | conn 的 `channel_.readCallback_` | `EventCallback`（`Channel.h`） | `TcpConnection::handleRead`（`TcpConnection.cpp`） | `TcpConnection` 构造函数 `setReadCallback([this]{ handleRead(); })` | `Channel::handleEvent()` → `readCallback_()` | conn fd 上 `EPOLLIN｜EPOLLPRI｜EPOLLRDHUP` | **该 conn 的 ioLoop** |
| 3 | `wakeupChannel_->readCallback_` | `EventCallback`（`Channel.h`） | `EventLoop::handleWakeup`（`EventLoop.cpp`） | `EventLoop` 构造函数 `setReadCallback([this]{ handleWakeup(); })` | `Channel::handleEvent()` → `readCallback_()` | `eventfd` 上有 `EPOLLIN`（`wakeup()` 写过 1） | **所属 loop 自己** |
| 4 | conn 的 `channel_.writeCallback_` | `EventCallback`（`Channel.h`） | `TcpConnection::handleWrite`（`TcpConnection.cpp`） | `TcpConnection` 构造函数 `setWriteCallback([this]{ handleWrite(); })` | `Channel::handleEvent()` → `writeCallback_()` | conn fd 上 `EPOLLOUT`（之前 `tryFlush` 订了 EPOLLOUT） | 该 conn 的 ioLoop |
| 5 | conn 的 `channel_.closeCallback_` | `EventCallback`（`Channel.h`） | `TcpConnection::handleClose`（`TcpConnection.cpp`） | `TcpConnection` 构造函数 `setCloseCallback([this]{ handleClose(); })` | `Channel::handleEvent()` 里 `EPOLLHUP` 分支 → `closeCallback_()` | conn fd 上 `EPOLLHUP` | 该 conn 的 ioLoop |
| 6 | conn 的 `channel_.errorCallback_` | `EventCallback`（`Channel.h`） | `TcpConnection::handleError`（`TcpConnection.cpp`） | `TcpConnection` 构造函数 `setErrorCallback([this]{ handleError(); })` | `Channel::handleEvent()` 里 `EPOLLERR` 分支 → `errorCallback_()` | conn fd 上 `EPOLLERR` | 该 conn 的 ioLoop |
| 7 | `TcpConnection::messageCallback_` | `MessageCallback = std::function<void(TcpConnection*, Buffer&)>`（`TcpConnection.h`） | `process_frames`（`main_V14.cpp`） | `main` 的 `server.setMessageCallback(process_frames)` → 落进 `TcpServer::messageCallback_`；`TcpServer::handleAccept` 里 **拷贝** 到每个 `TcpConnection`：`raw->setMessageCallback(messageCallback_)` | `TcpConnection::handleRead()` 里 `messageCallback_(this, in_)` | 读循环里 `n > 0`（刚读到一批数据） | 该 conn 的 ioLoop |
| 8 | `TcpConnection::ConnCloseCallback_` | `ConnCloseCallback = std::function<void(TcpConnection*)>`（`TcpConnection.h`） | `TcpServer::removeConnection`（`TcpServer.cpp`） | `TcpServer::handleAccept` 里 `raw->setConnCloseCallback([this](TcpConnection* c){ removeConnection(c); })` | `TcpConnection::handleClose()` 里 `ConnCloseCallback_(this)` | 收到 FIN / `EPOLLHUP` / `forceClose()` | 该 conn 的 ioLoop（但内部 `queueInLoop` 把 erase 送回 base） |
| 9 | `TcpServer::connectionCallback_` | `ConnectionCallback = std::function<void(TcpConnection*)>`（`TcpServer.h`） | 无（本仓库 `main_V14.cpp` **没 set**，所以永远走不到 `if (connectionCallback_)`） | 预留：`server.setConnectionCallback(...)`（未用） | `TcpServer::handleAccept` 末尾 `if (connectionCallback_) connectionCallback_(raw);` | 每次 accept 成功 | **base loop** |
| 10 | idle `TimerCallback`（一次性） | `TimerCallback = std::function<void()>`（`TimerQueue.h`） | `TcpConnection::handleIdleTimeout`（`TcpConnection.cpp`） | `TcpConnection::refreshIdleTimer()` 里 `loop_->runAfter(60000, [this]{ handleIdleTimeout(); })` | `TimerQueue::handleExpired()` 里 `t.cb()` | 距上次 `refreshIdleTimer` 满 60s；`runOnce` 里 `poller_.poll` 返回到期数 | 该 conn 的 ioLoop |


# message 链
main()
  │  server.setMessageCallback(process_frames)      // ① 落进 TcpServer 的盒子
  ▼
TcpServer::messageCallback_                         [盒子 A：全进程 1 个]
  │
  │  在 handleAccept（base loop）里：
  │     raw->setMessageCallback(messageCallback_);  // ② 值拷贝，不是引用
  ▼
TcpConnection::messageCallback_  ×  N 个连接       [盒子 B_1 … B_N]
  │
  │  在 TcpConnection::handleRead（ioLoop）里：
  │     messageCallback_(this, in_);
  ▼
process_frames(conn, in_)   // 纯业务，跟 EventLoop 无关


# close 链
TcpConnection::handleClose()        (ioLoop 上，从 handleRead 里 n==0 或 EPOLLHUP 进)
  │
  ├── closed_ = true;                // 先封口，后续 send() 无效
  ├── cancelTimer(IdleTimerId_)      // 顺手把 idle 定时器摘了
  ├── channel_.disableAll()          // 先把 fd 从 epoll 摘掉
  │
  └── ConnCloseCallback_(this)       // 通知上层，不在自己内部 erase
        │
        ▼
TcpServer::removeConnection(conn)    (ioLoop 上跑这一帧)
  │  int fd = conn->fd();            // ① 先抄下 fd
  │  loop_->queueInLoop([this, fd] { conns_.erase(fd); });
  │  //            ↑ 目标线程是 base loop，不是当前 ioLoop
  ▼
base loop 下一轮 doPendingFunctors()
  │  conns_.erase(fd)                 // ② 真正 erase
  ▼
~TcpConnection()
  │  channel_.disableAll();           // 幂等
  │  close(fd);
  ▼
fd 彻底消失

