import socket
import struct

s = socket.create_connection(("127.0.0.1", 8080))
payload = b"a" * (1024 * 1024)

# 4 字节大端长度 + body
s.sendall(struct.pack(">I", len(payload)) + payload)

def recv_exact(n):
    buf = b""
    while len(buf) < n:
        d = s.recv(n - len(buf))
        if not d:
            raise EOFError("connection closed")
        buf += d
    return buf

# 服务器回包也是 [4 字节长度][body]
ln = struct.unpack(">I", recv_exact(4))[0]
body = recv_exact(ln)
print("echoed:", len(body))
