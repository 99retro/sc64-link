/* Leave the running game for the cartridge's menu, as if the console's reset button had been
 * pressed.
 *
 * The Link writes this into the agent's control block in cart memory and sets the top bit of
 * the overlay word (see the menu's src/boot/ra_agent/agent.S, revision 3). The agent then
 * jumps here, straight in cart memory, from inside an exception: exceptions masked, the PI
 * idle. Nothing returns to the game.
 *
 *   part 1  (runs from the cart)  silence the console the way the SummerCart64 bootloader
 *                                 does before it starts a game, then copy part 2 to the
 *                                 RSP's IMEM and go on there
 *   part 2  (runs from IMEM)      switch the cartridge to its bootloader (from then on the
 *                                 cart memory this came from is no longer mapped), copy the
 *                                 bootloader's IPL3 to DMEM and enter it with the registers
 *                                 the PIF leaves after a reset
 *
 * What a real reset does and this cannot: reset the RCP. So it is brought to rest instead.
 * With the game's interrupts masked nothing new is started: the RSP is given time to end
 * the task it is running (halting it half way leaves the RDP holding half a command, and
 * the menu then hangs at its first drawing: seen on a console, a minute into a race), the
 * RDP time to draw what it was handed, then sound and picture are turned off and every
 * interrupt is cleared and masked by hand. RDRAM is left as it is (reset type "NMI"), like
 * after the button.
 *
 * Position independent. Built by scripts/build_leave.sh into src/leave_stub.h.
 * Register values and order follow SummerCart64 sw/bootloader/src/boot.c and reboot.S.
 */
.set noreorder
.set noat

/* Before every access to the cart from part 2: the last write may still be on the bus. */
#define PI_WAIT  77: lw $t9, 0x10($s0); andi $t9, $t9, 3; bnez $t9, 77b; nop

.text
.global leave_start
leave_start:
    lui   $t0, 0x3400
    mtc0  $t0, $12                  /* Status: CU1 CU0 FR; interrupts off, out of the exception */
    lui   $t0, 0xA430
    ori   $t1, $zero, 0x0555
    sw    $t1, 0x0C($t0)            /* MI_MASK: every interrupt off */

    lui   $t0, 0xA404               /* (the waits from here on give up after a while) */
    lui   $t2, 0x0002
0:  lw    $t1, 0x10($t0)            /* SP_STATUS: let the RSP end its task and halt by itself */
    andi  $t1, $t1, 1
    bnez  $t1, 1f
     addiu $t2, $t2, -1
    bnez  $t2, 0b
     nop
1:  lui   $t0, 0xA410
    lui   $t2, 0x0002
4:  lw    $t1, 0x0C($t0)            /* DPC_STATUS: and the RDP draw all it was given */
    andi  $t1, $t1, 0x0160          /* DMA busy, command busy, pipe busy */
    beqz  $t1, 5f
     addiu $t2, $t2, -1
    bnez  $t2, 4b
     nop
5:  lui   $t0, 0xA404
    lui   $t1, 0x00AA
    ori   $t1, $t1, 0xAAAE
    sw    $t1, 0x10($t0)            /* SP_STATUS: halt; clear break, single step, interrupt, signals */
1:  lw    $t1, 0x18($t0)            /* SP_DMA_BUSY */
    bnez  $t1, 1b
     nop
    sw    $zero, 0x1C($t0)          /* SP_SEMAPHORE */
    lui   $t0, 0xA408
    sw    $zero, 0x00($t0)          /* SP_PC */

    lui   $t0, 0xA450
    sw    $zero, 0x08($t0)          /* AI_CONTROL: stop playing */
    sw    $zero, 0x0C($t0)          /* AI_STATUS: clear its interrupt */

    lui   $t0, 0xA480
    lui   $t2, 0x0001
2:  lw    $t1, 0x18($t0)            /* SI_STATUS: a controller read in flight */
    andi  $t1, $t1, 3
    beqz  $t1, 3f
     addiu $t2, $t2, -1
    bnez  $t2, 2b
     nop
3:  sw    $zero, 0x18($t0)          /* clear its interrupt */

    lui   $t0, 0xA410
    ori   $t1, $zero, 0x0015
    sw    $t1, 0x0C($t0)            /* DPC_STATUS: commands from RDRAM, not frozen, not flushing */
    lui   $t0, 0xA430
    ori   $t1, $zero, 0x0800
    sw    $t1, 0x00($t0)            /* MI_MODE: clear the RDP's interrupt, which has no other switch */

    lui   $t0, 0xA440
    lui   $t2, 0x0001
6:  lw    $t1, 0x10($t0)            /* VI_CURRENT: wait for the top of a field */
    srl   $t1, $t1, 1
    beqz  $t1, 7f
     addiu $t2, $t2, -1
    bnez  $t2, 6b
     nop
7:  ori   $t1, $zero, 0x03FF
    sw    $t1, 0x0C($t0)            /* VI_V_INTR: never */
    sw    $zero, 0x24($t0)          /* VI_H_VIDEO: black picture, sync kept */
    sw    $zero, 0x10($t0)          /* VI_CURRENT: clear its interrupt */

    lui   $t0, 0xA460
    ori   $t1, $zero, 3
    sw    $t1, 0x10($t0)            /* PI_STATUS: reset, clear its interrupt */

    bal   here
     lui  $t1, 0xA400
here:
    addiu $t0, $ra, leave_imem - here
    ori   $t1, $t1, 0x1000          /* SP IMEM: free now that the RSP is halted */
    ori   $t2, $zero, (leave_end - leave_imem) / 4
    move  $t4, $t1
8:  lw    $t3, 0($t0)
    addiu $t0, $t0, 4
    sw    $t3, 0($t1)
    addiu $t2, $t2, -1
    bnez  $t2, 8b
     addiu $t1, $t1, 4
    jr    $t4
     nop

leave_imem:                         /* runs at 0xA4001000 */
    lui   $s0, 0xA460               /* PI */
    lui   $t0, 0xBFFF               /* SummerCart64 registers (0x1FFF0000) */
    PI_WAIT
    sw    $zero, 0x10($t0)          /* KEY: start the unlock sequence over */
    lui   $t1, 0x5F55
    ori   $t1, $t1, 0x4E4C
    PI_WAIT
    sw    $t1, 0x10($t0)
    lui   $t1, 0x4F43
    ori   $t1, $t1, 0x4B5F
    PI_WAIT
    sw    $t1, 0x10($t0)            /* registers unlocked */
10: PI_WAIT
    lw    $t1, 0x00($t0)            /* SCR: no command running */
    bltz  $t1, 10b
     nop
    PI_WAIT
    sw    $zero, 0x04($t0)          /* DATA0: config 0, BOOTLOADER_SWITCH */
    ori   $t1, $zero, 1
    PI_WAIT
    sw    $t1, 0x08($t0)            /* DATA1: on */
    ori   $t1, $zero, 0x43
    PI_WAIT
    sw    $t1, 0x00($t0)            /* SCR: 'C', CONFIG_SET */
11: PI_WAIT
    lw    $t1, 0x00($t0)
    bltz  $t1, 11b                  /* 0x10000000 is the bootloader once this ends */
     nop

    lui   $t0, 0xB000
    lui   $t1, 0xA400
    ori   $t2, $zero, 1008          /* its IPL3, 0x40..0xFFF, to DMEM */
12: PI_WAIT
    lw    $t3, 0x40($t0)
    addiu $t0, $t0, 4
    sw    $t3, 0x40($t1)
    addiu $t2, $t2, -1
    bnez  $t2, 12b
     addiu $t1, $t1, 4

    lui   $t0, 0x8000
    lw    $s4, 0x0300($t0)          /* osTvType, as the IPL3 of this console's boot left it */
    lui   $ra, 0xA400
    ori   $ra, $ra, 0x1550
    ori   $t1, $zero, 1
    beq   $s4, $t1, 14f             /* NTSC */
     ori  $s7, $zero, 1
    ori   $ra, $ra, 0x0004
    beqz  $s4, 14f                  /* PAL */
     ori  $s7, $zero, 6
    ori   $t1, $zero, 2
    beq   $s4, $t1, 14f             /* MPAL */
     ori  $s7, $zero, 4
    ori   $s4, $zero, 1             /* not a TV type: take it for NTSC */
    ori   $s7, $zero, 1
    lui   $ra, 0xA400
    ori   $ra, $ra, 0x1550
14: move  $s3, $zero                /* booting from the cartridge */
    ori   $s5, $zero, 1             /* reset type NMI: RDRAM stays as it is */
    ori   $s6, $zero, 0x3F          /* CIC seed of the bootloader (6102) */
    lui   $sp, 0xA400
    ori   $sp, $sp, 0x1FF0
    move  $at, $zero
    move  $v0, $zero
    move  $v1, $zero
    move  $a0, $zero
    move  $a1, $zero
    move  $a2, $zero
    move  $a3, $zero
    move  $t0, $zero
    move  $t1, $zero
    ori   $t2, $zero, 0x40
    move  $t4, $zero
    move  $t5, $zero
    move  $t6, $zero
    move  $t7, $zero
    move  $s0, $zero
    move  $s1, $zero
    move  $s2, $zero
    move  $t8, $zero
    move  $t9, $zero
    move  $k0, $zero
    move  $k1, $zero
    move  $gp, $zero
    move  $fp, $zero
    lui   $t3, 0xA400
    ori   $t3, $t3, 0x0040
    jr    $t3                       /* the bootloader's IPL3 */
     nop
leave_end:
