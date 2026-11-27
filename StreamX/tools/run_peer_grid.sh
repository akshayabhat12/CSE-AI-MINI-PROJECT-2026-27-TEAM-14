#!/usr/bin/env bash
# Peer cache experiment on REAL server processes: 1, 2 and 4 pods, each with a small cache, with the peer cache OFF and ON.
# Every pod gets its own group of simulated viewers (loadgen), all watching the same 3 titles (Zipf popularity), like clients
# spread over pods by a load balancer. We then add up the counters of all pods.
#   CLIENTS=24 CACHE_MB=40 tools/run_peer_grid.sh
# What to look at:
#   disk_reads   how many times a chunk was read from the disk, summed over all pods (lower = the cluster cache works)
#   cluster_hit  chunks served from RAM somewhere in the cluster / all chunks served
# Honest note: this runs on ONE machine over localhost, so the pod-to-pod hop is almost free and the OS page cache makes
# disk reads cheap. The numbers show the cache logic (how many reads were avoided), not the time saved on a real network/disk.
set -euo pipefail
cd "$(dirname "$0")/.."
BIN=${BIN:-build}; CLIENTS=${CLIENTS:-24}; CACHE_MB=${CACHE_MB:-40}; VIDEOS=${VIDEOS:-"long1,long2,long3"}
SPREAD=${SPREAD:-20}; SEED=${SEED:-1}; PODS=${PODS:-"1 2 4"}; ABR=${ABR:-hysteresis}
KEY=gridkey; SECRET=peersecret; mkdir -p runs/peer; OUT=runs/peer/summary.txt
printf "%-5s %-5s %9s %11s %11s %9s %9s %11s\n" pods peer served disk_reads cluster_hit peer_hits peer_err disk/100chk | tee "$OUT"

run_case() {   # $1 = pods, $2 = on|off
  local n=$1 mode=$2 base=8600 pids=() lpids=() addrs=() i
  for ((i=0;i<n;i++)); do addrs+=("127.0.0.1:$((base+i))"); done
  local list; list=$(IFS=,; echo "${addrs[*]}")
  for ((i=0;i<n;i++)); do
    local extra=()
    [ "$mode" = on ] && [ "$n" -gt 1 ] && extra=(--peers "$list" --self "${addrs[$i]}" --peer-secret "$SECRET")
    "$BIN/streamx" --root . --port $((base+i)) --db "runs/peer/p${n}_${mode}_$i.db" --workers 8 --cache-mb "$CACHE_MB" --cache-policy arc \
      --load-key "$KEY" --admin-password "grid-$KEY" "${extra[@]}" > "runs/peer/p${n}_${mode}_$i.log" 2>&1 &
    pids+=($!)
  done
  sleep 1.5
  local per=$(( (CLIENTS + n - 1) / n ))
  for ((i=0;i<n;i++)); do
    "$BIN/loadgen" --port $((base+i)) --videos "$VIDEOS" --spread-s "$SPREAD" --clients "$per" --gold $((per/3)) --abr "$ABR" \
      --seed $((SEED+i)) --load-key "$KEY" > "runs/peer/p${n}_${mode}_$i.load" 2>&1 &
    lpids+=($!)
  done
  wait "${lpids[@]}" || true
  python3 - "$n" "$mode" "$base" "$KEY" <<'EOF' | tee -a "$OUT"
import json, sys, urllib.request
n, mode, base, key = int(sys.argv[1]), sys.argv[2], int(sys.argv[3]), sys.argv[4]
served = disk = ph = pe = 0
hits = 0
for i in range(n):
    r = urllib.request.Request(f"http://127.0.0.1:{base+i}/api/stats", headers={"X-Load-Key": key})
    s = json.load(urllib.request.urlopen(r))
    served += s["served"]["gold"] + s["served"]["silver"] if isinstance(s["served"], dict) else s["served"]
    disk += s["disk_reads"]; ph += s["peer"]["hits"]; pe += s["peer"]["errors"]
# chunks answered without ANY disk read = served - (reads done on behalf of our own viewers); owner reads for peers are counted in disk too
cluster_hit = max(0.0, 1 - disk / served) if served else 0
print(f"{n:<5} {mode:<5} {served:>9} {disk:>11} {cluster_hit*100:>10.1f}% {ph:>9} {pe:>9} {100*disk/served if served else 0:>11.1f}")
EOF
  kill "${pids[@]}" 2>/dev/null || true; wait "${pids[@]}" 2>/dev/null || true
}

for n in $PODS; do
  run_case "$n" off
  [ "$n" -gt 1 ] && run_case "$n" on
done
echo; echo "saved to $OUT"
