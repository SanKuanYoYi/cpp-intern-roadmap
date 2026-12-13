import socket, struct, time

s = socket.create_connection(("127.0.0.1", 8080))

INTERVAL = 30            # 每 30 秒一帧
DURATION = 2 * 60        # 持续 2 分钟
body = b"ping"
frame = struct.pack(">I", len(body)) + body

start = time.monotonic()
while True:
    now = time.monotonic() - start
    if now > DURATION:
        break

    s.sendall(frame)
    print(f"[{now:6.1f}s] sent ping")

    # 对齐到下一个 30s 刻度，且不超过总时长
    next_tick = (int(now) // INTERVAL + 1) * INTERVAL
    sleep_for = min(next_tick - now, DURATION - now)
    if sleep_for > 0:
        time.sleep(sleep_for)

# 收尾：等 6s 后看服务端是否已关闭
time.sleep(6)
s.settimeout(1)
try:
    d = s.recv(1024)
    print("recv:", d)      # 期望 b''，说明服务端已关
except socket.timeout:
    print("still open")