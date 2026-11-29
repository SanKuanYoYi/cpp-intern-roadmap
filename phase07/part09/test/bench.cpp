// g++ -O2 -std=c++17 -pthread test/bench.cpp -o build/bench

// 用法: ./bench <host> <port> <conns> <seconds>
// 每个连接一个线程：connect → 循环(发一帧、收一帧) → 统计

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <thread>
#include <unistd.h>
#include <vector>

static std::atomic<long> g_roundtrips{0};

// 一帧: [4 字节大端 len][payload]
static bool send_frame(int fd, const char *payload, uint32_t len) {
  char buf[4 + 64];
  buf[0] = static_cast<char>((len >> 24) & 0xff);
  buf[1] = static_cast<char>((len >> 16) & 0xff);
  buf[2] = static_cast<char>((len >> 8) & 0xff);
  buf[3] = static_cast<char>(len & 0xff);
  memcpy(buf + 4, payload, len);
  ssize_t total = 4 + len;
  ssize_t sent = 0;
  while (sent < total) {
    ssize_t n = send(fd, buf + sent, static_cast<size_t>(total - sent), 0);
    if (n <= 0)
      return false;
    sent += n;
  }
  return true;
}

static bool recv_frame(int fd, uint32_t expectLen) {
  unsigned char hdr[4];
  size_t got = 0;
  while (got < 4) {
    ssize_t n = recv(fd, hdr + got, 4 - got, 0);
    if (n <= 0)
      return false;
    got += static_cast<size_t>(n);
  }

  uint32_t got_len =
      (static_cast<uint32_t>(static_cast<uint8_t>(hdr[0])) << 24) |
      (static_cast<uint32_t>(static_cast<uint8_t>(hdr[1])) << 16) |
      (static_cast<uint32_t>(static_cast<uint8_t>(hdr[2])) << 8) |
      static_cast<uint32_t>(static_cast<uint8_t>(hdr[3]));
  if (got_len != expectLen)
    return false; // 协议对不上，立刻失败

  char body[64]; // 或按需动态分配
  if (expectLen > sizeof(body))
    return false; // ← 见 ③
  size_t need = expectLen;
  got = 0;
  while (got < need) {
    ssize_t n = recv(fd, body + got, need - got, 0);
    if (n <= 0)
      return false;
    got += static_cast<size_t>(n);
  }

  return true;
}

static void worker(const char *host, int port, int seconds) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<uint16_t>(port)); // 主机序 → 网络序（端口）
  inet_pton(AF_INET, host, &addr.sin_addr);           // 字符串 → 网络序（IP）

  if (connect(fd, (sockaddr *)&addr, sizeof(addr)) < 0) {
    fprintf(stderr, "[bench] connect failed: %s\n", strerror(errno));
    close(fd);
    return;
  }

  struct timeval tv{};
  tv.tv_sec = 5;
  tv.tv_usec = 0;
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);

  const char *payload = "hello";
  uint32_t len = 5;
  auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
  long local = 0;
  while (std::chrono::steady_clock::now() < deadline) {
    if (!send_frame(fd, payload, len))
      break;
    if (!recv_frame(fd, len))
      break;
    local++;
  }
  g_roundtrips.fetch_add(local);
  close(fd);
}

int main(int argc, char **argv) {
  signal(SIGPIPE, SIG_IGN);

  if (argc != 5) {
    fprintf(stderr, "usage: %s host port conns seconds\n", argv[0]);
    return 1;
  }
  const char *host = argv[1];
  int port = atoi(argv[2]);
  int conns = atoi(argv[3]);
  int seconds = atoi(argv[4]);

  std::vector<std::thread> ts;
  auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < conns; i++)
    ts.emplace_back(worker, host, port, seconds);
  for (auto &t : ts)
    t.join();

  double elapsed =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
          .count();

  long rt = g_roundtrips.load();
  printf("conns=%d seconds=%.1f roundtrips=%ld qps=%.0f\n", conns, elapsed, rt,
         static_cast<double>(rt) / elapsed);

  return 0;
}

/*
./bench 127.0.0.1 8080 1 10
# conns=1 seconds=10.0 roundtrips=611053 qps=61103
*/

/*
./build/server 8080 0 &
./build/bench 127.0.0.1 8080 200 10
kill %1
# conns=200 seconds=10.0 roundtrips=729812 qps=72930

pidstat -t -p $(pgrep -x server) 1
17时43分44秒   UID      TGID       TID    %usr %system  %guest   %wait    %CPU   CPU  Command
17时43分45秒  1000      6910         -   21.00   78.00    0.00    1.00   99.00     0  server
17时43分45秒  1000         -      6910   21.00   78.00    0.00    1.00   99.00     0  |__server
17时43分46秒  1000      6910         -   20.00   80.00    0.00    1.00  100.00     0  server
17时43分46秒  1000         -      6910   20.00   80.00    0.00    1.00  100.00     0  |__server
17时43分47秒  1000      6910         -   19.00   80.00    0.00    1.00   99.00     0  server
17时43分47秒  1000         -      6910   19.00   80.00    0.00    1.00   99.00     0  |__server
17时43分48秒  1000      6910         -   18.00   79.00    0.00    2.00   97.00     0  server
17时43分48秒  1000         -      6910   18.00   79.00    0.00    2.00   97.00     0  |__server
17时43分49秒  1000      6910         -   18.00   81.00    0.00    2.00   99.00     0  server
17时43分49秒  1000         -      6910   18.00   81.00    0.00    2.00   99.00     0  |__server
17时43分50秒  1000      6910         -   19.00   78.00    0.00    1.00   97.00     0  server
17时43分50秒  1000         -      6910   19.00   78.00    0.00    1.00   97.00     0  |__server
17时43分51秒  1000      6910         -   16.00   83.00    0.00    3.00   99.00     0  server
17时43分51秒  1000         -      6910   16.00   83.00    0.00    3.00   99.00     0  |__server
17时43分52秒  1000      6910         -   13.00   83.00    0.00    3.00   96.00     1  server
17时43分52秒  1000         -      6910   13.00   83.00    0.00    3.00   96.00     1  |__server
17时43分53秒  1000      6910         -   16.00   83.00    0.00    2.00   99.00     1  server
17时43分53秒  1000         -      6910   16.00   83.00    0.00    2.00   99.00     1  |__server
*/

/*
./build/server 8080 4 &
./build/bench 127.0.0.1 8080 200 10
kill %1
# conns=200 seconds=10.0 roundtrips=877931 qps=87713

pidstat -t -p $(pgrep -x server) 1
17时45分26秒   UID      TGID       TID    %usr %system  %guest   %wait    %CPU   CPU  Command
17时45分27秒  1000      7806         -   23.00  105.00    0.00    0.00  128.00     1  server
17时45分27秒  1000         -      7806    0.00    0.00    0.00    0.00    0.00     1  |__server
17时45分27秒  1000         -      7809    5.00   26.00    0.00   43.00   31.00     2  |__server
17时45分27秒  1000         -      7810    7.00   27.00    0.00   42.00   34.00     1  |__server
17时45分27秒  1000         -      7811    6.00   26.00    0.00   42.00   32.00     3  |__server
17时45分27秒  1000         -      7813    5.00   26.00    0.00   45.00   31.00     2  |__server
17时45分28秒  1000      7806         -   22.00  104.00    0.00    0.00  126.00     1  server
17时45分28秒  1000         -      7806    0.00    0.00    0.00    0.00    0.00     1  |__server
17时45分28秒  1000         -      7809    5.00   26.00    0.00   46.00   31.00     2  |__server
17时45分28秒  1000         -      7810    6.00   27.00    0.00   45.00   33.00     2  |__server
17时45分28秒  1000         -      7811    6.00   25.00    0.00   42.00   31.00     3  |__server
17时45分28秒  1000         -      7813    4.00   26.00    0.00   41.00   30.00     2  |__server
17时45分29秒  1000      7806         -   22.00  103.00    0.00    0.00  125.00     1  server
17时45分29秒  1000         -      7806    0.00    0.00    0.00    0.00    0.00     1  |__server
17时45分29秒  1000         -      7809    5.00   27.00    0.00   43.00   32.00     2  |__server
17时45分29秒  1000         -      7810    6.00   25.00    0.00   44.00   31.00     1  |__server
17时45分29秒  1000         -      7811    5.00   26.00    0.00   44.00   31.00     2  |__server
17时45分29秒  1000         -      7813    7.00   26.00    0.00   42.00   33.00     1  |__server
17时45分30秒  1000      7806         -   23.00  101.00    0.00    0.00  124.00     1  server
17时45分30秒  1000         -      7806    0.00    0.00    0.00    0.00    0.00     1  |__server
17时45分30秒  1000         -      7809    6.00   25.00    0.00   42.00   31.00     3  |__server
17时45分30秒  1000         -      7810    5.00   27.00    0.00   43.00   32.00     1  |__server
17时45分30秒  1000         -      7811    5.00   26.00    0.00   45.00   31.00     3  |__server
17时45分30秒  1000         -      7813    6.00   23.00    0.00   43.00   29.00     0  |__server
17时45分31秒  1000      7806         -   21.00  105.00    0.00    0.00  126.00     1  server
17时45分31秒  1000         -      7806    0.00    0.00    0.00    0.00    0.00     1  |__server
17时45分31秒  1000         -      7809    5.00   26.00    0.00   42.00   31.00     3  |__server
17时45分31秒  1000         -      7810    7.00   26.00    0.00   42.00   33.00     2  |__server
17时45分31秒  1000         -      7811    5.00   25.00    0.00   43.00   30.00     0  |__server
17时45分31秒  1000         -      7813    5.00   26.00    0.00   44.00   31.00     2  |__server
17时45分32秒  1000      7806         -   21.00  103.00    0.00    0.00  124.00     1  server
17时45分32秒  1000         -      7806    0.00    0.00    0.00    0.00    0.00     1  |__server
17时45分32秒  1000         -      7809    5.00   27.00    0.00   44.00   32.00     2  |__server
17时45分32秒  1000         -      7810    5.00   26.00    0.00   45.00   31.00     1  |__server
17时45分32秒  1000         -      7811    6.00   26.00    0.00   42.00   32.00     2  |__server
17时45分32秒  1000         -      7813    5.00   25.00    0.00   42.00   30.00     1  |__server
17时45分33秒  1000      7806         -   25.00  106.00    0.00    0.00  131.00     1  server
17时45分33秒  1000         -      7806    0.00    0.00    0.00    0.00    0.00     1  |__server
17时45分33秒  1000         -      7809    6.00   28.00    0.00   41.00   34.00     0  |__server
17时45分33秒  1000         -      7810    6.00   26.00    0.00   42.00   32.00     1  |__server
17时45分33秒  1000         -      7811    7.00   26.00    0.00   44.00   33.00     1  |__server
17时45分33秒  1000         -      7813    6.00   26.00    0.00   45.00   32.00     1  |__server
17时45分34秒  1000      7806         -   22.00  108.00    0.00    0.00  130.00     1  server
17时45分34秒  1000         -      7806    0.00    0.00    0.00    0.00    0.00     1  |__server
17时45分34秒  1000         -      7809    5.00   26.00    0.00   45.00   31.00     1  |__server
17时45分34秒  1000         -      7810    5.00   28.00    0.00   44.00   33.00     2  |__server
17时45分34秒  1000         -      7811    6.00   26.00    0.00   43.00   32.00     2  |__server
17时45分34秒  1000         -      7813    6.00   27.00    0.00   44.00   33.00     1  |__server
17时45分35秒  1000      7806         -   25.00  101.00    0.00    0.00  126.00     1  server
17时45分35秒  1000         -      7806    0.00    0.00    0.00    0.00    0.00     1  |__server
17时45分35秒  1000         -      7809    7.00   23.00    0.00   45.00   30.00     0  |__server
17时45分35秒  1000         -      7810    7.00   24.00    0.00   43.00   31.00     0  |__server
17时45分35秒  1000         -      7811    5.00   28.00    0.00   42.00   33.00     1  |__server
17时45分35秒  1000         -      7813    5.00   26.00    0.00   45.00   31.00     1  |__server
*/

/*
表格

配置	QPS	平均延迟	server CPU	瓶颈判断
1 连接 / 1 线程	61103	16.4 μs	—	串行 ping-pong 上限
200 连接 / numThreads=0	72930	2.74 ms	99%（1 核满，wait≈2%）	单核 epoll 极限
200 连接 / numThreads=4	87713（+20.3%）	2.28 ms	127%（每 loop wait 42–45%）	bench 同机抢核，限制提升

结论：
1. 主从 Reactor 架构正确工作：accept 全在 base loop (0% CPU)，IO 均分到 4 个 sub loop
2. 4 线程 QPS 提升 20.3%，延迟 2.74ms → 2.28ms
3. 提升幅度低于文档的 1.5–2.5×，原因是 bench 与 server 共享 4 核，sub loop 有 42% 时间拿不到 CPU
4. 若 server 独占 2 核、bench 独立机器，预期提升 1.5–1.8×（需补充实验验证）
5. 核心收益不在 QPS 数字，在"连接按连接固定线程、Buffer/Channel 无需加锁"的架构简化
*/