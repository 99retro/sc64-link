#!/usr/bin/env python3
"""Check firmware/n64/leave.S without a console: run it in an emulated MIPS CPU with the
console's registers stubbed and print what it writes, in which order, and how it ends
(the bootloader's IPL3 in DMEM, the registers of a reset, a jump to 0xA4000040).

    firmware/scripts/build_leave.sh
    uv run --with unicorn tools/check_leave.py [firmware/.pio/n64/leave.bin] [osTvType 0|1|2]

It checks the flow of the routine, not the console: only a console tells whether a game
can be left this way.
"""
import os
import struct
import sys
from unicorn import *
from unicorn.mips_const import *

code = open(sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(__file__), "..", "firmware", ".pio", "n64", "leave.bin"), "rb").read()
PART2 = code.index(bytes.fromhex("3c10a460"))   # leave_imem: lui $s0, 0xA460
uc = Uc(UC_ARCH_MIPS, UC_MODE_MIPS32 | UC_MODE_BIG_ENDIAN)
PAGE = 0x1000
def phys(a): return a & 0x1FFFFFFF
regions = {0x00000000: 0x400000, 0x04000000: 0x2000, 0x04040000: PAGE, 0x04080000: PAGE, 0x04100000: PAGE, 0x04300000: PAGE,
           0x04400000: PAGE, 0x04500000: PAGE, 0x04600000: PAGE, 0x04800000: PAGE, 0x10000000: 0x2000, 0x13830000: PAGE, 0x1FFF0000: PAGE}
mapped = []
for base, size in regions.items():
    uc.mem_map(base, size)
START = 0xB3830000
uc.mem_write(phys(START), code)
ipl3 = bytes((i * 7 + 3) & 0xFF for i in range(0x1000))
uc.mem_write(0x10000000, ipl3)
uc.mem_write(0x300, struct.pack(">I", int(sys.argv[2]) if len(sys.argv) > 2 else 2))   # osTvType
uc.mem_write(0x04400010, struct.pack(">I", 0x100))       # VI_CURRENT: mid-frame, never line 0 -> the bounded wait
uc.mem_write(0x0410000C, struct.pack(">I", 0x40))        # DPC_STATUS: busy forever -> the bounded wait
writes, from_imem = [], [0]
def on_write(uc, access, address, size, value, data):
    a = phys(address)
    if 0x04001000 <= a < 0x04002000 or 0x04000040 <= a < 0x04001000: return
    writes.append((a, value & 0xFFFFFFFF, uc.reg_read(UC_MIPS_REG_PC)))
uc.hook_add(UC_HOOK_MEM_WRITE, on_write)
polls = [0]
def on_read(uc, access, address, size, value, data):
    a = phys(address)
    if a == 0x04600010:                 # PI_STATUS: busy for the first read after each write to the cart, then idle
        uc.mem_write(a, bytes(4))
    if a == 0x1FFF0000:                 # SC64 SCR: busy twice after a command, then done
        polls[0] += 1
        uc.mem_write(a, struct.pack(">I", 0x80000000 if polls[0] % 3 else 0))
uc.hook_add(UC_HOOK_MEM_READ, on_read)
def on_bad(uc, access, address, size, value, data):
    print("UNMAPPED", access, hex(address), "pc", hex(uc.reg_read(UC_MIPS_REG_PC))); return False
uc.hook_add(UC_HOOK_MEM_UNMAPPED, on_bad)
try:
    uc.emu_start(START, 0xA4000040, count=5_000_000)
except UcError as e:
    print("stopped:", e, "pc", hex(uc.reg_read(UC_MIPS_REG_PC)))
pc = uc.reg_read(UC_MIPS_REG_PC)
print("ended at pc", hex(pc))
assert pc == 0xA4000040, "did not reach the IPL3"
names = {0x0430000C: "MI_MASK", 0x04040010: "SP_STATUS", 0x0404001C: "SP_SEMAPHORE", 0x04080000: "SP_PC", 0x04500008: "AI_CONTROL",
         0x0450000C: "AI_STATUS", 0x04800018: "SI_STATUS", 0x04300000: "MI_MODE", 0x0440000C: "VI_V_INTR", 0x04400024: "VI_H_VIDEO",
         0x04400010: "VI_CURRENT", 0x04600010: "PI_STATUS", 0x1FFF0010: "SC64 KEY", 0x1FFF0004: "SC64 DATA0", 0x1FFF0008: "SC64 DATA1",
         0x1FFF0000: "SC64 SCR"}
for a, v, at in writes:
    print("  %-12s %08X <- %08X   (pc %08X, %s)" % (names.get(a, "?"), a, v, at, "IMEM" if 0x04001000 <= phys(at) < 0x04002000 else "cart"))
imem = bytes(uc.mem_read(0x04001000, len(code) - PART2))
print("IMEM holds part 2:", imem == code[PART2:])
print("DMEM 0x40..0xFFF = cart 0x40..0xFFF:", bytes(uc.mem_read(0x04000040, 0xFC0)) == ipl3[0x40:])
for n, r in [("s3", UC_MIPS_REG_S3), ("s4", UC_MIPS_REG_S4), ("s5", UC_MIPS_REG_S5), ("s6", UC_MIPS_REG_S6), ("s7", UC_MIPS_REG_S7), ("sp", UC_MIPS_REG_SP),
             ("ra", UC_MIPS_REG_RA), ("t2", UC_MIPS_REG_T2), ("t3", UC_MIPS_REG_T3), ("t0", UC_MIPS_REG_T0), ("k1", UC_MIPS_REG_K1)]:
    print("  %s = %08X" % (n, uc.reg_read(r) & 0xFFFFFFFF), end="")
print()
