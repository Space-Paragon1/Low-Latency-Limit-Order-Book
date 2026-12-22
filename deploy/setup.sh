#!/bin/sh
# Prepares deploy/compose.yml for this server: writes the site address and
# fresh random bot tokens to deploy/.env, and their digests to
# deploy/users.csv.  Both files are ignored by git.
#
#     deploy/setup.sh lob.example.com
#
# Run it again with another address to change it; the tokens are replaced too.
set -eu

if [ $# -ne 1 ]; then
    echo "usage: deploy/setup.sh DOMAIN" >&2
    exit 2
fi
case $1 in
    '' | *[!A-Za-z0-9.-]*)
        echo "setup.sh: '$1' is not a domain name (no https://, port or path)" >&2
        exit 2 ;;
esac

cd "$(dirname "$0")"

digest() { printf %s "$1" | openssl dgst -sha256 | sed 's/^.*= *//'; }

# 32 characters: the longest token the protocol carries.
maker=$(openssl rand -hex 16)
taker=$(openssl rand -hex 16)

# The tokens: readable by the owner only.
(umask 077 && cat > .env.new) <<EOF
SITE_ADDRESS=$1
MAKER_TOKEN=$maker
TAKER_TOKEN=$taker
EOF
# Digests only, readable by the gateway's user in its container.  Traders
# only: nobody can halt a symbol.
cat > users.csv.new <<EOF
# Written by deploy/setup.sh.  user,sha256(token),participant id,role
maker,$(digest "$maker"),1001,trader
taker,$(digest "$taker"),1002,trader
EOF
chmod 644 users.csv.new
mv .env.new .env
mv users.csv.new users.csv

echo "Wrote deploy/.env and deploy/users.csv for $1. Now run:"
echo "  docker compose -f deploy/compose.yml up --build --detach --force-recreate"
