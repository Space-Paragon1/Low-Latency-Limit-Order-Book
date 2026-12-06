# lobclient

A Python client for `lob_gateway`, using only the standard library: order
entry over TCP and market data over UDP, speaking the gateway's binary
protocol (`include/lob/net/Protocol.h`).

```sh
pip install ./python          # or put python/ on PYTHONPATH
```

```python
from lobclient import OrderEntryClient, MarketDataReceiver, Side, to_ticks

with MarketDataReceiver(30001) as md, OrderEntryClient("127.0.0.1", 9000) as c:
    c.logon("alice", "alice-token")            # gateway started with --users
    c.buy(1, "AAPL", qty=100, price=to_ticks("150.25"))
    print(c.receive())                         # Accepted(cl_ord_id=1, ...)
    c.cancel(1)
    print(c.receive())                         # Cancelled(..., reason=<CancelReason.USER: 85>)
    for msg in md.messages(timeout=1):         # MdTob / MdTrade / MdStatus
        print(msg)
```

Run the gateway with `--md 127.0.0.1:30001` so market data reaches the
receiver. Prices are integer ticks of 0.01 (`to_ticks`, `from_ticks`).

Decoding is as strict as the C++ decoder, and the tests check that every
message the C++ encoder wrote into `fuzz/corpus/protocol` decodes and
re-encodes to the same bytes.

## Live dashboard

```sh
python3 -m lobclient.dashboard --md-port 30001 --http 127.0.0.1:8080
```

receives the gateway's market data (start the gateway with
`--md 127.0.0.1:30001`) and serves http://127.0.0.1:8080/: top of book for
every symbol, a trade tape and a price chart, updated live over
Server-Sent Events. It is a single self-contained page with no external
scripts or fonts, so it works offline. `/snapshot` gives the same state as
JSON and `/healthz` answers `ok`.

## Trading bots

```sh
python3 -m lobclient.bots --gateway 127.0.0.1:9000 --symbols AAPL=190,MSFT=420
```

runs a market maker, which quotes three levels either side of a drifting
fair value, and a taker, which crosses the spread with IOC and market orders.
Against a gateway with a users file, give them accounts with
`--maker USER:TOKEN --taker USER:TOKEN`. `--speed` scales the activity and
`--seed` makes a run repeatable.

## The demo

From the repository root, `docker compose up --build` starts the gateway,
the bots and the dashboard (http://localhost:8080). The accounts are in
`demo/users.csv`. To trade alongside the bots from the host:

```python
from lobclient import OrderEntryClient, Side, to_ticks

with OrderEntryClient("127.0.0.1", 9000) as c:
    c.logon("trader", "demo-trader-token")
    c.market(1, "AAPL", Side.BUY, qty=500)        # watch it on the tape
    print(c.receive(), c.receive())
```

To halt and then resume a symbol, log on as `ops` with token
`demo-ops-token` and call `c.halt("AAPL")`, then `c.resume("AAPL")`.

## Tests

```sh
cd python
LOB_GATEWAY=../build/release/lob_gateway python3 -m unittest discover -s tests -t . -v
```

`test_gateway.py` starts real gateways (with a users file, risk limits and
a rate limit) and runs logon, trading, market data, cancel-on-disconnect,
self-trade prevention, admin halts and GTD expiry through the client.
`test_dashboard.py` covers the dashboard's state, its HTTP endpoints and
event stream. It also runs the demo as local processes: bots, gateway and
dashboard. It checks that every trade the gateway made reached the
dashboard, and that `docker-compose.yml` uses the demo accounts. ctest runs
the whole suite against the freshly built gateway.
