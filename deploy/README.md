# Putting the demo on a public server

This runs the demo on a server of your own, with the live dashboard at
`https://your-domain`. Visitors see the dashboard and nothing else.

```
  internet ──HTTPS──▶ caddy ──▶ dashboard ◀──UDP── gateway ◀──TCP── bots
                     80, 443    └──────────── private networks ────────────┘
```

| | Local demo (`docker-compose.yml`) | Public (`deploy/compose.yml`) |
|---|---|---|
| Dashboard | http://localhost:8080 | `https://your-domain`, certificate managed by Caddy |
| Gateway | Port 9000 on this machine | No published port; Caddy cannot reach it either |
| Accounts | Public tokens from `demo/users.csv` | Two random tokens made on the server; no admin |

Order entry stays private because logons travel in clear text (see the
[security model](../docs/ARCHITECTURE.md#8-security-model)). Don't publish
port 9000.

## Steps

You need a Linux server with Git, OpenSSL, Docker and Docker Compose 2.20 or
later, and a domain name.

1. Point the domain at the server: an `A` record with its IPv4 address. Add
   an `AAAA` record only if the server has working IPv6.
2. Allow TCP ports 80 and 443 in the provider's firewall, plus your SSH port.
   Port 80 is needed for the certificate.
3. On the server:

   ```bash
   git clone https://github.com/Space-Paragon1/Low-Latency-Limit-Order-Book.git
   cd Low-Latency-Limit-Order-Book
   deploy/setup.sh lob.example.com        # your domain
   docker compose -f deploy/compose.yml up --build --detach
   ```

4. Check it from another machine:

   ```bash
   scripts/check_demo.py https://lob.example.com AAPL MSFT NVDA TSLA
   ```

`setup.sh` writes the tokens to `deploy/.env` and their digests to
`deploy/users.csv`. Git ignores both; never commit them.

## Running it

| | |
|---|---|
| Status | `docker compose -f deploy/compose.yml ps` |
| Logs | `docker compose -f deploy/compose.yml logs --tail 50` |
| Update | `git pull`, then the `up` command again |
| New tokens or domain | `deploy/setup.sh DOMAIN`, then `up` with `--force-recreate` |
| Stop | `docker compose -f deploy/compose.yml down` (keeps the certificate) |

The services restart by themselves after a crash or a reboot. Prices and
trades start afresh, since the demo keeps no journal.

At most 200 browsers can watch at once; more wait for a place. That protects
the server's memory, but it is not protection against a deliberate flood.

## Trying it without a domain

`deploy/setup.sh localhost` runs the same setup on your own machine, with a
certificate the browser will warn about. `scripts/check_public.sh` then
checks that the dashboard works and that the gateway is private. CI does this
on every push.
