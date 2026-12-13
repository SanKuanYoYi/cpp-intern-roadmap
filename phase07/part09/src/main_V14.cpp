#include "Buffer.h"
#include "Channel.h"
#include "EventLoop.h"
#include "TcpConnection.h"
#include "TcpServer.h"

#include <csignal>
#include <cstring>
#include <netinet/in.h>

// ══════════ 业务：切包 + 回写（唯一跟协议有关的地方）══════════
static void process_frames(TcpConnection *c, Buffer &in) {
  while (in.readableBytes() >= 4) {
    uint32_t len = 0;
    std::memcpy(&len, in.peek(), 4);
    len = ntohl(len); // 网络序 → 主机序

    if (len > 1024 * 1024) { // 单帧上限 1MB
      std::fprintf(stderr, "[proto] too large: %u\n", len);
      c->forceClose();
      return;
    }
    if (in.readableBytes() < 4u + len)
      break; // 半包，等下一批

    in.retrieve(4); // 吃掉长度头
    std::string body(in.peek(), len);
    in.retrieve(len); // 吃掉 body

    // ★ 重新打包成 [4 字节网络序长度][body],跟协议约定一致
    uint32_t net_len = htonl(len);
    std::string out(sizeof(net_len), '\0');
    std::memcpy(out.data(), &net_len, sizeof(net_len));
    out.append(body);
    c->send(out);
  }
}

// ══════════ main：只剩搭架子和业务 ══════════
int main(int argc, char **argv) {
  signal(SIGPIPE, SIG_IGN);
  // 客户端 close 后你 send，内核会发 SIGPIPE，默认动作是杀掉整个进程
  // 忽略它，让 write 返回 EPIPE（进而在 tryFlush 里走 handleClose）

  uint16_t port = 8080;
  int numThreads = 4;
  if (argc >= 2)
    port = static_cast<uint16_t>(atoi(argv[1]));
  if (argc >= 3)
    numThreads = atoi(argv[2]);

  EventLoop loop;                            // ① 先有循环
  TcpServer server(&loop, port, numThreads); // ② 再有服务器（依赖 loop）
  // server 后声明 → 先析构
  server.setMessageCallback(process_frames); // ③ 装业务
  // 签名顺序跟 MessageCallback 对齐(c、in)可直接写名
  server.start(); // ④ 开闸（socket 已在构造里建好）
  loop.loop();
  return 0; // 永远走不到
}

// cmake -S . -B build
// cmake --build build -j   ==   (build/)make

/*
python3 test_conn.py 1000

ps -o nlwp,rss,cmd -C server
# NLWP   RSS CMD
# 5  6592 ./server
*/


/*
一个最普通的合法帧：
部分	字节
长度头	00 00 00 04
body	70 69 6e 67（p i n g）
完整帧	00 00 00 04 70 69 6e 67

Shell 一行版：
printf '\x00\x00\x00\x04ping' | nc 127.0.0.1 8080 | xxd
*/
