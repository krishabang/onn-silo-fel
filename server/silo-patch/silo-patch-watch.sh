#!/bin/bash
# Runs on the Docker host. Swaps the stock Silo for the patched build once DUMB reports it healthy.
# DUMB_CONTAINER: container name. DUMB_DATA: host path mounted as /data in the container.
C=${DUMB_CONTAINER:-DUMB}; D=${DUMB_DATA:-/home/mediauser/docker/DUMB/data}/silo-patch
swaps=()
while true; do
  sleep 10
  [ -e $D/DISABLE ] && continue
  [ "$(docker inspect -f '{{.State.Running}}' $C 2>/dev/null)" = true ] || continue
  out=$(docker exec $C bash /data/silo-patch/ensure.sh 2>&1); [ -n "$out" ] && echo "ensure: $out"
  now=$(date +%s); keep=(); for t in "${swaps[@]}"; do [ $((now-t)) -lt 600 ] && keep+=($t); done; swaps=("${keep[@]}")
  [ ${#swaps[@]} -ge 5 ] && { echo "too many swaps, pausing 10 min"; sleep 600; continue; }
  out=$(docker exec $C bash /data/silo-patch/swap.sh 2>&1); rc=$?
  [ -n "$out" ] && echo "swap: $out"
  case $rc in
    11)
      if ! docker exec -u ubuntu $C bash /data/silo-patch/capture.sh; then echo "could not capture the Silo environment, not swapping"; sleep 300; continue; fi
      out=$(docker exec $C bash /data/silo-patch/kill.sh 2>&1); krc=$?; [ -n "$out" ] && echo "kill: $out"
      if [ $krc -eq 0 ]; then
        docker exec -d -u ubuntu $C bash /data/silo-patch/start.sh; swaps+=($now); echo "started silo-patched3"
      else sleep 300; fi ;;
    3) sleep 600 ;;
  esac
done
