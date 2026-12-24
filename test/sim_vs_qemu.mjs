#!/usr/bin/env node
// Compares the simulator in the web app (RVSIM) with QEMU, instruction by instruction.
//
//   apt install binutils-riscv64-linux-gnu qemu-user-static
//   node test/sim_vs_qemu.mjs [seed]
//
// Every instruction that gives a result runs with 48 pairs of operands (the extreme ones, and random
// ones), in random registers. Both write down every result, and the two lists have to be the same.
import { execFileSync } from 'node:child_process';
import { mkdtempSync, readFileSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';

globalThis.crypto ??= (await import('node:crypto')).webcrypto;
const here = dirname(fileURLToPath(import.meta.url));
const html = readFileSync(join(here, '..', 'web', 'index.html'), 'utf8');
const part = (name, end) => new Function(html.slice(html.indexOf(`const ${name}`), html.indexOf(end)) + `\nreturn ${name};`)();
const RVASM = part('RVASM', '/*ASM-END*/'), RVSIM = part('RVSIM', '/*SIM-END*/');
const PREFIX = process.env.RISCV_PREFIX || 'riscv64-linux-gnu-', QEMU = process.env.QEMU || 'qemu-riscv32-static';
const TEXT = 0x20010000, DATA = TEXT + 0x4000, PAIRS = 48;
const dir = mkdtempSync(join(tmpdir(), 'sim-'));

let seed = Number(process.argv[2] || 1) >>> 0 || 1;
const rnd = (n) => { seed ^= seed << 13; seed >>>= 0; seed ^= seed >>> 17; seed ^= seed << 5; seed >>>= 0; return seed % n; };
const pick = (a) => a[rnd(a.length)];
const word = () => pick([0, 1, 2, 31, 32, 0x7f, 0x80, 0xff, 0x7fff, 0x8000, 0xffff, 0x7fffffff, 0x80000000, 0x80000001, 0xffffffff, 0xfffffffe,
  rnd(0x100), rnd(0x10000), ...Array(12).fill(0).map(() => (rnd(0x10000) * 0x10000 + rnd(0x10000)) >>> 0)]);
const imm = () => pick([0, 1, -1, 2047, -2048, rnd(4096) - 2048, rnd(4096) - 2048]);

/* s2, s3: the operands. s4: where the next result goes. s5: 8 bytes to load from and store to. The rest is free. */
const FREE = ['ra', 'gp', 'tp', 't0', 't1', 't2', 's0', 'a0', 'a1', 'a2', 'a3', 'a4', 'a5', 'a6', 'a7', 's8', 's9', 's10', 's11', 't3', 't4', 't5', 't6'];
let results = [], labels = 0;
const body = [];
function test(name, make) {
  const a = pick(FREE), b = pick(FREE.filter((r) => r !== a)), d = pick([a, b, pick(FREE)]);
  const lines = make(d, a, b);
  body.push(`mv ${a}, s2`, `mv ${b}, s3`, ...lines, `sw ${d}, 0(s4)`, 'addi s4, s4, 4');
  results.push(lines.join('; '));
}
const memory = (d, lines) => ['sw s2, 0(s5)', 'sw s3, 4(s5)', ...lines];
for (const { name: n, fmt } of Object.values(RVASM.INSTR)) {
  const L = `L${labels++}`;
  if (fmt === 'R') test(n, (d, a, b) => [`${n} ${d}, ${a}, ${b}`]);
  else if (fmt === 'I') test(n, (d, a) => [`${n} ${d}, ${a}, ${imm()}`]);
  else if (fmt === 'SH') for (const s of [0, 31, rnd(32)]) test(n, (d, a) => [`${n} ${d}, ${a}, ${s}`]);
  else if (fmt === 'U1') test(n, (d, a) => [`${n} ${d}, ${a}`]);
  else if (fmt === 'U') test(n, (d) => [`${n} ${d}, ${rnd(0x100000)}`]);
  else if (fmt === 'B') test(n, (d, a, b) => ['li s6, 1', `${n} ${a}, ${b}, ${L}`, 'li s6, 0', `${L}: mv ${d}, s6`]);
  else if (fmt === 'J') test(n, (d) => [`jal ${d}, ${L}`, 'ebreak', `${L}:`]);
  else if (fmt === 'JALR') test(n, (d) => [`la s6, ${L}`, `jalr ${d}, ${rnd(2)}(s6)`, 'ebreak', `${L}:`]);
  else if (fmt === 'L') { const size = { w: 4, h: 2, b: 1 }[n[1]]; for (let k = 0; k < 8; k += size) test(n, (d) => memory(d, [`${n} ${d}, ${k}(s5)`])); }
  else if (fmt === 'S') { const size = { w: 4, h: 2, b: 1 }[n[1]]; for (let k = 0; k < 4; k += size) test(n, (d) => memory(d, [`${n} s3, ${k}(s5)`, `lw ${d}, 0(s5)`])); }
  else if (fmt === 'AMO') {
    test(n, (d) => memory(d, [`${n} ${d}, s3, (s5)`]));                          // what it returns
    test(n, (d) => memory(d, [`${n} s6, s3, (s5)`, `lw ${d}, 0(s5)`]));          // what it leaves
  } else if (fmt === 'LR') test(n, (d) => memory(d, [`lr.w ${d}, (s5)`]));
  else if (fmt === 'SC') {
    test(n, (d) => memory(d, ['lr.w s6, (s5)', `sc.w ${d}, s3, (s5)`]));
    test(n, (d) => memory(d, ['lr.w s6, (s5)', 'sc.w s6, s3, (s5)', `lw ${d}, 0(s5)`]));
    test(n, (d) => memory(d, ['lr.w s6, (s5)', 'sc.w s6, s3, (s5)', `sc.w ${d}, s2, (s5)`]));   // the second one fails
  } else if (!['SYS', 'FENCE', 'CSR', 'CSRI'].includes(fmt)) throw new Error(`no test for ${n} (${fmt})`);
}
test('x0', (d) => ['add zero, s2, s3', 'lui zero, 5', `mv ${d}, zero`]);

const operands = Array.from({ length: 2 * PAIRS }, word);
const source = (end) => `.data
in: .word ${operands.join(', ')}
scratch: .word 0, 0
out: .space ${4 * results.length * PAIRS}
.text
 la s4, out
 la s5, scratch
 la s7, in
again:
 lw s2, 0(s7)
 lw s3, 4(s7)
 ${body.join('\n ')}
 addi s7, s7, 8
 la s6, scratch
 beq s7, s6, finished
 j again
finished:
${end}`;

function qemu() {
  const f = (n) => join(dir, n);
  writeFileSync(f('a.s'), '.option norvc\n.option norelax\n' + source(` li a7, 64\n li a0, 1\n la a1, out\n li a2, ${4 * results.length * PAIRS}\n ecall\n li a7, 93\n li a0, 0\n ecall\n`));
  execFileSync(PREFIX + 'as', ['-march=rv32ima_zicsr_zifencei_zba_zbb_zbs_zbkb', '-mabi=ilp32', '-o', f('a.o'), f('a.s')]);
  execFileSync(PREFIX + 'ld', ['-m', 'elf32lriscv', '--no-relax', '-e', `0x${TEXT.toString(16)}`, `-Ttext=0x${TEXT.toString(16)}`, `-Tdata=0x${DATA.toString(16)}`, '-o', f('a.elf'), f('a.o')], { stdio: 'pipe' });
  return execFileSync(QEMU, ['-cpu', 'rv32,zba=true,zbb=true,zbs=true,zbkb=true', f('a.elf')], { maxBuffer: 1 << 20 });
}

async function ours() {
  const res = RVASM.assemble(source(' li a0, 10\n ecall\n'), { textBase: TEXT, dataBase: DATA });
  if (!res.ok) throw new Error(`line ${res.errors[0].line}: ${res.errors[0].msg}`);
  let state = null, memory = null, said = '', wake = () => {};
  const sim = RVSIM.create({ text(t) { const m = JSON.parse(t); if (m.t === 'msg' || m.t === 'err') said += m.text + '\n'; },
    binary(b) { if (b[0] === 0x82) state = b; if (b[0] === 0x84) memory = b; wake(); } });
  const send = (op, words, bytes = []) => sim.handle(new Uint8Array([op, 0, 0, 0, ...new Uint8Array(new Uint32Array(words).buffer), ...bytes]));
  send(0x02, [1, 0, res.text.length, res.data.length], [...res.text, ...res.data]);
  sim.handle(new Uint8Array([0x03]));
  while (state[1] === 1 || state[1] === 2) await new Promise((ok) => { wake = ok; });
  if (state[1] !== 4) throw new Error(`it stopped with status ${state[1]}: ${said}`);
  const at = DATA + 4 * (operands.length + 2), n = 4 * results.length * PAIRS, all = [];
  for (let o = 0; o < n; o += 4096) { send(0x07, [at + o, Math.min(4096, n - o), 1]); all.push(Buffer.from(memory.slice(16))); }
  return Buffer.concat(all);
}

const a = await ours(), b = qemu();
if (a.length !== b.length || a.length !== 4 * results.length * PAIRS) throw new Error(`${a.length} bytes of results, QEMU has ${b.length}`);
let wrong = 0;
for (let i = 0; i < a.length / 4; i++) {
  const x = a.readUInt32LE(4 * i), y = b.readUInt32LE(4 * i);
  if (x === y) continue;
  const p = Math.floor(i / results.length), h = (v) => '0x' + v.toString(16).padStart(8, '0');
  if (++wrong <= 25) console.log(`FAIL ${results[i % results.length]}   with ${h(operands[2 * p])}, ${h(operands[2 * p + 1])}: ${h(x)}, QEMU ${h(y)}`);
}
if (wrong) { console.log(`${wrong} of ${a.length / 4} results are wrong`); process.exit(1); }
console.log(`All ${a.length / 4} results are the same as QEMU's (${results.length} tests, ${PAIRS} pairs of operands)`);
