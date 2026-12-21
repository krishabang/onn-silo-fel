#!/bin/bash
# Runs inside the DUMB container as the user that runs Silo (root cannot read another user's /proc entries there).
pid=$(pgrep -x silo | head -1)
[ -n "$pid" ] || exit 1
cp /proc/$pid/environ /tmp/silo.environ && chmod 600 /tmp/silo.environ
readlink /proc/$pid/cwd > /tmp/silo.cwd 2>/dev/null
[ -s /tmp/silo.environ ]
