/*
 * rv_decode.h - just enough RISC-V decoding for core 0 to single-step the
 * Hazard3 natively:
 *   - where can execution go next? (so we can plant c.ebreak there)
 *   - which bytes will this instruction overwrite? (so back-step can undo)
 *   - what address did a faulting load/store use? (mtval is hardwired to 0
 *     on Hazard3, so we work it out ourselves)
 *
 * Pure C, no SDK dependencies, unit-tested on the host (test/test_decode.c).
 */
#ifndef RV_DECODE_H
#define RV_DECODE_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint8_t  len;           /* 2 (compressed) or 4                       */
    uint8_t  n_succ;        /* number of possible next pcs (1 or 2)      */
    uint32_t succ[2];       /* possible next pcs                         */
    bool     is_ctrl;       /* jump/branch                               */
    bool     is_ecall;
    bool     is_ebreak;
    /* memory written by this instruction (st_len == 0: none)            */
    uint32_t st_addr;
    uint8_t  st_len;
    /* memory read by this instruction (ld_len == 0: none)               */
    uint32_t ld_addr;
    uint8_t  ld_len;
} rv_insn_info_t;

/* Returns the memory word at addr, or 0 if it can't be read. Only needed for
 * Zcmp cm.popret / cm.popretz, whose target comes from the stack. */
typedef uint32_t (*rv_read32_fn)(uint32_t addr);

static inline unsigned rv_insn_len(uint16_t low_half) {
    return ((low_half & 3u) == 3u) ? 4u : 2u;
}

/* x[0] must be 0. insn holds the instruction (upper 16 bits ignored for
 * compressed ones). read32 may be NULL. */
void rv_analyze(uint32_t pc, uint32_t insn, const uint32_t x[32],
                rv_read32_fn read32, rv_insn_info_t *out);

#endif
