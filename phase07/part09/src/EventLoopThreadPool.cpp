#include "EventLoopThreadPool.h"
#include "EventLoop.h"
#include "EventLoopThread.h"

#include <cstddef>
#include <cstdio>
#include <memory>

EventLoopThreadPool::EventLoopThreadPool(EventLoop *baseLoop, int numThreads)
    : baseLoop_(baseLoop), numThreads_(numThreads) {}

EventLoopThreadPool::~EventLoopThreadPool() = default;

void EventLoopThreadPool::start() {
  // fprintf(stderr, "[pool] start() numThreads=%d\n", numThreads_);
  if (started_)
    return;
  started_ = true;
  if (numThreads_ <= 0) {
    loops_.push_back(baseLoop_);
    return;
  }

  loops_.reserve((size_t)numThreads_);
  threads_.reserve((size_t)numThreads_);

  for (int i = 0; i < numThreads_; i++) {
    // fprintf(stderr, "[pool] i=%d enter loop\n", i);
    auto t = std::make_unique<EventLoopThread>();
    // fprintf(stderr, "[pool] i=%d EventLoopThread constructed\n", i);
    EventLoop *l = t->startLoop();
    // fprintf(stderr, "[pool] i=%d startLoop returned %p\n", i, (void *)l);
    loops_.push_back(l);
    threads_.push_back(std::move(t));
    // fprintf(stderr, "[pool] i=%d done\n", i);
  }
}

// 只在 base loop 线程调用（唯一调用点：TcpServer::handleAccept）
// 因此 next_ 不需要加锁——这是「单写者」保证，不是天生线程安全。
EventLoop *EventLoopThreadPool::getNextLoop() {
  if (loops_.empty()) // ① 没 start 过，兜底
    return baseLoop_;
  EventLoop *loop = loops_[next_];
  next_ = (next_ + 1) % loops_.size(); // 环形递增
  return loop;
}