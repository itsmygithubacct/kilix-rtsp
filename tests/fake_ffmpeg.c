/*
 * A stand-in for ffmpeg that can be told to misbehave.
 *
 * Process supervision is the part of kilix-rtsp most likely to be written
 * wrong, and the failure that matters most - a camera that stays
 * connected while silently delivering nothing - cannot be reproduced with
 * a real camera on demand.  This binary reproduces all of them on demand,
 * so the supervisor is testable without a camera, a network, or luck.
 *
 * It ignores every argument except the ones below, so krtsp_source can
 * hand it a genuine ffmpeg argv unchanged.  Behavior comes from the
 * environment instead:
 *
 *   FAKE_FFMPEG_WIDTH / _HEIGHT   frame geometry (default 8x4)
 *   FAKE_FFMPEG_FRAMES            frames to emit, -1 = forever (default -1)
 *   FAKE_FFMPEG_DELAY_MS          pause between frames (default 10)
 *   FAKE_FFMPEG_MODE              normal   emit frames, exit 0
 *                                 trailer  take time to finish a segment
 *                                          on orderly shutdown
 *                                 die      emit FRAMES then exit 1
 *                                 silent   emit FRAMES then sleep forever,
 *                                          holding the pipe open - the
 *                                          wedged-camera case
 *                                 partial  emit FRAMES then half a frame,
 *                                          then keep going - the case that
 *                                          skews every later frame if the
 *                                          reader does not resume a short
 *                                          read
 *                                 garbage  emit FRAMES then a byte count
 *                                          that is not a frame multiple
 *                                 startfail exit 1 immediately
 *   FAKE_FFMPEG_SETTS             1 claims the setts bitstream filter
 *   FAKE_FFMPEG_STARTUP_MS        delay before the first frame (default 0),
 *                                 for exercising the startup grace period
 *   FAKE_FFMPEG_LOG               append a line per run, to prove restarts
 *   FAKE_FFMPEG_SEGMENTS          when set, touch the -segment_list path
 *                                 this many times at _SEGMENT_MS spacing
 *                                 and then stop, standing in for a
 *                                 segmenter that wedges while the camera
 *                                 keeps delivering.  -1 keeps rotating.
 *   FAKE_FFMPEG_SEGMENT_MS        spacing between those touches
 *   FAKE_FFPROBE_MODE             valid, silent, flood, fail, or validate;
 *                                 makes this binary act as ffprobe instead
 *   FAKE_FFMPEG_TIMESTAMPS        when nonzero, `-h long` lists the options
 *                                 frame timestamps need, and a
 *                                 -stats_enc_pre:v pipe:N argument gets a
 *                                 "<n> <pts> 1/1000000" line per frame on
 *                                 descriptor N, ahead of the frame
 *   FAKE_FFMPEG_PTS_US            comma-separated pts for those lines;
 *                                 frames past the list continue 40 ms apart
 *   FAKE_FFMPEG_RTSP_OPTIONS      when set, first send one RTSP OPTIONS
 *                                 request to the plain rtsp:// input (from
 *                                 -i or its ffconcat manifest on stdin) and
 *                                 append the reply's status line to
 *                                 FAKE_FFMPEG_LOG, then carry on as the
 *                                 mode says.  An rtsps:// input is logged
 *                                 as "tls-input" and fails: this stand-in
 *                                 speaks no TLS, which is the point
 *
 * Each frame is filled with a single byte that increments per frame, so a
 * reader can detect both torn frames and lost ones.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdbool.h>
#include <sys/socket.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t finishing;

static void finish_segment(int signum)
{
    (void)signum;
    finishing = 1;
}

static long long now_ms(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return 0;
    }
    return (long long)now.tv_sec * 1000 + (long long)now.tv_nsec / 1000000;
}

static int env_int(const char *name, int fallback)
{
    const char *value = getenv(name);
    char *end;
    long parsed;

    if (value == NULL || value[0] == '\0') {
        return fallback;
    }
    errno = 0;
    parsed = strtol(value, &end, 10);
    if (errno != 0 || *end != '\0') {
        return fallback;
    }
    return (int)parsed;
}

static void sleep_ms(int milliseconds)
{
    struct timespec pause;

    if (milliseconds <= 0) {
        return;
    }
    pause.tv_sec = milliseconds / 1000;
    pause.tv_nsec = (long)(milliseconds % 1000) * 1000000L;
    (void)nanosleep(&pause, NULL);
}

/* Write every byte or fail: a partial write here would look like the
 * partial-frame fault this program is meant to inject deliberately. */
static bool write_all(const unsigned char *data, size_t size)
{
    size_t written = 0u;

    while (written < size) {
        ssize_t count = write(STDOUT_FILENO, data + written, size - written);

        if (count > 0) {
            written += (size_t)count;
        } else if (count < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
    return true;
}

static void log_probe(const char *kind)
{
    const char *path = getenv("FAKE_FFMPEG_PROBE_LOG");

    if (path != NULL && path[0] != '\0') {
        FILE *log = fopen(path, "a");

        if (log != NULL) {
            (void)fprintf(log, "%s\n", kind);
            (void)fclose(log);
        }
    }
}

/* The input URL: the -i operand, or the file line of a manifest read from
 * stdin.  Quoting is the ffconcat single-quote form. */
static bool input_url(int argc, char **argv, char *out, size_t capacity)
{
    const char *operand = NULL;
    char manifest[4096];
    size_t used = 0u;

    for (int index = 1; index + 1 < argc; ++index) {
        if (strcmp(argv[index], "-i") == 0) {
            operand = argv[index + 1];
        }
    }
    if (operand == NULL && argc > 1) {
        operand = argv[argc - 1];          /* ffprobe: the last operand */
    }
    if (operand == NULL) {
        return false;
    }
    if (strcmp(operand, "/dev/stdin") != 0) {
        return snprintf(out, capacity, "%s", operand) < (int)capacity;
    }
    for (;;) {
        ssize_t got = read(STDIN_FILENO, manifest + used,
                           sizeof(manifest) - 1u - used);

        if (got <= 0) break;
        used += (size_t)got;
    }
    manifest[used] = '\0';
    {
        const char *line = strstr(manifest, "\nfile '");
        size_t length = 0u;

        if (line == NULL) return false;
        for (line += 7; *line != '\0' && *line != '\n'; ++line) {
            if (strncmp(line, "'\\''", 4u) == 0) {
                if (length + 1u >= capacity) return false;
                out[length++] = '\'';
                line += 3;
            } else if (*line != '\'') {
                if (length + 1u >= capacity) return false;
                out[length++] = *line;
            }
        }
        out[length] = '\0';
    }
    return true;
}

/* Send OPTIONS to rtsp://[userinfo@]127.0.0.1:PORT/... and log the
 * status line of the answer. */
static bool rtsp_options(int argc, char **argv, const char *log_path)
{
    char url[2048];
    char reply[512];
    const char *line = "noreply";
    FILE *log;
    int fd = -1;

    if (!input_url(argc, argv, url, sizeof(url))) {
        line = "noinput";
    } else if (strncmp(url, "rtsps://", 8u) == 0) {
        line = "tls-input";
    } else if (strncmp(url, "rtsp://", 7u) == 0) {
        const char *authority = url + 7;
        const char *end = authority + strcspn(authority, "/?#");
        const char *host = authority;
        const char *colon;
        struct sockaddr_in address;

        for (const char *scan = authority; scan < end; ++scan) {
            if (*scan == '@') host = scan + 1;
        }
        colon = memchr(host, ':', (size_t)(end - host));
        memset(&address, 0, sizeof(address));
        address.sin_family = AF_INET;
        address.sin_port = htons((unsigned short)atoi(colon ? colon + 1 : "554"));
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0 &&
            connect(fd, (struct sockaddr *)&address, sizeof(address)) == 0) {
            char request[2300];
            size_t got = 0u;
            int length = snprintf(request, sizeof(request),
                                  "OPTIONS %s RTSP/1.0\r\nCSeq: 1\r\n\r\n",
                                  url);

            if (length > 0 && write(fd, request, (size_t)length) == length) {
                while (got + 1u < sizeof(reply)) {
                    ssize_t step = read(fd, reply + got,
                                        sizeof(reply) - 1u - got);

                    if (step <= 0) break;
                    got += (size_t)step;
                    reply[got] = '\0';
                    if (strstr(reply, "\r\n\r\n") != NULL) break;
                }
                reply[got] = '\0';
                if (got > 0u) {
                    reply[strcspn(reply, "\r\n")] = '\0';
                    line = reply;
                }
            }
        }
        if (fd >= 0) (void)close(fd);
    }
    log = log_path != NULL ? fopen(log_path, "a") : NULL;
    if (log != NULL) {
        (void)fprintf(log, "rtsp %s\n", line);
        (void)fclose(log);
    }
    return strcmp(line, "tls-input") != 0;
}

int main(int argc, char **argv)
{
    const char *probe_mode = getenv("FAKE_FFPROBE_MODE");
    const char *mode = getenv("FAKE_FFMPEG_MODE");
    const char *log_path = getenv("FAKE_FFMPEG_LOG");
    const char *argv_log_path = getenv("FAKE_FFMPEG_ARGV_LOG");
    int width = env_int("FAKE_FFMPEG_WIDTH", 8);
    int height = env_int("FAKE_FFMPEG_HEIGHT", 4);
    int frames = env_int("FAKE_FFMPEG_FRAMES", -1);
    int delay_ms = env_int("FAKE_FFMPEG_DELAY_MS", 10);
    int startup_ms = env_int("FAKE_FFMPEG_STARTUP_MS", 0);
    size_t frame_size;
    unsigned char *frame;
    int emitted = 0;
    const char *segment_list = NULL;
    int segments = 0;
    int segment_ms = 200;
    int written = 0;
    long long last_segment = 0;
    FILE *stats = NULL;
    const char *pts_list = getenv("FAKE_FFMPEG_PTS_US");
    long long pts = 0;

    if (probe_mode != NULL && probe_mode[0] != '\0') {
        if (strcmp(probe_mode, "silent") == 0) {
            for (;;) {
                sleep_ms(1000);
            }
        }
        if (strcmp(probe_mode, "flood") == 0) {
            unsigned char block[4096];

            memset(block, 'x', sizeof(block));
            for (int index = 0; index < 64; ++index) {
                if (!write_all(block, sizeof(block))) {
                    return 1;
                }
            }
            return 0;
        }
        if (strcmp(probe_mode, "fail") == 0) {
            return 7;
        }
        if (strcmp(probe_mode, "validate") == 0) {
            const char *expected_url = getenv("FAKE_FFPROBE_EXPECT_URL");
            bool expect_tcp = env_int("FAKE_FFPROBE_EXPECT_TCP", 0) != 0;
            bool saw_tcp = false;

            for (int index = 1; index + 1 < argc; ++index) {
                if (strcmp(argv[index], "-rtsp_transport") == 0 &&
                    strcmp(argv[index + 1], "tcp") == 0) {
                    saw_tcp = true;
                }
            }
            if (expected_url == NULL || argc < 2 ||
                strcmp(argv[argc - 1], expected_url) != 0 ||
                saw_tcp != expect_tcp) {
                return 9;
            }
        }
        if (strcmp(probe_mode, "novideo") == 0) {
            (void)printf("[STREAM]\ncodec_type=audio\ncodec_name=aac\n"
                         "[/STREAM]\n");
            return 0;
        }
        if (strcmp(probe_mode, "emptyvideo") == 0) {
            (void)printf("[STREAM]\ncodec_type=video\nwidth=0\nheight=0\n"
                         "pix_fmt=unknown\n[/STREAM]\n");
            return 0;
        }
        (void)printf("[STREAM]\ncodec_type=video\nwidth=1920\n"
                     "height=1080\npix_fmt=yuv420p\n[/STREAM]\n");
        return 0;
    }

    /* Answer -version like the real binary.  krtsp_source probes for the
     * libavformat major to choose between -timeout and -stimeout, and a
     * stand-in that ignored this would stream frames at the probe until
     * it blocked forever.  FAKE_FFMPEG_LIBAVFORMAT selects the reported
     * major so both spellings are reachable. */
    for (int index = 1; index < argc; ++index) {
        /* Capability probes must answer and exit, for the same reason
         * -version does: krtsp_source asks the binary what it supports
         * before spawning it, and a stand-in that streamed frames at the
         * question would block the probe forever.  FAKE_FFMPEG_MKDIR
         * selects whether the segment muxer claims -strftime_mkdir, so
         * both branches of that probe are reachable. */
        if (strcmp(argv[index], "-h") == 0 && index + 1 < argc &&
            strncmp(argv[index + 1], "muxer=", 6u) == 0) {
            log_probe("segment");
            (void)printf("Segment muxer AVOptions:\n");
            (void)printf("  -strftime          <boolean>    E..........\n");
            if (env_int("FAKE_FFMPEG_MKDIR", 0) != 0) {
                (void)printf("  -strftime_mkdir    <boolean>    E..........\n");
            }
            return 0;
        }
        if (strcmp(argv[index], "-h") == 0 && index + 1 < argc &&
            strncmp(argv[index + 1], "bsf=", 4u) == 0) {
            log_probe("bsf");
            if (env_int("FAKE_FFMPEG_SETTS", 0) != 0) {
                (void)printf("Bit stream filter setts\n");
            } else {
                (void)printf("Unknown bit stream filter '%s'.\n", argv[index + 1] + 4);
            }
            return 0;
        }
        if (strcmp(argv[index], "-h") == 0 && index + 1 < argc &&
            strcmp(argv[index + 1], "long") == 0) {
            log_probe("help");
            (void)printf("Per-file main options:\n");
            if (env_int("FAKE_FFMPEG_TIMESTAMPS", 0) != 0) {
                (void)printf("-fps_mode[:<stream_spec>]  set framerate mode\n");
                (void)printf("-enc_time_base[:<stream_spec>]  encoder time base\n");
                (void)printf("-stats_enc_pre[:<stream_spec>]  write stats\n");
                (void)printf("-stats_enc_pre_fmt[:<stream_spec>]  stats format\n");
            }
            return 0;
        }
        if (strcmp(argv[index], "-version") == 0) {
            log_probe("version");
            (void)printf("ffmpeg version 6.0-fake\n");
            (void)printf("libavformat    %d. 16.100 / %d. 16.100\n",
                         env_int("FAKE_FFMPEG_LIBAVFORMAT", 60),
                         env_int("FAKE_FFMPEG_LIBAVFORMAT", 60));
            return 0;
        }
    }

    if (mode == NULL) {
        mode = "normal";
    }
    if (argv_log_path != NULL && argv_log_path[0] != '\0') {
        FILE *log = fopen(argv_log_path, "a");

        if (log != NULL) {
            for (int index = 0; index < argc; ++index) {
                (void)fprintf(log, "%s%c", argv[index],
                              index + 1 < argc ? '\t' : '\n');
            }
            (void)fclose(log);
        }
    }
    if (log_path != NULL) {
        FILE *log = fopen(log_path, "a");

        if (log != NULL) {
            (void)fprintf(log, "start mode=%s pid=%ld\n", mode, (long)getpid());
            (void)fclose(log);
        }
    }

    if (getenv("FAKE_FFMPEG_RTSP_OPTIONS") != NULL &&
        !rtsp_options(argc, argv, log_path)) {
        return 1;
    }
    if (strcmp(mode, "diagnostic") == 0) {
        for (int i = 0; i < 4075; i++) fputc(' ', stderr);
        fprintf(stderr, "https://cam1:%s@example.invalid/test\n", "fixture-private");
        fputs("public diagnostic\n", stderr);
        return 1;
    }
    if (strcmp(mode, "noisy") == 0) {
        char line[1024];
        memset(line, 'x', sizeof(line));
        line[sizeof(line)-1] = '\n';
        for (int i = 0; i < 17000; i++) fwrite(line, 1, sizeof(line), stderr);
        fflush(stderr);
    }
    if (strcmp(mode, "startfail") == 0) {
        (void)fprintf(stderr, "fake-ffmpeg: refusing to start\n");
        return 1;
    }

    /* Recording stand-in: rewrite the manifest the supervisor stats,
     * then stop, so a wedged segmenter is reproducible on demand the way
     * a wedged camera already is. */
    {
        const char *list = NULL;

        for (int index = 1; index + 1 < argc; ++index) {
            if (strcmp(argv[index], "-segment_list") == 0) {
                list = argv[index + 1];
                break;
            }
        }
        if (list != NULL) {
            segment_list = list;
            segments = env_int("FAKE_FFMPEG_SEGMENTS", 0);
            segment_ms = env_int("FAKE_FFMPEG_SEGMENT_MS", 200);
        }
    }

    if (strcmp(mode, "open-segment") == 0 && segment_list) {
        char path[1024];
        snprintf(path, sizeof(path), "%s", segment_list);
        char *leaf = strrchr(path, '/');
        if (!leaf || (size_t)(leaf-path) + 10 >= sizeof(path)) return 2;
        strcpy(leaf + 1, "open.mkv");
        FILE *output = fopen(path, "wb");
        if (!output) return 2;
        /* One long GOP: the manifest stays unchanged while packets land. */
        for (int i = 0; i < 28; i++) {
            fputc('x', output);
            fflush(output);
            sleep_ms(100);
        }
        for (;;) sleep_ms(1000);
    }
    for (int index = 1; index + 1 < argc; ++index) {
        if (strcmp(argv[index], "-stats_enc_pre:v") == 0 &&
            strncmp(argv[index + 1], "pipe:", 5u) == 0) {
            stats = fdopen(atoi(argv[index + 1] + 5), "w");
        }
    }
    if (width <= 0 || height <= 0) {
        return 2;
    }
    frame_size = (size_t)width * (size_t)height * 4u;
    frame = malloc(frame_size);
    if (frame == NULL) {
        return 2;
    }

    if (strcmp(mode, "trailer") == 0) {
        struct sigaction action = {0};

        action.sa_handler = finish_segment;
        sigemptyset(&action.sa_mask);
        if (sigaction(SIGTERM, &action, NULL) != 0) {
            free(frame);
            return 2;
        }
    }
    sleep_ms(startup_ms);

    while (!finishing && (frames < 0 || emitted < frames)) {
        if (segment_list != NULL && (segments < 0 || written < segments)) {
            long long now = now_ms();

            if (now - last_segment >= segment_ms) {
                FILE *manifest = fopen(segment_list, "w");

                if (manifest != NULL) {
                    (void)fprintf(manifest, "segment-%d.mkv\n", written);
                    (void)fclose(manifest);
                }
                last_segment = now;
                written++;
            }
        }
        if (stats != NULL) {
            /* Like ffmpeg: the line is flushed before the frame. */
            if (pts_list != NULL && pts_list[0] != '\0') {
                char *next;

                pts = strtoll(pts_list, &next, 10);
                pts_list = *next == ',' ? next + 1 : NULL;
            } else if (emitted > 0) {
                pts += 40000;
            }
            (void)fprintf(stats, "%d %lld 1/1000000\n", emitted, pts);
            (void)fflush(stats);
        }
        memset(frame, (unsigned char)((emitted % 254) + 1), frame_size);
        if (!write_all(frame, frame_size)) {
            free(frame);
            return 0;   /* the reader went away; that is not our failure */
        }
        emitted++;
        sleep_ms(delay_ms);
    }

    if (finishing) {
        sleep_ms(300);
        free(frame);
        return 0;
    }
    if (strcmp(mode, "die") == 0) {
        (void)fprintf(stderr, "fake-ffmpeg: exiting after %d frames\n", emitted);
        free(frame);
        return 1;
    }
    if (strcmp(mode, "silent") == 0) {
        /* Hold stdout open and stop producing.  The pipe stays valid, so
         * the reader blocks in read() with no error, forever.  Only a
         * watchdog notices this. */
        free(frame);
        for (;;) {
            sleep_ms(1000);
        }
    }
    if (strcmp(mode, "partial") == 0) {
        /* Each frame is uniform but arrives in two writes with a pause
         * between them, which forces the reader into a short read on
         * every single frame.
         *
         * The content stays uniform on purpose: a reader that resumes the
         * remainder sees clean frames, while one that discards it is
         * misaligned by half a frame from here on and every later frame
         * is visibly a mixture.  Splitting one frame's halves across two
         * different frames instead would make even a correct reader see
         * mixtures, and would test nothing. */
        for (int index = 0; index < 12; ++index) {
            size_t first = frame_size / 2u;

            memset(frame, (unsigned char)((emitted % 254) + 1), frame_size);
            if (!write_all(frame, first)) {
                break;
            }
            sleep_ms(delay_ms);
            if (!write_all(frame + first, frame_size - first)) {
                break;
            }
            emitted++;
            sleep_ms(delay_ms);
        }
        free(frame);
        return 0;
    }
    if (strcmp(mode, "garbage") == 0) {
        memset(frame, 0x5Au, frame_size);
        (void)write_all(frame, frame_size / 3u);
        free(frame);
        return 0;
    }

    free(frame);
    return 0;
}
