// test/timer_test.cpp
//
// 四个 TimerQueue 用例：一次性 / 周期 / 取消 / 顺序
//
// 结构（关键）：
//   EventLoop 约定「构造线程 == loop 线程」。
//   所以这里【主线程构造 EventLoop，主线程跑 loop()】。
//   两个辅助线程：
//     - driver ：每 1ms 往 loop 线程投递一次 tq.handleExpired()
//     - checker：跑四个 case，读 atomic，最终 loop.quit()
//
//   这样不依赖 EventLoopThread 的实现细节，assert 一定满足。

#include "EventLoop.h"
#include "TimerQueue.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>

int main() {
  EventLoop loop;       // 主线程构造 → threadId_ = 主线程
  TimerQueue tq(&loop); // 主线程 == loop 线程，assert OK

  // ── driver：每 1ms 在 loop 线程 tick 一次 tq ──
  std::atomic<bool> running{true};
  std::thread driver([&] {
    while (running.load()) {
      loop.runInLoop([&] { tq.handleExpired(); });
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  });

  // ── checker：四个 case ──
  std::atomic<int> fails{0};
  std::thread checker([&] {
    // Case 1: 一次性
    std::atomic<bool> fired1{false};
    loop.runInLoop([&] { tq.addTimer([&] { fired1 = true; }, 100); });
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    if (fired1.load()) {
      std::puts("[case 1] PASS  one-shot 100ms fired");
    } else {
      std::puts("[case 1] FAIL  one-shot 100ms did NOT fire");
      fails++;
    }

    // Case 2: 周期 50ms
    std::atomic<int> count2{0};
    std::atomic<uint64_t> id2{0};
    loop.runInLoop([&] { id2 = tq.addTimer([&] { count2++; }, 50, 50); });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const int c = count2.load();
    loop.runInLoop([&] { tq.cancel(id2.load()); });
    if (c >= 3) {
      std::printf("[case 2] PASS  periodic fired %d times (>=3)\n", c);
    } else {
      std::printf("[case 2] FAIL  periodic fired only %d times (<3)\n", c);
      fails++;
    }

    // Case 3: 立刻取消
    std::atomic<bool> fired3{false};
    loop.runInLoop([&] {
      auto id = tq.addTimer([&] { fired3 = true; }, 100);
      tq.cancel(id);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    if (!fired3.load()) {
      std::puts("[case 3] PASS  cancelled timer did NOT fire");
    } else {
      std::puts("[case 3] FAIL  cancelled timer still fired");
      fails++;
    }

    // Case 4: 顺序（乱序注册，按 expireMs 触发）
    std::atomic<int> seq{0};
    std::atomic<int> o10{0}, o20{0}, o30{0};
    loop.runInLoop([&] {
      tq.addTimer([&] { o30 = ++seq; }, 30);
      tq.addTimer([&] { o10 = ++seq; }, 10);
      tq.addTimer([&] { o20 = ++seq; }, 20);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    if (o10.load() == 1 && o20.load() == 2 && o30.load() == 3) {
      std::puts("[case 4] PASS  fire order 10 -> 20 -> 30");
    } else {
      std::printf("[case 4] FAIL  order: 10=%d 20=%d 30=%d (expect 1/2/3)\n",
                  o10.load(), o20.load(), o30.load());
      fails++;
    }

    loop.quit();
  });

  loop.loop(); // 主线程阻塞在 loop 里
  checker.join();
  running.store(false);
  driver.join();

  if (fails.load() == 0) {
    std::puts("\nALL PASS");
    return 0;
  }
  std::printf("\n%d CASE(S) FAILED\n", fails.load());
  return 1;
}