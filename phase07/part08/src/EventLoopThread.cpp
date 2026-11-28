#include "EventLoopThread.h"
#include "EventLoop.h"
#include <cstdio>
#include <mutex>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>

EventLoopThread::EventLoopThread() = default;

EventLoopThread::~EventLoopThread() {
  // fprintf(stderr, "[et dtor] this=%p joinable=%d loop_=%p\n", (void *)this,
  //       (int)thread_.joinable(), (void *)loop_);
  EventLoop *loop = nullptr;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!thread_.joinable()) {
      fprintf(stderr, "[et dtor] not joinable, return\n");
      return;
    }
    loop = loop_;
  }
  // fprintf(stderr, "[et dtor] calling loop->quit() loop=%p\n", (void
  // *)loop);
  if (loop)
    loop->quit();
  // fprintf(stderr, "[et dtor] joining\n");
  thread_.join();
  // fprintf(stderr, "[et dtor] joined, return\n");
}

void EventLoopThread::threadFunc() {
  EventLoop loop; // ← 必须在线程内构造

  // fprintf(stderr, "[thread] new EventLoop %p tid=%ld\n", (void *)&loop,
  //         (long)::syscall(SYS_gettid));

  {
    std::lock_guard<std::mutex> lock(mutex_);
    loop_ = &loop;
  }
  cond_.notify_one(); // 通知 startLoop：都建好了

  loop.loop(); // 阻塞在这里，直到 quit()
}

EventLoop *EventLoopThread::startLoop() {
  // fprintf(stderr, "[startLoop] enter this=%p\n", (void *)this);
  thread_ = std::thread([this] { threadFunc(); });
  // fprintf(stderr, "[startLoop] thread started\n");
  EventLoop *loop = nullptr;
  {
    std::unique_lock<std::mutex> lock(mutex_);
    cond_.wait(lock, [this] { return loop_ != nullptr; });
    loop = loop_;
  }
  // fprintf(stderr, "[startLoop] got loop=%p, return\n", (void *)loop);
  return loop;
}