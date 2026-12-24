/*
 * host_core1_test.c - end-to-end test of the core 0 <-> core 1 machinery on
 * a PC, without a Pico.
 *
 * It builds the real src/rv_core1.c (core 0's logic) and runs the real
 * assembled supervisor (src/rv_supervisor_blob.h) on an emulated Hazard3 in a
 * second thread. The emulation covers what the design depends on: M/U modes,
 * traps, mret, mscratch, the PMP (with RP2350-E6 bit order and the hardwired
 * U-mode regions 8-10), RP2350-E7 (U-mode honours mstatus.MIE), the machine
 * timer, mcycle/minstret/mcountinhibit/mcounteren, the SIO FIFOs and the
 * bootrom's core 1 launch handshake.
 *
 * Build & run (Linux; addresses must fit in 32 bits, hence the link options):
 *   cc -O1 -g -DPICORV_HOST_TEST -I test -I src -no-pie -Wl,-Ttext-segment=0x10000000 \
 *      test/host_core1_test.c src/rv_core1.c src/rv_decode.c -lpthread -o /tmp/core1test
 *   /tmp/core1test
 */
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "host_hal.h"
#include "config.h"
#include "rv_core1.h"
#include "rv_shared.h"
#include "rv_supervisor_blob.h"
#include "test_progs.h"

/* ======================================================================== */
/* host stand-ins for the SDK                                               */
/* ======================================================================== */
static uint64_t t0_ns;
uint64_t time_us_64(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    if (!t0_ns) t0_ns = ns;
    return (ns - t0_ns) / 1000u;
}
void busy_wait_us(uint32_t us) { uint64_t e = time_us_64() + us; while (time_us_64() < e) {} }
uint32_t clock_get_hz(int clk) { (void)clk; return 150000000u; }
static uint32_t gpio_state, gpio_dir;
void gpio_init(unsigned p) { gpio_dir &= ~(1u << p); gpio_state &= ~(1u << p); }
void gpio_set_dir(unsigned p, bool out) { if (out) gpio_dir |= 1u << p; else gpio_dir &= ~(1u << p); }
void gpio_put(unsigned p, bool v) { if (v) gpio_state |= 1u << p; else gpio_state &= ~(1u << p); }
bool gpio_get(unsigned p) { return (gpio_state >> p) & 1u; }
void gpio_pull_up(unsigned p) { (void)p; }
void gpio_pull_down(unsigned p) { (void)p; }
void gpio_disable_pulls(unsigned p) { (void)p; }
void gpio_set_function(unsigned p, int f) { (void)p; (void)f; }
void gpio_xor_mask(uint32_t m) { gpio_state ^= m; }
uint32_t get_rand_32(void) { return (uint32_t)rand(); }
static int led;
void board_led_set(bool on) { led = on; }

/* ======================================================================== */
/* emulated SIO: two 8-deep FIFOs, MTIME, MTIMECMP                          */
/* ======================================================================== */
typedef struct { uint32_t buf[8]; int head, count; } fifo_t;
static fifo_t f01, f10;                     /* core0->core1, core1->core0 */
static pthread_mutex_t sio_mx = PTHREAD_MUTEX_INITIALIZER;
static bool fifo_push(fifo_t *f, uint32_t v) {
    if (f->count == 8) return false;
    f->buf[(f->head + f->count) % 8] = v; f->count++; return true;
}
static bool fifo_pop(fifo_t *f, uint32_t *v) {
    if (!f->count) return false;
    *v = f->buf[f->head]; f->head = (f->head + 1) % 8; f->count--; return true;
}
uint32_t hw_fifo_status(void) {
    pthread_mutex_lock(&sio_mx);
    uint32_t s = (f10.count ? 1u : 0u) | (f01.count < 8 ? 2u : 0u);
    pthread_mutex_unlock(&sio_mx);
    return s;
}
void hw_fifo_write(uint32_t v) { pthread_mutex_lock(&sio_mx); fifo_push(&f01, v); pthread_mutex_unlock(&sio_mx); }
uint32_t hw_fifo_read(void) { uint32_t v = 0; pthread_mutex_lock(&sio_mx); fifo_pop(&f10, &v); pthread_mutex_unlock(&sio_mx); return v; }
void hw_fifo_clear_flags(void) {}
uint32_t hw_mtime(void) { return (uint32_t)time_us_64(); }
void hw_mtime_enable(bool fs) { (void)fs; }
static volatile uint64_t mtimecmp = ~0ull;

/* ======================================================================== */
/* emulated Hazard3 (core 1)                                                */
/* ======================================================================== */
typedef struct {
    uint32_t x[32], pc;
    int priv;                       /* 3 = M, 0 = U */
    uint32_t mstatus, mtvec, mscratch, mepc, mcause, mie, mcountinhibit, mcounteren;
    uint64_t mcycle, minstret;
    uint32_t pmpcfg[4], pmpaddr[16];
    uint32_t resv;
} hart_t;

static hart_t H;
static atomic_int c1_reset = 1, c1_archsel_riscv, c1_freeze, quit;
static atomic_int boot_mode;        /* 1 = running the fake bootrom handshake */
static atomic_ulong u_insns, m_traps, bus_errors;
static uint32_t sb_base, ctx_addr, code_addr, code_len;
static char last_bus_error[160];

void hw_core1_hold_reset(bool hold) {
    if (hold) atomic_store(&c1_freeze, 0);      /* a reset un-hangs the core */
    atomic_store(&c1_reset, hold ? 1 : 0);
    if (!hold) atomic_store(&boot_mode, 1);
    usleep(200);
}
void hw_select_core1_riscv(void) { atomic_store(&c1_archsel_riscv, 1); }
uint32_t hw_archsel_status(void) { return atomic_load(&c1_archsel_riscv) ? 2u : 0u; }

#define MSTATUS_MIE  0x8u
#define MSTATUS_MPIE 0x80u
#define MSTATUS_MPP  0x1800u
#define MSTATUS_MPRV 0x20000u
#define MSTATUS_TW   0x200000u

/* PMP check for U-mode (RP2350-E6: R=bit2 W=bit1 X=bit0) */
enum { ACC_X = 1, ACC_W = 2, ACC_R = 4 };
static bool pmp_ok(uint32_t addr, unsigned size, int acc) {
    for (int i = 0; i < 8; i++) {
        uint8_t cfg = (uint8_t)(H.pmpcfg[i / 4] >> (8 * (i % 4)));
        if (((cfg >> 3) & 3) != 3) continue;                 /* NAPOT only */
        uint32_t pa = H.pmpaddr[i];
        int t = __builtin_ctz(~pa);                           /* trailing ones */
        uint64_t sz = 1ull << (t + 3);
        uint64_t base = ((uint64_t)(pa & ~((1u << t) - 1u)) << 2) & ~(sz - 1);
        uint64_t a = addr, e = (uint64_t)addr + size;
        if (a >= base && e <= base + sz) return (cfg & acc) != 0;
        if (a < base + sz && e > base) return false;          /* partial match */
    }
    /* hardwired regions 8..10: U-mode access to ROM, peripherals, SIO */
    if (addr < 0x8000u) return acc != ACC_W;
    if (addr >= 0x40000000u && addr < 0x60000000u) return acc != ACC_X;
    if (addr >= 0xd0000000u && addr < 0xe0000000u) return acc != ACC_X;
    return false;
}

static bool host_ok(uint32_t a, unsigned n) {
    return (a >= sb_base && a + n <= sb_base + SANDBOX_SIZE) ||
           (a >= ctx_addr && a + n <= ctx_addr + CTX_SIZE) ||
           (a >= code_addr && a + n <= code_addr + code_len);
}
static void bus_error(const char *what, uint32_t a) {
    atomic_fetch_add(&bus_errors, 1);
    snprintf(last_bus_error, sizeof last_bus_error, "%s 0x%08x in %s-mode at pc 0x%08x", what, a, H.priv ? "M" : "U", H.pc);
}

/* returns false on access fault; *v = value */
static bool sio_load(uint32_t off, uint32_t *v) {
    pthread_mutex_lock(&sio_mx);
    switch (off) {
    case 0x050: *v = (f01.count ? 1u : 0u) | (f10.count < 8 ? 2u : 0u); break;
    case 0x058: *v = 0; fifo_pop(&f01, v); break;
    case 0x1b0: *v = (uint32_t)time_us_64(); break;
    case 0x1b4: *v = (uint32_t)(time_us_64() >> 32); break;
    case 0x1b8: *v = (uint32_t)mtimecmp; break;
    case 0x1bc: *v = (uint32_t)(mtimecmp >> 32); break;
    case 0x000: *v = 1; break;          /* CPUID */
    default: *v = 0; break;
    }
    pthread_mutex_unlock(&sio_mx);
    return true;
}
static void sio_store(uint32_t off, uint32_t v) {
    pthread_mutex_lock(&sio_mx);
    switch (off) {
    case 0x054: fifo_push(&f10, v); break;
    case 0x1b8: mtimecmp = (mtimecmp & 0xffffffff00000000ull) | v; break;
    case 0x1bc: mtimecmp = (mtimecmp & 0xffffffffull) | ((uint64_t)v << 32); break;
    default: break;
    }
    pthread_mutex_unlock(&sio_mx);
}

/* memory access; returns mcause on fault, or -1 */
static int mem_load(uint32_t a, unsigned n, uint32_t *v) {
    if (a % n) return 4;
    if (H.priv == 0 && !pmp_ok(a, n, ACC_R)) return 5;
    if (a >= 0xd0000000u && a < 0xd0001000u) return sio_load(a - 0xd0000000u, v) ? -1 : 5;
    if (!host_ok(a, n)) {
        if (H.priv == 0) bus_error("U-mode load allowed by PMP from unexpected", a);
        else bus_error("M-mode load from unexpected", a);
        *v = 0; return -1;
    }
    uint8_t *p = (uint8_t *)(uintptr_t)a;
    uint32_t r = 0;
    for (unsigned i = 0; i < n; i++) r |= (uint32_t)p[i] << (8 * i);
    *v = r;
    return -1;
}
static int mem_store(uint32_t a, unsigned n, uint32_t v) {
    if (a % n) return 6;
    if (H.priv == 0 && !pmp_ok(a, n, ACC_W)) return 7;
    if (a >= 0xd0000000u && a < 0xd0001000u) { sio_store(a - 0xd0000000u, v); return -1; }
    if (!host_ok(a, n)) {
        bus_error(H.priv == 0 ? "U-mode store allowed by PMP to unexpected" : "M-mode store to unexpected", a);
        return -1;
    }
    uint8_t *p = (uint8_t *)(uintptr_t)a;
    for (unsigned i = 0; i < n; i++) p[i] = (uint8_t)(v >> (8 * i));
    return -1;
}

static void take_trap(uint32_t cause) {
    H.mepc = H.pc;
    H.mcause = cause;
    uint32_t mie = (H.mstatus & MSTATUS_MIE) ? 1u : 0u;
    H.mstatus = (H.mstatus & ~(MSTATUS_MPIE | MSTATUS_MPP | MSTATUS_MIE)) | (mie << 7) | ((uint32_t)H.priv << 11);
    H.priv = 3;
    H.pc = H.mtvec & ~3u;
    if ((cause & 0x80000000u) == 0 && ((H.mstatus >> 11) & 3) == 3) atomic_fetch_add(&m_traps, 1);
}

static bool csr_access(uint32_t csr, uint32_t *old, bool write, uint32_t nv) {
    /* returns false -> illegal */
    if (H.priv == 0) {
        if (write) return false;
        if (csr == 0xc00 && (H.mcounteren & 1)) { *old = (uint32_t)H.mcycle; return true; }
        if (csr == 0xc80 && (H.mcounteren & 1)) { *old = (uint32_t)(H.mcycle >> 32); return true; }
        if (csr == 0xc02 && (H.mcounteren & 4)) { *old = (uint32_t)H.minstret; return true; }
        if (csr == 0xc82 && (H.mcounteren & 4)) { *old = (uint32_t)(H.minstret >> 32); return true; }
        return false;
    }
    uint32_t *r = NULL, mask = 0xffffffffu;
    switch (csr) {
    case 0x300: r = &H.mstatus; mask = MSTATUS_MIE | MSTATUS_MPIE | MSTATUS_MPP | MSTATUS_MPRV | MSTATUS_TW; break;
    case 0x304: r = &H.mie; mask = 0x888; break;
    case 0x305: r = &H.mtvec; break;
    case 0x306: r = &H.mcounteren; mask = 5; break;
    case 0x320: r = &H.mcountinhibit; mask = 5; break;
    case 0x340: r = &H.mscratch; break;
    case 0x341: r = &H.mepc; mask = ~1u; break;
    case 0x342: r = &H.mcause; break;
    case 0x343: *old = 0; return true;                         /* mtval: hardwired 0 */
    case 0x344: *old = (time_us_64() >= mtimecmp) ? 0x80u : 0u; return true;
    case 0xb00: *old = (uint32_t)H.mcycle; if (write) H.mcycle = (H.mcycle & ~0xffffffffull) | nv; return true;
    case 0xb02: *old = (uint32_t)H.minstret; if (write) H.minstret = (H.minstret & ~0xffffffffull) | nv; return true;
    case 0xb80: *old = (uint32_t)(H.mcycle >> 32); return true;
    case 0xb82: *old = (uint32_t)(H.minstret >> 32); return true;
    default:
        if (csr >= 0x3a0 && csr <= 0x3a3) { r = &H.pmpcfg[csr - 0x3a0]; break; }
        if (csr >= 0x3b0 && csr <= 0x3bf) { r = &H.pmpaddr[csr - 0x3b0]; mask = 0x3fffffffu; break; }
        return false;
    }
    *old = *r;
    if (write) {
        uint32_t v = (*r & ~mask) | (nv & mask);
        if (csr == 0x300) {   /* MPP is WARL: only U or M */
            uint32_t mpp = (v >> 11) & 3;
            if (mpp != 0 && mpp != 3) v &= ~MSTATUS_MPP;
        }
        *r = v;
    }
    return true;
}

static inline int32_t sx(uint32_t v, int b) { return (int32_t)(v << (32 - b)) >> (32 - b); }

/* execute one instruction; may take a trap */
static void step(void) {
    uint32_t pc = H.pc, insn;
    if (H.priv == 0 && !pmp_ok(pc, 2, ACC_X)) { take_trap(1); return; }
    if (H.priv == 3 && !host_ok(pc, 4)) { bus_error("M-mode fetch from", pc); take_trap(1); return; }
    uint16_t lo = *(uint16_t *)(uintptr_t)pc;
    if ((lo & 3) != 3) {
        if (lo == 0x9002) { take_trap(3); return; }          /* c.ebreak */
        take_trap(2); return;
    }
    if (H.priv == 0 && !pmp_ok(pc, 4, ACC_X)) { take_trap(1); return; }
    insn = lo | ((uint32_t)*(uint16_t *)(uintptr_t)(pc + 2) << 16);
    uint32_t op = insn & 0x7f, rd = (insn >> 7) & 31, f3 = (insn >> 12) & 7, rs1 = (insn >> 15) & 31, rs2 = (insn >> 20) & 31, f7 = insn >> 25;
    uint32_t a = H.x[rs1], b = H.x[rs2], next = pc + 4, v = 0;
    bool wr = false;
    int32_t immI = (int32_t)insn >> 20;
    int32_t immS = ((int32_t)insn >> 25 << 5) | (int32_t)((insn >> 7) & 31);
    int32_t immB = sx(((insn >> 31) << 12) | (((insn >> 7) & 1) << 11) | (((insn >> 25) & 63) << 5) | (((insn >> 8) & 15) << 1), 13);
    int32_t immJ = sx(((insn >> 31) << 20) | (((insn >> 12) & 255) << 12) | (((insn >> 20) & 1) << 11) | (((insn >> 21) & 1023) << 1), 21);
    int c;
    switch (op) {
    case 0x37: v = insn & 0xfffff000u; wr = true; break;
    case 0x17: v = pc + (insn & 0xfffff000u); wr = true; break;
    case 0x6f: v = pc + 4; wr = true; next = pc + (uint32_t)immJ; break;
    case 0x67: v = pc + 4; wr = true; next = (a + (uint32_t)immI) & ~1u; break;
    case 0x63: {
        bool t;
        switch (f3) {
        case 0: t = a == b; break; case 1: t = a != b; break;
        case 4: t = (int32_t)a < (int32_t)b; break; case 5: t = (int32_t)a >= (int32_t)b; break;
        case 6: t = a < b; break; case 7: t = a >= b; break;
        default: take_trap(2); return;
        }
        if (t) next = pc + (uint32_t)immB;
        break;
    }
    case 0x03: {
        unsigned n = 1u << (f3 & 3);
        if ((c = mem_load(a + (uint32_t)immI, n, &v)) >= 0) { take_trap((uint32_t)c); return; }
        if (f3 == 0) v = (uint32_t)sx(v, 8); else if (f3 == 1) v = (uint32_t)sx(v, 16);
        wr = true;
        break;
    }
    case 0x23:
        if ((c = mem_store(a + (uint32_t)immS, 1u << f3, b)) >= 0) { take_trap((uint32_t)c); return; }
        break;
    case 0x13: {
        uint32_t sh = rs2;
        switch (f3) {
        case 0: v = a + (uint32_t)immI; break;
        case 2: v = (int32_t)a < immI; break;
        case 3: v = a < (uint32_t)immI; break;
        case 4: v = a ^ (uint32_t)immI; break;
        case 6: v = a | (uint32_t)immI; break;
        case 7: v = a & (uint32_t)immI; break;
        case 1: v = a << sh; break;
        case 5: v = (f7 & 0x20) ? (uint32_t)((int32_t)a >> sh) : a >> sh; break;
        }
        wr = true;
        break;
    }
    case 0x33:
        if (f7 == 1) {
            switch (f3) {
            case 0: v = a * b; break;
            case 1: v = (uint32_t)(((int64_t)(int32_t)a * (int32_t)b) >> 32); break;
            case 2: v = (uint32_t)(((int64_t)(int32_t)a * (uint64_t)b) >> 32); break;
            case 3: v = (uint32_t)(((uint64_t)a * b) >> 32); break;
            case 4: v = b ? (uint32_t)((int32_t)a / (int32_t)b) : ~0u; break;
            case 5: v = b ? a / b : ~0u; break;
            case 6: v = b ? (uint32_t)((int32_t)a % (int32_t)b) : a; break;
            case 7: v = b ? a % b : a; break;
            }
        } else {
            switch (f3) {
            case 0: v = (f7 & 0x20) ? a - b : a + b; break;
            case 1: v = a << (b & 31); break;
            case 2: v = (int32_t)a < (int32_t)b; break;
            case 3: v = a < b; break;
            case 4: v = a ^ b; break;
            case 5: v = (f7 & 0x20) ? (uint32_t)((int32_t)a >> (b & 31)) : a >> (b & 31); break;
            case 6: v = a | b; break;
            case 7: v = a & b; break;
            }
        }
        wr = true;
        break;
    case 0x0f: break;                                         /* fence, fence.i */
    case 0x73:
        if (insn == 0x00000073u) { take_trap(H.priv == 0 ? 8u : 11u); return; }
        if (insn == 0x00100073u) { take_trap(3); return; }
        if (insn == 0x30200073u) {                            /* mret */
            if (H.priv != 3) { take_trap(2); return; }
            uint32_t mpp = (H.mstatus >> 11) & 3;
            uint32_t mpie = (H.mstatus >> 7) & 1;
            H.mstatus = (H.mstatus & ~(MSTATUS_MIE | MSTATUS_MPP)) | (mpie << 3) | MSTATUS_MPIE;
            H.priv = (int)mpp;
            H.pc = H.mepc;
            H.minstret += !(H.mcountinhibit & 4);
            H.mcycle += !(H.mcountinhibit & 1);
            return;
        }
        if (insn == 0x10500073u) {                            /* wfi */
            if (H.priv == 0 && (H.mstatus & MSTATUS_TW)) { take_trap(2); return; }
            break;
        }
        if (f3 == 0 || f3 == 4) { take_trap(2); return; }
        {
            uint32_t csr = insn >> 20, src = (f3 & 4) ? rs1 : a, old = 0;
            bool write = (f3 & 3) == 1 || src != 0;
            uint32_t nv = 0;
            if (!csr_access(csr, &old, false, 0)) { take_trap(2); return; }
            if ((f3 & 3) == 1) nv = src; else if ((f3 & 3) == 2) nv = old | src; else nv = old & ~src;
            if (write && !csr_access(csr, &old, true, nv)) { take_trap(2); return; }
            v = old; wr = true;
        }
        break;
    case 0x2f: {
        uint32_t f5 = insn >> 27;
        if (f3 != 2) { take_trap(2); return; }
        if (f5 == 2) { if ((c = mem_load(a, 4, &v)) >= 0) { take_trap((uint32_t)c); return; } H.resv = a; wr = true; break; }
        if (f5 == 3) {
            if (H.resv == a) { if ((c = mem_store(a, 4, b)) >= 0) { take_trap((uint32_t)c); return; } v = 0; } else v = 1;
            H.resv = 1; wr = true; break;
        }
        uint32_t old;
        if ((c = mem_load(a, 4, &old)) >= 0) { take_trap((uint32_t)c == 5 ? 7u : (uint32_t)c); return; }
        uint32_t nv = f5 == 0 ? old + b : f5 == 1 ? b : old;
        if ((c = mem_store(a, 4, nv)) >= 0) { take_trap((uint32_t)c); return; }
        v = old; wr = true;
        break;
    }
    default: take_trap(2); return;
    }
    if (wr && rd) H.x[rd] = v;
    H.pc = next;
    H.minstret += !(H.mcountinhibit & 4);
    H.mcycle += !(H.mcountinhibit & 1);
    if (H.priv == 0) atomic_fetch_add(&u_insns, 1);
}

/* the RISC-V bootrom's core 1 wait_for_vector / launch handshake */
static void bootrom(void) {
    uint32_t got[3];
    int phase = 0;
    pthread_mutex_lock(&sio_mx);
    while (f01.count) { uint32_t d; fifo_pop(&f01, &d); }
    fifo_push(&f10, 0);
    pthread_mutex_unlock(&sio_mx);
    for (;;) {
        if (atomic_load(&c1_reset) || atomic_load(&quit)) return;
        uint32_t w;
        pthread_mutex_lock(&sio_mx);
        bool ok = fifo_pop(&f01, &w);
        pthread_mutex_unlock(&sio_mx);
        if (!ok) { usleep(5); continue; }
        if (w == 0) {
            phase = 0;
            pthread_mutex_lock(&sio_mx);
            while (f01.count) { uint32_t d; fifo_pop(&f01, &d); }
            fifo_push(&f10, 0);
            pthread_mutex_unlock(&sio_mx);
            continue;
        }
        if (phase == 0) { if (w != 1) continue; phase = 1; }
        else got[phase++ - 1] = w;
        pthread_mutex_lock(&sio_mx);
        fifo_push(&f10, w);   /* echo */
        pthread_mutex_unlock(&sio_mx);
        if (phase == 4) {
            memset(&H, 0, sizeof H);
            H.priv = 3;
            H.mcountinhibit = 5;
            H.mtvec = got[0];
            H.x[2] = got[1];
            H.pc = got[2];
            H.resv = 1;
            ctx_addr = got[1];
            code_addr = got[2];
            code_len = RV_SUPERVISOR_BLOB_WORDS * 4;
            atomic_store(&boot_mode, 0);
            return;
        }
    }
}

static void *core1_thread(void *arg) {
    (void)arg;
    while (!atomic_load(&quit)) {
        if (atomic_load(&c1_reset) || !atomic_load(&c1_archsel_riscv)) { usleep(20); continue; }
        if (atomic_load(&boot_mode)) { bootrom(); continue; }
        if (atomic_load(&c1_freeze)) { usleep(100); continue; }
        for (int k = 0; k < 2000; k++) {
            /* machine timer interrupt (RP2350-E7: U-mode honours MIE too) */
            if ((H.mie & 0x80) && (H.mstatus & MSTATUS_MIE) && time_us_64() >= mtimecmp) {
                take_trap(0x80000007u);
            }
            step();
            if (atomic_load(&c1_reset)) break;
        }
    }
    return NULL;
}

/* ======================================================================== */
/* tests                                                                    */
/* ======================================================================== */
static int fails, checks;
static char con[65536];
static size_t con_len;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("  FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void pump(void) {
    rvc_poll();
    uint8_t b[512];
    size_t n;
    while ((n = rvc_console_take(b, sizeof b))) {
        if (con_len + n < sizeof con) { memcpy(con + con_len, b, n); con_len += n; con[con_len] = 0; }
    }
    int lvl; char m[160];
    while (rvc_msg_take(&lvl, m, sizeof m)) printf("      [msg %d] %s\n", lvl, m);
}
static bool wait_status(int want_not_running, uint32_t ms) {
    uint64_t end = time_us_64() + ms * 1000ull;
    while (time_us_64() < end) {
        pump();
        if (want_not_running && rvc_state()->status != RV_ST_RUNNING) return true;
    }
    return false;
}
static void settle(uint32_t ms) { uint64_t end = time_us_64() + ms * 1000ull; while (time_us_64() < end) pump(); }

static bool load(const uint8_t *t, size_t tl, const uint8_t *d, size_t dl) {
    char err[128];
    con_len = 0; con[0] = 0;
    bool ok = rvc_load(t, (uint32_t)tl, d, (uint32_t)dl, 0, 0x1234, err, sizeof err);
    if (!ok) printf("      load failed: %s\n", err);
    return ok;
}
#define LOAD(P) load(P_##P##_text, sizeof P_##P##_text, P_##P##_data, P_##P##_DLEN)
static bool run(void) { char e[128]; bool ok = rvc_run(e, sizeof e); if (!ok) printf("      run: %s\n", e); return ok; }
static bool stepi(void) { char e[128]; bool ok = rvc_step(e, sizeof e); if (!ok) printf("      step: %s\n", e); return ok; }

#define S (rvc_state())
#define TB (rvc_info()->text_base)
#define RWB (rvc_info()->rw_base)

static void expect_fault(const char *name, const uint8_t *t, size_t tl, const uint8_t *d, size_t dl,
                         uint32_t cause, uint32_t addr, uint32_t a0) {
    printf("  %s\n", name);
    CHECK(load(t, tl, d, dl), "load");
    if (a0) {
        uint32_t r[32]; char e[64];
        memcpy(r, S->regs, sizeof r);
        r[10] = a0;
        CHECK(rvc_set_state(r, S->pc, S->brk, e, sizeof e), "set_state %s", e);
    }
    CHECK(run(), "run");
    CHECK(wait_status(1, 500), "finished");
    CHECK(S->status == RV_ST_FAULT && S->cause == cause, "status %d cause %u (want fault %u)", S->status, S->cause, cause);
    if (addr != 0xffffffffu) CHECK(S->fault_addr == addr, "fault addr 0x%08x want 0x%08x", S->fault_addr, addr);
}
#define FAULT(name, P, cause, addr, a0) expect_fault(name, P_##P##_text, sizeof P_##P##_text, P_##P##_data, P_##P##_DLEN, cause, addr, a0)

int main(void) {
    pthread_t th;
    (void)time_us_64();
    pthread_create(&th, NULL, core1_thread, NULL);

    printf("[init] launching the supervisor on the emulated Hazard3\n");
    rvc_init();
    const rv_info_t *I = rvc_info();
    sb_base = I->sandbox;
    printf("  sandbox 0x%08x  ctx 0x%08x  code 0x%08x  cal %u cyc / %u ins  mtime %u Hz\n",
           I->sandbox, ctx_addr, code_addr, I->cal_cyc, I->cal_ins, I->mtime_hz);
    CHECK(I->core1_ok, "core 1 launched (%s)", I->err);
    CHECK(I->archsel_status == 2, "archsel status");
    CHECK(I->cal_ins > 0 && I->cal_ins < 80, "calibration instret plausible: %u", I->cal_ins);
    CHECK(((uintptr_t)&I) || 1, "-");

    printf("[hello] print_string, print_int, exit2\n");
    CHECK(LOAD(HELLO), "load");
    CHECK(S->status == RV_ST_READY, "ready");
    CHECK(run() && wait_status(1, 500), "run");
    CHECK(S->status == RV_ST_EXITED && S->exit_code == 3, "exited with 3 (status %d code %d)", S->status, S->exit_code);
    settle(5);
    CHECK(strcmp(con, "hi\n-42") == 0, "console \"%s\"", con);

    printf("[sum] exact user-mode instruction count\n");
    CHECK(LOAD(SUM) && run() && wait_status(1, 500), "run");
    settle(5);
    CHECK(strcmp(con, "5050") == 0, "console \"%s\"", con);
    CHECK(S->instret == 308, "instret %llu (want 308)", (unsigned long long)S->instret);
    CHECK(S->cycles >= 300 && S->cycles < 400, "cycles %llu", (unsigned long long)S->cycles);

    printf("[spin] infinite loop: Stop, then time limit\n");
    CHECK(LOAD(SPIN) && run(), "run");
    settle(300);
    CHECK(S->status == RV_ST_RUNNING, "still running");
    rvc_stop();
    CHECK(wait_status(1, 200), "stopped quickly");
    CHECK(S->status == RV_ST_PAUSED && S->reason == RV_RS_STOPPED, "paused/stopped (%d/%d)", S->status, S->reason);
    CHECK(S->pc == TB, "pc in the loop");
    CHECK(S->instret > 10000, "it really ran: %llu", (unsigned long long)S->instret);
    rvc_set_time_limit(200);
    uint64_t t0 = time_us_64();
    CHECK(run() && wait_status(1, 1000), "run to time limit");
    CHECK(S->reason == RV_RS_TIMELIMIT, "time limit reason %d", S->reason);
    CHECK(time_us_64() - t0 >= 190000, "took the limit");
    rvc_set_time_limit(10000);

    printf("[breakpoints]\n");
    CHECK(LOAD(BP), "load");
    uint32_t bp = TB + 4;
    rvc_set_breakpoints(&bp, 1);
    CHECK(run() && wait_status(1, 300), "run to bp");
    CHECK(S->reason == RV_RS_BREAKPOINT && S->pc == bp && S->regs[5] == 0, "bp 1: reason %d pc 0x%x t0 %u", S->reason, S->pc, S->regs[5]);
    CHECK(run() && wait_status(1, 300), "run to bp again");
    CHECK(S->reason == RV_RS_BREAKPOINT && S->pc == bp && S->regs[5] == 1, "bp 2: t0 %u", S->regs[5]);
    CHECK(stepi() && wait_status(1, 300), "step from bp");
    CHECK(S->pc == bp + 4 && S->regs[5] == 2, "step: pc 0x%x t0 %u", S->pc, S->regs[5]);
    rvc_set_breakpoints(NULL, 0);
    CHECK(run() && wait_status(1, 500), "run to end");
    CHECK(S->status == RV_ST_EXITED && S->regs[5] == 1000, "exit, t0=%u", S->regs[5]);
    /* breakpoint added while running */
    CHECK(LOAD(SPIN) && run(), "spin");
    settle(20);
    bp = TB;
    rvc_set_breakpoints(&bp, 1);
    CHECK(wait_status(1, 300), "live breakpoint hit");
    CHECK(S->reason == RV_RS_BREAKPOINT, "reason %d", S->reason);
    rvc_set_breakpoints(NULL, 0);

    printf("[breakpoints around ecalls, and on lines next to each other]\n");
    {
        /* +12, +24 and +36 are ecalls */
        const uint32_t all[] = {TB + 12, TB + 16, TB + 20, TB + 28};
        CHECK(LOAD(HELLO), "load");
        rvc_set_breakpoints(all, 4);
        for (unsigned k = 0; k < 4; k++) {
            CHECK(run() && wait_status(1, 300), "run to breakpoint %u", k);
            CHECK(S->reason == RV_RS_BREAKPOINT && S->pc == all[k], "breakpoint %u: reason %d pc +%u (want +%u)",
                  k, S->reason, S->pc - TB, all[k] - TB);
        }
        CHECK(run() && wait_status(1, 300) && S->status == RV_ST_EXITED, "then to the end");
        settle(5);
        CHECK(strcmp(con, "hi\n-42") == 0, "every ecall ran once: \"%s\"", con);
        /* only one, after two ecalls */
        CHECK(LOAD(HELLO), "load");
        rvc_set_breakpoints(&all[3], 1);
        CHECK(run() && wait_status(1, 300), "run");
        CHECK(S->reason == RV_RS_BREAKPOINT && S->pc == all[3], "after ecalls: reason %d pc +%u", S->reason, S->pc - TB);
        /* set while the program sleeps in an ecall */
        CHECK(LOAD(SLEEP), "load");
        rvc_set_breakpoints(NULL, 0);
        CHECK(run(), "run");
        settle(20);
        uint32_t after = TB + 12;
        rvc_set_breakpoints(&after, 1);
        CHECK(wait_status(1, 500) && S->reason == RV_RS_BREAKPOINT && S->pc == after, "set during sleep: reason %d", S->reason);
        rvc_set_breakpoints(NULL, 0);
    }

    printf("[step] successors, stores recorded for back-step\n");
    CHECK(LOAD(STEP), "load");
    const uint32_t want_pc[] = {4, 8, 12, 16, 20, 28, 32, 44, 48, 36, 40};
    uint32_t seq0 = S->step_seq;
    for (unsigned k = 0; k < sizeof want_pc / sizeof want_pc[0]; k++) {
        uint32_t pc_before = S->pc;
        CHECK(stepi() && wait_status(1, 300), "step %u", k);
        CHECK(S->status == RV_ST_PAUSED && S->pc == TB + want_pc[k], "step %u from +%u: pc +%u (want +%u) st %d/%d",
              k, pc_before - TB, S->pc - TB, want_pc[k], S->status, S->reason);
        CHECK(S->step_seq == seq0 + k + 1 && !S->step_escaped, "step_seq/escaped at %u", k);
        if (pc_before == TB + 12) CHECK(S->st_len == 4 && S->st_addr == RWB + 4 && S->st_old[0] == 2, "sw record");
        if (pc_before == TB + 16) CHECK(S->st_len == 1 && S->st_addr == RWB + 8 && S->st_old[0] == 3, "sb record");
        if (pc_before == TB + 0) CHECK(S->st_len == 0, "no store record for la");
    }
    CHECK(S->regs[7] == 100, "t2 = 100 (%u)", S->regs[7]);
    CHECK(stepi() && wait_status(1, 300) && S->status == RV_ST_EXITED, "final ecall exits");
    /* back-step by restoring state, like the web UI does */
    {
        uint32_t r[32]; char e[64]; uint8_t old = 2;
        memcpy(r, S->regs, sizeof r);
        CHECK(rvc_write_mem(RWB + 4, &old, 1, e, sizeof e), "write_mem");
        r[7] = 0;
        CHECK(rvc_set_state(r, TB + 28, S->brk, e, sizeof e), "set_state");
        CHECK(S->status == RV_ST_PAUSED && S->pc == TB + 28, "paused at +28");
        CHECK(stepi() && wait_status(1, 300) && S->regs[7] == 2, "lw sees restored memory: t2=%u", S->regs[7]);
    }

    printf("[sandbox faults]\n");
    FAULT("store into code", F_STORE_TEXT, 7, TB, 0);
    FAULT("load from peripherals (hardwired PMP region must be overridden)", F_PERIPH, 5, 0x40000000u, 0);
    FAULT("load from the SIO FIFO", F_SIO, 5, 0xd0000050u, 0);
    FAULT("misaligned load", F_MISALIGN, 4, RWB + 2, 0);
    FAULT("write mstatus from user mode", F_CSR, 2, 0xffffffffu, 0);
    FAULT("execute from data", F_EXEC_DATA, 1, RWB, 0);
    FAULT("wfi in user mode", F_WFI, 2, 0xffffffffu, 0);
    FAULT("load from the ctx block", F_PTR, 5, ctx_addr, ctx_addr);
    FAULT("store to the supervisor code", F_PTR_STORE, 7, code_addr, code_addr);
    FAULT("load just below the sandbox", F_PTR, 5, I->sandbox - 4, I->sandbox - 4);
    FAULT("load just above the sandbox", F_PTR, 5, I->sandbox_end, I->sandbox_end);
    FAULT("unknown ecall", BADECALL, 8, 0xffffffffu, 0);
    FAULT("GPIO 23 (Wi-Fi) refused", GPIO_BAD, 8, 0xffffffffu, 0);
    CHECK(atomic_load(&bus_errors) == 0, "no access escaped the PMP: %s", last_bus_error);
    CHECK(atomic_load(&m_traps) == 0, "no machine-mode traps");

    printf("[counters] rdcycle/rdinstret allowed in user mode\n");
    CHECK(LOAD(COUNTERS) && run() && wait_status(1, 300) && S->status == RV_ST_EXITED, "exits (status %d)", S->status);

    printf("[ebreak]\n");
    CHECK(LOAD(EBREAK) && run() && wait_status(1, 300), "run");
    CHECK(S->reason == RV_RS_EBREAK && S->regs[5] == 1 && S->pc == TB + 8, "paused after ebreak (pc +%u)", S->pc - TB);
    CHECK(run() && wait_status(1, 300) && S->status == RV_ST_EXITED && S->regs[5] == 2, "continues");

    printf("[end of program / ret]\n");
    CHECK(LOAD(RANOFF) && run() && wait_status(1, 300), "run");
    CHECK(S->status == RV_ST_EXITED && S->reason == RV_RS_RANOFF, "ran off: %d/%d", S->status, S->reason);
    CHECK(LOAD(RET) && run() && wait_status(1, 300), "run");
    CHECK(S->status == RV_ST_EXITED && S->reason == RV_RS_RANOFF, "ret: %d/%d", S->status, S->reason);

    printf("[sbrk]\n");
    CHECK(LOAD(SBRK) && run() && wait_status(1, 300) && S->status == RV_ST_EXITED, "exits");
    CHECK(S->regs[8] == RWB && S->regs[6] == 77 && S->regs[9] == 0xffffffffu, "s0 0x%x t1 %u s1 0x%x", S->regs[8], S->regs[6], S->regs[9]);

    printf("[sleep ecall + stop during sleep]\n");
    t0 = time_us_64();
    CHECK(LOAD(SLEEP) && run() && wait_status(1, 1000) && S->status == RV_ST_EXITED, "exits");
    CHECK(time_us_64() - t0 >= 95000, "slept");
    CHECK(LOAD(SLEEP) && run(), "run");
    settle(20);
    CHECK(S->sleeping, "sleeping");
    rvc_stop();
    CHECK(S->status == RV_ST_PAUSED && S->reason == RV_RS_STOPPED, "stopped while sleeping");

    printf("[console back-pressure] 30000 chars through a 16 KB buffer\n");
    rvc_set_time_limit(0);   /* 30000 round trips take a while on a busy PC */
    CHECK(LOAD(PRINTLOTS) && run(), "run");
    {
        /* don't drain for a while: the program must wait, not lose output */
        uint64_t end = time_us_64() + 200000;
        while (time_us_64() < end) rvc_poll();
        CHECK(S->status == RV_ST_RUNNING, "blocked on output");
        CHECK(wait_status(1, 90000), "finishes once drained");
        settle(10);
        size_t xs = 0;
        for (size_t i = 0; i < con_len; i++) xs += con[i] == 'x';
        CHECK(xs == 30000 && con_len == 30000, "got %zu chars (status %d, reason %d)", con_len, S->status, S->reason);
    }
    rvc_set_time_limit(DEFAULT_TIME_LIMIT_MS);

    printf("[long string] stopping in the middle, then Run: no part of it comes twice\n");
    for (int by_limit = 0; by_limit < 2; by_limit++) {
        static uint8_t str[30001];
        for (size_t i = 0; i < 30000; i++) str[i] = (uint8_t)('a' + i % 23);
        CHECK(load(P_PRINTSTR_text, sizeof P_PRINTSTR_text, str, sizeof str), "load");
        rvc_set_time_limit(by_limit ? 100 : 0);
        CHECK(run(), "run");
        uint64_t end = time_us_64() + 150000;
        while (time_us_64() < end) rvc_poll();   /* nobody reads the console: it fills up */
        if (!by_limit) rvc_stop();
        CHECK(S->status == RV_ST_PAUSED && S->reason == (by_limit ? RV_RS_TIMELIMIT : RV_RS_STOPPED), "paused (%d, %d)", S->status, S->reason);
        rvc_set_time_limit(0);
        settle(5);
        CHECK(run() && wait_status(1, 5000) && S->status == RV_ST_EXITED, "finishes (%d, %d)", S->status, S->reason);
        settle(5);
        CHECK(con_len > 1000 && con_len <= 30000 && !memcmp(con, str, con_len), "got %zu chars, not the start of the string", con_len);
    }
    rvc_set_time_limit(DEFAULT_TIME_LIMIT_MS);

    printf("[watchdog] core 1 hangs mid-run -> reset and relaunch\n");
    CHECK(LOAD(SPIN) && run(), "run");
    settle(20);
    atomic_store(&c1_freeze, 1);
    CHECK(wait_status(1, 2000), "watchdog fired");
    atomic_store(&c1_freeze, 0);
    CHECK(S->status == RV_ST_FAULT && S->reason == RV_RS_CORE1_RESET, "status %d reason %d", S->status, S->reason);
    CHECK(rvc_info()->core1_ok && rvc_info()->launches == 2, "relaunched (launches %u)", rvc_info()->launches);
    CHECK(LOAD(HELLO) && run() && wait_status(1, 500) && S->exit_code == 3, "works after relaunch");

    printf("[reload while running]\n");
    CHECK(LOAD(SPIN) && run(), "run");
    settle(10);
    CHECK(LOAD(SUM) && S->status == RV_ST_READY, "load replaced the running program");
    CHECK(run() && wait_status(1, 500) && S->instret == 308, "and it runs");

    atomic_store(&quit, 1);
    pthread_join(th, NULL);
    printf("\n%d/%d checks passed%s\n", checks - fails, checks, fails ? "  <-- FAILURES" : "");
    return fails != 0;
}
