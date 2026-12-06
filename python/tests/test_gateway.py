"""Integration tests: the Python client against a live lob_gateway process.

The gateway binary comes from $LOB_GATEWAY (ctest sets it), else from
build/release/lob_gateway; without one the tests are skipped.
"""

import hashlib
import os
import pathlib
import re
import signal
import subprocess
import tempfile
import time
import unittest

from lobclient import (
    CancelReason,
    Cancelled,
    CancelRejected,
    Executed,
    HaltReason,
    Liquidity,
    LogonError,
    LogonRejected,
    LogonRejectReason,
    MarketDataReceiver,
    MdStatus,
    MdTob,
    MdTrade,
    OrderEntryClient,
    Rejected,
    RejectReason,
    Replaced,
    Side,
    StpMode,
    TimeInForce,
    TradingStatus,
    to_ticks,
)
from lobclient.protocol import Accepted, Cancel, LogonAck

ROOT = pathlib.Path(__file__).resolve().parents[2]
GATEWAY = os.environ.get("LOB_GATEWAY", str(ROOT / "build" / "release" / "lob_gateway"))

# name: (participant id, role, limits)
USERS = {
    "alice": (101, "trader", ""),
    "bob": (102, "trader", ""),
    "risky": (103, "trader", ",max_qty=100,max_open=2"),
    "ops": (900, "admin", ""),
}


def token(user):
    return f"{user}-token"


class Gateway:
    """A lob_gateway process with market data sent to a local receiver."""

    def __init__(self, *args, users=True):
        if not os.access(GATEWAY, os.X_OK):
            raise unittest.SkipTest(f"no gateway binary at {GATEWAY}")
        self.dir = tempfile.TemporaryDirectory()
        self.md = MarketDataReceiver()
        cmd = [GATEWAY, "--port", "0", "--md", f"127.0.0.1:{self.md.port}", *args]
        if users:
            path = pathlib.Path(self.dir.name) / "users.csv"
            path.write_text("".join(
                f"{name},{hashlib.sha256(token(name).encode()).hexdigest()},{pid},{role}{limits}\n"
                for name, (pid, role, limits) in USERS.items()))
            cmd += ["--users", str(path)]
        self.proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        banner = self.proc.stdout.readline()
        match = re.search(r"listening on [^:\s]+:(\d+)", banner)
        if not match:
            self.proc.kill()
            raise RuntimeError(f"gateway did not start: {banner!r}{self.proc.stdout.read()}")
        self.port = int(match.group(1))

    def client(self, user=None):
        c = OrderEntryClient("127.0.0.1", self.port, timeout=5.0)
        if user is not None:
            ack = c.logon(user, token(user))
            assert ack.owner == USERS[user][0]
        return c

    def md_next(self, cls, symbol, timeout=5.0):
        """The next market data message of type `cls` for `symbol`."""
        deadline = time.monotonic() + timeout
        while True:
            msg = self.md.next_of(cls, max(deadline - time.monotonic(), 0.01))
            if msg.symbol == symbol:
                return msg

    def stop(self):
        """SIGTERM, which the gateway handles as a clean shutdown."""
        self.proc.send_signal(signal.SIGTERM)
        out, _ = self.proc.communicate(timeout=10)
        self.md.close()
        self.dir.cleanup()
        return self.proc.returncode, out


class AuthenticatedGatewayTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.gw = Gateway()

    @classmethod
    def tearDownClass(cls):
        code, out = cls.gw.stop()
        assert code == 0, out
        assert "shutting down" in out, out

    def test_logon_is_required(self):
        with self.gw.client() as c:
            c.buy(1, "AUTH", qty=1, price=100)
            self.assertEqual(c.expect(LogonRejected).reason, LogonRejectReason.NOT_LOGGED_IN)
            self.assertTrue(c.closed_by_gateway())

    def test_bad_token_is_rejected(self):
        with self.gw.client() as c:
            with self.assertRaises(LogonError) as e:
                c.logon("alice", "wrong-token")
            self.assertEqual(e.exception.reason, LogonRejectReason.BAD_CREDENTIALS)

    def test_participant_id_comes_from_the_users_file(self):
        with self.gw.client() as c:
            ack = c.logon("bob", token("bob"))
            self.assertEqual(ack.owner, 102)
            self.assertGreater(ack.session_id, 0)

    def test_trade_between_two_users_and_its_market_data(self):
        sym, px = "TRD", to_ticks("100.00")
        with self.gw.client("alice") as alice, self.gw.client("bob") as bob:
            alice.sell(1, sym, qty=10, price=px)
            self.assertEqual(alice.expect(Accepted).qty, 10)
            bob.buy(1, sym, qty=4, price=px)
            bob.expect(Accepted)
            taker = bob.expect(Executed)
            self.assertEqual((taker.price, taker.qty, taker.leaves_qty, taker.liquidity),
                             (px, 4, 0, Liquidity.REMOVED))
            maker = alice.expect(Executed)
            self.assertEqual((maker.qty, maker.leaves_qty, maker.liquidity), (4, 6, Liquidity.ADDED))
            self.assertEqual(maker.match_id, taker.match_id)

            trade = self.gw.md_next(MdTrade, sym)
            self.assertEqual((trade.price, trade.qty, trade.aggressor), (px, 4, Side.BUY))
            tob = self.gw.md_next(MdTob, sym)
            self.assertEqual((tob.bid_qty, tob.ask_price, tob.ask_qty), (0, px, 6))

    def test_replace_cancel_and_cancel_reject(self):
        with self.gw.client("alice") as c:
            c.buy(10, "RPL", qty=5, price=to_ticks("99.00"))
            c.expect(Accepted)
            c.replace(10, 11, to_ticks("99.00"), 3)
            self.assertEqual(c.expect(Replaced).qty, 3)
            c.cancel(11)
            done = c.expect(Cancelled)
            self.assertEqual((done.cl_ord_id, done.qty, done.reason), (11, 3, CancelReason.USER))
            c.cancel(11)
            self.assertEqual(c.expect(CancelRejected).reason, RejectReason.UNKNOWN_ORDER)

    def test_ioc_remainder_is_cancelled(self):
        with self.gw.client("alice") as c:
            c.buy(20, "IOC", qty=5, price=100, tif=TimeInForce.IOC)
            c.expect(Accepted)
            done = c.expect(Cancelled)
            self.assertEqual((done.qty, done.reason), (5, CancelReason.NOT_RESTED))

    def test_orders_are_cancelled_when_their_session_disconnects(self):
        sym = "COD"
        with self.gw.client("bob") as c:
            c.sell(1, sym, qty=7, price=to_ticks("10.00"))
            c.expect(Accepted)
            self.assertEqual(self.gw.md_next(MdTob, sym).ask_qty, 7)
        self.assertEqual(self.gw.md_next(MdTob, sym).ask_qty, 0)  # the book is empty again

    def test_self_trade_prevention_uses_the_server_assigned_owner(self):
        sym = "STP"
        with self.gw.client("alice") as resting, self.gw.client("alice") as incoming:
            resting.sell(1, sym, qty=5, price=500)
            resting.expect(Accepted)
            incoming.buy(1, sym, qty=5, price=500, stp=StpMode.CANCEL_RESTING)
            incoming.expect(Accepted)
            gone = resting.expect(Cancelled)
            self.assertEqual((gone.qty, gone.reason), (5, CancelReason.SELF_TRADE))
            self.assertIsNone(incoming.receive(timeout=0.2))  # no execution: it rests instead

    def test_pre_trade_risk_limits(self):
        with self.gw.client("risky") as c:
            c.buy(1, "RSK", qty=101, price=100)
            self.assertEqual(c.expect(Rejected).reason, RejectReason.RISK_QTY_LIMIT)
            for i in (2, 3):
                c.buy(i, "RSK", qty=1, price=100)
                c.expect(Accepted)
            c.buy(4, "RSK", qty=1, price=100)
            self.assertEqual(c.expect(Rejected).reason, RejectReason.RISK_OPEN_ORDERS_LIMIT)

    def test_admin_halt_and_resume(self):
        sym = "HLT"
        with self.gw.client("alice") as trader, self.gw.client("ops") as ops:
            self.assertEqual(trader.halt(sym).reason, RejectReason.NOT_AUTHORIZED)
            ack = ops.halt(sym)
            self.assertEqual((ack.reason, ack.status), (RejectReason.NONE, TradingStatus.HALTED))
            status = self.gw.md_next(MdStatus, sym)
            self.assertEqual((status.status, status.reason), (TradingStatus.HALTED, HaltReason.ADMIN))
            trader.buy(1, sym, qty=1, price=100)
            self.assertEqual(trader.expect(Rejected).reason, RejectReason.MARKET_HALTED)
            self.assertEqual(ops.resume(sym).status, TradingStatus.TRADING)
            self.assertEqual(self.gw.md_next(MdStatus, sym).status, TradingStatus.TRADING)
            trader.buy(2, sym, qty=1, price=100)
            trader.expect(Accepted)

    def test_good_till_date_order_expires(self):
        with self.gw.client("bob") as c:
            c.buy(1, "GTD", qty=3, price=100, tif=TimeInForce.GTD, expire_time=time.time_ns() + 200_000_000)
            c.expect(Accepted)
            done = c.expect(Cancelled, timeout=5)
            self.assertEqual((done.qty, done.reason), (3, CancelReason.EXPIRED))

    def test_malformed_input_drops_the_session(self):
        with self.gw.client("alice") as c:
            c.send_raw(b"\x05\x00?\x00\x00")  # unknown message type
            self.assertTrue(c.closed_by_gateway())

    def test_zz_market_data_had_no_gaps(self):  # runs last (alphabetical order)
        self.assertEqual(self.gw.md.gaps, 0)


class DevelopmentModeTest(unittest.TestCase):
    """No users file: logon is optional and chooses the owner id; with a rate limit."""

    @classmethod
    def setUpClass(cls):
        cls.gw = Gateway("--rate", "20", "--burst", "5", users=False)

    @classmethod
    def tearDownClass(cls):
        cls.gw.stop()

    def test_owner_chosen_by_the_client(self):
        with self.gw.client() as c:
            self.assertEqual(c.logon_as(owner=77).owner, 77)

    def test_orders_without_logon(self):
        with self.gw.client() as c:
            c.buy(1, "DEV", qty=1, price=100)
            c.expect(Accepted)

    def test_rate_limit(self):
        with self.gw.client() as c:
            for i in range(1, 21):
                c.buy(i, "RATE", qty=1, price=100)
            replies = [c.receive() for _ in range(20)]
            limited = [r for r in replies if isinstance(r, Rejected) and r.reason == RejectReason.RATE_LIMITED]
            accepted = [r for r in replies if isinstance(r, Accepted)]
            self.assertGreaterEqual(len(accepted), 5)  # the burst
            self.assertGreaterEqual(len(limited), 1)
            self.assertEqual(len(accepted) + len(limited), 20)
            c.send(Cancel(1))  # cancels are never refused
            self.assertIsInstance(c.receive(), Cancelled)


if __name__ == "__main__":
    unittest.main()
