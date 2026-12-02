#!/bin/sh
set -eu
case " $* " in
    *' -version '*) echo 'libavformat 61'; exit 0 ;;
esac
file=
for arg do
    case "$arg" in
        *example.invalid*) exit 7 ;;
        /dev/stdin) file=$arg ;;
    esac
done
test -n "$file"
test "$(stat -Lc %a "$file")" = 600
test "$(stat -Lc %h "$file")" = 0
grep -q 'example.invalid' "$file"
if grep -q rtsp_transport "$file"; then exit 8; fi
printf 'anonymous\n' > "$PRIVATE_INPUT_MARKER"
echo codec_type=video
