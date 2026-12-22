# Low-Latency Limit Order Book

[![CI](https://github.com/Space-Paragon1/Low-Latency-Limit-Order-Book/actions/workflows/ci.yml/badge.svg)](https://github.com/Space-Paragon1/Low-Latency-Limit-Order-Book/actions/workflows/ci.yml)

A deterministic price-time matching engine in C++17, and a small exchange
built around it:
- a binary-protocol **order entry gateway** with logon, pre-trade risk, rate
  limits and a **write-ahead journal** that survives crashes;
- **UDP market data**;
- a **multi-core pipeline** that shards symbols across threads;
- a **Python client**, a **live web dashboard**, and trading bots that make
  a market.

The engine processes **23–27 M events/s at about 40 ns per event** on one
core, with no allocation on the hot path.

**[Live demo: lob-exchange-demo.onrender.com](https://lob-exchange-demo.onrender.com)**.
Trading bots make the market; the prices are simulated. It runs on a free
host that sleeps when idle, so the first visit can take up to a minute.

[![Recording of the live dashboard: price chart with bid/ask, trade tape and top of book for four symbols](docs/images/dashboard.gif)](https://lob-exchange-demo.onrender.com)

Or run it yourself:

```
docker compose up --build        # then open http://localhost:8080
```

| Apple M2 | |
|---|---|
| Engine, one core | 23–27 M events/s; p50 42 ns, p99 84 ns, p99.9 167 ns per event |
| Sharded pipeline, 4 engine threads | 25–29 M events/s through queues, engines and publisher |
| Gateway, client → report over loopback TCP | p50 17 µs, p99 32 µs; 250–300 k orders/s on one session |

**Documentation:**
- [Architecture](docs/ARCHITECTURE.md): design decisions, determinism,
  recovery, threading.
- [Wire protocol](docs/PROTOCOL.md): the complete specification.
- [Python client](python/README.md).
- [Changelog](CHANGELOG.md).

## Contents

- [Quick start](#quick-start)
- [Features](#features)
- [How it fits together](#how-it-fits-together)
- [Performance](#performance)
- [Matching semantics](#matching-semantics)
- [Correctness](#correctness)
- [Running the gateway](#running-the-gateway)
- [Using the library](#using-the-library)
- [CSV replay](#csv-replay)

---

## Quick start

**The demo.** `docker compose up --build` starts three services:
- the gateway;
- a market maker and a taker trading AAPL, MSFT, NVDA and TSLA;
- the dashboard at http://localhost:8080.

Trade alongside the bots from the host with the Python client:

```python
import sys; sys.path.insert(0, "python")     # or: pip install ./python
from lobclient import OrderEntryClient, Side

with OrderEntryClient("127.0.0.1", 9000) as c:
    c.logon("trader", "demo-trader-token")
    c.market(1, "AAPL", Side.BUY, qty=500)   # watch it print on the tape
    print(c.receive(), c.receive())          # Accepted, Executed
```

As `ops` / `demo-ops-token` you can halt a symbol (`c.halt("AAPL")`) and
see it on the dashboard. The demo accounts are in
[`demo/users.csv`](demo/users.csv); their tokens are public, so use them
for the demo only. To put the demo online, for free or on your own
server, with only the dashboard exposed, see [`deploy/`](deploy/README.md).

**Build from source.** You need CMake 3.21 or later and a C++17 compiler
(GCC 9+, Clang 10+, Apple Clang 12+ or MSVC 2019+). There are no
third-party dependencies.

```bash
cmake --preset release && cmake --build --preset release
ctest --preset release      # unit, fuzz, golden replay, gateway CLI, Python, benchmark smoke tests
```

| Preset | Purpose |
|---|---|
| `release` | Optimised build; the default |
| `debug` | Unoptimised, assertions on |
| `asan` | AddressSanitizer + UBSan, `-Werror` |
| `bench` | Release with LTO and `-march=native` |

Then run the pieces by hand:

```bash
./build/release/lob_gateway --port 9000 --md 127.0.0.1:30001 &
python3 -m lobclient.dashboard --md-port 30001 &       # from python/
python3 -m lobclient.bots --gateway 127.0.0.1:9000     # from python/
```

## Features

**Matching**
- Price-time priority. Trades print at the resting order's price.
- Limit, market, stop-market and stop-limit orders.
- Time in force: GTC, IOC, FOK, post-only, and good-till-date with
  expiry on the gateway's clock.
- Cancel/replace that keeps queue priority when the price stays and the
  quantity doesn't increase.
- Iceberg orders, with hidden reserve.
- Self-trade prevention by participant, in three modes.
- Per-instrument rules: tick size, lot size, minimum and maximum quantity,
  a price band for aggressive orders, and market-order protection.
- A circuit breaker, and admin halt and resume.

**Gateway** (`lob_gateway`)
- A binary protocol over TCP, decoded strictly. Malformed input drops the
  session.
- Logon against a users file of SHA-256 token digests. Participant ids and
  roles come from the file, never from the client.
- Pre-trade risk limits per user: order size, notional, and open orders
  across sessions.
- Per-session rate limiting. Cancels are never refused.
- Cancel-on-disconnect.
- A write-ahead journal with CRC32C. Recovery replays it after a crash and
  cancels the orphaned orders.
- Market data over UDP, unicast or multicast, sequence-numbered for gap
  detection.

**Scale and tooling**
- A sharded `Pipeline`: N engine threads fed by lock-free SPSC queues, with
  per-symbol output identical to the single-threaded engine.
- Snapshots, so recovery replays only the journal suffix.
- Python: a client library, the live dashboard and demo bots, standard
  library only.
- CMake package (`find_package(lob)`), Docker image, Docker Compose demo.

## How it fits together

```
  clients ──TCP──▶ lob_gateway ─────────────────────────────────────▶ UDP market data
                   one thread: sessions → logon → rate limit → risk         │
                   → journal (write-ahead) → MatchingEngine → reports       ▼
                                                                    dashboard, receivers
```

The engine is a deterministic state machine: the same events always
produce the same trades. It never reads a clock, starts a thread or depends
on hash-table order. Time, expiries and halts all arrive as events. That
single property lets the journal rebuild the exact state after a crash,
lets the fuzz test compare the engine with a reference model, and lets the
pipeline shard symbols across cores without changing any result.
[ARCHITECTURE.md](docs/ARCHITECTURE.md) explains the data structures, the
recovery model and the threading.

## Performance

Measured on an Apple M2 (macOS, Apple Clang, `release` preset, no core
pinning, a desktop under normal load). Reproduce with the commands shown.

**Engine** (`./build/release/lob_bench`). The workload is realistic:
- a random-walk mid price;
- passive orders at geometrically distributed distances from the touch;
- 8% marketable limits, 35% cancels of live orders, replaces, market
  orders and stops.

The book stays at a few hundred orders, as a live instrument's does.

```
Throughput (median of 5): 27.13 M events/s   (36.9 ns/event)

  op            count     mean     p50     p90     p99    p99.9
  limit        480110       36      42      42      84      166
  market        49852       42      42      83     167      292
  cancel       333358       31      41      42      83       84
  replace      104723       47      42      83     125      167
  stop           9859       39      42      42      84      208
  all          977902       36      42      42      84      167
```

Throughput varies between 23 and 27 M events/s from run to run on a busy
desktop. On Apple Silicon the clock resolves only 41.7 ns, so a p50 of
42 ns means "within one tick"; the means and the throughput-derived
ns/event are the precise figures.

The deep workload (`--scenario deep`) grows the book to about 290 k resting
orders, roughly 7,000 per level. There the engine runs at 14 M events/s with
p99 250 ns. Cancel cost doesn't depend on queue depth.

**Sharded pipeline** (`./build/release/lob_pipeline_bench --scaling`).
Saturation throughput through producer → engine shards → publisher, with 16
symbols spread over the shards:

| Engine shards | 1 | 2 | 3 | 4 | 5 |
|---|---|---|---|---|---|
| M events/s | 11.5–12.1 | 17.8–23.5 | 21.2–25.6 | 24.7–28.7 | 27.0 |

One shard is slower than the bare engine because of the pipeline's own
costs: two queue hops and two latency timestamps per event. The M2 has four
performance cores, and a single producer and publisher bound the total.

**Gateway** (`./build/release/lob_gateway_bench`). A client sends an order
and waits for its report, over loopback TCP:

```
  request       count     mean     p50     p90     p99    p99.9
  new order     20000    17205   17407   21503   31743    65535   ns
  cancel        20000    17223   17407   20991   31743    69631   ns

Pipelined: 20000 orders in 80.0 ms → 250 k orders/s on one session
```

Almost all of that is the kernel's TCP stack: matching is about 40 ns of
the 17 µs.

## Matching semantics

| Order | Behaviour |
|---|---|
| `LIMIT` `GTC` | Matches what it can; the rest rests |
| `LIMIT` `IOC` | Matches what it can; the rest is cancelled |
| `LIMIT` `FOK` | Fills completely at once (iceberg reserve counts), or is cancelled with no trades |
| `LIMIT` `POST_ONLY` | Rests only; rejected if any part would trade |
| `LIMIT` `GTD` | Like GTC until its expiry time; never trades after it |
| `MARKET` | Trades at any price within the instrument's protection band; never rests |
| `STOP_MARKET` / `STOP_LIMIT` | Waits until a trade reaches the stop price, then enters as a market or limit order |

- **Priority.** Better price first, then first come first served. A trade
  prints at the resting order's price. The book is never crossed between
  operations.
- **Replace.** Side, time in force, expiry and iceberg size carry over. A
  replace that keeps the price and doesn't increase the quantity keeps its
  place in the queue. Any other replace goes to the back of the queue at
  the new price, and may trade. A replace is validated in full before the
  original is touched, and the order must still be live, so a replace can
  never cause an overfill.
- **Icebergs** show at most their display size. When the shown part fills,
  the next slice comes from the reserve and joins the back of the queue.
- **Self-trade prevention** applies when an order would trade against a
  resting order of the same participant. It can cancel the resting order,
  the incoming one, or both.
- **Stops** are elected by every price an operation trades through, not
  just the last one. Elected stops are released in priority order, and
  cascades run until they settle.
- **Halts.** A halted book accepts only cancels. The circuit breaker halts
  a book when a trade prints too far from the session's reference price.
- **Rejects** carry one of 18 reasons, listed in
  [PROTOCOL.md](docs/PROTOCOL.md#8-reject-reasons).

## Correctness

| | |
|---|---|
| Differential fuzz test | Random operations are compared, after **every** operation, with a naive reference model: status, fills, every trade, the top of book. Then a full invariant check of the book |
| Unit tests (231) | Every order type, time in force and replace path; stops, icebergs, self-trade prevention, instrument rules, halts; journal, snapshot and recovery formats, including torn tails; the pipeline; the gateway end to end |
| Golden replay | `lob_main` must reproduce committed outputs byte for byte |
| Protocol fuzzing | libFuzzer with ASan and UBSan in CI. Anything that decodes must re-encode to the same bytes |
| Sanitizers | The full suite under ASan + UBSan, and under ThreadSanitizer |
| Mutation testing | Bugs planted on purpose (LIFO queues, wrong stop election, a lost queue drain, unchecked protocol bytes, …) must fail the suite |
| Coverage, static analysis | At least 90% line coverage (about 92% today) and clean clang-tidy, both enforced in CI |
| Python | The codec decodes every file of the C++ fuzz corpus and re-encodes it to identical bytes. Integration tests run against live gateways. The protocol document is tested against the codec |
| Demo | CI brings up `docker compose` and checks from outside that every symbol trades and no market data is lost |

CI covers Linux (GCC and Clang), macOS and Windows (MSVC). See
[ARCHITECTURE.md](docs/ARCHITECTURE.md#9-how-it-is-verified) for details.

## Running the gateway

```
lob_gateway [--bind ADDR] [--port N] [--md HOST:PORT] [--md-ttl N]
            [--journal PATH] [--instruments PATH] [--users PATH]
            [--logon-timeout MS] [--rate N] [--burst N] [--rate-drop-after N]
            [--max-order-qty N] [--max-notional P] [--max-open-orders N] [--busy-poll]
lob_gateway --hash-token < token.txt
```

| Option | |
|---|---|
| `--md HOST:PORT` | Publish market data to a unicast address, a host name, or a multicast group |
| `--journal PATH` | Write-ahead journal. It is replayed at start-up, and recovered resting orders are cancelled |
| `--users PATH` | Require logon. One user per line: `name,sha256(token),participant_id,trader\|admin[,max_qty=N,max_notional=P,max_open=N]`. `--hash-token` prints the digest of a token read from stdin |
| `--instruments PATH` | Only these symbols trade. One per line: `symbol,tick_size,lot_size[,min_qty=N,max_qty=N,band_bps=N,halt_bps=N,reference=PRICE]` |
| `--rate N` `--burst N` | Per-session request rate. Cancels are counted but never refused |
| `--max-…` | Default risk limits, which users-file entries may override |

It is also packaged as an image: `docker build -t lob-gateway .`, then
`docker run -p 9000:9000 lob-gateway`. It stops cleanly on SIGINT or
SIGTERM. The protocol is specified in [PROTOCOL.md](docs/PROTOCOL.md).
Clients exist in C++ (`lob/net/Client.h`) and Python
([`python/`](python/README.md)).

## Using the library

Install the package (`cmake --install build/release --prefix /opt/lob`) and
use it from CMake:

```cmake
find_package(lob CONFIG REQUIRED COMPONENTS core)   # and net, on POSIX
target_link_libraries(app PRIVATE lob::core)
```

Or add the repository with `add_subdirectory`. The engine:

```cpp
#include "lob/MatchingEngine.h"

lob::MatchingEngine engine(/*expected_orders_per_book=*/100'000);
engine.setTradeHandler([](const lob::Trade& t) { /* publish */ });
engine.setTOBHandler([](const lob::TOBUpdate& u) { /* publish */ });

using lob::OrderEvent; using lob::Side; using lob::TimeInForce;
engine.processEvent(OrderEvent::limit(1, "AAPL", 1, Side::SELL, 15025, 100));
auto r = engine.processEvent(OrderEvent::limit(2, "AAPL", 2, Side::BUY, 15030, 150, TimeInForce::IOC));
// r.status == CANCELLED (the IOC remainder), r.filled_qty == 100, r.trades.size() == 1

auto depth = engine.getBook("AAPL")->depth(Side::BUY, 10);   // L2, best first
```

Prices are integer ticks of 0.01 (150.25 is 15025). The other entry points
are:
- `OrderBook`, to use one book on its own;
- `Pipeline`, for multi-threaded matching;
- `JournalWriter`, `writeSnapshot` and `recover`, for durability;
- `lob::net::Gateway`, to embed the gateway.

## CSV replay

`lob_main` replays a file of events and writes the trades and top-of-book
changes:

```bash
./build/release/lob_main [--instruments FILE] [--strict] [--quiet] data/sample_orders.csv output/trades.csv output/tob.csv
```

```
timestamp,symbol,LIMIT,id,side,price,qty[,tif][,attr=value...]
timestamp,symbol,MARKET,id,side,price,qty[,tif][,attr=value...]       price ignored
timestamp,symbol,CANCEL,id,side,price,qty                             side, price, qty ignored
timestamp,symbol,REPLACE,id,side,price,qty,new_id,new_price,new_qty
timestamp,symbol,STOP_MARKET,id,side,stop_price,qty[,0][,attr=value...]
timestamp,symbol,STOP_LIMIT,id,side,stop_price,qty,limit_price[,attr=value...]
timestamp,symbol,EXPIRE | HALT | RESUME
```

- **Fields.** `side` is BUY or SELL. `tif` is GTC, IOC, FOK, POST_ONLY or
  GTD. Attributes are `display=N` (iceberg), `owner=N`, `stp=MODE` and
  `expire=T` (GTD).
- **Prices** have at most two decimals. Sub-tick and negative prices are
  rejected, never rounded.
- **Bad input.** Malformed lines and rejected orders are reported with
  their line number and reason. `--strict` turns malformed lines into a
  non-zero exit.
- **Outputs.** `trades.csv` is
  `timestamp,symbol,price,qty,aggressor_side,resting_order_id,aggressing_order_id`.
  `tob.csv` gets a row each time the best bid or offer changes.

## License

MIT, see [LICENSE](LICENSE).
