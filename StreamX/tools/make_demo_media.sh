#!/usr/bin/env bash
# Creates the demo videos demo2 (RGB Waves) and demo3 (Game of Cells) that media/titles.json lists, and the demo1 poster.
# Needs ffmpeg. Run once from the project folder:   tools/make_demo_media.sh
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT
mk() {  # id  video-source  tone-frequency
  ffmpeg -nostdin -loglevel error -y -f lavfi -i "$2" -f lavfi -i "sine=frequency=$3:sample_rate=44100" -t 32 \
    -c:v libx264 -preset ultrafast -crf 20 -pix_fmt yuv420p -c:a aac "$TMP/$1.mp4"
  FFMPEG_LOGLEVEL=error "$ROOT/tools/encode.sh" "$TMP/$1.mp4" "$1" >/dev/null
  echo "made $1"
}
mk demo2 "rgbtestsrc=size=1280x720:rate=24" 440
mk demo3 "life=size=1280x720:rate=24:mold=10:ratio=0.08:random_seed=7:death_color=#c83232:life_color=#3ddc84,format=yuv420p" 330
mkdir -p "$ROOT/media/posters"
[ -f "$ROOT/media/hls/demo1/480p/seg_001.ts" ] && ffmpeg -nostdin -loglevel error -y -i "$ROOT/media/hls/demo1/480p/seg_001.ts" -frames:v 1 -vf scale=480:-2 "$ROOT/media/posters/demo1.jpg" && echo "made demo1 poster"
echo done
