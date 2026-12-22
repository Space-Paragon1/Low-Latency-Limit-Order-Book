#!/usr/bin/env bash
# Checks a running public deployment (deploy/compose.yml) set up for
# "localhost": the dashboard works over HTTPS, and the gateway is private.
#
#     deploy/setup.sh localhost
#     docker compose -f deploy/compose.yml up --build --detach
#     scripts/check_public.sh
set -euo pipefail
cd "$(dirname "$0")/.."

dc() { docker compose -f deploy/compose.yml "$@"; }
fail() { echo "FAIL: $*" >&2; exit 1; }
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

# For localhost Caddy signs its own certificate: trust that authority only.
ca=$work/ca.crt
for _ in $(seq 1 30); do
    dc exec -T caddy cat /data/caddy/pki/authorities/local/root.crt > "$ca" 2> /dev/null && break
    sleep 1
done
[ -s "$ca" ] || fail "no certificate authority in the caddy container"
web() { curl --silent --show-error --max-time 10 --cacert "$ca" "$@"; }
code() { web --output /dev/null --write-out '%{http_code}' "$@"; }

echo "── The dashboard is live over HTTPS"
[ "$(code https://localhost/healthz)" = 200 ] || fail "no answer over HTTPS"
python3 scripts/check_demo.py https://localhost AAPL MSFT NVDA TSLA --timeout 60 --cafile "$ca"

echo "── Plain HTTP redirects to HTTPS; other paths and methods are refused"
to=$(web --output /dev/null --write-out '%{http_code} %{redirect_url}' http://localhost/)
[ "$to" = "308 https://localhost/" ] || fail "http:// answered $to"
[ "$(code https://localhost/nope)" = 404 ] || fail "unknown path is not 404"
[ "$(code -X POST https://localhost/snapshot)" = 404 ] || fail "POST is not refused"
web --dump-header "$work/headers" --output /dev/null https://localhost/
for h in strict-transport-security content-security-policy x-content-type-options; do
    grep -qi "^$h:" "$work/headers" || fail "no $h header"
done

echo "── Only ports 80 and 443 are published"
published=$(dc ps --quiet | xargs docker inspect --format \
    '{{range $p, $b := .HostConfig.PortBindings}}{{range $b}}{{.HostPort}} {{end}}{{end}}' | tr ' ' '\n' | sed '/^$/d' | sort -n | xargs)
[ "$published" = "80 443" ] || fail "published ports: $published"

echo "── The gateway is out of the web server's reach"
dc exec -T caddy nc -z -w 3 dashboard 8080 || fail "caddy cannot reach the dashboard"
gateway_ip=$(docker inspect --format '{{range .NetworkSettings.Networks}}{{.IPAddress}}{{end}}' "$(dc ps --quiet gateway)")
[ -n "$gateway_ip" ] || fail "the gateway has no address"
if dc exec -T caddy nc -z -w 3 "$gateway_ip" 9000; then fail "caddy can reach the gateway"; fi

echo "── The gateway refuses the tokens published in demo/users.csv"
dc exec -T bots python - <<'PY'
from lobclient import LogonError, OrderEntryClient
for user in ("maker", "taker", "trader", "ops"):
    with OrderEntryClient("gateway", 9000) as c:
        try:
            c.logon(user, f"demo-{user}-token")
        except LogonError as e:
            print(f"  {user}: {e}")
        else:
            raise SystemExit(f"FAIL: {user} logged on with its public token")
PY

echo "OK: the dashboard is public over HTTPS and the gateway is private"
