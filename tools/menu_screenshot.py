#!/usr/bin/env python3
"""Save what N64FlashcartMenu is showing on the TV as a PNG, through the SC64 Link bridge.

    menu_screenshot.py out.png [button ...]

Buttons (up down left right a b r start l) are pressed first, one per frame, so a screen
can be opened and captured in one go: `menu_screenshot.py link.png start down a`.
"""
import struct
import sys
import time
import zlib

from menu_text import exchange, menu_text

DATATYPE_TEXT, DATATYPE_RAWBINARY = 1, 2


def screenshot(path: str) -> tuple[int, int]:
    def complete(packets):
        return any(datatype == DATATYPE_RAWBINARY for datatype, _ in packets)

    read, packets = exchange("screenshot", wait=20, done=complete)
    header = next((p.decode() for t, p in packets if t == DATATYPE_TEXT and p.startswith(b"screenshot ")), None)
    pixels = next((p for t, p in packets if t == DATATYPE_RAWBINARY), None)
    if not read or header is None or pixels is None:
        raise SystemExit("the menu did not send a screenshot")
    width, height, stride = (int(v) for v in header.split()[1:4])
    rows = []
    for y in range(height):                              # RGBA 5551 big endian -> RGB 888
        row = struct.unpack(f">{width}H", pixels[y * stride:y * stride + width * 2])
        rgb = bytearray()
        for p in row:
            rgb += bytes(((p >> 11 & 31) * 255 // 31, (p >> 6 & 31) * 255 // 31, (p >> 1 & 31) * 255 // 31))
        rows.append(b"\0" + bytes(rgb))

    def chunk(kind: bytes, body: bytes) -> bytes:
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))

    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(b"".join(rows))) + chunk(b"IEND", b""))
    return width, height


if __name__ == "__main__":
    for button in sys.argv[2:]:
        if not menu_text(f"press {button}", wait=0.4)[0]:
            raise SystemExit("the menu is not reading USB commands")
        time.sleep(0.4)
    print("%dx%d" % screenshot(sys.argv[1]))
