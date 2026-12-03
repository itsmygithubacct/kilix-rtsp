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
# A shared source with 20 camera frames/s but a nominal rate of 120.
# Filling the raw pipe at the nominal rate holds up the archive writer.
mkdir "$dir/shared"
ffmpeg -nostdin -v error -f lavfi -i testsrc2=s=64x48:r=120:d=2 \
    -f lavfi -i sine=r=8000:d=2 -vf "select='not(mod(n,6))'" \
    -fps_mode passthrough -threads 1 -c:v libx264 -bf 0 -c:a pcm_alaw "$dir/shared.mkv"
"$fixture" "$dir/shared.mkv" "$dir/shared" > "$dir/shared.raw"
# Forty 64x48 RGBA frames, exactly once each.
test "$(wc -c < "$dir/shared.raw")" -eq 491520
if command -v ffprobe >/dev/null; then
    ffprobe -v error -count_packets -show_entries stream=codec_name,nb_read_packets \
        -of csv=p=0 "$dir"/shared/*.mkv > "$dir/shared.streams"
    ffprobe -v error -count_packets -show_entries stream=codec_name,nb_read_packets \
        -of csv=p=0 "$dir/shared.mkv" | cmp - "$dir/shared.streams"
fi
# Variable-rate playback: every frame, in order, at its own time, even for
# a consumer slower than the decoder, and from a seek as well.
ffmpeg -nostdin -v error -f lavfi -i testsrc2=s=64x48:r=10 -frames:v 6 \
    -vf "settb=1/1000,setpts='eq(N,1)*37+eq(N,2)*112+eq(N,3)*500+eq(N,4)*1533+eq(N,5)*2501'" \
    -fps_mode passthrough -c:v mpeg4 -g 100 -threads 1 "$dir/vfr.mkv"
status=0
"$fixture" --timestamps "$dir/vfr.mkv" 0 > "$dir/vfr.pts" || status=$?
if [ "$status" -eq 3 ]; then
    echo 'skipping frame timestamps (ffmpeg cannot report them)'
else
    test "$status" -eq 0
    printf '0\n37000\n112000\n500000\n1533000\n2501000\n' | cmp - "$dir/vfr.pts"
    "$fixture" --timestamps "$dir/vfr.mkv" 1 > "$dir/vfr-seek.pts"
    printf '1533000\n2501000\n' | cmp - "$dir/vfr-seek.pts"
fi
