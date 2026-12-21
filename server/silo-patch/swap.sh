#!/bin/bash
# Runs inside the DUMB container (as root).
# exit 0 nothing to do, 11 stock Silo is up and healthy: ready to swap, 3 stock binary changed
P=/data/silo-patch
pid=$(pgrep -x silo | head -1)
[ -n "$pid" ] || exit 0
tr '\0' ' ' < /proc/$pid/cmdline | grep -q '^/opt/silo/silo ' || exit 0
up=$(ps -o etimes= -p $pid | tr -d ' ')
[ "${up:-0}" -ge 60 ] || exit 0
st=$(grep -ho '"status": "[a-z_]*"' /config/silo-updates/*.json 2>/dev/null | head -1)
case "$st" in *starting*|*recovery_required*) exit 0;; esac
(echo > /dev/tcp/127.0.0.1/8070) 2>/dev/null || exit 0
[ -x $P/silo-patched3 ] || { echo "no patched binary"; exit 0; }
want=$(cut -d' ' -f1 $P/orig.sha256)
have=$(sha256sum /opt/silo/silo | cut -d' ' -f1)
[ "$want" = "$have" ] || { echo "stock Silo changed, not patching"; exit 3; }
exit 11
