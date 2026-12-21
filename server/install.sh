#!/bin/bash
# Run on the Docker host as root, from the server/ directory, after building silo-patched3 (see README).
# Usage: ./install.sh /path/to/silo-patched3 [container] [host-path-of-/data]
set -euo pipefail
BIN=${1:?path to the built silo-patched3}
C=${2:-DUMB}
DATA=${3:-/home/mediauser/docker/DUMB/data}
HERE=$(cd "$(dirname "$0")" && pwd)
D=$DATA/silo-patch
mkdir -p "$D"
install -m 755 "$BIN" "$D/silo-patched3"
install -m 755 "$HERE/ffwrap.py" "$HERE/thdmerge.py" "$HERE"/silo-patch/*.sh "$D/"
rm -f "$D/silo-patch-watch.sh"
docker exec "$C" sha256sum /opt/silo/silo > "$D/orig.sha256"
cat "$D/orig.sha256"
install -m 755 "$HERE/silo-patch/silo-patch-watch.sh" /usr/local/sbin/silo-patch-watch.sh
sed -e "s#^\# Environment=DUMB_CONTAINER=.*#Environment=DUMB_CONTAINER=$C#" \
    -e "s#^\# Environment=DUMB_DATA=.*#Environment=DUMB_DATA=$DATA#" \
    "$HERE/silo-patch/silo-patch-watch.service" > /etc/systemd/system/silo-patch-watch.service
systemctl daemon-reload
systemctl enable --now silo-patch-watch
echo "installed; follow it with: journalctl -fu silo-patch-watch"
