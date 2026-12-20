#include <condition_variable>
#include <cstddef>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <queue>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

class ThreadPool {
public:
  explicit ThreadPool(size_t n = std::thread::hardware_concurrency()) {
    if (n == 0)
      n = 1;
    workers_.reserve(n);
    for (size_t i = 0; i < n; i++) {
      workers_.emplace_back([this] { workerLoop(); });
    }
  }

  // submit 返回 future，支持任意可调用对象
  template <class F, class... Args>
  // 返回 std::future<...>
  auto submit(F &&f, Args &&...args)
      -> std::future<std::invoke_result_t<F, Args...>> {
    //-> 是尾置返回类型（trailing return type）
    /*
    如果用传统前缀写法：前缀返回类型出现在参数列表之前，而这时 F、Args...
    虽然已经在模板参数列表里声明了，但 f、args 这些函数参数还没被声明/推导。
    */

    using R = std::invoke_result_t<F, Args...>;

    // packaged_task 不可拷贝，用 shared_ptr 保证可放进 std::function
    auto task = std::make_shared<std::packaged_task<R()>>(
        std::bind(std::forward<F>(f), std::forward<Args>(args)...));
    std::future<R> fut = task->get_future();

    {
      std::lock_guard<std::mutex> lk(mtx_);
      if (stop_)
        throw std::runtime_error("submit on stopped ThreadPool");
      tasks_.emplace([task]() { (*task)(); }); // lambda 捕获 shared_ptr
    }
    /*
    tasks_ 是
    queue<std::function<void()>>，每个元素是一个类型擦除后的无参可调用包装；
    它内部是一个按值捕获了 shared_ptr<packaged_task<R()>> 的 lambda；
    packaged_task<R()> 内部装着 std::bind(f, args...) 的结果——
    bind 才是把有参 f 固化成无参入口的那一层；
    而"能接受任意参数"来自 submit 的模板参数包 Args...，
    std::forward<Args>(args)... 只负责在转发时保持左值/右值语义，让 bind
    正确拷贝或移动。
    */
    cv_.notify_one();
    return fut;
  }

  ~ThreadPool() {
    {
      std::lock_guard<std::mutex> lk(mtx_);
      stop_ = true;
    }
    cv_.notify_all(); // 唤醒所有 worker
    for (auto &t : workers_) {
      if (t.joinable())
        t.join(); // 等待线程退出
    }
  }

  ThreadPool(const ThreadPool &) = delete;
  ThreadPool &operator=(const ThreadPool &) = delete;

private:
  std::vector<std::thread> workers_;
  std::queue<std::function<void()>> tasks_;
  std::mutex mtx_;
  std::condition_variable cv_;
  bool stop_ = false;

  void workerLoop() {
    while (true) {
      std::function<void()> task;
      {
        std::unique_lock<std::mutex> lk(mtx_);
        // 谓词：要么有任务，要么被要求停止
        cv_.wait(lk, [this] { return stop_ || !tasks_.empty(); });

        // 停止且队列为空才真正退出（保证已提交任务跑完）
        if (stop_ && tasks_.empty())
          return;

        task = std::move(tasks_.front());
        tasks_.pop();
      }

      try {
        task();
      } catch (...) {
        // packaged_task 已把异常写入 future，这里兜底防止线程崩溃
      }
    }
  }
};