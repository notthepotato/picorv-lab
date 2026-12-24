#!/usr/bin/env node
/*
 * mock_pico.mjs - a stand-in for the Pico, for working on the web page
 * without flashing anything. Serves web/index.html and speaks the same
 * WebSocket protocol, but runs your program in a JavaScript RV32 emulator.
 *
 *   node tools/mock_pico.mjs [port]      then open http://localhost:8080
 *
 * Needs only Node.js 18+ (no npm packages). Cycle counts are made up.
 */
import http from 'node:http';
import crypto from 'node:crypto';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const HERE = path.dirname(fileURLToPath(import.meta.url));
const INDEX = path.join(HERE, '..', 'web', 'index.html');
const PORT = Number(process.argv[2] || 8080);

/* ---- sandbox layout, same as the firmware ------------------------------ */
const B = 0x20010000, TEXT = B, TEXT_SIZE = 0x4000, RW = B + 0x4000, END = B + 0x10000;
const SP0 = END - 16, HEAP_LIMIT = END - 0x2000, GPIO_MASK = 0x1C7FFFFF;
const ST = { NOPROG: 0, READY: 1, RUNNING: 2, PAUSED: 3, EXITED: 4, FAULT: 5, DOWN: 6 };
const RS = { NONE: 0, LOADED: 1, STEP: 2, BREAKPOINT: 3, EBREAK: 4, STOPPED: 5, TIMELIMIT: 6, EXIT: 7, FAULT: 8, RANOFF: 9, CORE1_RESET: 10, EDITED: 11 };

const mem = new Uint8Array(0x10000);
const x = new Uint32Array(32);
const st = {
  status: ST.NOPROG, reason: 0, seq: 1, pc: TEXT, exit: 0, cause: 0, fault: 0, brk: RW, ecalls: 0,
  instret: 0, runIns0: 0, runCyc: 0, runIns: 0, wall: 0, runWall: 0, prog: 0, stepSeq: 0, stAddr: 0, stLen: 0, stOld: new Uint8Array(0),
  sleeping: false, textLen: 0, heapBase: RW, limitMs: 10000, bps: new Set(), runStart: 0, stopReq: 0, loadTime: Date.now(),
};
let console_ = [];
let messages = [];
const msg = (lvl, text) => { messages.push({ lvl, text }); };

/* ---- memory access ------------------------------------------------------ */
class Trap { constructor(cause, addr) { this.cause = cause; this.addr = addr; } }
const inText = (a, n) => a >= TEXT && a + n <= TEXT + TEXT_SIZE;
const inRW = (a, n) => a >= RW && a + n <= END;
function load(a, n, signed) {
  a >>>= 0;
  if (a % n) throw new Trap(4, a);
  if (!inText(a, n) && !inRW(a, n)) throw new Trap(5, a);
  const o = a - B;
  let v = mem[o] | (n > 1 ? mem[o + 1] << 8 : 0) | (n > 2 ? (mem[o + 2] << 16) | (mem[o + 3] << 24) : 0);
  if (signed && n === 1) v = (v << 24) >> 24;
  if (signed && n === 2) v = (v << 16) >> 16;
  return v >>> 0;
}
function store(a, n, v) {
  a >>>= 0;
  if (a % n) throw new Trap(6, a);
  if (!inRW(a, n)) throw new Trap(7, a);
  const o = a - B;
  for (let i = 0; i < n; i++) mem[o + i] = (v >>> (8 * i)) & 255;
}

/* ---- one instruction ---------------------------------------------------- */
const sx = (v, b) => (v << (32 - b)) >> (32 - b);
let reservation = -1;
function step1() {
  const pc = st.pc;
  if (pc & 3) throw new Trap(0, pc);
  if (!inText(pc, 4)) throw new Trap(1, pc);
  const o = pc - B;
  const i = (mem[o] | (mem[o + 1] << 8) | (mem[o + 2] << 16) | (mem[o + 3] << 24)) >>> 0;
  const op = i & 0x7f, rd = (i >> 7) & 31, f3 = (i >> 12) & 7, r1 = (i >> 15) & 31, r2 = (i >> 20) & 31, f7 = i >>> 25;
  const a = x[r1] | 0, b = x[r2] | 0, ua = x[r1], ub = x[r2];
  const immI = i >> 20, immS = ((i >> 25) << 5) | ((i >> 7) & 31);
  const immB = sx((((i >>> 31) & 1) << 12) | (((i >> 7) & 1) << 11) | (((i >> 25) & 63) << 5) | (((i >> 8) & 15) << 1), 13);
  const immJ = sx((((i >>> 31) & 1) << 20) | (((i >> 12) & 255) << 12) | (((i >> 20) & 1) << 11) | (((i >> 21) & 1023) << 1), 21);
  let next = (pc + 4) >>> 0, v = null;
  const ill = () => { throw new Trap(2, i); };
  const clz = (z) => Math.clz32(z), ctz = (z) => (z === 0 ? 32 : 31 - Math.clz32(z & -z));
  const cpop = (z) => { let c = 0; while (z) { z &= z - 1; c++; } return c; };
  const rot = (z, s, left) => { s &= 31; return left ? ((z << s) | (z >>> ((32 - s) & 31))) >>> 0 : ((z >>> s) | (z << ((32 - s) & 31))) >>> 0; };
  switch (op) {
    case 0x37: v = i & 0xfffff000; break;
    case 0x17: v = (pc + (i & 0xfffff000)) >>> 0; break;
    case 0x6f: v = pc + 4; next = (pc + immJ) >>> 0; break;
    case 0x67: if (f3) ill(); v = pc + 4; next = ((a + immI) & ~1) >>> 0; break;
    case 0x63: {
      const t = [a === b, a !== b, null, null, a < b, a >= b, ua < ub, ua >= ub][f3];
      if (t === null) ill();
      if (t) next = (pc + immB) >>> 0;
      break;
    }
    case 0x03: {
      const ad = (a + immI) >>> 0;
      if (f3 === 0) v = load(ad, 1, true); else if (f3 === 1) v = load(ad, 2, true); else if (f3 === 2) v = load(ad, 4);
      else if (f3 === 4) v = load(ad, 1); else if (f3 === 5) v = load(ad, 2); else ill();
      break;
    }
    case 0x23: { const ad = (a + immS) >>> 0; if (f3 > 2) ill(); store(ad, 1 << f3, ub); break; }
    case 0x13: {
      const sh = r2;
      switch (f3) {
        case 0: v = a + immI; break;
        case 2: v = a < immI ? 1 : 0; break;
        case 3: v = ua < (immI >>> 0) ? 1 : 0; break;
        case 4: v = a ^ immI; break;
        case 6: v = a | immI; break;
        case 7: v = a & immI; break;
        case 1:
          if (f7 === 0) v = ua << sh;
          else if (f7 === 0x14) v = ua | (1 << sh);
          else if (f7 === 0x24) v = ua & ~(1 << sh);
          else if (f7 === 0x34) v = ua ^ (1 << sh);
          else if (f7 === 0x30 && r2 === 0) v = clz(ua);
          else if (f7 === 0x30 && r2 === 1) v = ctz(ua);
          else if (f7 === 0x30 && r2 === 2) v = cpop(ua);
          else if (f7 === 0x30 && r2 === 4) v = sx(ua & 255, 8);
          else if (f7 === 0x30 && r2 === 5) v = sx(ua & 0xffff, 16);
          else if (f7 === 0x04 && r2 === 0xf) { let r = 0; for (let k = 0; k < 16; k++) r |= (((ua >>> k) & 1) << (2 * k)) | (((ua >>> (k + 16)) & 1) << (2 * k + 1)); v = r; }
          else ill();
          break;
        case 5:
          if (f7 === 0) v = ua >>> sh;
          else if (f7 === 0x20) v = a >> sh;
          else if (f7 === 0x30) v = rot(ua, sh, false);
          else if (f7 === 0x24) v = (ua >>> sh) & 1;
          else if (f7 === 0x14 && r2 === 7) { let r = 0; for (let k = 0; k < 4; k++) if ((ua >>> (8 * k)) & 255) r |= 255 << (8 * k); v = r; }
          else if (f7 === 0x34 && r2 === 0x18) v = ((ua & 255) << 24) | (((ua >>> 8) & 255) << 16) | (((ua >>> 16) & 255) << 8) | (ua >>> 24);
          else if (f7 === 0x34 && r2 === 7) { let r = 0; for (let k = 0; k < 32; k++) if ((ua >>> k) & 1) r |= 1 << ((k & ~7) | (7 - (k & 7))); v = r; }
          else if (f7 === 0x04 && r2 === 0xf) { let r = 0; for (let k = 0; k < 16; k++) r |= (((ua >>> (2 * k)) & 1) << k) | (((ua >>> (2 * k + 1)) & 1) << (k + 16)); v = r; }
          else ill();
          break;
      }
      break;
    }
    case 0x33: {
      const s5 = ub & 31;
      const key = (f7 << 3) | f3;
      const T = {
        0: a + b, [0x20 << 3]: a - b, 1: ua << s5, 2: a < b ? 1 : 0, 3: ua < ub ? 1 : 0, 4: a ^ b, 5: ua >>> s5, [(0x20 << 3) | 5]: a >> s5, 6: a | b, 7: a & b,
        [(1 << 3) | 0]: Math.imul(a, b),
        [(1 << 3) | 1]: Number((BigInt(a) * BigInt(b)) >> 32n) | 0,
        [(1 << 3) | 2]: Number((BigInt(a) * BigInt(ub)) >> 32n) | 0,
        [(1 << 3) | 3]: Number((BigInt(ua) * BigInt(ub)) >> 32n) | 0,
        [(1 << 3) | 4]: b === 0 ? -1 : (a === -0x80000000 && b === -1) ? a : (a / b) | 0,
        [(1 << 3) | 5]: ub === 0 ? 0xffffffff : Math.floor(ua / ub),
        [(1 << 3) | 6]: b === 0 ? a : (a === -0x80000000 && b === -1) ? 0 : a % b,
        [(1 << 3) | 7]: ub === 0 ? ua : ua % ub,
        [(0x10 << 3) | 2]: (ua << 1) + ub, [(0x10 << 3) | 4]: (ua << 2) + ub, [(0x10 << 3) | 6]: (ua << 3) + ub,
        [(0x20 << 3) | 7]: a & ~b, [(0x20 << 3) | 6]: a | ~b, [(0x20 << 3) | 4]: ~(a ^ b),
        [(0x05 << 3) | 6]: Math.max(a, b), [(0x05 << 3) | 7]: Math.max(ua, ub), [(0x05 << 3) | 4]: Math.min(a, b), [(0x05 << 3) | 5]: Math.min(ua, ub),
        [(0x30 << 3) | 1]: rot(ua, s5, true), [(0x30 << 3) | 5]: rot(ua, s5, false),
        [(0x24 << 3) | 1]: ua & ~(1 << s5), [(0x24 << 3) | 5]: (ua >>> s5) & 1, [(0x34 << 3) | 1]: ua ^ (1 << s5), [(0x14 << 3) | 1]: ua | (1 << s5),
        [(0x04 << 3) | 4]: ((ub & 0xffff) << 16) | (ua & 0xffff), [(0x04 << 3) | 7]: ((ub & 255) << 8) | (ua & 255),
      };
      if (!(key in T)) ill();
      v = T[key];
      break;
    }
    case 0x2f: {
      if (f3 !== 2) ill();
      const f5 = f7 >>> 2, ad = ua;
      if (f5 === 2) { v = load(ad, 4); reservation = ad; break; }
      if (f5 === 3) { if (reservation === ad) { store(ad, 4, ub); v = 0; } else v = 1; reservation = -1; break; }
      const old = load(ad, 4) | 0;
      const ops = { 1: b, 0: old + b, 4: old ^ b, 0xc: old & b, 8: old | b, 0x10: Math.min(old, b), 0x14: Math.max(old, b),
                    0x18: Math.min(old >>> 0, ub), 0x1c: Math.max(old >>> 0, ub) };
      if (!(f5 in ops)) ill();
      store(ad, 4, ops[f5] >>> 0);
      v = old;
      break;
    }
    case 0x0f: break;   // fence / fence.i
    case 0x73: {
      if (i === 0x00000073) throw new Trap(8, pc);
      if (i === 0x00100073) throw new Trap(3, pc);
      if (f3 === 0) ill();
      const csr = i >>> 20;
      const cnt = { 0xc00: st.instret, 0xc80: 0, 0xc02: st.instret, 0xc82: 0 };
      if (!(csr in cnt)) ill();
      const writes = (f3 === 1 || f3 === 5) || r1 !== 0;
      if (writes) ill();
      v = Math.round(cnt[csr] * 1.15) >>> 0;
      if (csr === 0xc02) v = cnt[csr] >>> 0;
      break;
    }
    default: ill();
  }
  if (v !== null && rd) x[rd] = v >>> 0;
  st.pc = next;
  st.instret++;
}

/* ---- program control ---------------------------------------------------- */
let runTimer = null, sleepTimer = null;
const publish = () => { st.seq++; };
function finish(status, reason) {
  if (runTimer) { clearImmediate(runTimer); runTimer = null; }
  if (sleepTimer) { clearTimeout(sleepTimer); sleepTimer = null; }
  st.sleeping = false;
  if (st.runStart) { st.runIns = st.instret - st.runIns0; st.runWall = Math.round((performance.now() - st.runStart) * 1000); st.wall += st.runWall; st.runStart = 0; }
  st.status = status; st.reason = reason;
  publish();
}
function faultMsg(t) {
  const n = { 0: 'Instruction address misaligned', 1: 'Instruction access fault', 2: 'Illegal instruction', 4: 'Misaligned load',
              5: 'Load access fault', 6: 'Misaligned store', 7: 'Store access fault' }[t.cause] || 'Trap';
  return `${n}: 0x${(t.addr >>> 0).toString(16).padStart(8, '0')} at pc 0x${st.pc.toString(16)}`;
}
function handleTrap(t, stepping) {
  if (t.cause === 8) return doEcall(stepping);
  if (t.cause === 3) { st.pc += 4; if (stepping) st.stepSeq++; finish(ST.PAUSED, RS.EBREAK); return 'stop'; }
  if (t.cause === 2 && st.pc === TEXT + st.textLen) {
    st.exit = 0; if (stepping) st.stepSeq++;
    msg(0, 'Reached the end of the program (no exit ecall) - exit code 0.');
    finish(ST.EXITED, RS.RANOFF); return 'stop';
  }
  st.cause = t.cause; st.fault = t.addr;
  msg(2, faultMsg(t));
  finish(ST.FAULT, RS.FAULT);
  return 'stop';
}
function con(s) { console_.push(s); }
function doEcall(stepping) {
  const id = x[10], a1 = x[11], a2 = x[12];
  const done = () => { st.pc += 4; st.ecalls++; if (stepping) { st.stepSeq++; st.stLen = 0; finish(ST.PAUSED, RS.STEP); return 'stop'; } return 'go'; };
  switch (id) {
    case 1: con(String(a1 | 0)); return done();
    case 4: {
      if (!inText(a1, 1) && !inRW(a1, 1)) { msg(2, `print_string (ecall 4): address 0x${a1.toString(16)} is outside your program's memory`); st.cause = 8; finish(ST.FAULT, RS.FAULT); return 'stop'; }
      let s = [], p = a1 - B;
      while (p < 0x10000 && mem[p]) s.push(mem[p++]);
      con(Buffer.from(s).toString('utf8'));
      return done();
    }
    case 9: {
      const nb = st.brk + (a1 | 0);
      if (nb < st.heapBase || nb > HEAP_LIMIT) { x[10] = 0xffffffff; msg(1, `sbrk(${a1 | 0}) failed`); }
      else { x[10] = st.brk; st.brk = nb; }
      return done();
    }
    case 10: st.exit = 0; st.ecalls++; if (stepping) st.stepSeq++; finish(ST.EXITED, RS.EXIT); return 'stop';
    case 17: st.exit = a1 | 0; st.ecalls++; if (stepping) st.stepSeq++; finish(ST.EXITED, RS.EXIT); return 'stop';
    case 11: con(String.fromCharCode(a1 & 255)); return done();
    case 34: con('0x' + a1.toString(16).padStart(8, '0')); return done();
    case 35: con(a1.toString(2).padStart(32, '0')); return done();
    case 36: con(String(a1)); return done();
    case 0x100: {
      st.sleeping = true; publish();
      sleepTimer = setTimeout(() => {
        sleepTimer = null; st.sleeping = false; st.pc += 4; st.ecalls++;
        if (stepping) { st.stepSeq++; finish(ST.PAUSED, RS.STEP); } else runLoop();
      }, Math.min(a1, 60000));
      return 'wait';
    }
    case 0x101: { const t = (Date.now() - st.loadTime) * 1000; x[10] = t >>> 0; x[11] = Math.floor(t / 2 ** 32); return done(); }
    case 0x102: x[10] = crypto.randomInt(0, 2 ** 32 - 1) >>> 0; return done();
    case 0x110: msg(0, `[mock] LED ${a1 ? 'on' : 'off'}`); return done();
    case 0x111: case 0x112: case 0x113: case 0x114:
      if (a1 >= 30 || !((GPIO_MASK >>> a1) & 1)) { msg(2, `GP${a1} is not allowed`); st.cause = 8; finish(ST.FAULT, RS.FAULT); return 'stop'; }
      if (id === 0x113) x[10] = 1;
      return done();
    default:
      msg(2, `Unknown ecall: a0 = ${id}`); st.cause = 8; finish(ST.FAULT, RS.FAULT); return 'stop';
  }
}
function runLoop() {
  runTimer = null;
  const t0 = performance.now();
  try {
    for (let k = 0; k < 200000; k++) {
      if (st.stopReq) { const r = st.stopReq; st.stopReq = 0; finish(ST.PAUSED, r); return; }
      if (!st.skipBp && st.bps.has(st.pc)) { finish(ST.PAUSED, RS.BREAKPOINT); return; }
      st.skipBp = false;
      try { step1(); } catch (e) {
        if (!(e instanceof Trap)) throw e;
        const r = handleTrap(e, false);
        if (r !== 'go') return;
      }
      if (performance.now() - t0 > 20) break;
    }
  } catch (e) { msg(2, 'mock emulator bug: ' + e.message); finish(ST.FAULT, RS.FAULT); return; }
  if (st.limitMs && performance.now() - st.runStartMs > st.limitMs) { finish(ST.PAUSED, RS.TIMELIMIT); return; }
  runTimer = setImmediate(runLoop);
}
function storeInfo(i) {
  const op = i & 0x7f, f3 = (i >> 12) & 7, r1 = (i >> 15) & 31;
  if (op === 0x23 && f3 <= 2) return { addr: (x[r1] + ((((i >> 25) << 5) | ((i >> 7) & 31)))) >>> 0, len: 1 << f3 };
  if (op === 0x2f && ((i >>> 27) !== 2)) return { addr: x[r1], len: 4 };
  return null;
}

/* ---- protocol ----------------------------------------------------------- */
function infoJson() {
  return JSON.stringify({ t: 'info', fw: '1.0.0-mock', proto: 1, sandbox: B, text: TEXT, textSize: TEXT_SIZE, rw: RW, rwSize: 0xC000, end: END,
    sp: SP0, heapLimit: HEAP_LIMIT, maxText: TEXT_SIZE - 4, maxData: 0x8000, gpioMask: GPIO_MASK, clk: 150000000, mtimeHz: 1000000,
    cal: [0, 0], core1: { ok: true, archsel: 2, launches: 1, err: '' }, prog: st.prog, limitMs: st.limitMs, maxBp: 64,
    net: { mode: 'wifi', ip: '127.0.0.1', ssid: 'mock', host: 'picorv' } });
}
function stateBuf() {
  const b = Buffer.alloc(216 + st.stLen);
  b[0] = 0x82; b[1] = st.status; b[2] = st.reason; b[3] = (st.stLen ? 1 : 0) | (st.sleeping ? 4 : 0);
  b.writeUInt32LE(st.seq >>> 0, 4); b.writeUInt32LE(st.pc >>> 0, 8);
  for (let r = 0; r < 32; r++) b.writeUInt32LE(r ? x[r] : 0, 12 + 4 * r);
  b.writeInt32LE(st.exit | 0, 140); b.writeUInt32LE(st.cause >>> 0, 144); b.writeUInt32LE(st.fault >>> 0, 148);
  b.writeUInt32LE(st.brk >>> 0, 152); b.writeUInt32LE(st.ecalls, 156);
  b.writeBigUInt64LE(BigInt(Math.round(st.instret * 1.15)), 160); b.writeBigUInt64LE(BigInt(st.instret), 168);
  b.writeBigUInt64LE(BigInt(Math.round(st.runIns * 1.15)), 176); b.writeBigUInt64LE(BigInt(st.runIns), 184);
  b.writeUInt32LE(Math.min(st.wall, 0xffffffff), 192); b.writeUInt32LE(Math.min(st.runWall, 0xffffffff), 196);
  b.writeUInt32LE(st.prog >>> 0, 200); b.writeUInt32LE(st.stepSeq >>> 0, 204); b.writeUInt32LE(st.stAddr >>> 0, 208);
  b[212] = st.stLen;
  Buffer.from(st.stOld).copy(b, 216);
  return b;
}
const canExec = () => st.status === ST.READY || st.status === ST.PAUSED;
function handle(d, client) {
  const op = d[0];
  const err = (text) => client.sendText(JSON.stringify({ t: 'err', lvl: 2, op, text }));
  switch (op) {
    case 0x01: client.sendText(infoJson()); client.lastSeq = -1; break;
    case 0x02: {
      const id = d.readUInt32LE(4), entry = d.readUInt32LE(8), tl = d.readUInt32LE(12), dl = d.readUInt32LE(16);
      if (20 + tl + dl !== d.length) return err('LOAD: bad lengths');
      if (runTimer) clearImmediate(runTimer); if (sleepTimer) clearTimeout(sleepTimer);
      runTimer = sleepTimer = null;
      mem.fill(0); mem.set(d.subarray(20, 20 + tl), 0); mem.set(d.subarray(20 + tl), 0x4000);
      x.fill(0); x[1] = TEXT + tl; x[2] = SP0; x[3] = RW;
      Object.assign(st, { status: ST.READY, reason: RS.LOADED, pc: TEXT + entry, exit: 0, cause: 0, fault: 0, brk: (RW + dl + 7) & ~7,
        heapBase: (RW + dl + 7) & ~7, ecalls: 0, instret: 0, runIns: 0, wall: 0, runWall: 0, prog: id, stLen: 0, textLen: tl,
        sleeping: false, loadTime: Date.now(), runStart: 0, stopReq: 0 });
      publish(); client.sendText(infoJson());
      break;
    }
    case 0x03:
      if (!canExec()) return err('Not runnable right now.');
      st.status = ST.RUNNING; st.reason = 0; st.runIns0 = st.instret; st.runStart = performance.now(); st.runStartMs = performance.now();
      st.skipBp = true;
      publish(); runTimer = setImmediate(runLoop);
      break;
    case 0x04: {
      if (!canExec()) return err('Not runnable right now.');
      st.stLen = 0;
      if (inText(st.pc, 4) && !(st.pc & 3)) {
        const o = st.pc - B, i = (mem[o] | (mem[o + 1] << 8) | (mem[o + 2] << 16) | (mem[o + 3] << 24)) >>> 0;
        const si = storeInfo(i);
        if (si && inRW(si.addr, si.len) && !(si.addr % si.len)) { st.stAddr = si.addr; st.stLen = si.len; st.stOld = mem.slice(si.addr - B, si.addr - B + si.len); }
      }
      try { step1(); st.stepSeq++; finish(ST.PAUSED, RS.STEP); }
      catch (e) {
        if (!(e instanceof Trap)) throw e;
        st.stLen = 0;
        st.status = ST.RUNNING;
        handleTrap(e, true);
      }
      break;
    }
    case 0x05:
      if (st.status !== ST.RUNNING) break;
      if (sleepTimer) { clearTimeout(sleepTimer); sleepTimer = null; st.pc += 4; finish(ST.PAUSED, RS.STOPPED); }
      else st.stopReq = RS.STOPPED;
      break;
    case 0x06: { const n = d.readUInt16LE(2); st.bps = new Set(); for (let k = 0; k < n; k++) st.bps.add(d.readUInt32LE(4 + 4 * k)); break; }
    case 0x07: {
      const addr = d.readUInt32LE(4), len = Math.min(d.readUInt32LE(8), 4096), tag = d.readUInt32LE(12);
      let n = 0;
      if (addr >= B && addr < END) n = Math.min(len, END - addr);
      const out = Buffer.alloc(16 + n);
      out[0] = 0x84; out.writeUInt32LE(tag, 4); out.writeUInt32LE(addr, 8); out.writeUInt32LE(n, 12);
      if (n) Buffer.from(mem.subarray(addr - B, addr - B + n)).copy(out, 16);
      client.sendBin(out);
      break;
    }
    case 0x08: {
      const addr = d.readUInt32LE(4), bytes = d.subarray(8);
      if (st.status === ST.RUNNING) return err('Stop the program first.');
      if (!inRW(addr, bytes.length)) return err('Only the data/heap/stack region can be edited.');
      mem.set(bytes, addr - B);
      break;
    }
    case 0x09: {
      if (st.status === ST.RUNNING || st.status === ST.NOPROG) return err('Stop the program first.');
      for (let r = 1; r < 32; r++) x[r] = d.readUInt32LE(4 + 4 * r);
      st.pc = d.readUInt32LE(132);
      const brk = d.readUInt32LE(136); if (brk >= st.heapBase && brk <= HEAP_LIMIT) st.brk = brk;
      st.stLen = 0; st.exit = 0; st.cause = 0;
      finish(ST.PAUSED, RS.EDITED);
      break;
    }
    case 0x0A: client.lastSeq = -1; break;
    case 0x0B: st.limitMs = d.readUInt32LE(4); break;
    case 0x0C: client.sendText(infoJson()); break;
    case 0x0D: client.sendBin(Buffer.from([0x8d])); break;
    default: err('unknown command');
  }
}

/* ---- tiny WebSocket server ------------------------------------------- */
let active = null;
function wsFrame(op, payload) {
  const n = payload.length;
  const h = n < 126 ? Buffer.from([0x80 | op, n]) : n < 65536 ? Buffer.from([0x80 | op, 126, n >> 8, n & 255]) : null;
  if (!h) { const hb = Buffer.alloc(10); hb[0] = 0x80 | op; hb[1] = 127; hb.writeBigUInt64BE(BigInt(n), 2); return Buffer.concat([hb, payload]); }
  return Buffer.concat([h, payload]);
}
const server = http.createServer((req, res) => {
  if (req.url === '/' || req.url.startsWith('/index.html') || req.url.startsWith('/?')) {
    res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8', 'Cache-Control': 'no-cache' });
    res.end(fs.readFileSync(INDEX));
  } else { res.writeHead(302, { Location: '/' }); res.end(); }
});
server.on('upgrade', (req, sock) => {
  if (!req.url.startsWith('/ws')) { sock.destroy(); return; }
  const key = req.headers['sec-websocket-key'];
  const acc = crypto.createHash('sha1').update(key + '258EAFA5-E914-47DA-95CA-C5AB0DC85B11').digest('base64');
  sock.write(`HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: ${acc}\r\n\r\n`);
  const client = {
    sock, lastSeq: -1, alive: true,
    sendText(s) { if (this.alive) sock.write(wsFrame(1, Buffer.from(s))); },
    sendBin(b) { if (this.alive) sock.write(wsFrame(2, Buffer.from(b))); },
    close(code, reason) { const p = Buffer.alloc(2 + Buffer.byteLength(reason)); p.writeUInt16BE(code, 0); p.write(reason, 2); sock.write(wsFrame(8, p)); this.alive = false; sock.end(); },
  };
  if (active) active.close(4000, 'The app was opened in another tab or device.');
  active = client;
  let buf = Buffer.alloc(0);
  sock.on('data', (chunk) => {
    buf = Buffer.concat([buf, chunk]);
    for (;;) {
      if (buf.length < 2) break;
      let len = buf[1] & 127, off = 2;
      if (len === 126) { if (buf.length < 4) break; len = buf.readUInt16BE(2); off = 4; }
      else if (len === 127) { if (buf.length < 10) break; len = Number(buf.readBigUInt64BE(2)); off = 10; }
      if (buf.length < off + 4 + len) break;
      const mask = buf.subarray(off, off + 4), pl = Buffer.from(buf.subarray(off + 4, off + 4 + len));
      for (let k = 0; k < len; k++) pl[k] ^= mask[k & 3];
      const op = buf[0] & 15;
      buf = buf.subarray(off + 4 + len);
      if (op === 8) { client.alive = false; sock.end(); return; }
      if (op === 2) { try { handle(pl, client); } catch (e) { console.error(e); } }
    }
  });
  sock.on('close', () => { client.alive = false; if (active === client) active = null; });
  sock.on('error', () => {});
});
setInterval(() => {
  const c = active;
  if (!c || !c.alive) return;
  while (messages.length) { const m = messages.shift(); c.sendText(JSON.stringify({ t: 'msg', lvl: m.lvl, op: 0, text: m.text })); }
  if (console_.length) { const s = console_.join(''); console_ = []; c.sendBin(Buffer.concat([Buffer.from([0x83]), Buffer.from(s)])); }
  if (c.lastSeq !== st.seq || (st.status === ST.RUNNING && Date.now() - (c.lastLive || 0) > 250)) {
    if (st.status === ST.RUNNING && st.runStart) st.runIns = st.instret - st.runIns0;
    c.sendBin(stateBuf()); c.lastSeq = st.seq; c.lastLive = Date.now();
  }
}, 10);
server.listen(PORT, () => console.log(`mock Pico: http://localhost:${PORT}  (serving ${INDEX})`));
