# Roadmap

This is the plan for taking the project from a fast matching engine to a
complete, small exchange system: engine, market rules, a hardened network
gateway, recovery, scaling, a runnable demo, and documentation. Items are
worked in order. Each one is done only when its acceptance check passes and
it is covered by tests in CI.

`[x]` done · `[ ]` not started · `[~]` in progress

---

## Milestone 0 — Core engine (v1)

- [x] Price-time priority book: limit, market, cancel, replace
- [x] Partial fills; trades print at the resting order's price
- [x] CSV replay tool (`lob_main`) writing trades and top-of-book CSVs
- [x] Stop-market and stop-limit orders with cascading triggers

## Milestone 1 — Fast and proven (v2)

- [x] O(1) book: 64-byte pooled order nodes, intrusive FIFOs, flat price ladder, open-addressing id map
- [x] Allocation-free hot path (27 M events/s, p99 84 ns on an M2)
- [x] IOC, FOK and post-only time in force
- [x] Differential fuzz test against a naive reference model (500 k ops per CI run)
- [x] Golden replay test, unit tests, ASan + UBSan
- [x] CI on Linux (GCC, Clang), macOS and Windows
- [x] Benchmark harness with documented methodology

## Milestone 2 — Exchange systems

- [x] Self-trade prevention: cancel resting, cancel aggressor, cancel both
- [x] Iceberg (reserve) orders that replenish at the back of the queue
- [x] Write-ahead journal: CRC32C-checked records, torn-tail detection
- [x] Snapshots and crash recovery (snapshot + journal suffix replay)
- [x] Threaded pipeline: lock-free SPSC queues, core pinning, latency histograms
- [x] TCP order-entry gateway with a binary protocol, UDP market data, cancel-on-disconnect
- [x] Gateway, pipeline and engine benchmarks
- [x] Fix the failing gateway recovery test (off-by-one in the test's expected order id)
- [x] Commit the work, open a PR, and get CI green on all platforms (PR #2)

## Milestone 3 — Market rules

- [x] **Good-till-date orders.** `GTD` time in force with an expiry time. Expired orders never trade: due orders are removed before every event on the book, and an `EXPIRE` event sweeps a book on a timer. Expiries are reported, journaled and snapshotted. *Done when:* the fuzz reference model covers GTD and the gateway reports `Cancelled(EXPIRED)`.
- [x] **Instrument rules.** Per-symbol tick size, lot size, min/max order quantity. *Done when:* off-tick prices and off-lot quantities are rejected with their own reasons, in the engine, CSV and wire protocol.
- [x] **Price bands and market-order protection.** Aggressive limit orders priced beyond the band around the reference price are rejected; market orders stop at the band edge instead of sweeping the book. *Done when:* covered by unit tests and the fuzz reference model.
- [x] **Trading halts and circuit breaker.** Per-symbol `HALT` / `RESUME`. While halted only cancels are accepted. A trade too far from the session reference price halts the book automatically. Status changes go out on the market data feed. *Done when:* covered by unit tests, the fuzz model and a gateway test.

## Milestone 4 — Gateway hardening

- [x] **Authentication.** Users file with SHA-256 hashed tokens. Logon is required when the file is configured. The participant id comes from the server, not the client (no impersonation). Admin role for halt/resume. *Done when:* unauthenticated or bad-token sessions are rejected and dropped, in tests.
- [x] **Rate limiting.** Per-session token bucket. Over-limit orders are rejected (`RATE_LIMITED`); sustained abuse drops the session.
- [x] **Pre-trade risk checks.** Per-user max order quantity, max order notional and max open orders.
- [x] **Protocol fuzzing.** Randomized malformed-stream test in the unit suite plus a libFuzzer target for the decoder, run in CI.

## Milestone 5 — Scale

- [x] **Symbol sharding.** N engine threads, each owning a disjoint set of symbols, fed by SPSC queues, with ordered per-symbol output. *Done when:* a benchmark shows throughput scaling with shard count and a test proves output matches the single-threaded engine per symbol.

## Milestone 6 — Quality gates

- [x] ThreadSanitizer CI job for the pipeline, sharding and gateway tests
- [x] Code coverage job (llvm-cov) with a summary in the CI run
- [x] clang-tidy (bugprone, performance) in CI, clean

## Milestone 7 — Packaging and demo

- [x] CMake `install` and an exported package, so other projects can `find_package(lob)`
- [x] Dockerfile (multi-stage, runs `lob_gateway`), built in CI
- [x] Python client library (stdlib only): logon, orders, execution reports, market data, with integration tests against a live gateway
- [x] Live web dashboard: a market data bridge serving top of book, a trade tape and a price chart to the browser
- [x] One-command demo: `docker compose up` starts the gateway, trading bots and the dashboard

## Milestone 8 — Documentation and release

- [x] README rewritten for the full system (architecture, quick start, demo, benchmarks)
- [x] `docs/PROTOCOL.md`: the complete wire specification
- [x] `docs/ARCHITECTURE.md`: design decisions, determinism, recovery model, threading
- [x] `CHANGELOG.md` and version 3.0.0
- [x] Tag `v3.0.0` and publish a GitHub release ([v3.0.0](https://github.com/Space-Paragon1/Low-Latency-Limit-Order-Book/releases/tag/v3.0.0))
