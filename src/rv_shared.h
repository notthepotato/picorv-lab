/*
 * rv_shared.h - layout shared by the Arm core 0 firmware (C) and the RISC-V
 * core 1 supervisor (assembly, riscv/supervisor.S).
 *
 * Core 0 owns a small "context block" in SRAM. Core 1's supervisor keeps a
 * pointer to it in mscratch, saves the user program's registers into it on
 * every trap, and loads them back from it before returning to user mode.
 *
 * Everything here must stay plain #defines so the assembler can include it.
 */
#ifndef RV_SHARED_H
#define RV_SHARED_H

/* ---- context block byte offsets -------------------------------------- */
#define CTX_X0          0       /* x0..x31, 4 bytes each (x0 slot unused)   */
#define CTX_PC          128     /* user pc (mepc)                            */
#define CTX_CAUSE       132     /* mcause of the last trap                   */
#define CTX_MSTATUS     136     /* mstatus at the last trap (debug)          */
#define CTX_FLAGS       140     /* core 0 -> core 1: CTXF_* bits             */
#define CTX_STOP        144     /* core 0 -> core 1: nonzero = stop asap     */
#define CTX_SLICE       148     /* timer slice length in MTIME ticks (us)    */
#define CTX_CYC_LO      152     /* accumulated user-mode cycles (64-bit)     */
#define CTX_CYC_HI      156
#define CTX_INS_LO      160     /* accumulated user-mode instret (64-bit)    */
#define CTX_INS_HI      164
#define CTX_SEGS        168     /* number of entries into user mode          */
#define CTX_T_CYC       172     /* scratch: mcycle when user mode was entered */
#define CTX_T_INS       176     /* scratch: minstret when user mode entered   */
#define CTX_TICKS       180     /* timer ticks taken (liveness heartbeat)     */
#define CTX_PMPADDR0    184     /* PMP setup, applied by the supervisor       */
#define CTX_PMPADDR1    188
#define CTX_PMPADDR2    192
#define CTX_PMPADDR3    196
#define CTX_PMPCFG0     200
#define CTX_VERSION     204     /* written by core 1 at boot                  */
#define CTX_SIZE        256

/* CTX_FLAGS bits */
#define CTXF_AUTORESUME 1       /* on a timer tick, resume user code silently */

/* ---- mailbox words (SIO FIFO) ----------------------------------------- */
/* core 0 -> core 1 */
#define CMD_RESUME      0x52554E21  /* "RUN!"  enter user mode from ctx    */
#define CMD_PING        0x50494E47  /* "PING"  -> EVT_PONG                 */
#define CMD_APPLY       0x41504C59  /* "APLY"  re-apply PMP from ctx       */
/* core 1 -> core 0 */
#define EVT_READY       0x52454459  /* "REDY"  supervisor booted           */
#define EVT_TRAP        0x54524150  /* "TRAP"  user code trapped, see ctx  */
#define EVT_PONG        0x504F4E47  /* "PONG"                              */
#define EVT_MFAULT      0x4D464C54  /* "MFLT"  trap while in M-mode (bug)  */
#define EVT_BADCMD      0x42414443  /* "BADC"  unknown command             */

#define SUPERVISOR_VERSION 1

#endif
