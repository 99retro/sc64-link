#!/usr/bin/env python3
"""Send a USB text command to N64FlashcartMenu through the SC64 Link bridge and print
the text it answers with.

    menu_text.py "file-crc /sc64menu.n64"      # size and CRC-32 of a file on the SD card
    menu_text.py reboot                         # boot the ROM currently in the cart's memory

Exit code 1 when the menu did not read the command (not running, or a build without USB).
"""
import os
import socket
import struct
import sys
import time

# mDNS lookups time out now and then; set SC64_LINK_HOST to the IP for long scripted runs.
HOST, PORT = os.environ.get("SC64_LINK_HOST", "sc64link.local"), 9064
FRAME_COMMAND, FRAME_RESPONSE, FRAME_PACKET, FRAME_KEEPALIVE = 1, 2, 3, 0xCAFEBEEF
DATATYPE_TEXT = 1


def exchange(command: str, wait: float = 4.0, host: str = HOST, done=None) -> tuple[bool, list[tuple[int, bytes]]]:
    """Send a text command; return (it was read by the N64, [(datatype, payload)] received).

    Stops early when done(packets) returns true.
    """
    data = command.encode() + b"\0"
    for attempt in range(3):                             # the bridge serves one client at a time
        try:
            sock = socket.create_connection((host, PORT), timeout=5)
            break
        except OSError:
            if attempt == 2:
                raise
    sock.sendall(struct.pack(">IB3I", FRAME_COMMAND, ord("U"), DATATYPE_TEXT, len(data), len(data)) + data)
    sock.settimeout(0.3)
    buf, i, read, packets, deadline = b"", 0, True, [], time.time() + wait
    while time.time() < deadline:
        try:
            chunk = sock.recv(65536)
        except socket.timeout:
            continue
        if not chunk:
            break
        buf += chunk
        while i + 4 <= len(buf):                         # parse the complete frames so far
            (kind,) = struct.unpack(">I", buf[i:i + 4])
            if kind == FRAME_KEEPALIVE:
                i += 4
                continue
            header = 10 if kind == FRAME_RESPONSE else 9
            if kind not in (FRAME_RESPONSE, FRAME_PACKET) or i + header > len(buf):
                break
            (length,) = struct.unpack(">I", buf[i + header - 4:i + header])
            if i + header + length > len(buf):
                break
            body = buf[i + header:i + header + length]
            if kind == FRAME_PACKET and buf[i + 4] == ord("G"):      # data flushed: nobody read it
                read = False
            elif kind == FRAME_PACKET and buf[i + 4] == ord("U"):    # datatype(1) length(3) payload
                packets.append((body[0], body[4:]))
            i += header + length
        if not read or (done and done(packets)):
            break
    sock.close()
    return read, packets


def menu_text(command: str, wait: float = 4.0, host: str = HOST) -> tuple[bool, list[str]]:
    """Return (command was read by the N64, text lines received while waiting)."""
    read, packets = exchange(command, wait, host)
    return read, [payload.decode("utf-8", "replace") for datatype, payload in packets if datatype == DATATYPE_TEXT]


if __name__ == "__main__":
    was_read, lines = menu_text(" ".join(sys.argv[1:]))
    print("".join(lines), end="")
    sys.exit(0 if was_read else 1)
