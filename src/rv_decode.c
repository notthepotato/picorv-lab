/* rv_decode.c - see rv_decode.h */
#include "rv_decode.h"

#include <string.h>

static inline int32_t sext(uint32_t v, unsigned bits) {
    uint32_t m = 1u << (bits - 1);
    v &= (bits == 32) ? 0xffffffffu : ((1u << bits) - 1u);
    return (int32_t)((v ^ m) - m);
}

static inline uint32_t bits(uint32_t v, unsigned hi, unsigned lo) {
    return (v >> lo) & ((1u << (hi - lo + 1)) - 1u);
}

static int32_t imm_i(uint32_t i) { return sext(i >> 20, 12); }
static int32_t imm_s(uint32_t i) { return sext((bits(i, 31, 25) << 5) | bits(i, 11, 7), 12); }
static int32_t imm_b(uint32_t i) {
    return sext((bits(i, 31, 31) << 12) | (bits(i, 7, 7) << 11) |
                (bits(i, 30, 25) << 5) | (bits(i, 11, 8) << 1), 13);
}
static int32_t imm_j(uint32_t i) {
    return sext((bits(i, 31, 31) << 20) | (bits(i, 19, 12) << 12) |
                (bits(i, 20, 20) << 11) | (bits(i, 30, 21) << 1), 21);
}
/* CJ format (c.j / c.jal) */
static int32_t imm_cj(uint32_t i) {
    uint32_t v = (bits(i, 12, 12) << 11) | (bits(i, 11, 11) << 4) |
                 (bits(i, 10, 9) << 8) | (bits(i, 8, 8) << 10) |
                 (bits(i, 7, 7) << 6) | (bits(i, 6, 6) << 7) |
                 (bits(i, 5, 3) << 1) | (bits(i, 2, 2) << 5);
    return sext(v, 12);
}
/* CB format (c.beqz / c.bnez) */
static int32_t imm_cb(uint32_t i) {
    uint32_t v = (bits(i, 12, 12) << 8) | (bits(i, 11, 10) << 3) |
                 (bits(i, 6, 5) << 6) | (bits(i, 4, 3) << 1) | (bits(i, 2, 2) << 5);
    return sext(v, 9);
}

static void one(rv_insn_info_t *o, uint32_t a) { o->n_succ = 1; o->succ[0] = a; }
static void two(rv_insn_info_t *o, uint32_t a, uint32_t b) {
    if (a == b) { one(o, a); return; }
    o->n_succ = 2; o->succ[0] = a; o->succ[1] = b;
}

/* Zcmp register-list size and stack adjustment (RV32) */
static unsigned zcmp_nregs(unsigned rlist) { return rlist == 15 ? 13u : rlist - 3u; }
static uint32_t zcmp_stack_adj(unsigned rlist, unsigned spimm) {
    uint32_t base = (zcmp_nregs(rlist) * 4u + 15u) & ~15u;
    return base + spimm * 16u;
}

static void analyze16(uint32_t pc, uint32_t i, const uint32_t x[32],
                      rv_read32_fn read32, rv_insn_info_t *o) {
    unsigned q = i & 3u, f3 = bits(i, 15, 13);
    uint32_t next = pc + 2;
    one(o, next);

    if (q == 0) {
        unsigned rs1p = 8 + bits(i, 9, 7);
        if (f3 == 2 || f3 == 6) {                       /* c.lw / c.sw */
            uint32_t off = (bits(i, 12, 10) << 3) | (bits(i, 6, 6) << 2) | (bits(i, 5, 5) << 6);
            uint32_t a = x[rs1p] + off;
            if (f3 == 2) { o->ld_addr = a; o->ld_len = 4; }
            else         { o->st_addr = a; o->st_len = 4; }
        } else if (f3 == 4) {                           /* Zcb loads/stores */
            unsigned f6 = bits(i, 15, 10);
            uint32_t b5 = bits(i, 5, 5), b6 = bits(i, 6, 6);
            if (f6 == 0x20) { o->ld_addr = x[rs1p] + ((b5 << 1) | b6); o->ld_len = 1; } /* c.lbu */
            else if (f6 == 0x21) { o->ld_addr = x[rs1p] + (b5 << 1); o->ld_len = 2; }   /* c.lhu/c.lh */
            else if (f6 == 0x22) { o->st_addr = x[rs1p] + ((b5 << 1) | b6); o->st_len = 1; } /* c.sb */
            else if (f6 == 0x23 && !b6) { o->st_addr = x[rs1p] + (b5 << 1); o->st_len = 2; } /* c.sh */
        }
    } else if (q == 1) {
        if (f3 == 1 || f3 == 5) {                       /* c.jal / c.j */
            o->is_ctrl = true;
            one(o, pc + (uint32_t)imm_cj(i));
        } else if (f3 == 6 || f3 == 7) {                /* c.beqz / c.bnez */
            o->is_ctrl = true;
            two(o, next, pc + (uint32_t)imm_cb(i));
        }
    } else if (q == 2) {
        unsigned rd = bits(i, 11, 7), rs2 = bits(i, 6, 2);
        if (f3 == 4) {
            if (!bits(i, 12, 12)) {
                if (rs2 == 0 && rd != 0) { o->is_ctrl = true; one(o, x[rd] & ~1u); } /* c.jr */
            } else {
                if (rd == 0 && rs2 == 0) { o->is_ebreak = true; }                    /* c.ebreak */
                else if (rs2 == 0) { o->is_ctrl = true; one(o, x[rd] & ~1u); }       /* c.jalr */
            }
        } else if (f3 == 2) {                           /* c.lwsp */
            uint32_t off = (bits(i, 12, 12) << 5) | (bits(i, 6, 4) << 2) | (bits(i, 3, 2) << 6);
            o->ld_addr = x[2] + off; o->ld_len = 4;
        } else if (f3 == 6) {                           /* c.swsp */
            uint32_t off = (bits(i, 12, 9) << 2) | (bits(i, 8, 7) << 6);
            o->st_addr = x[2] + off; o->st_len = 4;
        } else if (f3 == 5) {                           /* Zcmp */
            unsigned op = bits(i, 12, 8), rlist = bits(i, 7, 4), spimm = bits(i, 3, 2);
            if (rlist >= 4) {
                unsigned n = zcmp_nregs(rlist);
                uint32_t adj = zcmp_stack_adj(rlist, spimm);
                if (op == 0x18) {                       /* cm.push */
                    o->st_addr = x[2] - 4u * n; o->st_len = (uint8_t)(4u * n);
                } else if (op == 0x1a || op == 0x1c || op == 0x1e) {
                    o->ld_addr = x[2] + adj - 4u * n; o->ld_len = (uint8_t)(4u * n);
                    if (op != 0x1a) {                   /* cm.popret(z): jump to loaded ra */
                        o->is_ctrl = true;
                        uint32_t ra = read32 ? read32(x[2] + adj - 4u) : 0;
                        one(o, ra & ~1u);
                    }
                }
            }
        }
    }
}

void rv_analyze(uint32_t pc, uint32_t insn, const uint32_t x[32],
                rv_read32_fn read32, rv_insn_info_t *o) {
    memset(o, 0, sizeof(*o));
    if ((insn & 3u) != 3u) {
        o->len = 2;
        analyze16(pc, insn & 0xffffu, x, read32, o);
        return;
    }
    o->len = 4;
    uint32_t next = pc + 4;
    one(o, next);
    unsigned opc = insn & 0x7fu, f3 = bits(insn, 14, 12);
    unsigned rs1 = bits(insn, 19, 15);
    switch (opc) {
    case 0x6f:                                          /* jal */
        o->is_ctrl = true;
        one(o, pc + (uint32_t)imm_j(insn));
        break;
    case 0x67:                                          /* jalr */
        o->is_ctrl = true;
        one(o, (x[rs1] + (uint32_t)imm_i(insn)) & ~1u);
        break;
    case 0x63:                                          /* branches */
        o->is_ctrl = true;
        two(o, next, pc + (uint32_t)imm_b(insn));
        break;
    case 0x03:                                          /* loads */
        o->ld_addr = x[rs1] + (uint32_t)imm_i(insn);
        o->ld_len = (uint8_t)(1u << (f3 & 3u));
        break;
    case 0x23:                                          /* stores */
        if (f3 <= 2) {
            o->st_addr = x[rs1] + (uint32_t)imm_s(insn);
            o->st_len = (uint8_t)(1u << f3);
        }
        break;
    case 0x2f:                                          /* A extension */
        if (f3 == 2) {
            unsigned f5 = bits(insn, 31, 27);
            o->ld_addr = x[rs1]; o->ld_len = 4;
            if (f5 != 0x02) { o->st_addr = x[rs1]; o->st_len = 4; } /* all but lr.w */
            if (f5 == 0x03) { o->ld_len = 0; }                         /* sc.w only writes */
        }
        break;
    case 0x73:
        if (insn == 0x00000073u) o->is_ecall = true;
        else if (insn == 0x00100073u) o->is_ebreak = true;
        break;
    default:
        break;
    }
}
