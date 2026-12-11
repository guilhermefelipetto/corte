#!/usr/bin/env bash
# Converts every video above 60 fps in a folder to 60 fps (drops every other frame, H.264 NVENC, audio copied),
# moves the original into <folder>/../_originais_120fps and puts the 60 fps file in its place (same name, same date).
# Usage: tools/para60fps.sh <pasta>     (needs ffmpeg with h264_nvenc in the PATH)
set -u
DIR="${1:?uso: para60fps.sh <pasta com os videos>}"
BACKUP="$(dirname "$DIR")/_originais_120fps"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$BACKUP"
for f in "$DIR"/*.mp4; do
  [ -f "$f" ] || continue
  n=$(basename "$f")
  fps=$(ffprobe -v error -select_streams v:0 -show_entries stream=avg_frame_rate -of csv=p=0 "$f")
  num=${fps%/*}; den=${fps#*/}; [ -z "$den" ] && den=1
  if [ $(( num / den )) -le 61 ]; then echo "pula ($fps): $n"; continue; fi
  vb=$(ffprobe -v error -select_streams v:0 -show_entries stream=bit_rate -of csv=p=0 "$f")
  out="$TMP/$n"
  # constant quality 19, but never above the original's bitrate (some were already exported lean)
  ffmpeg -v error -y -i "$f" -map 0:v:0 -map 0:a? -vf fps=60 -c:v h264_nvenc -preset p7 -tune hq -rc vbr -cq 19 -b:v 0 \
    -maxrate "$vb" -bufsize $(( vb * 2 )) -profile:v high -pix_fmt yuv420p -c:a copy -movflags +faststart "$out" || { echo "FALHOU: $n"; continue; }
  d0=$(ffprobe -v error -show_entries format=duration -of csv=p=0 "$f")
  d1=$(ffprobe -v error -show_entries format=duration -of csv=p=0 "$out")
  r1=$(ffprobe -v error -select_streams v:0 -show_entries stream=avg_frame_rate -of csv=p=0 "$out")
  echo "ok: $n | $fps -> $r1 | dur $d0 -> $d1 | $(( $(stat -c %s "$f") / 1000000 )) MB -> $(( $(stat -c %s "$out") / 1000000 )) MB"
  touch -r "$f" "$out"
  mv "$f" "$BACKUP/$n" && mv "$out" "$DIR/$n"
done
