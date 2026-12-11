#!/usr/bin/env bash
# Generates the clips the --selftest uses (needs ffmpeg). Same as make_media.bat.
set -e
cd "$(dirname "$0")"
mkdir -p media
ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=1920x1080:rate=60:duration=6 -f lavfi -i sine=frequency=440:duration=6 -c:v libx264 -preset veryfast -pix_fmt yuv420p -g 60 -c:a aac -shortest media/a_1080p60.mp4
ffmpeg -hide_banner -loglevel error -y -f lavfi -i smptehdbars=size=1280x720:rate=30:duration=5 -f lavfi -i sine=frequency=660:sample_rate=44100:duration=5 -c:v libx264 -preset veryfast -pix_fmt yuv420p -c:a aac -shortest media/b_720p30.mp4
ffmpeg -hide_banner -loglevel error -y -f lavfi -i sine=frequency=220:duration=4 -ac 1 media/c_tone.wav
ffmpeg -hide_banner -loglevel error -y -f lavfi -i mandelbrot=size=800x600 -frames:v 1 media/d_image.png
ffmpeg -hide_banner -loglevel error -y -f lavfi -i "color=c=black:s=320x240:r=60:d=1,format=yuv420p,geq=lum='16+3*N':cb=128:cr=128" -c:v libx264 -preset veryfast -crf 1 -bf 3 -g 30 -pix_fmt yuv420p media/e_frames.mp4
echo OK
