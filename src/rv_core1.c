/*
 * rv_core1.c - core 0's side of running user programs on the RISC-V core 1.
 * See rv_core1.h for the overview and riscv/supervisor.S for core 1's side.
 *
 * How the hard parts work:
 *
 *  Switching core 1 to RISC-V: hold core 1 in reset through the power-on
 *  state machine (PSM), set OTP ARCHSEL bit 1, release it. Core 1 then boots
 *  the RISC-V half of the bootrom and waits for the usual multicore launch
 *  handshake over the SIO FIFO (0, 0, 1, vector table, stack, entry). We do
 *  that handshake ourselves with timeouts instead of the SDK's blocking one,
 *  so a problem shows up as an error in the web UI instead of a hang.
 *
 *  Sandbox: the user's program runs in U-mode. Core 0 computes four PMP
 *  regions: code (R-X), data (RW-), heap+stack (RW-), and a deny-all region
 *  covering everything else. U-mode can't touch Wi-Fi memory, peripherals,
 *  the supervisor, or this file's data, and can't change CSRs.
 *
 *  Run: plant c.ebreak at each breakpoint, let core 1 run with a 1 ms timer
 *  tick. Core 1 handles ticks itself unless core 0 has asked it to stop, so
 *  the Stop button and the time limit always work, even for `j .`.
 *
 *  Step: Hazard3 has no software-visible single-step, so we decode the
 *  instruction at pc, plant c.ebreak at every place it could go next, and
 *  run. The timer is a safety net in case the prediction ever misses.
 *  Before stepping we also save the bytes the instruction is about to
 *  overwrite, which is what makes back-step work.
 *
 *  Watchdog: if core 1 ever stops answering, core 0 resets and relaunches it.
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#ifndef PICORV_HOST_TEST
#include "pico/stdlib.h"
#include "pico/rand.h"
#include "hardware/clocks.h"
#include "hardware/gpio.h"
#include "hardware/sync.h"
#include "hardware/structs/otp.h"
#include "hardware/structs/psm.h"
#include "hardware/structs/sio.h"
#include "hardware/regs/rvcsr.h"

/* ---- the few hardware registers this file touches -----------------------
 * (kept in one place so test/host_core1_test.c can emulate them) */
static inline uint32_t hw_fifo_status(void) { return sio_hw->fifo_st; }
static inline void     hw_fifo_write(uint32_t v) { sio_hw->fifo_wr = v; }
static inline uint32_t hw_fifo_read(void) { return sio_hw->fifo_rd; }
static inline void     hw_fifo_clear_flags(void) { sio_hw->fifo_st = 0xff; }
static inline void hw_core1_hold_reset(bool hold) {
    if (hold) {
        hw_set_bits(&psm_hw->frce_off, PSM_FRCE_OFF_PROC1_BITS);
        while (!(psm_hw->frce_off & PSM_FRCE_OFF_PROC1_BITS)) tight_loop_contents();
    } else {
        hw_clear_bits(&psm_hw->frce_off, PSM_FRCE_OFF_PROC1_BITS);
    }
}
/* core 0 stays Arm, core 1 becomes RISC-V (sampled when core 1 leaves reset) */
static inline void     hw_select_core1_riscv(void) { otp_hw->archsel = OTP_ARCHSEL_CORE1_BITS; }
static inline uint32_t hw_archsel_status(void) { return otp_hw->archsel_status; }
static inline uint32_t hw_mtime(void) { return sio_hw->mtime; }
static inline void hw_mtime_enable(bool fullspeed) {
    uint32_t c = sio_hw->mtime_ctrl & ~SIO_MTIME_CTRL_FULLSPEED_BITS;
    sio_hw->mtime_ctrl = c | SIO_MTIME_CTRL_EN_BITS | (fullspeed ? SIO_MTIME_CTRL_FULLSPEED_BITS : 0);
}
#else
#include "host_hal.h"   /* emulated hardware for the host test */
#endif

#include "config.h"
#include "rv_core1.h"
#include "rv_decode.h"
#include "rv_shared.h"
#include "rv_supervisor_blob.h"

/* ---- PMP encoding --------------------------------------------------------
 * RP2350-E6: Hazard3's pmpcfg R/W/X bits are transposed relative to the
 * RISC-V spec (R is bit 2, X is bit 0). The SDK register header describes
 * the implemented order, so use it rather than the spec's numbers. */
#define PMP_R       RVCSR_PMPCFG0_R0_R_BITS
#define PMP_W       RVCSR_PMPCFG0_R0_W_BITS
#define PMP_X       RVCSR_PMPCFG0_R0_X_BITS
#define PMP_NAPOT   (3u << RVCSR_PMPCFG0_R0_A_LSB)
#define NAPOT(base, size) (((base) >> 2) | (((size) >> 3) - 1u))

#define MCAUSE_ECALL_U  8u
#define MCAUSE_BREAK    3u
#define MCAUSE_MTI      0x80000007u

#define RUN_SLICE_US    1000u   /* timer tick while running             */
#define STEP_SLICE_US   2000u   /* safety net while single-stepping     */
#define C_EBREAK        0x9002u
#define EBREAK32        0x00100073u

/* ---- memory ------------------------------------------------------------- */
static uint8_t g_sandbox[SANDBOX_SIZE] __attribute__((aligned(SANDBOX_SIZE)));
static uint8_t g_text_pristine[TEXT_SIZE];  /* program text without patches */

/* The supervisor and the context block live in SCRATCH_X (SRAM8), which
 * nothing else uses in this firmware, so core 1's idle loop never competes
 * with core 0 for the main SRAM banks. */
static uint32_t g_super_ram[RV_SUPERVISOR_BLOB_WORDS]
    __attribute__((section(".scratch_x.picorv_super"), aligned(256)));
static uint32_t g_ctx_mem[CTX_SIZE / 4]
    __attribute__((section(".scratch_x.picorv_ctx"), aligned(64)));

#define CTXW(off)   (((volatile uint32_t *)g_ctx_mem)[(off) / 4])

#define SB_BASE     ((uint32_t)(uintptr_t)g_sandbox)
#define TEXT_BASE   (SB_BASE + TEXT_OFF)
#define RW_BASE     (SB_BASE + RW_OFF)
#define SB_END      (SB_BASE + SANDBOX_SIZE)
#define STACK_TOP   (SB_END - 16u)

/* ---- state -------------------------------------------------------------- */
typedef enum { C1_DOWN, C1_IDLE, C1_BUSY, C1_WAIT } c1_t;  /* WAIT: we owe it an answer */
typedef enum { OP_NONE, OP_RUN, OP_STEP, OP_STEP_THEN_RUN } op_t;
typedef enum { DEF_NONE, DEF_SLEEP, DEF_STR, DEF_BUF } def_t;

static rv_state_t S;
static rv_info_t  I;

static c1_t c1 = C1_DOWN;
static op_t op = OP_NONE;

static uint32_t text_len, heap_base, heap_limit;
static uint32_t bps[MAX_BREAKPOINTS];
static unsigned n_bps;
static uint32_t patched[MAX_BREAKPOINTS + 4];
static unsigned n_patched;

static uint64_t busy_since_us, tick_change_us, stop_time_us, run_since_us;
static uint64_t prog_load_us, last_ping_us;
static uint32_t last_ticks;
static uint64_t run_cyc0, run_ins0;
static bool     stop_requested, run_timing;
static uint8_t  stop_reason;

static uint32_t step_pc;
static rv_insn_info_t step_info;
static bool     step_store_valid;

static def_t    def;
static uint64_t def_wake_us;
static uint32_t def_addr, def_end;
static char     def_buf[48];
static size_t   def_len;

static uint32_t gpio_touched, gpio_output;
static bool     led_touched;
static uint32_t slice_run_ticks, slice_step_ticks;

/* ---- console ring buffer & messages ------------------------------------- */
#define CON_SIZE 16384u     /* power of two */
static uint8_t  con_buf[CON_SIZE];
static uint32_t con_head, con_tail;

static size_t con_used(void) { return (con_head - con_tail) & (CON_SIZE - 1u); }
static size_t con_free(void) { return CON_SIZE - 1u - con_used(); }
static void con_put(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        con_buf[con_head] = (uint8_t)s[i];
        con_head = (con_head + 1u) & (CON_SIZE - 1u);
    }
}
size_t rvc_console_pending(void) { return con_used(); }
size_t rvc_console_take(uint8_t *dst, size_t max) {
    size_t n = 0;
    while (n < max && con_tail != con_head) {
        dst[n++] = con_buf[con_tail];
        con_tail = (con_tail + 1u) & (CON_SIZE - 1u);
    }
    return n;
}

#define MSGQ 8
static struct { uint8_t lvl; char text[128]; } msgq[MSGQ];
static unsigned msg_head, msg_tail;

static void rv_msg(int lvl, const char *fmt, ...) {
    unsigned slot = msg_head % MSGQ;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msgq[slot].text, sizeof msgq[slot].text, fmt, ap);
    va_end(ap);
    msgq[slot].lvl = (uint8_t)lvl;
    msg_head++;
    if (msg_head - msg_tail > MSGQ) msg_tail = msg_head - MSGQ;  /* drop oldest */
    printf("[rv] %s\n", msgq[slot].text);
}

bool rvc_msg_take(int *level, char *buf, size_t n) {
    if (msg_tail == msg_head) return false;
    unsigned slot = msg_tail % MSGQ;
    *level = msgq[slot].lvl;
    snprintf(buf, n, "%s", msgq[slot].text);
    msg_tail++;
    return true;
}

/* ---- small helpers ------------------------------------------------------ */
static inline bool range_in(uint32_t a, uint32_t n, uint32_t base, uint32_t size) {
    return a >= base && n <= size && (a - base) <= size - n;
}
static inline bool in_text(uint32_t a, uint32_t n) { return range_in(a, n, TEXT_BASE, TEXT_SIZE); }
static inline bool in_rw(uint32_t a, uint32_t n)   { return range_in(a, n, RW_BASE, RW_SIZE); }
static inline bool in_sb(uint32_t a, uint32_t n)   { return range_in(a, n, SB_BASE, SANDBOX_SIZE); }

static inline uint32_t xr(unsigned n) { return n ? CTXW(CTX_X0 + 4u * n) : 0u; }
static inline void xw(unsigned n, uint32_t v) { if (n) CTXW(CTX_X0 + 4u * n) = v; }

static uint32_t read32_cb(uint32_t a) {
    if ((a & 3u) || !in_sb(a, 4)) return 0;
    if (in_text(a, 4)) { uint32_t v; memcpy(&v, &g_text_pristine[a - TEXT_BASE], 4); return v; }
    return *(volatile uint32_t *)(uintptr_t)a;
}

static uint16_t pristine16(uint32_t a) {
    uint16_t v;
    memcpy(&v, &g_text_pristine[a - TEXT_BASE], 2);
    return v;
}

/* Instruction at pc, from the unpatched copy of the program. */
static bool fetch_insn(uint32_t pc, uint32_t *insn) {
    if ((pc & 1u) || !in_text(pc, 2)) return false;
    uint16_t lo = pristine16(pc);
    if ((lo & 3u) != 3u) { *insn = lo; return true; }
    if (!in_text(pc, 4)) return false;
    *insn = lo | ((uint32_t)pristine16(pc + 2) << 16);
    return true;
}

/* Is the user's own code an ebreak at pc? Returns its length or 0. */
static unsigned user_ebreak_len(uint32_t pc) {
    uint32_t insn;
    if (!fetch_insn(pc, &insn)) return 0;
    if (insn == EBREAK32) return 4;
    if ((insn & 0xffffu) == C_EBREAK && (insn & 3u) != 3u) return 2;
    return 0;
}

static void regs_snapshot(uint32_t x[32]) {
    x[0] = 0;
    for (unsigned n = 1; n < 32; n++) x[n] = CTXW(CTX_X0 + 4u * n);
}

static uint64_t ctx_u64(uint32_t lo_off) {
    return ((uint64_t)CTXW(lo_off + 4) << 32) | CTXW(lo_off);
}
static uint64_t user_cycles(void) {
    uint64_t raw = ctx_u64(CTX_CYC_LO), ovh = (uint64_t)CTXW(CTX_SEGS) * I.cal_cyc;
    return raw > ovh ? raw - ovh : 0;
}
static uint64_t user_instret(void) {
    uint64_t raw = ctx_u64(CTX_INS_LO), ovh = (uint64_t)CTXW(CTX_SEGS) * I.cal_ins;
    return (raw > ovh ? raw - ovh : 0) + S.ecalls;   /* count serviced ecalls */
}

static void publish(void) {
    regs_snapshot(S.regs);
    S.pc = CTXW(CTX_PC);
    S.cycles = user_cycles();
    S.instret = user_instret();
    if (run_timing) {
        S.run_cycles = S.cycles - run_cyc0;
        S.run_instret = S.instret - run_ins0;
    }
    S.seq++;
}

void rvc_live_update(void) {
    if (S.status != RV_ST_RUNNING) return;
    S.cycles = user_cycles();
    S.instret = user_instret();
    if (run_timing) {
        S.run_cycles = S.cycles - run_cyc0;
        S.run_instret = S.instret - run_ins0;
        S.run_wall_us = (uint32_t)(time_us_64() - run_since_us);
    }
}

/* ---- breakpoint patches ------------------------------------------------- */
static bool is_patched(uint32_t a) {
    for (unsigned i = 0; i < n_patched; i++) if (patched[i] == a) return true;
    return false;
}
static void patch_at(uint32_t a) {
    if ((a & 1u) || !in_text(a, 2) || is_patched(a)) return;
    if (n_patched >= count_of(patched)) return;
    *(volatile uint16_t *)(uintptr_t)a = C_EBREAK;
    patched[n_patched++] = a;
}
static void unpatch_all(void) {
    for (unsigned i = 0; i < n_patched; i++)
        *(volatile uint16_t *)(uintptr_t)patched[i] = pristine16(patched[i]);
    n_patched = 0;
    __dmb();
}

/* ---- SIO FIFO with timeouts --------------------------------------------- */
static bool fifo_push(uint32_t v, uint32_t timeout_us) {
    uint64_t t0 = time_us_64();
    while (!(hw_fifo_status() & SIO_FIFO_ST_RDY_BITS)) {
        if (time_us_64() - t0 > timeout_us) return false;
    }
    __dmb();
    hw_fifo_write(v);
    __sev();
    return true;
}
static bool fifo_pop(uint32_t *v, uint32_t timeout_us) {
    uint64_t t0 = time_us_64();
    while (!(hw_fifo_status() & SIO_FIFO_ST_VLD_BITS)) {
        if (time_us_64() - t0 > timeout_us) return false;
        __sev();    /* harmless; wakes a bootrom h3.block that missed one */
    }
    *v = hw_fifo_read();
    __dmb();
    return true;
}
static void fifo_drain(void) {
    while (hw_fifo_status() & SIO_FIFO_ST_VLD_BITS) (void)hw_fifo_read();
    hw_fifo_clear_flags();      /* clear sticky WOF/ROE flags */
}

/* ---- launching core 1 as RISC-V ------------------------------------------ */
static bool launch_fail(const char *why) {
    snprintf(I.err, sizeof I.err, "%s", why);
    I.core1_ok = false;
    c1 = C1_DOWN;
    /* leave it parked in reset so it can't do anything odd */
    hw_core1_hold_reset(true);
    rv_msg(MSG_ERROR, "Core 1 (RISC-V) failed to start: %s", why);
    return false;
}

static void ctx_init_control(void) {
    CTXW(CTX_FLAGS) = 0;
    CTXW(CTX_STOP) = 0;
    CTXW(CTX_SLICE) = slice_step_ticks;
    CTXW(CTX_VERSION) = 0;
    /* PMP: 0 code R-X, 1 data RW-, 2 heap/stack RW-, 3 deny everything else */
    CTXW(CTX_PMPADDR0) = NAPOT(TEXT_BASE, TEXT_SIZE);
    CTXW(CTX_PMPADDR1) = NAPOT(SB_BASE + 0x4000u, 0x4000u);
    CTXW(CTX_PMPADDR2) = NAPOT(SB_BASE + 0x8000u, 0x8000u);
    CTXW(CTX_PMPADDR3) = 0x1fffffffu;   /* NAPOT covering all 4 GB */
    CTXW(CTX_PMPCFG0) =
        ((PMP_NAPOT | PMP_R | PMP_X) << 0) |
        ((PMP_NAPOT | PMP_R | PMP_W) << 8) |
        ((PMP_NAPOT | PMP_R | PMP_W) << 16) |
        ((PMP_NAPOT) << 24);
}

static bool core1_launch(void) {
    c1 = C1_DOWN;
    I.launches++;
    I.err[0] = 0;

    /* 1. hold core 1 in reset */
    hw_core1_hold_reset(true);

    /* 2. core 0 stays Arm, core 1 becomes RISC-V. ARCHSEL is sampled when a
     *    core comes out of reset; it is an ordinary (volatile) register. */
    hw_select_core1_riscv();

    /* 3. fresh copy of the supervisor, control fields reset */
    memcpy(g_super_ram, rv_supervisor_blob, sizeof rv_supervisor_blob);
    ctx_init_control();
    __dmb();
    fifo_drain();

    /* 4. release; the RISC-V bootrom drains its FIFO and sends us a 0 */
    hw_core1_hold_reset(false);
    uint32_t v = 1;
    if (!fifo_pop(&v, 100000)) return launch_fail("no reply after reset (is RISC-V disabled in OTP?)");
    if (v != 0) return launch_fail("unexpected reply after reset");

    /* 5. standard bootrom launch handshake: each word is echoed back */
    const uint32_t seq[6] = {
        0, 0, 1,
        (uint32_t)(uintptr_t)g_super_ram + RV_SUPERVISOR_BLOB_TRAP_OFFSET, /* -> mtvec */
        (uint32_t)(uintptr_t)g_ctx_mem,                                     /* -> sp    */
        (uint32_t)(uintptr_t)g_super_ram,                                   /* -> pc    */
    };
    unsigned i = 0, tries = 0;
    while (i < count_of(seq)) {
        if (++tries > 100) return launch_fail("launch handshake never completed");
        uint32_t cmd = seq[i];
        if (!cmd) { fifo_drain(); __sev(); }
        if (!fifo_push(cmd, 20000)) { i = 0; continue; }
        if (!fifo_pop(&v, 20000)) { i = 0; continue; }
        i = (v == cmd) ? i + 1 : 0;
    }

    /* 6. our supervisor says hello */
    if (!fifo_pop(&v, 100000)) return launch_fail("supervisor did not report ready");
    if (v != EVT_READY) return launch_fail("supervisor sent a bad ready word");
    I.archsel_status = hw_archsel_status();
    if (!(I.archsel_status & OTP_ARCHSEL_STATUS_CORE1_BITS))
        return launch_fail("core 1 did not come up as RISC-V");
    if (CTXW(CTX_VERSION) != SUPERVISOR_VERSION)
        return launch_fail("supervisor version mismatch");

    I.core1_ok = true;
    c1 = C1_IDLE;
    last_ping_us = time_us_64();
    printf("[rv] core 1 is running RISC-V (archsel_status=0x%lx, launch #%lu)\n",
           (unsigned long)I.archsel_status, (unsigned long)I.launches);
    return true;
}

/* Called when core 1 stopped answering or crashed. */
static void core1_recover(const char *why) {
    rv_msg(MSG_ERROR, "Core 1 %s - resetting it.", why);
    op = OP_NONE;
    def = DEF_NONE;
    stop_requested = false;
    unpatch_all();
    bool ok = core1_launch();
    if (S.status != RV_ST_NOPROG) {
        S.status = ok ? RV_ST_FAULT : RV_ST_DOWN;
        S.reason = RV_RS_CORE1_RESET;
    } else if (!ok) {
        S.status = RV_ST_DOWN;
    }
    publish();
}

bool rvc_hard_reset(void) {
    core1_recover("reset requested");
    return I.core1_ok;
}

/* Run a one-instruction program (ebreak) to measure the fixed cost of
 * entering and leaving user mode, so it can be subtracted from counts. */
static void calibrate(void) {
    uint32_t best_c = UINT32_MAX, best_i = UINT32_MAX;
    const uint32_t eb = EBREAK32;
    memcpy(&g_sandbox[TEXT_OFF], &eb, 4);
    for (int k = 0; k < 5 && c1 == C1_IDLE; k++) {
        for (unsigned n = 1; n < 32; n++) xw(n, 0);
        CTXW(CTX_PC) = TEXT_BASE;
        CTXW(CTX_CYC_LO) = CTXW(CTX_CYC_HI) = 0;
        CTXW(CTX_INS_LO) = CTXW(CTX_INS_HI) = 0;
        CTXW(CTX_FLAGS) = 0;
        CTXW(CTX_SLICE) = slice_step_ticks;
        uint32_t v;
        if (!fifo_push(CMD_RESUME, 1000) || !fifo_pop(&v, 20000) || v != EVT_TRAP ||
            CTXW(CTX_CAUSE) != MCAUSE_BREAK) {
            rv_msg(MSG_WARN, "Cycle-count calibration failed (cause %lu)",
                   (unsigned long)CTXW(CTX_CAUSE));
            break;
        }
        if (CTXW(CTX_CYC_LO) < best_c) best_c = CTXW(CTX_CYC_LO);
        if (CTXW(CTX_INS_LO) < best_i) best_i = CTXW(CTX_INS_LO);
    }
    memset(&g_sandbox[TEXT_OFF], 0, 4);
    I.cal_cyc = best_c == UINT32_MAX ? 0 : best_c;
    I.cal_ins = best_i == UINT32_MAX ? 0 : best_i;
    CTXW(CTX_SEGS) = 0;
    printf("[rv] user-mode entry overhead: %lu cycles, %lu instructions\n",
           (unsigned long)I.cal_cyc, (unsigned long)I.cal_ins);
}

/* The RISC-V machine timer (MTIME) normally ticks at 1 MHz from the SDK's
 * tick generator. Measure it; if it isn't ticking, run it from clk_sys. */
static void setup_mtime(void) {
    hw_mtime_enable(false);
    uint32_t a = hw_mtime();
    busy_wait_us(2000);
    uint32_t d = hw_mtime() - a;
    if (d < 1000) {
        hw_mtime_enable(true);
        I.mtime_hz = I.clk_hz;
    } else {
        I.mtime_hz = d * 500u;   /* ticks per 2 ms -> Hz */
        if (I.mtime_hz > 900000u && I.mtime_hz < 1100000u) I.mtime_hz = 1000000u;
    }
    uint32_t per_ms = I.mtime_hz / 1000u;
    slice_run_ticks = per_ms * RUN_SLICE_US / 1000u;
    slice_step_ticks = per_ms * STEP_SLICE_US / 1000u;
    if (slice_run_ticks < 10) slice_run_ticks = 10;
    if (slice_step_ticks < 10) slice_step_ticks = 10;
}

void rvc_init(void) {
    memset(&S, 0, sizeof S);
    memset(&I, 0, sizeof I);
    S.status = RV_ST_NOPROG;
    I.sandbox = SB_BASE;
    I.text_base = TEXT_BASE;
    I.rw_base = RW_BASE;
    I.sandbox_end = SB_END;
    I.stack_top = STACK_TOP;
    I.heap_limit = SB_END - STACK_RESERVE;
    I.clk_hz = clock_get_hz(clk_sys);
    I.time_limit_ms = DEFAULT_TIME_LIMIT_MS;
    I.gpio_mask = USER_GPIO_MASK & ~((1u << 23) | (1u << 24) | (1u << 25) | (1u << 29));
    memset(g_ctx_mem, 0, sizeof g_ctx_mem);
    setup_mtime();
    if (core1_launch()) calibrate();
    else S.status = RV_ST_DOWN;
    publish();
}

const rv_info_t *rvc_info(void) { return &I; }
const rv_state_t *rvc_state(void) { return &S; }
void rvc_set_time_limit(uint32_t ms) { I.time_limit_ms = ms; }

/* ---- running ------------------------------------------------------------ */
static bool c1_resume(bool autoresume, uint32_t slice) {
    CTXW(CTX_FLAGS) = autoresume ? CTXF_AUTORESUME : 0;
    CTXW(CTX_SLICE) = slice;
    CTXW(CTX_STOP) = stop_requested ? 1u : 0u;
    if (!fifo_push(CMD_RESUME, 2000)) {
        core1_recover("isn't accepting commands");
        return false;
    }
    c1 = C1_BUSY;
    busy_since_us = tick_change_us = time_us_64();
    last_ticks = CTXW(CTX_TICKS);
    return true;
}

static void finish(uint8_t status, uint8_t reason) {
    unpatch_all();
    op = OP_NONE;
    def = DEF_NONE;
    S.sleeping = false;
    stop_requested = false;
    CTXW(CTX_STOP) = 0;
    if (run_timing) {
        uint64_t dt = time_us_64() - run_since_us;
        S.run_wall_us = (uint32_t)dt;
        S.wall_us += (uint32_t)dt;
    }
    S.status = status;
    S.reason = reason;
    publish();
    run_timing = false;
}

static void start_run_segment(void) {
    unpatch_all();
    uint32_t pc = CTXW(CTX_PC);
    for (unsigned i = 0; i < n_bps; i++)
        if (bps[i] != pc) patch_at(bps[i]);
    op = OP_RUN;
    c1_resume(true, slice_run_ticks);
}

/* Carry on with a Run that core 0 interrupted (an ecall, or stepping off a breakpoint). The trap took
 * the breakpoints out, so they go back in - and the next instruction may have one itself. */
static void continue_run(void) {
    if (stop_requested) { finish(RV_ST_PAUSED, stop_reason); return; }
    uint32_t pc = CTXW(CTX_PC);
    for (unsigned i = 0; i < n_bps; i++)
        if (bps[i] == pc) { finish(RV_ST_PAUSED, RV_RS_BREAKPOINT); return; }
    start_run_segment();
}

static void begin_step(op_t which) {
    op = which;
    uint32_t pc = CTXW(CTX_PC), x[32], insn;
    regs_snapshot(x);
    step_pc = pc;
    step_store_valid = false;
    memset(&step_info, 0, sizeof step_info);
    unpatch_all();
    if (fetch_insn(pc, &insn)) {
        rv_analyze(pc, insn, x, read32_cb, &step_info);
        if (step_info.st_len && step_info.st_len <= sizeof S.st_old &&
            in_rw(step_info.st_addr, step_info.st_len)) {
            memcpy(S.st_old, (const void *)(uintptr_t)step_info.st_addr, step_info.st_len);
            step_store_valid = true;
        }
        for (unsigned k = 0; k < step_info.n_succ; k++) {
            uint32_t s = step_info.succ[k];
            if (s == pc) continue;                          /* self-loop: timer handles it */
            if (s > pc && s < pc + step_info.len) continue; /* would corrupt this insn */
            patch_at(s);
        }
    }
    /* pc outside the code region: no patches needed, the fetch faults */
    c1_resume(false, slice_step_ticks);
}

/* A step finished normally. */
static void step_done(bool escaped) {
    if (op == OP_STEP_THEN_RUN) {           /* we only stepped off a breakpoint */
        continue_run();
        return;
    }
    S.step_seq++;
    S.step_escaped = escaped;
    S.st_addr = step_info.st_addr;
    S.st_len = (step_store_valid && !escaped) ? step_info.st_len : 0;
    finish(RV_ST_PAUSED, RV_RS_STEP);
}

static const char *cause_name(uint32_t c) {
    switch (c) {
    case 0: return "Instruction address misaligned";
    case 1: return "Instruction access fault";
    case 2: return "Illegal instruction";
    case 4: return "Misaligned load";
    case 5: return "Load access fault";
    case 6: return "Misaligned store";
    case 7: return "Store access fault";
    default: return "Trap";
    }
}

static void fault_or_ranoff(uint32_t cause, uint32_t pc) {
    uint32_t text_end = TEXT_BASE + text_len;
    if (cause == 2 && pc == text_end) {
        S.exit_code = 0;
        if (op == OP_STEP) S.step_seq++;
        rv_msg(MSG_INFO, "Reached the end of the program (no exit ecall) - exit code 0.");
        finish(RV_ST_EXITED, RV_RS_RANOFF);
        return;
    }
    uint32_t insn = 0, x[32];
    regs_snapshot(x);
    bool have = fetch_insn(pc, &insn);
    uint32_t addr = pc;
    if (have && cause >= 4 && cause <= 7) {
        rv_insn_info_t inf;
        rv_analyze(pc, insn, x, read32_cb, &inf);
        addr = (cause >= 6) ? inf.st_addr : (inf.ld_len ? inf.ld_addr : inf.st_addr);
    }
    S.cause = cause;
    S.fault_addr = addr;
    switch (cause) {
    case 0: case 1:
        rv_msg(MSG_ERROR, "%s: pc 0x%08lx is not in your code (jumped into data, the stack, or off into space?)",
               cause_name(cause), (unsigned long)pc);
        break;
    case 2:
        if (!have)
            rv_msg(MSG_ERROR, "Illegal instruction at pc 0x%08lx", (unsigned long)pc);
        else if (insn == 0 || (insn & 0xffffu) == 0)
            rv_msg(MSG_ERROR, "Illegal instruction 0x%08lx at pc 0x%08lx - executing zeros. Did you jump past your code?",
                   (unsigned long)insn, (unsigned long)pc);
        else if ((insn & 0x7fu) == 0x73)
            rv_msg(MSG_ERROR, "Illegal instruction 0x%08lx at pc 0x%08lx - privileged instruction or CSR "
                   "(user mode may only read cycle/instret).", (unsigned long)insn, (unsigned long)pc);
        else
            rv_msg(MSG_ERROR, "Illegal instruction 0x%08lx at pc 0x%08lx",
                   (unsigned long)insn, (unsigned long)pc);
        break;
    case 4: case 6:
        rv_msg(MSG_ERROR, "%s: address 0x%08lx at pc 0x%08lx (lw/sw need 4-byte alignment, lh/sh 2-byte)",
               cause_name(cause), (unsigned long)addr, (unsigned long)pc);
        break;
    case 5:
        rv_msg(MSG_ERROR, "Load access fault: 0x%08lx is outside your program's memory (pc 0x%08lx)",
               (unsigned long)addr, (unsigned long)pc);
        break;
    case 7:
        rv_msg(MSG_ERROR, in_text(addr, 1)
               ? "Store access fault: 0x%08lx is in the code segment, which is read-only (pc 0x%08lx)"
               : "Store access fault: 0x%08lx is outside your program's memory (pc 0x%08lx)",
               (unsigned long)addr, (unsigned long)pc);
        break;
    default:
        rv_msg(MSG_ERROR, "Unexpected trap, mcause=0x%08lx at pc 0x%08lx",
               (unsigned long)cause, (unsigned long)pc);
        break;
    }
    finish(RV_ST_FAULT, RV_RS_FAULT);
}

/* ---- ecalls ------------------------------------------------------------- */
static void after_ecall(void) {
    CTXW(CTX_PC) = CTXW(CTX_PC) + 4u;
    S.ecalls++;
    S.sleeping = false;
    def = DEF_NONE;
    c1 = C1_IDLE;               /* it has its answer (a parked ecall left it at C1_WAIT) */
    if (op == OP_RUN) {
        continue_run();
    } else {
        step_store_valid = false;   /* ecalls don't write user memory */
        step_done(false);
    }
}

static void ecall_exit(uint32_t code) {
    S.exit_code = code;
    S.ecalls++;
    if (op == OP_STEP) S.step_seq++;
    finish(RV_ST_EXITED, RV_RS_EXIT);
}

static void ecall_fault(const char *fmt, uint32_t a, uint32_t b) {
    char buf[112];
    snprintf(buf, sizeof buf, fmt, (unsigned long)a, (unsigned long)b);
    rv_msg(MSG_ERROR, "%s (pc 0x%08lx)", buf, (unsigned long)CTXW(CTX_PC));
    S.cause = MCAUSE_ECALL_U;
    S.fault_addr = CTXW(CTX_PC);
    finish(RV_ST_FAULT, RV_RS_FAULT);
}

/* Print through the console, or park the ecall until there's room. */
static void ecall_print(const char *s, size_t n) {
    if (con_free() >= n) { con_put(s, n); after_ecall(); return; }
    memcpy(def_buf, s, n);
    def_len = n;
    def = DEF_BUF;
    c1 = C1_WAIT;
}

static bool gpio_allowed(uint32_t pin) {
    return pin < 30 && ((I.gpio_mask >> pin) & 1u);
}
static void gpio_claim(uint32_t pin, bool output) {
    uint32_t bit = 1u << pin;
    if (!(gpio_touched & bit)) { gpio_init(pin); gpio_touched |= bit; }
    if (output && !(gpio_output & bit)) { gpio_set_dir(pin, GPIO_OUT); gpio_output |= bit; }
}

static void do_ecall(void) {
    uint32_t id = xr(10), a1 = xr(11), a2 = xr(12);
    char buf[48];
    int n;
    switch (id) {
    case 1:     /* print_int */
        n = snprintf(buf, sizeof buf, "%ld", (long)(int32_t)a1);
        ecall_print(buf, (size_t)n);
        return;
    case 4: {   /* print_string */
        uint32_t end;
        if (in_text(a1, 1)) end = TEXT_BASE + TEXT_SIZE;
        else if (in_rw(a1, 1)) end = SB_END;
        else { ecall_fault("print_string (ecall 4): address 0x%08lx is outside your program's memory", a1, 0); return; }
        def_addr = a1;
        def_end = end;
        def = DEF_STR;
        c1 = C1_WAIT;       /* serviced from rvc_poll so long strings can't stall Wi-Fi */
        return;
    }
    case 9: {   /* sbrk */
        int64_t nb = (int64_t)S.brk + (int32_t)a1;
        if (nb < (int64_t)heap_base || nb > (int64_t)heap_limit) {
            rv_msg(MSG_WARN, "sbrk(%ld) failed: the heap must stay within 0x%08lx-0x%08lx",
                   (long)(int32_t)a1, (unsigned long)heap_base, (unsigned long)heap_limit);
            xw(10, 0xffffffffu);
        } else {
            xw(10, S.brk);
            S.brk = (uint32_t)nb;
        }
        after_ecall();
        return;
    }
    case 10: ecall_exit(0); return;
    case 11:    /* print_char */
        buf[0] = (char)(a1 & 0xffu);
        ecall_print(buf, 1);
        return;
    case 17: ecall_exit(a1); return;
    case 34:    /* print hex */
        n = snprintf(buf, sizeof buf, "0x%08lx", (unsigned long)a1);
        ecall_print(buf, (size_t)n);
        return;
    case 35:    /* print binary */
        for (int b = 0; b < 32; b++) buf[b] = (char)('0' + ((a1 >> (31 - b)) & 1u));
        ecall_print(buf, 32);
        return;
    case 36:    /* print unsigned */
        n = snprintf(buf, sizeof buf, "%lu", (unsigned long)a1);
        ecall_print(buf, (size_t)n);
        return;

    /* ---- PicoRV Lab extras ---- */
    case 0x100: /* sleep_ms(a1) */
        if (a1 > 60000u) a1 = 60000u;
        def = DEF_SLEEP;
        def_wake_us = time_us_64() + (uint64_t)a1 * 1000u;
        c1 = C1_WAIT;
        S.sleeping = true;
        S.seq++;
        return;
    case 0x101: { /* time_us since load -> a0 (low), a1 (high) */
        uint64_t t = time_us_64() - prog_load_us;
        xw(10, (uint32_t)t);
        xw(11, (uint32_t)(t >> 32));
        after_ecall();
        return;
    }
    case 0x102: /* random */
        xw(10, get_rand_32());
        after_ecall();
        return;
    case 0x110: /* led(a1) */
        led_touched = true;
        board_led_set(a1 != 0);
        after_ecall();
        return;
    case 0x111: /* gpio_mode(pin, mode) 0=in 1=out 2=in+pull-up 3=in+pull-down */
        if (!gpio_allowed(a1)) { ecall_fault("gpio_mode: GP%lu is not allowed (see USER_GPIO_MASK in config.h)", a1, 0); return; }
        if (a2 > 3) { ecall_fault("gpio_mode: mode %lu for GP%lu must be 0..3", a2, a1); return; }
        gpio_claim(a1, false);
        gpio_set_dir(a1, a2 == 1);
        if (a2 == 1) gpio_output |= 1u << a1; else gpio_output &= ~(1u << a1);
        if (a2 == 2) gpio_pull_up(a1);
        else if (a2 == 3) gpio_pull_down(a1);
        else gpio_disable_pulls(a1);
        after_ecall();
        return;
    case 0x112: /* gpio_write(pin, value) */
        if (!gpio_allowed(a1)) { ecall_fault("gpio_write: GP%lu is not allowed (see USER_GPIO_MASK in config.h)", a1, 0); return; }
        gpio_claim(a1, true);
        gpio_put(a1, a2 != 0);
        after_ecall();
        return;
    case 0x113: /* gpio_read(pin) -> a0 */
        if (!gpio_allowed(a1)) { ecall_fault("gpio_read: GP%lu is not allowed (see USER_GPIO_MASK in config.h)", a1, 0); return; }
        gpio_claim(a1, false);
        xw(10, gpio_get(a1) ? 1u : 0u);
        after_ecall();
        return;
    case 0x114: /* gpio_toggle(pin) */
        if (!gpio_allowed(a1)) { ecall_fault("gpio_toggle: GP%lu is not allowed (see USER_GPIO_MASK in config.h)", a1, 0); return; }
        gpio_claim(a1, true);
        gpio_xor_mask(1u << a1);
        after_ecall();
        return;
    default:
        ecall_fault("Unknown ecall: a0 = %lu (0x%lx). See the Help tab for the list.", id, id);
        return;
    }
}

/* Deferred ecall work (sleeping, or printing into a full console). */
static void service_deferred(void) {
    switch (def) {
    case DEF_SLEEP:
        if (time_us_64() >= def_wake_us) after_ecall();
        break;
    case DEF_BUF:
        if (con_free() >= def_len) { con_put(def_buf, def_len); after_ecall(); }
        break;
    case DEF_STR: {
        /* copy until NUL, end of region, or console full; at most 1 KB per poll */
        unsigned budget = 1024;
        while (budget-- && con_free() > 0 && def_addr < def_end) {
            char ch = *(volatile char *)(uintptr_t)def_addr;
            if (!ch) { after_ecall(); return; }
            con_put(&ch, 1);
            def_addr++;
        }
        if (def_addr >= def_end) {
            rv_msg(MSG_WARN, "print_string: no terminating zero byte before the end of the segment");
            after_ecall();
        }
        break;
    }
    default:
        c1 = C1_IDLE;
        break;
    }
}

/* ---- trap handling ------------------------------------------------------ */
static void handle_trap(void) {
    uint32_t cause = CTXW(CTX_CAUSE), pc = CTXW(CTX_PC);
    bool stepping = (op == OP_STEP || op == OP_STEP_THEN_RUN);
    bool hit_patch = is_patched(pc);
    unpatch_all();

    if (cause == MCAUSE_ECALL_U) { do_ecall(); return; }

    if (cause == MCAUSE_BREAK) {
        unsigned ulen = user_ebreak_len(pc);
        if (stepping) {
            if (pc == step_pc && ulen) {            /* stepped the user's ebreak */
                CTXW(CTX_PC) = pc + ulen;
                if (op == OP_STEP) { S.step_seq++; S.step_escaped = false; S.st_len = 0; }
                finish(RV_ST_PAUSED, RV_RS_EBREAK);
            } else if (hit_patch) {
                step_done(false);
            } else if (ulen) {                      /* escaped, then hit a user ebreak */
                CTXW(CTX_PC) = pc + ulen;
                if (op == OP_STEP) { S.step_seq++; S.step_escaped = true; S.st_len = 0; }
                finish(RV_ST_PAUSED, RV_RS_EBREAK);
            } else {
                step_done(true);
            }
            return;
        }
        if (ulen) {                                 /* the program's own ebreak */
            CTXW(CTX_PC) = pc + ulen;
            finish(RV_ST_PAUSED, RV_RS_EBREAK);
        } else {                                    /* one of our breakpoints */
            finish(RV_ST_PAUSED, RV_RS_BREAKPOINT);
        }
        return;
    }

    if (cause == MCAUSE_MTI) {
        if (stepping) {
            /* the step didn't land on a planted ebreak in time */
            bool self_loop = (pc == step_pc) && step_info.is_ctrl;
            if (stop_requested && op == OP_STEP_THEN_RUN) { finish(RV_ST_PAUSED, stop_reason); return; }
            step_done(!self_loop);
            return;
        }
        finish(RV_ST_PAUSED, stop_reason ? stop_reason : RV_RS_STOPPED);
        return;
    }

    fault_or_ranoff(cause, pc);
}

static void request_stop(uint8_t reason) {
    if (stop_requested) return;
    stop_requested = true;
    stop_reason = reason;
    stop_time_us = time_us_64();
    CTXW(CTX_STOP) = 1;
    __dmb();
}

/* Pause while an ecall is sleeping or waiting for the console. One that has already done
 * something (slept, or printed part of a string) must not start over at the next Run. */
static void pause_in_ecall(uint8_t reason) {
    if (def == DEF_SLEEP || def == DEF_STR) CTXW(CTX_PC) = CTXW(CTX_PC) + 4u;
    c1 = C1_IDLE;
    finish(RV_ST_PAUSED, reason);
}

void rvc_poll(void) {
    uint64_t now = time_us_64();

    if (c1 == C1_BUSY) {
        if (hw_fifo_status() & SIO_FIFO_ST_VLD_BITS) {
            uint32_t v = hw_fifo_read();
            __dmb();
            c1 = C1_IDLE;
            if (v == EVT_TRAP) handle_trap();
            else if (v == EVT_MFAULT) core1_recover("supervisor crashed (trap in machine mode)");
            else core1_recover("sent an unexpected message");
        } else {
            uint32_t t = CTXW(CTX_TICKS);
            if (t != last_ticks) { last_ticks = t; tick_change_us = now; }
            bool hung = false;
            if (op == OP_RUN && now - tick_change_us > 500000u) hung = true;
            if (op != OP_RUN && now - busy_since_us > 250000u) hung = true;
            if (stop_requested && now - stop_time_us > 300000u) hung = true;
            if (hung) core1_recover("stopped responding");
        }
    } else if (c1 == C1_WAIT) {
        service_deferred();
    } else if (c1 == C1_IDLE) {
        if (hw_fifo_status() & SIO_FIFO_ST_VLD_BITS) fifo_drain();  /* stray word */
        if (op == OP_NONE && now - last_ping_us > 5000000u) {         /* health check */
            last_ping_us = now;
            uint32_t v = 0;
            if (!fifo_push(CMD_PING, 1000) || !fifo_pop(&v, 5000) || v != EVT_PONG)
                core1_recover("didn't answer a health check");
        }
    } else if (c1 == C1_DOWN && I.core1_ok) {
        I.core1_ok = false;
    }

    /* time limit (also covers long sleeps) */
    if (S.status == RV_ST_RUNNING && run_timing && I.time_limit_ms &&
        now - run_since_us > (uint64_t)I.time_limit_ms * 1000u) {
        if (c1 == C1_BUSY) request_stop(RV_RS_TIMELIMIT);
        else if (c1 == C1_WAIT) {
            pause_in_ecall(RV_RS_TIMELIMIT);
        }
    }
}

/* Bring core 1 to a clean idle state, whatever it's doing. */
static bool force_idle(void) {
    if (c1 == C1_DOWN) {
        core1_launch();
        if (c1 == C1_DOWN) return false;
    }
    if (c1 == C1_BUSY) {
        request_stop(RV_RS_STOPPED);
        uint32_t v;
        if (fifo_pop(&v, 50000) && v == EVT_TRAP) c1 = C1_IDLE;
        else core1_recover("didn't stop when asked");
    }
    if (c1 == C1_WAIT) c1 = C1_IDLE;
    op = OP_NONE;
    def = DEF_NONE;
    stop_requested = false;
    CTXW(CTX_STOP) = 0;
    unpatch_all();
    return c1 == C1_IDLE;
}

/* ---- public commands ---------------------------------------------------- */
static bool fail(char *err, size_t n, const char *msg) {
    snprintf(err, n, "%s", msg);
    return false;
}

static void release_gpios(void) {
    for (uint32_t pin = 0; pin < 30; pin++) {
        if (gpio_touched & (1u << pin)) {
            gpio_set_dir(pin, GPIO_IN);
            gpio_disable_pulls(pin);
            gpio_set_function(pin, GPIO_FUNC_NULL);
        }
    }
    gpio_touched = gpio_output = 0;
    if (led_touched) { board_led_set(false); led_touched = false; }
}

bool rvc_load(const uint8_t *text, uint32_t tlen, const uint8_t *data, uint32_t dlen,
              uint32_t entry_off, uint32_t prog_id, char *err, size_t errn) {
    if (tlen == 0) return fail(err, errn, "The program has no instructions.");
    if (tlen > MAX_TEXT_BYTES) return fail(err, errn, "Code is too big (max 16 KB).");
    if (dlen > MAX_DATA_BYTES) return fail(err, errn, "Data is too big (max 32 KB).");
    if (entry_off >= tlen || (entry_off & 1u)) return fail(err, errn, "Bad entry point.");
    if (!force_idle()) return fail(err, errn, I.err[0] ? I.err : "Core 1 is not running.");

    memset(g_sandbox, 0, sizeof g_sandbox);
    memcpy(&g_sandbox[TEXT_OFF], text, tlen);
    memcpy(g_text_pristine, &g_sandbox[TEXT_OFF], TEXT_SIZE);
    if (dlen) memcpy(&g_sandbox[RW_OFF], data, dlen);
    __dmb();

    text_len = tlen;
    heap_base = (RW_BASE + dlen + 7u) & ~7u;
    heap_limit = SB_END - STACK_RESERVE;

    for (unsigned r = 1; r < 32; r++) xw(r, 0);
    xw(1, TEXT_BASE + tlen);        /* ra: returning from the top level ends the program */
    xw(2, STACK_TOP);               /* sp */
    xw(3, RW_BASE);                 /* gp -> start of .data */
    CTXW(CTX_PC) = TEXT_BASE + entry_off;
    CTXW(CTX_CYC_LO) = CTXW(CTX_CYC_HI) = 0;
    CTXW(CTX_INS_LO) = CTXW(CTX_INS_HI) = 0;
    CTXW(CTX_SEGS) = 0;

    release_gpios();
    prog_load_us = time_us_64();
    S.status = RV_ST_READY;
    S.reason = RV_RS_LOADED;
    S.sleeping = false;
    S.exit_code = S.cause = S.fault_addr = 0;
    S.brk = heap_base;
    S.ecalls = 0;
    S.wall_us = S.run_wall_us = 0;
    S.run_cycles = S.run_instret = 0;
    S.prog_id = prog_id;
    S.st_len = 0;
    run_timing = false;
    publish();
    return true;
}

static bool can_execute(char *err, size_t n) {
    switch (S.status) {
    case RV_ST_READY: case RV_ST_PAUSED: break;
    case RV_ST_RUNNING: return fail(err, n, "Already running.");
    case RV_ST_NOPROG: return fail(err, n, "Assemble a program first.");
    case RV_ST_EXITED: return fail(err, n, "The program has exited. Press Reset to run it again.");
    case RV_ST_FAULT: return fail(err, n, "The program hit an error. Press Reset (or step back).");
    default: return fail(err, n, I.err[0] ? I.err : "Core 1 is not running.");
    }
    if (c1 != C1_IDLE || op != OP_NONE) return fail(err, n, "Core 1 is busy.");
    return true;
}

bool rvc_run(char *err, size_t n) {
    if (!can_execute(err, n)) return false;
    stop_requested = false;
    stop_reason = 0;
    run_timing = true;
    run_since_us = time_us_64();
    run_cyc0 = user_cycles();
    run_ins0 = user_instret();
    S.run_cycles = S.run_instret = 0;
    S.run_wall_us = 0;
    S.status = RV_ST_RUNNING;
    S.reason = RV_RS_NONE;
    S.seq++;
    uint32_t pc = CTXW(CTX_PC);
    bool at_bp = false;
    for (unsigned i = 0; i < n_bps; i++) if (bps[i] == pc) at_bp = true;
    if (at_bp) begin_step(OP_STEP_THEN_RUN);
    else start_run_segment();
    return true;
}

bool rvc_step(char *err, size_t n) {
    if (!can_execute(err, n)) return false;
    stop_requested = false;
    stop_reason = 0;
    run_timing = false;
    S.status = RV_ST_RUNNING;
    S.reason = RV_RS_NONE;
    begin_step(OP_STEP);
    return true;
}

void rvc_stop(void) {
    if (S.status != RV_ST_RUNNING) return;
    if (c1 == C1_BUSY) {
        request_stop(RV_RS_STOPPED);
    } else if (c1 == C1_WAIT) {
        pause_in_ecall(RV_RS_STOPPED);
    }
}

bool rvc_set_breakpoints(const uint32_t *addrs, unsigned n) {
    n_bps = 0;
    for (unsigned i = 0; i < n && n_bps < MAX_BREAKPOINTS; i++)
        if (!(addrs[i] & 1u) && in_text(addrs[i], 2)) bps[n_bps++] = addrs[i];
    if (op == OP_RUN && c1 == C1_BUSY) {
        /* update live: add new patches, drop removed ones. A removed patch that
         * core 1 already fetched just shows up as a breakpoint stop. */
        for (unsigned i = 0; i < n_patched;) {
            bool keep = false;
            for (unsigned k = 0; k < n_bps; k++) if (bps[k] == patched[i]) keep = true;
            if (!keep) {
                *(volatile uint16_t *)(uintptr_t)patched[i] = pristine16(patched[i]);
                patched[i] = patched[--n_patched];
            } else {
                i++;
            }
        }
        for (unsigned k = 0; k < n_bps; k++) patch_at(bps[k]);
        __dmb();
    }
    return true;
}

bool rvc_set_state(const uint32_t regs[32], uint32_t pc, uint32_t brk, char *err, size_t n) {
    if (S.status == RV_ST_RUNNING) return fail(err, n, "Stop the program first.");
    if (S.status == RV_ST_NOPROG || S.status == RV_ST_DOWN) return fail(err, n, "No program loaded.");
    if (c1 != C1_IDLE) return fail(err, n, "Core 1 is busy.");
    for (unsigned r = 1; r < 32; r++) xw(r, regs[r]);
    CTXW(CTX_PC) = pc;
    if (brk >= heap_base && brk <= heap_limit) S.brk = brk;
    S.exit_code = 0;
    S.cause = 0;
    finish(RV_ST_PAUSED, RV_RS_EDITED);
    return true;
}

bool rvc_write_mem(uint32_t addr, const uint8_t *src, uint32_t len, char *err, size_t n) {
    if (S.status == RV_ST_RUNNING) return fail(err, n, "Stop the program first.");
    if (S.status == RV_ST_NOPROG) return fail(err, n, "No program loaded.");
    if (!in_rw(addr, len)) return fail(err, n, "Only the data/heap/stack region can be edited.");
    memcpy((void *)(uintptr_t)addr, src, len);
    __dmb();
    return true;
}

uint32_t rvc_read_mem(uint32_t addr, uint8_t *dst, uint32_t len) {
    if (addr < SB_BASE || addr >= SB_END) return 0;
    if (len > SB_END - addr) len = SB_END - addr;
    for (uint32_t i = 0; i < len; i++) {
        uint32_t a = addr + i;
        dst[i] = in_text(a, 1) ? g_text_pristine[a - TEXT_BASE]
                               : *(volatile uint8_t *)(uintptr_t)a;
    }
    return len;
}
