#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <unordered_map>

class EventLoop;

using TimerCallback = std::function<void()>;

class TimerQueue {
public:
  explicit TimerQueue(EventLoop *loop);
  ~TimerQueue();

  TimerQueue(const TimerQueue &) = delete;
  TimerQueue &operator=(const TimerQueue &) = delete;

  // delayMs: 多少毫秒后触发；intervalMs > 0 表示周期定时器
  // 返回 id，用于 cancel
  uint64_t addTimer(TimerCallback cb, int64_t delatMs, int64_t intervalMs = 0);
  void cancel(uint64_t id);

  // 给 epoll_wait 用：距离下一个到期还有多少毫秒；没有定时器返回 -1
  int nextTimeoutMs() const;

  // 由 EventLoop::runOnce 在 poll 之后调用
  void handleExpired();

private:
  struct Timer {
    int64_t expireMs;   // steady_clock 毫秒时间戳
    int64_t intervalMs; // 0 = 一次性
    uint64_t id;
    TimerCallback cb;
  };

  int64_t nowMs() const;

  EventLoop *loop_;
  uint64_t nextId_ = 1;
  std::multimap<int64_t, uint64_t> index_;     // expireMs -> id，按时间有序
  std::unordered_map<uint64_t, Timer> active_; // id -> Timer
};