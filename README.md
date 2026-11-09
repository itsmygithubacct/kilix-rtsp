# kilix-rtsp

RTSP camera streams in a terminal, one camera full-window or several in a
mosaic.

**Status:** in use. The Kilix Content catalog lists it as the app **Camera
Viewer** (`kilix install kilix-rtsp`), pinned to `bf5128f2`, which is the
current `main`. Kilix runs the same commit as `kilix rtsp` (aliases `cameras`,
`camera`), cloning it into
`~/.local/gpu_terminal/sources/kilix-modules/kilix-rtsp` with its submodules
and building it on first use. kilix-nvr and kilix-object-detect carry it as a
submodule. No camera definitions ship with it. The optional detector runtime
is installed with `kilix install yolox`; its model downloads on first use,
except on Plebian-OS 0.2.3, whose offline default model bundle installs the
YOLOX models at first boot.

## What it does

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

## Quick start

### Checkout, build and test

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

Dependencies are a C11 compiler, POSIX, pthreads, and the **`ffmpeg` binary at
runtime** — not the FFmpeg libraries at link time. `kilix-rtsp` never links
`libavcodec`; it spawns `ffmpeg` and reads raw frames from its stdout. That
keeps codec failures in a separate, restartable process, makes the pipe
self-framing (a fixed pixel format means one frame is exactly
`width * height * 4` bytes), and picks up whatever hardware acceleration the
installed ffmpeg has.

### Configure and watch

Define cameras outside the repository, starting from the example:

```sh
mkdir -p ~/.local/gpu_terminal/kilix-rtsp/config
chmod 700 ~/.local/gpu_terminal/kilix-rtsp \
          ~/.local/gpu_terminal/kilix-rtsp/config
cp examples/cameras.conf.example \
   ~/.local/gpu_terminal/kilix-rtsp/config/cameras.conf
chmod 600 ~/.local/gpu_terminal/kilix-rtsp/config/cameras.conf
```

Then:

```sh
kilix-rtsp list                    # configured cameras and groups
kilix-rtsp probe <name|url>        # stream properties
kilix-rtsp view   <name|url>       # one camera filling the window
kilix-rtsp mosaic [group|name...]  # several cameras in a grid
```

## Usage

| Command or option | What it does |
|---|---|
| `kilix-rtsp list` | Configured cameras and groups. |
| `kilix-rtsp probe NAME\|URL` | Stream properties as `key=value`; works before any configuration. |
| `kilix-rtsp view NAME\|URL` | One camera filling the window, with history and detection. |
| `kilix-rtsp mosaic [GROUP\|NAME...]` | Up to 16 cameras in a grid; no argument shows every camera. |
| `--tier main\|sub`, `--fps N`, `--config PATH`, `--tab` | Stream tier, frame rate, config file, open in a new tab. |
| `view --buffer auto\|off\|SIZE\|DURATION`, `view --detect` | History buffer size, and detection from the start. |
| `KILIX_RTSP_HOME`, `KILIX_RTSP_FFMPEG`, `KILIX_RTSP_FFPROBE` | Data root and the ffmpeg binaries. |
| `make test` / `make sanitize` | Tests, plain or under ASan and UBSan. |

Keys in a `view`:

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

## How it works

```
cameras.conf (0600, outside the work tree)
      |
ffmpeg subprocess per stream    <- watchdog restarts a dead or silent stream
      |-- raw RGBA frames, fixed size, over a pipe
      |      -> frame ring -> view / mosaic -> kitty-framebuffer -> terminal
      |      -> optional named shared-memory ring for other processes
      `-- -c copy segments (Matroska)
             -> view history buffer under cache/, or a recording directory
detector subprocess  <- one square of BGRA, float32[20][6] boxes back
```

Each stream is one supervised `ffmpeg` process; the library never links the
FFmpeg libraries, so a codec failure is a restartable process and one frame is
exactly `width * height * 4` bytes. The same process can copy the camera's
compressed packets into segments, which gives a view its rewindable history and
lets one camera session serve both a viewer and an archive. Frames go to the
terminal through the Kitty graphics protocol; a mosaic redraws only the tiles
that changed and patches them on screen. Other processes can attach to a
camera's frames through a shared-memory ring instead of decoding again.
Details: [docs/viewing.md](docs/viewing.md),
[docs/sharing-and-recording.md](docs/sharing-and-recording.md) and
[docs/configuration.md](docs/configuration.md).

## Documentation

- [docs/viewing.md](docs/viewing.md): commands, stream tiers and cost, the
  history buffer, detection over a view, and detached views.
- [docs/sharing-and-recording.md](docs/sharing-and-recording.md): the
  shared-memory frame ring and recording segments, for library consumers.
- [docs/configuration.md](docs/configuration.md): data locations, directory
  rules, the camera secret file and password encoding.
- [examples/cameras.conf.example](examples/cameras.conf.example): the
  starting camera file.

## Related repositories

- [kitty-framebuffer](https://github.com/itsmygithubacct/kitty-framebuffer#readme),
  [kitty-terminal-session](https://github.com/itsmygithubacct/kitty-terminal-session#readme)
  and [soft-raster](https://github.com/itsmygithubacct/soft-raster#readme):
  presentation and drawing.
- [kitty-pty-broker](https://github.com/itsmygithubacct/kitty-pty-broker#readme):
  the broker that lets a closed tab detach a view.
- [kilix-nvr](https://github.com/itsmygithubacct/kilix-nvr#readme): the
  recorder built on this library.
- [kilix-object-detect](https://github.com/itsmygithubacct/kilix-object-detect#readme)
  and [kilix-yolox](https://github.com/itsmygithubacct/kilix-yolox#readme):
  the detectors a view can draw.
- [kilix-tui-utils](https://github.com/itsmygithubacct/kilix-tui-utils#readme):
  Camera Manager, for camera profiles, groups and mosaics.

## Part of Plebian-OS

kilix-rtsp is one of the repositories behind
[Plebian-OS](https://github.com/itsmygithubacct/plebian-os#readme), a Debian
install whose desktop is [Kilix](https://github.com/itsmygithubacct/kilix#readme)
running the [Kilix 95](https://github.com/itsmygithubacct/kilix-95#readme)
desktop through [Pleb](https://github.com/itsmygithubacct/pleb#readme).
It is a content-catalog app: Kilix fetches and builds a pinned commit when a
user installs Camera Viewer or first runs `kilix rtsp`. The map of every
repository and how it ships is on the
[components page](https://github.com/itsmygithubacct/plebian-os/blob/main/docs/components.md).

## License

MIT. See `LICENSE`. The pinned dependencies retain their own notices.
