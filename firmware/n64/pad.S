/* Controllers decided by the Link.
 *
 * The Link writes this into the agent's control block in cart memory (+0x40000) and has the
 * agent run it once (overlay word 0x80040000, the way leave.S is started: menu's
 * src/boot/ra_agent/agent.S, revision 3). That first run installs a hook of 13 instructions
 * in the console's memory, and from then on pad_poll below runs, still straight from the
 * cart, whenever the game finds the SI interrupt pending.
 *
 * Where the hook goes: libultra's exception handler looks at the pending RCP interrupts once
 * per pass, with
 *     lui s1, 0xA430
 *     lw  s1, 8(s1)          MI_INTR
 * and acts on that one look. The Link finds this pair in the ROM and gives its address in
 * RAM (mailbox +0x18); the pair becomes a jump to the hook, which takes the look itself and
 * comes here first when the SI is in it. So the game never acts on an SI interrupt this has
 * not seen. (A hook in front of the handler looked too early: an SI transfer ending in the
 * few microseconds between its look and the handler's went to the game alone, about once in
 * 700 reads on a console. That is one read answered by the real pads and not counted, and
 * the end of any game kept in step over a network.)
 * At that point the handler has saved the interrupted thread whole: only k0 (the thread),
 * k1, s0, s1 and t0 are in use, everything else is free.
 *
 * A game reads its controllers by having the PIF fill a 64-byte block (SI DMA) and looking
 * at it once the SI interrupt says it arrived. pad_poll gets there first and rewrites the
 * answers in that block: the ports in the mask answer as a controller without a pak whose
 * buttons are the ones the Link gives, the other ports as empty. What the pad really
 * plugged into port 1 said goes to the Link.
 *
 *   live  the buttons are the four words at +0x20 of the mailbox, whenever read
 *   sync  the buttons of the game's n-th read are slot n & 63 of the ring, and the game
 *         does not go on until the Link has put them there. This is how emulators play
 *         over a network: everyone applies the same buttons at the same read.
 *         A port marked local gets what the pad plugged into port 1 said, whichever port
 *         the player at the console has in the game (nothing held when the pad did not
 *         answer), so that player feels no delay; what it was at read n goes to the Link in
 *         a second ring, for the other players to apply at their read n.
 *
 * Mailbox, at +0x1000 from here (L: written by the Link, C: by the console):
 *   +0x00 L  0: hands off. Bits 0-3: ports played, bits 4-7: of those, local ones, bit 8: sync
 *   +0x04 C  0x600D0001 once the hook is in
 *   +0x08 C  controller reads answered so far
 *   +0x0C C  what the pad in port 1 said at the last of them (0xFFFFFFFF: no pad)
 *   +0x10 C  CPU ticks (46.875 MHz) the last of them took
 *   +0x18 L  where in RAM the game's "lui s1, 0xA430" is
 *   +0x20 L  live: the buttons of ports 1-4, as the controller sends them (buttons, X, Y)
 *   +0x100 L sync: 64 slots of 32 bytes: +0 the four ports, +16 the read they are for
 *            (the Link writes a slot in one go, and this reads the number first)
 *   +0x900 C sync: what the local port's pad said at read n, in word n & 63 (written before
 *            the count at +0x08 moves on; one local port)
 *
 * Code run from the cart cannot write to the cart: the fetch of the next instruction would
 * meet the write on the bus. So a write goes in the delay slot of a jump to the hook's wait
 * (WAIT, in RAM), which comes back here when the PI is idle again.
 *
 * ponytail: commands 0, 1 and 0xFF only. A controller pak in a played port is not answered
 * for (the game is told there is none), and a game that builds its own block in an unusual
 * way gets what its bytes say. Games whose handler does not have that pair in the first
 * megabyte of the ROM are not supported. Built by scripts/build_stubs.sh into src/pad_stub.h.
 */
.set noreorder
.set noat

#define ST_OVL    0x0048          /* the agent's: the request that started pad_install */
#define WAIT      0x0058          /* RAM: wait for the PI, then jr t9 (t1, t2 lost) */
#define ST_POLL   0x0078          /* reads answered */
#define ST_LOST   0x007C          /* non-zero: sync given up, the game has its own pads back */
#define HOOK      0x01E8          /* RAM: the look at MI_INTR; here when the SI is in it */
#define BACK      0x01F8          /* RAM: j to the game, after its pair */
#define HERE      0xB384          /* this code is at 0xB3840000: the control block's +0x40000 */
#define MB        0x1000
#define NO_PAK    0x00            /* status of a controller without a pak, as emulators give it */
#define SEEN      0xA5            /* byte 62 of a block already answered */

/* Word \reg to the cart address in \base (a register this does not use). Lost: t1, t2, t9 and \tmp. */
.macro CARTWB reg, base, tmp
97: lui   $t9, %hi(97b + 24)
    addiu $t9, $t9, %lo(97b + 24)
    lui   \tmp, 0x8000
    ori   \tmp, \tmp, WAIT
    jr    \tmp
     sw   \reg, 0(\base)
.endm

/* Word \reg to the mailbox at \off. Lost: t1, t2, t9 and \tmp. */
.macro CARTW reg, off, tmp
98: lui   $t9, %hi(98b + 24)
    addiu $t9, $t9, %lo(98b + 24)
    lui   \tmp, 0x8000
    ori   \tmp, \tmp, WAIT
    jr    \tmp
     sw   \reg, (MB + \off - (98b - pad_start + 24))($t9)
.endm

.text
.global pad_start
pad_start:
    lui   $t1, 0xA460               /* from the agent k1 is the PI's address, from the hook the thread's SR */
    beq   $t1, $k1, pad_install
     nop

/* From the hook. In use by the game: k0 k1 s0 s1 t0. Here:
 * a3 block, a0 bytes left, a1 this channel's buttons, a2 flags, t3 RAM, t4 t5 t6 scratch,
 * t7 local ports (one shift right per channel), at what this channel's port said of itself,
 * s2 what the pad in port 1 said (0 when it did not answer),
 * t8 Count at the start, v0 v1 the PI's address registers (handed back as found). */
pad_poll:
    mfc0  $t8, $9
    lui   $t3, 0x8000
    lui   $t5, 0xA460
    lw    $v0, 0x00($t5)
    lw    $v1, 0x04($t5)
    lui   $t5, 0xA480
    lw    $a3, 0x00($t5)            /* SI_DRAM_ADDR: after a transfer a console leaves it */
    addiu $a3, $a3, -0x38           /* at the block's last 8 bytes (seen on one; emulators differ) */
    sll   $a3, $a3, 8
    srl   $a3, $a3, 8
    or    $a3, $a3, $t3             /* through the cache, where the game will look */
    lbu   $t4, 63($a3)
    andi  $t4, $t4, 1
    bnez  $t4, out                  /* "run these": the block on its way to the PIF */
     lbu  $t4, 62($a3)
    xori  $t4, $t4, SEEN
    beqz  $t4, out                  /* answered already */
     lui  $t6, HERE
    lw    $a2, MB($t6)              /* (PI read) */
    beqz  $a2, out
     lw   $a1, ST_LOST($t3)
    bnez  $a1, out
     andi $a1, $a2, 0x100
    bnez  $a1, 1f
     ori  $a1, $t6, MB + 0x20       /* live */
    lui   $t4, 0x8000
    b     2f
     or   $a2, $a2, $t4             /* bit 31: nothing to wait for */
1:  lw    $a1, ST_POLL($t3)
    andi  $a1, $a1, 63
    sll   $a1, $a1, 5
    addu  $a1, $a1, $t6
    addiu $a1, $a1, MB + 0x100      /* this read's slot */
2:  srl   $t7, $a2, 4
    andi  $t7, $t7, 0x0F            /* local ports */
    andi  $t4, $a2, 0x0F            /* low byte from here on, one shift right per channel: */
    srl   $a2, $a2, 8               /*   bit 0 played, bit 4 one of the four ports, bit 7 port 1 */
    sll   $a2, $a2, 8
    or    $a2, $a2, $t4
    ori   $a2, $a2, 0xF0
    ori   $a0, $zero, 63

loop:
    blez  $a0, done
     lbu  $t5, 0($a3)               /* bytes to send, or a mark */
    xori  $t6, $t5, 0xFE
    beqz  $t6, done                 /* end */
     xori $t6, $t5, 0xFF
    bnez  $t6, 1f
     nop
    addiu $a3, $a3, 1               /* filler */
    b     loop
     addiu $a0, $a0, -1
1:  beqz  $t5, skip                 /* channel without a command */
     xori $t6, $t5, 0xFD
    beqz  $t6, skip                 /* channel reset */
     andi $t5, $t5, 0x3F
    lbu   $t6, 1($a3)               /* bytes to get, and since the read the error bits */
    andi  $t4, $a2, 0x10
    beqz  $t4, next                 /* the cartridge's channel */
     slti $t4, $a0, 7
    bnez  $t4, done                 /* no room left for an answer: not a block we know */
     andi $t4, $a2, 1
    bnez  $t4, played
     nop
    ori   $t4, $t6, 0x80            /* nobody on this port: nothing answered */
    b     next
     sb   $t4, 1($a3)
played:
    andi  $at, $t6, 0xC0            /* what the port itself said: nothing, or not what was asked */
    andi  $t6, $t6, 0x3F
    sb    $t6, 1($a3)               /* a controller answered */
    xori  $t4, $t5, 1
    bnez  $t4, next
     lbu  $t4, 2($a3)               /* the command */
    sll   $t4, $t4, 8
    or    $t4, $t4, $t6
    xori  $t4, $t4, 0x0104
    beqz  $t4, read                 /* 1: buttons, 4 bytes */
     xori $t4, $t4, 0x0104 ^ 0x0003
    beqz  $t4, status               /* 0: who are you, 3 bytes */
     xori $t4, $t4, 0x0003 ^ 0xFF03
    bnez  $t4, next                 /* 0xFF: the same after a reset */
     nop
status:
    ori   $t4, $zero, 0x05          /* a standard controller */
    sb    $t4, 3($a3)
    sb    $zero, 4($a3)
    ori   $t4, $zero, NO_PAK
    b     next
     sb   $t4, 5($a3)
read:
    bltz  $a2, 3f
     nop
    lw    $t6, ST_POLL($t3)         /* sync: not before the Link has this read's buttons */
    lui   $t4, 0x0004               /* about four seconds */
1:  ori   $t5, $a1, 0x1F
    lw    $t5, -15($t5)             /* the read this slot is for (PI read) */
    beq   $t5, $t6, 2f
     addiu $t4, $t4, -1
    bnez  $t4, 1b
     nop
    ori   $t4, $zero, 1             /* the Link is gone: play on alone, with what the slot holds */
    sw    $t4, ST_LOST($t3)
2:  lui   $t5, 0x8000
    or    $a2, $a2, $t5
3:  andi  $t4, $a2, 0x80
    beqz  $t4, 9f
     nop
    lwl   $s2, 3($a3)               /* port 1: remember what the real pad said... */
    lwr   $s2, 6($a3)
    bnezl $at, 9f
     or   $s2, $zero, $zero         /* ...or nothing held, when it did not answer */
9:  andi  $t4, $t7, 1
    beqz  $t4, 6f
     nop
    or    $t4, $s2, $zero           /* a local port: the real pad's answer stands */
    swl   $t4, 3($a3)
    swr   $t4, 6($a3)
    lw    $t6, ST_POLL($t3)         /* and goes to the Link, by read */
    andi  $t6, $t6, 63
    sll   $t6, $t6, 2
    lui   $t5, HERE
    addu  $t6, $t6, $t5
    addiu $t6, $t6, MB + 0x900
    CARTWB $t4, $t6, $t5
    b     8f
     nop
6:  andi  $t4, $a2, 0x80
    beqz  $t4, 4f
     nop
    lwl   $t4, 3($a3)               /* port 1: the real pad, for the Link */
    lwr   $t4, 6($a3)
    bnezl $at, 5f
     addiu $t4, $zero, -1           /* no pad, or no answer worth the name */
5:  CARTW $t4, 0x0C, $t5
4:  lw    $t4, 0($a1)               /* (PI read) */
    swl   $t4, 3($a3)
    swr   $t4, 6($a3)
8:  lui   $t5, 0x4000
    or    $a2, $a2, $t5             /* bit 30: this block was a read */
    ori   $t5, $zero, 1
    ori   $t6, $zero, 4
next:
    andi  $t6, $t6, 0x3F
    addu  $t5, $t5, $t6
    addiu $t5, $t5, 2
    addu  $a3, $a3, $t5
    b     channel
     subu $a0, $a0, $t5
skip:
    addiu $a3, $a3, 1
    addiu $a0, $a0, -1
channel:
    srl   $t7, $t7, 1
    andi  $t5, $a2, 0xFF
    xor   $a2, $a2, $t5
    srl   $t5, $t5, 1
    or    $a2, $a2, $t5
    b     loop
     addiu $a1, $a1, 4

done:
    sll   $t4, $a2, 1
    bgez  $t4, out
     lui  $t5, 0xA480
    lw    $a3, 0x00($t5)
    addiu $a3, $a3, -0x38
    sll   $a3, $a3, 8
    srl   $a3, $a3, 8
    or    $a3, $a3, $t3
    ori   $t4, $zero, SEEN
    sb    $t4, 62($a3)
    lw    $t4, ST_POLL($t3)
    addiu $t4, $t4, 1
    sw    $t4, ST_POLL($t3)
    CARTW $t4, 0x08, $t5
    mfc0  $t4, $9
    subu  $t4, $t4, $t8
    CARTW $t4, 0x10, $t5
out:
    lui   $t5, 0xA460
    sw    $v0, 0x00($t5)
    sw    $v1, 0x04($t5)
    lui   $t9, 0x8000
    ori   $t9, $t9, BACK
    jr    $t9                       /* on with the game's handler */
     nop

/* From the agent: k0 0x80000000, k1 0xA4600000, t0-t3 saved and the PI idle. Runs every
 * frame until the Link takes the request back, so: nothing done twice. Ends in the agent's
 * hand_back, which restores t0-t3. */
pad_install:
    lui   $t1, HERE
    lw    $t3, MB + 0x18($t1)       /* where the game looks at MI_INTR (PI read) */
    srl   $t0, $t3, 24
    xori  $t0, $t0, 0x80
    andi  $t1, $t3, 3
    or    $t0, $t0, $t1
    bnez  $t0, 3f                   /* not an address in RAM */
     nop
    lw    $t0, 0($t3)
    lw    $t1, 4($t3)
    lui   $t2, 0x3C11
    ori   $t2, $t2, 0xA430          /* lui s1, 0xA430 */
    beq   $t1, $t2, 4f
     lui  $t2, 0x8E31
    ori   $t2, $t2, 0x0008          /* lw s1, 8(s1) */
    bne   $t1, $t2, 3f              /* not the pair, and not our jump with the lui after it */
     lui  $t2, 0x3C11
    ori   $t2, $t2, 0xA430
    bne   $t0, $t2, 3f
     lui  $t1, %hi(hook)
    addiu $t1, $t1, %lo(hook)
1:  lw    $t2, 0($t1)               /* where (PI read) */
    beqz  $t2, 5f
     lw   $t0, 4($t1)               /* what (PI read) */
    sw    $t0, 0($t2)
    cache 0x19, 0($t2)              /* to RAM */
    cache 0x10, 0($t2)              /* and out of the instruction cache */
    b     1b
     addiu $t1, $t1, 8
5:  addiu $t0, $t3, 8               /* the way back: j to what follows the pair */
    sll   $t0, $t0, 4
    srl   $t0, $t0, 6
    lui   $t2, 0x0800
    or    $t0, $t0, $t2
    sw    $t0, BACK($k0)
    cache 0x19, BACK($k0)
    cache 0x10, BACK($k0)
    lui   $t0, 0x3C11               /* the pair: j HOOK with the lui in its delay slot */
    ori   $t0, $t0, 0xA430
    sw    $t0, 4($t3)
    lui   $t0, 0x0800
    ori   $t0, $t0, HOOK >> 2
    sw    $t0, 0($t3)
    cache 0x19, 0($t3)
    cache 0x10, 0($t3)
    cache 0x19, 4($t3)
    cache 0x10, 4($t3)
    b     2f
     nop
4:  lui   $t2, 0x0800               /* in already? */
    ori   $t2, $t2, HOOK >> 2
    bne   $t0, $t2, 3f
     nop
2:  dmtc0 $t9, $30                  /* t9 is the game's here: ErrorEPC keeps it meanwhile */
    lui   $t0, 0x600D
    ori   $t0, $t0, 0x0001
    CARTW $t0, 0x04, $k0
    dmfc0 $t9, $30
3:  lui   $k0, 0x8000
    sw    $zero, ST_OVL($k0)        /* until the agent reads the request again */
    lui   $k1, 0xA460
    ori   $t0, $k0, 0x0130          /* the agent's hand_back */
    jr    $t0
     nop

/* The hook: where each word goes, and the word. The branches are written for the place
 * they run at. */
hook:
    .word 0x80000000 + WAIT
    lui   $t1, 0xA460
    .word 0x80000000 + WAIT + 4
    lw    $t2, 0x10($t1)            /* PI_STATUS */
    .word 0x80000000 + WAIT + 8
    andi  $t2, $t2, 3
    .word 0x80000000 + WAIT + 12
    bnez  $t2, . - 8
    .word 0x80000000 + WAIT + 16
    nop
    .word 0x80000000 + WAIT + 20
    jr    $t9
    .word 0x80000000 + WAIT + 24
    nop
    .word 0x80000000 + ST_POLL
    .word 0
    .word 0x80000000 + ST_LOST
    .word 0
    .word 0x80000000 + HOOK         /* (s1 is 0xA4300000: the game's lui ran in the jump's delay slot) */
    lw    $s1, 0x08($s1)            /* MI_INTR: the look the game acts on */
    .word 0x80000000 + HOOK + 4
    andi  $t1, $s1, 0x02            /* SI */
    .word 0x80000000 + HOOK + 8
    bnez  $t1, . - (HOOK + 8 - WAIT)
    .word 0x80000000 + HOOK + 12
    lui   $t9, HERE                 /* (delay slot) pad_poll */
    .word 0x80000000 + BACK + 4     /* (BACK itself, the j to what follows the pair, is made at install) */
    nop
    .word 0
