#!/usr/bin/env bash
# OPTIONAL: compile the C++ ABR to WebAssembly (needs Emscripten: https://emscripten.org/docs/getting_started/).
# The website works without this - it uses the JavaScript port web/js/abr.js, which is tested to match.
set -euo pipefail
cd "$(dirname "$0")/.."
emcc abr/abr_c.cpp -O2 -std=c++20 -s EXPORTED_FUNCTIONS='["_abr_choose"]' -s EXPORTED_RUNTIME_METHODS='["cwrap"]' \
     -s MODULARIZE=1 -s EXPORT_NAME=AbrModule -o web/js/abr_wasm.js
echo "built web/js/abr_wasm.js (+ .wasm). Load it with <script src=/js/abr_wasm.js> and call:"
echo "  const m = await AbrModule(); const choose = m.cwrap('abr_choose','number',['number','number','number','number','number','number','number','number']);"
echo "  choose(algo /*0 rate,1 buffer,2 hysteresis*/, bufferS, tputKbps, lastLevel, k0,k1,k2,k3)"
