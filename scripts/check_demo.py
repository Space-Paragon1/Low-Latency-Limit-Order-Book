#!/usr/bin/env python3
"""Checks that a running demo works, from the outside: the dashboard serves
its page and event stream, and its market data shows every symbol trading
with two-sided quotes and no lost messages.

    docker compose up --build --detach
    scripts/check_demo.py http://127.0.0.1:8080 AAPL MSFT NVDA TSLA

Exits 0 once all of that holds, 1 if it does not within --timeout seconds.
Standard library only.
"""

import argparse
import json
import ssl
import sys
import time
import urllib.error
import urllib.request


TLS = None  # an ssl.SSLContext, with --cafile


def fetch(url, timeout=5.0):
    with urllib.request.urlopen(url, timeout=timeout, context=TLS) as r:
        return r.status, r.headers.get("Content-Type", ""), r.read()


def first_event(url, timeout=5.0):
    """The name and data of the first Server-Sent Event at `url`."""
    with urllib.request.urlopen(url, timeout=timeout, context=TLS) as r:
        name = None
        while True:
            line = r.readline().decode()
            if not line:
                raise RuntimeError("the event stream ended")
            if line.startswith("event: "):
                name = line[7:].strip()
            elif line.startswith("data: "):
                return name, json.loads(line[6:])


def problems(snap, symbols, min_trades):
    rows = {r["symbol"]: r for r in snap["symbols"]}
    found = []
    for sym in symbols:
        r = rows.get(sym)
        if r is None:
            found.append(f"{sym}: no market data")
        elif r["trades"] < min_trades:
            found.append(f"{sym}: {r['trades']} trades")
        elif r["bid"] is None or r["ask"] is None:
            found.append(f"{sym}: one-sided book")
        elif r["bid"] >= r["ask"]:
            found.append(f"{sym}: crossed book {r['bid']} >= {r['ask']}")
    return found


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("url", help="the dashboard, e.g. http://127.0.0.1:8080")
    ap.add_argument("symbols", nargs="+")
    ap.add_argument("--min-trades", type=int, default=5, help="per symbol (default 5)")
    ap.add_argument("--timeout", type=float, default=120)
    ap.add_argument("--cafile", help="for https: trust this certificate authority only")
    args = ap.parse_args()
    if args.cafile:
        global TLS
        TLS = ssl.create_default_context(cafile=args.cafile)
    base = args.url.rstrip("/")
    deadline = time.monotonic() + args.timeout

    last = "dashboard not reachable"
    while time.monotonic() < deadline:
        try:
            snap = json.loads(fetch(base + "/snapshot")[2])
        except (OSError, urllib.error.URLError, ValueError) as e:
            last = f"dashboard not reachable: {e}"
        else:
            found = problems(snap, args.symbols, args.min_trades)
            if not found:
                break
            last = "; ".join(found)
        time.sleep(2)
    else:
        print(f"FAIL after {args.timeout:.0f} s: {last}")
        return 1

    failures = []
    stats = snap["stats"]
    if stats["gaps"] or stats["errors"]:
        failures.append(f"{stats['gaps']} sequence gaps, {stats['errors']} malformed datagrams")
    status, ctype, page = fetch(base + "/")
    if status != 200 or not ctype.startswith("text/html") or b"<title>LOB Market Data</title>" not in page:
        failures.append(f"page: {status} {ctype}")
    name, data = first_event(base + "/events")
    if name != "snapshot" or not data.get("symbols"):
        failures.append(f"event stream: first event {name!r}")

    def px(ticks):
        return "-" if ticks is None else f"{ticks / snap['ticks_per_unit']:.2f}"

    for r in snap["symbols"]:
        print(f"  {r['symbol']:<8} bid {px(r['bid']):>10}  ask {px(r['ask']):>10}  last {px(r['last']):>10}  "
              f"{r['trades']:>6} trades  volume {r['volume']}")
    print(f"  {stats['messages']} messages, {stats['trades']} trades, {stats['gaps']} gaps")
    if failures:
        print("FAIL: " + "; ".join(failures))
        return 1
    print("OK: the demo is trading and the dashboard is live")
    return 0


if __name__ == "__main__":
    sys.exit(main())
