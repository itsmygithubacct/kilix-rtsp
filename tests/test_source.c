/*
 * Process-supervision tests, driven by tests/fake_ffmpeg.c rather than by
 * a camera.  Every failure mode below is one a real camera produces
 * eventually and none of them can be produced on demand, which is why the
 * stand-in exists.
 */

#include "kilix_rtsp.h"

#include <dirent.h>
#include <pthread.h>
#include <errno.h>
#include <sys/wait.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CHECK(condition)                                                      \
    do {                                                                      \
        if (!(condition)) {                                                   \
            (void)fprintf(stderr, "%s:%d: check failed: %s\n",                \
                          __FILE__, __LINE__, #condition);                    \
            return false;                                                     \
        }                                                                     \
    } while (false)

enum { W = 8, H = 4 };

static const char *fake_path(void)
{
    const char *override = getenv("KRTSP_FAKE_FFMPEG");

    return override != NULL ? override : "build/fake-ffmpeg";
}

static void sleep_ms(int milliseconds)
{
    struct timespec pause;

    pause.tv_sec = milliseconds / 1000;
    pause.tv_nsec = (long)(milliseconds % 1000) * 1000000L;
    (void)nanosleep(&pause, NULL);
}

static void configure_fake(const char *mode, int frames, int delay_ms)
{
    char buffer[32];

    (void)setenv("FAKE_FFMPEG_MODE", mode, 1);
    (void)snprintf(buffer, sizeof(buffer), "%d", W);
    (void)setenv("FAKE_FFMPEG_WIDTH", buffer, 1);
    (void)snprintf(buffer, sizeof(buffer), "%d", H);
    (void)setenv("FAKE_FFMPEG_HEIGHT", buffer, 1);
    (void)snprintf(buffer, sizeof(buffer), "%d", frames);
    (void)setenv("FAKE_FFMPEG_FRAMES", buffer, 1);
    (void)snprintf(buffer, sizeof(buffer), "%d", delay_ms);
    (void)setenv("FAKE_FFMPEG_DELAY_MS", buffer, 1);
    (void)unsetenv("FAKE_FFMPEG_STARTUP_MS");
}

static void base_options(krtsp_source_options *options)
{
    krtsp_source_options_init(options);
    options->width = W;
    options->height = H;
    options->ffmpeg_path = fake_path();
    /* Compressed timings so the suite runs in seconds rather than in the
     * tens of seconds a real camera's tolerances would need. */
    options->stall_ms = 400;
    options->grace_ms = 200;
    options->backoff_min_ms = 100;
    options->backoff_max_ms = 400;
    options->stable_ms = 100000;   /* never "stable" unless a test says so */
}

/* Wait for a predicate, so tests do not depend on scheduler timing. */
static bool wait_for_status(krtsp_source *source, krtsp_status want, int ms)
{
    int waited = 0;

    while (waited < ms) {
        if (krtsp_source_status(source) == want) {
            return true;
        }
        sleep_ms(20);
        waited += 20;
    }
    return krtsp_source_status(source) == want;
}

static bool wait_for_frames(krtsp_source *source, uint64_t want, int ms)
{
    krtsp_source_stats stats;
    int waited = 0;

    while (waited < ms) {
        krtsp_source_get_stats(source, &stats);
        if (stats.frames >= want) {
            return true;
        }
        sleep_ms(20);
        waited += 20;
    }
    krtsp_source_get_stats(source, &stats);
    return stats.frames >= want;
}

static bool wait_for_restarts(krtsp_source *source, uint64_t want, int ms)
{
    krtsp_source_stats stats;
    int waited = 0;

    while (waited < ms) {
        krtsp_source_get_stats(source, &stats);
        if (stats.restarts >= want) {
            return true;
        }
        sleep_ms(20);
        waited += 20;
    }
    krtsp_source_get_stats(source, &stats);
    return stats.restarts >= want;
}

static bool wait_for_stalls(krtsp_source *source, uint64_t want, int ms)
{
    krtsp_source_stats stats;
    int waited = 0;

    while (waited < ms) {
        krtsp_source_get_stats(source, &stats);
        if (stats.stalls >= want) {
            return true;
        }
        sleep_ms(20);
        waited += 20;
    }
    krtsp_source_get_stats(source, &stats);
    return stats.stalls >= want;
}

/* ------------------------------- the tests ------------------------------ */

static bool
test_frames_arrive(void)
{
    krtsp_source *source = NULL;
    krtsp_source_options options;
    const uint8_t *pixels;
    int age = -1;

    configure_fake("normal", -1, 10);
    base_options(&options);

    CHECK(krtsp_source_start(&source, "rtsp://u:p@example.invalid/1",
                             &options));
    CHECK(wait_for_frames(source, 3u, 3000));
    CHECK(wait_for_status(source, KRTSP_ONLINE, 1000));
    CHECK(krtsp_source_role_status(source, (krtsp_role)0x40) ==
          KRTSP_FAILED);

    pixels = krtsp_source_borrow(source, &age);
    CHECK(pixels != NULL);
    CHECK(age >= 0 && age < 2000);
    /* fake-ffmpeg fills each frame with one repeated byte, so a torn or
     * misaligned frame shows up immediately. */
    for (size_t at = 1u; at < (size_t)W * H * 4u; ++at) {
        CHECK(pixels[at] == pixels[0]);
    }
    krtsp_source_release(source);

    krtsp_source_stop(source);
    return true;
}

static bool
test_child_exit_restarts(void)
{
    krtsp_source *source = NULL;
    krtsp_source_options options;
    krtsp_source_stats stats;

    /* Emit two frames then exit non-zero, repeatedly. */
    configure_fake("die", 2, 10);
    base_options(&options);

    CHECK(krtsp_source_start(&source, "rtsp://u:p@example.invalid/1",
                             &options));
    CHECK(wait_for_restarts(source, 2u, 6000));

    krtsp_source_get_stats(source, &stats);
    CHECK(stats.restarts >= 2u);
    CHECK(stats.frames >= 4u);   /* two per run */
    /* An exit is not a stall; conflating them hides which failure is
     * actually happening on a camera. */
    CHECK(stats.stalls == 0u);

    krtsp_source_stop(source);
    return true;
}

static bool
test_wedged_camera_is_detected(void)
{
    krtsp_source *source = NULL;
    krtsp_source_options options;
    krtsp_source_stats stats;

    /* The failure that matters: two frames, then hold the pipe open
     * forever without sending anything.  The socket stays valid, read()
     * blocks with no error, and nothing but a timer notices. */
    configure_fake("silent", 2, 10);
    base_options(&options);

    CHECK(krtsp_source_start(&source, "rtsp://u:p@example.invalid/1",
                             &options));
    CHECK(wait_for_frames(source, 2u, 3000));

    /* grace 200ms + stall 400ms, so a restart is due within ~1s. */
    CHECK(wait_for_restarts(source, 1u, 5000));

    krtsp_source_get_stats(source, &stats);
    CHECK(stats.stalls >= 1u);
    CHECK(stats.restarts >= 1u);

    krtsp_source_stop(source);
    return true;
}

static bool
test_grace_period_protects_slow_start(void)
{
    krtsp_source *source = NULL;
    krtsp_source_options options;
    krtsp_source_stats stats;

    /* A camera that takes a while to produce its first frame must not be
     * killed for it.  Without a grace period this restarts forever and
     * never delivers anything. */
    configure_fake("normal", -1, 10);
    (void)setenv("FAKE_FFMPEG_STARTUP_MS", "500", 1);

    base_options(&options);
    options.grace_ms = 2000;
    options.stall_ms = 300;

    CHECK(krtsp_source_start(&source, "rtsp://u:p@example.invalid/1",
                             &options));
    CHECK(wait_for_frames(source, 2u, 4000));

    krtsp_source_get_stats(source, &stats);
    CHECK(stats.stalls == 0u);
    CHECK(stats.restarts == 0u);

    krtsp_source_stop(source);
    (void)unsetenv("FAKE_FFMPEG_STARTUP_MS");
    return true;
}

static bool
test_partial_frame_resumes(void)
{
    krtsp_source *source = NULL;
    krtsp_source_options options;
    const uint8_t *pixels;

    /* A pipe splits writes wherever it likes.  A reader that discards the
     * remainder of a short read is misaligned for every later frame, and
     * the result looks like a codec bug rather than a framing error. */
    configure_fake("partial", 2, 10);
    base_options(&options);

    CHECK(krtsp_source_start(&source, "rtsp://u:p@example.invalid/1",
                             &options));
    CHECK(wait_for_frames(source, 5u, 5000));

    pixels = krtsp_source_borrow(source, NULL);
    CHECK(pixels != NULL);
    /* Still uniform: alignment survived the split write. */
    for (size_t at = 1u; at < (size_t)W * H * 4u; ++at) {
        CHECK(pixels[at] == pixels[0]);
    }
    krtsp_source_release(source);

    krtsp_source_stop(source);
    return true;
}

static bool
test_spawn_failure_backs_off_and_gives_up(void)
{
    krtsp_source *source = NULL;
    krtsp_source_options options;
    krtsp_source_stats stats;

    /* A binary that cannot start at all: the source must keep reporting
     * a state rather than hanging, and must stop trying when told to. */
    configure_fake("startfail", 0, 10);
    base_options(&options);
    options.max_consecutive_failures = 3;

    CHECK(krtsp_source_start(&source, "rtsp://u:p@example.invalid/1",
                             &options));
    CHECK(wait_for_status(source, KRTSP_FAILED, 6000));

    krtsp_source_get_stats(source, &stats);
    CHECK(stats.consecutive_failures >= 3);
    CHECK(stats.frames == 0u);

    /* A source with nothing to show reports it rather than handing back
     * a black frame. */
    CHECK(krtsp_source_borrow(source, NULL) == NULL);

    krtsp_source_stop(source);
    return true;
}

/* Process uptime is not proof of a successful run.  A child that stays alive
 * past stable_ms but never produces a frame must still count as a failure. */
static bool
test_stability_requires_output(void)
{
    krtsp_source *source = NULL;
    krtsp_source_options options;

    configure_fake("die", 0, 10);
    (void)setenv("FAKE_FFMPEG_STARTUP_MS", "400", 1);
    base_options(&options);
    options.grace_ms = 5000;
    options.stall_ms = 5000;
    options.stable_ms = 100;
    options.backoff_min_ms = 50;
    options.backoff_max_ms = 100;
    options.max_consecutive_failures = 2;

    CHECK(krtsp_source_start(&source, "rtsp://example.invalid/1", &options));
    CHECK(wait_for_status(source, KRTSP_FAILED, 5000));
    krtsp_source_stop(source);
    (void)unsetenv("FAKE_FFMPEG_STARTUP_MS");
    return true;
}

static bool
test_stop_while_wedged(void)
{
    krtsp_source *source = NULL;
    krtsp_source_options options;

    /* Teardown must not deadlock on the case it exists for: the reader is
     * blocked in read() on a camera that will never send again.  Joining
     * the reader before killing the child would hang here forever. */
    configure_fake("silent", 1, 10);
    base_options(&options);
    options.stall_ms = 100000;   /* the watchdog must NOT be what saves us */
    options.grace_ms = 100000;

    CHECK(krtsp_source_start(&source, "rtsp://u:p@example.invalid/1",
                             &options));
    CHECK(wait_for_frames(source, 1u, 3000));

    krtsp_source_stop(source);   /* hangs forever if the order is wrong */
    return true;
}

static bool
test_missing_binary_is_not_a_start_failure(void)
{
    krtsp_source *source = NULL;
    krtsp_source_options options;

    /* An unreachable camera is a runtime state, not a construction
     * error: a wall display should come up and keep retrying rather than
     * refusing to start. */
    base_options(&options);
    options.ffmpeg_path = "./definitely-not-a-real-binary";
    options.max_consecutive_failures = 2;

    CHECK(krtsp_source_start(&source, "rtsp://u:p@example.invalid/1",
                             &options));
    CHECK(wait_for_status(source, KRTSP_FAILED, 6000));
    krtsp_source_stop(source);
    return true;
}

static bool
test_rejections(void)
{
    krtsp_source *source = NULL;
    krtsp_source_options options;

    base_options(&options);

    CHECK(!krtsp_source_start(NULL, "rtsp://x/1", &options));
    CHECK(!krtsp_source_start(&source, NULL, &options));
    CHECK(!krtsp_source_start(&source, "", &options));

    options.width = 0;
    CHECK(!krtsp_source_start(&source, "rtsp://x/1", &options));
    base_options(&options);

    options.backoff_max_ms = 1;   /* below the minimum */
    CHECK(!krtsp_source_start(&source, "rtsp://x/1", &options));
    base_options(&options);

    options.stall_ms = 0;
    CHECK(!krtsp_source_start(&source, "rtsp://x/1", &options));
    base_options(&options);

    options.pixfmt = (krtsp_pixfmt)99;
    CHECK(!krtsp_source_start(&source, "rtsp://x/1", &options));
    base_options(&options);
    options.fps_cap = -1;
    CHECK(!krtsp_source_start(&source, "rtsp://x/1", &options));
    base_options(&options);
    options.grace_ms = -1;
    CHECK(!krtsp_source_start(&source, "rtsp://x/1", &options));
    base_options(&options);
    options.stable_ms = -1;
    CHECK(!krtsp_source_start(&source, "rtsp://x/1", &options));
    base_options(&options);
    options.max_consecutive_failures = -1;
    CHECK(!krtsp_source_start(&source, "rtsp://x/1", &options));
    base_options(&options);
    options.roles = 0x80u;
    CHECK(!krtsp_source_start(&source, "rtsp://x/1", &options));

    /* NULL is a safe no-op on every teardown path. */
    krtsp_source_stop(NULL);
    krtsp_source_release(NULL);
    CHECK(krtsp_source_borrow(NULL, NULL) == NULL);
    CHECK(krtsp_source_status(NULL) == KRTSP_FAILED);
    CHECK(strcmp(krtsp_status_name(KRTSP_ONLINE), "online") == 0);
    CHECK(strcmp(krtsp_status_name(KRTSP_STALE), "stale") == 0);
    return true;
}

/* Per-run recording directory, so a crashed earlier run cannot make this
 * one fail. */
static bool make_record_dir(char *out, size_t capacity, const char *tag)
{
    int printed = snprintf(out, capacity, "/tmp/krtsp-rec-%ld-%s-XXXXXX",
                           (long)getpid(), tag);

    if (printed < 0 || (size_t)printed >= capacity) {
        return false;
    }
    return mkdtemp(out) != NULL;
}

static void remove_tree(const char *path)
{
    DIR *directory = opendir(path);
    struct dirent *entry;

    if (directory == NULL) {
        return;
    }
    while ((entry = readdir(directory)) != NULL) {
        char child[512];

        if (strcmp(entry->d_name, ".") == 0 ||
            strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        if (snprintf(child, sizeof(child), "%s/%s", path,
                     entry->d_name) > 0) {
            (void)remove(child);
        }
    }
    (void)closedir(directory);
    (void)rmdir(path);
}

static bool file_contains(const char *path, const char *needle)
{
    char buffer[8192];
    FILE *file = fopen(path, "r");
    size_t used;

    if (file == NULL) {
        return false;
    }
    used = fread(buffer, 1u, sizeof(buffer) - 1u, file);
    buffer[used] = '\0';
    (void)fclose(file);
    return strstr(buffer, needle) != NULL;
}

/* A record-only source decodes nothing, so it needs no frame geometry -
 * requiring it would force callers to invent numbers for buffers that are
 * never allocated. */
static bool
test_record_only_source_needs_no_geometry(void)
{
    krtsp_source_options options;
    krtsp_source *source = NULL;
    char dir[256];

    if (!make_record_dir(dir, sizeof(dir), "geom")) {
        return false;
    }
    krtsp_source_options_init(&options);
    options.roles = (unsigned)KRTSP_ROLE_RECORD;
    options.record_dir = dir;
    options.ffmpeg_path = fake_path();
    options.width = 0;
    options.height = 0;

    CHECK(krtsp_source_start(&source, "rtsp://example/1", &options));
    CHECK(source != NULL);
    /* Nothing decodes, so nothing is ever borrowable. */
    CHECK(krtsp_source_borrow(source, NULL) == NULL);
    CHECK(krtsp_source_role_status(source, KRTSP_ROLE_DECODE) ==
          KRTSP_OFFLINE);
    krtsp_source_stop(source);
    remove_tree(dir);

    /* A decode role still requires geometry. */
    krtsp_source_options_init(&options);
    options.roles = (unsigned)KRTSP_ROLE_DECODE;
    options.ffmpeg_path = fake_path();
    CHECK(!krtsp_source_start(&source, "rtsp://example/1", &options));

    /* And a record role still requires somewhere to write. */
    krtsp_source_options_init(&options);
    options.roles = (unsigned)KRTSP_ROLE_RECORD;
    options.record_dir = NULL;
    options.ffmpeg_path = fake_path();
    CHECK(!krtsp_source_start(&source, "rtsp://example/1", &options));
    return true;
}

static bool
test_source_owns_option_strings(void)
{
    krtsp_source_options options;
    krtsp_source *source = NULL;
    char directory[256];
    char record_dir[256];
    char record_pattern[64] = "original-%S.mkv";
    char expected_output[512];
    char log_path[512];
    char argv_log[512];
    char mutated_log[256];

    if (!make_record_dir(directory, sizeof(directory), "owned")) {
        return false;
    }
    CHECK(snprintf(record_dir, sizeof(record_dir), "%s", directory) > 0);
    CHECK(snprintf(log_path, sizeof(log_path), "%s/ffmpeg.log", directory) > 0);
    CHECK(snprintf(argv_log, sizeof(argv_log), "%s/argv.log", directory) > 0);
    CHECK(snprintf(expected_output, sizeof(expected_output), "%s/%s",
                   directory, record_pattern) > 0);
    CHECK(snprintf(mutated_log, sizeof(mutated_log),
                   "/tmp/krtsp-mutated-%ld.log", (long)getpid()) > 0);
    (void)unlink(mutated_log);

    configure_fake("die", 0, 10);
    (void)setenv("FAKE_FFMPEG_ARGV_LOG", argv_log, 1);
    krtsp_source_options_init(&options);
    options.roles = (unsigned)KRTSP_ROLE_RECORD;
    options.record_dir = record_dir;
    options.record_pattern = record_pattern;
    options.log_path = log_path;
    options.ffmpeg_path = fake_path();
    options.backoff_min_ms = 50;
    options.backoff_max_ms = 100;

    CHECK(krtsp_source_start(&source, "rtsp://example/1", &options));
    /* These arrays belong to the caller and may change as soon as start()
     * returns.  Restarts must keep using the source's owned copies. */
    (void)snprintf(record_dir, sizeof(record_dir), "/tmp/not-the-record-dir");
    (void)snprintf(record_pattern, sizeof(record_pattern), "mutated.mkv");
    (void)snprintf(log_path, sizeof(log_path), "%s", mutated_log);
    CHECK(wait_for_restarts(source, 2u, 5000));
    krtsp_source_stop(source);

    CHECK(file_contains(argv_log, expected_output));
    CHECK(!file_contains(argv_log, "mutated.mkv"));
    CHECK(access(mutated_log, F_OK) != 0);
    (void)unsetenv("FAKE_FFMPEG_ARGV_LOG");
    remove_tree(directory);
    return true;
}

/* A manifest left by a previous run cannot make a fresh recorder healthy.
 * This run must rewrite it before status may become ONLINE. */
static bool
test_stale_manifest_does_not_mark_new_run_online(void)
{
    krtsp_source_options options;
    krtsp_source *source = NULL;
    char dir[256];
    char manifest[512];
    bool saw_online = false;
    FILE *file;

    if (!make_record_dir(dir, sizeof(dir), "old-manifest")) {
        return false;
    }
    CHECK(snprintf(manifest, sizeof(manifest), "%s/.segments", dir) > 0);
    file = fopen(manifest, "w");
    CHECK(file != NULL);
    CHECK(fputs("old-segment.mkv\n", file) >= 0);
    CHECK(fclose(file) == 0);

    configure_fake("normal", -1, 10);
    (void)setenv("FAKE_FFMPEG_SEGMENTS", "0", 1);
    krtsp_source_options_init(&options);
    options.roles = (unsigned)KRTSP_ROLE_RECORD;
    options.record_dir = dir;
    options.ffmpeg_path = fake_path();
    options.grace_ms = 100;
    options.segment_stall_ms = 300;
    options.backoff_min_ms = 50;
    options.backoff_max_ms = 100;

    CHECK(krtsp_source_start(&source, "rtsp://example/1", &options));
    for (int waited = 0; waited < 3000; waited += 20) {
        if (krtsp_source_role_status(source, KRTSP_ROLE_RECORD) ==
            KRTSP_ONLINE) {
            saw_online = true;
        }
        if (wait_for_stalls(source, 1u, 20)) {
            break;
        }
        sleep_ms(20);
    }
    CHECK(!saw_online);
    CHECK(wait_for_stalls(source, 1u, 1000));

    krtsp_source_stop(source);
    (void)unsetenv("FAKE_FFMPEG_SEGMENTS");
    remove_tree(dir);
    return true;
}

/*
 * The reason health is per role: a camera can deliver frames while its
 * segmenter is wedged.  The fake writes a few segments and then stops,
 * while still streaming, so only the recording timer can notice.
 */
static bool
test_wedged_segmenter_is_detected_while_frames_flow(void)
{
    krtsp_source_options options;
    krtsp_source *source = NULL;
    char dir[256];
    bool saw_record_stale = false;

    if (!make_record_dir(dir, sizeof(dir), "wedge")) {
        return false;
    }
    /* STALE lasts until the child exits. Simulate its trailer flush so
     * the status remains observable across several polls, even if the
     * child would otherwise exit before the first waitpid. */
    configure_fake("trailer", -1, 10);
    (void)setenv("FAKE_FFMPEG_SEGMENTS", "2", 1);
    (void)setenv("FAKE_FFMPEG_SEGMENT_MS", "100", 1);

    krtsp_source_options_init(&options);
    options.roles = (unsigned)KRTSP_ROLE_DECODE | (unsigned)KRTSP_ROLE_RECORD;
    options.record_dir = dir;
    options.width = W;
    options.height = H;
    options.ffmpeg_path = fake_path();
    options.grace_ms = 200;
    options.stall_ms = 60000;       /* frames must not be what trips it */
    options.segment_stall_ms = 400;
    options.backoff_min_ms = 50;
    options.backoff_max_ms = 100;

    CHECK(krtsp_source_start(&source, "rtsp://example/1", &options));
    for (int waited = 0; waited < 4000; waited += 50) {
        if (krtsp_source_role_status(source, KRTSP_ROLE_RECORD) ==
            KRTSP_STALE) {
            saw_record_stale = true;
            break;
        }
        sleep_ms(50);
    }
    CHECK(saw_record_stale);

    krtsp_source_stop(source);
    (void)unsetenv("FAKE_FFMPEG_SEGMENTS");
    (void)unsetenv("FAKE_FFMPEG_SEGMENT_MS");
    remove_tree(dir);
    return true;
}

/* Overall health is the worse of the roles in use, so a wedged segmenter
 * cannot be hidden by a healthy pipe. */
static bool
test_overall_status_takes_the_worse_role(void)
{
    krtsp_source_options options;
    krtsp_source *source = NULL;
    char dir[256];
    bool degraded = false;

    if (!make_record_dir(dir, sizeof(dir), "worse")) {
        return false;
    }
    configure_fake("normal", -1, 10);
    (void)setenv("FAKE_FFMPEG_SEGMENTS", "1", 1);
    (void)setenv("FAKE_FFMPEG_SEGMENT_MS", "50", 1);

    krtsp_source_options_init(&options);
    options.roles = (unsigned)KRTSP_ROLE_DECODE | (unsigned)KRTSP_ROLE_RECORD;
    options.record_dir = dir;
    options.width = W;
    options.height = H;
    options.ffmpeg_path = fake_path();
    options.grace_ms = 200;
    options.stall_ms = 60000;
    options.segment_stall_ms = 400;
    options.backoff_min_ms = 50;
    options.backoff_max_ms = 100;

    CHECK(krtsp_source_start(&source, "rtsp://example/1", &options));
    for (int waited = 0; waited < 4000; waited += 50) {
        krtsp_status overall = krtsp_source_status(source);

        if (overall != KRTSP_ONLINE && overall != KRTSP_STARTING) {
            degraded = true;
            break;
        }
        sleep_ms(50);
    }
    CHECK(degraded);

    krtsp_source_stop(source);
    (void)unsetenv("FAKE_FFMPEG_SEGMENTS");
    (void)unsetenv("FAKE_FFMPEG_SEGMENT_MS");
    remove_tree(dir);
    return true;
}

static bool test_default_local_source_does_not_seek(void)
{
    krtsp_source_options options;
    krtsp_source *source = NULL;
    char directory[256];
    char argv_log[512];
    bool received, sought;

    CHECK(make_record_dir(directory, sizeof(directory), "default-seek"));
    CHECK(snprintf(argv_log, sizeof(argv_log), "%s/argv.log", directory) > 0);
    configure_fake("frames", 100, 20);
    (void)setenv("FAKE_FFMPEG_ARGV_LOG", argv_log, 1);
    /* A positive old value reproduces the accidental far-future file seek. */
    options.seek_seconds = 3600;
    base_options(&options);
    CHECK(krtsp_source_start(&source, "/tmp/synthetic-recording.mkv", &options));
    received = wait_for_frames(source, 3u, 2000);
    krtsp_source_stop(source);
    sought = file_contains(argv_log, "-ss");
    (void)unsetenv("FAKE_FFMPEG_ARGV_LOG");
    remove_tree(directory);
    CHECK(received);
    CHECK(!sought);
    return true;
}

/* Fail only creation of the detached diagnostic relay. */
static bool refuse_relay;
int __real_pthread_create(pthread_t *, const pthread_attr_t *,
                          void *(*)(void *), void *);
int __wrap_pthread_create(pthread_t *, const pthread_attr_t *,
                          void *(*)(void *), void *);

int __wrap_pthread_create(pthread_t *t, const pthread_attr_t *attr,
                          void *(*fn)(void *), void *arg)
{
    int state;
    if (refuse_relay && attr && pthread_attr_getdetachstate(attr, &state) == 0 &&
        state == PTHREAD_CREATE_DETACHED) return EAGAIN;
    return __real_pthread_create(t, attr, fn, arg);
}

static bool test_private_diagnostics(void)
{
    char dir[256], log[512];
    krtsp_source_options opt;
    CHECK(make_record_dir(dir, sizeof(dir), "diagnostic"));
    base_options(&opt);
    opt.log_path = log;
    opt.max_consecutive_failures = 1;
    for (int fail = 0; fail <= 1; fail++) {
        krtsp_source *source = NULL;
        snprintf(log, sizeof(log), "%s/log%d", dir, fail);
        refuse_relay = fail != 0;
        configure_fake("diagnostic", 0, 0);
        CHECK(krtsp_source_start(&source, "fixture", &opt));
        CHECK(wait_for_status(source, KRTSP_FAILED, 3000));
        krtsp_source_stop(source);
        CHECK(!file_contains(log, "fixture-private"));
        if (!fail) CHECK(file_contains(log, "public diagnostic"));
    }
    refuse_relay = false;
    remove_tree(dir);
    return true;
}

static bool test_open_segment_progress(void)
{
#ifdef __linux__
    krtsp_source *source;
    krtsp_source_options opt;
    krtsp_source_stats stats;
    char dir[256];
    CHECK(make_record_dir(dir, sizeof(dir), "progress"));
    base_options(&opt);
    opt.roles = KRTSP_ROLE_RECORD;
    opt.record_dir = dir;
    opt.segment_stall_ms = 500;
    opt.stable_ms = 600;
    opt.max_consecutive_failures = 2;
    configure_fake("open-segment", -1, 10);
    CHECK(krtsp_source_start(&source, "fixture", &opt));
    CHECK(wait_for_status(source, KRTSP_ONLINE, 2600));
    CHECK(wait_for_restarts(source, 2, 13000));
    krtsp_source_get_stats(source, &stats);
    CHECK(stats.stalls == 2 && stats.consecutive_failures <= 1);
    krtsp_source_stop(source);
    remove_tree(dir);
#endif
    return true;
}

static bool test_writer_lifetime(void)
{
#ifdef __linux__
    char dir[256], logfile[512], line[256];
    int status = 0;
    pid_t writer = 0;
    CHECK(make_record_dir(dir, sizeof(dir), "parent"));
    snprintf(logfile, sizeof(logfile), "%s/runs", dir);
    pid_t parent = fork();
    CHECK(parent >= 0);
    if (parent == 0) {
        krtsp_source_options opt;
        krtsp_source *source;
        base_options(&opt);
        opt.roles = KRTSP_ROLE_RECORD;
        opt.record_dir = dir;
        configure_fake("normal", 900, 10);
        setenv("FAKE_FFMPEG_LOG", logfile, 1);
        if (!krtsp_source_start(&source, "fixture", &opt)) _exit(2);
        for (int i = 0; i < 100 && !file_contains(logfile, "pid="); i++) sleep_ms(20);
        _exit(file_contains(logfile, "pid=") ? 0 : 3);
    }
    CHECK(waitpid(parent, &status, 0) == parent && WIFEXITED(status) && !WEXITSTATUS(status));
    FILE *log = fopen(logfile, "r");
    long pid;
    CHECK(log && fgets(line, sizeof(line), log));
    fclose(log);
    CHECK(strstr(line, "pid=") && sscanf(strstr(line, "pid="), "pid=%ld", &pid) == 1);
    writer = (pid_t)pid;
    char proc[64];
    snprintf(proc, sizeof(proc), "/proc/%ld/stat", (long)writer);
    bool ended = false;
    for (int i = 0; i < 100 && !ended; i++) {
        FILE *file = fopen(proc, "r");
        if (!file) { ended = true; break; }
        if (fgets(line, sizeof(line), file)) {
            char *end = strrchr(line, ')');
            ended = end && end[1] == ' ' && end[2] == 'Z';
        }
        fclose(file);
        if (!ended) sleep_ms(20);
    }
    remove_tree(dir);
    CHECK(ended);
#endif
    return true;
}

static bool test_active_log_rotation(void)
{
    char dir[256], path[512], rotated[516];
    struct stat active, old;
    krtsp_source_options opt;
    krtsp_source *source;
    CHECK(make_record_dir(dir, sizeof(dir), "rotate"));
    snprintf(path, sizeof(path), "%s/current", dir);
    snprintf(rotated, sizeof(rotated), "%s.1", path);
    configure_fake("noisy", -1, 100);
    base_options(&opt);
    opt.log_path = path;
    opt.grace_ms = 30000;
    CHECK(krtsp_source_start(&source, "fixture", &opt));
    CHECK(wait_for_frames(source, 1, 15000));
    for (int i = 0; i < 100 && stat(rotated, &old) != 0; i++) sleep_ms(10);
    bool split = stat(rotated, &old) == 0 && stat(path, &active) == 0;
    krtsp_source_stop(source);
    remove_tree(dir);
    CHECK(split && old.st_size <= 16*1024*1024 && active.st_size > 0 &&
          active.st_size <= 16*1024*1024);
    return true;
}

typedef bool (*test_function)(void);

/* ------------------------- timestamped playback ------------------------- */

/* The same fake under a different spelling, so the per-binary capability
 * cache asks it again rather than reusing another test's answer. */
static const char *fake_alias(char *out, size_t size, const char *dot)
{
    const char *path = fake_path();
    const char *slash = strrchr(path, '/');

    if (slash == NULL) {
        (void)snprintf(out, size, "./%s%s", dot, path);
    } else {
        (void)snprintf(out, size, "%.*s/%s%s", (int)(slash - path), path,
                       dot, slash + 1);
    }
    return out;
}

static const int64_t vfr_pts[] = {0, 37000, 112000, 500000, 1533000, 2501000};

static bool test_sequential_frames_carry_timestamps(void)
{
    krtsp_source_options options;
    krtsp_source *source = NULL;
    krtsp_source_stats stats;
    char directory[256];
    char argv_log[512];
    char alias[512];
    uint64_t last = 0u;
    size_t seen = 0u;
    bool asked;

    CHECK(make_record_dir(directory, sizeof(directory), "timestamps"));
    CHECK(snprintf(argv_log, sizeof(argv_log), "%s/argv.log", directory) > 0);
    configure_fake("normal", 6, 5);
    (void)setenv("FAKE_FFMPEG_ARGV_LOG", argv_log, 1);
    (void)setenv("FAKE_FFMPEG_TIMESTAMPS", "1", 1);
    (void)setenv("FAKE_FFMPEG_PTS_US", "0,37000,112000,500000,1533000,2501000", 1);
    base_options(&options);
    options.ffmpeg_path = fake_alias(alias, sizeof(alias), "./");
    options.timestamps = true;
    options.sequential = true;
    options.seek_seconds = 2;
    options.max_consecutive_failures = 1;
    CHECK(krtsp_source_start(&source, "/tmp/synthetic-recording.mkv", &options));
    /* A consumer far slower than the decoder, which also stops for longer
     * than the stall timeout: every frame must still arrive, in order,
     * with its own time, and waiting must not count as a wedge. */
    for (int waited = 0; waited < 8000 && seen < 6u; waited += 20) {
        krtsp_frame_info info;
        const uint8_t *pixels = krtsp_source_borrow_frame(source, &info, NULL);

        if (pixels != NULL && info.sequence != last) {
            CHECK(info.sequence == last + 1u);
            CHECK(info.has_pts);
            CHECK(info.pts_us == vfr_pts[seen] + 2000000);
            CHECK(pixels[0] == (uint8_t)(seen + 1u));
            last = info.sequence;
            seen++;
        }
        if (pixels != NULL) {
            krtsp_source_release(source);
        }
        sleep_ms(seen == 3u ? 1200 : 20);
    }
    CHECK(wait_for_status(source, KRTSP_FAILED, 3000));
    krtsp_source_get_stats(source, &stats);
    krtsp_source_stop(source);
    asked = file_contains(argv_log, "-stats_enc_pre:v\tpipe:3") &&
            file_contains(argv_log, "-fps_mode\tpassthrough");
    (void)unsetenv("FAKE_FFMPEG_ARGV_LOG");
    (void)unsetenv("FAKE_FFMPEG_TIMESTAMPS");
    (void)unsetenv("FAKE_FFMPEG_PTS_US");
    remove_tree(directory);
    CHECK(seen == 6u);
    CHECK(asked);
    CHECK(stats.frames == 6u && stats.dropped == 0u);
    CHECK(stats.stalls == 0u && stats.restarts == 0u);
    return true;
}

static bool test_timestamps_need_a_capable_binary(void)
{
    krtsp_source_options options;
    krtsp_source *source = NULL;
    krtsp_frame_info info = {.sequence = 0u, .has_pts = true, .pts_us = 7};
    char directory[256];
    char argv_log[512];
    char probe_log[512];
    char alias[512];
    const uint8_t *pixels;
    bool flagged;
    bool probed;
    bool received;

    CHECK(make_record_dir(directory, sizeof(directory), "no-timestamps"));
    CHECK(snprintf(argv_log, sizeof(argv_log), "%s/argv.log", directory) > 0);
    CHECK(snprintf(probe_log, sizeof(probe_log), "%s/probe.log", directory) > 0);
    configure_fake("normal", -1, 10);
    (void)setenv("FAKE_FFMPEG_ARGV_LOG", argv_log, 1);
    (void)setenv("FAKE_FFMPEG_PROBE_LOG", probe_log, 1);
    (void)unsetenv("FAKE_FFMPEG_TIMESTAMPS");

    /* Not asked for: no probe, no flags, no timestamps. */
    base_options(&options);
    CHECK(krtsp_source_start(&source, "/tmp/synthetic-recording.mkv", &options));
    received = wait_for_frames(source, 2u, 2000);
    pixels = krtsp_source_borrow_frame(source, &info, NULL);
    CHECK(pixels != NULL && info.sequence > 0u && !info.has_pts);
    krtsp_source_release(source);
    krtsp_source_stop(source);
    probed = file_contains(probe_log, "help");
    CHECK(received && !probed);

    /* Asked for, on a binary that cannot: the command line is unchanged
     * and frames say they have no time rather than inventing one. */
    base_options(&options);
    options.ffmpeg_path = fake_alias(alias, sizeof(alias), "././");
    options.timestamps = true;
    CHECK(krtsp_source_start(&source, "/tmp/synthetic-recording.mkv", &options));
    received = wait_for_frames(source, 2u, 2000);
    pixels = krtsp_source_borrow_frame(source, &info, NULL);
    CHECK(pixels != NULL && !info.has_pts);
    krtsp_source_release(source);
    krtsp_source_stop(source);
    probed = file_contains(probe_log, "help");
    flagged = file_contains(argv_log, "-stats_enc_pre") ||
              file_contains(argv_log, "-fps_mode");
    (void)unsetenv("FAKE_FFMPEG_ARGV_LOG");
    (void)unsetenv("FAKE_FFMPEG_PROBE_LOG");
    remove_tree(directory);
    CHECK(received && probed && !flagged);
    return true;
}

static bool test_stop_while_waiting_for_the_consumer(void)
{
    krtsp_source_options options;
    krtsp_source *source = NULL;
    struct timespec before;
    struct timespec after;
    long long elapsed_ms;

    configure_fake("normal", -1, 5);
    base_options(&options);
    options.sequential = true;
    CHECK(krtsp_source_start(&source, "/tmp/synthetic-recording.mkv", &options));
    CHECK(wait_for_frames(source, 1u, 2000));
    CHECK(krtsp_source_borrow(source, NULL) != NULL);
    krtsp_source_release(source);
    CHECK(wait_for_frames(source, 2u, 2000));
    sleep_ms(300);
    {
        krtsp_source_stats stats;

        /* Two frames and then nothing: the reader is holding ffmpeg. */
        krtsp_source_get_stats(source, &stats);
        CHECK(stats.frames == 2u);
    }
    CHECK(clock_gettime(CLOCK_MONOTONIC, &before) == 0);
    krtsp_source_stop(source);
    CHECK(clock_gettime(CLOCK_MONOTONIC, &after) == 0);
    elapsed_ms = (long long)(after.tv_sec - before.tv_sec) * 1000 +
                 (after.tv_nsec - before.tv_nsec) / 1000000;
    CHECK(elapsed_ms < 3000);
    return true;
}

typedef struct test_case {
    const char *name;
    test_function function;
} test_case;

int
main(void)
{
    static const test_case tests[] = {
        {"active log rotation", test_active_log_rotation},
        {"writer lifetime", test_writer_lifetime},
        {"open segment progress", test_open_segment_progress},
        {"private diagnostics", test_private_diagnostics},
        {"default local source does not seek", test_default_local_source_does_not_seek},
        {"frames arrive", test_frames_arrive},
        {"sequential frames carry timestamps",
         test_sequential_frames_carry_timestamps},
        {"timestamps need a capable binary",
         test_timestamps_need_a_capable_binary},
        {"stop while waiting for the consumer",
         test_stop_while_waiting_for_the_consumer},
        {"child exit restarts", test_child_exit_restarts},
        {"wedged camera is detected", test_wedged_camera_is_detected},
        {"grace period protects slow start",
         test_grace_period_protects_slow_start},
        {"partial frame resumes", test_partial_frame_resumes},
        {"spawn failure backs off and gives up",
         test_spawn_failure_backs_off_and_gives_up},
        {"stability requires output", test_stability_requires_output},
        {"stop while wedged", test_stop_while_wedged},
        {"missing binary is not a start failure",
         test_missing_binary_is_not_a_start_failure},
        {"rejections", test_rejections},
        {"record only source needs no geometry",
         test_record_only_source_needs_no_geometry},
        {"source owns option strings", test_source_owns_option_strings},
        {"stale manifest does not mark new run online",
         test_stale_manifest_does_not_mark_new_run_online},
        {"wedged segmenter is detected while frames flow",
         test_wedged_segmenter_is_detected_while_frames_flow},
        {"overall status takes the worse role",
         test_overall_status_takes_the_worse_role}
    };
    size_t passed = 0u;

    if (access(fake_path(), X_OK) != 0) {
        (void)fprintf(stderr,
                      "fake ffmpeg not found at %s; run make test\n",
                      fake_path());
        return 1;
    }

    for (size_t index = 0u; index < sizeof(tests) / sizeof(tests[0]); ++index) {
        const bool ok = tests[index].function();

        (void)printf("%s %s\n", ok ? "ok" : "not ok", tests[index].name);
        if (!ok) {
            return 1;
        }
        ++passed;
    }
    (void)printf("%zu tests passed\n", passed);
    return 0;
}
