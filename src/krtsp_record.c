/*
 * Segment identity and state, shared by the writer and every reader.
 *
 * ffmpeg's segment muxer names a file either by the wall clock when it
 * opens it or by a counter, never both.  Clock names collide: two
 * rotations inside one second, a reconnect, or a clock stepped back all
 * reuse a name, and the muxer truncates whatever had it.  So each spawn
 * of the recorder is a session with a name nothing else can hold, and its
 * segments are numbered within it:
 *
 *     <session>-000000.mkv, <session>-000001.mkv, ...
 *     .<session>.kseg                    the session's index and lease
 *
 * The session name is allocated by hard-linking a locked file into place,
 * which fails rather than replaces when the name is taken, so two writers
 * in one directory, or one restarted at the same clock reading, cannot
 * share it.
 *
 * The index is an append-only text file, one record per line, each line
 * written whole and synced before the next:
 *
 *     kilix-segments 1 <session>
 *     open <n> <start-ns>
 *     done <n> <start-ns> <end-ns>
 *
 * It carries what the name no longer can: the wall-clock time each
 * segment began and ended.  A torn last line is ignored.
 *
 * Whether a segment is finished is not a guess from names or times.  The
 * index file is flock()ed for the whole life of the session, and the lock
 * is shared with the ffmpeg child, so it is held while either lives.  A
 * session whose lock can be taken is over, and all of its segments are
 * closed.  In a live session, one ffmpeg writes the segments in order and
 * closes each before it opens the next, so every segment below the
 * highest number is closed too.  Only the highest-numbered segment of a
 * live session is ever active.
 *
 * Files named by the old pattern, %Y-%m-%d_%H.%M.%S.mkv, are still read:
 * their start comes from the name, as before, and they count as closed
 * once nothing has written to them for KRTSP_SEGMENT_QUIET_SECONDS.
 */

#define _GNU_SOURCE

#include "kilix_rtsp.h"
#include "krtsp_segments_internal.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define INDEX_MAGIC "kilix-segments 1"
#define LEGACY_FORMAT "%Y-%m-%d_%H.%M.%S"
#define NS_PER_SECOND 1000000000LL

/* ------------------------------- names ---------------------------------- */

static bool all_digits(const char *text, size_t length)
{
    for (size_t i = 0u; i < length; i++) {
        if (!isdigit((unsigned char)text[i])) {
            return false;
        }
    }
    return true;
}

static bool all_hex(const char *text, size_t length)
{
    for (size_t i = 0u; i < length; i++) {
        if (!isxdigit((unsigned char)text[i]) ||
            isupper((unsigned char)text[i])) {
            return false;
        }
    }
    return true;
}

/* YYYYmmddTHHMMSSZ-xxxxxxxx */
static bool session_name(const char *text, size_t length)
{
    return length == KRTSP_SESSION_ID_LENGTH && all_digits(text, 8u) &&
           text[8] == 'T' && all_digits(text + 9, 6u) && text[15] == 'Z' &&
           text[16] == '-' && all_hex(text + 17, 8u);
}

bool krtsp_segment_name_parse(const char *name, char *session,
                              size_t session_size, long *number)
{
    size_t length;
    const char *digits;
    size_t count;
    char *end = NULL;
    long value;

    if (name == NULL) {
        return false;
    }
    length = strlen(name);
    if (length < KRTSP_SESSION_ID_LENGTH + 1u + 6u + 4u ||
        strcmp(name + length - 4u, ".mkv") != 0 ||
        !session_name(name, KRTSP_SESSION_ID_LENGTH) ||
        name[KRTSP_SESSION_ID_LENGTH] != '-') {
        return false;
    }
    digits = name + KRTSP_SESSION_ID_LENGTH + 1u;
    count = length - 4u - (KRTSP_SESSION_ID_LENGTH + 1u);
    if (count < 6u || count > 9u || !all_digits(digits, count)) {
        return false;
    }
    errno = 0;
    value = strtol(digits, &end, 10);
    if (errno != 0 || end != digits + count || value < 0) {
        return false;
    }
    if (session != NULL) {
        if (session_size <= KRTSP_SESSION_ID_LENGTH) {
            return false;
        }
        memcpy(session, name, KRTSP_SESSION_ID_LENGTH);
        session[KRTSP_SESSION_ID_LENGTH] = '\0';
    }
    if (number != NULL) {
        *number = value;
    }
    return true;
}

/* ".<session>.kseg" -> session */
static bool index_name(const char *name, char *session)
{
    size_t length = strlen(name);

    if (length != KRTSP_SESSION_ID_LENGTH + 6u || name[0] != '.' ||
        strcmp(name + 1u + KRTSP_SESSION_ID_LENGTH, ".kseg") != 0 ||
        !session_name(name + 1, KRTSP_SESSION_ID_LENGTH)) {
        return false;
    }
    memcpy(session, name + 1, KRTSP_SESSION_ID_LENGTH);
    session[KRTSP_SESSION_ID_LENGTH] = '\0';
    return true;
}

bool krtsp_segment_legacy_start(const char *name, time_t *start)
{
    struct tm parts;
    const char *rest;

    if (name == NULL || start == NULL) {
        return false;
    }
    (void)memset(&parts, 0, sizeof(parts));
    rest = strptime(name, LEGACY_FORMAT, &parts);
    if (rest == NULL || strcmp(rest, ".mkv") != 0) {
        return false;
    }
    /* Written in local time by strftime; let the C library decide
     * whether daylight saving applied then. */
    parts.tm_isdst = -1;
    *start = mktime(&parts);
    return *start != (time_t)-1;
}

bool krtsp_segment_file_is_bookkeeping(const char *name)
{
    char session[KRTSP_SESSION_ID_LENGTH + 1u];
    size_t length;

    if (name == NULL) {
        return false;
    }
    if (index_name(name, session)) {
        return true;
    }
    /* A session's index while it is being created: .<session>.kseg.<pid>.tmp */
    length = strlen(name);
    return length > KRTSP_SESSION_ID_LENGTH + 6u + 4u && name[0] == '.' &&
           session_name(name + 1, KRTSP_SESSION_ID_LENGTH) &&
           strncmp(name + 1u + KRTSP_SESSION_ID_LENGTH, ".kseg.", 6u) == 0 &&
           strcmp(name + length - 4u, ".tmp") == 0;
}

/* ------------------------------- clocks --------------------------------- */

int64_t krtsp_wall_ns(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_REALTIME, &now) != 0) {
        return (int64_t)time(NULL) * NS_PER_SECOND;
    }
    return (int64_t)now.tv_sec * NS_PER_SECOND + (int64_t)now.tv_nsec;
}

static int64_t timespec_ns(struct timespec value)
{
    return (int64_t)value.tv_sec * NS_PER_SECOND + (int64_t)value.tv_nsec;
}

/* When a file was created, where the filesystem records it. */
static bool birth_ns(int dir, const char *name, int64_t *out)
{
#if defined(__linux__) && defined(STATX_BTIME)
    struct statx info;

    if (statx(dir, name, AT_SYMLINK_NOFOLLOW, STATX_BTIME, &info) == 0 &&
        (info.stx_mask & STATX_BTIME) != 0u && info.stx_btime.tv_sec > 0) {
        *out = (int64_t)info.stx_btime.tv_sec * NS_PER_SECOND +
               (int64_t)info.stx_btime.tv_nsec;
        return true;
    }
#else
    (void)dir;
    (void)name;
    (void)out;
#endif
    return false;
}

/* -------------------------------- index --------------------------------- */

static bool append_line(int fd, const char *line)
{
    size_t length = strlen(line);
    size_t done = 0u;

    while (done < length) {
        ssize_t wrote = write(fd, line + done, length - done);

        if (wrote < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        done += (size_t)wrote;
    }
    return fdatasync(fd) == 0 || errno == EINVAL;
}

static bool append_open(int fd, long number, int64_t start)
{
    char line[96];

    (void)snprintf(line, sizeof(line), "open %ld %lld\n", number,
                   (long long)start);
    return append_line(fd, line);
}

static bool append_done(int fd, long number, int64_t start, int64_t end)
{
    char line[128];

    (void)snprintf(line, sizeof(line), "done %ld %lld %lld\n", number,
                   (long long)start, (long long)end);
    return append_line(fd, line);
}

typedef struct index_record {
    long number;
    int64_t start;
    int64_t end;
    bool done;
} index_record;

typedef struct index_state {
    char session[KRTSP_SESSION_ID_LENGTH + 1u];
    bool live;
    bool valid;
    index_record *records;
    size_t count;
    size_t capacity;
    long highest;          /* highest segment number on disk, -1 if none */
} index_state;

static index_record *record_for(index_state *state, long number, bool create)
{
    for (size_t i = 0u; i < state->count; i++) {
        if (state->records[i].number == number) {
            return &state->records[i];
        }
    }
    if (!create) {
        return NULL;
    }
    if (state->count == state->capacity) {
        size_t bigger = state->capacity == 0u ? 16u : state->capacity * 2u;
        index_record *grown = realloc(state->records, bigger * sizeof(*grown));

        if (grown == NULL) {
            return NULL;
        }
        state->records = grown;
        state->capacity = bigger;
    }
    state->records[state->count] = (index_record){number, 0, 0, false};
    return &state->records[state->count++];
}

/* Read every complete record.  A torn last line - the writer died inside
 * write() - is simply not a record. */
static bool parse_index(int fd, index_state *state)
{
    FILE *stream;
    char line[256];
    bool first = true;
    int copy = dup(fd);

    if (copy < 0) {
        return false;
    }
    stream = fdopen(copy, "r");
    if (stream == NULL) {
        (void)close(copy);
        return false;
    }
    rewind(stream);
    while (fgets(line, sizeof(line), stream) != NULL) {
        size_t length = strlen(line);
        long number;
        long long start, end;
        char tail;

        if (length == 0u || line[length - 1u] != '\n') {
            break;
        }
        if (first) {
            char expected[64];

            (void)snprintf(expected, sizeof(expected), "%s %s\n", INDEX_MAGIC,
                           state->session);
            first = false;
            if (strcmp(line, expected) != 0) {
                (void)fclose(stream);
                return false;
            }
            continue;
        }
        if (sscanf(line, "done %ld %lld %lld%c", &number, &start, &end,
                   &tail) == 4 && tail == '\n' && number >= 0) {
            index_record *record = record_for(state, number, true);

            if (record != NULL) {
                record->start = (int64_t)start;
                record->end = (int64_t)end;
                record->done = true;
            }
        } else if (sscanf(line, "open %ld %lld%c", &number, &start, &tail) == 3 &&
                   tail == '\n' && number >= 0) {
            index_record *record = record_for(state, number, true);

            if (record != NULL && !record->done) {
                record->start = (int64_t)start;
            }
        }
    }
    (void)fclose(stream);
    return !first;
}

/* ------------------------------- writer --------------------------------- */

static uint32_t session_salt(void)
{
    uint32_t salt = 0u;

    if (getentropy(&salt, sizeof(salt)) != 0) {
        salt = (uint32_t)krtsp_wall_ns() ^ ((uint32_t)getpid() << 16);
    }
    return salt;
}

static void make_session_id(char *out, int64_t now_ns)
{
    time_t seconds = (time_t)(now_ns / NS_PER_SECOND);
    struct tm parts;

    if (gmtime_r(&seconds, &parts) == NULL ||
        strftime(out, KRTSP_SESSION_ID_LENGTH + 1u, "%Y%m%dT%H%M%SZ",
                 &parts) != 16u) {
        (void)snprintf(out, KRTSP_SESSION_ID_LENGTH + 1u, "19700101T000000Z");
    }
    (void)snprintf(out + 16, KRTSP_SESSION_ID_LENGTH + 1u - 16u, "-%08x",
                   (unsigned)session_salt());
}

static void session_reset(krtsp_record_session *session)
{
    (void)memset(session, 0, sizeof(*session));
    session->lease = -1;
    session->dir = -1;
}

void krtsp_record_session_init(krtsp_record_session *session)
{
    if (session != NULL) {
        session_reset(session);
    }
}

bool krtsp_record_session_begin_at(krtsp_record_session *session,
                                   const char *directory, int64_t now_ns)
{
    if (session == NULL || directory == NULL || directory[0] == '\0') {
        return false;
    }
    session_reset(session);
    session->dir = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (session->dir < 0) {
        return false;
    }
    /* Seal what a crashed predecessor left before starting anew. */
    (void)krtsp_segments_recover(directory);
    for (int attempt = 0; attempt < 32; attempt++) {
        char temporary[KRTSP_SESSION_ID_LENGTH + 48];
        char final[KRTSP_SESSION_ID_LENGTH + 8];
        char header[64];
        int fd;
        int linked;

        make_session_id(session->id, now_ns);
        (void)snprintf(final, sizeof(final), ".%s.kseg", session->id);
        (void)snprintf(temporary, sizeof(temporary), ".%s.kseg.%ld.tmp",
                       session->id, (long)getpid());
        fd = openat(session->dir, temporary,
                    O_WRONLY | O_CREAT | O_EXCL | O_APPEND | O_CLOEXEC, 0644);
        if (fd < 0) {
            if (errno == EEXIST) {
                continue;
            }
            break;
        }
        (void)snprintf(header, sizeof(header), "%s %s\n", INDEX_MAGIC,
                       session->id);
        /* Locked before it has its real name, so no reader ever sees the
         * session unlocked while it lives. */
        if (flock(fd, LOCK_EX | LOCK_NB) != 0 || !append_line(fd, header)) {
            (void)close(fd);
            (void)unlinkat(session->dir, temporary, 0);
            break;
        }
        linked = linkat(session->dir, temporary, session->dir, final, 0);
        if (linked != 0 && errno != EEXIST) {
            /* A filesystem without hard links: claim the name directly.
             * O_EXCL still refuses a name that is taken. */
            int direct = openat(session->dir, final,
                                O_WRONLY | O_CREAT | O_EXCL | O_APPEND |
                                    O_CLOEXEC, 0644);

            if (direct >= 0 &&
                (flock(direct, LOCK_EX | LOCK_NB) != 0 ||
                 !append_line(direct, header))) {
                (void)close(direct);
                (void)unlinkat(session->dir, final, 0);
                direct = -1;
            }
            (void)close(fd);
            (void)unlinkat(session->dir, temporary, 0);
            if (direct < 0) {
                if (errno == EEXIST) {
                    continue;
                }
                break;
            }
            fd = direct;
            linked = 0;
        } else {
            (void)unlinkat(session->dir, temporary, 0);
        }
        if (linked != 0) {
            (void)close(fd);
            continue;   /* the name is taken: another session has it */
        }
        (void)fsync(session->dir);
        if (fd <= 3) {
            /* The child gets fixed descriptors up to 3 (the timestamp
             * pipe); the lease must not be one of them, or the child's
             * copy is replaced.  The lock belongs to the open file, so
             * the duplicate holds it. */
            int moved = fcntl(fd, F_DUPFD_CLOEXEC, 4);

            if (moved >= 0) {
                (void)close(fd);
                fd = moved;
            }
        }
        session->lease = fd;
        session->next = 0;
        return true;
    }
    (void)close(session->dir);
    session_reset(session);
    return false;
}

bool krtsp_record_session_begin(krtsp_record_session *session,
                                const char *directory)
{
    return krtsp_record_session_begin_at(session, directory, krtsp_wall_ns());
}

bool krtsp_record_session_active(const krtsp_record_session *session)
{
    return session != NULL && session->lease >= 0;
}

static void segment_file_name(const krtsp_record_session *session, long number,
                              char *out, size_t size)
{
    (void)snprintf(out, size, "%s-%06ld.mkv", session->id, number);
}

static void session_poll(krtsp_record_session *session, int64_t now_ns,
                         bool birth)
{
    if (!krtsp_record_session_active(session)) {
        return;
    }
    for (;;) {
        char name[KRTSP_SEGMENT_NAME_MAX];
        struct stat info;
        int64_t start;

        segment_file_name(session, session->next, name, sizeof(name));
        if (fstatat(session->dir, name, &info, AT_SYMLINK_NOFOLLOW) != 0) {
            return;
        }
        /* The file's creation is when the muxer opened it; without that,
         * when it was first seen, within a poll interval. */
        if (!birth || !birth_ns(session->dir, name, &start)) {
            start = now_ns;
        }
        if (session->next > 0) {
            /* The muxer closed the previous segment before it opened
             * this one: it ended where this began. */
            if (!append_done(session->lease, session->next - 1,
                             session->open_start, start)) {
                return;
            }
        }
        if (!append_open(session->lease, session->next, start)) {
            return;
        }
        session->open_start = start;
        session->next++;
    }
}

void krtsp_record_session_poll_at(krtsp_record_session *session, int64_t now_ns)
{
    session_poll(session, now_ns, false);
}

void krtsp_record_session_poll(krtsp_record_session *session)
{
    session_poll(session, krtsp_wall_ns(), true);
}

static void session_end(krtsp_record_session *session, int64_t now_ns,
                        bool birth)
{
    if (!krtsp_record_session_active(session)) {
        return;
    }
    session_poll(session, now_ns, birth);
    if (session->next > 0) {
        char name[KRTSP_SEGMENT_NAME_MAX];
        struct stat info;
        int64_t end = now_ns;

        segment_file_name(session, session->next - 1, name, sizeof(name));
        if (fstatat(session->dir, name, &info, AT_SYMLINK_NOFOLLOW) == 0) {
            end = timespec_ns(info.st_mtim);
        }
        if (end < session->open_start) {
            end = session->open_start;
        }
        (void)append_done(session->lease, session->next - 1,
                          session->open_start, end);
    } else {
        /* Nothing recorded: leave nothing behind.  Still locked, and
         * the child is gone, so no segment can appear after this. */
        char index[KRTSP_SESSION_ID_LENGTH + 8];

        (void)snprintf(index, sizeof(index), ".%s.kseg", session->id);
        (void)unlinkat(session->dir, index, 0);
    }
    (void)close(session->lease);
    (void)close(session->dir);
    /* The name stays readable; only the lease and directory go. */
    session->lease = -1;
    session->dir = -1;
}

void krtsp_record_session_end_at(krtsp_record_session *session, int64_t now_ns)
{
    session_end(session, now_ns, false);
}

void krtsp_record_session_end(krtsp_record_session *session)
{
    session_end(session, krtsp_wall_ns(), true);
}

/* ------------------------------- readers -------------------------------- */

typedef struct scan_file {
    char name[KRTSP_SEGMENT_NAME_MAX];
    char session[KRTSP_SESSION_ID_LENGTH + 1u];
    long number;
    bool legacy;
    time_t legacy_start;
    struct stat info;
} scan_file;

typedef struct scan_set {
    scan_file *files;
    size_t count, capacity;
    index_state *sessions;
    size_t session_count, session_capacity;
} scan_set;

static void scan_free(scan_set *set)
{
    for (size_t i = 0u; i < set->session_count; i++) {
        free(set->sessions[i].records);
    }
    free(set->sessions);
    free(set->files);
    (void)memset(set, 0, sizeof(*set));
}

static index_state *session_for(scan_set *set, const char *id, bool create)
{
    for (size_t i = 0u; i < set->session_count; i++) {
        if (strcmp(set->sessions[i].session, id) == 0) {
            return &set->sessions[i];
        }
    }
    if (!create) {
        return NULL;
    }
    if (set->session_count == set->session_capacity) {
        size_t bigger = set->session_capacity ? set->session_capacity * 2u : 8u;
        index_state *grown = realloc(set->sessions, bigger * sizeof(*grown));

        if (grown == NULL) {
            return NULL;
        }
        set->sessions = grown;
        set->session_capacity = bigger;
    }
    index_state *state = &set->sessions[set->session_count++];
    (void)memset(state, 0, sizeof(*state));
    (void)snprintf(state->session, sizeof(state->session), "%s", id);
    state->highest = -1;
    return state;
}

static bool push_file(scan_set *set, const scan_file *file)
{
    if (set->count == set->capacity) {
        size_t bigger = set->capacity ? set->capacity * 2u : 64u;
        scan_file *grown = realloc(set->files, bigger * sizeof(*grown));

        if (grown == NULL) {
            return false;
        }
        set->files = grown;
        set->capacity = bigger;
    }
    set->files[set->count++] = *file;
    return true;
}

/* Live, dead, or no index at all; and what the index says. */
static void load_session(int dir, index_state *state, bool exclusive, int *keep)
{
    char name[KRTSP_SESSION_ID_LENGTH + 8];
    int fd;

    (void)snprintf(name, sizeof(name), ".%s.kseg", state->session);
    fd = openat(dir, name, (exclusive ? O_RDWR | O_APPEND : O_RDONLY) |
                               O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        return;
    }
    if (flock(fd, (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB) == 0) {
        state->live = false;
    } else {
        state->live = true;
    }
    state->valid = parse_index(fd, state);
    if (keep != NULL && !state->live && state->valid) {
        *keep = fd;   /* still locked: the caller writes and closes */
        return;
    }
    (void)close(fd);
}

/* One pass over an open directory; the handle stays the caller's. */
static bool scan_handle(DIR *handle, scan_set *set, bool exclusive_sessions)
{
    const int dir = dirfd(handle);
    struct dirent *entry;

    rewinddir(handle);
    for (;;) {
        scan_file file;
        char session[KRTSP_SESSION_ID_LENGTH + 1u];

        errno = 0;
        entry = readdir(handle);
        if (entry == NULL) {
            if (errno != 0) {
                return false;
            }
            break;
        }
        (void)memset(&file, 0, sizeof(file));
        if (index_name(entry->d_name, session)) {
            if (session_for(set, session, true) == NULL) {
                return false;
            }
            continue;
        }
        if (strlen(entry->d_name) >= sizeof(file.name)) {
            continue;
        }
        if (krtsp_segment_name_parse(entry->d_name, file.session,
                                     sizeof(file.session), &file.number)) {
            file.legacy = false;
        } else if (krtsp_segment_legacy_start(entry->d_name, &file.legacy_start)) {
            file.legacy = true;
        } else {
            continue;
        }
        if (fstatat(dirfd(handle), entry->d_name, &file.info,
                    AT_SYMLINK_NOFOLLOW) != 0 ||
            !S_ISREG(file.info.st_mode)) {
            continue;
        }
        (void)snprintf(file.name, sizeof(file.name), "%s", entry->d_name);
        if (!push_file(set, &file)) {
            return false;
        }
    }
    for (size_t i = 0u; i < set->count; i++) {
        index_state *state;

        if (set->files[i].legacy) {
            continue;
        }
        state = session_for(set, set->files[i].session, false);
        if (state != NULL && set->files[i].number > state->highest) {
            state->highest = set->files[i].number;
        }
    }
    if (!exclusive_sessions) {
        for (size_t i = 0u; i < set->session_count; i++) {
            load_session(dir, &set->sessions[i], false, NULL);
        }
    }
    return true;
}

static bool scan_directory(int dir, scan_set *set, bool exclusive_sessions)
{
    int copy = dup(dir);
    DIR *handle;
    bool ok;

    if (copy < 0) {
        return false;
    }
    handle = fdopendir(copy);
    if (handle == NULL) {
        (void)close(copy);
        return false;
    }
    ok = scan_handle(handle, set, exclusive_sessions);
    (void)closedir(handle);
    return ok;
}

static bool quiet(const struct stat *info, int64_t now_ns)
{
    int64_t modified = timespec_ns(info->st_mtim);

    /* A modification time in the future - the clock went back - is not
     * evidence of anything having stopped. */
    return modified <= now_ns &&
           now_ns - modified >= (int64_t)KRTSP_SEGMENT_QUIET_SECONDS * NS_PER_SECOND;
}

static int compare_segments(const void *left, const void *right)
{
    const krtsp_segment *a = left;
    const krtsp_segment *b = right;

    if (a->start_ns != b->start_ns) {
        return a->start_ns < b->start_ns ? -1 : 1;
    }
    return strcmp(a->name, b->name);
}

static const index_record *previous_record(const index_state *state, long number)
{
    const index_record *best = NULL;

    for (size_t i = 0u; state != NULL && i < state->count; i++) {
        const index_record *record = &state->records[i];

        if (record->number < number && record->done &&
            (best == NULL || record->number > best->number)) {
            best = record;
        }
    }
    return best;
}

static void describe(int dir, scan_set *set, const scan_file *file,
                     int64_t now_ns, krtsp_segment *out)
{
    const int64_t modified = timespec_ns(file->info.st_mtim);
    index_state *state = NULL;
    const index_record *record = NULL;

    (void)memset(out, 0, sizeof(*out));
    (void)snprintf(out->name, sizeof(out->name), "%s", file->name);
    out->bytes = (uint64_t)file->info.st_size;
    out->legacy = file->legacy;
    if (file->legacy) {
        out->start_ns = (int64_t)file->legacy_start * NS_PER_SECOND;
        out->end_ns = modified;
        out->finalized = quiet(&file->info, now_ns);
    } else {
        state = session_for(set, file->session, false);
        if (state != NULL && state->valid) {
            record = record_for(state, file->number, false);
        }
        if (state == NULL || !state->valid) {
            /* No index: nothing vouches for this file but its silence. */
            out->finalized = quiet(&file->info, now_ns);
        } else if (!state->live) {
            out->finalized = true;
        } else {
            out->finalized = (record != NULL && record->done) ||
                             file->number < state->highest;
        }
        if (record != NULL && (record->done || record->start != 0)) {
            out->start_ns = record->start;
        } else if (!birth_ns(dir, file->name, &out->start_ns)) {
            const index_record *before = previous_record(state, file->number);

            out->start_ns = before != NULL ? before->end : modified;
        }
        if (record != NULL && record->done) {
            out->end_ns = record->end;
        } else {
            out->end_ns = modified;
        }
    }
    if (out->end_ns < out->start_ns) {
        out->end_ns = out->start_ns;
    }
    out->start = (time_t)(out->start_ns / NS_PER_SECOND);
}

static krtsp_segment *list_at(int dir, DIR *handle, size_t *count, int64_t now_ns)
{
    scan_set set;
    krtsp_segment *all;

    (void)memset(&set, 0, sizeof(set));
    *count = SIZE_MAX;
    if (!(handle != NULL ? scan_handle(handle, &set, false)
                         : scan_directory(dir, &set, false))) {
        scan_free(&set);
        return NULL;
    }
    all = malloc((set.count ? set.count : 1u) * sizeof(*all));
    if (all == NULL) {
        scan_free(&set);
        return NULL;
    }
    for (size_t i = 0u; i < set.count; i++) {
        describe(dir, &set, &set.files[i], now_ns, &all[i]);
    }
    if (set.count > 1u) {
        qsort(all, set.count, sizeof(*all), compare_segments);
    }
    *count = set.count;
    scan_free(&set);
    return all;
}

krtsp_segment *krtsp_segments_list_fd(int dir, size_t *count)
{
    size_t ignored;

    if (count == NULL) {
        count = &ignored;
    }
    *count = SIZE_MAX;
    if (dir < 0) {
        return NULL;
    }
    return list_at(dir, NULL, count, krtsp_wall_ns());
}

krtsp_segment *krtsp_segments_list_dir(DIR *handle, size_t *count)
{
    size_t ignored;

    if (count == NULL) {
        count = &ignored;
    }
    *count = SIZE_MAX;
    if (handle == NULL) {
        return NULL;
    }
    return list_at(dirfd(handle), handle, count, krtsp_wall_ns());
}

krtsp_segment *krtsp_segments_list(const char *directory, size_t *count)
{
    size_t ignored;
    krtsp_segment *all;
    int dir;

    if (count == NULL) {
        count = &ignored;
    }
    *count = SIZE_MAX;
    if (directory == NULL || directory[0] == '\0') {
        return NULL;
    }
    dir = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) {
        if (errno == ENOENT) {
            *count = 0u;
            return calloc(1u, sizeof(krtsp_segment));
        }
        return NULL;
    }
    all = list_at(dir, NULL, count, krtsp_wall_ns());
    (void)close(dir);
    return all;
}

/*
 * Seal the sessions whose writer is gone: record, durably, the start and
 * end of every segment the index does not already close.  Exclusive lock
 * while doing it, so a writer can never be sealed under itself, and two
 * recoveries cannot interleave their lines.
 */
size_t krtsp_segments_recover(const char *directory)
{
    scan_set set;
    size_t sealed = 0u;
    int dir;

    if (directory == NULL || directory[0] == '\0') {
        return 0u;
    }
    dir = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) {
        return 0u;
    }
    (void)memset(&set, 0, sizeof(set));
    if (!scan_directory(dir, &set, true)) {
        scan_free(&set);
        (void)close(dir);
        return 0u;
    }
    for (size_t s = 0u; s < set.session_count; s++) {
        index_state *state = &set.sessions[s];
        int fd = -1;
        int64_t previous_end = 0;

        load_session(dir, state, true, &fd);
        if (fd < 0) {
            continue;
        }
        if (state->highest < 0) {
            /* A finished session with no footage left: nothing to index. */
            char index[KRTSP_SESSION_ID_LENGTH + 8];

            (void)snprintf(index, sizeof(index), ".%s.kseg", state->session);
            (void)unlinkat(dir, index, 0);
            (void)close(fd);
            continue;
        }
        {
            /* A writer that died inside write() left half a line; end it,
             * or the next record would be glued to it and lost. */
            struct stat info;
            char last = '\n';

            if (fstat(fd, &info) == 0 && info.st_size > 0 &&
                pread(fd, &last, 1u, info.st_size - 1) == 1 && last != '\n') {
                (void)append_line(fd, "\n");
            }
        }
        for (long number = 0; number <= state->highest; number++) {
            const scan_file *file = NULL;
            index_record *record;
            int64_t start, end;

            for (size_t f = 0u; f < set.count; f++) {
                if (!set.files[f].legacy && set.files[f].number == number &&
                    strcmp(set.files[f].session, state->session) == 0) {
                    file = &set.files[f];
                    break;
                }
            }
            record = record_for(state, number, false);
            if (record != NULL && record->done) {
                previous_end = record->end;
                continue;
            }
            if (file == NULL) {
                continue;
            }
            end = timespec_ns(file->info.st_mtim);
            if (record != NULL && record->start != 0) {
                start = record->start;
            } else if (!birth_ns(dir, file->name, &start)) {
                start = previous_end != 0 ? previous_end : end;
            }
            if (end < start) {
                end = start;
            }
            if (append_done(fd, number, start, end)) {
                sealed++;
            }
            previous_end = end;
        }
        (void)close(fd);
    }
    scan_free(&set);
    (void)close(dir);
    return sealed;
}

bool krtsp_segments_remove(const char *directory, const krtsp_segment *segment)
{
    int dir;
    bool ok;

    if (directory == NULL || segment == NULL || !segment->finalized ||
        segment->name[0] == '\0' || strchr(segment->name, '/') != NULL) {
        errno = EINVAL;
        return false;
    }
    dir = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) {
        return false;
    }
    ok = krtsp_segments_remove_fd(dir, segment);
    {
        int saved = errno;

        (void)close(dir);
        errno = saved;
    }
    return ok;
}

bool krtsp_segments_remove_fd(int dir, const krtsp_segment *segment)
{
    char session[KRTSP_SESSION_ID_LENGTH + 1u];
    char index[KRTSP_SESSION_ID_LENGTH + 8];
    long number;
    int fd;

    if (dir < 0 || segment == NULL || !segment->finalized ||
        segment->name[0] == '\0' || strchr(segment->name, '/') != NULL) {
        errno = EINVAL;
        return false;
    }
    if (unlinkat(dir, segment->name, 0) != 0) {
        return false;
    }
    if (!krtsp_segment_name_parse(segment->name, session, sizeof(session),
                                  &number)) {
        return true;
    }
    /* The session's last segment gone and its writer gone: so is its
     * index.  Exclusive lock first, so a live writer's index is never
     * removed, and a fresh scan under it, so a segment that is still
     * there keeps its times. */
    (void)snprintf(index, sizeof(index), ".%s.kseg", session);
    fd = openat(dir, index, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        return true;
    }
    if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
        int copy = dup(dir);
        DIR *handle = copy >= 0 ? fdopendir(copy) : NULL;
        struct dirent *entry;
        bool remaining = handle == NULL;

        if (handle == NULL && copy >= 0) {
            (void)close(copy);
        }
        while (handle != NULL && !remaining && (entry = readdir(handle)) != NULL) {
            char other[KRTSP_SESSION_ID_LENGTH + 1u];

            remaining = krtsp_segment_name_parse(entry->d_name, other,
                                                 sizeof(other), NULL) &&
                        strcmp(other, session) == 0;
        }
        if (handle != NULL) {
            (void)closedir(handle);
        }
        if (!remaining) {
            (void)unlinkat(dir, index, 0);
        }
    }
    (void)close(fd);
    return true;
}
