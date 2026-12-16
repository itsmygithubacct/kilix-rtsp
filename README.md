# kilix-rtsp

`kilix-rtsp` is a C11/POSIX library and command that pulls RTSP camera streams
and presents them inside a terminal through the [Kitty graphics
protocol](https://sw.kovidgoyal.net/kitty/graphics-protocol/). One camera fills
the window; several compose into a mosaic.

Acquisition is a supervised `ffmpeg` subprocess per stream. The library reads
fixed-size frames from a pipe, and a watchdog restarts a stream that dies *or*
stays connected while silently delivering nothing — which is how network
cameras usually fail. The same process can copy the compressed stream into
recording segments without opening a second camera session. Frames reach the
terminal through
[`kitty-framebuffer`](https://github.com/itsmygithubacct/kitty-framebuffer).

The library owns acquisition, presentation, and optional segmentation.
Retention policy and object detection remain a consumer's concern.

## Checkout, build and test

```sh
git clone --recurse-submodules https://github.com/itsmygithubacct/kilix-rtsp.git
cd kilix-rtsp
make
make test
make sanitize
```

The submodules are required: the terminal-facing commands build against
`kitty-terminal-session`, `soft-raster` and `kitty-pty-broker`. The library
itself — acquisition and recording — depends on none of them.

Dependencies are a C11 compiler, POSIX, pthreads, OpenSSL's `libssl` (Debian
`libssl-dev`, for checking secure camera certificates), and the **`ffmpeg` binary at
runtime** — not the FFmpeg libraries at link time. `kilix-rtsp` never links
`libavcodec`; it spawns `ffmpeg` and reads raw frames from its stdout. That
keeps codec failures in a separate, restartable process, makes the pipe
self-framing (a fixed pixel format means one frame is exactly
`width * height * 4` bytes), and picks up whatever hardware acceleration the
installed ffmpeg has.

## Use

```sh
kilix-rtsp list                    # configured cameras and groups
kilix-rtsp probe <name|url>        # stream properties
kilix-rtsp view   <name|url>       # one camera filling the window
kilix-rtsp mosaic [group|name...]  # several cameras in a grid
```

`probe` accepts a bare URL as well as a configured name, so it is useful before
any configuration exists. It prints `key=value` on stdout and progress on
stderr, so the output pipes cleanly. `mosaic` with no argument shows every
configured camera.

Options: `--tier main|sub`, `--fps <n>`, `--config <path>`, and `--tab` to open
a view in a new terminal tab. `view` also takes `--buffer` and `--detect`,
described below. `--fps` applies to views and mosaics. Options are
command-specific: an option a command would ignore is rejected, as are malformed
numbers, extra targets, and mosaics larger than 16 cameras. `q` or escape quits.

Every camera publishes more than one stream, and the right one depends on how
large it will be drawn: a mosaic tile wants the substream, because scaling a
640×360 source into a 320×180 tile already discards half the pixels, while a
full-window view wants the main stream rather than upscaling a substream the
camera is already encoding at higher resolution. `view` and `mosaic` default
accordingly.

Cost follows output pixels rather than camera count, which is not the intuitive
result: on one machine a seven-camera grid measured cheaper per camera than a
single full-window view, because each tile decodes to a small frame.

A healthy full-window source is decoded directly as RGBA and handed to the
presenter without a separate full-frame format conversion. A degraded/frozen
frame is copied only when a status banner must be drawn. Mosaic sources decode
to their tile sizes, and independent camera arrivals are coalesced into at most
20 composites per second rather than redrawing once per tile event. The mosaic
canvas persists between composites, so each one redraws only the tiles that
changed and tells the presenter exactly which regions those were; the presenter
patches the on-screen image rather than retransmitting the canvas, falling back
to a full frame by itself whenever patching cannot help.

## History and detection in a view

A `view` keeps a rolling history behind the live picture and can draw object
detections over it. Both are driven from the keyboard, and a small strip of
help appears at the foot of the picture for a few seconds after any key or
click.

| Key | Does |
| --- | --- |
| Left / Right | 10 seconds back / forward |
| Shift+Left / Shift+Right, PgUp / PgDn | 60 seconds back / forward |
| Home | the oldest moment in the buffer |
| End | back to live |
| Space | pause and resume (a pause holds the frame; resuming carries on from it) |
| `d`, or click the button | object detection on / off |
| `?` or `h` | keep the help strip up |
| `q`, Esc | quit |

Replay runs at the speed it was recorded and keeps its distance from live:
watch from three minutes back and you are still three minutes back a minute
later. Stepping forward into the last two seconds returns to live.

### The buffer

The history rides on the same ffmpeg session as the picture: the camera sees
one client, and the segments are the camera's own bitstream copied to disk
(`-c copy`, ten seconds each), never re-encoded. They live under
`cache/buffer/<camera>.<pid>/` and are deleted as they age out and when the
view quits; directories left by a process that was killed are swept at the
next start.

`--buffer` takes `auto` (the default), `off`, a size (`500M`, `2G`, `1.5GiB`)
or a duration (`90s`, `10min`, `2h`). A size or a duration must carry its
unit; a bare number and a lowercase `m` are refused, because `10m` means ten
minutes to one reader and ten megabytes to another. The same value can be set
with `KILIX_RTSP_BUFFER` or `buffer = 2G` in `config/settings.conf`, and the
command line wins over the environment, which wins over the file.

The default is sized for the disk it lands on: a tenth of the free space,
never less than 256 MiB nor more than 8 GiB, and never any of the space that
has to stay free (the larger of 2 GiB and 5% of the disk). An explicit size is
held to the same limit and cut to fit, with a duration also capped by the
disk. Below 64 MiB of usable room there is no history and the view says so
when a history key is pressed. An ordinary file is its own history and is
never buffered.

### Detection

The button, or `d`, starts the detector named by `KILIX_OBJECT_DETECTOR`,
else the YOLOX runtime `kilix install yolox` sets up, else the YOLO one, and
draws its boxes and labels over the picture, live or replayed. With none
installed the view says `kilix yolox install`; a variable naming a path that
no longer exists is ignored in favour of what is installed.

The detector is a subprocess speaking the pipe contract kilix-look uses: one
square of BGRA in (the frame fitted and centred, each output pixel the average
of what it covers), `float32[20][6]` out of `[class, score, y0, x0, y1, x1]`
normalised to that square. kilix-rtsp implements the client itself because
kilix-object-detect carries kilix-rtsp as a submodule, not the other way
round. It runs on a worker thread, at most about five frames a second, so a
model that takes a minute to load never stops the picture; boxes older than
two and a half seconds are dropped rather than left where something used to be.

## Sharing one decode

Decoding is the most expensive thing this library does — a full-screen
source runs 21–44% of a core — so a second consumer that decodes its own copy
doubles the largest cost in the system to produce bytes that already exist. Two
viewers on one camera used to do exactly that.

A source can instead publish frames into a named POSIX shared-memory ring that
other processes attach to:

```c
krtsp_frame *ring;
krtsp_frame_init_shared(&ring, "sample-camera", 640, 360, /* max_readers */ 4);

/* elsewhere, in another process */
krtsp_frame *reader;
krtsp_frame_attach(&reader, "sample-camera");
```

Readers get the same borrow/release contract as an in-process consumer. The ring
holds `max_readers + 2` slots — one the producer is filling, one holding the
newest frame, and one per reader currently holding a borrow — and a borrow that
would leave the producer nowhere to write is refused rather than overwriting a
slot somebody is reading. `max_readers` counts *simultaneous borrows*, not
attached processes; readers that borrow and release promptly share far fewer
slots than their number. Each ring registers up to 30 attached handles;
additional attach requests fail until a handle disconnects. Protocol version 4
requires restarting the producer and its viewers with matching libraries.

A producer holds a lifetime lock. Creating the same name while that producer is
alive fails instead of unlinking a live feed; after a crash, a successor can
identify and replace the orphan. Reader leases are tied to process IDs, so a
reader killed while borrowing is reclaimed when the ring reaches capacity. The
shared mutex is robust on Linux and repairs derived pin state if a process dies
inside a critical section. Attach validates the exact object owner, mode, size,
geometry, protocol version, and live-producer lock before mapping it.

Frames are not authenticated. Anything able to open the object can read the
camera's pixels, so it is forced to exact mode `0600` even under a stricter
umask.

## Recording

The same ffmpeg process can also write the camera's own bitstream to disk, so
one RTSP session serves both a viewer and an archive — which matters because
some cameras refuse a second concurrent session:

```c
options.roles = KRTSP_ROLE_DECODE | KRTSP_ROLE_RECORD;
options.record_dir = "/srv/video/sample-camera";
```

`roles` is a bitmask because all three combinations are real. `KRTSP_ROLE_RECORD`
alone never decodes at all: the segmenter copies packets straight to disk, so the
camera costs I/O and nothing else.

Recording never re-encodes — at the same resolution, re-encoding reliably
produces *larger* files than the camera's own stream while burning a core.

**Segments are Matroska by default.** mp4 cannot mux the `pcm_alaw` audio many
cameras carry — `-c copy` fails outright — and MPEG-TS accepts it while silently
dropping the audio stream. Matroska carries it untouched and tolerates a segment
truncated by a power cut. The pattern's extension picks the container, so
overriding it is a one-line change.

Two things about segment timing are worth knowing before they surprise you:

- **`segment_seconds` is a lower bound, honoured at the next keyframe.** With
  `-c copy` there is nowhere else to cut, so a camera with a 4-second GOP turns a
  10-second request into ~12-second files.
- **A segment's name is its identity, not its time.** The muxer truncates
  whatever already has the name it opens, so a name must never repeat. A
  wall-clock name repeats whenever two segments start in one second — a
  process catching up faster than real time, a reconnect, a clock stepped back.

So a source recording with the default pattern numbers its segments within a
session. Each spawn of the ffmpeg child is one session, with a name no other
session in the directory holds (`YYYYmmddTHHMMSSZ-xxxxxxxx`, UTC and a random
tag, claimed by hard-linking its index into place, which fails rather than
replaces a taken name):

```
20261202T101500Z-3fa2c901-000000.mkv
20261202T101500Z-3fa2c901-000001.mkv
.20261202T101500Z-3fa2c901.kseg        the session's index and lease
```

The index is append-only text, one line per event, each synced before the
next: `open <n> <start-ns>` when the muxer opens segment *n* and
`done <n> <start-ns> <end-ns>` once it is closed. That is where a segment's
wall-clock start and end live; read them with `krtsp_segments_list()`, never
from the name.

The muxer can write pictures that FFmpeg buffered before it opened the
first file. For numbered RTSP recordings, both the RTSP input and the
optional concat demuxer use a two-frame budget for estimating the frame
rate. This reduces the delay on startup and reconnect while leaving codec
and audio discovery enabled. The index still reflects the recorder's
clock, so its times can differ from the timestamps on the camera.

The index file is also the session's lease: it is `flock()`ed for the life
of the session and the lock is shared with the ffmpeg child, so it is held
while either process lives. `krtsp_segment.finalized` follows from it. A
session whose lock is free is over, so all its segments are closed. In a live
session one muxer writes the segments in order and closes each before opening
the next, so only the highest-numbered one can be open. Neither rule reads a
clock, so a clock stepped back or two writers in one directory cannot make an
open segment look finished. Delete with `krtsp_segments_remove()`, which
refuses anything not finalized.

A recorder that dies leaves its lease behind with it. The next session in the
directory first runs `krtsp_segments_recover()`, which records the missing
end times (from each file's last write) and drops indexes left with no
segments. A torn last line in an index is ignored.

Footage named by the old pattern, `%Y-%m-%d_%H.%M.%S.mkv`, is still listed,
with its start read from the name in local time. Nothing records its writer,
so it counts as finalized only after `KRTSP_SEGMENT_QUIET_SECONDS` without a
write. A custom `record_pattern` opts out of sessions and is treated the same
way; making its names unique is then the caller's job.

A custom pattern containing `/` builds a date hierarchy, which needs the muxer
to create directories. Not every ffmpeg can: **5.1 has `-strftime` but not
`-strftime_mkdir`**, and the failure is silent until an hour rolls over and every
segment starts failing. `krtsp_ffmpeg_supports_segment_mkdir()` reports whether
a hierarchical one is safe on the binary in use.

FFmpeg's RTSP input leaves the first packet of a session without a timestamp.
When that packet is a keyframe - typical of a camera with B-frames reached
through an on-demand relay - a stream copy hands it to the Matroska muxer,
which refuses it ("Can't write packet with unknown timestamp") and ends the
whole process, losing the seconds until its restart at every start. Where the
binary has the `setts` bitstream filter (ffmpeg 4.4 and later,
`krtsp_ffmpeg_supports_timestamp_fill()`), `krtsp_source` sets
`record_fill_timestamps`, and such a packet is given the time the stream starts
from instead. Only timestamps change; the archived bytes are the camera's.

Health is tracked per role. A camera can deliver frames while its segmenter is
stuck on a full disk, or write segments after the decode pipe has stopped, so
each sink has its own staleness timer and `krtsp_source_status()` reports the
worse of the two.

Each restart begins a fresh health interval: an old manifest cannot make a new
recording process look online, and a process only resets exponential backoff
after every requested role has produced output for the configured stable
period. Record-only sources allocate no raw-frame ring, pipe, or reader thread.

Capability and metadata probes are direct `posix_spawnp()` calls, never shell
commands. Their output is drained while the child runs, bounded in memory, and
guarded by a monotonic hard deadline, so a silent or flooding binary cannot hang
the caller. FFmpeg capabilities are cached once per binary path and concurrent
requests for unrelated capabilities remain independent.

## Configuration

Configuration and data live **outside this repository**, under
`~/.local/gpu_terminal/kilix-rtsp/`:

```
config/   camera definitions and groups
data/     durable output
cache/    regenerable scratch
state/    saved layout and per-camera status
logs/     per-source ffmpeg stderr
```

Override the root with `KILIX_RTSP_HOME`. The `ffmpeg` and `ffprobe` binaries
can be overridden with `KILIX_RTSP_FFMPEG` and `KILIX_RTSP_FFPROBE`, which
matters on hosts carrying a vendor build with different codec support than the
distribution's.

The component-owned root and its leaf directories must be real directories,
owned by the current user, at exact mode `0700`; symlinks and loose permissions
are refused. On an older manually created installation, repair them before use:

```sh
chmod 700 ~/.local/gpu_terminal/kilix-rtsp \
          ~/.local/gpu_terminal/kilix-rtsp/config
```

Start from `examples/cameras.conf.example`:

```sh
mkdir -p ~/.local/gpu_terminal/kilix-rtsp/config
chmod 700 ~/.local/gpu_terminal/kilix-rtsp \
          ~/.local/gpu_terminal/kilix-rtsp/config
cp examples/cameras.conf.example \
   ~/.local/gpu_terminal/kilix-rtsp/config/cameras.conf
chmod 600 ~/.local/gpu_terminal/kilix-rtsp/config/cameras.conf
```

**Camera configuration is a secret file.** RTSP URLs embed credentials as
`rtsp://user:password@host/path`, so it is refused unless it is a non-symlink
regular file owned by you with no group or world permission bits. The opened
descriptor itself is checked, closing path-replacement races. The file never
lives in the work tree, parse input is bounded, duplicate/empty definitions are
rejected, and errors never quote a URL. URLs are redacted wherever they are
shown.

Passwords containing `@` or `:` are handled automatically. Passwords containing
`/`, `?` or `#` must be percent-encoded in the config file — each of those ends
the URL's authority, so `rtsp://u:a/b@host/1` genuinely parses as host `u` with
path `/b@host/1` under any conforming parser, and nothing downstream can recover
what was meant. Existing valid percent triplets are preserved rather than
encoded a second time; malformed percent sequences are encoded literally.

### Secure streams (`rtsps://`)

FFmpeg does not check RTSPS certificates. Its RTSPS demuxer ignores
`tls_verify` and `ca_file`, so FFmpeg 7.1.5 sends requests and credentials to
a server with an untrusted or wrong-host certificate. kilix-rtsp therefore
never hands FFmpeg an `rtsps://` URL to check. It opens the TLS connection
itself and checks the certificate. FFmpeg then gets plain RTSP over a loopback
relay to that verified connection, with TLS left out of its protocol
whitelist, so a redirect can't reach an unchecked server. Every reconnection
is checked again. A failed check refuses the stream before any request is
sent. The reason, such as `TLS to cam1.example.invalid:322 refused:
certificate rejected: self-signed certificate`, goes to the source's log,
`krtsp_source_tls_error()`, and `kilix-rtsp probe`.

Each camera sets how its certificate is checked:

```ini
[camera "cam1"]
main = rtsps://USER:PASSWORD@cam1.example.invalid/stream1
# Default: the chain must reach a trusted CA and the certificate must name
# the host. tls_ca replaces the system store with a private CA bundle.
tls = verify
tls_ca = /etc/kilix/camera-ca.pem

[camera "cam2"]
main = rtsps://USER:PASSWORD@cam2.example.invalid/stream1
# A self-signed camera certificate, accepted by its SHA-256 fingerprint
# alone (implies tls = pin). The chain, name and dates aren't checked.
tls_pin = sha256:AB:CD:...:EF

[camera "cam3"]
main = rtsps://USER:PASSWORD@cam3.example.invalid/stream1
# Explicit opt-out: FFmpeg's own TLS, which checks nothing.
tls = insecure
```

Read the fingerprint from the camera itself, or from a trusted network path,
with `openssl x509 -noout -fingerprint -sha256 -in cert.pem`. A refused pin
reports the fingerprint that was presented, so you can compare the two. The
settings belong to the endpoint (host and port), so cameras sharing one, such
as the channels of a recorder, must agree. `https://` inputs use FFmpeg's
HTTP stack, which does check certificates, so `-tls_verify 1` and `tls_ca` are
passed to it. Pinning is for `rtsps://` only.

## Detached views

Under a terminal that separates a pane's lifetime from its frontend — kilix does
this with `kitty-pty-broker` — closing a tab detaches the session rather than
ending it, so it can be attached again later. A detached view has nobody to show
frames to, so it stops its stream and starts a new one on reattach. Outside such
a terminal there is nothing to detect and the view always streams.

If nobody reattaches within 30 seconds, the view exits and its session ends.
A detached view is not worth keeping: reopening the camera starts a fresh one,
while a lingering one is re-attached by every later kilix start into a hidden
"recovered:" tab, where it counts as watched and decodes again. Left alone,
copies pile up: a camera desk that reopened its view daily reached 29 copies of
one stream. `KILIX_RTSP_DETACHED_EXIT_SECONDS` sets the grace; `0` keeps a
detached view waiting for ever.

## License

MIT. See `LICENSE`. The pinned dependencies retain their own notices.
