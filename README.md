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
build.bat            :: builds the server, tests and benchmarks into build\
build.bat test       :: unit + property tests
build.bat bench      :: engine vs simpler order book designs
build.bat codec      :: binary protocol vs JSON (server and browser side)
build.bat rtt        :: order round trip over TCP, blocking vs busy polling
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

Server options: `--port 8080`, `--host 127.0.0.1`, `--web <dir>`, `--no-sim`, `--sim-rate 40`,
`--busy-poll` (lower latency, uses a full CPU core; see [Results](#round-trip-latency-and-busy-polling)).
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

The same order as JSON averages 94 bytes; here it is 32, and the server decodes it 5–40x
faster ([measured below](#binary-protocol-vs-json)). The server collects all output for a client during one loop iteration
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

## Results

Measured on a dual-core laptop (Intel i3-10110U, Windows 11, MSVC 19.44 `/O2 /GL`) with no
core pinning or other tuning. Expect absolute numbers to move by 20–30% between runs on a
machine like this; the ratios are steadier because competing designs take turns.

### Engine vs simpler designs

`build.bat bench`: 2M operations (58% new, 36% cancel, 6% replace) against a book of up to
~25k resting orders. Every design replays the same orders, and the benchmark fails unless
all of them produce identical trades.

| Design | M ops/s | p50 | p99 | Heap allocs/op | Engine is |
|---|---|---|---|---|---|
| **This engine** | **17.4** | **28 ns** | **200 ns** | **0** | |
| `std::map` levels, pooled intrusive orders | 6.9 | 125 ns | 473 ns | 0.5 | **2.4x** faster |
| `std::map` of `std::list`, iterator index | 4.6 | 201 ns | 668 ns | 1.0 | **3.6x** |
| `std::map` of `std::list`, cancel scans the level | 0.83 | 316 ns | 7.8 µs | 1.0 | 21x |
| Unsorted vector, scans everything (first 200k ops) | 0.12 | 6.0 µs | 40 µs | 0 | ~180x |

- The first two baselines are the meaningful ones; the last two show what poor cancel and
  best-price handling cost. The baselines skip the validation, ownership checks and event
  callbacks that the engine performs.
- On a **tiny book** (about 6 price levels, under 100 orders) a tree is shallow and
  everything fits in cache, so the lead shrinks to **1.4x** and **1.9x**.
- Pre-sizing matters. These figures use `expected_orders = 65,536`, like the server. Sized
  for 1M orders, the same engine does 9.8 M ops/s, because the larger id index no longer
  fits in cache.

### Binary protocol vs JSON

`build.bat codec`. "Hand-written" JSON is tailored to these messages and never allocates;
"generic" builds a tree of values first, like a general-purpose library. No third-party JSON
library was measured.

| Server (C++) | Binary | JSON, hand-written | JSON, generic |
|---|---|---|---|
| Decode a new order | 32 B, 28 ns | 94 B, 136 ns (5x) | 1,159 ns (42x), 8 allocs |
| Encode a trade | 40 B, 12 ns | 91 B, 120 ns (10x) | 975 ns (81x), 11 allocs |
| Encode a level update | 32 B, 9.5 ns | 65 B, 77 ns (8x) | 788 ns (83x), 9 allocs |

| Browser (JavaScript, V8) | Binary | `JSON.parse` / `stringify` |
|---|---|---|
| Decode trades, 1 / 100 per frame | 214 / 118 ns | 910 / 535 ns (4.2x / 4.5x) |
| Decode level updates, 1 / 100 per frame | 168 / 61 ns | 588 / 406 ns (3.5x / 6.7x) |
| Encode one order | 530 ns | 452 ns (0.9x) |

Binary does **not** speed up encoding a single order in the browser, most likely because
allocating an `ArrayBuffer` and converting to `BigInt` costs as much as V8's native `JSON.stringify`. That
happens once per click; decoding market data happens constantly.

### Round-trip latency and busy polling

`build.bat rtt`: one client sends an order over loopback TCP and waits for the reply, so this
includes both network stacks, the event loop, decoding, matching and encoding (no browser).

| Server mode | p50 | p99 | p99.9 | CPU when idle |
|---|---|---|---|---|
| Blocking (default) | 40 µs | 68–73 µs | 102–125 µs | ~0% |
| `--busy-poll` | **30 µs** | 58–71 µs | 97–158 µs | one full core |

By default the server sleeps in `poll()` and the OS wakes it when data arrives. With
`--busy-poll` it never sleeps, which saves about 10 µs per round trip. It does not reliably
improve the tail here: both modes saw occasional multi-millisecond stalls, as expected on an
untuned desktop OS with two cores. Matching is only a few percent of the round trip, even with cold caches.

In the UI, "Engine p50/p99" reads around 1–2 µs when idle at 40 orders/s, because each command
starts with cold caches. Under the 10,000-order load test it falls to ~60 ns p50.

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
  FOK kill, cancel-on-disconnect, and the snapshot sent to a late joiner. Extra arguments go
  to the server: `node tests\e2e_ws.mjs build\lob_server.exe --busy-poll`.

## Layout

```
include/lob/   engine (header-only): types, order_book, intrusive_list, object_pool,
               flat_map, level_bitmap, tsc_clock
server/        main.cpp (event loop, HTTP/WS, fan-out), protocol, websocket, net,
               event_queue, simulator
web/           index.html, style.css, app.js (no frameworks)
tests/         test_main.cpp, test_protocol.cpp, reference_book.hpp, alloc_counter.hpp,
               e2e_ws.mjs
bench/         bench_main.cpp + baselines.hpp (engine), codec_bench.cpp/.mjs + json_codec.hpp
               (binary vs JSON), rtt_bench.cpp + rtt.mjs (round trip)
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
