#!/bin/sh
set -eu
command -v ffmpeg >/dev/null || { echo 'skipping FFmpeg media fixture (ffmpeg unavailable)'; exit 0; }
fixture=$1
dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT
mkdir "$dir/rec"
ffmpeg -nostdin -v error -f lavfi -i testsrc2=s=64x48:r=10:d=2 \
    -c:v mpeg4 -g 100 -sc_threshold 0 -threads 1 "$dir/input.mkv"
"$fixture" "$dir/input.mkv" "$dir/rec" > "$dir/live"
test "$(wc -c < "$dir/live")" -eq 245760
"$fixture" "$dir"/rec/*.mkv > "$dir/replay"
cmp "$dir/live" "$dir/replay"
mkdir "$dir/long"
ffmpeg -nostdin -v error -f lavfi -i testsrc2=s=64x48:r=10:d=12 \
    -c:v mpeg4 -g 100 -sc_threshold 0 -threads 1 "$dir/long.mkv"
"$fixture" --watch "$dir/long.mkv" "$dir/long"
