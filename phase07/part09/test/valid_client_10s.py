import socket, struct, time

s = socket.create_connection(("127.0.0.1", 8080))

for _ in range(5):
    body = b"ping"
    s.sendall(struct.pack(">I", len(body)) + body)
    time.sleep(2)

time.sleep(6)
s.settimeout(1)
try:
    d = s.recv(1024)
    print("recv:", d)   # 期望 b''，说明服务端已关
except socket.timeout:
    print("still open")
