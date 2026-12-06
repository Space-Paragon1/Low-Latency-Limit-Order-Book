"""Demo trading bots for lob_gateway: a market maker and a taker.

    python -m lobclient.bots --gateway 127.0.0.1:9000 --symbols AAPL=190,MSFT=420

The market maker quotes a few price levels either side of a fair value for
each symbol; the fair value follows a mean-reverting random walk.  The taker
sends IOC and market orders that trade against those quotes at random
intervals.  Together they make a moving market for the dashboard.

For a gateway with a users file, give each bot an account with
``--maker USER:TOKEN`` and ``--taker USER:TOKEN``; without them the bots log
on in development mode.  The bots reconnect if the gateway goes away.
"""

from __future__ import annotations

import argparse
import math
import random
import signal
import sys
import threading
import time
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Set, Tuple

from .client import LogonError, OrderEntryClient
from .protocol import (
    CancelReason,
    Cancelled,
    CancelRejected,
    Executed,
    Message,
    Rejected,
    Side,
    StpMode,
    TimeInForce,
    to_ticks,
)

DEFAULT_SYMBOLS = "AAPL=190.00,MSFT=420.00,NVDA=120.00,TSLA=250.00"


@dataclass
class Market:
    """One symbol's fair value (in ticks), shared by the bots."""

    symbol: str
    anchor: int
    fair: float = 0.0
    vol: float = 0.0  # random walk step, ticks
    trend: float = 0.0  # drift per step, itself a slow random walk

    def __post_init__(self) -> None:
        self.fair = float(self.anchor)
        self.vol = self.vol or max(1.0, self.anchor * 0.0002)

    def step(self, rng: random.Random) -> None:
        self.trend += rng.gauss(0.0, 0.05 * self.vol) - 0.02 * self.trend
        self.fair += self.trend + 0.002 * (self.anchor - self.fair) + rng.gauss(0.0, self.vol)
        self.fair = max(self.fair, 10.0 * self.vol)


@dataclass
class Stats:
    orders: int = 0
    fills: int = 0
    volume: int = 0
    rejects: int = 0
    self_trades: int = 0  # orders cancelled by self-trade prevention
    cancel_rejects: int = 0  # cancels that found the order already gone
    reconnects: int = 0


@dataclass
class _Order:
    symbol: str
    side: Side
    price: int
    cancelling: bool = False


@dataclass
class Bot:
    """A trading loop on one order-entry session: connect, log on, act()
    every `interval` seconds and track the reports in between."""

    name: str
    gateway: Tuple[str, int]
    markets: List[Market]
    login: Optional[Tuple[str, str]]  # (user, token); None: development mode
    owner: int  # development mode only
    interval: float
    rng: random.Random
    stats: Stats = field(default_factory=Stats)
    error: Optional[str] = None  # why the bot gave up
    _next_id: int = 0
    _client: Optional[OrderEntryClient] = None

    def run(self, stop: threading.Event) -> None:
        while not stop.is_set():
            try:
                with self._connect() as self._client:
                    self.reset()
                    next_act = time.monotonic()
                    while not stop.is_set():
                        timeout = max(next_act - time.monotonic(), 0.0)
                        report = self._client.receive(timeout)
                        if report is not None:
                            self.on_report(report)
                            continue
                        self.act()
                        next_act += self.interval * self.rng.uniform(0.5, 1.5)
            except LogonError as e:
                self.error = f"{self.name}: {e}; check --{self.name} USER:TOKEN"
                print(self.error, file=sys.stderr, flush=True)
                return
            except OSError as e:  # the gateway is not up yet, or went away
                if stop.is_set():
                    break
                self.stats.reconnects += 1
                print(f"{self.name}: {e}; retrying", file=sys.stderr, flush=True)
                stop.wait(1.0)

    def _connect(self) -> OrderEntryClient:
        client = OrderEntryClient(*self.gateway, timeout=5.0)
        try:
            if self.login:
                client.logon(*self.login)
            else:
                client.logon_as(self.owner)
        except BaseException:
            client.close()
            raise
        return client

    def new_id(self) -> int:
        self._next_id += 1
        return self._next_id

    def reset(self) -> None:
        """A new session: the gateway cancelled the old one's orders."""

    def act(self) -> None:
        raise NotImplementedError

    def on_report(self, report: Message) -> None:
        if isinstance(report, Executed):
            self.stats.fills += 1
            self.stats.volume += report.qty
        elif isinstance(report, Rejected):
            self.stats.rejects += 1
        elif isinstance(report, Cancelled) and report.reason == CancelReason.SELF_TRADE:
            self.stats.self_trades += 1
        elif isinstance(report, CancelRejected):
            self.stats.cancel_rejects += 1


class MarketMaker(Bot):
    """Keeps `levels` bids and asks around each market's fair value; moves a
    quote (cancel and replace) only when its level's price changes, so
    unchanged quotes keep their time priority."""

    levels: int = 3
    spacing: int = 0  # ticks between levels; 0 = from the volatility

    def reset(self) -> None:
        self.orders: Dict[int, _Order] = {}

    def act(self) -> None:
        assert self._client is not None
        for m in self.markets:
            m.step(self.rng)
            gap = self.spacing or max(1, round(m.vol))
            wanted: Set[Tuple[Side, int]] = set()
            for i in range(self.levels):
                wanted.add((Side.BUY, math.floor(m.fair) - gap * (i + 1)))
                wanted.add((Side.SELL, math.ceil(m.fair) + gap * (i + 1)))
            covered: Set[Tuple[Side, int]] = set()
            for cl_ord_id, o in self.orders.items():
                if o.symbol != m.symbol or o.cancelling:
                    continue
                if (o.side, o.price) in wanted:
                    covered.add((o.side, o.price))
                else:
                    o.cancelling = True
                    self._client.cancel(cl_ord_id)
            for side, price in sorted(wanted - covered):
                if price <= 0:
                    continue
                cl_ord_id = self.new_id()
                self.orders[cl_ord_id] = _Order(m.symbol, side, price)
                # Quotes never cross (cancels go ahead of new orders on this
                # session); STP is a tripwire: a crossing quote would show up
                # in stats.self_trades rather than as a wash trade.
                self._client.new_order(cl_ord_id, m.symbol, side, self.rng.randrange(1, 11) * 10, price,
                                       stp=StpMode.CANCEL_RESTING)
                self.stats.orders += 1

    def on_report(self, report: Message) -> None:
        super().on_report(report)
        if isinstance(report, Executed):
            if report.leaves_qty == 0:
                self.orders.pop(report.cl_ord_id, None)
        elif isinstance(report, (Cancelled, Rejected, CancelRejected)):
            self.orders.pop(report.cl_ord_id, None)


class Taker(Bot):
    """Sends an order that crosses the spread: usually IOC limit orders a
    few levels through the fair value, sometimes market orders."""

    def act(self) -> None:
        assert self._client is not None
        m = self.rng.choice(self.markets)
        side = self.rng.choice((Side.BUY, Side.SELL))
        qty = self.rng.randrange(1, 16) * 10
        cl_ord_id = self.new_id()
        if self.rng.random() < 0.2:
            self._client.market(cl_ord_id, m.symbol, side, qty, tif=TimeInForce.IOC)
        else:
            through = round(m.vol * self.rng.uniform(1, 4))
            price = round(m.fair) + (through if side == Side.BUY else -through)
            self._client.new_order(cl_ord_id, m.symbol, side, qty, max(price, 1), tif=TimeInForce.IOC)
        self.stats.orders += 1


class Bots:
    """Runs a market maker and a taker until stop().

        with Bots(("127.0.0.1", 9000), parse_symbols("AAPL=190")) as bots:
            time.sleep(10)
        print(bots.maker.stats, bots.taker.stats)
    """

    def __init__(self, gateway: Tuple[str, int], markets: List[Market],
                 maker_login: Optional[Tuple[str, str]] = None, taker_login: Optional[Tuple[str, str]] = None,
                 speed: float = 1.0, seed: Optional[int] = None) -> None:
        rng = random.Random(seed)
        self.markets = markets
        self.maker = MarketMaker("maker", gateway, markets, maker_login, owner=1, interval=0.25 / speed,
                                 rng=random.Random(rng.random()))
        self.taker = Taker("taker", gateway, markets, taker_login, owner=2, interval=0.15 / speed,
                           rng=random.Random(rng.random()))
        self._stop = threading.Event()
        self._threads: List[threading.Thread] = []

    def start(self) -> "Bots":
        for bot in (self.maker, self.taker):
            t = threading.Thread(target=bot.run, args=(self._stop,), name=bot.name, daemon=True)
            t.start()
            self._threads.append(t)
        return self

    def stop(self) -> None:
        self._stop.set()
        for t in self._threads:
            t.join()

    def failed(self) -> bool:
        """A bot gave up (its logon was refused); see its .error."""
        return any(bot.error for bot in (self.maker, self.taker))

    def __enter__(self) -> "Bots":
        return self.start()

    def __exit__(self, *exc: object) -> None:
        self.stop()


def parse_symbols(text: str) -> List[Market]:
    """"AAPL=190.00,MSFT=420" -> markets anchored at those prices."""
    markets = []
    for item in filter(None, (s.strip() for s in text.split(","))):
        symbol, sep, price = item.partition("=")
        if not sep or not symbol:
            raise argparse.ArgumentTypeError(f"expected SYMBOL=PRICE, got {item!r}")
        try:
            ticks = to_ticks(price)
        except (ValueError, ArithmeticError):
            raise argparse.ArgumentTypeError(f"bad price in {item!r}") from None
        if ticks <= 0:
            raise argparse.ArgumentTypeError(f"price must be positive in {item!r}")
        markets.append(Market(symbol, ticks))
    if not markets:
        raise argparse.ArgumentTypeError("no symbols")
    return markets


def _login(text: str) -> Tuple[str, str]:
    user, sep, token = text.partition(":")
    if not sep or not user or not token:
        raise argparse.ArgumentTypeError("expected USER:TOKEN")
    return user, token


def _host_port(text: str) -> Tuple[str, int]:
    host, sep, port = text.rpartition(":")
    if not sep or not host or not port.isdigit() or not 0 < int(port) < 65536:
        raise argparse.ArgumentTypeError(f"expected HOST:PORT, got {text!r}")
    return host, int(port)


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(prog="python -m lobclient.bots", description=__doc__.split("\n\n")[0])
    ap.add_argument("--gateway", type=_host_port, default=("127.0.0.1", 9000), metavar="HOST:PORT")
    ap.add_argument("--symbols", type=parse_symbols, default=parse_symbols(DEFAULT_SYMBOLS),
                    metavar="SYM=PRICE,...", help=f"(default {DEFAULT_SYMBOLS})")
    ap.add_argument("--maker", type=_login, metavar="USER:TOKEN", help="the market maker's account")
    ap.add_argument("--taker", type=_login, metavar="USER:TOKEN", help="the taker's account")
    ap.add_argument("--speed", type=float, default=1.0, help="activity multiplier (default 1)")
    ap.add_argument("--seed", type=int, help="random seed, for a repeatable run")
    ap.add_argument("--duration", type=float, default=0, help="seconds to run (default: until stopped)")
    args = ap.parse_args(argv)
    if args.speed <= 0:
        ap.error("--speed must be positive")

    stop = threading.Event()
    signal.signal(signal.SIGTERM, lambda *_: stop.set())
    bots = Bots(args.gateway, args.symbols, args.maker, args.taker, args.speed, args.seed).start()
    print(f"bots trading {', '.join(m.symbol for m in args.symbols)} on {args.gateway[0]}:{args.gateway[1]}",
          flush=True)
    deadline = time.monotonic() + args.duration if args.duration else math.inf
    try:
        last_report = time.monotonic()
        while not stop.wait(min(1.0, max(deadline - time.monotonic(), 0))):
            if time.monotonic() >= deadline or bots.failed():
                break
            if time.monotonic() - last_report >= 10:
                print(f"maker {bots.maker.stats} | taker {bots.taker.stats}", flush=True)
                last_report = time.monotonic()
    except KeyboardInterrupt:
        pass
    bots.stop()
    print(f"bots stopped: maker {bots.maker.stats} | taker {bots.taker.stats}", flush=True)
    return 1 if bots.failed() else 0


if __name__ == "__main__":
    sys.exit(main())
