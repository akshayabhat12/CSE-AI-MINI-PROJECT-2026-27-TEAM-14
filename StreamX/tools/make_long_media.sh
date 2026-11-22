#!/usr/bin/env bash
# Creates long synthetic videos for realistic experiments (default 120 s = 30 chunks of 4 s per video).
#   tools/make_long_media.sh [seconds] [count]     -> media/hls/long1 ... longN
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; SECS=${1:-120}; COUNT=${2:-3}
TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT
SRC=("testsrc2=size=1280x720:rate=24" "rgbtestsrc=size=1280x720:rate=24" "mandelbrot=size=1280x720:rate=24")
for i in $(seq 1 "$COUNT"); do
  ffmpeg -nostdin -loglevel error -y -f lavfi -i "${SRC[$(((i-1)%3))]}" -f lavfi -i "sine=frequency=$((300+i*80)):sample_rate=44100" -t "$SECS" \
    -c:v libx264 -preset ultrafast -crf 20 -pix_fmt yuv420p -c:a aac "$TMP/long$i.mp4"
  FFMPEG_LOGLEVEL=error "$ROOT/tools/encode.sh" "$TMP/long$i.mp4" "long$i" >/dev/null
done
echo "done: $(ls "$ROOT/media/hls" | tr '\n' ' ')"
