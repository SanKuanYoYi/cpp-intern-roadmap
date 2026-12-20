#include "threadpool.cpp"

#include <cassert>
#include <chrono>
#include <future>
#include <iostream>
#include <thread>
#include <vector>

// ============ 用例 1：基本并发 + 返回值 ============
void test_basic() {
  std::cout << "=== test_basic ===\n";
  ThreadPool pool(4);

  std::vector<std::future<int>> futs;
  for (int i = 0; i < 8; i++) {
    futs.emplace_back(pool.submit([i] {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      return i * i;
    }));
  }

  int sum = 0;
  for (auto &f : futs)
    sum += f.get();
  std::cout << "sum of squares 0..7 = " << sum << "\n";
  assert(sum == 140); // 0+1+4+9+16+25+36+49 = 140
}

// ============ 用例 2：异常传播 ============
void test_exception() {
  std::cout << "\n=== test_exception ===\n";
  ThreadPool pool(2);

  auto fut_ok = pool.submit([] { return 42; });
  auto fut_bad = pool.submit(
      []() -> int { throw std::runtime_error("intentional boom"); });
  auto fut_ok2 = pool.submit([] { return 99; });

  assert(fut_ok.get() == 42);

  try {
    fut_bad.get();
    assert(false && "should have thrown");
  } catch (const std::runtime_error &e) {
    std::cout << "caught expected: " << e.what() << "\n";
  }

  // 关键：bad 任务抛异常后 worker 还活着，能继续处理任务
  assert(fut_ok2.get() == 99);
  std::cout << "worker survived exception: OK\n";
}

// ============ 用例 3：优雅关闭 ============
void test_graceful_shutdown() {
  std::cout << "\n=== test_graceful_shutdown ===\n";
  std::atomic<int> finished{0};

  {
    ThreadPool pool(2);
    for (int i = 0; i < 10; i++) {
      pool.submit([&finished] {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        ++finished;
      });
    }
    // 这里不 get，模拟"submit 完就走" —— 期望析构时等所有任务跑完
  } // pool 析构 → 阻塞直到所有 10 个任务完成

  std::cout << "finished tasks: " << finished.load() << "\n";
  assert(finished.load() == 10); // 全部跑完才算优雅关闭
}

// ============ 用例 4：多线程并发 submit ============
void test_concurrent_submit() {
  std::cout << "\n=== test_concurrent_submit ===\n";
  ThreadPool pool(4);
  std::atomic<int> counter{0};

  std::vector<std::thread> producers;
  for (int p = 0; p < 4; p++) {
    producers.emplace_back([&] {
      for (int i = 0; i < 500; i++) {
        pool.submit([&counter] { counter++; });
      }
    });
  }

  for (auto &t : producers)
    t.join();

  // 等所有提交任务跑完（析构会阻塞）
  // 但这里 pool 还没析构，我们主动等待：
  // 简单点：用 sleep 不行，我们应该靠析构保证 —— 所以放到内层作用域
  // 这里直接往下走，靠 main 末尾析构 —— 但 assert 在析构前，所以改为显式等：
  while (counter.load() < 2000) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  std::cout << "counter = " << counter.load() << "\n";
  assert(counter.load() == 2000);
}
// 注：实际写法更推荐把 pool 放内层作用域，析构后 assert，见
// test_graceful_shutdown

// ============ 用例 5：停止后 submit ============
void test_zero_worker_fallback() {
  std::cout << "\n=== test_submit_after_shutdown ===\n";
  // 这个测试比较难在析构后还能 submit（那是 UB），
  // 用显式 shutdown() 版本测更合适（如果实现了的话）
  // 当前版本只展示"构造时 n=0 兜底"和"硬编码可用"
  ThreadPool pool(0); // 兜底为 1
  auto f = pool.submit([] { return 7; });
  assert(f.get() == 7);
  std::cout << "pool(0) fallback: OK\n";
}

int main() {
  test_basic();
  test_exception();
  test_graceful_shutdown();
  test_concurrent_submit();
  test_zero_worker_fallback();
  std::cout << "\nAll tests passed.\n";
  return 0;
}

/*
"整体是标准的生产者-消费者模型：submit 是生产者，worker 是消费者。
队列用 mutex保护，用条件变量做阻塞唤醒。
任务返回 future让调用方能同步等待或取返回值，
异常通过 packaged_task 传进 future 不影响worker。
析构走优雅关闭：把队列跑空再退出。"
*/

