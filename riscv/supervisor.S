/*
 * supervisor.S - tiny M-mode "kernel" that runs on the RP2350's Hazard3
 * RISC-V core 1 while the Arm Cortex-M33 core 0 runs Wi-Fi and the web UI.
 *
 * Job: run the user's program in U-mode (user mode), sandboxed by the PMP,
 * and hand every trap (ecall, ebreak, fault, timer tick) back to core 0.
 * All of the "smart" work (ecall services, single-stepping, breakpoints)
 * is done by core 0 in C. This file only has to be small and correct.
 *
 * Protocol (see src/rv_shared.h):
 *   - core 0 launches us through the bootrom handshake with sp = ctx block
 *   - we report EVT_READY, then wait for commands on the SIO FIFO
 *   - CMD_RESUME: load the user registers from ctx, arm the timer, mret
 *   - any trap: save registers + mcause/mepc into ctx, report EVT_TRAP
 *     (timer ticks with CTXF_AUTORESUME set and no stop request are handled
 *      silently so long runs go at full speed)
 *
 * Position independent: core 0 copies this blob anywhere in SRAM. Only
 * pc-relative (lla) addressing is used for our own symbols.
 *
 * Built with:  see riscv/build_supervisor.sh  (clang/lld, rv32ima_zicsr)
 */

#include "rv_shared.h"

#define SIO_BASE        0xd0000000
#define SIO_FIFO_ST     0x050
#define SIO_FIFO_WR     0x054
#define SIO_FIFO_RD     0x058
#define SIO_MTIME       0x1b0
#define SIO_MTIMEH      0x1b4
#define SIO_MTIMECMP    0x1b8
#define SIO_MTIMECMPH   0x1bc

#define MSTATUS_MIE     0x00000008
#define MSTATUS_MPIE    0x00000080
#define MSTATUS_MPP     0x00001800
#define MSTATUS_MPRV    0x00020000
#define MSTATUS_TW      0x00200000
#define MIE_MTIE        0x00000080
#define MCAUSE_MTI      0x80000007

    .option norvc
    .option norelax

    .section .text.start, "ax"
    .globl _start
_start:
    /* The bootrom put the "stack pointer" we sent into sp: it is the ctx. */
    csrw    mscratch, sp
    lla     t0, trap_entry
    csrw    mtvec, t0                   /* direct mode (trap_entry is 4-aligned) */

    li      t0, MSTATUS_MIE | MSTATUS_MPRV
    csrc    mstatus, t0                 /* no interrupts in M-mode, no MPRV   */
    li      t0, MSTATUS_TW
    csrs    mstatus, t0                 /* wfi in U-mode -> illegal instr     */

    csrw    mcountinhibit, zero         /* resets to 0x5 (counters frozen)    */
    li      t0, 5                       /* CY | IR: rdcycle/rdinstret in U    */
    csrw    mcounteren, t0

    csrw    mie, zero
    jal     apply_pmp
    jal     timer_disarm
    li      t0, MIE_MTIE                /* only the machine timer interrupt   */
    csrw    mie, t0

    li      t0, SUPERVISOR_VERSION
    sw      t0, CTX_VERSION(sp)
    li      a0, EVT_READY
    j       send_evt

/* ---------------------------------------------------------------------- */
/* Wait for a command from core 0.                                         */
idle:
    csrr    sp, mscratch
    li      t3, SIO_BASE
1:  lw      t0, SIO_FIFO_ST(t3)
    andi    t0, t0, 1                   /* VLD: something to read             */
    beqz    t0, 1b
    lw      a0, SIO_FIFO_RD(t3)
    fence   rw, rw                      /* see core 0's ctx writes            */

    li      t1, CMD_RESUME
    beq     a0, t1, enter_user
    li      t1, CMD_PING
    beq     a0, t1, do_ping
    li      t1, CMD_APPLY
    beq     a0, t1, do_apply
    li      a0, EVT_BADCMD
    j       send_evt

do_ping:
    li      a0, EVT_PONG
    j       send_evt

do_apply:
    jal     apply_pmp
    li      a0, EVT_PONG
    j       send_evt

/* Send a0 to core 0, then go back to idle. */
send_evt:
    fence   rw, rw                      /* ctx writes visible before the event */
    li      t3, SIO_BASE
1:  lw      t0, SIO_FIFO_ST(t3)
    andi    t0, t0, 2                   /* RDY: space to write                */
    beqz    t0, 1b
    sw      a0, SIO_FIFO_WR(t3)
    j       idle

/* ---------------------------------------------------------------------- */
/* PMP: regions 0..3 come from the ctx block (core 0 computes them).       */
/* Regions 4..7 off. Hardwired regions 8..10 (ROM/peripherals for U-mode)  */
/* are overridden by core 0's region 3, a deny-everything NAPOT region.    */
apply_pmp:
    csrw    pmpcfg0, zero
    csrw    pmpcfg1, zero
    lw      t0, CTX_PMPADDR0(sp)
    csrw    pmpaddr0, t0
    lw      t0, CTX_PMPADDR1(sp)
    csrw    pmpaddr1, t0
    lw      t0, CTX_PMPADDR2(sp)
    csrw    pmpaddr2, t0
    lw      t0, CTX_PMPADDR3(sp)
    csrw    pmpaddr3, t0
    lw      t0, CTX_PMPCFG0(sp)
    csrw    pmpcfg0, t0
    ret

timer_disarm:
    li      t3, SIO_BASE
    li      t4, -1
    sw      t4, SIO_MTIMECMPH(t3)
    sw      t4, SIO_MTIMECMP(t3)
    ret

/* ---------------------------------------------------------------------- */
/* Enter user mode at ctx.pc with the registers stored in ctx.             */
enter_user:
    csrr    sp, mscratch

    /* arm the timer: MTIMECMP = MTIME + slice (64-bit) */
    li      t3, SIO_BASE
    lw      t4, CTX_SLICE(sp)
1:  lw      t1, SIO_MTIMEH(t3)
    lw      t0, SIO_MTIME(t3)
    lw      t2, SIO_MTIMEH(t3)
    bne     t1, t2, 1b
    add     t0, t0, t4
    sltu    t5, t0, t4
    add     t1, t1, t5
    li      t5, -1
    sw      t5, SIO_MTIMECMPH(t3)       /* no spurious match while updating   */
    sw      t0, SIO_MTIMECMP(t3)
    sw      t1, SIO_MTIMECMPH(t3)

    lw      t0, CTX_PC(sp)
    csrw    mepc, t0
    li      t0, MSTATUS_MPP             /* MPP = 0 -> return to U-mode        */
    csrc    mstatus, t0
    li      t0, MSTATUS_MPIE            /* RP2350-E7: U-mode honours MIE, so  */
    csrs    mstatus, t0                 /* MPIE must be set before the mret   */

    lw      t0, CTX_SEGS(sp)
    addi    t0, t0, 1
    sw      t0, CTX_SEGS(sp)

    /* snapshot the counters as late as possible */
    csrr    t0, mcycle
    sw      t0, CTX_T_CYC(sp)
    csrr    t0, minstret
    sw      t0, CTX_T_INS(sp)

    lw      x1,  4(sp)
    lw      x3,  12(sp)
    lw      x4,  16(sp)
    lw      x5,  20(sp)
    lw      x6,  24(sp)
    lw      x7,  28(sp)
    lw      x8,  32(sp)
    lw      x9,  36(sp)
    lw      x10, 40(sp)
    lw      x11, 44(sp)
    lw      x12, 48(sp)
    lw      x13, 52(sp)
    lw      x14, 56(sp)
    lw      x15, 60(sp)
    lw      x16, 64(sp)
    lw      x17, 68(sp)
    lw      x18, 72(sp)
    lw      x19, 76(sp)
    lw      x20, 80(sp)
    lw      x21, 84(sp)
    lw      x22, 88(sp)
    lw      x23, 92(sp)
    lw      x24, 96(sp)
    lw      x25, 100(sp)
    lw      x26, 104(sp)
    lw      x27, 108(sp)
    lw      x28, 112(sp)
    lw      x29, 116(sp)
    lw      x30, 120(sp)
    lw      x31, 124(sp)
    lw      x2,  8(sp)                  /* user sp last; mscratch keeps ctx   */
    mret

/* ---------------------------------------------------------------------- */
/* Every trap lands here (exceptions from U-mode and the timer interrupt). */
    .balign 4
trap_entry:
    csrrw   sp, mscratch, sp            /* sp = ctx, mscratch = user sp       */
    sw      x5, 20(sp)
    csrr    t0, mcycle                  /* counters first, for accuracy       */
    sw      x6, 24(sp)
    csrr    t1, minstret
    sw      x7, 28(sp)

    /* cycles += mcycle - T_CYC (64-bit accumulate of a 32-bit delta) */
    lw      t2, CTX_T_CYC(sp)
    sub     t0, t0, t2
    lw      t2, CTX_CYC_LO(sp)
    add     t0, t2, t0
    sltu    t2, t0, t2
    sw      t0, CTX_CYC_LO(sp)
    lw      t0, CTX_CYC_HI(sp)
    add     t0, t0, t2
    sw      t0, CTX_CYC_HI(sp)
    /* instret += minstret - T_INS */
    lw      t2, CTX_T_INS(sp)
    sub     t1, t1, t2
    lw      t2, CTX_INS_LO(sp)
    add     t1, t2, t1
    sltu    t2, t1, t2
    sw      t1, CTX_INS_LO(sp)
    lw      t1, CTX_INS_HI(sp)
    add     t1, t1, t2
    sw      t1, CTX_INS_HI(sp)

    sw      x1,  4(sp)
    sw      x3,  12(sp)
    sw      x4,  16(sp)
    sw      x8,  32(sp)
    sw      x9,  36(sp)
    sw      x10, 40(sp)
    sw      x11, 44(sp)
    sw      x12, 48(sp)
    sw      x13, 52(sp)
    sw      x14, 56(sp)
    sw      x15, 60(sp)
    sw      x16, 64(sp)
    sw      x17, 68(sp)
    sw      x18, 72(sp)
    sw      x19, 76(sp)
    sw      x20, 80(sp)
    sw      x21, 84(sp)
    sw      x22, 88(sp)
    sw      x23, 92(sp)
    sw      x24, 96(sp)
    sw      x25, 100(sp)
    sw      x26, 104(sp)
    sw      x27, 108(sp)
    sw      x28, 112(sp)
    sw      x29, 116(sp)
    sw      x30, 120(sp)
    sw      x31, 124(sp)
    csrr    t0, mscratch
    sw      t0, 8(sp)                   /* user sp                            */
    csrw    mscratch, sp                /* mscratch = ctx again               */

    csrr    t0, mepc
    sw      t0, CTX_PC(sp)
    csrr    t0, mcause
    sw      t0, CTX_CAUSE(sp)
    csrr    t2, mstatus
    sw      t2, CTX_MSTATUS(sp)

    /* A trap taken from M-mode means a bug in this file: tell core 0,
     * which will reset this core. */
    srli    t2, t2, 11
    andi    t2, t2, 3
    bnez    t2, m_fault

    jal     timer_disarm                /* clears a pending MTIP too          */

    li      t1, MCAUSE_MTI
    bne     t0, t1, report
    lw      t1, CTX_TICKS(sp)
    addi    t1, t1, 1
    sw      t1, CTX_TICKS(sp)
    lw      t1, CTX_STOP(sp)
    bnez    t1, report
    lw      t1, CTX_FLAGS(sp)
    andi    t1, t1, CTXF_AUTORESUME
    beqz    t1, report
    j       enter_user                  /* plain timer tick: keep running     */

report:
    li      a0, EVT_TRAP
    j       send_evt

m_fault:
    li      a0, EVT_MFAULT
    j       send_evt
