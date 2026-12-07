// Binary protocol vs JSON in JavaScript: the browser's side of the same
// messages codec_bench.cpp measures for the server. Runs in Node, which uses
// the same JavaScript engine (V8) as Chrome and Edge.
//
// The binary code matches web/app.js. The JSON side gets its text as a ready
// JavaScript string, so the UTF-8 decoding a browser does for text frames is
// not counted against it.
//
//   node bench/codec_bench.mjs
const T = { NEW_ORDER: 0x01, TRADE: 0x20, LEVEL: 0x21 };
const SIDE = ['buy', 'sell'], TYPE = ['limit', 'market'], TIF = ['GTC', 'IOC', 'FOK'];
const u64 = (dv, o) => Number(dv.getBigUint64(o, true));
const i64 = (dv, o) => Number(dv.getBigInt64(o, true));

// ------------------------------------------------------------- binary (web/app.js)
function decodeTrade(dv, o) {
  return {
    side: dv.getUint8(o + 4), id: u64(dv, o + 8), price: i64(dv, o + 16),
    qty: dv.getUint32(o + 24, true), ts: Number(dv.getBigUint64(o + 32, true) / 1000000n),
  };
}
function decodeLevel(dv, o) {
  return { side: dv.getUint8(o + 4), price: i64(dv, o + 8), qty: u64(dv, o + 16), count: dv.getUint32(o + 24, true) };
}
function decodeFrame(buf, out) {
  const dv = new DataView(buf);
  for (let o = 0; o + 4 <= buf.byteLength;) {
    const type = dv.getUint8(o), len = dv.getUint16(o + 2, true);
    out(type === T.TRADE ? decodeTrade(dv, o) : decodeLevel(dv, o));
    o += len;
  }
}
function encodeOrder(m) {
  const buf = new ArrayBuffer(32), dv = new DataView(buf);
  dv.setUint8(0, T.NEW_ORDER); dv.setUint16(2, 32, true);
  dv.setUint8(4, m.side); dv.setUint8(5, m.type); dv.setUint8(6, m.tif);
  dv.setUint32(8, m.qty, true);
  dv.setBigInt64(16, BigInt(m.price), true);
  dv.setBigUint64(24, BigInt(m.tag), true);
  return buf;
}

// --------------------------------------------------------------------------- JSON
function jsonFrame(text, out) {
  for (const m of JSON.parse(text)) {
    out(m.type === 'trade'
      ? { side: m.side === 'buy' ? 0 : 1, id: m.id, price: m.price, qty: m.qty, ts: Math.floor(m.ts / 1e6) }
      : { side: m.side === 'buy' ? 0 : 1, price: m.price, qty: m.qty, count: m.count });
  }
}
const jsonOrder = (m) => JSON.stringify({
  type: 'new', side: SIDE[m.side], ordType: TYPE[m.type], tif: TIF[m.tif], qty: m.qty, price: m.price, tag: m.tag,
});

// ---------------------------------------------------------------------- test data
let seed = 12345;
const rnd = (n) => { seed = (Math.imul(seed, 1103515245) + 12345) >>> 0; return (seed >>> 8) % n; };
const NOW_MS = 1765000000000;

function marketData(kind, count) {
  const bin = new ArrayBuffer(count * (kind === 'trade' ? 40 : 32)), dv = new DataView(bin), js = [];
  for (let i = 0; i < count; i++) {
    const side = rnd(2), price = 9000 + rnd(2000);
    if (kind === 'trade') {
      const o = i * 40, id = 1 + rnd(1e7), qty = 1 + rnd(500), ts = BigInt(NOW_MS + rnd(1e6)) * 1000000n + 500000n;
      dv.setUint8(o, T.TRADE); dv.setUint16(o + 2, 40, true); dv.setUint8(o + 4, side);
      dv.setBigUint64(o + 8, BigInt(id), true); dv.setBigInt64(o + 16, BigInt(price), true);
      dv.setUint32(o + 24, qty, true); dv.setBigUint64(o + 32, ts, true);
      js.push(`{"type":"trade","side":"${SIDE[side]}","id":${id},"price":${price},"qty":${qty},"ts":${ts}}`);
    } else {
      const o = i * 32, qty = 1 + rnd(5000), n = 1 + rnd(30);
      dv.setUint8(o, T.LEVEL); dv.setUint16(o + 2, 32, true); dv.setUint8(o + 4, side);
      dv.setBigInt64(o + 8, BigInt(price), true); dv.setBigUint64(o + 16, BigInt(qty), true); dv.setUint32(o + 24, n, true);
      js.push(`{"type":"level","side":"${SIDE[side]}","price":${price},"qty":${qty},"count":${n}}`);
    }
  }
  return { bin, text: `[${js.join(',')}]` };
}

// ------------------------------------------------------------------------ harness
let sink = 0;
function sample(fn, msgsPerCall) {
  let calls = 0;
  const t0 = process.hrtime.bigint();
  let dt;
  do { for (let k = 0; k < 256; k++) fn(k); calls += 256; dt = Number(process.hrtime.bigint() - t0); } while (dt < 3e7);
  return dt / (calls * msgsPerCall);
}
const median = (v) => v.sort((a, b) => a - b)[v.length >> 1];

function table(title, perCall, binBytes, jsonBytes, bin, json) {
  sample(bin, perCall); sample(json, perCall);  // warm up the JIT
  const b = [], j = [];
  for (let r = 0; r < 15; r++) { b.push(sample(bin, perCall)); j.push(sample(json, perCall)); }
  const mb = median(b), mj = median(j);
  console.log(`\n${title}\n  format   bytes/msg    ns/msg   vs binary`);
  console.log(`  binary   ${binBytes.toFixed(1).padStart(9)} ${mb.toFixed(1).padStart(9)} ${'1.0x'.padStart(11)}`);
  console.log(`  JSON     ${jsonBytes.toFixed(1).padStart(9)} ${mj.toFixed(1).padStart(9)} ${`${(mj / mb).toFixed(1)}x`.padStart(11)}`);
}

for (const kind of ['trade', 'level']) {
  for (const count of [1, 100]) {
    const frames = Array.from({ length: 256 }, () => marketData(kind, count));
    for (const f of frames) {  // both formats must decode to the same thing
      const a = [], b = [];
      decodeFrame(f.bin, (m) => a.push(m)); jsonFrame(f.text, (m) => b.push(m));
      if (JSON.stringify(a) !== JSON.stringify(b)) { console.error('DECODE MISMATCH', a[0], b[0]); process.exit(1); }
    }
    const use = (m) => { sink += m.price + m.qty; };
    table(`Browser DECODES ${kind === 'trade' ? 'trades' : 'level updates'}, ${count} per frame`, count,
      frames[0].bin.byteLength / count, frames.reduce((n, f) => n + f.text.length, 0) / frames.length / count,
      (k) => decodeFrame(frames[k].bin, use), (k) => jsonFrame(frames[k].text, use));
  }
}

const orders = Array.from({ length: 256 }, () => ({
  side: rnd(2), type: rnd(10) ? 0 : 1, tif: rnd(3), qty: 1 + rnd(500), price: 9000 + rnd(2000), tag: 1 + rnd(1e6),
}));
table('Browser ENCODES a new order', 1, 32, orders.reduce((n, o) => n + jsonOrder(o).length, 0) / orders.length,
  (k) => { sink += encodeOrder(orders[k]).byteLength; }, (k) => { sink += jsonOrder(orders[k]).length; });
if (sink === 0) console.log(sink);
