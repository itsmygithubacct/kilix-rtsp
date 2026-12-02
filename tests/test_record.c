/* Segment identity and the session index: the writer's contract. */
#define _GNU_SOURCE

#include "krtsp_segments_internal.h"
#include "kilix_rtsp.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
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

#define SECOND 1000000000LL

typedef struct test_case {
    const char *name;
    bool (*function)(void);
} test_case;

static char scratch[64];

static bool make_scratch(void)
{
    (void)snprintf(scratch, sizeof(scratch), "/tmp/krtsp-record-XXXXXX");
    return mkdtemp(scratch) != NULL;
}

static void clear_scratch(void)
{
    char command[128];

    (void)snprintf(command, sizeof(command), "rm -rf '%s'", scratch);
    (void)system(command);
}

/* A file of `bytes` bytes, last written at `mtime` (0: now). */
static bool put(const char *name, size_t bytes, time_t mtime)
{
    char path[256];
    FILE *file;

    (void)snprintf(path, sizeof(path), "%s/%s", scratch, name);
    file = fopen(path, "w");
    if (file == NULL) {
        return false;
    }
    for (size_t i = 0u; i < bytes; i++) {
        (void)fputc('x', file);
    }
    if (fclose(file) != 0) {
        return false;
    }
    if (mtime != 0) {
        struct timespec times[2] = {{mtime, 0}, {mtime, 0}};

        return utimensat(AT_FDCWD, path, times, 0) == 0;
    }
    return true;
}

static void segment_name(const krtsp_record_session *session, long number,
                         char *out, size_t size)
{
    (void)snprintf(out, size, "%s-%06ld.mkv", session->id, number);
}

static bool put_segment(const krtsp_record_session *session, long number,
                        size_t bytes, time_t mtime)
{
    char name[KRTSP_SEGMENT_NAME_MAX];

    segment_name(session, number, name, sizeof(name));
    return put(name, bytes, mtime);
}

static const krtsp_segment *find(const krtsp_segment *all, size_t count,
                                 const krtsp_record_session *session,
                                 long number)
{
    char name[KRTSP_SEGMENT_NAME_MAX];

    segment_name(session, number, name, sizeof(name));
    for (size_t i = 0u; i < count; i++) {
        if (strcmp(all[i].name, name) == 0) {
            return &all[i];
        }
    }
    return NULL;
}

static size_t count_files(void)
{
    size_t count = 0u;
    krtsp_segment *all = krtsp_segments_list(scratch, &count);

    free(all);
    return all != NULL ? count : SIZE_MAX;
}

/* --------------------------------- names --------------------------------- */

static bool test_session_names_are_numbered_not_stamped(void)
{
    krtsp_args_request request;
    char *argv[KRTSP_ARGV_MAX];
    char storage[KRTSP_ARGV_STORAGE_MAX];
    size_t count;
    bool strftime_seen = false;

    krtsp_args_request_init(&request);
    request.url = "rtsp://example.invalid/live";
    request.roles = KRTSP_ROLE_RECORD;
    request.record_dir = "/tmp/rec%d";
    request.record_session = "20260102T030405Z-0a1b2c3d";
    request.segment_mkdir = true;
    count = krtsp_build_argv(&request, argv, KRTSP_ARGV_MAX, storage,
                             sizeof(storage));
    CHECK(count > 0u);
    CHECK(strcmp(argv[count - 1u],
                 "/tmp/rec%%d/20260102T030405Z-0a1b2c3d-%06d.mkv") == 0);
    for (size_t i = 0u; i < count; i++) {
        strftime_seen = strftime_seen || strncmp(argv[i], "-strftime", 9) == 0;
    }
    CHECK(!strftime_seen);

    /* Without a session, or with a pattern of the caller's, the old way. */
    request.record_session = NULL;
    count = krtsp_build_argv(&request, argv, KRTSP_ARGV_MAX, storage,
                             sizeof(storage));
    CHECK(count > 0u);
    CHECK(strcmp(argv[count - 1u], "/tmp/rec%d/%Y-%m-%d_%H.%M.%S.mkv") == 0);

    long number = -1;
    char session[KRTSP_SESSION_ID_LENGTH + 1];
    CHECK(krtsp_segment_name_parse("20260102T030405Z-0a1b2c3d-000017.mkv",
                                   session, sizeof(session), &number));
    CHECK(number == 17 && strcmp(session, "20260102T030405Z-0a1b2c3d") == 0);
    CHECK(!krtsp_segment_name_parse("2026-01-02_03.04.05.mkv", NULL, 0u, NULL));
    CHECK(!krtsp_segment_name_parse("20260102T030405Z-0a1b2c3d-17.mkv", NULL, 0u, NULL));
    CHECK(!krtsp_segment_name_parse("20260102T030405Z-0A1B2C3D-000017.mkv", NULL, 0u, NULL));
    return true;
}

/* A restart at the very clock reading of the last start gets a session of
 * its own, and neither overwrites the other. */
static bool test_same_clock_sessions_never_share_names(void)
{
    const int64_t t = 1767323045LL * SECOND;
    krtsp_record_session first, second, third;

    CHECK(make_scratch());
    /* The lease stays above the descriptors the child is given, 3 being
     * its timestamp pipe, even in a process started without stdin, where
     * the directory takes 0 and the index would take 3. */
    {
        krtsp_record_session bare;
        int saved = fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, 64);
        bool began;

        CHECK(saved >= 64 && close(STDIN_FILENO) == 0);
        began = krtsp_record_session_begin_at(&bare, scratch, t);
        CHECK(dup2(saved, STDIN_FILENO) == STDIN_FILENO && close(saved) == 0);
        CHECK(began && bare.lease > 3);
        krtsp_record_session_end_at(&bare, t);
    }
    CHECK(krtsp_record_session_begin_at(&first, scratch, t));
    CHECK(krtsp_record_session_begin_at(&second, scratch, t));
    CHECK(strcmp(first.id, second.id) != 0);
    CHECK(strncmp(first.id, "20260102T030405Z-", 17) == 0);
    CHECK(put_segment(&first, 0, 10u, 0));
    CHECK(put_segment(&second, 0, 20u, 0));
    krtsp_record_session_poll_at(&first, t);
    krtsp_record_session_poll_at(&second, t);
    krtsp_record_session_end_at(&first, t + SECOND);
    krtsp_record_session_end_at(&second, t + SECOND);
    CHECK(krtsp_record_session_begin_at(&third, scratch, t));
    CHECK(strcmp(third.id, first.id) != 0 && strcmp(third.id, second.id) != 0);
    CHECK(put_segment(&third, 0, 30u, 0));
    krtsp_record_session_poll_at(&third, t);
    krtsp_record_session_end_at(&third, t + SECOND);

    size_t count = 0u;
    krtsp_segment *all = krtsp_segments_list(scratch, &count);
    CHECK(all != NULL && count == 3u);
    CHECK(find(all, count, &first, 0)->bytes == 10u);
    CHECK(find(all, count, &second, 0)->bytes == 20u);
    CHECK(find(all, count, &third, 0)->bytes == 30u);
    free(all);
    clear_scratch();
    return true;
}

/* ----------------------------- state and time ---------------------------- */

static bool test_index_records_wall_time(void)
{
    const int64_t t = 1767323045LL * SECOND;
    krtsp_record_session session;
    size_t count = 0u;
    krtsp_segment *all;

    CHECK(make_scratch());
    CHECK(krtsp_record_session_begin_at(&session, scratch, t));
    CHECK(put_segment(&session, 0, 100u, 0));
    krtsp_record_session_poll_at(&session, t + SECOND / 2);
    CHECK(put_segment(&session, 1, 100u, 0));
    CHECK(put_segment(&session, 2, 100u, 0));
    /* Two rotations inside one poll: both seen, both distinct files. */
    krtsp_record_session_poll_at(&session, t + 60 * SECOND);

    all = krtsp_segments_list(scratch, &count);
    CHECK(all != NULL && count == 3u);
    CHECK(all[0].start_ns == t + SECOND / 2 && all[0].start == (time_t)(t / SECOND));
    CHECK(all[0].end_ns == t + 60 * SECOND && all[0].finalized);
    CHECK(all[1].finalized && !all[2].finalized);   /* the last is being written */
    CHECK(!all[0].legacy);
    CHECK(!krtsp_segments_remove(scratch, &all[2]) && errno == EINVAL);
    free(all);

    /* The writer's last word closes the last segment at its last write. */
    char name[KRTSP_SEGMENT_NAME_MAX], path[256];
    segment_name(&session, 2, name, sizeof(name));
    (void)snprintf(path, sizeof(path), "%s/%s", scratch, name);
    struct timespec times[2] = {{(time_t)(t / SECOND) + 90, 0},
                                {(time_t)(t / SECOND) + 90, 0}};
    CHECK(utimensat(AT_FDCWD, path, times, 0) == 0);
    krtsp_record_session_end_at(&session, t + 120 * SECOND);
    all = krtsp_segments_list(scratch, &count);
    CHECK(all != NULL && count == 3u);
    CHECK(all[2].finalized && all[2].end_ns == t + 90 * SECOND);
    CHECK(krtsp_segments_remove(scratch, &all[0]));
    CHECK(krtsp_segments_remove(scratch, &all[1]));
    CHECK(krtsp_segments_remove(scratch, &all[2]));
    free(all);
    /* The session's last segment gone: so is its index. */
    char index[128];
    (void)snprintf(index, sizeof(index), "%s/.%s.kseg", scratch, session.id);
    CHECK(access(index, F_OK) != 0);
    clear_scratch();
    return true;
}

/* The clock steps back an hour.  The new session's segments sort before
 * the old ones by time, look older than all of them, and are still the
 * live edge: only the writer's lease says which file is open. */
static bool test_clock_rollback_keeps_the_live_segment(void)
{
    const int64_t t = 1767323045LL * SECOND;
    krtsp_record_session before, after;
    size_t count = 0u;
    krtsp_segment *all;

    CHECK(make_scratch());
    CHECK(krtsp_record_session_begin_at(&before, scratch, t));
    CHECK(put_segment(&before, 0, 1u, 0));
    krtsp_record_session_poll_at(&before, t);
    CHECK(put_segment(&before, 1, 1u, 0));
    krtsp_record_session_poll_at(&before, t + 60 * SECOND);
    krtsp_record_session_end_at(&before, t + 120 * SECOND);

    CHECK(krtsp_record_session_begin_at(&after, scratch, t - 3600 * SECOND));
    CHECK(put_segment(&after, 0, 1u, 0));
    krtsp_record_session_poll_at(&after, t - 3600 * SECOND);

    all = krtsp_segments_list(scratch, &count);
    CHECK(all != NULL && count == 3u);
    CHECK(all[0].start_ns == t - 3600 * SECOND);
    CHECK(strncmp(all[0].name, after.id, KRTSP_SESSION_ID_LENGTH) == 0);
    CHECK(!all[0].finalized);
    CHECK(all[1].finalized && all[2].finalized);
    free(all);
    krtsp_record_session_end_at(&after, t);
    clear_scratch();
    return true;
}

/* Two writers in one directory: each one's own last segment is live, and
 * neither's numbering says anything about the other's. */
static bool test_two_writers_each_keep_their_live_segment(void)
{
    const int64_t t = 1767323045LL * SECOND;
    krtsp_record_session a, b;
    size_t count = 0u;
    krtsp_segment *all;

    CHECK(make_scratch());
    CHECK(krtsp_record_session_begin_at(&a, scratch, t));
    CHECK(krtsp_record_session_begin_at(&b, scratch, t + SECOND));
    CHECK(put_segment(&a, 0, 1u, 0));
    CHECK(put_segment(&b, 0, 1u, 0));
    CHECK(put_segment(&b, 1, 1u, 0));
    CHECK(put_segment(&b, 2, 1u, 0));
    krtsp_record_session_poll_at(&a, t + 2 * SECOND);
    krtsp_record_session_poll_at(&b, t + 3 * SECOND);
    all = krtsp_segments_list(scratch, &count);
    CHECK(all != NULL && count == 4u);
    CHECK(!find(all, count, &a, 0)->finalized);
    CHECK(find(all, count, &b, 0)->finalized);
    CHECK(find(all, count, &b, 1)->finalized);
    CHECK(!find(all, count, &b, 2)->finalized);
    free(all);
    krtsp_record_session_end_at(&a, t + 4 * SECOND);
    all = krtsp_segments_list(scratch, &count);
    CHECK(all != NULL && find(all, count, &a, 0)->finalized);
    CHECK(!find(all, count, &b, 2)->finalized);
    free(all);
    krtsp_record_session_end_at(&b, t + 4 * SECOND);
    clear_scratch();
    return true;
}

/* The writer dies without a word - mid-line, even.  Its lease goes with
 * it, so everything it wrote is closed, the times it recorded survive,
 * and the next recorder seals the rest durably. */
static bool test_crash_recovery(void)
{
    const int64_t t = 1767323045LL * SECOND;
    krtsp_record_session session;
    pid_t child;
    int status = 0;
    int pipefd[2];

    CHECK(make_scratch());
    CHECK(pipe(pipefd) == 0);
    child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        (void)close(pipefd[0]);
        if (!krtsp_record_session_begin_at(&session, scratch, t) ||
            !put_segment(&session, 0, 5u, 0)) {
            _exit(1);
        }
        krtsp_record_session_poll_at(&session, t);
        if (!put_segment(&session, 1, 7u, (time_t)(t / SECOND) + 75)) {
            _exit(1);
        }
        krtsp_record_session_poll_at(&session, t + 60 * SECOND);
        (void)!write(session.lease, "done 1 1", 8);   /* torn */
        (void)!write(pipefd[1], &session, sizeof(session));
        _exit(0);   /* no end(): a crash */
    }
    (void)close(pipefd[1]);
    CHECK(read(pipefd[0], &session, sizeof(session)) == (ssize_t)sizeof(session));
    (void)close(pipefd[0]);
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
          WEXITSTATUS(status) == 0);

    size_t count = 0u;
    krtsp_segment *all = krtsp_segments_list(scratch, &count);
    CHECK(all != NULL && count == 2u);
    CHECK(all[0].finalized && all[1].finalized);
    CHECK(all[0].start_ns == t && all[0].end_ns == t + 60 * SECOND);
    CHECK(all[1].start_ns == t + 60 * SECOND);
    CHECK(all[1].end_ns == t + 75 * SECOND);
    free(all);

    CHECK(krtsp_segments_recover(scratch) == 1u);
    CHECK(krtsp_segments_recover(scratch) == 0u);   /* sealed once */
    char path[128], text[512];
    (void)snprintf(path, sizeof(path), "%s/.%s.kseg", scratch, session.id);
    FILE *index = fopen(path, "r");
    CHECK(index != NULL);
    size_t got = fread(text, 1u, sizeof(text) - 1u, index);
    (void)fclose(index);
    text[got] = '\0';
    char expected[64];
    (void)snprintf(expected, sizeof(expected), "\ndone 1 %lld %lld\n",
                   (long long)(t + 60 * SECOND), (long long)(t + 75 * SECOND));
    CHECK(strstr(text, expected) != NULL);

    /* The record now outlives the file's own clock. */
    char name[KRTSP_SEGMENT_NAME_MAX];
    segment_name(&session, 1, name, sizeof(name));
    CHECK(put(name, 7u, (time_t)(t / SECOND) + 500));
    all = krtsp_segments_list(scratch, &count);
    CHECK(all != NULL && count == 2u && all[1].end_ns == t + 75 * SECOND);
    free(all);

    /* A recorder that died before writing anything leaves no index. */
    krtsp_record_session empty;
    CHECK(krtsp_record_session_begin_at(&empty, scratch, t));
    (void)close(empty.lease);
    (void)close(empty.dir);
    CHECK(krtsp_segments_recover(scratch) == 0u);
    (void)snprintf(path, sizeof(path), "%s/.%s.kseg", scratch, empty.id);
    CHECK(access(path, F_OK) != 0);
    clear_scratch();
    return true;
}

/* Footage from before sessions keeps its time, and is closed once quiet. */
static bool test_old_format_files_are_still_found(void)
{
    const time_t now = time(NULL);
    struct tm parts;
    char old_name[64], fresh_name[64];
    time_t old_start = now - 7200, fresh_start = now - 30;
    krtsp_record_session session;
    size_t count = 0u;
    krtsp_segment *all;

    CHECK(make_scratch());
    (void)localtime_r(&old_start, &parts);
    (void)strftime(old_name, sizeof(old_name), "%Y-%m-%d_%H.%M.%S.mkv", &parts);
    (void)localtime_r(&fresh_start, &parts);
    (void)strftime(fresh_name, sizeof(fresh_name), "%Y-%m-%d_%H.%M.%S.mkv", &parts);
    CHECK(put(old_name, 3u, now - 7100));
    CHECK(put(fresh_name, 4u, 0));
    CHECK(put("notes.txt", 1u, 0));
    CHECK(krtsp_record_session_begin(&session, scratch));
    CHECK(put_segment(&session, 0, 5u, 0));
    krtsp_record_session_poll(&session);

    all = krtsp_segments_list(scratch, &count);
    CHECK(all != NULL && count == 3u);
    CHECK(strcmp(all[0].name, old_name) == 0 && all[0].legacy);
    CHECK(all[0].start == old_start && all[0].finalized);
    CHECK(all[0].end_ns == (int64_t)(now - 7100) * SECOND);
    CHECK(strcmp(all[1].name, fresh_name) == 0 && all[1].legacy);
    CHECK(all[1].start == fresh_start && !all[1].finalized);
    CHECK(!all[2].legacy && !all[2].finalized);
    free(all);
    krtsp_record_session_end(&session);
    CHECK(count_files() == 3u);
    clear_scratch();
    return true;
}

/*
 * Pruning deletes only what its writer has finished, whatever the plan,
 * the clock or the neighbours say: here a clock stepped back an hour, a
 * second writer in the same directory, a plan that wants everything gone
 * and nothing held back as the live edge.
 */
static bool test_prune_spares_every_live_segment(void)
{
    const int64_t t = 1767323045LL * SECOND;
    krtsp_record_session done, before, after;
    krtsp_buffer_plan plan = {true, 0u, 1u, 0u, false};
    size_t count = 0u;
    krtsp_segment *all;

    CHECK(make_scratch());
    CHECK(krtsp_record_session_begin_at(&done, scratch, t - 7200 * SECOND));
    CHECK(put_segment(&done, 0, 10u, 0));
    krtsp_record_session_poll_at(&done, t - 7200 * SECOND);
    krtsp_record_session_end_at(&done, t - 7100 * SECOND);
    CHECK(krtsp_record_session_begin_at(&before, scratch, t));
    CHECK(put_segment(&before, 0, 10u, 0));
    CHECK(put_segment(&before, 1, 10u, 0));
    krtsp_record_session_poll_at(&before, t + 60 * SECOND);
    CHECK(krtsp_record_session_begin_at(&after, scratch, t - 3600 * SECOND));
    CHECK(put_segment(&after, 0, 10u, 0));
    krtsp_record_session_poll_at(&after, t - 3600 * SECOND);

    CHECK(krtsp_segments_prune(scratch, &plan, (time_t)(t / SECOND) + 86400, 0u) == 2u);
    all = krtsp_segments_list(scratch, &count);
    CHECK(all != NULL && count == 2u);
    CHECK(find(all, count, &before, 1) != NULL && find(all, count, &after, 0) != NULL);
    free(all);
    /* The finished session went entirely, index and all. */
    char index[128];
    (void)snprintf(index, sizeof(index), "%s/.%s.kseg", scratch, done.id);
    CHECK(access(index, F_OK) != 0);

    krtsp_record_session_end_at(&before, t + 120 * SECOND);
    krtsp_record_session_end_at(&after, t - 3500 * SECOND);
    CHECK(krtsp_segments_prune(scratch, &plan, (time_t)(t / SECOND) + 86400, 0u) == 2u);
    CHECK(count_files() == 0u);
    clear_scratch();
    return true;
}

/* --------------------------- a real segmenter ---------------------------- */

static long packets(const char *path)
{
    char command[512];
    long count = -1;
    FILE *probe;

    (void)snprintf(command, sizeof(command),
                   "ffprobe -v error -select_streams v:0 -count_packets "
                   "-show_entries stream=nb_read_packets -of csv=p=0 '%s'", path);
    probe = popen(command, "r");
    if (probe == NULL) {
        return -1;
    }
    if (fscanf(probe, "%ld", &count) != 1) {
        count = -1;
    }
    (void)pclose(probe);
    return count;
}

/*
 * The reproduction: eighty packets with a keyframe every ten, cut into
 * one-second segments as fast as ffmpeg can read them, so many rotate
 * inside one wall-clock second.  Then the source restarts it at once.
 * Every packet of both runs must survive, each in a file of its own.
 */
static bool test_fast_rotation_and_restart_keep_every_packet(void)
{
    char input[128], command[512];
    krtsp_source_options options;
    krtsp_source *source = NULL;
    size_t count = 0u;
    krtsp_segment *all;

    if (system("ffmpeg -version >/dev/null 2>&1") != 0 ||
        system("ffprobe -version >/dev/null 2>&1") != 0) {
        (void)printf("skipping: no ffmpeg\n");
        return true;
    }
    CHECK(make_scratch());
    (void)snprintf(input, sizeof(input), "%s.input.mkv", scratch);
    (void)snprintf(command, sizeof(command),
                   "ffmpeg -nostdin -v error -y -f lavfi -i testsrc2=s=64x48:r=10:d=8 "
                   "-c:v mpeg4 -g 10 -sc_threshold 0 -threads 1 '%s'", input);
    CHECK(system(command) == 0);
    CHECK(packets(input) == 80);

    krtsp_source_options_init(&options);
    options.roles = KRTSP_ROLE_RECORD;
    options.record_dir = scratch;
    options.segment_seconds = 1;
    options.realtime = false;
    options.grace_ms = 60000;
    options.backoff_min_ms = 10;
    options.backoff_max_ms = 10;
    options.max_consecutive_failures = 2;
    CHECK(krtsp_source_start(&source, input, &options));
    for (int i = 0; i < 200 && krtsp_source_status(source) != KRTSP_FAILED; i++) {
        usleep(50000);
    }
    CHECK(krtsp_source_status(source) == KRTSP_FAILED);
    krtsp_source_stop(source);
    (void)unlink(input);

    all = krtsp_segments_list(scratch, &count);
    CHECK(all != NULL && count >= 16u);
    long first_total = 0, second_total = 0;
    char first[KRTSP_SESSION_ID_LENGTH + 1] = "";
    size_t sessions = 0u;
    for (size_t i = 0u; i < count; i++) {
        char session[KRTSP_SESSION_ID_LENGTH + 1], path[256];
        long number;

        CHECK(all[i].finalized && !all[i].legacy);
        CHECK(all[i].end_ns >= all[i].start_ns);
        CHECK(krtsp_segment_name_parse(all[i].name, session, sizeof(session),
                                       &number));
        if (first[0] == '\0') {
            (void)snprintf(first, sizeof(first), "%s", session);
            sessions = 1u;
        } else if (strcmp(first, session) != 0 && sessions == 1u) {
            sessions = 2u;
        }
        (void)snprintf(path, sizeof(path), "%s/%s", scratch, all[i].name);
        long n = packets(path);
        CHECK(n > 0);
        if (strcmp(first, session) == 0) {
            first_total += n;
        } else {
            second_total += n;
        }
    }
    free(all);
    CHECK(sessions == 2u);
    CHECK(first_total == 80 && second_total == 80);
    clear_scratch();
    return true;
}

int main(void)
{
    static const test_case tests[] = {
        {"session names are numbered, not stamped",
         test_session_names_are_numbered_not_stamped},
        {"same-clock sessions never share names",
         test_same_clock_sessions_never_share_names},
        {"index records wall time", test_index_records_wall_time},
        {"clock rollback keeps the live segment",
         test_clock_rollback_keeps_the_live_segment},
        {"two writers each keep their live segment",
         test_two_writers_each_keep_their_live_segment},
        {"crash recovery", test_crash_recovery},
        {"old-format files are still found",
         test_old_format_files_are_still_found},
        {"prune spares every live segment",
         test_prune_spares_every_live_segment},
        {"fast rotation and restart keep every packet",
         test_fast_rotation_and_restart_keep_every_packet},
    };
    size_t passed = 0u;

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
