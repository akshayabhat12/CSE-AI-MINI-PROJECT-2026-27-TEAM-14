#!/usr/bin/env bash
# One-command helper:   ./run.sh            build (if needed) and start the server on http://localhost:8080
#                       ./run.sh test       build and run all tests
#                       ./run.sh demo       start the server with a slow-network trace and 8 simulated clients
set -euo pipefail
cd "$(dirname "$0")"
if [ ! -x build/streamx ]; then cmake -S . -B build -DCMAKE_BUILD_TYPE=Release >/dev/null && cmake --build build -j"$(nproc)"; fi
if [ ! -d media/hls/demo1 ]; then echo "creating sample videos..."; bash tools/make_sample_media.sh; fi
case "${1:-}" in
  test) cmake --build build -j"$(nproc)" && (cd build && ctest --output-on-failure) && node tests/test_abr_js.js ;;
  demo) ./build/streamx --root . --port 8080 --trace traces/stepdown.csv --trace-loop &
        SRV=$!; trap 'kill $SRV 2>/dev/null' EXIT; sleep 1
        echo "open http://localhost:8080  (dashboard: /admin.html) - starting 8 simulated clients (3 Gold, 5 Silver)"
        ./build/loadgen --port 8080 --clients 8 --gold 3 --abr hysteresis --experiment --trace-label stepdown
        echo "load test finished - the server keeps running, press Ctrl+C to stop"; wait $SRV ;;
  *)    exec ./build/streamx --root . "$@" ;;
esac
