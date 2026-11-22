#!/usr/bin/env bash
# Encode a video into HLS (4 renditions, 4-second chunks) + master playlist + poster.
#   usage: tools/encode.sh <input-file> <video-id> [seconds-limit]
# Output: media/hls/<id>/{240p,360p,480p,720p}/seg_NNN.ts, media/hls/<id>/master.m3u8, media/posters/<id>.jpg
# Bitrates are constant (CBR-like) so chunk sizes clearly differ per level - good for ABR experiments.
# ffmpeg prints its normal output (stream info and live "frame= ... time= ... speed=" progress) to this terminal.
#   FFMPEG_LOGLEVEL=error  -> quiet      STREAMX_ROOT=/path -> write into another project root
# Lines starting with "[streamx]" are progress markers; the server reads them to drive the progress bar.
set -euo pipefail
IN=${1:?input file}; ID=${2:?video id (a-z0-9_-)}; LIMIT=${3:-}
ROOT="${STREAMX_ROOT:-$(cd "$(dirname "$0")/.." && pwd)}"
OUT="$ROOT/media/hls/$ID"; mkdir -p "$OUT" "$ROOT/media/posters"
T=(); [ -n "$LIMIT" ] && T=(-t "$LIMIT")
LOG=(-hide_banner -loglevel "${FFMPEG_LOGLEVEL:-info}" -stats)

DUR=$(ffprobe -v error -show_entries format=duration -of csv=p=0 "$IN" 2>/dev/null | head -n1 || true)
[ -n "$LIMIT" ] && DUR=$(awk -v d="${DUR:-0}" -v l="$LIMIT" 'BEGIN{print (d+0 < l+0 || l+0 == 0) ? d : l}')
echo "[streamx] duration=${DUR:-0}"

# height  video-kbps  master-BANDWIDTH(bits/s, video+audio)
LEVELS=("240 300 380000" "360 700 790000" "480 1500 1600000" "720 3000 3100000")
N=0
for L in "${LEVELS[@]}"; do
  set -- $L; H=$1; VB=$2; N=$((N+1))
  echo "[streamx] stage=$N/4 ${H}p"
  mkdir -p "$OUT/${H}p"
  ffmpeg -nostdin "${LOG[@]}" -y "${T[@]}" -i "$IN" -vf "scale=-2:$H" \
    -c:v libx264 -preset veryfast -profile:v main -b:v ${VB}k -minrate ${VB}k -maxrate ${VB}k -bufsize $((VB*2))k \
    -x264-params "nal-hrd=cbr:force-cfr=1" -force_key_frames "expr:gte(t,n_forced*4)" -sc_threshold 0 \
    -c:a aac -b:a 64k -ac 2 -f hls -hls_time 4 -hls_playlist_type vod \
    -hls_segment_filename "$OUT/${H}p/seg_%03d.ts" "$OUT/${H}p/index.m3u8"
done
{
  echo "#EXTM3U"
  for L in "${LEVELS[@]}"; do
    set -- $L; H=$1; BW=$3; W=$((H*16/9/2*2))
    echo "#EXT-X-STREAM-INF:BANDWIDTH=$BW,RESOLUTION=${W}x${H}"
    echo "${H}p/index.m3u8"
  done
} > "$OUT/master.m3u8"
echo "[streamx] stage=poster"
ffmpeg -nostdin "${LOG[@]}" -y -ss 5 -i "$IN" -frames:v 1 -vf scale=480:-2 "$ROOT/media/posters/$ID.jpg" ||
ffmpeg -nostdin "${LOG[@]}" -y -i "$IN" -frames:v 1 -vf scale=480:-2 "$ROOT/media/posters/$ID.jpg"   # clips shorter than 5 s
echo "[streamx] done"
echo "encoded $ID -> $OUT"
