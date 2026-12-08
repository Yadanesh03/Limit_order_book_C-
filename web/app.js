// Browser client for lob_server. Speaks the binary protocol in server/protocol.hpp:
// every message = [u8 type][u8 reserved][u16 length] + fixed little-endian fields.
'use strict';
(() => {
  // ------------------------------------------------------------- protocol
  const T = {
    NEW_ORDER: 0x01, CANCEL: 0x02, REPLACE: 0x03, SNAPSHOT_REQ: 0x04,
    HELLO: 0x10, ACK: 0x11, REJECT: 0x12, FILL: 0x13, CANCELLED: 0x14, REPLACED: 0x15,
    TRADE: 0x20, LEVEL: 0x21, SNAPSHOT: 0x22, STATS: 0x23,
  };
  const REJECT_REASONS = ['None', 'invalid quantity', 'price outside the book range', 'invalid side',
    'invalid order type', 'invalid time in force', 'unknown order (already filled or cancelled?)', 'not your order'];
  const CANCEL_REASONS = ['cancelled', 'IOC remainder cancelled', 'FOK killed (not fully fillable)', 'cancelled on disconnect'];
  const TIF = ['GTC', 'IOC', 'FOK'];
  const SIDE = ['BUY', 'SELL'];
  const LADDER_MAX = 14, LADDER_MIN = 6;  // price levels shown per side, depending on window height
  const CHART_WINDOW_MS = 120_000;
  const MAX_TRADES = 1000;

  const S = {
    ws: null, session: 0, decimals: 2, scale: 100, minPrice: 1, maxPrice: Number.MAX_SAFE_INTEGER,
    bids: new Map(), asks: new Map(),          // price(ticks) -> {qty, count}
    trades: [],                                 // {id, price, qty, side, ts(ms)} oldest first
    orders: new Map(),                          // my open orders: id -> {...}
    pending: new Map(),                         // tag -> performance.now() at send
    quiet: new Set(),                           // ids of load-test orders (not logged)
    burst: null,
    nextTag: 1, rtt: null, stats: null, side: 0, retry: 0,
    feed: { msgs: 0, bytes: 0, rateMsgs: 0, rateBytes: 0 },
    last: null,                                 // the order most recently sent from the form
    dirty: { ladder: true, tape: true, chart: true, orders: true, kpi: true },
  };

  const $ = (id) => document.getElementById(id);
  const fmtPx = (t) => (t / S.scale).toFixed(S.decimals);
  const fmtQty = (q) => q.toLocaleString('en-US');
  const pad = (n, w = 2) => String(n).padStart(w, '0');
  const fmtTime = (ms, withMs = false) => {
    const d = new Date(ms);
    const s = `${pad(d.getHours())}:${pad(d.getMinutes())}:${pad(d.getSeconds())}`;
    return withMs ? `${s}.${pad(d.getMilliseconds(), 3)}` : s;
  };
  const esc = (s) => String(s).replace(/[&<>"]/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' }[c]));
  const u64 = (dv, o) => Number(dv.getBigUint64(o, true));
  const i64 = (dv, o) => Number(dv.getBigInt64(o, true));

  // ------------------------------------------------------------ connection
  function connect() {
    setConn('connecting', 'Connecting…');
    const ws = new WebSocket(`${location.protocol === 'https:' ? 'wss' : 'ws'}://${location.host}/ws`);
    ws.binaryType = 'arraybuffer';
    ws.onmessage = (ev) => onFrame(ev.data);
    ws.onclose = () => {
      S.ws = null;
      resetSession();
      const delay = Math.min(5000, 500 * 2 ** S.retry++);
      setConn('closed', `Disconnected · retrying in ${(delay / 1000).toFixed(1)}s`);
      setTimeout(connect, delay);
    };
    S.ws = ws;
  }

  function setConn(state, text) {
    $('conn').dataset.state = state;
    $('conn-text').textContent = text;
    $('submit').disabled = state !== 'open';
  }

  function resetSession() {
    // The server cancels a session's orders when it disconnects.
    if (S.last && (S.last.state === 'sent' || S.last.state === 'open')) setStatus('warn', 'Connection lost. The server cancels open orders when that happens.');
    S.last = null;
    S.orders.clear(); S.pending.clear(); S.quiet.clear(); S.burst = null;
    S.bids.clear(); S.asks.clear();
    markAll();
  }

  function markAll() { for (const k in S.dirty) S.dirty[k] = true; }

  // --------------------------------------------------------------- inbound
  function onFrame(buf) {
    const dv = new DataView(buf);
    S.feed.bytes += buf.byteLength;
    let off = 0;
    while (off + 4 <= buf.byteLength) {
      const type = dv.getUint8(off);
      const len = dv.getUint16(off + 2, true);
      if (len < 4 || off + len > buf.byteLength) break;  // malformed: stop parsing this frame
      handle(type, dv, off);
      S.feed.msgs++;
      off += len;
    }
  }

  function handle(type, dv, o) {
    switch (type) {
      case T.HELLO: {
        S.session = dv.getUint32(o + 4, true);
        S.minPrice = i64(dv, o + 8);
        S.maxPrice = i64(dv, o + 16);
        S.decimals = dv.getUint32(o + 24, true);
        S.scale = 10 ** S.decimals;
        S.retry = 0;
        $('f-price').step = (1 / S.scale).toFixed(S.decimals);
        setConn('open', `Connected · session #${S.session}`);
        log('info', `Session #${S.session} opened. Tick size ${fmtPx(1)}, prices ${fmtPx(S.minPrice)}–${fmtPx(S.maxPrice)}.`);
        break;
      }
      case T.SNAPSHOT: {
        const side = dv.getUint8(o + 4);
        const n = dv.getUint16(o + 6, true);
        const book = side === 0 ? S.bids : S.asks;
        book.clear();
        for (let i = 0; i < n; i++) {
          const e = o + 16 + i * 24;
          book.set(i64(dv, e), { qty: u64(dv, e + 8), count: dv.getUint32(e + 16, true) });
        }
        S.dirty.ladder = S.dirty.kpi = true;
        break;
      }
      case T.LEVEL: {
        const side = dv.getUint8(o + 4);
        const price = i64(dv, o + 8);
        const qty = u64(dv, o + 16);
        const count = dv.getUint32(o + 24, true);
        const book = side === 0 ? S.bids : S.asks;
        if (count === 0) book.delete(price); else book.set(price, { qty, count });
        S.dirty.ladder = S.dirty.kpi = true;
        break;
      }
      case T.TRADE: {
        const t = {
          side: dv.getUint8(o + 4), id: u64(dv, o + 8), price: i64(dv, o + 16),
          qty: dv.getUint32(o + 24, true), ts: Number(dv.getBigUint64(o + 32, true) / 1000000n),
        };
        // On connect the server replays its recent trades, so after a reconnect
        // some are already here. Ids only increase within one server run: an
        // old id is a replay, unless it is newer in time, which means the
        // server restarted (ids begin at 1 again) and the old tape is obsolete.
        const last = S.trades[S.trades.length - 1];
        if (last && t.id <= last.id) {
          if (t.ts <= last.ts) break;
          S.trades.length = 0;
        }
        S.trades.push(t);
        if (S.trades.length > MAX_TRADES) S.trades.splice(0, S.trades.length - MAX_TRADES);
        S.dirty.tape = S.dirty.chart = S.dirty.kpi = true;
        break;
      }
      case T.STATS: {
        S.stats = {
          clients: dv.getUint32(o + 4, true), accepted: u64(dv, o + 8), trades: u64(dv, o + 16),
          volume: u64(dv, o + 24), resting: u64(dv, o + 32), p50: dv.getUint32(o + 40, true),
          p99: dv.getUint32(o + 44, true), ops: dv.getUint32(o + 48, true), msgsOut: dv.getUint32(o + 52, true),
        };
        S.dirty.kpi = true;
        break;
      }
      case T.ACK: {
        const tag = u64(dv, o + 8);
        const ord = {
          side: dv.getUint8(o + 4), type: dv.getUint8(o + 5), tif: dv.getUint8(o + 6),
          id: u64(dv, o + 16), price: i64(dv, o + 24), qty: dv.getUint32(o + 32, true), filled: 0,
        };
        if (inBurst(tag)) { S.quiet.add(ord.id); burstAck(); break; }
        trackRtt(tag);
        S.orders.set(ord.id, ord);
        if (S.last && S.last.tag === tag) { S.last.id = ord.id; S.last.state = 'open'; showStatus(); }
        S.dirty.orders = S.dirty.ladder = true;
        log('ack', `#${ord.id} accepted: ${SIDE[ord.side]} ${fmtQty(ord.qty)} @ ${ord.type === 1 ? 'MKT' : fmtPx(ord.price)} ${TIF[ord.tif]}`);
        break;
      }
      case T.REJECT: {
        const reason = dv.getUint8(o + 4);
        const tag = u64(dv, o + 8);
        const id = u64(dv, o + 16);
        if (inBurst(tag)) { burstAck(); break; }
        trackRtt(tag);
        if (S.last && tag === S.last.tag && !S.last.id) setStatus('error', `Rejected: ${REJECT_REASONS[reason] ?? `reason ${reason}`}.`);
        log('reject', `${id ? `#${id} ` : ''}rejected: ${REJECT_REASONS[reason] ?? `reason ${reason}`}`);
        break;
      }
      case T.FILL: {
        const side = dv.getUint8(o + 4), liq = dv.getUint8(o + 5), id = u64(dv, o + 8);
        const price = i64(dv, o + 16), qty = dv.getUint32(o + 24, true), leaves = dv.getUint32(o + 28, true);
        const ord = S.orders.get(id);
        if (ord) {
          ord.filled += qty; ord.qty = leaves; ord.flash = true;
          if (leaves === 0) S.orders.delete(id);
          S.dirty.orders = S.dirty.ladder = true;
        }
        if (S.last && S.last.id === id) {
          const l = S.last;
          l.filled += qty; l.value += qty * price; l.open = leaves;
          if (leaves === 0) l.state = 'filled';
          showStatus();
        }
        if (S.quiet.has(id)) { if (leaves === 0) S.quiet.delete(id); break; }
        log('fill', `#${id} ${SIDE[side]} ${fmtQty(qty)} @ ${fmtPx(price)} (${liq ? 'taker' : 'maker'})${leaves ? `, ${fmtQty(leaves)} open` : ', complete'}`);
        break;
      }
      case T.CANCELLED: {
        const reason = dv.getUint8(o + 4), id = u64(dv, o + 8), qty = dv.getUint32(o + 16, true);
        if (S.orders.delete(id)) S.dirty.orders = S.dirty.ladder = true;
        if (S.quiet.delete(id)) break;
        if (S.last && S.last.id === id) { S.last.state = 'cancelled'; S.last.reason = reason; showStatus(); }
        log('cancel', `#${id} ${CANCEL_REASONS[reason] ?? 'cancelled'} (${fmtQty(qty)})`);
        break;
      }
      case T.REPLACED: {
        const id = u64(dv, o + 8), price = i64(dv, o + 16), qty = dv.getUint32(o + 24, true);
        const ord = S.orders.get(id);
        if (ord) { ord.price = price; ord.qty = qty; ord.flash = true; S.dirty.orders = S.dirty.ladder = true; }
        if (S.last && S.last.id === id) { S.last.price = price; S.last.open = qty; showStatus(); }
        log('ack', `#${id} replaced → ${fmtQty(qty)} @ ${fmtPx(price)}`);
        break;
      }
      default:
        break;  // unknown types are skipped via the length header
    }
  }

  function trackRtt(tag) {
    const t0 = S.pending.get(tag);
    if (t0 === undefined) return;
    S.pending.delete(tag);
    S.rtt = performance.now() - t0;
    S.dirty.kpi = true;
  }

  // -------------------------------------------------------------- outbound
  function send(buf) {
    if (!S.ws || S.ws.readyState !== WebSocket.OPEN) { log('reject', 'Not connected.'); return false; }
    S.ws.send(buf);
    return true;
  }

  function putNewOrder(dv, o, side, type, tif, price, qty, tag) {
    dv.setUint8(o, T.NEW_ORDER); dv.setUint16(o + 2, 32, true);
    dv.setUint8(o + 4, side); dv.setUint8(o + 5, type); dv.setUint8(o + 6, tif);
    dv.setUint32(o + 8, qty, true);
    dv.setBigInt64(o + 16, BigInt(price), true);
    dv.setBigUint64(o + 24, BigInt(tag), true);
  }

  function sendNewOrder(side, type, tif, price, qty) {
    const buf = new ArrayBuffer(32);
    const tag = S.nextTag++;
    putNewOrder(new DataView(buf), 0, side, type, tif, price, qty, tag);
    S.pending.set(tag, performance.now());
    if (!send(buf)) { S.pending.delete(tag); setStatus('error', 'Not connected, so the order was not sent.'); return; }
    S.last = { tag, id: 0, side, type, tif, price, open: qty, filled: 0, value: 0, state: 'sent', reason: 0 };
    showStatus();
  }

  function sendCancels(ids) {
    if (!ids.length) return;
    const buf = new ArrayBuffer(16 * ids.length);  // many cancels, one frame
    const dv = new DataView(buf);
    ids.forEach((id, i) => {
      dv.setUint8(i * 16, T.CANCEL); dv.setUint16(i * 16 + 2, 16, true);
      dv.setBigUint64(i * 16 + 8, BigInt(id), true);
    });
    send(buf);
  }

  function sendReplace(id, price, qty) {
    const buf = new ArrayBuffer(32);
    const dv = new DataView(buf);
    dv.setUint8(0, T.REPLACE); dv.setUint16(2, 32, true);
    dv.setBigUint64(8, BigInt(id), true);
    dv.setBigInt64(16, BigInt(price), true);
    dv.setUint32(24, qty, true);
    send(buf);
  }

  // ------------------------------------------------------------- load test
  function inBurst(tag) { return S.burst && tag >= S.burst.first && tag < S.burst.first + S.burst.n; }

  function burstAck() {
    const b = S.burst;
    if (++b.acked === b.n) {
      const ms = performance.now() - b.t0;
      $('burst-result').textContent =
        `${fmtQty(b.n)} orders (${fmtQty(b.n * 32)} bytes, 1 frame) acknowledged in ${ms.toFixed(1)} ms · ` +
        `${fmtQty(Math.round(b.n / (ms / 1000)))} orders/s round trip`;
      S.burst = null;
    }
  }

  function burst(n) {
    if (S.burst) return;
    const bid = bestBid(), ask = bestAsk();
    const mid = bid && ask ? Math.round((bid + ask) / 2) : (bid || ask || Math.round(100 * S.scale));
    const buf = new ArrayBuffer(32 * n);
    const dv = new DataView(buf);
    const first = S.nextTag;
    for (let i = 0; i < n; i++) {
      const side = Math.random() < 0.5 ? 0 : 1;
      const px = mid + (side === 0 ? 1 : -1) * Math.floor(Math.random() * 4) - (side === 0 ? 1 : -1);
      putNewOrder(dv, i * 32, side, 0, 1 /*IOC*/, px, 1 + Math.floor(Math.random() * 20), S.nextTag++);
    }
    S.burst = { first, n, acked: 0, t0: performance.now() };
    $('burst-result').textContent = `Sending ${fmtQty(n)} orders…`;
    if (!send(buf)) S.burst = null;
  }

  // ---------------------------------------------------------------- book helpers
  const bestBid = () => { let b = null; for (const p of S.bids.keys()) if (b === null || p > b) b = p; return b; };
  const bestAsk = () => { let a = null; for (const p of S.asks.keys()) if (a === null || p < a) a = p; return a; };

  // ---------------------------------------------------------------- order form
  const form = $('order-form');
  const fPrice = $('f-price'), fQty = $('f-qty'), fType = $('f-type'), fTif = $('f-tif');

  // What happened to the last order, right under the button that sent it.
  function setStatus(kind, text) {
    const el = $('order-status');
    el.dataset.kind = kind;
    el.textContent = text;
  }
  function showStatus() {
    const l = S.last;
    const what = `${l.side === 0 ? 'Buy' : 'Sell'}${l.id ? ` #${l.id}` : ''}`;
    const fills = l.filled ? `${fmtQty(l.filled)} filled at ${(l.value / l.filled / S.scale).toFixed(S.decimals)}${l.value % l.filled ? ' average' : ''}` : '';
    if (l.state === 'sent') setStatus('idle', `${what}: sending…`);
    else if (l.state === 'filled') setStatus('filled', `✓ ${what}: all ${fills}.`);
    else if (l.state === 'open') setStatus('open', `${what}: ${fills ? `${fills}, ` : ''}${fmtQty(l.open)} waiting at ${fmtPx(l.price)}. Amend or cancel it under My open orders.`);
    else if (l.reason === 0) setStatus('warn', `${what}: cancelled${fills ? ` after ${fills}` : ''}.`);
    else if (l.reason === 2) setStatus('warn', `${what}: not placed. FOK needs the full quantity available at once.`);
    else if (l.type === 1) setStatus('warn', `${what}: ${fills || 'nothing filled'}; not enough orders on the book for the rest.`);
    else setStatus('warn', `${what}: ${fills || 'nothing filled'}; the rest was cancelled because IOC orders never wait.`);
  }

  // Market orders can't be GTC. Remember the limit-order choice so that going
  // to Market and back doesn't leave limit orders on IOC.
  let limitTif = fTif.value;
  function setType(type) {
    fType.value = type;
    fTif.value = type === '1' && limitTif === '0' ? '1' : limitTif;
    updateForm();
  }

  function updateForm() {
    const market = fType.value === '1';
    fPrice.disabled = market;
    $('price-label').style.opacity = market ? 0.45 : 1;
    fTif.querySelector('option[value="0"]').disabled = market;
    const qty = parseInt(fQty.value, 10);
    const px = market ? 'MKT' : (fPrice.value ? Number(fPrice.value).toFixed(S.decimals) : '…');
    const sub = $('submit');
    sub.className = `submit ${S.side === 0 ? 'buy' : 'sell'}`;
    const tif = !market && fTif.value !== '0' ? ` ${TIF[Number(fTif.value)]}` : '';
    sub.textContent = `${S.side === 0 ? 'Buy' : 'Sell'} ${Number.isFinite(qty) ? fmtQty(qty) : '…'} @ ${px}${tif}`;
  }

  document.querySelectorAll('.side').forEach((btn) => btn.addEventListener('click', () => {
    S.side = Number(btn.dataset.side);
    document.querySelectorAll('.side').forEach((b) => {
      const on = b === btn;
      b.classList.toggle('active', on);
      b.setAttribute('aria-checked', String(on));
    });
    updateForm();
  }));
  [fPrice, fQty].forEach((el) => el.addEventListener('input', updateForm));
  fType.addEventListener('input', () => setType(fType.value));
  fTif.addEventListener('input', () => { limitTif = fTif.value; updateForm(); });
  document.querySelectorAll('[data-fill]').forEach((btn) => btn.addEventListener('click', () => {
    const b = bestBid(), a = bestAsk();
    const v = { bid: b, ask: a, mid: b && a ? Math.round((a + b) / 2) : (b || a) }[btn.dataset.fill];
    if (v) { fPrice.value = fmtPx(v); updateForm(); }
  }));
  document.querySelectorAll('[data-qty]').forEach((btn) => btn.addEventListener('click', () => {
    fQty.value = btn.dataset.qty; updateForm();
  }));
  document.querySelectorAll('[data-burst]').forEach((btn) => btn.addEventListener('click', () => burst(Number(btn.dataset.burst))));

  form.addEventListener('submit', (ev) => {
    ev.preventDefault();
    const type = Number(fType.value), tif = Number(fTif.value);
    const qty = Number(fQty.value);
    if (!Number.isInteger(qty) || qty <= 0 || qty > 0xFFFFFFFF) { setStatus('error', 'Quantity must be a whole number above zero.'); fQty.focus(); return; }
    let price = 0;
    if (type === 0) {
      const v = parseFloat(fPrice.value);
      if (!Number.isFinite(v)) { setStatus('error', 'Enter a price, or click one in the order book.'); fPrice.focus(); return; }
      price = Math.round(v * S.scale);
    }
    sendNewOrder(S.side, type, tif, price, qty);
  });

  $('cancel-all').addEventListener('click', () => sendCancels([...S.orders.keys()]));

  // ---------------------------------------------------------------- ladder
  function buildLadder(container) {
    const rows = [];
    for (let i = 0; i < LADDER_MAX; i++) {
      const row = document.createElement('div');
      row.className = 'lrow empty';
      row.innerHTML = '<div class="bar"></div><span class="px"></span><span class="sz"></span><span class="ct"></span><span class="mine"></span>';
      // Use the price that was under the cursor when the button went down: the
      // book may shift this row to another price before the click completes.
      let pressed = '';
      row.addEventListener('pointerdown', () => { pressed = row.dataset.price; });
      row.addEventListener('click', () => {
        if (!pressed) return;
        fPrice.value = fmtPx(Number(pressed));
        setType('0');
        fQty.focus({ preventScroll: true });
        fQty.select();
      });
      container.appendChild(row);
      rows.push({ row, bar: row.children[0], px: row.children[1], sz: row.children[2], ct: row.children[3], mine: row.children[4] });
    }
    return rows;
  }
  const askRows = buildLadder($('asks'));
  const bidRows = buildLadder($('bids'));

  // Show as many levels as fit, so both sides of the book are visible at once.
  let depth = LADDER_MAX;
  function fitLadder() {
    const top = $('asks').getBoundingClientRect().top + window.scrollY;
    const rowHeight = 24, spreadRow = 50, margin = 16;
    const fits = Math.floor((window.innerHeight - top - spreadRow - margin) / 2 / rowHeight);
    depth = Math.max(LADDER_MIN, Math.min(LADDER_MAX, fits));
    for (const rows of [askRows, bidRows]) rows.forEach((r, i) => { r.row.hidden = i >= depth; });
    S.dirty.ladder = true;
  }
  window.addEventListener('resize', fitLadder);
  new ResizeObserver(fitLadder).observe(document.querySelector('.topbar'));  // its height moves the ladder

  function renderLadder() {
    const asks = [...S.asks.keys()].sort((a, b) => a - b).slice(0, depth);
    const bids = [...S.bids.keys()].sort((a, b) => b - a).slice(0, depth);
    let max = 1;
    for (const p of asks) max = Math.max(max, S.asks.get(p).qty);
    for (const p of bids) max = Math.max(max, S.bids.get(p).qty);

    const mine = new Map();
    for (const o of S.orders.values()) {
      if (o.type !== 0) continue;
      const k = `${o.side}:${o.price}`;
      mine.set(k, (mine.get(k) || 0) + o.qty);
    }

    const paint = (r, side, price, lvl) => {
      if (price === undefined) {
        r.row.className = 'lrow empty';
        r.row.dataset.price = '';
        r.px.textContent = '—'; r.sz.textContent = ''; r.ct.textContent = ''; r.mine.textContent = '';
        r.bar.style.width = '0';
        r.row.title = '';
        return;
      }
      const key = `${side}:${price}`;
      const my = mine.get(key) || 0;
      r.row.className = `lrow${my ? ' has-mine' : ''}`;
      r.row.dataset.price = price;
      r.px.textContent = fmtPx(price);
      r.sz.textContent = fmtQty(lvl.qty);
      r.ct.textContent = lvl.count;
      r.mine.textContent = my ? fmtQty(my) : '';
      r.bar.style.width = `${Math.max(2, (lvl.qty / max) * 100)}%`;
      r.row.title = `${side ? 'Ask' : 'Bid'} ${fmtPx(price)}: ${fmtQty(lvl.qty)} across ${lvl.count} order(s)${my ? ` · yours ${fmtQty(my)}` : ''}`;
    };
    // Asks: farthest at the top, best ask adjacent to the spread row.
    for (let i = 0; i < depth; i++) {
      const p = asks[depth - 1 - i];
      paint(askRows[i], 1, p, p === undefined ? null : S.asks.get(p));
    }
    for (let i = 0; i < depth; i++) {
      const p = bids[i];
      paint(bidRows[i], 0, p, p === undefined ? null : S.bids.get(p));
    }
    const b = bids[0], a = asks[0];
    $('spread-text').textContent = b !== undefined && a !== undefined
      ? `spread ${fmtPx(a - b)} (${a - b} tick${a - b === 1 ? '' : 's'})` : 'one-sided book';
    $('book-meta').textContent = `${S.bids.size} bid · ${S.asks.size} ask levels`;
  }

  // ------------------------------------------------------------------ KPIs
  function renderKpis() {
    const b = bestBid(), a = bestAsk();
    $('k-bid').textContent = b !== null ? fmtPx(b) : '—';
    $('k-ask').textContent = a !== null ? fmtPx(a) : '—';
    $('k-spread').textContent = b !== null && a !== null ? fmtPx(a - b) : '—';
    const last = S.trades[S.trades.length - 1];
    $('k-last').textContent = last ? fmtPx(last.price) : '—';
    const st = S.stats;
    $('k-lat').textContent = st ? `${fmtQty(st.p50)} / ${fmtQty(st.p99)} ns` : '—';
    $('k-ops').textContent = st ? fmtQty(st.ops) : '—';
    $('k-rtt').textContent = S.rtt !== null ? `${S.rtt.toFixed(2)} ms` : '—';
    $('k-feed').textContent = `${fmtQty(S.feed.rateMsgs)} msg/s · ${(S.feed.rateBytes / 1024).toFixed(1)} KB/s`;
  }

  // ------------------------------------------------------------------ tape
  function renderTape() {
    const rows = [];
    const n = Math.min(80, S.trades.length);
    for (let i = S.trades.length - 1; i >= S.trades.length - n; i--) {
      const t = S.trades[i];
      const side = t.side === 0 ? 'buy' : 'sell';
      rows.push(`<div class="trow"><span class="time">${fmtTime(t.ts)}</span>` +
        `<span>${fmtPx(t.price)}</span><span>${fmtQty(t.qty)}</span>` +
        `<span><span class="side-label ${side}">${SIDE[t.side]}</span></span></div>`);
    }
    $('tape').innerHTML = rows.join('');
  }

  // ---------------------------------------------------------------- orders
  const orderRows = new Map();
  function makeOrderRow(o) {
    const tr = document.createElement('tr');
    tr.innerHTML =
      `<td>#${o.id}</td><td><span class="side-label ${o.side === 0 ? 'buy' : 'sell'}">${SIDE[o.side]}</span></td>` +
      '<td class="r px"></td><td class="r open"></td><td class="r filled"></td>' +
      `<td>${TIF[o.tif]}</td>` +
      '<td><div class="amend"><input class="p" type="number" step="0.01" aria-label="New price">' +
      '<input class="q" type="number" step="1" min="1" aria-label="New quantity">' +
      '<button type="button" class="amend-btn">Amend</button></div></td>' +
      '<td><button type="button" class="cancel-btn">Cancel</button></td>';
    const p = tr.querySelector('input.p'), q = tr.querySelector('input.q');
    const amend = () => {
      const cur = S.orders.get(o.id);
      if (!cur) return;
      const np = p.value ? Math.round(parseFloat(p.value) * S.scale) : cur.price;
      const nq = q.value ? Number(q.value) : cur.qty;
      if (!Number.isFinite(np) || !Number.isInteger(nq) || nq <= 0) { log('reject', 'Amend needs a valid price and a positive whole quantity.'); return; }
      sendReplace(o.id, np, nq);
      p.value = ''; q.value = '';
    };
    tr.querySelector('.amend-btn').addEventListener('click', amend);
    [p, q].forEach((el) => el.addEventListener('keydown', (e) => { if (e.key === 'Enter') amend(); }));
    tr.querySelector('.cancel-btn').addEventListener('click', () => sendCancels([o.id]));
    return tr;
  }

  function renderOrders() {
    const body = $('orders-body');
    for (const [id, tr] of orderRows) {
      if (!S.orders.has(id)) { tr.remove(); orderRows.delete(id); }
    }
    const fresh = [...S.orders.values()].filter((o) => !orderRows.has(o.id)).sort((a, b) => a.id - b.id);
    for (const o of fresh) { const tr = makeOrderRow(o); orderRows.set(o.id, tr); body.prepend(tr); }
    for (const o of S.orders.values()) {
      const tr = orderRows.get(o.id);
      tr.querySelector('.px').textContent = o.type === 1 ? 'MKT' : fmtPx(o.price);
      tr.querySelector('.open').textContent = fmtQty(o.qty);
      tr.querySelector('.filled').textContent = fmtQty(o.filled);
      tr.querySelector('input.p').placeholder = fmtPx(o.price);
      tr.querySelector('input.q').placeholder = o.qty;
      if (o.flash) { tr.classList.remove('flash'); void tr.offsetWidth; tr.classList.add('flash'); o.flash = false; }
    }
    $('orders-count').textContent = S.orders.size;
    $('orders-empty').hidden = S.orders.size > 0;
  }

  // ------------------------------------------------------------------ log
  function log(kind, text) {
    const li = document.createElement('li');
    const label = { ack: 'ACK', fill: 'FILL', cancel: 'CANCEL', reject: 'REJECT', info: 'INFO' }[kind];
    li.innerHTML = `<span class="time">${fmtTime(Date.now())}</span><span class="kind ${kind}">${label}</span><span>${esc(text)}</span>`;
    const ol = $('log');
    ol.prepend(li);
    while (ol.children.length > 150) ol.lastChild.remove();
  }

  // ----------------------------------------------------------------- chart
  const canvas = $('chart');
  const ctx = canvas.getContext('2d');
  const tip = $('chart-tip');
  const css = getComputedStyle(document.documentElement);
  const C = {
    line: css.getPropertyValue('--line').trim(),
    grid: '#2a2a2a',
    axis: css.getPropertyValue('--text-muted').trim(),
    text: css.getPropertyValue('--text-secondary').trim(),
    surface: css.getPropertyValue('--surface-1').trim(),
    label: css.getPropertyValue('--surface-3').trim(),
  };
  let hoverX = null, hoverMoved = false;
  let geom = null;

  function resizeCanvas() {
    const dpr = window.devicePixelRatio || 1;
    const r = canvas.getBoundingClientRect();
    canvas.width = Math.max(1, Math.round(r.width * dpr));
    canvas.height = Math.max(1, Math.round(r.height * dpr));
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    S.dirty.chart = true;
  }
  new ResizeObserver(resizeCanvas).observe(canvas);

  function niceStep(range, target) {
    const raw = range / target;
    const mag = 10 ** Math.floor(Math.log10(raw));
    const n = raw / mag;
    return (n < 1.5 ? 1 : n < 3 ? 2 : n < 7 ? 5 : 10) * mag;
  }

  function renderChart() {
    const W = canvas.clientWidth, H = canvas.clientHeight;
    ctx.clearRect(0, 0, W, H);
    const now = Date.now();
    const t1 = now, t0 = now - CHART_WINDOW_MS;
    const pts = S.trades.filter((t) => t.ts >= t0);
    const before = S.trades.filter((t) => t.ts < t0).pop();  // carries the price into the window
    const series = before ? [{ ...before, ts: t0 }, ...pts] : pts;
    $('chart-meta').textContent = `${pts.length} trades · last ${CHART_WINDOW_MS / 60000} min`;

    const L = 8, R = 64, Tm = 10, B = 22;
    const pw = W - L - R, ph = H - Tm - B;
    if (!series.length || pw <= 0 || ph <= 0) {
      ctx.fillStyle = C.axis; ctx.font = '12px system-ui'; ctx.textAlign = 'center';
      ctx.fillText('Waiting for trades…', W / 2, H / 2);
      geom = null;
      return;
    }
    let lo = Infinity, hi = -Infinity;
    for (const p of series) { lo = Math.min(lo, p.price); hi = Math.max(hi, p.price); }
    const minSpan = 8;  // ticks
    if (hi - lo < minSpan) { const m = (hi + lo) / 2; lo = m - minSpan / 2; hi = m + minSpan / 2; }
    const padY = (hi - lo) * 0.12; lo -= padY; hi += padY;
    const x = (t) => L + ((t - t0) / (t1 - t0)) * pw;
    const y = (p) => Tm + (1 - (p - lo) / (hi - lo)) * ph;

    // recessive grid + price axis
    ctx.font = '11px ui-monospace, Consolas, monospace';
    ctx.textAlign = 'left'; ctx.textBaseline = 'middle';
    const step = Math.max(1, niceStep(hi - lo, 4));
    for (let v = Math.ceil(lo / step) * step; v <= hi; v += step) {
      const yy = Math.round(y(v)) + 0.5;
      ctx.strokeStyle = C.grid; ctx.lineWidth = 1;
      ctx.beginPath(); ctx.moveTo(L, yy); ctx.lineTo(L + pw, yy); ctx.stroke();
      ctx.fillStyle = C.axis; ctx.fillText(fmtPx(v), L + pw + 8, yy);
    }
    // time axis
    ctx.textAlign = 'center'; ctx.textBaseline = 'top';
    for (let k = 0; k <= 4; k++) {
      const t = t0 + (k / 4) * (t1 - t0);
      ctx.fillStyle = C.axis;
      ctx.fillText(k === 4 ? 'now' : `-${Math.round((t1 - t) / 1000)}s`, Math.min(L + pw - 12, Math.max(L + 12, x(t))), H - B + 6);
    }

    // last-trade price as a step line (price holds until the next trade)
    ctx.strokeStyle = C.line; ctx.lineWidth = 2; ctx.lineJoin = 'round';
    ctx.beginPath();
    series.forEach((p, i) => {
      const xx = x(p.ts), yy = y(p.price);
      if (i === 0) ctx.moveTo(xx, yy);
      else { ctx.lineTo(xx, y(series[i - 1].price)); ctx.lineTo(xx, yy); }
    });
    const last = series[series.length - 1];
    ctx.lineTo(x(t1), y(last.price));
    ctx.stroke();

    // last price marker + axis label
    const ly = y(last.price);
    ctx.fillStyle = C.line;
    ctx.beginPath(); ctx.arc(x(t1), ly, 4, 0, Math.PI * 2); ctx.fill();
    ctx.strokeStyle = C.surface; ctx.lineWidth = 2; ctx.stroke();
    ctx.fillStyle = C.label;
    ctx.beginPath(); ctx.roundRect(L + pw + 4, ly - 9, R - 6, 18, 4); ctx.fill();
    ctx.fillStyle = '#efefef'; ctx.textAlign = 'left'; ctx.textBaseline = 'middle';
    ctx.fillText(fmtPx(last.price), L + pw + 8, ly);

    geom = { x, y, t0, t1, L, pw, series };

    // hover: crosshair + nearest trade at or before the cursor time
    if (hoverX !== null && hoverX >= L && hoverX <= L + pw) {
      const t = t0 + ((hoverX - L) / pw) * (t1 - t0);
      let lo2 = 0, hi2 = series.length - 1, idx = -1;
      while (lo2 <= hi2) { const m = (lo2 + hi2) >> 1; if (series[m].ts <= t) { idx = m; lo2 = m + 1; } else hi2 = m - 1; }
      if (idx >= 0) {
        const p = series[idx];
        ctx.strokeStyle = '#555'; ctx.lineWidth = 1;
        ctx.beginPath(); ctx.moveTo(Math.round(hoverX) + 0.5, Tm); ctx.lineTo(Math.round(hoverX) + 0.5, Tm + ph); ctx.stroke();
        ctx.fillStyle = C.line;
        ctx.beginPath(); ctx.arc(hoverX, y(p.price), 4.5, 0, Math.PI * 2); ctx.fill();
        ctx.strokeStyle = C.surface; ctx.lineWidth = 2; ctx.stroke();
        const real = before && idx === 0 ? before : p;  // series[0] may be the carried-in copy
        tip.hidden = false;
        tip.innerHTML = `<div class="t">${fmtTime(real.ts, true)}</div><div>${fmtPx(p.price)} · ${fmtQty(real.qty)} · ${SIDE[real.side]} aggressor</div>`;
        const tw = tip.offsetWidth;
        const left = hoverX + 14 + tw > W ? hoverX - 14 - tw : hoverX + 14;
        tip.style.left = `${left}px`;
        tip.style.top = `${Math.max(0, Math.min(H - tip.offsetHeight, y(p.price) - 40))}px`;
      }
    } else {
      tip.hidden = true;
    }
  }

  canvas.addEventListener('pointermove', (e) => { hoverX = e.offsetX; S.dirty.chart = hoverMoved = true; });
  canvas.addEventListener('pointerleave', () => { hoverX = null; S.dirty.chart = hoverMoved = true; });

  // ------------------------------------------------------------ main loop
  // Market data is drawn at most 10 times a second: faster is unreadable and
  // keeps the page busier than it needs to be.
  // Your own orders and the chart cursor are drawn straight away.
  const MARKET_PAINT_MS = 100;
  let lastMarketPaint = 0;
  function frame(now) {
    if (S.dirty.orders) { S.dirty.orders = false; renderOrders(); }
    if (now - lastMarketPaint >= MARKET_PAINT_MS) {
      lastMarketPaint = now;
      if (S.dirty.ladder) { S.dirty.ladder = false; renderLadder(); }
      if (S.dirty.kpi) { S.dirty.kpi = false; renderKpis(); }
      if (S.dirty.tape) { S.dirty.tape = false; renderTape(); }
      if (S.dirty.chart) { S.dirty.chart = false; renderChart(); }
    } else if (hoverMoved) {
      S.dirty.chart = false;
      renderChart();
    }
    hoverMoved = false;
    requestAnimationFrame(frame);
  }

  let lastMsgs = 0, lastBytes = 0;
  setInterval(() => {
    S.feed.rateMsgs = S.feed.msgs - lastMsgs; lastMsgs = S.feed.msgs;
    S.feed.rateBytes = S.feed.bytes - lastBytes; lastBytes = S.feed.bytes;
    S.dirty.kpi = true;
  }, 1000);
  setInterval(() => { S.dirty.chart = true; }, 500);  // slide the time window

  setType(fType.value);
  fitLadder();
  renderOrders();
  connect();
  requestAnimationFrame(frame);
})();
