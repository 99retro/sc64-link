#!/usr/bin/env python3
"""Read or write the cart's memory space through the SC64 Link bridge (addresses as in
SummerCart64 docs/01_memory_map.md; the agent's control block is at 0x03800000).

    cart_mem.py read 0x03841000 0x20            # hex dump
    cart_mem.py write 0x03841020 80000000       # hex bytes
    cart_mem.py load 0x03840000 pad.bin         # a file
"""
import os
import socket
import struct
import sys

HOST, PORT = os.environ.get("SC64_LINK_HOST", "sc64link.local"), 9064
FRAME_COMMAND, FRAME_RESPONSE, FRAME_KEEPALIVE = 1, 2, 0xCAFEBEEF


def command(sock, cmd: str, arg0: int, arg1: int, data: bytes = b"") -> bytes:
    sock.sendall(struct.pack(">IB3I", FRAME_COMMAND, ord(cmd), arg0, arg1, len(data)) + data)
    buf = b""
    while True:
        while len(buf) >= 4 and struct.unpack(">I", buf[:4])[0] != FRAME_RESPONSE:
            buf = buf[4:] if struct.unpack(">I", buf[:4])[0] == FRAME_KEEPALIVE else buf[9 + struct.unpack(">I", buf[5:9])[0]:]
        if len(buf) >= 10 and len(buf) >= 10 + struct.unpack(">I", buf[6:10])[0]:
            if buf[5]:
                raise OSError("the cart refused command %s" % cmd)
            return buf[10:10 + struct.unpack(">I", buf[6:10])[0]]
        buf += sock.recv(65536)


def connect(host: str = HOST):
    sock = socket.create_connection((host, PORT), timeout=5)
    sock.settimeout(5)
    return sock


def read(sock, address: int, length: int) -> bytes:
    return command(sock, "m", address, length)


def write(sock, address: int, data: bytes) -> None:
    command(sock, "M", address, len(data), data)


if __name__ == "__main__":
    what, address = sys.argv[1], int(sys.argv[2], 0)
    s = connect()
    if what == "read":
        data = read(s, address, int(sys.argv[3], 0))
        for i in range(0, len(data), 16):
            print("%08X  %s" % (address + i, data[i:i + 16].hex(" ", 4)))
    else:
        write(s, address, open(sys.argv[3], "rb").read() if what == "load" else bytes.fromhex("".join(sys.argv[3:])))
