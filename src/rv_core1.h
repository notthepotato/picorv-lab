/*
 * rv_core1.h - runs your RISC-V programs on the Hazard3 core 1.
 *
 * Core 0 (Arm) switches core 1 to RISC-V, boots a tiny supervisor on it and
 * then drives everything from here: loading programs into the sandbox,
 * running at full speed, single-stepping, breakpoints, and servicing ecalls.
 *
 * Everything in this file runs on core 0 from the main loop (no IRQs).
 */
#ifndef RV_CORE1_H
#define RV_CORE1_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- sandbox layout (offsets from the 64 KB-aligned sandbox base) ------- */
#define SANDBOX_SIZE    0x10000u
#define TEXT_OFF        0x0000u     /* 16 KB code,  user: read + execute   */
#define TEXT_SIZE       0x4000u
#define RW_OFF          0x4000u     /* 48 KB data + heap + stack, read/write */
#define RW_SIZE         0xC000u
#define MAX_TEXT_BYTES  (TEXT_SIZE - 4) /* keep a zero word after the code  */
#define MAX_DATA_BYTES  0x8000u
#define STACK_RESERVE   0x2000u     /* sbrk can't grow into the top 8 KB   */
#define MAX_BREAKPOINTS 64

/* Program status (shared with the web UI - keep numbers stable) */
enum {
    RV_ST_NOPROG = 0, RV_ST_READY = 1, RV_ST_RUNNING = 2, RV_ST_PAUSED = 3,
    RV_ST_EXITED = 4, RV_ST_FAULT = 5, RV_ST_DOWN = 6,
};
/* Why the program last stopped (shared with the web UI) */
enum {
    RV_RS_NONE = 0, RV_RS_LOADED = 1, RV_RS_STEP = 2, RV_RS_BREAKPOINT = 3,
    RV_RS_EBREAK = 4, RV_RS_STOPPED = 5, RV_RS_TIMELIMIT = 6, RV_RS_EXIT = 7,
    RV_RS_FAULT = 8, RV_RS_RANOFF = 9, RV_RS_CORE1_RESET = 10, RV_RS_EDITED = 11,
};

typedef struct {
    uint8_t  status, reason;
    bool     sleeping;              /* inside a sleep ecall                 */
    uint32_t seq;                   /* bumps on every published change      */
    uint32_t pc, regs[32];
    uint32_t exit_code, cause, fault_addr, brk, ecalls;
    uint64_t cycles, instret;       /* user-mode only, since load           */
    uint64_t run_cycles, run_instret; /* for the most recent Run            */
    uint32_t wall_us, run_wall_us;
    uint32_t prog_id;
    /* last completed single step, for back-step */
    uint32_t step_seq, st_addr;
    uint8_t  st_len;
    bool     step_escaped;          /* history can't undo this one          */
    uint8_t  st_old[64];            /* bytes the step overwrote             */
} rv_state_t;

typedef struct {
    bool     core1_ok;
    uint32_t archsel_status;
    char     err[112];
    uint32_t sandbox, text_base, rw_base, sandbox_end, stack_top;
    uint32_t heap_limit;
    uint32_t cal_cyc, cal_ins;      /* per-entry overhead that gets removed */
    uint32_t clk_hz, mtime_hz;
    uint32_t launches;
    uint32_t time_limit_ms;
    uint32_t gpio_mask;
} rv_info_t;

void rvc_init(void);
void rvc_poll(void);

const rv_info_t  *rvc_info(void);
const rv_state_t *rvc_state(void);
void rvc_live_update(void);         /* refresh counters while running       */

/* All of these return false and fill err on failure. */
bool rvc_load(const uint8_t *text, uint32_t text_len,
              const uint8_t *data, uint32_t data_len,
              uint32_t entry_off, uint32_t prog_id, char *err, size_t errn);
bool rvc_run(char *err, size_t errn);
bool rvc_step(char *err, size_t errn);
void rvc_stop(void);
bool rvc_set_breakpoints(const uint32_t *addrs, unsigned n);
bool rvc_set_state(const uint32_t regs[32], uint32_t pc, uint32_t brk,
                   char *err, size_t errn);
bool rvc_write_mem(uint32_t addr, const uint8_t *src, uint32_t len,
                   char *err, size_t errn);
/* Copies up to len readable bytes at addr; returns how many (0 = invalid). */
uint32_t rvc_read_mem(uint32_t addr, uint8_t *dst, uint32_t len);
void rvc_set_time_limit(uint32_t ms);
bool rvc_hard_reset(void);

/* Program console output and status messages, drained by the web layer. */
size_t rvc_console_take(uint8_t *dst, size_t max);
size_t rvc_console_pending(void);
enum { MSG_INFO = 0, MSG_WARN = 1, MSG_ERROR = 2 };
bool rvc_msg_take(int *level, char *buf, size_t n);

/* Provided by main.c: the Pico 2 W LED hangs off the Wi-Fi chip. */
void board_led_set(bool on);

#endif
