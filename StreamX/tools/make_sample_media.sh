#!/usr/bin/env bash
# Creates 3 synthetic 32-second demo videos (no downloads needed) and encodes them to HLS.
# Replace them with real videos any time:  tools/encode.sh my_movie.mp4 mymovie 120
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT
mk() { # id  lavfi-video-source  audio-frequency
  ffmpeg -nostdin -loglevel error -y -f lavfi -i "$2" -f lavfi -i "sine=frequency=$3:sample_rate=44100" -t 32 \
    -c:v libx264 -preset ultrafast -crf 20 -pix_fmt yuv420p -c:a aac "$TMP/$1.mp4"
  "$ROOT/tools/encode.sh" "$TMP/$1.mp4" "$1"
}
mk demo1 "testsrc2=size=1280x720:rate=24" 440
mk demo2 "rgbtestsrc=size=1280x720:rate=24" 330
mk demo3 "life=s=1280x720:mold=10:r=24:ratio=0.1:death_color=#C83232:life_color=#00ff88" 550
echo "done. media/hls has: $(ls "$ROOT/media/hls" | tr '\n' ' ')"
