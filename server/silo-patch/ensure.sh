#!/bin/bash
# Runs inside the DUMB container (as root). Re-installs the ffmpeg launcher and helpers if the container was recreated.
P=/data/silo-patch
for f in ffwrap.py thdmerge.py; do
  cmp -s $P/$f /usr/local/bin/$f || { install -m 755 $P/$f /usr/local/bin/$f; echo "installed $f"; }
done
if [ ! -e /usr/bin/ffmpeg.real ] && [ "$(head -c2 /usr/bin/ffmpeg)" != "#!" ]; then
  cp -a /usr/bin/ffmpeg /usr/bin/ffmpeg.real; echo "saved real ffmpeg"
fi
if [ -e /usr/bin/ffmpeg.real ] && [ "$(head -c2 /usr/bin/ffmpeg)" != "#!" ]; then
  printf '%s\n' '#!/bin/sh' 'exec python3 /usr/local/bin/ffwrap.py "$@"' > /usr/bin/ffmpeg.new
  chmod 755 /usr/bin/ffmpeg.new && mv /usr/bin/ffmpeg.new /usr/bin/ffmpeg; echo "installed ffmpeg launcher"
fi
exit 0
