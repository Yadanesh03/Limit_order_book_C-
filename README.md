# Limit Order Book & Matching Engine (C++20)

A single-threaded limit order book and matching engine with **strict price-time priority**,
plus a real-time browser trading UI connected over **binary WebSockets**. No third-party
dependencies: the WebSocket server (RFC 6455, SHA-1, base64), test harness and benchmark
are all in this repo.

```
 browser (web/)                          lob_server (server/)                    engine (include/lob/)
 ┌───────────────────┐  binary WS frames ┌──────────────────────────────┐        ┌───────────────────────┐
 │ order entry       │ ───────────────▶  │ poll() loop · HTTP + WS      │ submit │ OrderBook<Listener>   │
 │ depth ladder      │                   │ decode → gateway (timed) ────┼──────▶ │  tick-indexed levels  │
 │ trades · chart    │ ◀───────────────  │ EventQueue → per-client      │ events │  intrusive FIFOs      │
 │ my orders (amend) │  batched msgs     │   batches → 1 frame / tick   │ ◀───── │  id index · pool      │
 └───────────────────┘                   │ market simulator (optional)  │        └───────────────────────┘
                                         └──────────────────────────────┘
```

## Quick start (Windows, MSVC)

```bat
build.bat            :: builds build\lob_server.exe, lob_tests.exe, lob_bench.exe
build.bat test       :: unit + property tests
build.bat bench      :: throughput / latency benchmark
build\lob_server.exe :: then open http://localhost:8080
node tests\e2e_ws.mjs   :: end-to-end WebSocket test (Node 22+; starts its own server)
```

`build.bat` finds Visual Studio 2022 through `vswhere`, so it works from a plain terminal.

**Linux / macOS** (CMake ≥ 3.20, GCC ≥ 11 / Clang ≥ 14):

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
ctest --test-dir build --output-on-failure
./build/lob_server
```

Server options: `--port 8080`, `--host 127.0.0.1`, `--web <dir>`, `--no-sim`, `--sim-rate 40`.
It binds to localhost by default.

## The engine (`include/lob/`)

| Piece | File | What it does |
|---|---|---|
| Price levels | `order_book.hpp` | One flat `PriceLevel` array per side, indexed by `price - min_price`. Finding a level is a subtraction, not a tree lookup. |
| Time priority | `intrusive_list.hpp` | Each level is an **intrusive doubly-linked FIFO**: the links live inside `Order`, so append/unlink are O(1) and never allocate. |
| Best-price search | `level_bitmap.hpp` | Two-level occupancy bitmap. When the best level empties, the next one is found with `countr_zero`/`countl_zero` over a summary word, not a tick-by-tick scan. |
| O(1) lookup / cancel | `flat_map.hpp` | Open-addressing `OrderId → Order*` hash map (Fibonacci hashing, linear probing, backward-shift deletion, so no tombstones). Each order has a **back-pointer to its level**, so cancel = hash lookup + list unlink. |
| No hot-path `malloc` | `object_pool.hpp` | Slab pool with an intrusive free list, sized up front. An incoming order matches **on the stack** and only takes a pool slot if a remainder rests. |

**Order types**: limit (GTC / IOC / FOK), market (sweeps until filled; the remainder is
cancelled and never rests), cancel, and cancel/replace.

**Replace semantics** (standard exchange behaviour):
- Same price with quantity reduced or unchanged: amended in place, **keeps queue position**.
- Price change or quantity increase: **loses priority**. It goes to the back of the queue
  (or re-matches if the new price crosses) and keeps the same order id.

Trades always print at the **resting (maker) order's price**. Cancel and replace check
ownership. `cancel_all(owner)` provides cancel-on-disconnect.

The engine reports every state change to a `Listener` through static polymorphism
(`BookListener` concept): `on_accept`, `on_reject`, `on_trade`, `on_cancel`, `on_replace`,
and `on_level` (aggregated depth deltas for market data). With `NullListener` the callbacks
compile away.

## Wire protocol (`server/protocol.hpp`, mirrored in `web/app.js`)

Each WebSocket binary frame carries one or more back-to-back messages:
`u8 type | u8 reserved | u16 length | fixed little-endian fields`. Prices are integer ticks (`i64`).

| Dir | Type | Size | Purpose |
|---|---|---|---|
| C→S | `0x01` NEW_ORDER | 32 B | side, type, TIF, qty, price, client tag |
| C→S | `0x02` CANCEL | 16 B | order id |
| C→S | `0x03` REPLACE | 32 B | order id, new price, new qty |
| C→S | `0x04` SNAPSHOT_REQ | 8 B | resend full depth |
| S→C | `0x10` HELLO | 32 B | session id, price range, decimals |
| S→C | `0x11` ACK / `0x12` REJECT | 40 / 24 B | private to the order's owner, echoes the client tag |
| S→C | `0x13` FILL / `0x14` CANCELLED / `0x15` REPLACED | 40 / 24 / 32 B | private execution reports (maker/taker flag, leaves qty) |
| S→C | `0x20` TRADE / `0x21` LEVEL | 40 / 32 B | public trades and per-level depth deltas |
| S→C | `0x22` SNAPSHOT | 16 + 24·n B | full depth of one side, sent on connect |
| S→C | `0x23` STATS | 56 B | engine latency p50/p99, throughput, counters (1 Hz) |

A JSON order message would be ~120 bytes. Here it is 32 bytes and decodes with a few
`DataView` reads. The server collects all output for a client during one loop iteration
into **one frame**, so a 10,000-order burst from the UI is one frame in and a few frames out.

## Server (`server/`)

- A single-threaded `poll()` / `WSAPoll()` event loop. The book has exactly one writer, so
  there are no locks.
- Engine callbacks only append to a pre-reserved `EventQueue`. Encoding and network fan-out
  happen after the engine call returns, so the matching path never touches a socket.
- Serves the static UI and upgrades `/ws`. It rejects cross-origin upgrades (`Origin` must
  match `Host`), path traversal, oversized frames, unmasked client frames and slow consumers
  (more than 32 MB backlog).
- **Market simulator** (on by default): a random-walk fair value pulled toward the mid. It
  posts and cancels quotes and sometimes crosses the spread. It goes through the same
  gateway as browser clients, so user orders really move the market.

## Results (this machine: MSVC 19.44, `/O2 /GL`, Windows 11)

`build.bat bench`: a 5M-op stream (59% new, 36% cancel, 6% replace) with ~25k resting
orders. Cancels and replaces target live orders.

```
[engine] throughput          8.95 M ops/s   (111.8 ns/op avg)
[engine] heap allocs            0   (pool growths 0)
[engine] latency (ns)    p50 31   p90 106   p99 255   p99.9 550
[naive reference book: std::map + std::list, linear cancel]  0.77 M ops/s  (engine 11.6x)
[cross-check] trades over prefix: engine 179554, reference 179554  (match)
```

The baseline is the deliberately simple test oracle, not a tuned `std::map` book.
The max latency (not shown) is dominated by OS scheduling noise.

In the live server, the UI's "Engine p50/p99" reads around 1–2 µs when idle at 40 orders/s,
because every command starts with cold caches after the loop sleeps in `poll()`. Under the
10,000-order load test it falls to **~60 ns p50**. The browser load test acknowledged
10,000 orders, sent in one 320 KB frame, in ~250 ms round trip, mostly browser-side
processing.

## Tests

- **`lob_tests`** (29 tests):
  - price/time priority, partial fills, market sweeps, IOC/FOK, cancel from the middle of a
    queue, replace priority rules, ownership, validation, depth iteration
  - SHA-1/base64/RFC 6455 vectors, frame codec, protocol round trips
  - **Differential test**: 80k random operations (4 seeds) run against a naive
    `std::map`/`std::list` reference book, comparing every trade and the full depth, plus
    an exhaustive `check_invariants()` covering back-pointers, FIFO order, level totals,
    bitmap, best price, index and pool accounting.
  - **Allocation test**: global `operator new` is replaced with a counter, and 500k mixed
    operations after warm-up must perform **0 heap allocations**.
- **`tests/e2e_ws.mjs`** (21 checks): starts the real server and covers static serving,
  traversal refusal, the 403 on a foreign Origin, the 101 handshake, maker/taker fills
  across two sessions, NotOwner rejects, amend and cancel, batched frames, market sweeps,
  FOK kill, cancel-on-disconnect, and the snapshot sent to a late joiner.

## Layout

```
include/lob/   engine (header-only): types, order_book, intrusive_list, object_pool,
               flat_map, level_bitmap, tsc_clock
server/        main.cpp (event loop, HTTP/WS, fan-out), protocol, websocket, net,
               event_queue, simulator
web/           index.html, style.css, app.js (no frameworks)
tests/         test_main.cpp, test_protocol.cpp, reference_book.hpp, alloc_counter.hpp,
               e2e_ws.mjs
bench/         bench_main.cpp
```

## Design notes and limits

- The price range is fixed when the book is built (default 0.01–2000.00 with a 0.01 tick).
  Level arrays cost about 32 B per tick per side, so 200k ticks is about 13 MB. Very wide
  instruments would need a sparse or windowed level array.
- One instrument and one engine thread. Scaling out would mean one book per symbol, sharded
  across threads.
- No self-trade prevention, persistence or auth. Sessions are anonymous and end when the
  socket closes; their resting orders are cancelled.
- Plain `ws://` only. Put a TLS-terminating proxy in front for remote use.
- UI colours: bids/buy are blue and asks/sell are orange. This pair passes colour-vision-
  deficiency checks; red/green does not. Side is also shown by position and text labels.
