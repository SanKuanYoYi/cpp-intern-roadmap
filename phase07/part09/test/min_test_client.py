import socket
import struct

s = socket.create_connection(("127.0.0.1", 8080))

body = b"ping"
s.sendall(struct.pack(">I", len(body)) + body)

def recv_exact(n):
    buf = b""
    while len(buf) < n:
        d = s.recv(n - len(buf))
        if not d:
            raise EOFError("closed")
        buf += d
    return buf

length = struct.unpack(">I", recv_exact(4))[0]
print(recv_exact(length))   # b'ping'