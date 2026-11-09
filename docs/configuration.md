# Configuration

Where configuration and data live, the directory rules, and the camera secret file. Moved from the README.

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
