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

## Tests

```sh
cd python
LOB_GATEWAY=../build/release/lob_gateway python3 -m unittest discover -s tests -t . -v
```

`test_gateway.py` starts real gateways (with a users file, risk limits and
a rate limit) and runs logon, trading, market data, cancel-on-disconnect,
self-trade prevention, admin halts and GTD expiry through the client. ctest
runs the same suite against the freshly built gateway.
