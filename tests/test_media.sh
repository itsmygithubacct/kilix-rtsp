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
if command -v ffprobe >/dev/null; then
    ffprobe -v error -select_streams v:0 -show_packets -show_entries packet=dts \
        -of csv=p=0 "$dir"/rec/*.mkv | awk 'NR == 1 && $1 != 0 {exit 1} NR > 1 && $1 < last {exit 1} {last=$1} END {if (!NR) exit 1}'
fi
"$fixture" "$dir/input.mkv" > "$dir/cam1" &
first=$!
"$fixture" "$dir/input.mkv" > "$dir/cam2" &
second=$!
wait "$first"
wait "$second"
cmp "$dir/cam1" "$dir/live"
cmp "$dir/cam2" "$dir/live"
