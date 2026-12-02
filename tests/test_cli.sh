#!/bin/sh
set -eu

binary=$1
fake=$2
scratch=$(mktemp -d)
trap 'rm -rf -- "$scratch"' EXIT HUP INT TERM

expect_status()
{
    expected=$1
    description=$2
    shift 2

    set +e
    "$@" >"$scratch/stdout" 2>"$scratch/stderr"
    actual=$?
    set -e
    if [ "$actual" -ne "$expected" ]; then
        printf 'not ok %s (expected %s, got %s)\n' \
            "$description" "$expected" "$actual" >&2
        sed -n '1,20p' "$scratch/stderr" >&2
        exit 1
    fi
}

export KILIX_RTSP_HOME=$scratch

expect_status 0 help "$binary" --help
expect_status 2 "unknown command" "$binary" unknown
expect_status 2 "view needs target" "$binary" view
expect_status 2 "view rejects extra target" "$binary" view one two
expect_status 2 "fps rejects text" "$binary" view --fps nope one
expect_status 2 "fps rejects negative" "$binary" view --fps -1 one
expect_status 2 "fps rejects explicit sign" "$binary" view --fps +1 one
expect_status 2 "fps rejects whitespace" "$binary" view --fps " 1" one
expect_status 2 "fps rejects overflow" "$binary" view --fps 999999999999 one
expect_status 2 "fps needs value" "$binary" view one --fps
expect_status 2 "config needs value" "$binary" list --config
expect_status 2 "list rejects target" "$binary" list one
expect_status 2 "probe rejects view option" "$binary" probe --fps 10 \
    rtsp://example.invalid/live
expect_status 2 "buffer rejects the ambiguous 10m" "$binary" view \
    --buffer 10m rtsp://example.invalid/live
expect_status 2 "buffer rejects a bare number" "$binary" view --buffer 10 \
    rtsp://example.invalid/live
expect_status 2 "buffer needs a value" "$binary" view rtsp://example.invalid/live \
    --buffer
expect_status 2 "buffer applies to view only" "$binary" list --buffer 2G
expect_status 2 "detect applies to view only" "$binary" probe --detect \
    rtsp://example.invalid/live
expect_status 2 "mosaic rejects tier" "$binary" mosaic --tier main
expect_status 2 "mosaic rejects seventeenth target" "$binary" mosaic \
    a b c d e f g h i j k l m n o p q

set +e
FAKE_FFPROBE_MODE=valid KILIX_RTSP_FFPROBE=$fake \
    "$binary" probe 'rtsp://u:p@example.invalid/a;literal' \
    >"$scratch/stdout" 2>"$scratch/stderr"
actual=$?
set -e
if [ "$actual" -ne 0 ] || ! grep -q 'codec_type=video' "$scratch/stdout"; then
    printf 'not ok valid CLI probe\n' >&2
    sed -n '1,20p' "$scratch/stderr" >&2
    exit 1
fi

set +e
FAKE_FFPROBE_MODE=novideo KILIX_RTSP_FFPROBE=$fake \
    "$binary" probe rtsp://example.invalid/audio \
    >"$scratch/stdout" 2>"$scratch/stderr"
actual=$?
set -e
if [ "$actual" -ne 1 ] || ! grep -q 'no video stream' "$scratch/stderr"; then
    printf 'not ok audio-only CLI probe\n' >&2
    exit 1
fi

set +e
FAKE_FFPROBE_MODE=emptyvideo KILIX_RTSP_FFPROBE=$fake \
    "$binary" probe rtsp://example.invalid/empty \
    >"$scratch/stdout" 2>"$scratch/stderr"
actual=$?
set -e
if [ "$actual" -ne 1 ] || ! grep -q 'did not describe' "$scratch/stderr"; then
    printf 'not ok incomplete CLI probe\n' >&2
    exit 1
fi

(umask 077 && printf '%s\n' '[camera "cam1"]' 'main = rtsp://example.invalid/live?ticket=opaque-marker' >"$scratch/streams")
for action in list probe; do
    set -- "$action" --config "$scratch/streams"
    if [ "$action" = probe ]; then set -- "$@" cam1; fi
    FAKE_FFPROBE_MODE=valid KILIX_RTSP_FFPROBE=$fake "$binary" "$@" >"$scratch/query" 2>&1
    grep -q 'example.invalid' "$scratch/query"
    if grep -q 'opaque-marker' "$scratch/query"; then
        echo "query marker in $action diagnostics" >&2
        exit 1
    fi
done

# The probe's child gets the private manifest on an unlinked descriptor.
cat >"$scratch/check-input" <<'SCRIPT'
#!/bin/sh
set -eu
test "$(stat -Lc %h /dev/stdin)" = 0
read -r header
test "$header" = 'ffconcat version 1.0'
printf '[STREAM]\ncodec_type=video\nwidth=32\npix_fmt=yuv420p\n[/STREAM]\n'
SCRIPT
chmod 700 "$scratch/check-input"
(umask 077 && printf '%s\n' '[camera "cam1"]' 'main = rtsp://cam1@example.invalid/live' >"$scratch/streams")
KILIX_RTSP_FFPROBE="$scratch/check-input" "$binary" probe cam1 --config "$scratch/streams" \
    >"$scratch/stdout" 2>"$scratch/stderr"
grep -q 'codec_type=video' "$scratch/stdout"

cat > "$scratch/transport" <<'SH'
#!/bin/sh
for input do :; done
test "$input" = /dev/stdin || exit 2
test "$(stat -Lc %h "$input")" = 0 || exit 2
if grep -q '^option rtsp_transport tcp$' "$input"; then
    echo tcp >> "$TRANSPORT_LOG"
    exit 1
fi
echo default >> "$TRANSPORT_LOG"
printf 'codec_type=video\nwidth=64\npix_fmt=yuv420p\n'
SH
chmod 700 "$scratch/transport"
export TRANSPORT_LOG="$scratch/attempts"
expect_status 0 "private transport fallback" env KILIX_RTSP_FFPROBE="$scratch/transport" \
    "$binary" probe 'rtsp://cam1@example.invalid/live'
test "$(cat "$TRANSPORT_LOG")" = "$(printf 'tcp\ndefault')"

printf 'ok cli validation and probe\n'
