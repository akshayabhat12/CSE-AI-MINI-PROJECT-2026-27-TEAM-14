#!/usr/bin/env bash
# Run ONE experiment: start the server with the chosen settings, run the simulated clients,
# store everything in results.db, stop the server.
#
#   tools/run_experiment.sh --abr hysteresis --policy goldsilver --clients 10 --gold 3 \
#                           --trace traces/stepdown.csv --seed 1
# Realism options: --video long1 (120 s)  --rtt-ms 80 --rtt-jitter-ms 20  --cache-policy lru|lfu|arc  --cache-mb N
# More options: --workers N  --cache-mb N  --segments N  --server-args "--max-pending 4 --aging-ms 500"  --trace none
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; cd "$ROOT"
ABR=hysteresis; POLICY=goldsilver; CLIENTS=6; GOLD=2; TRACE=traces/stepdown.csv; SEED=1; VIDEO=demo1; PORT=8090
DB=results.db; WORKERS=8; SEGMENTS=0; BIN=build; CACHE=64; SERVER_ARGS=""; CPOL=lru; RTT=0; JIT=0; LOSS=0; VIDEOS=""; SPREAD=1.2; KEYV="exp-$$-$RANDOM"
while [ $# -gt 0 ]; do case "$1" in
  --abr) ABR=$2; shift 2;; --policy) POLICY=$2; shift 2;; --clients) CLIENTS=$2; shift 2;; --gold) GOLD=$2; shift 2;;
  --trace) TRACE=$2; shift 2;; --seed) SEED=$2; shift 2;; --video) VIDEO=$2; shift 2;; --port) PORT=$2; shift 2;;
  --db) DB=$2; shift 2;; --workers) WORKERS=$2; shift 2;; --segments) SEGMENTS=$2; shift 2;; --build-dir) BIN=$2; shift 2;; --cache-mb) CACHE=$2; shift 2;; --server-args) SERVER_ARGS=$2; shift 2;; --cache-policy) CPOL=$2; shift 2;; --rtt-ms) RTT=$2; shift 2;; --rtt-jitter-ms) JIT=$2; shift 2;; --loss-pct) LOSS=$2; shift 2;; --videos) VIDEOS=$2; shift 2;; --spread-s) SPREAD=$2; shift 2;;
  *) echo "unknown option $1"; exit 2;; esac; done
[ -x "$BIN/streamx" ] || { echo "build first: cmake -S . -B build && cmake --build build -j"; exit 1; }
TRACE_ARGS=(); LABEL=unlimited
if [ "$TRACE" != "none" ]; then TRACE_ARGS=(--trace "$TRACE" --trace-loop); LABEL=$(basename "$TRACE" .csv); fi
LABEL="${LABEL}_${CPOL}_rtt${RTT}"; [ "$LOSS" != "0" ] && LABEL="${LABEL}_loss${LOSS}"
"$BIN/streamx" --root . --port "$PORT" --db "$DB" --policy "$POLICY" --workers "$WORKERS" --cache-mb "$CACHE" --cache-policy "$CPOL" --load-key "$KEYV" --admin-password "exp-admin-$KEYV" --rtt-ms "$RTT" --rtt-jitter-ms "$JIT" --loss-pct "$LOSS" $SERVER_ARGS "${TRACE_ARGS[@]}" > /tmp/streamx_exp_$PORT.log 2>&1 &
SRV=$!; trap 'kill $SRV 2>/dev/null || true; wait $SRV 2>/dev/null || true' EXIT
for i in $(seq 1 50); do curl -sf "localhost:$PORT/api/health" >/dev/null && break; sleep 0.1; done
SEG=(); [ "$SEGMENTS" != "0" ] && SEG=(--segments "$SEGMENTS")
VARGS=(--video "$VIDEO"); [ -n "$VIDEOS" ] && VARGS=(--videos "$VIDEOS")
"$BIN/loadgen" --port "$PORT" "${VARGS[@]}" --spread-s "$SPREAD" --clients "$CLIENTS" --gold "$GOLD" --abr "$ABR" --seed "$SEED" \
               --load-key "$KEYV" --experiment --trace-label "$LABEL" "${SEG[@]}" || echo "(loadgen exit code $? - some clients did not finish, see results above)"
echo
curl -s -H "X-Load-Key: $KEYV" "localhost:$PORT/api/stats" | python3 -c "
import json,sys
s=json.load(sys.stdin)
print('server: policy=%s workers=%d served gold/silver=%d/%d rejected(503)=%d cache hit=%.0f%% (%d hits, %d misses) avg queue wait gold=%.1f ms silver=%.1f ms db rows=%d dropped=%d' % (
  s['policy'],s['workers'],s['served']['gold'],s['served']['silver'],s['rejected'],s['cache']['hit_ratio']*100,s['cache']['hits'],s['cache']['misses'],
  s['wait_ms']['gold'],s['wait_ms']['silver'],s['db']['written'],s['db']['dropped']))"
