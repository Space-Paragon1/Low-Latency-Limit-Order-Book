"""A lob_gateway process for the integration tests.

The gateway binary comes from $LOB_GATEWAY (ctest sets it), else from
build/release/lob_gateway; without one the tests that need it are skipped.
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

from lobclient import MarketDataReceiver, OrderEntryClient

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
    """A lob_gateway process on a free port.

    Market data goes to `md_port` if given, else to a MarketDataReceiver
    (.md).  `users`: True for the USERS accounts, a path for that users
    file, False for none (development mode).
    """

    def __init__(self, *args, users=True, md_port=None):
        if not os.access(GATEWAY, os.X_OK):
            raise unittest.SkipTest(f"no gateway binary at {GATEWAY}")
        self.dir = tempfile.TemporaryDirectory()
        self.md = MarketDataReceiver() if md_port is None else None
        cmd = [GATEWAY, "--port", "0", "--md", f"127.0.0.1:{self.md.port if self.md else md_port}", *args]
        if users is True:
            users = pathlib.Path(self.dir.name) / "users.csv"
            users.write_text("".join(
                f"{name},{hashlib.sha256(token(name).encode()).hexdigest()},{pid},{role}{limits}\n"
                for name, (pid, role, limits) in USERS.items()))
        if users:
            cmd += ["--users", str(users)]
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
        if self.md:
            self.md.close()
        self.dir.cleanup()
        return self.proc.returncode, out
