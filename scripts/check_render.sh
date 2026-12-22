#!/usr/bin/env bash
# Builds and checks the single-container demo (deploy/render): it trades, its
# gateway is private, it stops cleanly, and it exits if a part of it dies.
# CPU and memory are limited, as on a small free host.
set -euo pipefail
cd "$(dirname "$0")/.."

fail() { echo "FAIL: $*" >&2; docker logs --tail 30 "$name" >&2 || true; exit 1; }
name=lob-render-check
port=18080
cleanup() { docker rm -f "$name" > /dev/null 2>&1 || true; }
trap cleanup EXIT
cleanup

docker build --quiet -f deploy/render/Dockerfile -t lob-render . > /dev/null
docker run -d --name "$name" --cpus "${CPUS:-0.1}" --memory 512m -e PORT=12345 \
    -p "127.0.0.1:$port:12345" lob-render > /dev/null

echo "── The dashboard is live"
python3 scripts/check_demo.py "http://127.0.0.1:$port" AAPL MSFT NVDA TSLA --timeout 90 || fail "not trading"

echo "── Only the dashboard listens outside the container"
docker exec "$name" python -c '
import socket
ip = socket.gethostbyname(socket.gethostname())
assert not ip.startswith("127."), ip
def is_open(host, port):
    with socket.socket() as s:
        s.settimeout(3)
        return s.connect_ex((host, port)) == 0
assert is_open("127.0.0.1", 9000), "gateway is down"
assert is_open(ip, 12345), "dashboard is not reachable"
assert not is_open(ip, 9000), "gateway is reachable from outside"
' || fail "wrong ports"

docker stats --no-stream --format '  uses {{.MemUsage}}, cpu {{.CPUPerc}}' "$name"

echo "── It stops cleanly"
docker stop --timeout 20 "$name" > /dev/null
code=$(docker inspect -f '{{.State.ExitCode}}' "$name")
[ "$code" = 0 ] || fail "exit code $code after SIGTERM"

echo "── It exits when the gateway dies"
docker start "$name" > /dev/null
gateway='import os, pathlib, signal, sys
for p in pathlib.Path("/proc").glob("[0-9]*/comm"):
    if p.read_text().strip() == "lob_gateway":
        os.kill(int(p.parent.name), signal.SIGKILL); sys.exit(0)
sys.exit(1)'
for _ in $(seq 1 10); do docker exec "$name" python -c "$gateway" && break; sleep 1; done
for _ in $(seq 1 20); do
    [ "$(docker inspect -f '{{.State.Running}}' "$name")" = false ] && break
    sleep 1
done
[ "$(docker inspect -f '{{.State.Status}} {{.State.ExitCode}}' "$name")" = "exited 1" ] || fail "still running"

echo "OK: the single-container demo works and its gateway is private"
