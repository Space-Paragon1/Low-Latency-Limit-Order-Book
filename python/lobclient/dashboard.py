"""Live market data dashboard for lob_gateway (standard library only).

    python -m lobclient.dashboard --md-port 30001 --http 127.0.0.1:8080

Start the gateway with ``--md <this host>:30001``, then open
http://127.0.0.1:8080/.  The dashboard receives the gateway's market data
datagrams and serves them to browsers:

    /           the page: top of book per symbol, a trade tape, a price chart
    /snapshot   the current state as JSON
    /events     Server-Sent Events: a "snapshot" event, then "update" events
                with only what changed (at most ten a second per browser)
    /healthz    200 "ok"

Prices are integer ticks, as on the wire (``ticks_per_unit`` in the JSON
says how many make one currency unit); times are milliseconds since the Unix
epoch, from the gateway's clock.
"""

from __future__ import annotations

import argparse
import json
import pathlib
import signal
import sys
import threading
import time
from collections import deque
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from typing import Any, Deque, Dict, List, Optional, Tuple

from .client import MarketDataReceiver
from .protocol import MdStatus, MdTob, MdTrade, Message, ProtocolError

PAGE = pathlib.Path(__file__).with_name("dashboard.html")
TICKS_PER_UNIT = 100

Json = Dict[str, Any]


class MarketState:
    """What the dashboard shows, built from market data messages.

    Thread-safe: a feed thread calls apply(), any number of threads read.
    Every change bumps ``version``; each symbol's row records the version
    that last changed it and each trade gets a sequence number ``n``, so a
    reader that has seen version v and trade n can ask delta(v, n) for just
    what is new.
    """

    def __init__(self, tape_size: int = 50, history_size: int = 600, recent_trades: int = 2000) -> None:
        self._cond = threading.Condition()
        self._rows: Dict[str, Json] = {}
        self._history: Dict[str, Deque[Tuple[int, int]]] = {}  # symbol -> (time ms, price)
        self._trades: Deque[Json] = deque(maxlen=recent_trades)
        self._tape_size = tape_size
        self._history_size = history_size
        self.version = 0
        self.messages = 0
        self.trades = 0
        self.gaps = 0
        self.errors = 0  # malformed datagrams
        self.started_ms = int(time.time() * 1000)

    # ── Writing (the feed thread) ────────────────────────────────────────────

    def apply(self, msg: Message, gaps: Optional[int] = None) -> None:
        with self._cond:
            self.version += 1
            self.messages += 1
            if gaps is not None:
                self.gaps = gaps
            if isinstance(msg, (MdTrade, MdTob, MdStatus)):
                row = self._row(msg.symbol)
                if isinstance(msg, MdTrade):
                    self._trade(row, msg)
                elif isinstance(msg, MdTob):
                    row.update(bid=msg.bid_price if msg.bid_qty else None, bid_qty=msg.bid_qty,
                               ask=msg.ask_price if msg.ask_qty else None, ask_qty=msg.ask_qty)
                else:
                    row.update(status=msg.status.name, halt_reason=msg.reason.name)
                row["v"] = self.version
            self._cond.notify_all()

    def count_error(self) -> None:
        with self._cond:
            self.version += 1
            self.errors += 1
            self._cond.notify_all()

    def _row(self, symbol: str) -> Json:
        row = self._rows.get(symbol)
        if row is None:
            row = self._rows[symbol] = {
                "symbol": symbol, "bid": None, "bid_qty": 0, "ask": None, "ask_qty": 0,
                "last": None, "last_qty": 0, "first": None, "high": None, "low": None,
                "volume": 0, "trades": 0, "status": "TRADING", "halt_reason": "NONE", "v": 0,
            }
            self._history[symbol] = deque(maxlen=self._history_size)
        return row

    def _trade(self, row: Json, msg: MdTrade) -> None:
        t = msg.timestamp // 1_000_000
        self.trades += 1
        self._trades.append({"n": self.trades, "t": t, "symbol": msg.symbol, "price": msg.price,
                             "qty": msg.qty, "side": msg.aggressor.name})
        self._history[msg.symbol].append((t, msg.price))
        if row["first"] is None:
            row["first"] = row["high"] = row["low"] = msg.price
        row.update(last=msg.price, last_qty=msg.qty, high=max(row["high"], msg.price),
                   low=min(row["low"], msg.price), volume=row["volume"] + msg.qty, trades=row["trades"] + 1)

    # ── Reading (any thread) ─────────────────────────────────────────────────

    def wait(self, version: int, timeout: float) -> int:
        """Waits until the state moves past `version` (or the timeout passes)
        and returns the current version."""
        with self._cond:
            self._cond.wait_for(lambda: self.version != version, timeout)
            return self.version

    def snapshot(self) -> Json:
        with self._cond:
            trades = list(self._trades)
            return {
                "version": self.version,
                "last_trade": self.trades,
                "ticks_per_unit": TICKS_PER_UNIT,
                "symbols": [dict(self._rows[s]) for s in sorted(self._rows)],
                "tape": trades[-self._tape_size:],
                "history": {s: [list(p) for p in h] for s, h in self._history.items()},
                "stats": self._stats(),
            }

    def delta(self, version: int, last_trade: int) -> Optional[Json]:
        """What changed since `version` and trade `last_trade`; None if the
        reader fell so far behind that trades it has not seen were dropped
        (it should take a new snapshot)."""
        with self._cond:
            if last_trade < self.trades and (not self._trades or self._trades[0]["n"] > last_trade + 1):
                return None
            return {
                "version": self.version,
                "last_trade": self.trades,
                "symbols": [dict(r) for _, r in sorted(self._rows.items()) if r["v"] > version],
                "trades": [t for t in self._trades if t["n"] > last_trade],
                "stats": self._stats(),
            }

    def _stats(self) -> Json:
        return {"messages": self.messages, "trades": self.trades, "gaps": self.gaps, "errors": self.errors,
                "symbols": len(self._rows), "started": self.started_ms}


class _Server(ThreadingHTTPServer):
    daemon_threads = True  # streams end with the process
    state: MarketState
    page: bytes
    stopping: threading.Event
    update_interval: float
    keepalive: float


class _Handler(BaseHTTPRequestHandler):
    server: _Server
    protocol_version = "HTTP/1.1"

    def do_GET(self) -> None:  # noqa: N802 (the http.server naming)
        path = self.path.split("?", 1)[0]
        if path in ("/", "/index.html"):
            self._send(200, "text/html; charset=utf-8", self.server.page)
        elif path == "/snapshot":
            self._send(200, "application/json", json.dumps(self.server.state.snapshot()).encode())
        elif path == "/events":
            self._events()
        elif path == "/healthz":
            self._send(200, "text/plain", b"ok\n")
        else:
            self._send(404, "text/plain", b"not found\n")

    def _send(self, code: int, content_type: str, body: bytes) -> None:
        self.send_response(code)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def _events(self) -> None:
        self.close_connection = True
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Accel-Buffering", "no")  # for nginx in front
        self.end_headers()
        state, srv = self.server.state, self.server
        try:
            snap = state.snapshot()
            self._event("snapshot", snap)
            version, last_trade = snap["version"], snap["last_trade"]
            quiet_since = time.monotonic()
            while not srv.stopping.is_set():
                if state.wait(version, timeout=min(1.0, srv.keepalive)) == version:
                    if time.monotonic() - quiet_since >= srv.keepalive:
                        self.wfile.write(b": keepalive\n\n")  # keeps proxies from timing out
                        quiet_since = time.monotonic()
                    continue
                time.sleep(srv.update_interval)  # coalesce a burst into one update
                delta = state.delta(version, last_trade)
                if delta is None:
                    delta = state.snapshot()
                    self._event("snapshot", delta)
                else:
                    self._event("update", delta)
                version, last_trade = delta["version"], delta["last_trade"]
                quiet_since = time.monotonic()
        except (BrokenPipeError, ConnectionResetError):
            pass  # the browser went away

    def _event(self, name: str, data: Json) -> None:
        self.wfile.write(b"event: " + name.encode() + b"\ndata: " + json.dumps(data).encode() + b"\n\n")

    def log_message(self, format: str, *args: Any) -> None:  # noqa: A002 (the base class's name)
        pass  # one line per request is noise here


class Dashboard:
    """The market data feed plus the web server.

        with Dashboard(md_port=0, http=("127.0.0.1", 0)) as dash:
            print(dash.md_port, dash.http_port)   # point the gateway's --md here
    """

    def __init__(self, md_port: int = 30001, md_host: str = "127.0.0.1", http: Tuple[str, int] = ("127.0.0.1", 8080),
                 group: Optional[str] = None, update_interval: float = 0.1, keepalive: float = 15.0) -> None:
        self.state = MarketState()
        self.md = MarketDataReceiver(md_port, md_host, group)
        try:
            self.httpd = _Server(http, _Handler)
        except OSError:
            self.md.close()
            raise
        self.httpd.state = self.state
        self.httpd.page = PAGE.read_bytes()
        self.httpd.stopping = threading.Event()
        self.httpd.update_interval = update_interval
        self.httpd.keepalive = keepalive
        self.md_port: int = self.md.port
        self.http_port: int = self.httpd.server_address[1]
        self._threads: List[threading.Thread] = []

    def start(self) -> "Dashboard":
        for target, name in ((self._feed, "md-feed"), (self.httpd.serve_forever, "http")):
            t = threading.Thread(target=target, name=name, daemon=True)
            t.start()
            self._threads.append(t)
        return self

    def _feed(self) -> None:
        while not self.httpd.stopping.is_set():
            try:
                msg = self.md.next_message(timeout=0.2)
            except ProtocolError:
                self.state.count_error()
                continue
            if msg is not None:
                self.state.apply(msg, gaps=self.md.gaps)

    def stop(self) -> None:
        self.httpd.stopping.set()
        if self._threads:
            self.httpd.shutdown()
        for t in self._threads:
            t.join()
        self.httpd.server_close()
        self.md.close()

    def __enter__(self) -> "Dashboard":
        return self.start()

    def __exit__(self, *exc: object) -> None:
        self.stop()


def _host_port(text: str) -> Tuple[str, int]:
    host, sep, port = text.rpartition(":")
    if not sep or not port.isdigit() or int(port) > 65535:
        raise argparse.ArgumentTypeError(f"expected HOST:PORT, got {text!r}")
    return host or "0.0.0.0", int(port)


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(prog="python -m lobclient.dashboard", description=__doc__.split("\n\n")[0])
    ap.add_argument("--md-port", type=int, default=30001, help="UDP port for market data (default 30001)")
    ap.add_argument("--md-bind", default="127.0.0.1", help="address to receive market data on (default 127.0.0.1)")
    ap.add_argument("--md-group", help="join this multicast group (the gateway's --md address)")
    ap.add_argument("--http", type=_host_port, default=("127.0.0.1", 8080), metavar="HOST:PORT",
                    help="where to serve the dashboard (default 127.0.0.1:8080)")
    args = ap.parse_args(argv)

    stop = threading.Event()
    signal.signal(signal.SIGTERM, lambda *_: stop.set())  # docker stop
    with Dashboard(args.md_port, args.md_bind, args.http, args.md_group) as dash:
        host = args.http[0] if args.http[0] not in ("", "0.0.0.0") else "127.0.0.1"
        print(f"dashboard on http://{host}:{dash.http_port}/ ; market data on udp port {dash.md_port}", flush=True)
        try:
            while not stop.wait(0.5):
                pass
        except KeyboardInterrupt:
            pass
        print("dashboard: shutting down", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
