/*
 * One camera as a supervised ffmpeg subprocess.
 *
 * Decode sources use two threads; record-only sources need just the first:
 *
 *   reader      blocks in read() on the child's stdout, assembles whole
 *               frames, publishes them.  Exits on EOF or error.
 *   supervisor  owns the child's lifecycle.  Spawns it, watches on a
 *               one-second tick, kills and restarts it, and applies the
 *               backoff.  This is the only thread that calls posix_spawn,
 *               waitpid or kill.
 *
 * A blocked reader is not a problem to be avoided; it is the normal state,
 * and the supervisor exists precisely to notice when it has been blocked
 * too long.  That is why the reader can afford to be a simple blocking
 * loop rather than a poll over descriptors.
 *
 * The supervisor distinguishes two failures that look identical from
 * inside the reader:
 *
 *   the child exited       waitpid() reaps it; read() returns EOF
 *   the child is wedged    read() blocks forever with no error, because
 *                          the camera is holding the TCP connection open
 *                          without sending anything
 *
 * Only the second needs a timer, and it is the one that actually happens.
 * posix_spawn() also avoids the unsafe post-fork work that a multithreaded
 * terminal would otherwise perform before exec.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "krtsp_input.h"
#include "kilix_rtsp.h"
#include "krtsp_exec.h"
#include "krtsp_source_internal.h"
#include "krtsp_tls_internal.h"
#include "krtsp_segments_internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define KRTSP_LOG_ROTATE_BYTES (16LL * 1024 * 1024)

extern char **environ;

struct krtsp_source {
    char url[512];
    krtsp_source_options options;
    char ffmpeg[256];
    bool legacy_timeout;
    char *owned_log_path;
    char *owned_record_dir;
    char *owned_record_pattern;

    krtsp_frame *frame;
    size_t frame_size;

    unsigned roles;
    bool segment_mkdir;
    bool fill_timestamps;
    char segment_list[512];        /* manifest ffmpeg rewrites per segment */
    /* The manifest's own mtime is wall-clock; when we last saw it change
     * is monotonic.  Only the second can be compared against the tick,
     * and mixing them is how a clock adjustment becomes a restart loop. */
    long long segment_mtime_ns;       /* supervisor thread only */
    /* This spawn's recording session: names its segments and publishes
     * their state.  Supervisor thread only. */
    krtsp_record_session session;
    _Atomic long long segment_seen_ms;
    _Atomic int record_status;

    pthread_t supervisor;
    pthread_t reader;
    bool supervisor_started;
    bool reader_started;

    /* Guards the child pid, the pipe, and the stop flag; also the
     * condition variable the interruptible sleep waits on. */
    pthread_mutex_t lock;
    pthread_cond_t wakeup;
    bool stopping;
    pid_t child;
    int pipe_read;
    int stats_read;                /* per-frame timestamp lines, or -1 */

    /* options.timestamps, granted: decode-only and an ffmpeg that can
     * report them.  Fixed at start. */
    bool timestamps;
    /* Each published frame's timestamp, by ring sequence, guarded by
     * `lock`.  A few entries, so a consumer borrowing a moment after a
     * publish still finds its frame's entry. */
    struct {
        uint64_t sequence;
        int64_t pts_us;
        bool valid;
    } pts[8];
    /* options.sequential: the reader waits on `consumed` until the
     * newest frame has been borrowed. */
    pthread_cond_t consumed;
    bool consumed_ready;
    bool abandon;                  /* the reader must not wait; `lock` */
    uint64_t taken;                /* newest sequence borrowed; `lock` */
    _Atomic bool awaiting_consumer;

    _Atomic int status;
    _Atomic long long last_frame_ms;
    _Atomic long long decode_online_since_ms;
    _Atomic long long record_online_since_ms;

    _Atomic unsigned long long frames;
    _Atomic unsigned long long restarts;
    _Atomic unsigned long long stalls;
    _Atomic int consecutive_failures;

    /* Certificate policy, copied at start; options.tls points here. */
    krtsp_tls_policy tls;
    /* The relay in front of the current child, for a checked rtsps://
     * stream.  Supervisor thread only. */
    krtsp_tls_relay *relay;
    /* Readable once stopping, so a TLS connect in progress gives up. */
    int cancel[2];
    /* Newest TLS refusal; guarded by lock. */
    char tls_error[320];
};

static long long monotonic_ms(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return 0;
    }
    return (long long)now.tv_sec * 1000 + (long long)now.tv_nsec / 1000000;
}

void krtsp_source_options_init(krtsp_source_options *options)
{
    if (options == NULL) {
        return;
    }
    options->width = 0;
    options->height = 0;
    options->fps_cap = 0;
    options->pixfmt = KRTSP_PIXFMT_RGBA;
    options->low_latency = true;
    options->strict_decode = false;
    options->realtime = true;
    options->seek_seconds = 0;
    options->letterbox = false;
    options->stall_ms = 20000;
    options->grace_ms = 15000;
    options->backoff_min_ms = 1000;
    options->backoff_max_ms = 60000;
    options->stable_ms = 30000;
    options->max_consecutive_failures = 0;
    options->log_path = NULL;
    options->ffmpeg_path = NULL;
    options->roles = (unsigned)KRTSP_ROLE_DECODE;
    options->record_dir = NULL;
    options->record_pattern = NULL;
    options->segment_seconds = 0;
    options->record_audio = false;
    options->segment_stall_ms = 0;
    options->timestamps = false;
    options->sequential = false;
    options->tls = NULL;
}

const char *krtsp_status_name(krtsp_status status)
{
    switch (status) {
    case KRTSP_STARTING: return "starting";
    case KRTSP_ONLINE:   return "online";
    case KRTSP_STALE:    return "stale";
    case KRTSP_OFFLINE:  return "offline";
    case KRTSP_FAILED:   return "failed";
    default:             return "unknown";
    }
}

/* ---------------------------- ffmpeg probing ---------------------------- */

#define PROBE_CACHE_MAX 8
#define PROBE_LEGACY_TIMEOUT 1u
#define PROBE_SEGMENT_MKDIR 2u
#define PROBE_FRAME_TIMESTAMPS 4u
#define PROBE_TIMESTAMP_FILL 8u
#define PROBE_PATH_MAX 256

typedef struct probe_cache_entry {
    char path[PROBE_PATH_MAX];
    unsigned known;
    unsigned value;
    unsigned running;
} probe_cache_entry;

static pthread_mutex_t probe_cache_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t probe_cache_ready = PTHREAD_COND_INITIALIZER;
static probe_cache_entry probe_cache[PROBE_CACHE_MAX];

static bool probe_segment_mkdir(const char *ffmpeg_path)
{
    char output[32768];
    char *argv[] = {
        (char *)ffmpeg_path, (char *)"-hide_banner", (char *)"-h",
        (char *)"muxer=segment", NULL
    };

    return krtsp_exec_capture(ffmpeg_path, argv, output, sizeof(output), 5000, -1) ==
               0 &&
           strstr(output, "strftime_mkdir") != NULL;
}

static bool probe_timestamp_fill(const char *ffmpeg_path)
{
    char output[8192];
    char *argv[] = {
        (char *)ffmpeg_path, (char *)"-hide_banner", (char *)"-h",
        (char *)"bsf=setts", NULL
    };

    return krtsp_exec_capture(ffmpeg_path, argv, output, sizeof(output), 5000, -1) ==
               0 &&
           strstr(output, "Bit stream filter setts") != NULL;
}

/* Every option frame timestamps need, by name, from the binary's own
 * help: a flag it lacks fails the whole spawn, so a guess is not good
 * enough.  -stats_enc_pre arrived in ffmpeg 6.1 and is the newest of
 * them. */
static bool probe_frame_timestamps(const char *ffmpeg_path)
{
    const size_t capacity = 256u * 1024u;
    char *output = malloc(capacity);
    char *argv[] = {
        (char *)ffmpeg_path, (char *)"-hide_banner", (char *)"-h",
        (char *)"long", NULL
    };
    bool supported;

    if (output == NULL) {
        return false;
    }
    supported = krtsp_exec_capture(ffmpeg_path, argv, output, capacity, 5000,
                                   -1) == 0 &&
                strstr(output, "-stats_enc_pre_fmt") != NULL &&
                strstr(output, "-fps_mode") != NULL &&
                strstr(output, "-enc_time_base") != NULL;
    free(output);
    return supported;
}

static bool probe_legacy_timeout(const char *ffmpeg_path)
{
    char output[8192];
    char *argv[] = {
        (char *)ffmpeg_path, (char *)"-hide_banner", (char *)"-version", NULL
    };
    const char *line;
    int major = 0;

    if (krtsp_exec_capture(ffmpeg_path, argv, output, sizeof(output), 5000, -1) !=
        0) {
        return false;
    }
    line = output;
    while (line[0] != '\0') {
        const char *next = strchr(line, '\n');
        size_t length = next != NULL ? (size_t)(next - line) : strlen(line);

        if (length >= 11u && strncmp(line, "libavformat", 11u) == 0) {
            const char *scan = line + 11;
            char *end;
            long parsed;

            while ((size_t)(scan - line) < length &&
                   (*scan < '0' || *scan > '9')) {
                scan++;
            }
            if ((size_t)(scan - line) >= length) {
                break;
            }
            errno = 0;
            parsed = strtol(scan, &end, 10);
            if (errno == 0 && end != scan &&
                (size_t)(end - line) <= length && parsed > 0 &&
                parsed <= INT_MAX) {
                major = (int)parsed;
            }
            break;
        }
        if (next == NULL) {
            break;
        }
        line = next + 1;
    }
    return major > 0 && major < 59;
}

static bool cached_probe(const char *path, unsigned capability,
                         bool (*probe)(const char *))
{
    probe_cache_entry *entry = NULL;
    bool value;

    if (strlen(path) >= PROBE_PATH_MAX) {
        return probe(path);
    }
    (void)pthread_mutex_lock(&probe_cache_lock);
    for (;;) {
        probe_cache_entry *empty = NULL;

        entry = NULL;
        for (size_t index = 0u; index < PROBE_CACHE_MAX; ++index) {
            probe_cache_entry *candidate = &probe_cache[index];

            if (candidate->path[0] == '\0') {
                if (empty == NULL) {
                    empty = candidate;
                }
            } else if (strcmp(candidate->path, path) == 0) {
                entry = candidate;
                break;
            }
        }
        if (entry == NULL) {
            if (empty == NULL) {
                (void)pthread_mutex_unlock(&probe_cache_lock);
                return probe(path);
            }
            entry = empty;
            (void)snprintf(entry->path, sizeof(entry->path), "%s", path);
        }
        if ((entry->known & capability) != 0u) {
            value = (entry->value & capability) != 0u;
            (void)pthread_mutex_unlock(&probe_cache_lock);
            return value;
        }
        if ((entry->running & capability) == 0u) {
            entry->running |= capability;
            break;
        }
        /* Another source is already asking this exact question.  Wait for
         * its result; unrelated paths and capabilities probe concurrently. */
        (void)pthread_cond_wait(&probe_cache_ready, &probe_cache_lock);
    }

    (void)pthread_mutex_unlock(&probe_cache_lock);
    value = probe(path);

    (void)pthread_mutex_lock(&probe_cache_lock);
    entry->known |= capability;
    entry->running &= ~capability;
    if (value) {
        entry->value |= capability;
    } else {
        entry->value &= ~capability;
    }
    (void)pthread_cond_broadcast(&probe_cache_ready);
    (void)pthread_mutex_unlock(&probe_cache_lock);
    return value;
}

/*
 * Does this ffmpeg's segment muxer create the directories a strftime
 * pattern names?
 *
 * It matters because the natural recording layout is a date hierarchy -
 * one directory per day, one per hour - and the segment muxer will not
 * make those itself unless it has -strftime_mkdir.  Without it, every
 * segment fails with "No such file or directory" the moment the hour
 * rolls over, and the first failure is at whatever hour the operator was
 * not watching.
 *
 * Not universal: ffmpeg 5.1 has -strftime but not -strftime_mkdir.
 * Probed rather than assumed, because the failure is silent until it is
 * an entire missing hour of footage.
 */
bool krtsp_ffmpeg_supports_segment_mkdir(const char *ffmpeg_path)
{
    if (ffmpeg_path == NULL || ffmpeg_path[0] == '\0') {
        ffmpeg_path = "ffmpeg";
    }
    return cached_probe(ffmpeg_path, PROBE_SEGMENT_MKDIR,
                        probe_segment_mkdir);
}

bool krtsp_ffmpeg_supports_timestamp_fill(const char *ffmpeg_path)
{
    if (ffmpeg_path == NULL || ffmpeg_path[0] == '\0') {
        ffmpeg_path = "ffmpeg";
    }
    return cached_probe(ffmpeg_path, PROBE_TIMESTAMP_FILL, probe_timestamp_fill);
}

bool krtsp_ffmpeg_supports_frame_timestamps(const char *ffmpeg_path)
{
    if (ffmpeg_path == NULL || ffmpeg_path[0] == '\0') {
        ffmpeg_path = "ffmpeg";
    }
    return cached_probe(ffmpeg_path, PROBE_FRAME_TIMESTAMPS,
                        probe_frame_timestamps);
}

bool krtsp_ffmpeg_needs_legacy_timeout(const char *ffmpeg_path)
{
    if (ffmpeg_path == NULL || ffmpeg_path[0] == '\0') {
        ffmpeg_path = "ffmpeg";
    }
    return cached_probe(ffmpeg_path, PROBE_LEGACY_TIMEOUT,
                        probe_legacy_timeout);
}

/* Newest segment activity, from the manifest ffmpeg rewrites as each
 * segment completes.  One stat, whatever shape the recording tree is. */
static long long segment_mtime_ns(const char *path)
{
    struct stat info;

    if (path == NULL || path[0] == '\0' || stat(path, &info) != 0) {
        return 0;
    }
    return (long long)info.st_mtim.tv_sec * 1000000000LL +
           (long long)info.st_mtim.tv_nsec;
}

/* ------------------------------- spawning ------------------------------- */

/* Read exactly `size` bytes unless the stream ends.
 *
 * Resuming a short read is not an optimization.  A pipe splits writes
 * wherever it likes, so partial frames are normal; a reader that
 * discards the remainder is misaligned by that many bytes for every
 * subsequent frame, and the result looks like a codec bug rather than
 * like the framing error it is. */
static bool read_full(int fd, uint8_t *buffer, size_t size)
{
    size_t total = 0u;

    while (total < size) {
        size_t remaining = size - total;
        ssize_t count;

        if (remaining > (size_t)SSIZE_MAX) {
            remaining = (size_t)SSIZE_MAX;
        }
        count = read(fd, buffer + total, remaining);

        if (count > 0) {
            total += (size_t)count;
        } else if (count == 0) {
            return false;   /* EOF */
        } else if (errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
    return true;
}

static void fill_args_request(const krtsp_source *source,
                              krtsp_args_request *request)
{
    krtsp_args_request_init(request);
    request->url = source->url;
    request->width = source->options.width;
    request->height = source->options.height;
    request->fps_cap = source->options.fps_cap;
    request->pixfmt = source->options.pixfmt;
    request->low_latency = source->options.low_latency;
    request->strict_decode = source->options.strict_decode;
    request->realtime = source->options.realtime;
    request->seek_seconds = source->options.seek_seconds;
    request->letterbox = source->options.letterbox;
    request->legacy_timeout_flag = source->legacy_timeout;
    request->roles = source->roles;
    request->record_dir = source->options.record_dir;
    request->record_pattern = source->options.record_pattern;
    request->segment_seconds = source->options.segment_seconds;
    request->record_audio = source->options.record_audio;
    request->segment_mkdir = source->segment_mkdir;
    request->record_fill_timestamps = source->fill_timestamps;
    request->segment_list = source->segment_list[0] != '\0'
                                ? source->segment_list
                                : NULL;
    /* The child sees its end of the timestamp pipe as descriptor 3. */
    request->frame_timestamps = source->timestamps ? "pipe:3" : NULL;
    request->tls = &source->tls;
    request->record_session = krtsp_record_session_active(&source->session)
                                  ? source->session.id
                                  : NULL;
}

/* Keep the newest TLS refusal for krtsp_source_tls_error(), and put it in
 * the log beside FFmpeg's own lines.  It names host and port only. */
static void note_tls_error(krtsp_source *source, const char *text)
{
    pthread_mutex_lock(&source->lock);
    (void)snprintf(source->tls_error, sizeof(source->tls_error), "%s", text);
    pthread_mutex_unlock(&source->lock);
    if (text[0] != '\0' && source->options.log_path != NULL) {
        int fd = open(source->options.log_path,
                      O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW,
                      0600);

        if (fd >= 0) {
            char line[400];
            int printed = snprintf(line, sizeof(line), "kilix-rtsp: %s\n",
                                   text);

            if (printed > 0) {
                size_t length = (size_t)printed < sizeof(line)
                                    ? (size_t)printed : sizeof(line) - 1u;
                ssize_t wrote;

                do {
                    wrote = write(fd, line, length);
                } while (wrote < 0 && errno == EINTR);
            }
            (void)close(fd);
        }
    }
}

/* End the relay of a child that has been reaped, keeping its reason if a
 * reconnection was refused. */
static void stop_relay(krtsp_source *source)
{
    char error[320];

    if (source->relay == NULL) {
        return;
    }
    if (krtsp_tls_relay_error(source->relay, error, sizeof(error))) {
        note_tls_error(source, error);
    }
    krtsp_tls_relay_stop(source->relay);
    source->relay = NULL;
}

static bool move_above_stdio(int *fd)
{
    int moved;

    if (*fd > STDERR_FILENO) {
        return true;
    }
    moved = fcntl(*fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
    if (moved < 0) {
        return false;
    }
    (void)close(*fd);
    *fd = moved;
    return true;
}

static bool pipe_cloexec(int fds[2])
{
#ifdef __linux__
    return pipe2(fds, O_CLOEXEC) == 0;
#else
    if (pipe(fds) != 0) {
        return false;
    }
    if (fcntl(fds[0], F_SETFD, FD_CLOEXEC) != 0 ||
        fcntl(fds[1], F_SETFD, FD_CLOEXEC) != 0) {
        int saved = errno;

        (void)close(fds[0]);
        (void)close(fds[1]);
        errno = saved;
        return false;
    }
    return true;
#endif
}

static int open_log_fd(const char *path)
{
    int fd = -1;

    if (path != NULL) {
        fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    }
    if (fd < 0) {
        fd = open("/dev/null", O_WRONLY | O_CLOEXEC);
    }
    if (fd >= 0 && !move_above_stdio(&fd)) {
        (void)close(fd);
        return -1;
    }
    return fd;
}

typedef struct stderr_relay {
    int in;
    int out;
    char *path;
} stderr_relay;

static void append_line(int fd, const char *line, size_t length)
{
    size_t done = 0;
    while (done < length) {
        ssize_t step = write(fd, line + done, length - done);
        if (step < 0 && errno == EINTR) continue;
        if (step <= 0) break;
        done += (size_t)step;
    }
}

/* Writers sharing a path synchronize on the active inode, then verify it
 * still owns the name. A writer left on the old generation reopens it. */
static void log_line(stderr_relay *relay, const char *line)
{
    size_t length = strlen(line);
    for (int retry = 0; retry < 4; retry++) {
        struct stat current, named;
        if (fstat(relay->out, &current) != 0) return;
        if (!S_ISREG(current.st_mode)) {
            append_line(relay->out, line, length);
            return;
        }
        if (flock(relay->out, LOCK_EX) != 0) return;
        if (fstat(relay->out, &current) != 0) {
            (void)flock(relay->out, LOCK_UN);
            return;
        }
        if (stat(relay->path, &named) == 0 &&
            named.st_dev == current.st_dev && named.st_ino == current.st_ino) {
            if (current.st_size <= KRTSP_LOG_ROTATE_BYTES - (off_t)length) {
                append_line(relay->out, line, length);
                (void)flock(relay->out, LOCK_UN);
                return;
            }
            char old[PATH_MAX];
            if (snprintf(old, sizeof(old), "%s.1", relay->path) >= (int)sizeof(old) ||
                rename(relay->path, old) != 0) {
                (void)flock(relay->out, LOCK_UN);
                return;
            }
        }
        (void)flock(relay->out, LOCK_UN);
        int replacement = open_log_fd(relay->path);
        if (replacement < 0) return;
        close(relay->out);
        relay->out = replacement;
    }
}

/* Copies a child's stderr to the log one line at a time with passwords
 * masked.  Owns both descriptors and ends at EOF, when the child exits. */
static void *relay_stderr(void *argument)
{
    stderr_relay *relay = argument;
    char line[4096], input[4096], safe[8192];
    size_t used = 0u;
    bool discard = false;

    for (;;) {
        ssize_t got = read(relay->in, input, sizeof(input));
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) break;
        for (ssize_t i = 0; i < got; i++) {
            char c = input[i];
            if (used == sizeof(line) - 1u || c == '\0') discard = true;
            if (!discard) line[used++] = c;
            if (c == '\n') {
                line[used] = '\0';
                if (!discard && krtsp_redact_text(line, safe, sizeof(safe)))
                    log_line(relay, safe);
                used = 0u;
                discard = false;
            }
        }
    }
    if (!discard && used) {
        line[used] = '\0';
        if (krtsp_redact_text(line, safe, sizeof(safe)))
            log_line(relay, safe);
    }
    (void)close(relay->in);
    (void)close(relay->out);
    free(relay->path);
    free(relay);
    return NULL;
}

/* Replace *err_fd with the write end of a pipe whose reader masks
 * passwords.  The caller owns the original descriptor on failure. */
static bool start_stderr_relay(int *err_fd, const char *path)
{
    int fds[2];
    stderr_relay *relay;
    pthread_t thread;
    pthread_attr_t attributes;
    int write_end;

    if (!pipe_cloexec(fds)) {
        return false;
    }
    relay = calloc(1u, sizeof(*relay));
    if (relay) relay->path = strdup(path);
    write_end = fcntl(fds[1], F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
    if (relay == NULL || !relay->path || write_end < 0 ||
        pthread_attr_init(&attributes) != 0) {
        if (relay) free(relay->path);
        free(relay);
        if (write_end >= 0) {
            (void)close(write_end);
        }
        (void)close(fds[0]);
        (void)close(fds[1]);
        return false;
    }
    (void)close(fds[1]);
    relay->in = fds[0];
    relay->out = *err_fd;
    if (pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED) != 0 ||
        pthread_create(&thread, &attributes, relay_stderr, relay) != 0) {
        (void)pthread_attr_destroy(&attributes);
        (void)close(fds[0]);
        (void)close(write_end);
        if (relay) free(relay->path);
        free(relay);
        return false;
    }
    (void)pthread_attr_destroy(&attributes);
    *err_fd = write_end;
    return true;
}

#ifdef __linux__
/* posix_spawn has no parent-death attribute. Resolve the executable before
 * fork, so the child only performs descriptor, signal and exec operations. */
static bool executable_path(const char *program, char path[PATH_MAX])
{
    if (strchr(program, '/'))
        return snprintf(path, PATH_MAX, "%s", program) < PATH_MAX;
    const char *search = getenv("PATH");
    if (!search) search = "/bin:/usr/bin";
    for (;;) {
        const char *separator = strchr(search, ':');
        size_t n = separator ? (size_t)(separator - search) : strlen(search);
        struct stat info;
        if (n < PATH_MAX &&
            snprintf(path, PATH_MAX, "%.*s%s%s", (int)n, search, n ? "/" : "", program) < PATH_MAX &&
            stat(path, &info) == 0 && S_ISREG(info.st_mode) && access(path, X_OK) == 0)
            return true;
        if (!separator) break;
        search = separator + 1;
    }
    return false;
}

static pid_t spawn_recording(const char *program, char *const argv[], int input,
                             int output, int errors, int lease)
{
    char path[PATH_MAX];
    int fds[2], nullfd;
    sigset_t blocked, previous, empty;
    struct sigaction reset = {.sa_handler = SIG_DFL};
    const int signals[] = {SIGPIPE, SIGHUP, SIGINT, SIGQUIT, SIGTERM};
    pid_t parent = getpid(), child;

    if (!executable_path(program, path) || !pipe_cloexec(fds)) return -1;
    nullfd = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (nullfd < 0 || !move_above_stdio(&nullfd) ||
        !move_above_stdio(&fds[0]) || !move_above_stdio(&fds[1])) goto fail;
    sigfillset(&blocked);
    sigemptyset(&empty);
    sigemptyset(&reset.sa_mask);
    if (pthread_sigmask(SIG_SETMASK, &blocked, &previous) != 0) goto fail;
    child = fork();
    if (child == 0) {
        close(fds[0]);
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) == 0 && getppid() == parent &&
            dup2(input >= 0 ? input : nullfd, STDIN_FILENO) >= 0 &&
            dup2(output < 0 ? nullfd : output, STDOUT_FILENO) >= 0 &&
            dup2(errors, STDERR_FILENO) >= 0 &&
            /* The child holds the session lease too, so the segment it
             * is writing stays active for as long as it can write. */
            (lease < 0 || fcntl(lease, F_SETFD, 0) == 0)) {
            for (size_t i = 0; i < sizeof(signals)/sizeof(signals[0]); i++)
                if (sigaction(signals[i], &reset, NULL) != 0) goto child_failure;
            if (sigprocmask(SIG_SETMASK, &empty, NULL) == 0)
                execve(path, argv, environ);
        }
child_failure:
        (void)!write(fds[1], "!", 1);
        _exit(127);
    }
    (void)pthread_sigmask(SIG_SETMASK, &previous, NULL);
    close(nullfd);
    close(fds[1]);
    if (child > 0) {
        char error;
        ssize_t got;
        do { got = read(fds[0], &error, 1); } while (got < 0 && errno == EINTR);
        if (got != 0) {
            while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {}
            child = -1;
        }
    }
    close(fds[0]);
    return child;
fail:
    if (nullfd >= 0) close(nullfd);
    close(fds[0]);
    close(fds[1]);
    return -1;
}
#endif

static pid_t spawn_child(krtsp_source *source, int *read_fd, int *stats_fd)
{
    char *argv[KRTSP_ARGV_MAX];
    char storage[KRTSP_ARGV_STORAGE_MAX];
    krtsp_args_request request;
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attributes;
    sigset_t defaults;
    sigset_t mask;
    int fds[2] = {-1, -1};
    int stats[2] = {-1, -1};
    int err_fd = -1;
    int input_fd = -1;
    bool decode = (source->roles & (unsigned)KRTSP_ROLE_DECODE) != 0u;
    short flags;
    pid_t pid;
    int rc;

    char relayed[KRTSP_URL_MAX + 64];

    *read_fd = -1;
    *stats_fd = -1;
    fill_args_request(source, &request);
    if (krtsp_tls_needs_relay(request.url, &source->tls)) {
        char error[320];

        /* Checked before FFmpeg exists: a refused certificate is an
         * outage with a reason, retried with the usual backoff. */
        if (!krtsp_tls_relay_open(&source->relay, source->url, &source->tls,
                                  source->cancel[0], relayed,
                                  sizeof(relayed), error, sizeof(error))) {
            note_tls_error(source, error);
            return -1;
        }
        note_tls_error(source, "");
        request.url = relayed;
    }
    if (krtsp_url_has_userinfo(request.url) &&
        (is_rtsp_url(request.url) || is_http_url(request.url))) {
        /* Refuse rather than fall back to argv: a camera that cannot be
         * opened privately is an outage the supervisor retries, while a
         * fallback is a password published to every local account. */
        input_fd = krtsp_open_input(&request, true);
        if (input_fd < 0) {
            stop_relay(source);
            return -1;
        }
        request.input_file = "/dev/stdin";
    }

    if (krtsp_build_argv(&request, argv, KRTSP_ARGV_MAX, storage,
                         sizeof(storage)) == 0u) {
        goto fail;
    }
    argv[0] = source->ffmpeg;

    if (decode && (!pipe_cloexec(fds) || !move_above_stdio(&fds[0]) ||
                   !move_above_stdio(&fds[1]))) {
        goto fail;
    }
    if (source->timestamps) {
        /* The child's copy is placed at 3 by the last file action, so it
         * must not already be 3 or below: an earlier action could close
         * or replace it.  The parent's end never blocks - each line is
         * flushed before its frame's pixels, so by the time a whole frame
         * has been read its line is either there or will never be. */
        int moved;

        if (!pipe_cloexec(stats)) {
            goto fail;
        }
        moved = fcntl(stats[1], F_DUPFD_CLOEXEC, 10);
        if (moved < 0) {
            goto fail;
        }
        (void)close(stats[1]);
        stats[1] = moved;
        if (!move_above_stdio(&stats[0]) ||
            fcntl(stats[0], F_SETFL, fcntl(stats[0], F_GETFL) | O_NONBLOCK) !=
                0) {
            goto fail;
        }
    }
    err_fd = open_log_fd(source->options.log_path);
    if (err_fd >= 0 && source->options.log_path != NULL &&
        !start_stderr_relay(&err_fd, source->options.log_path)) {
        (void)close(err_fd);
        err_fd = open_log_fd(NULL);
    }
#ifdef __linux__
    if (err_fd >= 0 && (source->roles & (unsigned)KRTSP_ROLE_RECORD)) {
        pid = spawn_recording(source->ffmpeg, argv, input_fd, fds[1], err_fd,
                              source->session.lease);
        if (pid < 0) goto fail;
        if (input_fd >= 0) close(input_fd);
        close(err_fd);
        if (decode) {
            close(fds[1]);
            *read_fd = fds[0];
        }
        return pid;
    }
#endif
    if (err_fd < 0 || posix_spawn_file_actions_init(&actions) != 0) {
        goto fail;
    }
    if (posix_spawnattr_init(&attributes) != 0) {
        (void)posix_spawn_file_actions_destroy(&actions);
        goto fail;
    }
    if (sigemptyset(&defaults) != 0 || sigaddset(&defaults, SIGPIPE) != 0 ||
        sigaddset(&defaults, SIGHUP) != 0 ||
        sigaddset(&defaults, SIGINT) != 0 ||
        sigaddset(&defaults, SIGQUIT) != 0 ||
        sigaddset(&defaults, SIGTERM) != 0 || sigemptyset(&mask) != 0 ||
        posix_spawnattr_setsigdefault(&attributes, &defaults) != 0 ||
        posix_spawnattr_setsigmask(&attributes, &mask) != 0) {
        goto actions_fail;
    }
    flags = (short)(POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);
    if (posix_spawnattr_setflags(&attributes, flags) != 0 ||
        (input_fd >= 0
            ? posix_spawn_file_actions_adddup2(&actions, input_fd, STDIN_FILENO)
            : posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null",
                                               O_RDONLY, 0)) != 0 ||
        posix_spawn_file_actions_adddup2(&actions, err_fd, STDERR_FILENO) != 0 ||
        posix_spawn_file_actions_addclose(&actions, err_fd) != 0 ||
        /* Inherit the session lease where the C library clears
         * close-on-exec for a descriptor duplicated onto itself. */
        (source->session.lease >= 0 &&
         posix_spawn_file_actions_adddup2(&actions, source->session.lease,
                                          source->session.lease) != 0)) {
        goto actions_fail;
    }
    if (decode) {
        if (posix_spawn_file_actions_adddup2(&actions, fds[1],
                                             STDOUT_FILENO) != 0 ||
            posix_spawn_file_actions_addclose(&actions, fds[0]) != 0 ||
            posix_spawn_file_actions_addclose(&actions, fds[1]) != 0) {
            goto actions_fail;
        }
    } else if (posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO,
                                                 "/dev/null", O_WRONLY, 0) !=
               0) {
        goto actions_fail;
    }
    if (stats[1] >= 0 &&
        (posix_spawn_file_actions_adddup2(&actions, stats[1], 3) != 0 ||
         posix_spawn_file_actions_addclose(&actions, stats[1]) != 0)) {
        goto actions_fail;
    }

    rc = posix_spawnp(&pid, source->ffmpeg, &actions, &attributes, argv,
                      environ);
    (void)posix_spawnattr_destroy(&attributes);
    (void)posix_spawn_file_actions_destroy(&actions);
    (void)close(err_fd);
    err_fd = -1;
    if (rc != 0) {
        errno = rc;
        goto fail;
    }
    if (input_fd >= 0) close(input_fd);
    if (decode) {
        (void)close(fds[1]);
        *read_fd = fds[0];
    }
    if (stats[1] >= 0) {
        (void)close(stats[1]);
        *stats_fd = stats[0];
    }
    return pid;

actions_fail:
    (void)posix_spawnattr_destroy(&attributes);
    (void)posix_spawn_file_actions_destroy(&actions);
fail:
    stop_relay(source);
    if (input_fd >= 0) close(input_fd);
    if (err_fd >= 0) {
        (void)close(err_fd);
    }
    if (fds[0] >= 0) {
        (void)close(fds[0]);
    }
    if (fds[1] >= 0) {
        (void)close(fds[1]);
    }
    if (stats[0] >= 0) {
        (void)close(stats[0]);
    }
    if (stats[1] >= 0) {
        (void)close(stats[1]);
    }
    return -1;
}

static pid_t waitpid_nointr(pid_t pid, int *status, int options)
{
    pid_t waited;

    do {
        waited = waitpid(pid, status, options);
    } while (waited < 0 && errno == EINTR);
    return waited;
}

/* SIGTERM, then SIGKILL: ffmpeg holding an RTSP session open does not
 * always exit promptly, and the supervisor must not block on it. */
static void terminate_child(pid_t pid)
{
    int waited_ms = 0;

    if (pid <= 0) {
        return;
    }
    (void)kill(pid, SIGTERM);
    while (waited_ms < 2000) {
        pid_t waited = waitpid_nointr(pid, NULL, WNOHANG);

        if (waited == pid) {
            return;
        }
        if (waited < 0) {
            return;
        }
        struct timespec pause = {0, 50 * 1000000L};
        (void)nanosleep(&pause, NULL);
        waited_ms += 50;
    }
    (void)kill(pid, SIGKILL);
    (void)waitpid_nointr(pid, NULL, 0);
}

/* ------------------------------- threads -------------------------------- */

/* Timestamp lines from one child: "<n> <pts> <num>/<den>". */
typedef struct timestamp_lines {
    char text[512];
    size_t held;
    bool closed;
} timestamp_lines;

/*
 * The timestamp of the child's frame `index`, counted from 0.
 *
 * Matched by the frame number ffmpeg prints rather than by position, so
 * a line that is missing or late costs that one frame its timestamp
 * instead of shifting every later frame onto its neighbour's.  Lines for
 * earlier frames are discarded; a line for a later frame is kept for it.
 */
static bool next_timestamp(int fd, timestamp_lines *lines, uint64_t index,
                           int64_t *pts_us)
{
    for (;;) {
        char *end = memchr(lines->text, '\n', lines->held);

        if (end != NULL) {
            unsigned long long number;
            long long pts;
            long long num;
            long long den;
            size_t used = (size_t)(end - lines->text) + 1u;
            bool parsed;

            *end = '\0';
            parsed = sscanf(lines->text, "%llu %lld %lld/%lld", &number, &pts,
                            &num, &den) == 4 &&
                     num > 0 && den > 0;
            if (parsed && number > index) {
                *end = '\n';
                return false;
            }
            (void)memmove(lines->text, lines->text + used,
                          lines->held - used);
            lines->held -= used;
            if (!parsed || number < index) {
                continue;
            }
            if (num == 1 && den == 1000000) {
                *pts_us = (int64_t)pts;
            } else {
                *pts_us = (int64_t)llround((double)pts * (double)num *
                                           1000000.0 / (double)den);
            }
            return true;
        }
        if (lines->held == sizeof(lines->text)) {
            /* A line longer than any ffmpeg writes: drop it whole. */
            lines->held = 0u;
        }
        if (lines->closed || fd < 0) {
            return false;
        }
        {
            ssize_t count = read(fd, lines->text + lines->held,
                                 sizeof(lines->text) - lines->held);

            if (count > 0) {
                lines->held += (size_t)count;
            } else if (count < 0 && errno == EINTR) {
                continue;
            } else {
                if (count == 0) {
                    lines->closed = true;
                }
                return false;
            }
        }
    }
}

/*
 * Sequential delivery: hold the next read until the newest frame has
 * been borrowed.  ffmpeg then blocks on the pipe, which is the
 * backpressure a paused or slow consumer needs.  Waiting is not silence,
 * so the stall timer is told and restarted afterwards.
 */
static bool wait_for_consumer(krtsp_source *source)
{
    uint64_t published = 0u;
    bool proceed;

    krtsp_frame_stats(source->frame, &published, NULL);
    pthread_mutex_lock(&source->lock);
    while (!source->stopping && !source->abandon &&
           source->taken < published) {
        atomic_store(&source->awaiting_consumer, true);
        (void)pthread_cond_wait(&source->consumed, &source->lock);
    }
    proceed = !source->stopping && !source->abandon;
    atomic_store(&source->last_frame_ms, monotonic_ms());
    atomic_store(&source->awaiting_consumer, false);
    pthread_mutex_unlock(&source->lock);
    return proceed;
}

static void *reader_main(void *argument)
{
    krtsp_source *source = argument;
    timestamp_lines lines = {.held = 0u, .closed = false};
    uint64_t index = 0u;
    int64_t offset_us = 0;

    if (!is_rtsp_url(source->url) && source->options.seek_seconds > 0) {
        /* ffmpeg reports times from where it was told to start. */
        offset_us = (int64_t)source->options.seek_seconds * 1000000;
    }
    for (;;) {
        uint8_t *buffer;
        int fd;
        int stats_fd;

        pthread_mutex_lock(&source->lock);
        fd = source->pipe_read;
        stats_fd = source->stats_read;
        pthread_mutex_unlock(&source->lock);
        if (fd < 0) {
            break;
        }
        /* Re-fetch after every publish: publishing hands the buffer to
         * the consumer and gives back a different one. */
        buffer = krtsp_frame_back(source->frame);
        if (buffer == NULL) {
            break;
        }
        if (!read_full(fd, buffer, source->frame_size)) {
            break;
        }
        {
            bool draining;

            pthread_mutex_lock(&source->lock);
            draining = source->abandon;
            pthread_mutex_unlock(&source->lock);
            if (draining) {
                /* The child is being stopped: empty its pipe so it can
                 * finish its other outputs, but publish nothing and leave
                 * the health the supervisor has decided alone. */
                continue;
            }
        }
        if (source->timestamps) {
            /* Recorded under the sequence the publish below will assign,
             * before it, so a consumer never borrows a frame whose entry
             * is not there yet.  Only this thread publishes. */
            uint64_t published = 0u;
            int64_t pts_us = 0;
            bool known = next_timestamp(stats_fd, &lines, index, &pts_us);

            krtsp_frame_stats(source->frame, &published, NULL);
            pthread_mutex_lock(&source->lock);
            source->pts[(published + 1u) % 8u].sequence = published + 1u;
            source->pts[(published + 1u) % 8u].pts_us = pts_us + offset_us;
            source->pts[(published + 1u) % 8u].valid = known;
            pthread_mutex_unlock(&source->lock);
        }
        index++;
        krtsp_frame_publish(source->frame, NULL);
        atomic_fetch_add(&source->frames, 1ull);
        {
            long long now = monotonic_ms();
            long long not_online = 0;

            atomic_store(&source->last_frame_ms, now);
            (void)atomic_compare_exchange_strong(
                &source->decode_online_since_ms, &not_online, now);
        }
        atomic_store(&source->status, (int)KRTSP_ONLINE);
        if (source->options.sequential) {
            /* Once stopping or abandoned this no longer waits; the loop
             * keeps draining until the child's exit ends the pipe. */
            (void)wait_for_consumer(source);
        }
    }
    return NULL;
}

/* Sleep until `deadline_ms` or until stopping, whichever comes first. */
static bool sleep_until_stop(krtsp_source *source, int milliseconds)
{
    struct timespec deadline;

    if (milliseconds <= 0) {
        return false;
    }
    if (clock_gettime(CLOCK_MONOTONIC, &deadline) != 0) {
        bool stopping;

        pthread_mutex_lock(&source->lock);
        stopping = source->stopping;
        pthread_mutex_unlock(&source->lock);
        return stopping;
    }
    deadline.tv_sec += milliseconds / 1000;
    deadline.tv_nsec += (long)(milliseconds % 1000) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec += 1;
        deadline.tv_nsec -= 1000000000L;
    }

    pthread_mutex_lock(&source->lock);
    while (!source->stopping) {
        int rc = pthread_cond_timedwait(&source->wakeup, &source->lock,
                                        &deadline);

        if (rc != 0) {
            break;
        }
    }
    bool stopping = source->stopping;
    pthread_mutex_unlock(&source->lock);
    return stopping;
}

static bool is_stopping(krtsp_source *source)
{
    bool stopping;

    pthread_mutex_lock(&source->lock);
    stopping = source->stopping;
    pthread_mutex_unlock(&source->lock);
    return stopping;
}

static void set_role_status(krtsp_source *source, krtsp_status status)
{
    if ((source->roles & (unsigned)KRTSP_ROLE_DECODE) != 0u) {
        atomic_store(&source->status, (int)status);
    }
    if ((source->roles & (unsigned)KRTSP_ROLE_RECORD) != 0u) {
        atomic_store(&source->record_status, (int)status);
    }
}

static int next_backoff(int current, int maximum)
{
    return current > maximum / 2 ? maximum : current * 2;
}

/* The segment list advances only at a keyframe. On Linux the child exposes
 * its open output, even under a custom hierarchical pattern. Observe its
 * size without walking the archive or treating decoder traffic as writes. */
typedef struct writer_position {
    dev_t device;
    ino_t inode;
    off_t size;
} writer_position;

static bool writer_advanced(pid_t pid, const char *directory, writer_position *last)
{
#ifdef __linux__
    char proc[64], path[PATH_MAX], target[PATH_MAX];
    struct dirent *entry;
    size_t len = strlen(directory);
    bool changed = false;

    if (len == 0) return false;
    snprintf(proc, sizeof(proc), "/proc/%ld/fd", (long)pid);
    DIR *fds = opendir(proc);
    if (fds == NULL) return false;
    while ((entry = readdir(fds)) != NULL) {
        struct stat st;
        ssize_t used;
        if (entry->d_name[0] == '.' ||
            snprintf(path, sizeof(path), "%s/%s", proc, entry->d_name) >= (int)sizeof(path))
            continue;
        used = readlink(path, target, sizeof(target)-1u);
        if (used <= 0 || (size_t)used >= sizeof(target)-1u) continue;
        target[used] = '\0';
        if (strncmp(target, directory, len) != 0 ||
            (directory[len-1] != '/' && target[len] != '/') ||
            strrchr(target, '/')[1] == '.' ||
            stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0)
            continue;
        char info[128], line[128];
        int flags = 0;
        if (snprintf(info, sizeof(info), "/proc/%ld/fdinfo/%s", (long)pid,
                     entry->d_name) >= (int)sizeof(info)) continue;
        FILE *file = fopen(info, "r");
        if (!file) continue;
        while (fgets(line, sizeof(line), file)) {
            unsigned value;
            if (sscanf(line, "flags: %o", &value) == 1) {
                flags = (int)value;
                break;
            }
        }
        fclose(file);
        if ((flags & O_ACCMODE) == O_RDONLY) continue;
        changed = last->inode != st.st_ino || last->device != st.st_dev ||
                  last->size != st.st_size;
        *last = (writer_position){st.st_dev, st.st_ino, st.st_size};
        break;
    }
    closedir(fds);
    return changed;
#else
    (void)pid; (void)directory; (void)last;
    return false;
#endif
}

static bool roles_were_stable(const krtsp_source *source)
{
    if ((source->roles & (unsigned)KRTSP_ROLE_DECODE) != 0u) {
        long long since = atomic_load(&source->decode_online_since_ms);

        if (since <= 0 || atomic_load(&source->last_frame_ms) - since < source->options.stable_ms) {
            return false;
        }
    }
    if ((source->roles & (unsigned)KRTSP_ROLE_RECORD) != 0u) {
        long long since = atomic_load(&source->record_online_since_ms);

        if (since <= 0 || atomic_load(&source->segment_seen_ms) - since < source->options.stable_ms) {
            return false;
        }
    }
    return true;
}

static void *supervisor_main(void *argument)
{
    krtsp_source *source = argument;
    int backoff = source->options.backoff_min_ms;
    bool first = true;

    while (!is_stopping(source)) {
        int read_fd = -1;
        int stats_fd = -1;
        pid_t pid;
        long long started;
        bool stalled = false;
        writer_position position = {0};
        char output_dir[PATH_MAX] = "";
        if (source->options.record_dir && !realpath(source->options.record_dir, output_dir))
            output_dir[0] = '\0';

        set_role_status(source, KRTSP_STARTING);
        atomic_store(&source->decode_online_since_ms, 0);
        atomic_store(&source->record_online_since_ms, 0);
        atomic_store(&source->segment_seen_ms, 0);
        if ((source->roles & (unsigned)KRTSP_ROLE_RECORD) != 0u) {
            /* An old manifest proves only that a previous run recorded.
             * Snapshot it before spawning and require this run to change it. */
            source->segment_mtime_ns =
                segment_mtime_ns(source->segment_list);
        }
        pid = -1;
        if ((source->roles & (unsigned)KRTSP_ROLE_RECORD) == 0u ||
            (source->options.record_pattern != NULL &&
             source->options.record_pattern[0] != '\0') ||
            krtsp_record_session_begin(&source->session,
                                       source->options.record_dir)) {
            /* A recording whose state cannot be published is refused,
             * like one whose directory cannot be written: pruning relies
             * on it to tell a finished segment from the one in progress. */
            pid = spawn_child(source, &read_fd, &stats_fd);
        }
        if (pid < 0) {
            krtsp_record_session_end(&source->session);
            set_role_status(source, KRTSP_OFFLINE);
            atomic_fetch_add(&source->consecutive_failures, 1);
            if (source->options.max_consecutive_failures > 0 &&
                atomic_load(&source->consecutive_failures) >=
                    source->options.max_consecutive_failures) {
                set_role_status(source, KRTSP_FAILED);
                break;
            }
            if (sleep_until_stop(source, backoff)) {
                break;
            }
            backoff = next_backoff(backoff, source->options.backoff_max_ms);
            continue;
        }
        if (!first) {
            atomic_fetch_add(&source->restarts, 1ull);
        }
        first = false;

        started = monotonic_ms();
        atomic_store(&source->last_frame_ms, started);

        pthread_mutex_lock(&source->lock);
        source->child = pid;
        source->pipe_read = read_fd;
        source->stats_read = stats_fd;
        pthread_mutex_unlock(&source->lock);

        if ((source->roles & (unsigned)KRTSP_ROLE_DECODE) != 0u &&
            pthread_create(&source->reader, NULL, reader_main, source) != 0) {
            terminate_child(pid);
            (void)close(read_fd);
            if (stats_fd >= 0) {
                (void)close(stats_fd);
            }
            stop_relay(source);
            krtsp_record_session_end(&source->session);
            pthread_mutex_lock(&source->lock);
            source->child = -1;
            source->pipe_read = -1;
            source->stats_read = -1;
            pthread_mutex_unlock(&source->lock);
            set_role_status(source, KRTSP_OFFLINE);
            atomic_fetch_add(&source->consecutive_failures, 1);
            if (source->options.max_consecutive_failures > 0 &&
                atomic_load(&source->consecutive_failures) >=
                    source->options.max_consecutive_failures) {
                set_role_status(source, KRTSP_FAILED);
                break;
            }
            if (sleep_until_stop(source, backoff)) {
                break;
            }
            backoff = next_backoff(backoff,
                                   source->options.backoff_max_ms);
            continue;
        }
        source->reader_started =
            (source->roles & (unsigned)KRTSP_ROLE_DECODE) != 0u;

        /* One-second watch, the interval Frigate settled on: slow enough
         * to be free, fast enough that a wedge is noticed in time. */
        for (;;) {
            long long now;
            int status_value;

            if (sleep_until_stop(source, 1000)) {
                break;
            }
            pid_t waited = waitpid_nointr(pid, &status_value, WNOHANG);

            if (waited == pid || (waited < 0 && errno == ECHILD)) {
                /* Exited on its own; the reader will see EOF. */
                pthread_mutex_lock(&source->lock);
                source->child = -1;
                pthread_mutex_unlock(&source->lock);
                break;
            }
            now = monotonic_ms();

            /*
             * Recording liveness is its own question.  A camera can
             * deliver frames while its segmenter is stuck on a full disk
             * or an unwritable directory, and can keep writing segments
             * after the decode pipe has stopped.  One timer cannot report
             * both, so each sink gets its own.
             */
            if ((source->roles & (unsigned)KRTSP_ROLE_RECORD) != 0u) {
                long long mtime = segment_mtime_ns(source->segment_list);

                krtsp_record_session_poll(&source->session);
                long long segment_stall = source->options.segment_stall_ms;
                long long seen;

                if (segment_stall <= 0) {
                    int seconds = source->options.segment_seconds > 0
                                      ? source->options.segment_seconds
                                      : 10;
                    /* Three rotations: tolerant of one missed segment,
                     * intolerant of a dead sink. */
                    segment_stall = (long long)seconds * 3000;
                }
                if ((mtime != 0 && mtime != source->segment_mtime_ns) ||
                    writer_advanced(pid, output_dir, &position)) {
                    long long not_online = 0;

                    source->segment_mtime_ns = mtime;
                    atomic_store(&source->segment_seen_ms, now);
                    (void)atomic_compare_exchange_strong(
                        &source->record_online_since_ms, &not_online, now);
                    atomic_store(&source->record_status, (int)KRTSP_ONLINE);
                }
                seen = atomic_load(&source->segment_seen_ms);
                if (seen == 0) {
                    /* Nothing yet this run: the grace period runs from
                     * the spawn, since a fresh segmenter has legitimately
                     * written nothing. */
                    seen = started;
                }
                if (now - started > source->options.grace_ms &&
                    now - seen > segment_stall) {
                    atomic_store(&source->record_status, (int)KRTSP_STALE);
                    atomic_fetch_add(&source->stalls, 1ull);
                    stalled = true;
                    break;
                }
            }

            if ((source->roles & (unsigned)KRTSP_ROLE_DECODE) != 0u &&
                !atomic_load(&source->awaiting_consumer) &&
                now - started > source->options.grace_ms &&
                now - atomic_load(&source->last_frame_ms) >
                    source->options.stall_ms) {
                /* Alive but silent: the wedged-camera case.  Nothing
                 * below the application layer reports this. */
                atomic_store(&source->status, (int)KRTSP_STALE);
                atomic_fetch_add(&source->stalls, 1ull);
                stalled = true;
                break;
            }
            if (roles_were_stable(source)) {
                backoff = source->options.backoff_min_ms;
                atomic_store(&source->consecutive_failures, 0);
            }
        }

        /*
         * Teardown order matters, and there are two orderings that look
         * plausible and only one that is correct.
         *
         * Joining the reader first deadlocks on exactly the wedged camera
         * this supervisor exists for: the reader is parked in read() on a
         * pipe nothing is writing to, and will be until something ends
         * the child.
         *
         * So kill the child first.  terminate_child() does not return
         * until the process is reaped, and a reaped child's end of the
         * pipe is closed, so the reader's read() returns 0 and the thread
         * leaves on its own.  Only then is closing the descriptor safe.
         *
         * Closing before the join - which is what this did originally -
         * yanks the descriptor out from under a thread that may be inside
         * read() on it.  ThreadSanitizer flags it, and the practical
         * hazard is worse than the report: once closed, that number is
         * free for any other thread's open() to claim, and the reader
         * would then read a frame's worth of some unrelated file.
         */
        pthread_mutex_lock(&source->lock);
        /* Keep draining raw frames while ffmpeg flushes its other output.
         * Leaving a full stdout pipe here can prevent the segment trailer
         * from being written before the termination timeout. */
        int fd_to_close = source->pipe_read;
        int stats_to_close = source->stats_read;
        pid_t to_kill = source->child;
        source->child = -1;
        if (to_kill > 0 || source->stopping) {
            /* A reader waiting for its consumer is not in read(), so
             * killing the child would not release it.  The pipes stay
             * open until the reader is joined: it drains them to EOF, so
             * ffmpeg is never stuck on a full pipe while it writes the
             * segment trailer. */
            source->abandon = true;
            pthread_cond_broadcast(&source->consumed);
        }
        /* Otherwise the child finished on its own, and what it wrote
         * before exiting is still in the pipe: the reader delivers it
         * and leaves at EOF.  A sequential reader keeps waiting for its
         * consumer meanwhile; stopping still releases it. */
        pthread_mutex_unlock(&source->lock);

        if (to_kill > 0) {
            terminate_child(to_kill);
        }
        /* The child is gone, so nothing writes the last segment now. */
        krtsp_record_session_end(&source->session);
        if (source->reader_started) {
            (void)pthread_join(source->reader, NULL);
            source->reader_started = false;
        }
        pthread_mutex_lock(&source->lock);
        source->pipe_read = -1;
        source->stats_read = -1;
        source->abandon = false;
        pthread_mutex_unlock(&source->lock);
        if (fd_to_close >= 0) {
            (void)close(fd_to_close);
        }
        if (stats_to_close >= 0) {
            (void)close(stats_to_close);
        }
        stop_relay(source);
        if (is_stopping(source)) {
            break;
        }

        set_role_status(source, KRTSP_OFFLINE);

        /* Reset the backoff only after a sustained online period.  On the
         * first frame instead, a camera that delivers one frame and dies
         * would spin in a tight restart loop forever. */
        if (roles_were_stable(source)) {
            backoff = source->options.backoff_min_ms;
            atomic_store(&source->consecutive_failures, stalled ? 1 : 0);
        } else {
            atomic_fetch_add(&source->consecutive_failures, 1);
        }

        if (source->options.max_consecutive_failures > 0 &&
            atomic_load(&source->consecutive_failures) >=
                source->options.max_consecutive_failures) {
            set_role_status(source, KRTSP_FAILED);
            break;
        }
        if (sleep_until_stop(source, backoff)) {
            break;
        }
        backoff = next_backoff(backoff, source->options.backoff_max_ms);
    }
    stop_relay(source);
    return NULL;
}

/* -------------------------------- public -------------------------------- */

static void free_source_storage(krtsp_source *source)
{
    if (source == NULL) {
        return;
    }
    krtsp_frame_free(source->frame);
    if (source->cancel[0] >= 0) (void)close(source->cancel[0]);
    if (source->cancel[1] >= 0) (void)close(source->cancel[1]);
    free(source->owned_record_pattern);
    free(source->owned_record_dir);
    free(source->owned_log_path);
    free(source);
}

static bool copy_option_string(char **owned, const char **option,
                               const char *value)
{
    if (value == NULL) {
        *owned = NULL;
        *option = NULL;
        return true;
    }
    *owned = strdup(value);
    if (*owned == NULL) {
        return false;
    }
    *option = *owned;
    return true;
}

bool krtsp_source_start(
    krtsp_source **out,
    const char *url,
    const krtsp_source_options *options)
{
    krtsp_source_options defaults;
    krtsp_source *source;
    const char *binary;
    unsigned roles;

    if (out == NULL) {
        return false;
    }
    *out = NULL;
    if (url == NULL || url[0] == '\0') {
        return false;
    }
    if (options == NULL) {
        krtsp_source_options_init(&defaults);
        options = &defaults;
    }
    roles = options->roles != 0u ? options->roles
                                 : (unsigned)KRTSP_ROLE_DECODE;
    if ((roles & ~(unsigned)(KRTSP_ROLE_DECODE | KRTSP_ROLE_RECORD)) != 0u) {
        return false;
    }
    /* Frame geometry and pixel format are meaningful only to the decode
     * sink; a record-only source allocates no decoded frame. */
    if ((roles & (unsigned)KRTSP_ROLE_DECODE) != 0u &&
        (options->width <= 0 || options->height <= 0 ||
         (options->pixfmt != KRTSP_PIXFMT_RGBA &&
          options->pixfmt != KRTSP_PIXFMT_BGRA))) {
        return false;
    }
    if ((roles & (unsigned)KRTSP_ROLE_RECORD) != 0u &&
        (options->record_dir == NULL || options->record_dir[0] == '\0')) {
        return false;
    }
    if (options->fps_cap < 0 || options->segment_seconds < 0 ||
        options->segment_stall_ms < 0 || options->stall_ms <= 0 ||
        options->grace_ms < 0 || options->stable_ms < 0 ||
        options->max_consecutive_failures < 0 ||
        options->backoff_min_ms <= 0 ||
        options->backoff_max_ms < options->backoff_min_ms) {
        return false;
    }
    if (strlen(url) >= sizeof(source->url)) {
        return false;
    }

    source = calloc(1u, sizeof(*source));
    if (source != NULL) {
        krtsp_record_session_init(&source->session);
    }
    if (source == NULL) {
        return false;
    }
    (void)snprintf(source->url, sizeof(source->url), "%s", url);
    source->options = *options;
    source->roles = roles;
    source->child = -1;
    source->pipe_read = -1;
    source->stats_read = -1;
    source->cancel[0] = source->cancel[1] = -1;
    if (pipe2(source->cancel, O_CLOEXEC) != 0) {
        source->cancel[0] = source->cancel[1] = -1;
        free_source_storage(source);
        return false;
    }
    /* Explicit, or whatever the configuration says for this endpoint. */
    if (options->tls != NULL) {
        source->tls = *options->tls;
    } else {
        krtsp_tls_policy_for_url(url, &source->tls);
    }
    source->options.tls = &source->tls;
    if (!copy_option_string(&source->owned_log_path,
                            &source->options.log_path, options->log_path) ||
        !copy_option_string(&source->owned_record_dir,
                            &source->options.record_dir,
                            options->record_dir) ||
        !copy_option_string(&source->owned_record_pattern,
                            &source->options.record_pattern,
                            options->record_pattern)) {
        free_source_storage(source);
        return false;
    }

    binary = options->ffmpeg_path;
    if (binary == NULL || binary[0] == '\0') {
        binary = getenv("KILIX_RTSP_FFMPEG");
    }
    if (binary == NULL || binary[0] == '\0') {
        binary = "ffmpeg";
    }
    if (strlen(binary) >= sizeof(source->ffmpeg)) {
        free_source_storage(source);
        return false;
    }
    (void)snprintf(source->ffmpeg, sizeof(source->ffmpeg), "%s", binary);
    source->legacy_timeout = krtsp_ffmpeg_needs_legacy_timeout(source->ffmpeg);
    /* Asked, decode-only, and supported - otherwise the command line is
     * exactly what it was before timestamps existed. */
    source->timestamps =
        options->timestamps && roles == (unsigned)KRTSP_ROLE_DECODE &&
        krtsp_ffmpeg_supports_frame_timestamps(source->ffmpeg);

    if ((source->roles & (unsigned)KRTSP_ROLE_RECORD) != 0u) {
        /* Probed, not assumed: ffmpeg 5.1 has -strftime but not
         * -strftime_mkdir, and passing a flag the binary lacks fails the
         * spawn outright. */
        source->segment_mkdir =
            krtsp_ffmpeg_supports_segment_mkdir(source->ffmpeg);
        source->fill_timestamps =
            krtsp_ffmpeg_supports_timestamp_fill(source->ffmpeg);
        int printed = snprintf(source->segment_list,
                               sizeof(source->segment_list), "%s/.segments",
                               source->options.record_dir);

        if (printed < 0 || (size_t)printed >= sizeof(source->segment_list)) {
            free_source_storage(source);
            return false;
        }
        atomic_store(&source->record_status, (int)KRTSP_STARTING);
    } else {
        atomic_store(&source->record_status, (int)KRTSP_OFFLINE);
    }

    /* A too-long URL/path combination is an argument error, not a camera
     * outage to retry forever from the supervisor thread. */
    {
        krtsp_args_request request;
        char *argv[KRTSP_ARGV_MAX];
        char storage[KRTSP_ARGV_STORAGE_MAX];

        char relayed[KRTSP_URL_MAX + 64];

        fill_args_request(source, &request);
        /* A relayed stream is spawned with its loopback URL; check the
         * longest one it can have. */
        if (krtsp_tls_needs_relay(request.url, &source->tls)) {
            if (!krtsp_tls_local_url(request.url, 65535u, relayed,
                                     sizeof(relayed))) {
                free_source_storage(source);
                return false;
            }
            request.url = relayed;
        }
        if (krtsp_build_argv(&request, argv, KRTSP_ARGV_MAX, storage,
                             sizeof(storage)) == 0u) {
            free_source_storage(source);
            return false;
        }
    }

    if ((source->roles & (unsigned)KRTSP_ROLE_DECODE) != 0u) {
        if (!krtsp_frame_init(&source->frame, source->options.width,
                              source->options.height)) {
            free_source_storage(source);
            return false;
        }
        source->frame_size = krtsp_frame_size(source->frame);
    }

    if (pthread_mutex_init(&source->lock, NULL) != 0) {
        free_source_storage(source);
        return false;
    }
    {
        pthread_condattr_t attributes;
        bool initialized = pthread_condattr_init(&attributes) == 0;
        bool ready = initialized;

        if (ready) {
            ready = pthread_condattr_setclock(&attributes, CLOCK_MONOTONIC) == 0;
        }
        if (!ready || pthread_cond_init(&source->wakeup, &attributes) != 0) {
            if (initialized) {
                (void)pthread_condattr_destroy(&attributes);
            }
            (void)pthread_mutex_destroy(&source->lock);
            free_source_storage(source);
            return false;
        }
        (void)pthread_condattr_destroy(&attributes);
    }
    if (pthread_cond_init(&source->consumed, NULL) != 0) {
        (void)pthread_cond_destroy(&source->wakeup);
        (void)pthread_mutex_destroy(&source->lock);
        free_source_storage(source);
        return false;
    }
    source->consumed_ready = true;
    atomic_store(&source->status, (int)KRTSP_STARTING);

    if (pthread_create(&source->supervisor, NULL, supervisor_main,
                       source) != 0) {
        (void)pthread_cond_destroy(&source->consumed);
        (void)pthread_cond_destroy(&source->wakeup);
        (void)pthread_mutex_destroy(&source->lock);
        free_source_storage(source);
        return false;
    }
    source->supervisor_started = true;
    *out = source;
    return true;
}

void krtsp_source_stop(krtsp_source *source)
{
    if (source == NULL) {
        return;
    }
    pthread_mutex_lock(&source->lock);
    source->stopping = true;
    pthread_cond_broadcast(&source->wakeup);
    pthread_cond_broadcast(&source->consumed);
    {
        ssize_t wrote;

        do {
            wrote = write(source->cancel[1], "x", 1u);
        } while (wrote < 0 && errno == EINTR);
    }
    /* The awakened supervisor owns child termination and reap. Sending
     * another signal here can interrupt ffmpeg while it flushes. */
    pthread_mutex_unlock(&source->lock);

    if (source->supervisor_started) {
        (void)pthread_join(source->supervisor, NULL);
        source->supervisor_started = false;
    }
    (void)pthread_cond_destroy(&source->consumed);
    (void)pthread_cond_destroy(&source->wakeup);
    (void)pthread_mutex_destroy(&source->lock);
    free_source_storage(source);
}

bool krtsp_source_tls_error(krtsp_source *source, char *out,
                            size_t capacity)
{
    bool have;

    if (source == NULL || out == NULL || capacity == 0u) {
        return false;
    }
    pthread_mutex_lock(&source->lock);
    have = source->tls_error[0] != '\0';
    (void)snprintf(out, capacity, "%s", source->tls_error);
    pthread_mutex_unlock(&source->lock);
    return have;
}

const uint8_t *krtsp_source_borrow(krtsp_source *source, int *age_ms)
{
    return krtsp_source_borrow_latest(source, NULL, age_ms);
}

const uint8_t *krtsp_source_borrow_latest(
    krtsp_source *source, uint64_t *sequence, int *age_ms)
{
    const uint8_t *pixels;
    uint64_t borrowed = 0u;

    if (source == NULL) {
        return NULL;
    }
    pixels = krtsp_frame_borrow(source->frame, &borrowed, age_ms);
    if (pixels != NULL && source->options.sequential) {
        pthread_mutex_lock(&source->lock);
        if (borrowed > source->taken) {
            source->taken = borrowed;
            pthread_cond_broadcast(&source->consumed);
        }
        pthread_mutex_unlock(&source->lock);
    }
    if (sequence != NULL) {
        *sequence = borrowed;
    }
    return pixels;
}

const uint8_t *krtsp_source_borrow_frame(
    krtsp_source *source, krtsp_frame_info *info, int *age_ms)
{
    uint64_t sequence = 0u;
    const uint8_t *pixels =
        krtsp_source_borrow_latest(source, &sequence, age_ms);

    if (info == NULL) {
        return pixels;
    }
    info->sequence = 0u;
    info->has_pts = false;
    info->pts_us = 0;
    if (pixels != NULL) {
        info->sequence = sequence;
        if (source->timestamps) {
            pthread_mutex_lock(&source->lock);
            if (source->pts[sequence % 8u].valid &&
                source->pts[sequence % 8u].sequence == sequence) {
                info->has_pts = true;
                info->pts_us = source->pts[sequence % 8u].pts_us;
            }
            pthread_mutex_unlock(&source->lock);
        }
    }
    return pixels;
}

void krtsp_source_release(krtsp_source *source)
{
    if (source == NULL) {
        return;
    }
    krtsp_frame_release(source->frame);
}

krtsp_status krtsp_source_role_status(
    const krtsp_source *source, krtsp_role role)
{
    if (source == NULL) {
        return KRTSP_FAILED;
    }
    if (role != KRTSP_ROLE_DECODE && role != KRTSP_ROLE_RECORD) {
        return KRTSP_FAILED;
    }
    if ((source->roles & (unsigned)role) == 0u) {
        /* Not running this role.  Reporting it offline is honest;
         * reporting it online would let a caller believe an archive
         * exists that nothing is writing. */
        return KRTSP_OFFLINE;
    }
    if (role == KRTSP_ROLE_RECORD) {
        return (krtsp_status)atomic_load(&source->record_status);
    }
    return (krtsp_status)atomic_load(&source->status);
}

/* Worse-of ordering.  A source with a healthy pipe and a wedged segmenter
 * is not "online", and saying so is the whole reason health is tracked
 * per role. */
static int status_severity(krtsp_status status)
{
    switch (status) {
    case KRTSP_ONLINE:   return 0;
    case KRTSP_STARTING: return 1;
    case KRTSP_STALE:    return 2;
    case KRTSP_OFFLINE:  return 3;
    case KRTSP_FAILED:   return 4;
    default:             return 5;
    }
}

krtsp_status krtsp_source_status(const krtsp_source *source)
{
    krtsp_status worst = KRTSP_ONLINE;
    bool any = false;

    if (source == NULL) {
        return KRTSP_FAILED;
    }
    if ((source->roles & (unsigned)KRTSP_ROLE_DECODE) != 0u) {
        worst = (krtsp_status)atomic_load(
            &((krtsp_source *)source)->status);
        any = true;
    }
    if ((source->roles & (unsigned)KRTSP_ROLE_RECORD) != 0u) {
        krtsp_status record = (krtsp_status)atomic_load(
            &((krtsp_source *)source)->record_status);

        if (!any || status_severity(record) > status_severity(worst)) {
            worst = record;
        }
        any = true;
    }
    return any ? worst : KRTSP_FAILED;
}

void krtsp_source_get_stats(
    const krtsp_source *source, krtsp_source_stats *out)
{
    krtsp_source *mutable_source;
    uint64_t published = 0u;
    uint64_t dropped = 0u;

    if (source == NULL || out == NULL) {
        return;
    }
    mutable_source = (krtsp_source *)source;
    krtsp_frame_stats(mutable_source->frame, &published, &dropped);
    out->frames = atomic_load(&mutable_source->frames);
    out->dropped = dropped;
    out->restarts = atomic_load(&mutable_source->restarts);
    out->stalls = atomic_load(&mutable_source->stalls);
    out->consecutive_failures =
        atomic_load(&mutable_source->consecutive_failures);
}

uint64_t krtsp_source_frame_count(const krtsp_source *source)
{
    return source != NULL
               ? (uint64_t)atomic_load(
                     &((krtsp_source *)source)->frames)
               : 0u;
}

int krtsp_source_frame_age_ms(const krtsp_source *source)
{
    long long age;

    if (source == NULL || krtsp_source_frame_count(source) == 0u) {
        return -1;
    }
    age = monotonic_ms() -
          atomic_load(&((krtsp_source *)source)->last_frame_ms);
    if (age < 0) {
        age = 0;
    }
    return age > INT_MAX ? INT_MAX : (int)age;
}
