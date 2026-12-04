#!/usr/bin/env python3
"""Check firmware/n64/pad.S without a console: run it in an emulated MIPS CPU, from the place
in a libultra game's exception handler it hooks, against the blocks such a game exchanges
with the PIF, and look at what the game would then read.

    firmware/scripts/build_stubs.sh
    uv run --with unicorn tools/check_pad.py [directory with the menu's build/ra_agent_?.bin]

With the menu's agent (revision 3) the real hand-back is used, else a stand-in. It checks the routine, not the console.
"""
import os
import struct
import sys
from unicorn import *
from unicorn.mips_const import *

here = os.path.dirname(__file__)
code = open(os.path.join(here, "..", "firmware", ".pio", "n64", "pad.bin"), "rb").read()
uc = Uc(UC_ARCH_MIPS, UC_MODE_MIPS64 | UC_MODE_BIG_ENDIAN)
for base, size in {0x00000000: 0x400000, 0x04300000: 0x1000, 0x04600000: 0x1000, 0x04800000: 0x1000, 0x13800000: 0x100000}.items():
    uc.mem_map(base, size)
K0, K1, MB, BLOCK = 0xFFFFFFFF80000000, 0xFFFFFFFFA0000000, 0x13841000, 0x200010
SITE, END, IDLE = 0x2000, 0x2010, 0x3000         # the game's look at MI_INTR, what follows it, and where its handler ends up
def w32(a, *v): uc.mem_write(a, struct.pack(">%dI" % len(v), *v))
def r32(a): return struct.unpack(">I", uc.mem_read(a, 4))[0]
uc.mem_write(0x13840000, code)
w32(SITE, 0x3C11A430, 0x8E310008, 0x00084402, 0x02288824)   # lui s1, 0xA430; lw s1, 8(s1); srl t0, t0, 16; and s1, s1, t0
w32(0x120, 0x3C1A8000, 0x375A0000 | IDLE, 0x03400008, 0)    # the game's vector: lui k0; ori k0; jr k0; nop
agent = sys.argv[1] if len(sys.argv) > 1 else None
if agent:
    for part, at in (("a", 0x200), ("b", 0x130), ("c", 0x190), ("d", 0x090)):
        uc.mem_write(at, open(os.path.join(agent, "ra_agent_%s.bin" % part), "rb").read())
else:
    w32(0x130, 0x3C1A8000, 0xDF480010, 0xDF490018, 0xDF4A0020, 0x08000048, 0xDF4B0028)   # hand_back: ld t0-t3; j the vector

busy = [0]
def on_write(uc, access, address, size, value, data):
    busy[0] = 2                                      # the PI is busy for two looks after a write to the cart
# (hooks only where needed: one on every access makes Unicorn trip over a branch that follows a load in a delay slot)
for base in (0, K1): uc.hook_add(UC_HOOK_MEM_WRITE, on_write, begin=base + 0x13800000, end=base + 0x138FFFFF)
def on_read(uc, access, address, size, value, data):
    if address & 0x1FFFFFFF == 0x04600010:
        w32(0x04600010, 2 if busy[0] else 0)
        busy[0] = max(0, busy[0] - 1)
for base in (0, K1): uc.hook_add(UC_HOOK_MEM_READ, on_read, begin=base + 0x04600010, end=base + 0x04600013)
last, fetched = [], [0]
def on_code(uc, address, size, data):                # nothing may be fetched from the cart while it is busy
    last.append(address & 0xFFFFFFFF); del last[:-12]
    fetched[0] += address & 0x1FFFFFFF >= 0x10000000
    assert not (busy[0] and address & 0x1FFFFFFF >= 0x10000000), "fetch from the cart during a write at %X" % address
uc.hook_add(UC_HOOK_CODE, on_code)
def on_bad(uc, access, address, size, value, data):
    print("UNMAPPED", access, hex(address), "pc", hex(uc.reg_read(UC_MIPS_REG_PC))); return False
uc.hook_add(UC_HOOK_MEM_UNMAPPED, on_bad)

def run(start, end, regs, kept):
    for r, v in regs.items(): uc.reg_write(r, v)
    try:
        uc.emu_start(start, K0 | end, count=3_000_000)
    except UcError as e:
        sys.exit("stopped: %s after %s" % (e, " ".join("%X" % a for a in last)))
    # (Unicorn's PC is stale when it stops inside a straight run of instructions: go by the last one fetched)
    assert uc.reg_read(UC_MIPS_REG_PC) == K0 | end or last[-1] == (K0 | end) - 4 & 0xFFFFFFFF, "ended after %s" % " ".join("%X" % a for a in last)
    for r in kept: assert uc.reg_read(r) == regs[r], "register %d changed" % r

# 1. the install, as the agent starts it: k0 and k1 its own, t0-t3 in its slots, everything else the game's
GAME = {UC_MIPS_REG_T0: 0x1111111122222222, UC_MIPS_REG_T1: 0x3333333344444444, UC_MIPS_REG_T2: 0x5555555566666666,
        UC_MIPS_REG_T3: 0x7777777788888888, UC_MIPS_REG_T4: 0x99999999AAAAAAAA, UC_MIPS_REG_T5: 0xBBBBBBBBCCCCCCCC,
        UC_MIPS_REG_T9: 0x0BADF00D0BADF00D, UC_MIPS_REG_A0: 0x1212121234343434, UC_MIPS_REG_V0: 0x5656565678787878,
        UC_MIPS_REG_AT: 0x0123456789ABCDEF, UC_MIPS_REG_RA: 0xFFFFFFFF80001234, UC_MIPS_REG_SP: 0xFFFFFFFF80300000}
def install():
    for i, r in enumerate((UC_MIPS_REG_T0, UC_MIPS_REG_T1, UC_MIPS_REG_T2, UC_MIPS_REG_T3)):
        uc.mem_write(0x10 + 8 * i, struct.pack(">Q", GAME[r]))
    w32(0x48, 0x80040000)
    run(K1 | 0x13840000, IDLE, {**GAME, UC_MIPS_REG_K0: K0, UC_MIPS_REG_K1: 0xFFFFFFFFA4600000}, GAME)
w32(MB + 0x18, 0x80000000 | (SITE + 4))
install()
assert r32(MB + 4) == 0 and r32(SITE) == 0x3C11A430, "installed on something that is not the pair"
w32(MB + 0x18, 0x80000000 | SITE)
install()
assert r32(MB + 4) == 0x600D0001 and r32(0x48) == 0
assert [r32(SITE), r32(SITE + 4)] == [0x0800007A, 0x3C11A430]                           # j 0x800001E8; lui s1, 0xA430
assert [r32(a) for a in range(0x58, 0x74, 4)] == [0x3C09A460, 0x8D2A0010, 0x314A0003, 0x1540FFFD, 0, 0x03200008, 0]
assert [r32(a) for a in range(0x1E8, 0x200, 4)] == [0x8E310008, 0x32290002, 0x1520FF99, 0x3C19B384, 0x08000802, 0]
w32(0x78, 5)
install()                                           # again: nothing started over
assert r32(0x78) == 5 and r32(SITE) == 0x0800007A
w32(0x78, 0)
print("install ok")

# From here on: the game's handler reaching its look at MI_INTR.
HANDLER = {UC_MIPS_REG_K0: 0xFFFFFFFF80123400, UC_MIPS_REG_K1: 0x2000FF01, UC_MIPS_REG_S0: 0x0400, UC_MIPS_REG_T0: 0x003F0000,
           UC_MIPS_REG_S7: 0x7777, UC_MIPS_REG_SP: 0xFFFFFFFF80300000, UC_MIPS_REG_GP: 0x9999, UC_MIPS_REG_FP: 0x8888}
def poll(block, ctrl, si=True):
    """The handler's look with this block just read from the PIF; returns the block as the game sees it."""
    uc.mem_write(BLOCK, bytes(block))
    w32(0x04800000, BLOCK + 0x38)                   # SI_DRAM_ADDR as a console leaves it: at the block's last 8 bytes
    w32(0x04300008, 0x0A if si else 0x08)           # MI_INTR: VI, and SI or not
    w32(0x04600000, 0xCAFE0000, 0xBEEF0000)         # the game's PI addresses
    w32(MB, ctrl)
    run(K0 | SITE, END, HANDLER, [r for r in HANDLER if r != UC_MIPS_REG_T0])
    assert uc.reg_read(UC_MIPS_REG_S1) == (0x0A if si else 0x08) and uc.reg_read(UC_MIPS_REG_T0) == 0x3F
    assert r32(0x04600000) == 0xCAFE0000 and r32(0x04600004) == 0xBEEF0000
    return bytes(uc.mem_read(BLOCK, 64))
def block(*channels, status=0):
    b = b"".join(channels) + b"\xFE"
    return b + bytes(63 - len(b)) + bytes([status])
pad = lambda rx, data: bytes([0xFF, 1, rx, 1]) + data
READ = block(pad(4, bytes.fromhex("12345678")), pad(0x84, b"\xFF" * 4), pad(0x84, b"\xFF" * 4), pad(4, bytes.fromhex("00000102")))
w32(MB + 0x20, 0x80000000, 0x10000A0B, 0x0000007F, 0x20001111)

# 2. live, ports 1 and 2 played: 3 and 4 are empty whatever is plugged in
fetched[0] = 0
got = poll(READ, 0x003)
cost = fetched[0]
assert got[:32] == pad(4, bytes.fromhex("80000000")) + pad(4, bytes.fromhex("10000A0B")) + pad(0x84, b"\xFF" * 4) + pad(0x84, bytes.fromhex("00000102")), got.hex()
assert got[62] == 0xA5 and r32(MB + 8) == 1 and r32(MB + 0x0C) == 0x12345678 and r32(0x78) == 1
assert poll(got, 0x003) == got and r32(MB + 8) == 1                    # the same block again: not counted twice
broken = READ[:2] + b"\x44" + READ[3:]
poll(broken, 0x003)
assert r32(MB + 0x0C) == 0xFFFFFFFF and r32(MB + 8) == 2               # a pad that answered badly counts as no pad
w32(0x78, 1); w32(MB + 8, 1)
assert poll(READ, 0x003, si=False) == READ and r32(MB + 8) == 1        # not an SI interrupt
assert poll(READ, 0) == READ                                           # hands off
sent = block(pad(4, b"\xFF" * 4), status=1)
assert poll(sent, 0x00F) == sent                                       # the block on its way to the PIF
print("live ok: %d instructions fetched from the cart for a read of four ports" % cost)

# 3. who is there: played ports are controllers without a pak
query = lambda rx: bytes([0xFF, 1, rx, 0]) + b"\xFF" * 3
got = poll(block(query(3), query(0x83), query(0x83), query(3)), 0x003)
assert got[:28] == bytes([0xFF, 1, 3, 0, 5, 0, 0]) * 2 + query(0x83) * 2, got.hex()
assert r32(MB + 8) == 1
eeprom = block(b"\x00\x00\x00\x00" + bytes([2, 8, 4, 0]) + bytes(8))
assert poll(eeprom, 0x00F) == eeprom                                   # the cartridge's channel is the game's
print("status ok")

# 4. sync: the buttons of read n come from slot n, and the game waits for them
def slot(n, *keys): w32(MB + 0x100 + (n & 63) * 32, *keys, n)
slot(1, 0x40000000, 0x00007F00, 0, 0)
got = poll(READ, 0x10F)
assert got[4:8] == bytes.fromhex("40000000") and got[12:16] == bytes.fromhex("00007F00") and got[10] == 4 and got[18] == 4
assert r32(MB + 8) == 2 and r32(0x7C) == 0
slot(66, 0x11111111, 0, 0, 0)                                          # read 2's slot holds another read's buttons
got = poll(READ, 0x10F)
assert r32(0x7C) == 1 and r32(MB + 8) == 3                             # given up after the wait...
assert poll(READ, 0x10F) == READ and r32(MB + 8) == 3                  # ...and the game has its pads back
print("sync ok")

# 5. sync with a local port: port 1 keeps its own pad, read by read, and the Link is told
w32(0x7C, 0); w32(0x78, 7); w32(MB + 8, 7)
slot(7, 0x11111111, 0x00005500, 0, 0)
got = poll(READ, 0x113)
assert got[4:8] == bytes.fromhex("12345678") and got[12:16] == bytes.fromhex("00005500") and got[2] == 4, got.hex()
assert r32(MB + 0x900 + 7 * 4) == 0x12345678 and r32(MB + 8) == 8
slot(8, 0, 0, 0, 0)
poll(broken, 0x113)                                                    # the pad is asleep: nothing held, and said so
got = bytes(uc.mem_read(BLOCK, 64))
assert got[4:8] == bytes(4) and got[2] == 4 and r32(MB + 0x900 + 8 * 4) == 0 and r32(MB + 8) == 9
# the player at the console may be any port of the game: port 2 local takes port 1's pad
slot(9, 0x22220000, 0, 0, 0)
got = poll(READ, 0x123)
assert got[4:8] == bytes.fromhex("22220000") and got[12:16] == bytes.fromhex("12345678") and got[10] == 4, got.hex()
assert r32(MB + 0x900 + 9 * 4) == 0x12345678 and r32(MB + 8) == 10
print("local ok")
