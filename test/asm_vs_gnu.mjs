#!/usr/bin/env node
// Compares the web app's assembler with the GNU assembler, instruction by instruction.
//
//   apt install binutils-riscv64-linux-gnu      (or any riscv64 / riscv32 binutils: set RISCV_PREFIX)
//   node test/asm_vs_gnu.mjs [seed]
//
// Every instruction and pseudo-instruction the app knows, with random registers and values (and the
// extreme ones), labels before and after, data, and expressions, goes through both. The machine code
// has to be the same, bit for bit.
import { execFileSync } from 'node:child_process';
import { mkdtempSync, readFileSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
const html = readFileSync(join(here, '..', 'web', 'index.html'), 'utf8');
const src = html.slice(html.indexOf('const RVASM'), html.indexOf('/*ASM-END*/'));
const RVASM = new Function(src + '\nreturn RVASM;')();
const PREFIX = process.env.RISCV_PREFIX || 'riscv64-linux-gnu-';
const TEXT = 0x20010000, DATA = TEXT + 0x4000;
const dir = mkdtempSync(join(tmpdir(), 'asm-'));

let seed = Number(process.argv[2] || 1) >>> 0 || 1;
const rnd = (n) => { seed ^= seed << 13; seed >>>= 0; seed ^= seed >>> 17; seed ^= seed << 5; seed >>>= 0; return seed % n; };
const pick = (a) => a[rnd(a.length)];
const REGS = 'zero ra sp gp tp t0 t1 t2 s0 fp s1 a0 a1 a2 a3 a4 a5 a6 a7 s2 s3 s4 s5 s6 s7 s8 s9 s10 s11 t3 t4 t5 t6'.split(' ');
const r = () => (rnd(4) ? pick(REGS) : 'x' + rnd(32));
const nz = () => pick(['t0', 't1', 't2', 's1', 'a0', 'a5', 't6', 's11', 'ra']);
const i12 = () => pick([0, 1, -1, 2047, -2048, rnd(4096) - 2048, rnd(4096) - 2048, '0x' + rnd(2048).toString(16), "'A'", "'\\n'"]);
const u5 = () => pick([0, 1, 31, rnd(32)]);
const big = () => pick([0, 1, -1, 2047, 2048, -2048, -2049, 4096, 0x7ffff000, 0x7fffffff, -0x80000000, '0x80000000', '0xffffffff', '0xfffff800', '0x7ffff800',
  '0xdeadbeef', '0x' + (rnd(0x10000) * 0x10000 + rnd(0x10000)).toString(16), rnd(0x7fffffff) - 0x3fffffff, '0b1011', "'z'"]);
const label = () => 'L' + rnd(LABELS);
const LABELS = 40;
const csr = () => pick(['cycle', 'instret', 'cycleh', 'time', 'mstatus', 'mepc', '0xc00', '0x7c0']);

const BY_FORMAT = {
  R: (n) => `${n} ${r()}, ${r()}, ${r()}`, I: (n) => `${n} ${r()}, ${r()}, ${i12()}`, SH: (n) => `${n} ${r()}, ${r()}, ${u5()}`,
  U1: (n) => `${n} ${r()}, ${r()}`, L: (n) => (rnd(4) ? `${n} ${r()}, ${i12()}(${r()})` : `${n} ${nz()}, ${label()}`),
  S: (n) => (rnd(4) ? `${n} ${r()}, ${i12()}(${r()})` : `${n} ${r()}, ${label()}, ${nz()}`),
  B: (n) => `${n} ${r()}, ${r()}, ${label()}`, J: () => (rnd(2) ? `jal ${r()}, ${label()}` : `jal ${label()}`),
  JALR: () => pick([() => `jalr ${r()}, ${i12()}(${r()})`, () => `jalr ${r()}, ${r()}, ${i12()}`, () => `jalr ${r()}`])(),
  U: (n) => `${n} ${r()}, ${pick([0, 1, '0xfffff', rnd(0x100000), '0x' + rnd(0x100000).toString(16)])}`, SYS: (n) => n,
  FENCE: () => pick(['fence', 'fence rw, rw', 'fence r, w', 'fence iorw, ow', 'fence i, o']),
  CSR: (n) => `${n} ${r()}, ${csr()}, ${r()}`, CSRI: (n) => `${n} ${r()}, ${csr()}, ${u5()}`,
  LR: (n) => `${n}${pick(['', '.aq', '.rl', '.aqrl'])} ${r()}, (${r()})`,
  SC: (n) => `${n}${pick(['', '.aq', '.rl', '.aqrl'])} ${r()}, ${r()}, (${r()})`,
};
BY_FORMAT.AMO = BY_FORMAT.SC;
const PSEUDO = {
  nop: () => 'nop', ret: () => 'ret', li: () => `li ${nz()}, ${big()}`   /* not x0: GNU as adds a useless nop there */, la: () => `la ${nz()}, ${label()}`, lla: () => `lla ${nz()}, ${label()}`,
  j: () => `j ${label()}`, jr: () => `jr ${r()}`, call: () => `call ${label()}`, tail: () => `tail ${label()}`,
  csrr: () => `csrr ${r()}, ${csr()}`, csrw: () => `csrw ${csr()}, ${r()}`, csrs: () => `csrs ${csr()}, ${r()}`, csrc: () => `csrc ${csr()}, ${r()}`,
  csrwi: () => `csrwi ${csr()}, ${u5()}`, csrsi: () => `csrsi ${csr()}, ${u5()}`, csrci: () => `csrci ${csr()}, ${u5()}`,
};
for (const n of ['mv', 'not', 'neg', 'seqz', 'snez', 'sltz', 'sgtz', 'zext.b']) PSEUDO[n] = () => `${n} ${r()}, ${r()}`;
for (const n of ['beqz', 'bnez', 'blez', 'bgez', 'bltz', 'bgtz']) PSEUDO[n] = () => `${n} ${r()}, ${label()}`;
for (const n of ['bgt', 'ble', 'bgtu', 'bleu']) PSEUDO[n] = () => `${n} ${r()}, ${r()}, ${label()}`;
for (const n of ['rdcycle', 'rdcycleh', 'rdinstret', 'rdinstreth', 'rdtime', 'rdtimeh']) PSEUDO[n] = () => `${n} ${r()}`;

function gnu(text) {
  const f = (n) => join(dir, n);
  writeFileSync(f('a.s'), '.option norvc\n.option norelax\n' + text);
  execFileSync(PREFIX + 'as', ['-march=rv32ima_zicsr_zifencei_zba_zbb_zbs_zbkb', '-mabi=ilp32', '-o', f('a.o'), f('a.s')], { stdio: 'pipe' });
  execFileSync(PREFIX + 'ld', ['-m', 'elf32lriscv', '--no-relax', '-e', '0', `-Ttext=0x${TEXT.toString(16)}`, `-Tdata=0x${DATA.toString(16)}`, '-o', f('a.elf'), f('a.o')], { stdio: 'pipe' });
  const section = (name) => {
    writeFileSync(f('s.bin'), '');
    execFileSync(PREFIX + 'objcopy', ['-O', 'binary', '-j', name, f('a.elf'), f('s.bin')], { stdio: 'pipe' });
    return readFileSync(f('s.bin'));
  };
  return { text: section('.text'), data: section('.data') };
}

let wrong = 0, compared = 0;
function compare(name, text) {
  const ours = RVASM.assemble(text, { textBase: TEXT });
  if (!ours.ok) {
    console.log(`FAIL ${name}: the app says line ${ours.errors[0].line} (${text.split('\n')[ours.errors[0].line - 1].trim()}): ${ours.errors[0].msg}`);
    wrong++;
    return;
  }
  const theirs = gnu(text);
  for (const s of ['text', 'data']) {
    const a = Buffer.from(ours[s]), b = theirs[s];
    compared += a.length / 4;
    if (a.equals(b)) continue;
    let i = 0;
    while (i < a.length && i < b.length && a[i] === b[i]) i++;
    const at = i & ~3, word = (x) => (at + 4 <= x.length ? '0x' + x.readUInt32LE(at).toString(16).padStart(8, '0') : 'nothing');
    const row = ours.listing.filter((l) => l.addr === TEXT + at)[0];
    console.log(`FAIL ${name}: .${s}+0x${at.toString(16)}: app ${word(a)}, GNU ${word(b)}${s === 'text' && row ? `   ${row.src || row.basic}` : ''}`);
    if (++wrong > 25) process.exit(1);
  }
}

// Every instruction and pseudo-instruction, 60 random versions of each (branches stay within reach)
const kinds = [...Object.values(RVASM.INSTR).map((t) => [t.name, () => BY_FORMAT[t.fmt](t.name)]), ...Object.entries(PSEUDO)];
for (const n of RVASM.PSEUDOS) if (!PSEUDO[n]) throw new Error(`no test for ${n}`);
for (let round = 0; round < 60; round++) {
  const lines = ['.text'];
  const order = kinds.map((k) => k[1]()).map((v) => [rnd(1e6), v]).sort((a, b) => a[0] - b[0]).map((v) => v[1]);
  for (let l = 0; l < LABELS; l++) order.splice(rnd(order.length), 0, `L${l}:`);
  compare(`random program ${round + 1}`, lines.concat(order).join('\n') + '\n');
}

// Far jumps, data, expressions, sections, numeric labels
compare('far jumps', `.text\nstart: j far\n call far\n beqz a0, near\n .space 4080\nnear: j start\n .space 12000\nfar: jal start\n la a0, start\n`);
compare('data', `.data
a: .word 1, -1, 0xdeadbeef, b, b+4, a-4
b: .half 1, -2, 0xffff
 .byte 1, 2, 'A', '\\n', -128, 255
 .align 2
c: .asciz "tab\\t quote\\" back\\\\ nl\\n"
 .string "x", "yz"
 .ascii "no end"
 .balign 8
d: .dword 1, -1, 0x123456789abcdef0
 .space 5
 .zero 3
e: .word e, c - b, (d - a) * 2, 1 << 4 | 3
.text
 la t0, c
 lw t1, b
 lw t1, %lo(a)(t0)
 lui t2, %hi(d)
 addi t2, t2, %lo(d)
`);
compare('constants', `.equ SIZE, 24
.set MASK, SIZE - 1
.text
 addi sp, sp, -SIZE
 sw ra, SIZE-4(sp)
 andi a0, a0, MASK
 li a1, SIZE * 1000 + 7
 li a2, -(SIZE)
 li a3, ~0
 slli a4, a4, SIZE / 8
`);
compare('the current address', `.data
a: .word 1, .
 .half 2, 3
b: .word . - a, . + 4
.equ LEN, . - a
 .balign 8
 .dword ., .
.text
 nop
 j .
 beqz a0, . + 8
 bnez a1, . - 4
 la a0, .
 lw a1, . + 4
 li a2, LEN
 call . + 16
`);
compare('a name with a new value', `.set N, 1
.text
 li a0, N
 .set N, 0x12345
 li a1, N
 addi a2, a2, N - 0x12340
 .set N, N + 1
 li a3, N
`);
compare('numeric labels', `.text
1: addi a0, a0, -1
 bnez a0, 1b
 beqz a1, 1f
2: j 2b
1: j 1b
 bne a0, a1, 2f
 nop
2: ret
`);
compare('pcrel', `.data
v: .word 5
.text
p1: auipc a0, %pcrel_hi(v)
 lw a1, %pcrel_lo(p1)(a0)
 addi a0, a0, %pcrel_lo(p1)
`);
if (wrong) { console.log(`${wrong} differences`); process.exit(1); }
console.log(`The same machine code as GNU as: ${compared} words, ${kinds.length} instructions and pseudo-instructions`);
