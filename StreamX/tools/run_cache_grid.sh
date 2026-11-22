#!/usr/bin/env bash
# Realistic cache comparison on the REAL server: several titles with Zipf popularity, many clients that start at
# different times, and a cache that is smaller than the library, so the replacement policy really matters.
# LRU, LFU and ARC run in parallel (own server each) with the SAME client behaviour (same seed), then compare.py prints hit rates.
#   CACHE_MB=24 CLIENTS=16 SEEDS="1 2" tools/run_cache_grid.sh
set -euo pipefail
cd "$(dirname "$0")/.."
CACHE_MB=${CACHE_MB:-24}; CLIENTS=${CLIENTS:-16}; SEEDS=${SEEDS:-"1 2"}; VIDEOS=${VIDEOS:-"long1,long2,long3"}; SPREAD=${SPREAD:-60}
ABR=${ABR:-hysteresis}; mkdir -p runs/cache; port=8400
for seed in $SEEDS; do
  pids=()
  for pol in lru lfu arc; do
    port=$((port+1))
    tools/run_experiment.sh --abr "$ABR" --videos "$VIDEOS" --spread-s "$SPREAD" --clients "$CLIENTS" --gold $((CLIENTS/3)) --trace none \
      --seed "$seed" --cache-policy "$pol" --cache-mb "$CACHE_MB" --port "$port" --db "runs/cache/${pol}_s${seed}.db" > "runs/cache/${pol}_s${seed}.log" 2>&1 &
    pids+=($!)
  done
  wait "${pids[@]}" || true
  echo "finished seed=$seed"
done
python3 tools/compare.py runs/cache/*.db
