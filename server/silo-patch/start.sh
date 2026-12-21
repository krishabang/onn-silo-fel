#!/bin/bash
# Runs inside the DUMB container as the Silo user. Starts the patched Silo with the stock Silo's environment.
set -a; while IFS= read -r -d "" kv; do export "$kv"; done < /tmp/silo.environ; set +a
cd "$(cat /tmp/silo.cwd 2>/dev/null)" 2>/dev/null || cd /data/silo
exec /data/silo-patch/silo-patched3 -env /dev/null > /tmp/silo-patched.log 2>&1
