#!/usr/bin/env bash
# Run a grid of experiments (ABR x policy x clients x seeds). Takes a while - run it overnight.
#   tools/run_grid.sh                 # small default grid
#   ABRS="rate buffer hysteresis" POLICIES="fifo goldsilver" CLIENTS="1 5 10" SEEDS="1 2 3" tools/run_grid.sh
set -euo pipefail
cd "$(dirname "$0")/.."
ABRS=${ABRS:-"rate buffer hysteresis bola mpc rmpc"}; POLICIES=${POLICIES:-"fifo goldsilver"}
CLIENTS=${CLIENTS:-"4 8"}; SEEDS=${SEEDS:-"1"}; TRACE=${TRACE:-traces/stepdown.csv}
for a in $ABRS; do for p in $POLICIES; do for n in $CLIENTS; do for s in $SEEDS; do
  g=$((n / 3)); [ "$g" -lt 1 ] && g=1
  echo "=== abr=$a policy=$p clients=$n gold=$g seed=$s"
  tools/run_experiment.sh --abr "$a" --policy "$p" --clients "$n" --gold "$g" --seed "$s" --trace "$TRACE" | tail -3
done; done; done; done
python3 tools/report.py || true
