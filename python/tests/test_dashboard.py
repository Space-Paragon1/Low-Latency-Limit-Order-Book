"""The dashboard: its state built from market data, its HTTP endpoints and
event stream, and the docker compose demo's pieces (gateway, bots,
dashboard) running together."""

import argparse
import http.client
import json
import re
import socket
import time
import unittest

from lobclient import HaltReason, MdStatus, MdTob, MdTrade, Side, TradingStatus, encode_packet
from lobclient.bots import Bots, parse_symbols
from lobclient.dashboard import Dashboard, MarketState

from .harness import ROOT, Gateway

T0 = 1_796_000_000_000_000_000  # ns since the epoch


def trade(symbol, price, qty, side=Side.BUY, ms=0, match_id=1):
    return MdTrade(T0 + ms * 1_000_000, symbol, price, qty, side, match_id)


def tob(symbol, bid, bid_qty, ask, ask_qty):
    return MdTob(T0, symbol, bid, bid_qty, ask, ask_qty)


def eventually(check, timeout=5.0):
    """Polls check() until it returns something truthy, which it returns."""
    deadline = time.monotonic() + timeout
    while True:
        result = check()
        if result or time.monotonic() > deadline:
            return result
        time.sleep(0.02)


class MarketStateTest(unittest.TestCase):
    def test_top_of_book_trades_and_status(self):
        s = MarketState()
        s.apply(tob("AAA", 9900, 5, 10100, 7))
        s.apply(trade("AAA", 10050, 3, Side.BUY, ms=1))
        s.apply(trade("AAA", 10100, 2, Side.SELL, ms=2))
        s.apply(trade("AAA", 10000, 4, Side.BUY, ms=3))
        s.apply(MdStatus(T0, "AAA", TradingStatus.HALTED, HaltReason.ADMIN))
        snap = s.snapshot()
        row = snap["symbols"][0]
        self.assertEqual({k: row[k] for k in ("bid", "bid_qty", "ask", "ask_qty")},
                         {"bid": 9900, "bid_qty": 5, "ask": 10100, "ask_qty": 7})
        self.assertEqual({k: row[k] for k in ("first", "last", "last_qty", "high", "low", "volume", "trades")},
                         {"first": 10050, "last": 10000, "last_qty": 4, "high": 10100, "low": 10000,
                          "volume": 9, "trades": 3})
        self.assertEqual((row["status"], row["halt_reason"]), ("HALTED", "ADMIN"))
        ms = T0 // 1_000_000
        self.assertEqual(snap["history"], {"AAA": [[ms + 1, 10050], [ms + 2, 10100], [ms + 3, 10000]]})
        self.assertEqual([(t["n"], t["side"], t["price"], t["qty"]) for t in snap["tape"]],
                         [(1, "BUY", 10050, 3), (2, "SELL", 10100, 2), (3, "BUY", 10000, 4)])
        self.assertEqual(snap["tape"][0]["t"], ms + 1)
        self.assertEqual({k: snap["stats"][k] for k in ("messages", "trades", "symbols")},
                         {"messages": 5, "trades": 3, "symbols": 1})
        self.assertEqual(snap["ticks_per_unit"], 100)
        json.dumps(snap)  # serialisable as is

    def test_an_empty_side_has_no_price(self):
        s = MarketState()
        s.apply(tob("AAA", 9900, 5, 10100, 7))
        s.apply(tob("AAA", 9900, 0, 10100, 7))
        row = s.snapshot()["symbols"][0]
        self.assertEqual((row["bid"], row["bid_qty"], row["ask"]), (None, 0, 10100))

    def test_symbols_are_sorted_and_the_tape_and_history_are_bounded(self):
        s = MarketState(tape_size=3, history_size=2)
        for i, sym in enumerate(["CCC", "AAA", "BBB", "AAA", "AAA"]):
            s.apply(trade(sym, 100 + i, 1, ms=i))
        snap = s.snapshot()
        self.assertEqual([r["symbol"] for r in snap["symbols"]], ["AAA", "BBB", "CCC"])
        self.assertEqual([t["n"] for t in snap["tape"]], [3, 4, 5])
        self.assertEqual([p for _, p in snap["history"]["AAA"]], [103, 104])

    def test_delta_holds_only_what_changed(self):
        s = MarketState()
        s.apply(tob("AAA", 1, 1, 2, 1))
        s.apply(tob("BBB", 1, 1, 2, 1))
        snap = s.snapshot()
        s.apply(trade("BBB", 2, 5))
        d = s.delta(snap["version"], snap["last_trade"])
        self.assertEqual([r["symbol"] for r in d["symbols"]], ["BBB"])
        self.assertEqual([(t["symbol"], t["qty"]) for t in d["trades"]], [("BBB", 5)])
        self.assertEqual((d["version"], d["last_trade"]), (s.version, 1))
        again = s.delta(d["version"], d["last_trade"])
        self.assertEqual((again["symbols"], again["trades"]), ([], []))
        self.assertEqual(again["stats"]["trades"], 1)

    def test_a_reader_that_fell_behind_gets_none(self):
        s = MarketState(recent_trades=3)
        for i in range(5):
            s.apply(trade("AAA", 100, 1, ms=i))
        self.assertIsNone(s.delta(0, 0))  # trades 1 and 2 are gone
        self.assertIsNone(s.delta(0, 1))
        self.assertEqual([t["n"] for t in s.delta(0, 2)["trades"]], [3, 4, 5])
        self.assertEqual(s.delta(s.version, 5)["trades"], [])

    def test_wait(self):
        s = MarketState()
        self.assertEqual(s.wait(0, timeout=0.01), 0)  # nothing happened
        s.apply(tob("AAA", 1, 1, 2, 1))
        self.assertEqual(s.wait(0, timeout=5), 1)  # returns at once
        s.count_error()
        self.assertEqual((s.version, s.errors), (2, 1))


class DashboardServerTest(unittest.TestCase):
    def setUp(self):
        self.dash = Dashboard(md_port=0, http=("127.0.0.1", 0), update_interval=0.05).start()
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.seq = 1

    def tearDown(self):
        self.sock.close()
        self.dash.stop()

    def send(self, *msgs, seq=None):
        if seq is not None:
            self.seq = seq
        self.sock.sendto(encode_packet(self.seq, list(msgs)), ("127.0.0.1", self.dash.md_port))
        self.seq += len(msgs)

    def get(self, path):
        conn = http.client.HTTPConnection("127.0.0.1", self.dash.http_port, timeout=5)
        try:
            conn.request("GET", path)
            r = conn.getresponse()
            return r.status, r.getheader("Content-Type"), r.read()
        finally:
            conn.close()

    def snapshot(self):
        return json.loads(self.get("/snapshot")[2])

    def test_page(self):
        status, ctype, body = self.get("/")
        self.assertEqual((status, ctype), (200, "text/html; charset=utf-8"))
        self.assertIn(b"<title>LOB Market Data</title>", body)
        self.assertIn(b'new EventSource("events")', body)
        self.assertNotRegex(body, rb"<(script|link)[^>]+(src|href)=\"https?:")  # works offline

    def test_health_and_unknown_paths(self):
        self.assertEqual(self.get("/healthz")[::2], (200, b"ok\n"))
        self.assertEqual(self.get("/nope")[0], 404)

    def test_snapshot_reflects_market_data(self):
        self.send(tob("SNAP", 9900, 5, 10100, 7), trade("SNAP", 10100, 3))
        snap = eventually(lambda: (s := self.snapshot())["stats"]["trades"] and s)
        self.assertEqual(snap["symbols"][0]["symbol"], "SNAP")
        self.assertEqual((snap["symbols"][0]["bid"], snap["symbols"][0]["last"]), (9900, 10100))
        self.assertEqual(snap["stats"]["messages"], 2)

    def test_gaps_and_malformed_datagrams_are_counted(self):
        self.send(tob("GAP", 1, 1, 2, 1), seq=1)
        self.send(tob("GAP", 1, 1, 3, 1), seq=5)  # 2, 3 and 4 were lost
        self.sock.sendto(b"not a packet", ("127.0.0.1", self.dash.md_port))
        stats = eventually(lambda: (s := self.snapshot()["stats"])["errors"] and s)
        self.assertEqual((stats["gaps"], stats["errors"], stats["messages"]), (3, 1, 2))

    def events(self):
        """The /events stream as (name, data) pairs; ": keepalive" lines as
        ("keepalive", None)."""
        conn = http.client.HTTPConnection("127.0.0.1", self.dash.http_port, timeout=5)
        conn.request("GET", "/events")
        r = conn.getresponse()
        self.assertEqual((r.status, r.getheader("Content-Type")), (200, "text/event-stream"))
        name = None
        try:
            while True:
                line = r.readline().decode()
                if line.startswith(": keepalive"):
                    yield "keepalive", None
                elif line.startswith("event: "):
                    name = line[7:].strip()
                elif line.startswith("data: "):
                    yield name, json.loads(line[6:])
        finally:
            conn.close()

    def test_event_stream_sends_a_snapshot_then_coalesced_updates(self):
        self.send(tob("EVT", 100, 1, 101, 1))
        eventually(lambda: self.snapshot()["stats"]["messages"])
        self.dash.httpd.update_interval = 0.3  # wide enough to hold the whole burst
        stream = self.events()
        name, snap = next(stream)
        self.assertEqual(name, "snapshot")
        self.assertEqual([r["symbol"] for r in snap["symbols"]], ["EVT"])

        for i in range(60):
            self.send(trade("EVT", 100 + i % 2, 1, ms=i, match_id=i + 1))
        seen, updates = [], 0
        while len(seen) < 60:
            name, data = next(stream)
            self.assertEqual(name, "update")
            updates += 1
            seen += [t["n"] for t in data["trades"]]
            self.assertTrue(all(r["symbol"] == "EVT" for r in data["symbols"]))
        self.assertEqual(seen, list(range(1, 61)))  # every trade, once, in order
        self.assertLessEqual(updates, 3)  # the burst is coalesced

    def test_event_stream_keepalive(self):
        self.dash.httpd.keepalive = 0.1
        stream = self.events()
        self.assertEqual(next(stream)[0], "snapshot")
        self.assertEqual(next(stream), ("keepalive", None))

    def test_a_stream_that_fell_behind_gets_a_new_snapshot(self):
        self.dash.state = state = MarketState(recent_trades=2)
        self.dash.httpd.state = state
        stream = self.events()
        self.assertEqual(next(stream)[0], "snapshot")
        for i in range(3):
            state.apply(trade("LAG", 100, 1, ms=i))
        name, data = next(stream)
        self.assertEqual(name, "snapshot")
        self.assertEqual(data["last_trade"], 3)


DEMO_USERS = ROOT / "demo" / "users.csv"
MAKER, TAKER = ("maker", "demo-maker-token"), ("taker", "demo-taker-token")


class DemoTest(unittest.TestCase):
    """What `docker compose up` runs, as local processes: the gateway sends
    market data to the dashboard, the bots trade on the gateway."""

    def test_compose_file_uses_the_demo_accounts(self):
        compose = (ROOT / "docker-compose.yml").read_text()
        for user, tok in (MAKER, TAKER):
            self.assertIn(f"{user}:{tok}", compose)
        self.assertIn("demo/users.csv", compose)

    def test_bots_trade_and_the_dashboard_sees_every_trade(self):
        with Dashboard(md_port=0, http=("127.0.0.1", 0)) as dash:
            gw = Gateway(users=DEMO_USERS, md_port=dash.md_port)
            try:
                markets = parse_symbols("AAA=100.00,BBB=25.50")
                with Bots(("127.0.0.1", gw.port), markets, MAKER, TAKER, speed=4, seed=7) as bots:
                    def ready():
                        rows = dash.state.snapshot()["symbols"]
                        return len(rows) == 2 and all(r["trades"] >= 5 and r["bid"] and r["ask"] for r in rows)
                    self.assertTrue(eventually(ready, timeout=20), dash.state.snapshot()["symbols"])
                    snap = dash.state.snapshot()
                    self.assertEqual({t["side"] for t in snap["tape"]}, {"BUY", "SELL"})
                    for r in snap["symbols"]:
                        self.assertLess(r["bid"], r["ask"])  # the maker's quotes never cross
                        self.assertLess(abs(r["last"] - {"AAA": 10000, "BBB": 2550}[r["symbol"]]),
                                        {"AAA": 500, "BBB": 130}[r["symbol"]])
            finally:
                code, out = gw.stop()
            self.assertEqual(code, 0, out)
            self.assertFalse(bots.failed())
            for bot in (bots.maker, bots.taker):
                self.assertGreater(bot.stats.fills, 0, bot.name)
                self.assertEqual((bot.stats.rejects, bot.stats.self_trades, bot.stats.reconnects), (0, 0, 0),
                                 bot.name)
            # The maker's view of its own quotes stays accurate: it forgets
            # orders once they are filled or cancelled (else it would grow
            # without bound, and cancel orders that are already gone, which
            # otherwise happens only when a cancel races a fill).
            maker = bots.maker
            self.assertLessEqual(len(maker.orders), 4 * maker.levels * len(markets))
            self.assertLessEqual(maker.stats.cancel_rejects, maker.stats.fills // 5, maker.stats)
            # Every trade the gateway made reached the dashboard.
            trades = int(re.search(r"(\d+) trades", out).group(1))
            self.assertGreater(trades, 0)
            stats = eventually(lambda: (s := dash.state.snapshot()["stats"])["trades"] == trades and s, timeout=2)
            self.assertTrue(stats, f"gateway made {trades} trades, dashboard saw {dash.state.trades}")
            self.assertEqual((stats["gaps"], stats["errors"]), (0, 0))

    def test_a_bot_with_a_bad_token_gives_up(self):
        with Dashboard(md_port=0, http=("127.0.0.1", 0)) as dash:
            gw = Gateway(users=DEMO_USERS, md_port=dash.md_port)
            try:
                with Bots(("127.0.0.1", gw.port), parse_symbols("AAA=1"), ("maker", "wrong"), TAKER) as bots:
                    self.assertTrue(eventually(bots.failed))
                self.assertIn("BAD_CREDENTIALS", bots.maker.error)
                self.assertIsNone(bots.taker.error)
            finally:
                gw.stop()


class ParseSymbolsTest(unittest.TestCase):
    def test_parse(self):
        self.assertEqual([(m.symbol, m.anchor) for m in parse_symbols("AAPL=190.25, MSFT=420")],
                         [("AAPL", 19025), ("MSFT", 42000)])
        for bad in ["", "AAPL", "=1", "AAPL=x", "AAPL=0", "AAPL=1.001"]:
            with self.subTest(bad), self.assertRaises(argparse.ArgumentTypeError):
                parse_symbols(bad)


if __name__ == "__main__":
    unittest.main()
