// End-to-end test: launches lob_server, drives it over real WebSockets with the
// binary protocol, and checks matching, ownership, cancel/replace, market data
// fan-out, cancel-on-disconnect, static serving and the Origin check.
//
//   node tests/e2e_ws.mjs [path/to/lob_server(.exe)] [extra server options, e.g. --busy-poll]
import { spawn } from 'node:child_process';
import net from 'node:net';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { existsSync } from 'node:fs';

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const exe = process.argv[2] ?? path.join(root, 'build', process.platform === 'win32' ? 'lob_server.exe' : 'lob_server');
if (!existsSync(exe)) { console.error(`server binary not found: ${exe}`); process.exit(2); }
const extraArgs = process.argv.slice(3);
const PORT = 18000 + Math.floor(Math.random() * 1000);
const HOST = `127.0.0.1:${PORT}`;

const T = { NEW: 1, CANCEL: 2, REPLACE: 3, SNAP_REQ: 4, HELLO: 0x10, ACK: 0x11, REJECT: 0x12, FILL: 0x13,
  CANCELLED: 0x14, REPLACED: 0x15, TRADE: 0x20, LEVEL: 0x21, SNAPSHOT: 0x22, STATS: 0x23 };

let failures = 0, checks = 0;
function check(cond, what) {
  checks++;
  if (!cond) { failures++; console.log(`  FAIL: ${what}`); } else console.log(`  ok   ${what}`);
}

// ------------------------------------------------------------------ client
class Client {
  constructor(name) { this.name = name; this.msgs = []; this.waiters = []; }
  async open() {
    this.ws = new WebSocket(`ws://${HOST}/ws`);
    this.ws.binaryType = 'arraybuffer';
    this.ws.onmessage = (ev) => this.#onFrame(ev.data);
    await new Promise((res, rej) => { this.ws.onopen = res; this.ws.onerror = rej; });
    const hello = await this.next(T.HELLO);
    this.session = hello.session;
    return this;
  }
  #onFrame(buf) {
    const dv = new DataView(buf);
    for (let o = 0; o + 4 <= buf.byteLength;) {
      const m = decode(dv, o);
      o += dv.getUint16(o + 2, true);
      this.msgs.push(m);
    }
    this.#wake();
  }
  #wake() {
    this.waiters = this.waiters.filter((w) => {
      const i = this.msgs.findIndex(w.pred);
      if (i < 0) return true;
      clearTimeout(w.timer);
      w.res(this.msgs.splice(i, 1)[0]);
      return false;
    });
  }
  // Resolve with (and consume) the first message matching type + predicate.
  next(type, pred = () => true, ms = 3000) {
    return new Promise((res, rej) => {
      const w = { pred: (m) => m.type === type && pred(m), res };
      w.timer = setTimeout(() => rej(new Error(`${this.name}: timed out waiting for 0x${type.toString(16)}`)), ms);
      this.waiters.push(w);
      this.#wake();
    });
  }
  drain() { this.msgs = []; }
  send(buf) { this.ws.send(buf); }
  close() { this.ws.close(); }
}

function decode(dv, o) {
  const type = dv.getUint8(o);
  const u64 = (k) => Number(dv.getBigUint64(o + k, true));
  const i64 = (k) => Number(dv.getBigInt64(o + k, true));
  const u32 = (k) => dv.getUint32(o + k, true);
  const u8 = (k) => dv.getUint8(o + k);
  switch (type) {
    case T.HELLO: return { type, session: u32(4), min: i64(8), max: i64(16), decimals: u32(24) };
    case T.ACK: return { type, side: u8(4), tag: u64(8), id: u64(16), price: i64(24), qty: u32(32) };
    case T.REJECT: return { type, reason: u8(4), tag: u64(8), id: u64(16) };
    case T.FILL: return { type, side: u8(4), liq: u8(5), id: u64(8), price: i64(16), qty: u32(24), leaves: u32(28) };
    case T.CANCELLED: return { type, reason: u8(4), id: u64(8), qty: u32(16) };
    case T.REPLACED: return { type, id: u64(8), price: i64(16), qty: u32(24) };
    case T.TRADE: return { type, side: u8(4), id: u64(8), price: i64(16), qty: u32(24) };
    case T.LEVEL: return { type, side: u8(4), price: i64(8), qty: u64(16), count: u32(24) };
    case T.SNAPSHOT: return { type, side: u8(4), n: dv.getUint16(o + 6, true) };
    case T.STATS: return { type, accepted: u64(8) };
    default: return { type };
  }
}

function newOrder({ side, type = 0, tif = 0, price = 0, qty, tag }) {
  const b = new ArrayBuffer(32), dv = new DataView(b);
  dv.setUint8(0, T.NEW); dv.setUint16(2, 32, true);
  dv.setUint8(4, side); dv.setUint8(5, type); dv.setUint8(6, tif);
  dv.setUint32(8, qty, true); dv.setBigInt64(16, BigInt(price), true); dv.setBigUint64(24, BigInt(tag), true);
  return b;
}
function cancel(id) {
  const b = new ArrayBuffer(16), dv = new DataView(b);
  dv.setUint8(0, T.CANCEL); dv.setUint16(2, 16, true); dv.setBigUint64(8, BigInt(id), true);
  return b;
}
function replace(id, price, qty) {
  const b = new ArrayBuffer(32), dv = new DataView(b);
  dv.setUint8(0, T.REPLACE); dv.setUint16(2, 32, true);
  dv.setBigUint64(8, BigInt(id), true); dv.setBigInt64(16, BigInt(price), true); dv.setUint32(24, qty, true);
  return b;
}
function concat(...bufs) {
  const out = new Uint8Array(bufs.reduce((n, b) => n + b.byteLength, 0));
  let o = 0;
  for (const b of bufs) { out.set(new Uint8Array(b), o); o += b.byteLength; }
  return out.buffer;
}

function rawHttp(request) {
  return new Promise((res, rej) => {
    const s = net.connect(PORT, '127.0.0.1', () => s.write(request));
    let data = '';
    s.on('data', (d) => { data += d.toString('latin1'); });
    const timer = setTimeout(() => { s.destroy(); res(data); }, 1500);
    s.on('end', () => { clearTimeout(timer); res(data); });
    s.on('error', (e) => { clearTimeout(timer); rej(e); });
  });
}

// -------------------------------------------------------------------- run
const server = spawn(exe, ['--port', String(PORT), '--no-sim', '--web', path.join(root, 'web'), ...extraArgs], { stdio: ['ignore', 'pipe', 'inherit'] });
let serverOut = '';
server.stdout.on('data', (d) => { serverOut += d; });
await new Promise((res, rej) => {
  const t = setTimeout(() => rej(new Error('server did not start')), 5000);
  server.stdout.on('data', () => { if (serverOut.includes('listening')) { clearTimeout(t); res(); } });
  server.on('exit', (c) => rej(new Error(`server exited with ${c}`)));
});

try {
  console.log('static files');
  const page = await fetch(`http://${HOST}/`);
  check(page.status === 200 && (await page.text()).includes('<canvas id="chart"'), 'GET / serves the UI');
  const js = await fetch(`http://${HOST}/app.js`);
  check(js.status === 200 && js.headers.get('content-type').startsWith('text/javascript'), 'GET /app.js with JS content type');
  const trav = await rawHttp(`GET /../build.bat HTTP/1.1\r\nHost: ${HOST}\r\n\r\n`);
  check(trav.startsWith('HTTP/1.1 404'), 'path traversal is refused');

  console.log('websocket handshake');
  const evil = await rawHttp(`GET /ws HTTP/1.1\r\nHost: ${HOST}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n` +
    `Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\nOrigin: http://evil.example\r\n\r\n`);
  check(evil.startsWith('HTTP/1.1 403'), 'cross-origin upgrade is rejected (403)');
  const good = await rawHttp(`GET /ws HTTP/1.1\r\nHost: ${HOST}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n` +
    `Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n`);
  check(good.startsWith('HTTP/1.1 101') && good.includes('Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo='),
    'upgrade returns 101 with the RFC 6455 accept key');

  const A = await new Client('A').open();
  const B = await new Client('B').open();
  check(A.session !== B.session && A.session > 0, `distinct sessions (${A.session}, ${B.session})`);

  console.log('matching');
  A.send(newOrder({ side: 1, price: 10000, qty: 10, tag: 1 }));  // A: sell 10 @ 100.00
  const ackA = await A.next(T.ACK, (m) => m.tag === 1);
  check(ackA.qty === 10 && ackA.price === 10000, 'A receives ACK with its tag');
  const lvl = await B.next(T.LEVEL, (m) => m.side === 1 && m.price === 10000);
  check(lvl.qty === 10 && lvl.count === 1, 'B sees the new ask level (public market data)');

  B.send(newOrder({ side: 0, price: 10005, qty: 4, tag: 7 }));  // B: buy 4 @ 100.05 -> trades at 100.00
  const fillB = await B.next(T.FILL);
  const fillA = await A.next(T.FILL);
  check(fillB.liq === 1 && fillB.price === 10000 && fillB.qty === 4 && fillB.leaves === 0, 'B filled as taker at the maker price');
  check(fillA.liq === 0 && fillA.id === ackA.id && fillA.leaves === 6, 'A filled as maker, 6 left');
  const trA = await A.next(T.TRADE), trB = await B.next(T.TRADE);
  check(trA.qty === 4 && trB.qty === 4 && trA.side === 0, 'both receive the public trade (buy aggressor)');

  console.log('ownership, replace, cancel');
  B.send(cancel(ackA.id));
  const rej = await B.next(T.REJECT);
  check(rej.reason === 7 && rej.id === ackA.id, "B cannot cancel A's order (NotOwner)");
  A.send(replace(ackA.id, 10000, 3));
  const rep = await A.next(T.REPLACED);
  check(rep.qty === 3 && rep.price === 10000, 'A amends qty down in place');
  A.send(cancel(ackA.id));
  const can = await A.next(T.CANCELLED);
  check(can.id === ackA.id && can.qty === 3 && can.reason === 0, 'A cancels the remaining 3');
  const gone = await B.next(T.LEVEL, (m) => m.side === 1 && m.price === 10000 && m.count === 0);
  check(gone.qty === 0, 'level removal is broadcast');

  console.log('batching + market orders');
  A.drain(); B.drain();
  // three resting asks in ONE frame, then a market buy sweeping two of them
  A.send(concat(newOrder({ side: 1, price: 10010, qty: 5, tag: 20 }), newOrder({ side: 1, price: 10011, qty: 5, tag: 21 }),
    newOrder({ side: 1, price: 10012, qty: 5, tag: 22 })));
  for (const tag of [20, 21, 22]) await A.next(T.ACK, (m) => m.tag === tag);
  check(true, 'three orders in one frame all acknowledged');
  B.send(newOrder({ side: 0, type: 1, tif: 1, qty: 8, tag: 30 }));
  const f1 = await B.next(T.FILL), f2 = await B.next(T.FILL);
  check(f1.price === 10010 && f1.qty === 5 && f2.price === 10011 && f2.qty === 3, 'market buy sweeps best price first');
  B.send(newOrder({ side: 0, type: 0, tif: 2, price: 10012, qty: 100, tag: 31 }));  // FOK, not fillable
  const fok = await B.next(T.CANCELLED);
  check(fok.reason === 2 && fok.qty === 100, 'unfillable FOK is killed');
  B.send(newOrder({ side: 0, price: 999999999, qty: 1, tag: 32 }));
  const bad = await B.next(T.REJECT, (m) => m.tag === 32);
  check(bad.reason === 2, 'out-of-range price is rejected');

  console.log('cancel on disconnect');
  B.drain();
  A.close();
  const l1 = await B.next(T.LEVEL, (m) => m.price === 10011 && m.count === 0);
  const l2 = await B.next(T.LEVEL, (m) => m.price === 10012 && m.count === 0);
  check(l1 && l2, "A's resting orders are pulled when A disconnects");

  console.log('snapshot on connect');
  B.send(newOrder({ side: 0, price: 9990, qty: 11, tag: 40 }));
  await B.next(T.ACK, (m) => m.tag === 40);
  const C = new Client('C');
  C.ws = null;
  await C.open();
  const snap = await C.next(T.SNAPSHOT, (m) => m.side === 0);
  check(snap.n === 1, 'late joiner receives a bid snapshot with the resting level');
  C.close(); B.close();
} catch (e) {
  failures++;
  console.log(`  ERROR: ${e.message}`);
} finally {
  if (server.exitCode === null && server.signalCode === null) {
    const gone = new Promise((res) => server.once('exit', res));
    server.kill();
    await gone;
  }
}

console.log(`\n${checks - failures}/${checks} e2e checks passed`);
// Let Node exit by itself once its handles have closed: calling process.exit()
// here intermittently aborts on Windows (libuv UV_HANDLE_CLOSING assertion).
process.exitCode = failures ? 1 : 0;
