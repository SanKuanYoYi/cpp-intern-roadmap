#include "TimerQueue.h"
#include "EventLoop.h"

#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <limits>
#include <sys/types.h>
#include <vector>

// ───────────────────────────── 构造 / 析构 ─────────────────────────────
TimerQueue::TimerQueue(EventLoop *loop) : loop_(loop) {
  assert(loop_ != nullptr && "TimerQueue 必须绑定一个 EventLoop");
}

TimerQueue::~TimerQueue() {
  // 正常情况下，EventLoop 析构之前所有 TcpConnection 都该已销毁，
  // 并把它们自己的定时器 cancel 干净。
  //
  // 这里【绝不主动执行残留回调】：它们捕获的很可能是已析构对象的裸指针，
  // 跑一下就是 UAF。只把两个容器交回编译器自动析构（释放内存，不调 cb）。
  if (!active_.empty()) {
    std::fprintf(stderr,
                 "[TimerQueue] 析构时仍有 %zu 个未取消的定时器（已静默丢弃）\n",
                 active_.size());
  }
}

// ───────────────────────────── 时间源 ─────────────────────────────
int64_t TimerQueue::nowMs() const {
  // 必须用 steady_clock：单调递增，不受 NTP 校准 / 用户改系统时间影响。
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// ───────────────────────────── 注册 ─────────────────────────────
uint64_t TimerQueue::addTimer(TimerCallback cb, int64_t delayMs,
                              int64_t intervalMs) {
  // 线程约束：TimerQueue 的所有成员容器（multimap / unordered_map）都没有锁，
  // 必须只在 EventLoop 所属线程访问 —— T14 不变量 #3 的延伸。
  assert(loop_->isInLoopThread() &&
         "TimerQueue::addTimer 必须在 EventLoop 所属线程调用");

  if (delayMs < 0)
    delayMs = 0; // 负延迟按"立刻到期"处理，不报错
  if (intervalMs < 0)
    intervalMs = 0; // 0 = 一次性

  const uint64_t id = nextId_;
  nextId_++; // 0 永久保留为"无效句柄"哨兵
  const int64_t expireMs = nowMs() + delayMs;

  // 先写存储，再写索引（与 cancel / handleExpired 的方向保持一致：
  // 任何时候"索引里有、存储里没有"都是更危险的状态）
  // emplace: 再 pos 处插入
  active_.emplace(id, Timer{expireMs, intervalMs, id, std::move(cb)});
  try {
    index_.emplace(expireMs, id);
  } catch (...) {
    active_.erase(id); // 索引分配失败 → 回滚存储，保持两容器一致
    throw;
  }

  return id;
}

// ───────────────────────────── 取消 ─────────────────────────────
void TimerQueue::cancel(uint64_t id) {
  if (id == 0)
    return; // 哨兵：调用方"没有定时器"时的安全写法
  assert(loop_->isInLoopThread() &&
         "TimerQueue::cancel 必须在 EventLoop 所属线程调用");

  auto it = active_.find(id);
  if (it == active_.end())
    return; // 幂等：cancel 两次、cancel 已触发过的，都不报错

  // ★★ 关键：绝对不能用 index_.erase(expireMs)！★★
  // multimap::erase(key) 是按 key
  // 删除，会把这个时间点上的【所有】定时器全删掉。
  // 两个连接同时超时（或同毫秒调两个 addTimer）时就会误删别人的索引，
  // 造出"active_ 里有、index_ 里没有"的僵尸定时器：永不触发、永不释放。
  //
  // 正确做法：equal_range 拿到这个 key 的所有条目，按 value（id）精确匹配，
  // 用【迭代器】删除单个元素。
  auto range = index_.equal_range(it->second.expireMs);
  for (auto i = range.first; i != range.second; i++) {
    if (i->second == id) {
      index_.erase(i); // 按迭代器删，只删这一个
      break;
    }
  }

  // 如果这条索引已经被 handleExpired 摘走了（回调执行中 cancel 自己），
  // 上面的循环一次都不会命中 —— 这正是我们想要的幂等行为。
  active_.erase(it);
}

// ───────────────────────────── 查询 ─────────────────────────────
int TimerQueue::nextTimeoutMs() const {
  assert(loop_->isInLoopThread() &&
         "TimerQueue::cancel 必须在 EventLoop 所属线程调用");

  if (index_.empty())
    return -1; // 没有定时器 → epoll_wait 无限阻塞（与 T15 行为一致）

  const int64_t diff = index_.begin()->first - nowMs();
  if (diff < 0)
    return 0; // 已经过期 → 立刻醒

  // 防止 int64 → int 窄化溢出：
  // 若 delay 超过约 24.8 天，diff > INT_MAX，直接 static_cast 会截成负数，
  // 传给 epoll_wait 后被当成 -1（无限阻塞），定时器永远不会触发。
  // clamp 到 INT_MAX 是安全的：睡满 24 天自然醒，再重新算一次，不会漏。
  constexpr int64_t kIntMax = std::numeric_limits<int>::max();
  return static_cast<int>(diff > kIntMax ? kIntMax : diff);
}

// ───────────────────────────── 到期处理 ─────────────────────────────
void TimerQueue::handleExpired() {
  assert(loop_->isInLoopThread() &&
         "TimerQueue::handleExpired 必须在 EventLoop 所属线程调用");

  const int64_t now = nowMs();

  // ── 第一阶段：只摘索引，一行用户代码都不跑 ──
  // 必须两阶段。如果边遍历边执行回调，回调里的 addTimer 会往 index_ 里插节点：
  //   · 红黑树旋转 → 迭代器失效
  //   · 新插入的 key 可能 <= now → 本轮被继续收集 → 甚至死循环
  std::vector<uint64_t> expired;
  for (auto it = index_.begin(); it != index_.end() && it->first <= now;) {
    expired.push_back(it->second);
    it = index_.erase(it); // C++11 起 erase(iterator) 返回下一个迭代器
  }
  if (expired.empty())
    return; // 热路径：绝大多数轮次没有到期定时器，直接返回

  // ── 第二阶段：执行回调 ──
  for (const uint64_t id : expired) {
    auto it = active_.find(id);
    if (it == active_.end())
      continue; // 被更早的回调 cancel 掉了

    // ★ 必须拷贝到栈上 ★
    // 回调里可能调用 cancel(id) → active_.erase(it) → it 立刻悬空。
    // 直接写 it->second.cb() 就是"回调返回后在已释放内存上读"。
    const Timer t = it->second;

    try {
      t.cb();
    } catch (const std::exception &e) {
      // 不让一个业务回调炸掉整个 EventLoop。
      // 注意：吞异常后必须继续走下面的重插逻辑，否则周期定时器会静默消失。
      std::fprintf(stderr, "[TimerQueue] timer id=%llu callback threw: %s\n",
                   static_cast<unsigned long long>(id), e.what());
    } catch (...) {
      std::fprintf(stderr,
                   "[TimerQueue] timer id=%llu callback threw (unknown)\n",
                   static_cast<unsigned long long>(id));
    }

    if (t.intervalMs <= 0) {
      active_.erase(id); // 一次性：销毁。若回调里已 cancel，这里是空操作
      continue;
    }

    // ── 周期定时器：重新入表 ──
    auto cur = active_.find(id);
    if (cur == active_.end())
      continue; // 回调里把自己 cancel 了

    // base = max(当前时间, 原定到期时间)：
    //   · 没迟到  → 取原定时间 → 长期运行不会累积漂移（固定频率）
    //   · 迟到了  → 取当前时间 → 不会堆积成一堆立刻到期的任务（防 busy-loop）
    // 教程里用的是函数开头那个 now + interval：回调耗时 > interval 时会退化成
    // 每轮 loop 都触发一次。这里改成现场重取时间，两种情况都对。
    const int64_t base = std::max(nowMs(), t.expireMs);
    cur->second.expireMs = base + t.intervalMs;
    index_.emplace(cur->second.expireMs, id); // 先改存储，再用新值建索引
  }
}

// 配合 timer_test.cpp
uint64_t EventLoop::runAfter(int64_t delayMs, TimerCallback cb) {
  if (isInLoopThread()) {
    return timerQueue_.addTimer(std::move(cb), delayMs, 0);
  }
  // 跨线程：投递到 loop 线程再注册。
  // 注意 id 无法同步返回给调用方 —— 这正是"addTimer 不适合跨线程"的根源。
  // 跨线程场景应约定：id 由 loop 线程内的回调自己保存。
  queueInLoop([this, delayMs, cb = std::move(cb)]() mutable {
    timerQueue_.addTimer(std::move(cb), delayMs, 0);
  });
  return 0; // 0 = "我帮你投递了，但 id 拿不到"
}