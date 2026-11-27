#!/usr/bin/env bash
# Realistic ABR comparison on the REAL server: long video, bandwidth trace, round-trip delay, several clients.
# The 4 algorithms run in parallel (own server + port + database each), then compare.py prints all metrics.
#   RTTS="20 150" SEEDS="1 2" TRACE=traces/stepdown.csv tools/run_real_grid.sh
set -euo pipefail
cd "$(dirname "$0")/.."
RTTS=${RTTS:-"20 150"}; SEEDS=${SEEDS:-"1 2"}; TRACE=${TRACE:-traces/stepdown.csv}; VIDEO=${VIDEO:-long1}
CLIENTS=${CLIENTS:-6}; GOLD=${GOLD:-2}; CPOL=${CPOL:-lru}; mkdir -p runs
port=8300
for rtt in $RTTS; do for seed in $SEEDS; do
  pids=()
  for abr in rate buffer hysteresis bola mpc rmpc; do
    port=$((port+1))
    tools/run_experiment.sh --abr "$abr" --video "$VIDEO" --clients "$CLIENTS" --gold "$GOLD" --trace "$TRACE" --seed "$seed" \
      --rtt-ms "$rtt" --rtt-jitter-ms $((rtt/4)) --cache-policy "$CPOL" --port "$port" --db "runs/${abr}_rtt${rtt}_s${seed}.db" > "runs/${abr}_rtt${rtt}_s${seed}.log" 2>&1 &
    pids+=($!)
  done
  wait "${pids[@]}" || true
  echo "finished rtt=$rtt seed=$seed"
done; done
python3 tools/compare.py runs/*.db
