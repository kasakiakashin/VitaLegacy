"""Protocol test for vitalegacy-relay: two fake tunnels join a room and exchange
datagrams (unicast + broadcast) and a relayed stream.

usage: python test_relay.py [host] [port]   (the relay must be running)
"""
import socket
import struct
import sys
import threading
import time

HOST = sys.argv[1] if len(sys.argv) > 1 else "127.0.0.1"
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 27312
SERVER = (HOST, PORT)


def name(s):
    b = s.encode()[:31]
    return b + b"\0" * (32 - len(b))


def pkt(t, body=b""):
    return b"VL" + bytes([t]) + body


class Client:
    def __init__(self, token, nick, room="test-room"):
        self.token = token
        self.s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.s.settimeout(2)
        self.s.sendto(pkt(1, struct.pack(">HI", 1, token) + name(room) + name(nick)), SERVER)
        self.vip = None
        while self.vip is None:
            data, _ = self.s.recvfrom(70000)
            if data[2] == 2:
                self.vip = data[3:7]

    def recv_type(self, t, timeout=2.0):
        end = time.time() + timeout
        while time.time() < end:
            try:
                data, _ = self.s.recvfrom(70000)
            except socket.timeout:
                continue
            if data[2] == t:
                return data
        raise AssertionError(f"no packet of type {t}")

    def send_data(self, dst_vip, dst_port, src_port, payload):
        self.s.sendto(pkt(5, self.vip + struct.pack(">H", src_port) + dst_vip + struct.pack(">H", dst_port) + payload), SERVER)


a = Client(0x1111, "alice")
b = Client(0x2222, "bob")
print("alice", socket.inet_ntoa(a.vip), "bob", socket.inet_ntoa(b.vip))
assert a.vip != b.vip

# unicast a -> b
a.send_data(b.vip, 3700, 3701, b"hello bob")
d = b.recv_type(5)
assert d[3:7] == a.vip and struct.unpack(">H", d[7:9])[0] == 3701 and d[15:] == b"hello bob", d
print("unicast ok")

# broadcast b -> everyone (a)
b.send_data(socket.inet_aton("10.27.255.255"), 3700, 3702, b"hi all")
d = a.recv_type(5)
assert d[3:7] == b.vip and d[15:] == b"hi all", d
print("broadcast ok")

# spoofed source is rewritten
b.s.sendto(pkt(5, a.vip + struct.pack(">H", 1) + a.vip + struct.pack(">H", 2) + b"x"), SERVER)
d = a.recv_type(5)
assert d[3:7] == b.vip, "source vip must be the sender's"
print("anti-spoof ok")

# member list
d = a.recv_type(6, timeout=7)
count = struct.unpack(">H", d[3:5])[0]
assert count == 2, count
print("members ok")

# stream: alice opens to bob:4000, bob accepts
opener = socket.create_connection(SERVER)
opener.sendall(pkt(20, struct.pack(">I", a.token) + b.vip + struct.pack(">HH", 4000, 4001)))
d = b.recv_type(7)
conn_id = struct.unpack(">I", d[3:7])[0]
assert d[7:11] == a.vip and struct.unpack(">HH", d[11:15]) == (4001, 4000), d
acceptor = socket.create_connection(SERVER)
acceptor.sendall(pkt(21, struct.pack(">II", b.token, conn_id)))
opener.sendall(b"ping over stream")
acceptor.settimeout(3)
got = b""
while len(got) < 16:
    got += acceptor.recv(100)
assert got == b"ping over stream", got
acceptor.sendall(b"pong")
opener.settimeout(3)
assert opener.recv(100) == b"pong"
opener.close()
acceptor.close()
print("stream ok")

a.s.sendto(pkt(8, struct.pack(">I", a.token)), SERVER)
b.s.sendto(pkt(8, struct.pack(">I", b.token)), SERVER)
print("ALL OK")
