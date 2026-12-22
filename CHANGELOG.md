# Changelog

All notable changes to this project. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and versions
follow [Semantic Versioning](https://semver.org/).

## [Unreleased]

### Added

- A public deployment of the demo ([deploy/](deploy/README.md)): the
  dashboard over HTTPS behind Caddy, with the gateway on a private network
  and bot tokens generated on the server. CI checks both.
- The demo as a single container, with a Render Blueprint (`render.yaml`) to
  host it for free.

## [3.0.0] - 2026-12-05

Version 3 turns the matching engine into a small exchange. It adds order
entry over a binary protocol, durability, multi-core matching, market
data, a Python client, a live dashboard and a one-command demo.

Code written against 2.0.0 still compiles: the API changes are additions.
The binary layout of the public types changed, so rebuild everything that
links the library.

### Added

**Engine**
- Self-trade prevention by participant (`owner`), in three modes: cancel
  resting, cancel aggressor, cancel both.
- Iceberg orders: a display size, with hidden reserve that refills at the
  back of the queue.
- Good-till-date orders, which expire deterministically at their event
  timestamp, plus an `EXPIRE` event for timers.
- Per-instrument rules: tick size, lot size, minimum and maximum quantity.
- Price bands for aggressive orders, and protection for market orders.
- Trading halts (`HALT` and `RESUME` events) and a circuit breaker.
  Status changes are reported through `MatchingEngine::setStatusHandler`.
- `MatchResult` now reports self-trade cancels and expiries.

**Durability**
- A write-ahead journal of events, with CRC32C per record. A torn tail is
  detected and truncated.
- Snapshots of every book, written atomically.
- `recover()`: load the newest snapshot, then replay the journal after it.

**Multi-core**
- `Pipeline`: a threaded driver with lock-free SPSC queues. Symbols are
  sharded across N engine threads, and each symbol's output is identical
  to the single-threaded engine's.
- Thread pinning and naming, and cycle-counter latency measurement with
  log-linear histograms.

**Gateway** (`lob_gateway`, the `lob::net` library; POSIX)
- A binary order entry protocol over TCP and market data over UDP,
  unicast or multicast, with sequence numbers. Both are specified in
  [docs/PROTOCOL.md](docs/PROTOCOL.md).
- Logon against a users file of SHA-256 token digests. Participant ids and
  roles come from the server, and admin users can halt and resume symbols.
- Pre-trade risk limits per user: order size, notional, and open orders
  across sessions.
- Per-session rate limiting. Cancels are never refused, and persistent
  abusers are disconnected.
- Cancel-on-disconnect.
- Crash recovery from the journal: resting orders that no session owns any
  more are cancelled.
- `--md` and `--bind` accept host names.
- `lob_gateway --hash-token`.
- A C++ client.

**Python** (`python/lobclient`, standard library only)
- A client: order entry, execution reports, a market data receiver.
- A live web dashboard (`python -m lobclient.dashboard`) showing top of
  book, a trade tape and a price chart over Server-Sent Events.
- Demo trading bots (`python -m lobclient.bots`): a market maker and a
  taker.

**Packaging and demo**
- CMake install rules and a package: `find_package(lob)` with `lob::core`
  and `lob::net`.
- A Docker image for the gateway.
- A Docker Compose demo (`docker compose up`): gateway, bots and dashboard.

**Documentation**
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md),
  [docs/PROTOCOL.md](docs/PROTOCOL.md), a rewritten README, and this
  changelog.

**Verification**
- libFuzzer over the protocol decoders, with sanitizers, from a committed
  seed corpus.
- ThreadSanitizer, coverage (90% minimum line coverage) and clang-tidy
  jobs in CI.
- Command-line tests for the gateway.
- A packaging test that builds a separate project against the installed
  library.
- Python conformance with the C++ encoder.
- A test that checks the protocol document against the codec.
- A CI job that brings up the compose demo and checks it from outside.

### Changed

- `RejectReason` has 18 reasons instead of 6. `INVALID_QUANTITY` also
  covers an instrument's minimum and maximum quantity.
- `OrderStatus::CANCELLED` also covers orders removed by self-trade
  prevention and expiry.
- `OrderEvent` has new fields (`owner`, `stp`, `display_qty`,
  `expire_time`) and new types (`EXPIRE`, `HALT`, `RESUME`).
- `OrderBook`'s constructor takes optional `InstrumentRules`, and
  `cancel()` an optional timestamp.
- The CSV format accepts `EXPIRE`, `HALT` and `RESUME` lines, the `GTD`
  time in force, and `display=`, `owner=`, `stp=` and `expire=`
  attributes. Existing files parse as before.

### Fixed

- The protocol decoders reject an empty symbol. Before, a `NewOrder` with
  an all-zero symbol was accepted into a book named "".

## [2.0.0] - 2026-11-20

A rewrite of the engine for speed and correctness. On the v1 benchmark it
runs 18× faster: 8.6 M instead of 0.46 M messages/s.

### Added

- An O(1) book: 64-byte pooled order nodes, intrusive FIFO queues, a sorted
  price ladder with the best price at the back, and an open-addressing id
  map. No allocation on the hot path.
- IOC, FOK and post-only time in force.
- A differential fuzz test against a reference model, golden replay tests,
  ASan + UBSan, and CI on Linux, macOS and Windows.
- CMake presets.

### Changed

- **Integer prices mean whole units.** `100` is 100.00, the same as
  `100.00`. In v1 it meant 100 ticks (1.00). Sub-tick prices are rejected
  instead of truncated.
- **Replace** inherits the original order's side. It is rejected if the
  original is no longer live, and it keeps queue priority on a quantity
  decrease at the same price.
- **Stops** can be cancelled, and are elected by every price an operation
  traded through, not only the last one.
- **TOB updates** are emitted only when the top actually changes.
- Everything is in `namespace lob`, and headers are under `include/lob/`.
- The Windows-only build scripts are replaced by CMake presets.

### Fixed

- A duplicate live order id silently overwrote the live order while its
  old id stayed queued, corrupting the book. Duplicates are now rejected.
- Rejected orders and malformed input lines are reported instead of being
  dropped silently.

## v1 - 2026-02-26

The first version, which had no version number: a price-time priority order book with limit, market,
cancel and replace orders, stop-market and stop-limit orders, CSV replay
(`lob_main`) and a benchmark.

[3.0.0]: https://github.com/Space-Paragon1/Low-Latency-Limit-Order-Book/compare/c3c6c23...v3.0.0
[2.0.0]: https://github.com/Space-Paragon1/Low-Latency-Limit-Order-Book/compare/98ddf7c...c3c6c23
