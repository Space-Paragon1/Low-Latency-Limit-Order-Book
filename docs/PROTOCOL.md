# LOB wire protocol

This is the complete specification of how clients talk to `lob_gateway`:
order entry over TCP and market data over UDP. It is enough to write a
client in any language. Two implementations exist and agree byte for byte:

- C++: [`include/lob/net/Protocol.h`](../include/lob/net/Protocol.h)
- Python: [`python/lobclient/protocol.py`](../python/lobclient/protocol.py)

The C++ encoder wrote the corpus in [`fuzz/corpus/protocol`](../fuzz/corpus/protocol).
The Python tests decode every file in it and re-encode it to the same bytes,
which is a ready-made conformance check for a new implementation.

Protocol version: **3.0** (the version of this repository). There is no
version field on the wire.

## Contents

1. [Conventions](#1-conventions)
2. [Framing](#2-framing)
3. [Order entry sessions](#3-order-entry-sessions)
4. [Requests and their reports](#4-requests-and-their-reports)
5. [Order entry messages](#5-order-entry-messages)
6. [Market data](#6-market-data)
7. [Enumerations](#7-enumerations)
8. [Reject reasons](#8-reject-reasons)
9. [Worked example](#9-worked-example)

---

## 1. Conventions

| | |
|---|---|
| Byte order | Little-endian for every integer |
| Layout | Fixed size per message type; fields are packed with no padding or alignment |
| `u8` `u16` `u32` `u64` | Unsigned integers |
| `i64` | Two's-complement signed integer |
| Price | `i64` in **ticks of 0.01**: 150.25 is 15025. Must be positive where a price is required |
| Quantity | `u64`, in units (shares, contracts) |
| Timestamp | `u64` nanoseconds since the Unix epoch, from the gateway's clock |
| Enum | `u8`. Only the values listed in [section 7](#7-enumerations) are valid |
| `text[N]` | N bytes: the text, then zero bytes to the end of the field |

Text fields come in two kinds:

- **Symbols** (`text[16]`): 1 to 16 bytes, any byte except NUL. Symbols are
  never empty.
- **Credentials** (`user` is `text[16]`, `token` is `text[32]`): printable
  ASCII other than space (0x21 to 0x7e), possibly empty.

**Decoding is strict.** Anything that is not the canonical encoding of a
valid message is malformed:

- a length that doesn't match the type;
- a reserved byte that isn't zero;
- an undefined enum value;
- text followed by non-zero bytes after its padding starts;
- a character a field may not hold;
- an empty symbol.

So a message that decodes re-encodes to exactly the same bytes. The gateway
closes any order entry session that sends a malformed message.

## 2. Framing

Every message, in either direction and in market data packets, starts with
the same 4-byte header:

| Offset | Size | Field | Type | |
|---|---|---|---|---|
| 0 | 2 | `length` | u16 | Whole message, header included |
| 2 | 1 | `type` | u8 | An ASCII letter, see the table below |
| 3 | 1 | `reserved` | u8 | Must be 0 |

The length of each type is fixed (see the table below), so a receiver can
check the length against the type before reading the body. No message is
longer than 64 bytes.

| Direction | Type | Message | Length |
|---|---|---|---|
| client → gateway | `L` | [Logon](#logon-l) | 56 |
| | `N` | [NewOrder](#neworder-n) | 64 |
| | `X` | [Cancel](#cancel-x) | 12 |
| | `R` | [Replace](#replace-r) | 36 |
| | `H` | [Admin](#admin-h) | 21 |
| gateway → client | `l` | [LogonAck](#logonack-l) | 12 |
| | `j` | [LogonRejected](#logonrejected-j) | 5 |
| | `h` | [AdminAck](#adminack-h) | 23 |
| | `A` | [Accepted](#accepted-a) | 36 |
| | `J` | [Rejected](#rejected-j) | 13 |
| | `E` | [Executed](#executed-e) | 45 |
| | `C` | [Cancelled](#cancelled-c) | 21 |
| | `U` | [Replaced](#replaced-u) | 36 |
| | `K` | [CancelRejected](#cancelrejected-k) | 13 |
| market data | `t` | [MdTrade](#mdtrade-t) | 53 |
| | `q` | [MdTob](#mdtob-q) | 60 |
| | `s` | [MdStatus](#mdstatus-s) | 30 |

On TCP, messages follow each other with nothing in between. A reader
buffers bytes until it has a header, then until it has `length` bytes. A
message received on the wrong stream (a client message sent to a client,
say) is malformed.

## 3. Order entry sessions

A session is one TCP connection to the gateway (default port 9000). The
gateway disables Nagle's algorithm on its side; clients should too
(`TCP_NODELAY`).

### Logging on

The gateway runs in one of two modes.

**With a users file** (`--users PATH`, the normal mode), the first message
must be a [Logon](#logon-l) with a username and token. The gateway checks
the token against the SHA-256 digest stored in the file and replies with a
[LogonAck](#logonack-l). The ack carries the session id and the
**participant id** (`owner`) that the gateway stamps on every order from
this session. The participant id always comes from the users file; the
`owner` field of the Logon is ignored. Several users may share a
participant id, for example the traders of one firm, and self-trade
prevention then spans all of them.

In this mode the gateway answers with [LogonRejected](#logonrejected-j) and
closes the connection if:

| Reason | When |
|---|---|
| `BAD_CREDENTIALS` | Unknown user or wrong token. The two are deliberately not told apart: the token is hashed either way, so timing doesn't reveal which names exist |
| `NOT_LOGGED_IN` | Any other message arrives before a successful logon |
| `ALREADY_LOGGED_IN` | A second Logon arrives on a logged-on session |
| `TIMEOUT` | No logon within the logon timeout (`--logon-timeout`, default 5000 ms) |

Users have a role: `trader`, or `admin`. Admins may also halt and resume
symbols.

**Without a users file** (development mode), logon is optional, and no
session can halt or resume symbols. A Logon is acknowledged whatever its
credentials. Its `owner` field, if not zero, sets the session's participant
id, but only before the session's first order. A session that never sets
one uses its session id.

Tokens travel in clear text, as in most binary exchange protocols. Run the
gateway on a trusted network or behind a TLS terminator.

### Identifiers

| Id | Assigned by | Scope |
|---|---|---|
| `cl_ord_id` | Client | Names an order in requests and reports. Must be unique among the session's **live** orders; a filled or cancelled order's id may be reused |
| `order_id` | Gateway | Exchange order id. Unique, also across restarts when the gateway has a journal. A replace always gets a new one |
| `match_id` | Gateway | One per trade. The same value appears in both sides' `Executed` and in the market data `MdTrade`. Counts from 1 again after a restart |
| `session_id` | Gateway | One per connection. Counts from 1 again after a restart |
| `owner` | Users file (or the client, in development mode) | Participant id for self-trade prevention |

### Leaving, and what the gateway does on its own

- **Cancel on disconnect.** When a session closes for any reason, the
  gateway cancels its resting orders. The cancels appear in market data.
- **Protocol errors.** A malformed message closes the session immediately,
  with no reply.
- **Slow consumers.** If more than 16 MiB of reports are waiting for the
  client to read them, the gateway closes the session.
- **Rate limits** (`--rate N`, `--burst N`). Each session has a token bucket
  of N requests per second. Over the limit:
  - new orders get `Rejected` with reason `RATE_LIMITED`;
  - replaces get `CancelRejected` with `RATE_LIMITED`;
  - admin requests get an `AdminAck` with `RATE_LIMITED`;
  - **cancels always go through** (they still use up tokens), so a
    throttled client can always reduce its risk.

  After `--rate-drop-after` over-limit requests in a row (default 100), the
  gateway closes the session.
- **Restarts.** With a journal (`--journal PATH`), the gateway replays it at
  start-up and then cancels every recovered resting order, because no
  session survives a restart. Clients must reconnect and re-enter orders.

### Pre-trade risk

Each user's orders are checked before they reach the book:

| Limit | Option | Reject reason |
|---|---|---|
| Quantity per order | `max_qty` | `RISK_QTY_LIMIT` |
| Price × quantity per order | `max_notional` | `RISK_NOTIONAL_LIMIT` |
| Resting orders at once, across all the user's sessions | `max_open` | `RISK_OPEN_ORDERS_LIMIT` |

The gateway sets defaults with `--max-order-qty`, `--max-notional` and
`--max-open-orders`; users-file entries may override them. A market order is
valued at the worst price it could reach against the current book. IOC, FOK
and market orders never count toward `max_open`, so they can always reduce
a position. A replace is checked against its new terms.

## 4. Requests and their reports

Reports for a session's requests arrive in the order the requests were
sent. Reports about its resting orders (fills, expiry, self-trade
cancels) can arrive at any time.

### NewOrder

Either:

- `Rejected(cl_ord_id, reason)`, and nothing else; or
- `Accepted(cl_ord_id, order_id, qty, timestamp)`, then one `Executed`
  (`liquidity = REMOVED`) per fill. Then, if part of the order cannot rest,
  `Cancelled(qty = the remainder, reason = NOT_RESTED)`. That covers:
  - the remainder of an IOC or market order;
  - an FOK that could not fill in full (its whole quantity, with no trades);
  - an order stopped by its own self-trade prevention mode.

An order that rests receives, later:

- an `Executed` (`liquidity = ADDED`) each time it is hit;
- `Cancelled(reason = SELF_TRADE)` if another order of the same participant
  removes it through self-trade prevention;
- `Cancelled(reason = EXPIRED)` when a GTD order reaches its expiry time.

An order is finished when it has no quantity left. That happens at
`Rejected`, at `Cancelled`, or at an `Executed` with `leaves_qty = 0`.

Order types and time in force:

| | |
|---|---|
| `LIMIT` + `GTC` | Trades what it can at its price or better; the rest rests |
| `LIMIT` + `IOC` | Trades what it can; the rest is cancelled |
| `LIMIT` + `FOK` | Trades its whole quantity at once, or none of it |
| `LIMIT` + `POST_ONLY` | Rests only; `Rejected(POST_ONLY_WOULD_CROSS)` if any part would trade on entry |
| `LIMIT` + `GTD` | Like GTC until `expire_time` (ns since the epoch, on the gateway's clock, must be in the future) |
| `MARKET` | Trades at any price and never rests; `price` is ignored. GTC and IOC behave alike; FOK is allowed; POST_ONLY and GTD are rejected |

**Icebergs.** `display_qty` greater than 0 and less than `qty` shows only
`display_qty` in market data. The rest is reserve. When the shown part is
filled, the next slice comes from the reserve and joins the back of the
queue. An aggressing iceberg trades its full quantity, and FOK checks count
reserve. A `display_qty` of 0 shows everything.

**Self-trade prevention** (`stp`) decides what happens when the order would
trade against a resting order of the same participant:

| Mode | Effect |
|---|---|
| `NONE` | The trade happens |
| `CANCEL_RESTING` | The resting order is cancelled (`SELF_TRADE`); matching continues |
| `CANCEL_AGGRESSOR` | The incoming order's remainder is cancelled (`NOT_RESTED`) |
| `CANCEL_BOTH` | Both |

Prices and quantities must also fit the instrument's rules when the
gateway runs with `--instruments`. Those rules cover tick size, lot size,
minimum and maximum quantity, a price band for aggressive orders, and a
circuit breaker that halts the symbol.

### Cancel

Either `Cancelled(cl_ord_id, qty = what was left, reason = USER)`, or
`CancelRejected(cl_ord_id, UNKNOWN_ORDER)` if the session has no live order
with that id (it may just have filled).

### Replace

Replace changes a resting limit order's price and quantity. `qty` is the
new **open** quantity, what remains to be filled. Side, time in force,
expiry, iceberg display size and self-trade prevention mode carry over.
`new_cl_ord_id` may equal `orig_cl_ord_id`.

Either:

- `CancelRejected(orig_cl_ord_id, reason)`, and the original order is
  untouched. Reasons include `UNKNOWN_ORDER`, `DUPLICATE_ORDER_ID` (the new
  id is in use), `RATE_LIMITED`, the risk limits and the order rules; or
- `Replaced(orig_cl_ord_id, new_cl_ord_id, order_id, qty)`. From then on
  the order is `new_cl_ord_id`. If the new price crosses, `Executed`
  reports follow under `new_cl_ord_id`.

A replace that **keeps the price and does not increase the quantity** keeps
the order's place in the queue. Any other replace moves it to the back of
the queue at its new price. The new terms are validated in full before the
original order is touched.

### Admin

Admin users only: `HALT` stops trading in a symbol, and `RESUME` restarts
it. While a symbol is halted, new orders and replaces get `MARKET_HALTED`
and only cancels (and GTD expiry) are processed. The reply is always an
`AdminAck`:

| `reason` | Meaning | `status` |
|---|---|---|
| `NONE` | Done | The symbol's status now (unchanged if it already was) |
| `NOT_AUTHORIZED` | The user is not an admin (always the case in development mode) | Unchanged |
| `RATE_LIMITED` | Over the session's rate | Unchanged |
| `UNKNOWN_SYMBOL` | Not a configured instrument (with `--instruments`) | Unchanged |

A halt or resume is journaled like an order, so a halt survives a restart.
It is also published as `MdStatus`. The circuit breaker halts a symbol on
its own, with reason `CIRCUIT_BREAKER`.

## 5. Order entry messages

Offsets are from the start of the message. Bytes 0 to 3 are the
[header](#2-framing).

### Client → gateway

#### Logon `L`

56 bytes.

| Offset | Size | Field | Type | |
|---|---|---|---|---|
| 4 | 16 | `user` | text[16] | Users-file username; may be empty in development mode |
| 20 | 32 | `token` | text[32] | Its token, in clear |
| 52 | 4 | `owner` | u32 | Development mode only: participant id (0 = the session id). Ignored with a users file |

#### NewOrder `N`

64 bytes.

| Offset | Size | Field | Type | |
|---|---|---|---|---|
| 4 | 8 | `cl_ord_id` | u64 | |
| 12 | 16 | `symbol` | text[16] | |
| 28 | 1 | `side` | u8 [Side](#7-enumerations) | |
| 29 | 1 | `ord_type` | u8 [OrdType](#7-enumerations) | |
| 30 | 1 | `tif` | u8 [TimeInForce](#7-enumerations) | |
| 31 | 1 | `stp` | u8 [StpMode](#7-enumerations) | |
| 32 | 8 | `price` | i64 | Limit price in ticks; ignored for a market order |
| 40 | 8 | `qty` | u64 | Total quantity |
| 48 | 8 | `display_qty` | u64 | Iceberg: the quantity shown (0 = all) |
| 56 | 8 | `expire_time` | u64 | GTD only: expiry, ns since the epoch; otherwise 0 |

Note that the four one-byte enums come before `price`.

#### Cancel `X`

12 bytes.

| Offset | Size | Field | Type |
|---|---|---|---|
| 4 | 8 | `cl_ord_id` | u64 |

#### Replace `R`

36 bytes.

| Offset | Size | Field | Type | |
|---|---|---|---|---|
| 4 | 8 | `orig_cl_ord_id` | u64 | The order to change |
| 12 | 8 | `new_cl_ord_id` | u64 | Its id from now on (may be the same) |
| 20 | 8 | `price` | i64 | New price |
| 28 | 8 | `qty` | u64 | New open quantity |

#### Admin `H`

21 bytes.

| Offset | Size | Field | Type |
|---|---|---|---|
| 4 | 16 | `symbol` | text[16] |
| 20 | 1 | `action` | u8 [AdminAction](#7-enumerations) |

### Gateway → client

#### LogonAck `l`

12 bytes.

| Offset | Size | Field | Type | |
|---|---|---|---|---|
| 4 | 4 | `session_id` | u32 | |
| 8 | 4 | `owner` | u32 | The participant id on this session's orders |

#### LogonRejected `j`

5 bytes; the gateway then closes the connection.

| Offset | Size | Field | Type |
|---|---|---|---|
| 4 | 1 | `reason` | u8 [LogonRejectReason](#7-enumerations) |

#### AdminAck `h`

23 bytes.

| Offset | Size | Field | Type | |
|---|---|---|---|---|
| 4 | 16 | `symbol` | text[16] | As requested |
| 20 | 1 | `action` | u8 AdminAction | As requested |
| 21 | 1 | `reason` | u8 [RejectReason](#8-reject-reasons) | `NONE` if done |
| 22 | 1 | `status` | u8 TradingStatus | The symbol's status after the request |

#### Accepted `A`

36 bytes.

| Offset | Size | Field | Type | |
|---|---|---|---|---|
| 4 | 8 | `cl_ord_id` | u64 | |
| 12 | 8 | `order_id` | u64 | Exchange order id |
| 20 | 8 | `qty` | u64 | As ordered |
| 28 | 8 | `timestamp` | u64 | When the gateway processed it |

#### Rejected `J`

13 bytes.

| Offset | Size | Field | Type |
|---|---|---|---|
| 4 | 8 | `cl_ord_id` | u64 |
| 12 | 1 | `reason` | u8 [RejectReason](#8-reject-reasons) |

#### Executed `E`

45 bytes; one per fill.

| Offset | Size | Field | Type | |
|---|---|---|---|---|
| 4 | 8 | `cl_ord_id` | u64 | |
| 12 | 8 | `match_id` | u64 | Same in both sides' reports and in `MdTrade` |
| 20 | 8 | `price` | i64 | The resting order's price |
| 28 | 8 | `qty` | u64 | This fill |
| 36 | 8 | `leaves_qty` | u64 | Still open after it (0: finished) |
| 44 | 1 | `liquidity` | u8 [Liquidity](#7-enumerations) | `ADDED` for the resting side, `REMOVED` for the aggressor |

#### Cancelled `C`

21 bytes.

| Offset | Size | Field | Type | |
|---|---|---|---|---|
| 4 | 8 | `cl_ord_id` | u64 | |
| 12 | 8 | `qty` | u64 | Quantity removed |
| 20 | 1 | `reason` | u8 [CancelReason](#7-enumerations) | |

#### Replaced `U`

36 bytes.

| Offset | Size | Field | Type | |
|---|---|---|---|---|
| 4 | 8 | `orig_cl_ord_id` | u64 | |
| 12 | 8 | `new_cl_ord_id` | u64 | |
| 20 | 8 | `order_id` | u64 | The new exchange order id |
| 28 | 8 | `qty` | u64 | New open quantity |

#### CancelRejected `K`

13 bytes; the reply to a failed Cancel or Replace.

| Offset | Size | Field | Type | |
|---|---|---|---|---|
| 4 | 8 | `cl_ord_id` | u64 | The cancel's `cl_ord_id`, or the replace's `orig_cl_ord_id` |
| 12 | 1 | `reason` | u8 [RejectReason](#8-reject-reasons) | |

## 6. Market data

The gateway publishes market data as UDP datagrams to one address
(`--md HOST:PORT`). The address may be unicast, or a multicast group
(224.0.0.0/4), with the hop limit set by `--md-ttl` (default 1). Market data
is public: it has no session, no logon and no participant ids.

### Packets

Each datagram is a 16-byte packet header followed by exactly `count`
messages. Datagrams are at most 1400 bytes, so they fit a 1500-byte
Ethernet MTU.

| Offset | Size | Field | Type | |
|---|---|---|---|---|
| 0 | 8 | `seq` | u64 | Sequence number of the packet's first message |
| 8 | 2 | `count` | u16 | Messages in the packet |
| 10 | 6 | `reserved` | | All zero |

Messages are numbered consecutively from 1, across packets. A packet whose
`seq` is above the expected one means `seq - expected` messages were lost.
The feed is best effort: there is no retransmission, so a receiver that
needs the current state after a loss uses the next `MdTob` of each symbol.
`seq` restarts at 1 when the gateway restarts. A packet that is malformed
in any way (a wrong count, trailing bytes, an order entry message, a
non-zero reserved byte) should be dropped whole.

A packet carries the messages from one batch of the gateway's work, in the
order they happened. A batch is, for example, all the requests read from a
session at once, or one round of GTD expiries. A batch that doesn't fit one
datagram continues in the next. For each request, its trades come first,
then the new top of book, then any status change.

### Messages

#### MdTrade `t`

53 bytes; one per trade.

| Offset | Size | Field | Type | |
|---|---|---|---|---|
| 4 | 8 | `timestamp` | u64 | |
| 12 | 16 | `symbol` | text[16] | |
| 28 | 8 | `price` | i64 | |
| 36 | 8 | `qty` | u64 | |
| 44 | 1 | `aggressor` | u8 Side | The side that took liquidity |
| 45 | 8 | `match_id` | u64 | As in the two `Executed` reports |

#### MdTob `q`

60 bytes. Sent whenever a symbol's best bid or offer changes, in price or
in the quantity shown.

| Offset | Size | Field | Type | |
|---|---|---|---|---|
| 4 | 8 | `timestamp` | u64 | |
| 12 | 16 | `symbol` | text[16] | |
| 28 | 8 | `bid_price` | i64 | 0 when there are no bids |
| 36 | 8 | `bid_qty` | u64 | Shown quantity at the best bid; 0 when there are no bids |
| 44 | 8 | `ask_price` | i64 | 0 when there are no asks |
| 52 | 8 | `ask_qty` | u64 | 0 when there are no asks |

Iceberg reserve is not included in the quantities.

#### MdStatus `s`

30 bytes; sent when a symbol is halted or resumes.

| Offset | Size | Field | Type |
|---|---|---|---|
| 4 | 8 | `timestamp` | u64 |
| 12 | 16 | `symbol` | text[16] |
| 28 | 1 | `status` | u8 [TradingStatus](#7-enumerations) |
| 29 | 1 | `reason` | u8 [HaltReason](#7-enumerations) |

## 7. Enumerations

All are `u8`. Values not listed are invalid.

| Enum | Values |
|---|---|
| Side | `0` BUY, `1` SELL |
| OrdType | `0` LIMIT, `1` MARKET |
| TimeInForce | `0` GTC, `1` IOC, `2` FOK, `3` POST_ONLY, `4` GTD |
| StpMode | `0` NONE, `1` CANCEL_RESTING, `2` CANCEL_AGGRESSOR, `3` CANCEL_BOTH |
| TradingStatus | `0` TRADING, `1` HALTED |
| HaltReason | `0` NONE, `1` ADMIN, `2` CIRCUIT_BREAKER |
| Liquidity | `'A'` (65) ADDED, `'R'` (82) REMOVED |
| CancelReason | `'U'` (85) USER, `'I'` (73) NOT_RESTED, `'S'` (83) SELF_TRADE, `'E'` (69) EXPIRED, `'D'` (68) DISCONNECT |
| LogonRejectReason | `'C'` (67) BAD_CREDENTIALS, `'N'` (78) NOT_LOGGED_IN, `'A'` (65) ALREADY_LOGGED_IN, `'T'` (84) TIMEOUT |
| AdminAction | `'H'` (72) HALT, `'R'` (82) RESUME |

`DISCONNECT` is defined, but no client ever receives it: it describes
orders cancelled because their session is gone.

## 8. Reject reasons

`RejectReason` is used by `Rejected`, `CancelRejected` and `AdminAck`.

| Value | Name | When |
|---|---|---|
| 0 | `NONE` | No error (`AdminAck` only) |
| 1 | `INVALID_QUANTITY` | Quantity 0, or outside the instrument's minimum and maximum |
| 2 | `INVALID_PRICE` | A limit or replace price of 0 or less |
| 3 | `INVALID_TIME_IN_FORCE` | A combination that is not allowed, such as POST_ONLY or GTD on a market order |
| 4 | `DUPLICATE_ORDER_ID` | The `cl_ord_id` (or a replace's new id) is already live on the session |
| 5 | `UNKNOWN_ORDER` | The session has no live order with that `cl_ord_id` |
| 6 | `POST_ONLY_WOULD_CROSS` | A post-only order would trade on entry |
| 7 | `INVALID_DISPLAY_QUANTITY` | `display_qty` above `qty`, or on an order that cannot rest |
| 8 | `INVALID_EXPIRE_TIME` | GTD without a future expiry, or an expiry on an order that is not GTD |
| 9 | `INVALID_TICK_SIZE` | Price not a multiple of the instrument's tick size |
| 10 | `INVALID_LOT_SIZE` | Quantity not a multiple of the instrument's lot size |
| 11 | `UNKNOWN_SYMBOL` | Not a configured instrument (only with `--instruments`) |
| 12 | `PRICE_OUT_OF_BAND` | An aggressive price beyond the instrument's price band |
| 13 | `MARKET_HALTED` | The symbol is halted; only cancels are accepted |
| 14 | `NOT_AUTHORIZED` | Admin request from a user without the admin role |
| 15 | `RATE_LIMITED` | Over the session's request rate |
| 16 | `RISK_QTY_LIMIT` | Quantity above the user's `max_qty` |
| 17 | `RISK_NOTIONAL_LIMIT` | Price × quantity above the user's `max_notional` |
| 18 | `RISK_OPEN_ORDERS_LIMIT` | The user already has `max_open` resting orders |

## 9. Worked example

Captured from a gateway in development mode, with market data sent to a
local port. Bytes are in hex.

The client logs on and chooses participant id 7:

```
Logon       38 00 4c 00                                  length 56, 'L'
            00 × 16                                      user  (empty)
            00 × 32                                      token (empty)
            07 00 00 00                                  owner 7

LogonAck    0c 00 6c 00                                  length 12, 'l'
            01 00 00 00                                  session_id 1
            07 00 00 00                                  owner 7
```

It buys 100 AAPL at 150.25 (15025 ticks = 0x3ab1), GTC:

```
NewOrder    40 00 4e 00                                  length 64, 'N'
            01 00 00 00 00 00 00 00                      cl_ord_id 1
            41 41 50 4c 00 00 00 00 00 00 00 00 00 00 00 00   symbol "AAPL"
            00 00 00 00                                  side BUY, LIMIT, GTC, STP NONE
            b1 3a 00 00 00 00 00 00                      price 15025
            64 00 00 00 00 00 00 00                      qty 100
            00 00 00 00 00 00 00 00                      display_qty 0
            00 00 00 00 00 00 00 00                      expire_time 0

Accepted    24 00 41 00                                  length 36, 'A'
            01 00 00 00 00 00 00 00                      cl_ord_id 1
            01 00 00 00 00 00 00 00                      order_id 1
            64 00 00 00 00 00 00 00                      qty 100
            f0 41 de 66 bf 8f ee 18                      timestamp
```

The order rests, so the best bid changes. The datagram holds one message:

```
packet      01 00 00 00 00 00 00 00                      seq 1
            01 00                                        count 1
            00 00 00 00 00 00                            reserved
MdTob       3c 00 71 00                                  length 60, 'q'
            f0 41 de 66 bf 8f ee 18                      timestamp
            41 41 50 4c 00 00 00 00 00 00 00 00 00 00 00 00   symbol "AAPL"
            b1 3a 00 00 00 00 00 00                      bid_price 15025
            64 00 00 00 00 00 00 00                      bid_qty 100
            00 00 00 00 00 00 00 00                      ask_price 0 (no asks)
            00 00 00 00 00 00 00 00                      ask_qty 0
```

The next packet will have `seq` 2.
