# Architecture

This document explains how the system is built and why. It covers the
design decisions, what determinism means here and how it is kept, how the
gateway recovers from a crash, and which threads exist. For the wire format
see [PROTOCOL.md](PROTOCOL.md); for usage and benchmarks see the
[README](../README.md).

## Contents

1. [The system](#1-the-system)
2. [Principles](#2-principles)
3. [The matching engine](#3-the-matching-engine)
4. [Determinism](#4-determinism)
5. [Recovery](#5-recovery)
6. [Threading](#6-threading)
7. [The gateway](#7-the-gateway)
8. [Security model](#8-security-model)
9. [How it is verified](#9-how-it-is-verified)
10. [Code map](#10-code-map)

---

## 1. The system

```
  trading clients                                   market data receivers
  (C++ Client, Python                               (dashboard, MarketDataReceiver,
   OrderEntryClient, bots)                           any UDP/multicast listener)
        │  TCP, binary protocol                              ▲
        ▼                                                    │ UDP datagrams
  ┌──────────────────────────── lob_gateway (one thread) ───┴─────────────┐
  │                                                                       │
  │  poll() loop ─► session ─► logon / role ─► rate limit ─► risk checks  │
  │                                                     │                 │
  │                                                     ▼                 │
  │               journal (write-ahead) ◄── OrderEvent ─┘                 │
  │                                            │                          │
  │                                            ▼                          │
  │                                     MatchingEngine                    │
  │                                    symbol → OrderBook                 │
  │                                            │ MatchResult              │
  │                       ┌────────────────────┴──────────────┐           │
  │                       ▼                                   ▼           │
  │       execution reports to the                market data packets     │
  │       sessions involved (TCP)                 (trades, TOB, status)   │
  └───────────────────────────────────────────────────────────────────────┘
```

The repository builds one library and several programs around it:

| Component | What it is |
|---|---|
| `lob::core` | The matching engine: `OrderBook`, `MatchingEngine`, the journal, snapshots and recovery, the threaded `Pipeline`, the CSV codec |
| `lob::net` | The gateway, the binary protocol codec, authentication, risk and rate limits, a C++ client (POSIX only) |
| `lob_gateway` | The network server: order entry over TCP, market data over UDP |
| `lob_main` | Replays a CSV of order events and writes trades and top-of-book CSVs |
| `lob_bench`, `lob_pipeline_bench`, `lob_gateway_bench` | Benchmarks of the engine, the threaded pipeline and the gateway |
| `python/lobclient` | Python client, live web dashboard and demo trading bots (standard library only) |

The engine knows nothing about networks, files or threads. The gateway and
the pipeline are two different ways of driving it: the gateway processes
one stream of client requests on one thread, and the pipeline spreads
symbols over several engine threads.

## 2. Principles

**The engine is a deterministic state machine.** Its only input is a stream
of `OrderEvent`s and its only output is what each event returns. It never
reads a clock, draws a random number, starts a thread or depends on the
iteration order of a hash table. The same events therefore always produce
the same trades, byte for byte. That makes it testable against a reference
model, replayable from a journal, and shardable without changing results.

**Everything that changes state is an event.** Orders, cancels and
replaces are events. So are GTD expiries (`EXPIRE`) and halts (`HALT` and
`RESUME`). As a result, the journal is a complete history and replaying it
rebuilds the exact state, including which symbols are halted.

**One writer per book.** A book is only ever touched by one thread, so the
matching path has no locks, atomics or contention. Throughput scales by
giving different symbols to different threads, as exchanges do, rather than
by making one book concurrent.

**No allocation on the hot path.** Orders, price levels and icebergs come
from pools. The id map is open-addressing. Trades go into a buffer each book
reuses. Once the pools are warm, processing an event calls no allocator.

**Strict at every edge.** Input is either valid or rejected with a reason;
nothing is silently repaired:
- Prices are integers (ticks of 0.01) everywhere, so there is no floating
  point anywhere in matching.
- The CSV parser rejects sub-tick prices rather than rounding them.
- The binary decoders accept only the canonical encoding of a valid message.
- Every rejected order carries one of 18 reasons.

## 3. The matching engine

`MatchingEngine` maps each symbol to its `OrderBook` and keeps a one-entry
cache of the last book used. A book holds two price ladders (bids and asks),
two stop ladders, and an id map:

| Component | Choice | Reason |
|---|---|---|
| Order | `OrderNode`, exactly 64 bytes (one cache line), from an `ObjectPool` | No allocator calls; LIFO reuse keeps memory cache-hot |
| Queue at a price | Intrusive doubly linked FIFO | O(1) cancel from a pointer: no search, no shifting |
| Level aggregates | `total_qty` and `order_count` kept as orders come and go | Top-of-book quantity is O(1) |
| Price levels | Sorted contiguous array of `{price, level*}`, best at the back | Activity clusters at the inside: the best level is `back()`, and inserting near the top moves a few 16-byte entries |
| Level lookup | Linear probe of the 8 levels nearest the top, then binary search | Near-touch prices resolve in a few predictable compares |
| Id → order | Open-addressing hash map, load ≤ 50%, backward-shift deletion | One or two adjacent slots per lookup, and no tombstones, so constant add/cancel churn cannot degrade it |
| Symbol | Fixed 16 bytes, compared as two 64-bit words | Events, trades and updates are trivially copyable |

The cost of each operation, where L is the number of price levels on a
side and k the distance of the touched level from the top:

| Operation | Cost |
|---|---|
| Add a passive order at an existing level | O(1) expected |
| Add an order that opens a new level | O(k + log L) |
| Cancel, or replace with a lower quantity | O(1) expected; O(k + log L) if a level empties |
| Aggressive order | O(number of fills), plus O(1) per emptied level |
| Best bid/ask, price and quantity | O(1) |

On top of price-time matching the book implements:
- order types: limit, market, stop-market and stop-limit;
- time in force: GTC, IOC, FOK, post-only and GTD;
- replace that keeps queue priority when the price is unchanged and the
  quantity doesn't increase;
- iceberg orders;
- self-trade prevention, in three modes, by participant;
- per-instrument rules: tick size, lot size and minimum/maximum quantity,
  a price band for aggressive orders, market-order protection, and a
  circuit breaker that halts the book.

Each `MatchResult` reports the trades, the cancels caused by expiry and
self-trade prevention, and whether the top of book or the trading status
changed. Market data is derived from that alone.

## 4. Determinism

The guarantee: **the same sequence of events produces the same results**,
on any platform and compiler, for each book and for the engine as a whole.

How it is kept:

| Source of nondeterminism | How it is excluded |
|---|---|
| Time | The engine never reads a clock. Time arrives in each event's timestamp. GTD expiry is checked against that timestamp at the start of every operation, so an expired order can never trade, whatever the caller's timing. |
| Timers | The gateway's expiry timer doesn't remove orders itself: it submits an `EXPIRE` event, which is journaled like any other |
| Operator actions | Halts and resumes are events. The circuit breaker is a function of the trades, so replay trips it at the same point |
| Hash-table order | No result depends on iterating an unordered container. Where the gateway must walk one (the orders of a disconnecting session), it sorts first |
| Ids | Exchange order ids are assigned before an event is journaled and are part of it. Replay doesn't generate ids |
| Threads | One thread per book. The sharded pipeline gives each symbol's events to one engine thread, in order |
| Floating point | None in matching: prices and quantities are integers |
| Serialisation | Journal, snapshot and wire formats write every field explicitly, little-endian. No struct is ever `memcpy`d to disk |

What is *not* deterministic, by design:
- The interleaving of different shards' output in the pipeline. Each
  symbol's output is deterministic; the order between symbols on different
  shards is not.
- Wall-clock timestamps that the gateway stamps on new events. They are
  read once and then journaled, so a replay sees the same values.

How it is checked (see [section 9](#9-how-it-is-verified)):
- The **differential fuzz test** replays random streams through the engine
  and a naive reference model and compares every output after every
  operation.
- The **golden replay** must reproduce committed CSVs byte for byte.
- The **sharded pipeline tests** check that each symbol's output equals the
  single-threaded engine's, for 2, 3 and 5 shards under three routings.
- The **journal tests** check that replay reproduces the state.

## 5. Recovery

### The journal

A write-ahead log of `OrderEvent`s: a 32-byte header, then one record per
event.

```
header   "LOBJRNL1" | u32 version | u32 header size | u64 first seq | u32 reserved | u32 crc32c
record   u32 payload length | u32 crc32c(seq ‖ payload) | u64 seq | payload (104-byte event)
```

Every event is appended **before** the engine processes it. So anything the
engine did, including every report a client may have seen, is in the
journal, as long as the bytes reached the OS before a crash.

Durability is a choice (`JournalOptions`):

| Setting | Survives | Cost |
|---|---|---|
| Buffer in the process (`flush_every = 0`) | Nothing past the last flush | Cheapest |
| Hand each record to the OS (`flush_every = 1`, the gateway's default) | A crash of the process | One `write` per event |
| `fsync` each record (`sync_every = 1`) | Power loss | One `fsync` per event |

A crash can leave a half-written record at the end. The reader accepts the
longest prefix of complete records whose checksums and sequence numbers are
right, and reports the rest as a **torn tail**. Recovery truncates the tail
and appends after the last good record. Damage before the tail can't be
told apart from a torn write and is treated the same way. That data is lost,
which is why the checksums exist: the system never acts on a corrupted
record.

### Snapshots

A snapshot is the complete state of every book after journal record `seq`:
every resting order in priority order, the last trade price, the
circuit-breaker reference and the trading status. It is written to a
temporary file, `fsync`ed and renamed into place, so a crash never leaves a
half-written snapshot under the real name. A CRC32C covers the whole file.

`recover(engine, journal, snapshot)` loads the newest snapshot and replays
only the journal records after it, so restart time is bounded by the
snapshot interval. It refuses a journal that doesn't reach the snapshot,
because that means the two belong to different histories. The gateway
replays its whole journal; snapshots are available to embedders through
the library.

### Restarting the gateway

With `--journal PATH`, start-up runs these steps:

1. Scan the journal for the highest order id, so new ids never collide
   with old ones.
2. Replay the journal into a fresh engine, rebuilding every book and every
   halt.
3. **Cancel every recovered resting order**, journaling those cancels.
   Sessions don't survive a restart, so no client could manage those orders
   any more. This is the same rule as cancel-on-disconnect, applied to all
   sessions at once.
4. Start listening.

After a restart:
- Clients reconnect, log on again and re-enter their orders.
- Order ids continue from where they were.
- Match ids, session ids and the market data sequence number start again
  from 1.
- Halted symbols stay halted.

## 6. Threading

### The gateway: one thread

`lob_gateway` runs a single `poll()` loop that owns the listening socket,
every session, the journal, the engine and the market data socket. Each
request is handled to completion before the next one:

    decode → logon/role → rate limit → risk → journal → match → reports → market data

One thread is a deliberate choice:

- **No locks.** Requests are totally ordered, which is exactly what the
  journal records.
- **The network dominates.** Matching takes tens of nanoseconds. A round
  trip through the kernel's TCP stack takes microseconds. Splitting the
  work across threads would add handoffs to a path that is already
  network-bound.
- **One place for state.** Risk counts, open orders per session and order
  ownership live next to the engine, with no cross-thread visibility
  questions.

Sockets are non-blocking. Each session has an input buffer, which is parsed
as whole messages arrive, and an output buffer, which is written as the
socket allows. A session more than 16 MiB behind is dropped (slow consumer).
`--busy-poll` spins on `poll(0)` instead of sleeping, trading a core for
lower wake-up latency.

### The pipeline: N engine threads

`Pipeline` is the library's multi-threaded driver, for workloads that need
more than one core:

```
                         ┌─SPSC─▶ engine thread 0 ─SPSC─┐
  caller thread ─route──▶├─SPSC─▶ engine thread 1 ─SPSC─┼─▶ publisher thread ─▶ sink
    submit()             └─SPSC─▶ engine thread N-1 ─SPSC┘
```

- Each engine thread owns one `MatchingEngine` and the books of its symbols
  (assigned explicitly, otherwise by hash). No book is touched by two
  threads.
- The queues are bounded single-producer/single-consumer rings. The head
  and tail counters live on separate 128-byte lines. Each side caches the
  other's counter and only rereads it when the queue looks full or empty.
  Publication is a release store paired with an acquire load: no CAS, no
  locks.
- The publisher thread runs the output sink (I/O, serialisation), so a slow
  consumer never stalls matching. A full queue applies back-pressure to the
  stage behind it.
- Ordering: every message of one symbol reaches the sink in exactly the
  order the single-threaded engine would produce it.
- Threads can be pinned to cores on Linux and Windows, and are named
  `lob-engine-N` for profilers. Latency is measured with the CPU's cycle
  counter (`rdtsc` or `cntvct_el0`), calibrated once against `steady_clock`.

On an Apple M2, saturation throughput through the whole pipeline goes from
about 12 M events/s with one engine thread to 25–29 M events/s with four.
The single producer and single publisher bound the total.

### The dashboard

The Python dashboard has one thread that receives market data and applies
it to an in-memory state, plus one HTTP thread per connected browser. The
state is guarded by a condition variable. Each browser's thread waits for a
change, then sends only what changed since that browser's last update, at
most ten times a second.

## 7. The gateway

Decisions worth knowing about, beyond the protocol rules in
[PROTOCOL.md](PROTOCOL.md):

- **The server assigns participant ids.** With a users file, the id used
  for self-trade prevention comes from the file and never from the client,
  so one firm can't impersonate another. Users of the same firm can share
  an id, and self-trade prevention then spans their sessions.
- **Cancels are never throttled.** The rate limiter counts cancels but
  never refuses one, so a client being throttled can always reduce its
  risk.
- **Cancel on disconnect.** A session's resting orders are cancelled when
  it closes for any reason. Orders without an owner would be risk nobody
  can manage.
- **Market orders are valued at the worst price they could reach** against
  the current book, so the notional limit can't be bypassed by sending a
  market order.
- **Strict decoding closes the session.** A malformed message means the
  client and gateway disagree about the byte stream. Nothing after it can
  be trusted, so the gateway drops the session rather than guessing.
- **Market data is best effort.** UDP, sequence-numbered, with no
  retransmission: a full socket buffer drops a packet and receivers see the
  gap. Every top-of-book message carries the full top for its symbol, so
  one fresh message per symbol repairs a receiver's view.
- **Messages are fixed-size** and their codecs are generated. Each message
  type lists its fields once, and encode and decode are both generated from
  that list, so the two can't drift apart. A test checks the protocol
  document against the codec.

## 8. Security model

- **Credentials.** Users files store the SHA-256 of each token, never the
  token itself (`lob_gateway --hash-token` computes it). Logon hashes the
  presented token even for unknown users, so timing doesn't reveal which
  names exist. "Unknown user" and "wrong token" get the same reply.
- **Transport.** Tokens travel in clear text, as in most binary exchange
  protocols. Run the gateway on a trusted network or behind a TLS
  terminator.
- **Limits.** Per-user risk limits (order size, notional, open orders
  across sessions), a per-session rate limit with disconnection for
  persistent abuse, a logon timeout, and a cap on unread output per
  session.
- **Hostile input.** Both binary decoders and the gateway's session
  handling are fuzzed: libFuzzer with sanitizers in CI, and random
  malformed streams against a live gateway in the unit tests.
- **The demo** (`docker compose up`) uses public tokens from
  `demo/users.csv` and publishes its ports on 127.0.0.1 only.

## 9. How it is verified

| Layer | What it covers |
|---|---|
| Unit tests (231) | Every order type and time in force, partial fills, FIFO, replace paths, stops, icebergs, self-trade prevention, GTD, instrument rules, the circuit breaker, the CSV parser, journal and snapshot formats, recovery including torn tails, the pipeline, the gateway end to end, authentication, risk and rate limits |
| Differential fuzz test | Random operations in a narrow price band, compared after **every** operation with a naive reference model: status, reject reason, fills, every trade, the top of book. Then a full invariant check of the book |
| Golden replay | `lob_main` must reproduce `tests/golden/*.csv` byte for byte |
| Protocol fuzzing | libFuzzer runs the C++ decoders for two minutes in CI with ASan and UBSan, starting from a committed corpus. Any input that decodes must re-encode to the same bytes |
| Sanitizers | The whole suite under ASan + UBSan, and under ThreadSanitizer, including a stress test of the pipeline's shutdown race |
| Mutation testing | Bugs planted on purpose must fail the suite. Examples include LIFO instead of FIFO, wrong stop election, a lost publisher drain, an unchecked reserved byte, a dashboard that skips trades, and a maker that leaks order state |
| Coverage | Source-based line coverage, at least 90% enforced in CI (about 92%) |
| Static analysis | clang-tidy (bugprone, performance) with no warnings, in CI |
| Python | The codec decodes and re-encodes every file of the C++ fuzz corpus identically. Integration tests run against live gateways. The protocol document is checked against the codec |
| Packaging | CI installs the library and builds a separate project against it with `find_package(lob)`. It builds the Docker image and smoke-tests it, brings up the compose demo, and checks from the outside that it trades |
| Platforms | Linux GCC and Clang, macOS Apple Clang, Windows MSVC (the engine; the gateway is POSIX only). `-Werror` with conversion and shadowing warnings |

## 10. Code map

```
include/lob/              the engine's public headers
  Types.h                 prices, quantities, enums, Symbol, Trade, MatchResult
  OrderEvent.h            the input event and its factories
  OrderBook.h             one symbol's book
  MatchingEngine.h        symbol → book routing and callbacks
  Instrument.h            per-instrument rules
  Journal.h  Snapshot.h   write-ahead journal, snapshots, recovery
  Pipeline.h SpscQueue.h  threaded, sharded driver and its queues
  Clock.h LatencyHistogram.h Threading.h   measurement and thread placement
  MessageParser.h MarketDataPublisher.h    CSV input and output
  detail/                 ObjectPool, OrderIdMap, PriceLadder, Endian
  net/                    Protocol, Gateway, Auth, Risk, RateLimiter, Client, Socket
src/                      implementations; src/net for the gateway
apps/gateway_main.cpp     lob_gateway
src/main.cpp              lob_main
benchmark/                lob_bench, lob_pipeline_bench, lob_gateway_bench
fuzz/                     libFuzzer target and seed corpus
tests/                    unit, fuzz, golden and packaging tests
python/lobclient/         client, dashboard, bots
docs/                     this document and the protocol specification
docker-compose.yml        the one-command demo
```
