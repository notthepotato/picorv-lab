/*
 * Host unit test for src/rv_decode.c (the instruction analysis the firmware
 * uses for single-stepping, back-step and fault addresses).
 *
 *   cc -I../src -o test_decode test_decode.c ../src/rv_decode.c && ./test_decode
 *
 * Encodings were produced with llvm-mc.
 */
#include <stdio.h>
#include <string.h>

#include "rv_decode.h"

static int fails;
#define CHECK(cond, ...) do { if (!(cond)) { fails++; printf("FAIL %s: ", name); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint32_t x[32];
static uint32_t fake_mem(uint32_t a) { return a == 0x2001fff0u + 16u - 4u ? 0x20010444u : 0xdeadbeefu; }

static void expect(const char *name, uint32_t insn, unsigned len, unsigned n, uint32_t s0, uint32_t s1,
                   uint32_t st, unsigned stlen) {
    const uint32_t pc = 0x20010100u;
    rv_insn_info_t o;
    rv_analyze(pc, insn, x, fake_mem, &o);
    CHECK(o.len == len, "len %u != %u", o.len, len);
    CHECK(o.n_succ == n, "n_succ %u != %u", o.n_succ, n);
    if (n >= 1) CHECK(o.succ[0] == s0, "succ0 0x%08x != 0x%08x", o.succ[0], s0);
    if (n >= 2) CHECK(o.succ[1] == s1, "succ1 0x%08x != 0x%08x", o.succ[1], s1);
    CHECK(o.st_len == stlen, "st_len %u != %u", o.st_len, stlen);
    if (stlen) CHECK(o.st_addr == st, "st_addr 0x%08x != 0x%08x", o.st_addr, st);
}

int main(void) {
    const uint32_t P = 0x20010100u;
    for (int i = 0; i < 32; i++) x[i] = 0x20014000u + 0x100u * (uint32_t)i;
    x[0] = 0;
    x[2] = 0x2001fff0u;     /* sp */
    x[10] = 0x20010201u;    /* a0 (odd on purpose: jalr clears bit 0) */
    x[11] = 0x20014abcu;    /* a1 */
    x[6] = 0x20010300u;     /* t1 */

    /* 32-bit control flow */
    expect("jal ra,128",      0x080000efu, 4, 1, P + 128, 0, 0, 0);
    expect("j -16",           0xff1ff06fu, 4, 1, P - 16, 0, 0, 0);
    expect("jalr t0,12(a0)",  0x00c502e7u, 4, 1, (x[10] + 12) & ~1u, 0, 0, 0);
    expect("jalr x0,-1(a1)",  0xfff58067u, 4, 1, (x[11] - 1) & ~1u, 0, 0, 0);
    expect("beq a0,a1,64",    0x04b50063u, 4, 2, P + 4, P + 64, 0, 0);
    expect("bgeu t0,t1,-8",   0xfe62fce3u, 4, 2, P + 4, P - 8, 0, 0);
    /* 32-bit stores / atomics */
    expect("sw a0,-4(sp)",    0xfea12e23u, 4, 1, P + 4, 0, x[2] - 4, 4);
    expect("sh t1,6(a2)",     0x00661323u, 4, 1, P + 4, 0, x[12] + 6, 2);
    expect("sb t2,2047(a3)",  0x7e768fa3u, 4, 1, P + 4, 0, x[13] + 2047, 1);
    expect("amoadd.w",        0x00c5a52fu, 4, 1, P + 4, 0, x[11], 4);
    expect("sc.w",            0x18c5a52fu, 4, 1, P + 4, 0, x[11], 4);
    expect("lr.w",            0x1005a52fu, 4, 1, P + 4, 0, 0, 0);
    expect("lw a0,-8(sp)",    0xff812503u, 4, 1, P + 4, 0, 0, 0);
    expect("add",             0x00c58533u, 4, 1, P + 4, 0, 0, 0);
    /* compressed control flow */
    expect("c.j 64",          0xa081u, 2, 1, P + 64, 0, 0, 0);
    expect("c.jal 64",        0x2081u, 2, 1, P + 64, 0, 0, 0);
    expect("c.beqz s0,32",    0xc005u, 2, 2, P + 2, P + 32, 0, 0);
    expect("c.bnez a5,-32",   0xf3e5u, 2, 2, P + 2, P - 32, 0, 0);
    expect("c.jr a0",         0x8502u, 2, 1, x[10] & ~1u, 0, 0, 0);
    expect("c.jalr t1",       0x9302u, 2, 1, x[6] & ~1u, 0, 0, 0);
    /* compressed stores (C, Zcb) */
    expect("c.swsp a0,60(sp)", 0xde2au, 2, 1, P + 2, 0, x[2] + 60, 4);
    expect("c.sw a1,124(a2)", 0xde6cu, 2, 1, P + 2, 0, x[12] + 124, 4);
    expect("c.sb a1,3(a2)",   0x8a6cu, 2, 1, P + 2, 0, x[12] + 3, 1);
    expect("c.sh a1,2(a2)",   0x8e2cu, 2, 1, P + 2, 0, x[12] + 2, 2);
    /* Zcmp */
    expect("cm.push {ra},-16", 0xb842u, 2, 1, P + 2, 0, x[2] - 4, 4);
    expect("cm.push {ra,s0-s11},-112", 0xb8feu, 2, 1, P + 2, 0, x[2] - 52, 52);
    expect("cm.popret {ra,s0},16", 0xbe52u, 2, 1, 0x20010444u, 0, 0, 0);

    /* flags */
    {
        const char *name = "ecall/ebreak flags";
        rv_insn_info_t o;
        rv_analyze(P, 0x00000073u, x, NULL, &o); CHECK(o.is_ecall && !o.is_ebreak, "ecall");
        rv_analyze(P, 0x00100073u, x, NULL, &o); CHECK(o.is_ebreak && !o.is_ecall, "ebreak");
        rv_analyze(P, 0x9002u, x, NULL, &o);     CHECK(o.is_ebreak && o.len == 2, "c.ebreak");
        rv_analyze(P, 0x0035c503u, x, NULL, &o); CHECK(o.ld_len == 1 && o.ld_addr == x[11] + 3, "lbu load addr");
    }
    printf(fails ? "%d FAILURES\n" : "all decode tests passed\n", fails);
    return fails != 0;
}
