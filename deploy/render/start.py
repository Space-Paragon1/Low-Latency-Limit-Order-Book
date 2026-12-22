"""Runs the whole demo in one container: gateway, bots and dashboard.

The dashboard serves 0.0.0.0:$PORT.  The gateway and the market data feed
stay on 127.0.0.1, so nothing outside the container can log on.  The bots'
tokens are random and new on every start, and there is no admin account.

If any of the three exits, the others are stopped and this exits with 1, so
that the host restarts the container.
"""

import hashlib
import os
import secrets
import signal
import subprocess
import sys
import tempfile
import time

GATEWAY = "127.0.0.1:9000"
MD_PORT = "30001"


def main() -> int:
    stopping = False

    def on_signal(*_):
        nonlocal stopping
        stopping = True

    signal.signal(signal.SIGTERM, on_signal)
    signal.signal(signal.SIGINT, on_signal)

    tokens = {name: secrets.token_hex(16) for name in ("maker", "taker")}
    with tempfile.NamedTemporaryFile("w", suffix=".csv") as users:
        for owner, (name, token) in enumerate(tokens.items(), 1001):
            users.write(f"{name},{hashlib.sha256(token.encode()).hexdigest()},{owner},trader\n")
        users.flush()

        py = [sys.executable, "-m"]
        commands = {
            "dashboard": py + ["lobclient.dashboard", "--md-port", MD_PORT,
                               "--http", "0.0.0.0:" + os.environ.get("PORT", "10000")],
            "gateway": ["lob_gateway", "--bind", "127.0.0.1", "--port", GATEWAY.split(":")[1],
                        "--md", "127.0.0.1:" + MD_PORT, "--users", users.name],
            "bots": py + ["lobclient.bots", "--gateway", GATEWAY,     # retries until it is up
                          "--maker", "maker:" + tokens["maker"], "--taker", "taker:" + tokens["taker"]],
        }
        running = {}
        failed = False
        try:
            for name, command in commands.items():
                running[name] = subprocess.Popen(command)
            while not stopping and not failed:
                time.sleep(0.5)
                for name, p in running.items():
                    if p.poll() is not None and not stopping:
                        print(f"start.py: {name} exited with {p.returncode}", file=sys.stderr, flush=True)
                        failed = True
        finally:
            for p in running.values():
                if p.poll() is None:
                    p.terminate()
            deadline = time.monotonic() + 8
            for p in running.values():
                try:
                    p.wait(max(0.1, deadline - time.monotonic()))
                except subprocess.TimeoutExpired:
                    p.kill()
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
