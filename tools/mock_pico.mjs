#!/usr/bin/env node
/*
 * mock_pico.mjs - a stand-in for the Pico, for working on the web page
 * without flashing anything. Serves web/index.html and speaks the same
 * WebSocket protocol, with the simulator that's in the page (RVSIM).
 *
 *   node tools/mock_pico.mjs [port]      then open http://localhost:8080
 *
 * Needs only Node.js 18+ (no npm packages). Without the WebSocket, the page can
 * run the simulator itself: open web/index.html, or http://localhost:8080/?sim
 */
import http from 'node:http';
import crypto from 'node:crypto';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const HERE = path.dirname(fileURLToPath(import.meta.url));
const INDEX = path.join(HERE, '..', 'web', 'index.html');
const PORT = Number(process.argv[2] || 8080);

globalThis.crypto ??= crypto.webcrypto;      // Node 18
const html = fs.readFileSync(INDEX, 'utf8');
const RVSIM = new Function(html.slice(html.indexOf('const RVSIM'), html.indexOf('/*SIM-END*/')) + '\nreturn RVSIM;')();
const sim = RVSIM.create({
  text(s) { if (active) active.sendText(s.replace('"mode":"sim","ip":""', '"mode":"wifi","ip":"127.0.0.1"')); },
  binary(b) { if (active) active.sendBin(b); },
});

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
    alive: true,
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
      if (op === 2) { try { sim.handle(new Uint8Array(pl)); } catch (e) { console.error(e); } }
    }
  });
  sock.on('close', () => { client.alive = false; if (active === client) active = null; });
  sock.on('error', () => {});
});
server.listen(PORT, () => console.log(`mock Pico: http://localhost:${PORT}  (serving ${INDEX})`));
