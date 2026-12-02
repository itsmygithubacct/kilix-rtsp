/*
 * The history buffer: sizing, the segment set, and where it lives.
 *
 * Everything here is arithmetic over numbers and file names, with the disk
 * as the only outside input, so the parts that decide how much a viewer may
 * take from a machine are testable without a camera.
 */

/* strptime() is XSI, not POSIX.1-2008 base: the segment names are parsed
 * with the same format the recorder wrote them with. */
#define _XOPEN_SOURCE 700

#include "kilix_rtsp.h"
#include "krtsp_segments_internal.h"

#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#define KIB ((uint64_t)1024u)
#define MIB (KIB * 1024u)
#define GIB (MIB * 1024u)

/* The default is a tenth of what is free, but never less than this (a
 * buffer smaller than a few segments is not a history) or more than that
 * (a day of one camera is not what somebody who typed nothing wanted). */
#define AUTO_FLOOR (256u * MIB)
#define AUTO_CEILING (8u * GIB)
/* Below this there is no point starting: a couple of segments at most. */
#define USEFUL_MINIMUM (64u * MIB)
#define RESERVE_FLOOR (2u * GIB)

/* The recorder's default pattern; see krtsp_args.c. */
#define SEGMENT_FORMAT "%Y-%m-%d_%H.%M.%S.mkv"

/* ------------------------------ parsing --------------------------------- */

static bool multiply_checked(double value, uint64_t unit, uint64_t *out)
{
    double product = value * (double)unit;

    if (!(product >= 0.0) || product >= 1.8e19) {
        return false;
    }
    *out = (uint64_t)product;
    if (product > 0.0 && *out == 0u) *out = 1u;
    return true;
}

bool krtsp_buffer_parse(const char *text, krtsp_buffer_spec *out)
{
    char *end = NULL;
    double value;
    char unit[8];
    size_t length = 0u;

    if (text == NULL || out == NULL) {
        return false;
    }
    out->kind = KRTSP_BUFFER_AUTO;
    out->amount = 0u;

    if (strcmp(text, "auto") == 0 || strcmp(text, "") == 0) {
        return true;
    }
    if (strcmp(text, "off") == 0 || strcmp(text, "none") == 0 ||
        strcmp(text, "0") == 0) {
        out->kind = KRTSP_BUFFER_OFF;
        return true;
    }

    errno = 0;
    value = strtod(text, &end);
    if (end == text || errno != 0 || !(value > 0.0) || value > 1e15) {
        return false;
    }
    while (*end == ' ') {
        ++end;
    }
    while (end[length] != '\0' && length < sizeof(unit) - 1u) {
        unit[length] = (char)tolower((unsigned char)end[length]);
        ++length;
    }
    unit[length] = '\0';
    if (end[length] != '\0' || length == 0u) {
        return false;   /* a bare number carries no meaning */
    }

    if (strcmp(unit, "k") == 0 || strcmp(unit, "kb") == 0 ||
        strcmp(unit, "kib") == 0) {
        out->kind = KRTSP_BUFFER_BYTES;
        return multiply_checked(value, KIB, &out->amount);
    }
    if (strcmp(unit, "m") == 0 && end[0] == 'M') {
        /* "M" is megabytes; a lowercase "m" is the ambiguous one. */
        out->kind = KRTSP_BUFFER_BYTES;
        return multiply_checked(value, MIB, &out->amount);
    }
    if (strcmp(unit, "mb") == 0 || strcmp(unit, "mib") == 0) {
        out->kind = KRTSP_BUFFER_BYTES;
        return multiply_checked(value, MIB, &out->amount);
    }
    if (strcmp(unit, "g") == 0 || strcmp(unit, "gb") == 0 ||
        strcmp(unit, "gib") == 0) {
        out->kind = KRTSP_BUFFER_BYTES;
        return multiply_checked(value, GIB, &out->amount);
    }
    if (strcmp(unit, "t") == 0 || strcmp(unit, "tb") == 0 ||
        strcmp(unit, "tib") == 0) {
        out->kind = KRTSP_BUFFER_BYTES;
        return multiply_checked(value, GIB * 1024u, &out->amount);
    }
    if (strcmp(unit, "s") == 0 || strcmp(unit, "sec") == 0) {
        out->kind = KRTSP_BUFFER_SECONDS;
        return multiply_checked(value, 1u, &out->amount);
    }
    if (strcmp(unit, "min") == 0 || strcmp(unit, "mins") == 0) {
        out->kind = KRTSP_BUFFER_SECONDS;
        return multiply_checked(value, 60u, &out->amount);
    }
    if (strcmp(unit, "h") == 0 || strcmp(unit, "hr") == 0 ||
        strcmp(unit, "hrs") == 0) {
        out->kind = KRTSP_BUFFER_SECONDS;
        return multiply_checked(value, 3600u, &out->amount);
    }
    out->kind = KRTSP_BUFFER_AUTO;
    out->amount = 0u;
    return false;   /* including a lowercase lone "m" */
}

/* ------------------------------- planning ------------------------------- */

static uint64_t reserve_for(uint64_t total_bytes)
{
    uint64_t five_percent = total_bytes / 20u;

    return five_percent > RESERVE_FLOOR ? five_percent : RESERVE_FLOOR;
}

void krtsp_buffer_plan_make(
    const krtsp_buffer_spec *spec, uint64_t free_bytes, uint64_t total_bytes,
    krtsp_buffer_plan *plan)
{
    uint64_t reserve = reserve_for(total_bytes);
    uint64_t available;
    uint64_t wanted;

    if (plan == NULL) {
        return;
    }
    (void)memset(plan, 0, sizeof(*plan));
    plan->reserve_bytes = reserve;
    if (spec == NULL || spec->kind == KRTSP_BUFFER_OFF) {
        return;
    }

    /* What this process may ever hold: whatever is free beyond the space
     * that has to stay free. */
    available = free_bytes > reserve ? free_bytes - reserve : 0u;

    if (spec->kind == KRTSP_BUFFER_BYTES) {
        wanted = spec->amount;
    } else {
        wanted = free_bytes / 10u;
        if (wanted < AUTO_FLOOR) {
            wanted = AUTO_FLOOR;
        }
        if (wanted > AUTO_CEILING) {
            wanted = AUTO_CEILING;
        }
    }
    if (wanted > available) {
        wanted = available;
        plan->clamped = spec->kind == KRTSP_BUFFER_BYTES;
    }
    if (wanted < USEFUL_MINIMUM) {
        return;   /* not enough room to be worth starting */
    }
    plan->enabled = true;
    plan->max_bytes = wanted;
    if (spec->kind == KRTSP_BUFFER_SECONDS) {
        plan->max_seconds = spec->amount;
    }
}

bool krtsp_buffer_disk(const char *path, uint64_t *free_bytes,
                       uint64_t *total_bytes)
{
    struct statvfs info;

    if (path == NULL || free_bytes == NULL || total_bytes == NULL ||
        statvfs(path, &info) != 0) {
        return false;
    }
    /* f_bavail is what an unprivileged writer can use, which is the
     * question; f_bfree includes blocks held back for root. */
    *free_bytes = (uint64_t)info.f_bavail * (uint64_t)info.f_frsize;
    *total_bytes = (uint64_t)info.f_blocks * (uint64_t)info.f_frsize;
    return true;
}

void krtsp_buffer_format_bytes(uint64_t bytes, char *out, size_t capacity)
{
    if (out == NULL || capacity == 0u) {
        return;
    }
    if (bytes >= GIB) {
        (void)snprintf(out, capacity, "%.1f GB", (double)bytes / (double)GIB);
    } else if (bytes >= MIB) {
        (void)snprintf(out, capacity, "%.0f MB", (double)bytes / (double)MIB);
    } else {
        (void)snprintf(out, capacity, "%.0f KB", (double)bytes / (double)KIB);
    }
}

/* ------------------------------ segments -------------------------------- */

static bool segment_start(const char *name, time_t *start)
{
    struct tm parts;
    const char *rest;

    (void)memset(&parts, 0, sizeof(parts));
    rest = strptime(name, SEGMENT_FORMAT, &parts);
    if (rest == NULL || *rest != '\0') {
        return false;
    }
    /* The recorder wrote local time; let the C library decide whether
     * daylight saving applied then. */
    parts.tm_isdst = -1;
    *start = mktime(&parts);
    return *start != (time_t)-1;
}

static int compare_segments(const void *left, const void *right)
{
    const krtsp_segment *a = left;
    const krtsp_segment *b = right;

    if (a->start != b->start) {
        return a->start < b->start ? -1 : 1;
    }
    return strcmp(a->name, b->name);
}

/* The whole set, unbounded, so pruning can see every file. */
static DIR *open_segments(const char *path)
{
    char parent[PATH_MAX];
    if (!path || !*path) return NULL;
    if (snprintf(parent, sizeof(parent), "%s", path) >= (int)sizeof(parent))
        return NULL;
    size_t n = strlen(parent);
    while (n > 1 && parent[n-1] == '/') parent[--n] = '\0';
    char *leaf = strrchr(parent, '/');
    int parentfd = AT_FDCWD;
    if (leaf) {
        *leaf++ = '\0';
        parentfd = open(parent[0] ? parent : "/", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (parentfd < 0) return NULL;
    } else leaf = parent;
    int fd = openat(parentfd, *leaf ? leaf : ".", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (parentfd != AT_FDCWD) close(parentfd);
    if (fd < 0) return NULL;
    DIR *result = fdopendir(fd);
    if (!result) close(fd);
    return result;
}

static krtsp_segment *scan_all(DIR *handle, size_t *count)
{
    struct dirent *entry;
    krtsp_segment *found = NULL;
    size_t used = 0u;
    size_t room = 0u;

    *count = SIZE_MAX;
    if (handle == NULL) {
        return NULL;
    }
    for (;;) {
        errno = 0;
        entry = readdir(handle);
        if (!entry) {
            if (errno) { free(found); return NULL; }
            break;
        }
        krtsp_segment segment;
        struct stat info;
        time_t start;

        if (strlen(entry->d_name) >= sizeof(segment.name) ||
            !segment_start(entry->d_name, &start)) {
            continue;
        }
        if (fstatat(dirfd(handle), entry->d_name, &info, AT_SYMLINK_NOFOLLOW) != 0 ||
            !S_ISREG(info.st_mode)) {
            continue;
        }
        (void)snprintf(segment.name, sizeof(segment.name), "%s",
                       entry->d_name);
        segment.start = start;
        segment.bytes = (uint64_t)info.st_size;
        if (used == room) {
            size_t bigger = room == 0u ? 64u : room * 2u;
            krtsp_segment *grown = realloc(found, bigger * sizeof(*found));

            if (grown == NULL) {
                free(found);
                return NULL;
            }
            found = grown;
            room = bigger;
        }
        found[used++] = segment;
    }
    if (used > 1u) {
        qsort(found, used, sizeof(*found), compare_segments);
    }
    *count = used;
    return found;
}

size_t krtsp_segments_scan(const char *dir, krtsp_segment *out,
                           size_t capacity)
{
    size_t count = 0u;
    size_t skip;
    krtsp_segment *all;

    if (dir == NULL || out == NULL || capacity == 0u) {
        return 0u;
    }
    DIR *handle = open_segments(dir);
    if (!handle) return 0;
    all = scan_all(handle, &count);
    closedir(handle);
    if (all == NULL) {
        return 0u;
    }
    skip = count > capacity ? count - capacity : 0u;
    count -= skip;
    (void)memcpy(out, all + skip, count * sizeof(*out));
    free(all);
    return count;
}

krtsp_segment *krtsp_refresh_segments(const char *dir, const krtsp_buffer_plan *plan,
                                      time_t now, size_t keep_newest, size_t *kept,
                                      uint64_t *bytes, size_t *removed)
{
    size_t count = 0u;
    uint64_t total = 0u;
    DIR *handle = open_segments(dir);
    krtsp_segment *all = scan_all(handle, &count);
    *kept = count;
    *bytes = 0u;
    *removed = 0u;
    if (!all) {
        if (handle) closedir(handle);
        return NULL;
    }
    *kept = 0u;
    for (size_t index = 0u; index < count; ++index) {
        total += all[index].bytes;
    }
    uint64_t limit = plan->max_bytes;
    uint64_t available, disk_size;
    if (plan->reserve_bytes && krtsp_buffer_disk(dir, &available, &disk_size) &&
        available < plan->reserve_bytes) {
        uint64_t deficit = plan->reserve_bytes - available;
        uint64_t allowed = deficit < total ? total - deficit : 0;
        if (allowed < limit) limit = allowed;
    }
    for (size_t index = 0u; index < count; ++index) {
        bool too_big = total > limit;
        bool too_old = plan->max_seconds != 0u && now > all[index].start &&
                       (uint64_t)(now - all[index].start) > plan->max_seconds;

        if (count - index > keep_newest && (too_big || too_old) &&
            unlinkat(dirfd(handle), all[index].name, 0) == 0) {
            total -= all[index].bytes;
            ++*removed;
        } else {
            all[(*kept)++] = all[index];
        }
    }
    closedir(handle);
    *bytes = total;
    return all;
}

size_t krtsp_segments_prune(const char *dir, const krtsp_buffer_plan *plan,
                            time_t now, size_t keep_newest)
{
    size_t count, removed;
    uint64_t bytes;
    if (!dir || !plan || !plan->enabled) return 0;
    free(krtsp_refresh_segments(dir, plan, now, keep_newest, &count, &bytes, &removed));
    return removed;
}

bool krtsp_segments_locate(
    const krtsp_segment *segments, size_t count, time_t target,
    size_t *index, int *offset_seconds)
{
    size_t chosen = 0u;

    if (segments == NULL || count == 0u || index == NULL ||
        offset_seconds == NULL) {
        return false;
    }
    if (target < segments[0].start) {
        *index = 0u;
        *offset_seconds = 0;
        return false;
    }
    for (size_t at = 0u; at < count; ++at) {
        if (segments[at].start <= target) {
            chosen = at;
        } else {
            break;
        }
    }
    *index = chosen;
    *offset_seconds = (int)(target - segments[chosen].start);
    return true;
}

/* ------------------------------ directories ----------------------------- */

static int private_directory_at(int parent, const char *name)
{
    if (mkdirat(parent, name, 0700) != 0 && errno != EEXIST) return -1;
    int fd = openat(parent, name, O_RDONLY | O_NOFOLLOW | O_DIRECTORY | O_CLOEXEC);
    struct stat st;
    if (fd >= 0 && (fstat(fd, &st) != 0 || st.st_uid != geteuid() ||
                     (st.st_mode & 0777) != 0700)) {
        close(fd);
        return -1;
    }
    return fd;
}

static int buffer_root(char *out, size_t capacity)
{
    char cache[PATH_MAX];
    if (!krtsp_paths_dir("cache", cache, sizeof(cache)) ||
        snprintf(out, capacity, "%s/buffer", cache) >= (int)capacity) return -1;
    int cachefd = open(cache, O_RDONLY | O_NOFOLLOW | O_DIRECTORY | O_CLOEXEC);
    if (cachefd < 0) return -1;
    int root = private_directory_at(cachefd, "buffer");
    close(cachefd);
    return root;
}

bool krtsp_buffer_dir_make(const char *label, char *out, size_t capacity)
{
    char root[PATH_MAX];
    char clean[KRTSP_NAME_MAX];
    size_t length = 0u;

    if (label == NULL || out == NULL || capacity == 0) {
        return false;
    }
    for (; label[length] != '\0' && length < sizeof(clean) - 1u; ++length) {
        unsigned char c = (unsigned char)label[length];

        clean[length] = (isalnum(c) || c == '.' || c == '-' || c == '_')
                            ? (char)c : '_';
    }
    clean[length] = '\0';
    if (length == 0u || strcmp(clean, ".") == 0 || strcmp(clean, "..") == 0) {
        (void)snprintf(clean, sizeof(clean), "camera");
    }
    out[0] = '\0';
    int rootfd = buffer_root(root, sizeof(root));
    if (rootfd < 0) return false;
    char leaf[KRTSP_NAME_MAX + 32];
    snprintf(leaf, sizeof(leaf), "%s.%ld", clean, (long)getpid());
    int child = -1;
    if (snprintf(out, capacity, "%s/%s", root, leaf) < (int)capacity)
        child = private_directory_at(rootfd, leaf);
    close(rootfd);
    if (child < 0) { out[0] = '\0'; return false; }
    close(child);
    return true;
}

static bool remove_buffer_at(int parent, const char *leaf)
{
    int child = openat(parent, leaf, O_RDONLY | O_NOFOLLOW | O_DIRECTORY | O_CLOEXEC);
    if (child < 0) return false;
    struct stat opened, named;
    if (fstat(child, &opened) != 0 || opened.st_uid != geteuid() ||
        (opened.st_mode & 0777) != 0700) { close(child); return false; }
    DIR *handle = fdopendir(child);
    if (!handle) { close(child); return false; }
    struct dirent *entry;
    while ((entry = readdir(handle)) != NULL) {
        struct stat st;
        time_t start;
        if ((segment_start(entry->d_name, &start) || !strcmp(entry->d_name, ".segments") ||
             !strcmp(entry->d_name, ".segments.tmp")) &&
            fstatat(child, entry->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode))
            (void)unlinkat(child, entry->d_name, 0);
    }
    bool removed = fstatat(parent, leaf, &named, AT_SYMLINK_NOFOLLOW) == 0 &&
                   opened.st_dev == named.st_dev && opened.st_ino == named.st_ino &&
                   unlinkat(parent, leaf, AT_REMOVEDIR) == 0;
    closedir(handle);
    return removed;
}

void krtsp_buffer_dir_remove(const char *dir)
{
    char root[PATH_MAX];
    if (!dir || !*dir) return;
    int parent = buffer_root(root, sizeof(root));
    if (parent < 0) return;
    size_t len = strlen(root);
    if (!strncmp(dir, root, len) && dir[len] == '/') {
        const char *leaf = dir + len + 1;
        if (*leaf && strcmp(leaf, ".") && strcmp(leaf, "..") && !strchr(leaf, '/'))
            (void)remove_buffer_at(parent, leaf);
    }
    close(parent);
}

size_t krtsp_buffer_sweep(void)
{
    char root[PATH_MAX];
    DIR *handle;
    struct dirent *entry;
    size_t removed = 0u;

    int rootfd = buffer_root(root, sizeof(root));
    if (rootfd < 0) {
        return 0u;
    }
    handle = fdopendir(rootfd);
    if (handle == NULL) {
        close(rootfd);
        return 0u;
    }
    while ((entry = readdir(handle)) != NULL) {
        const char *dot = strrchr(entry->d_name, '.');
        char *end = NULL;
        long pid;

        if (dot == NULL || dot[1] == '\0') {
            continue;
        }
        errno = 0;
        pid = strtol(dot + 1, &end, 10);
        if (errno != 0 || *end != '\0' || pid <= 0 || pid > INT_MAX) {
            continue;
        }
        /* ESRCH is the only answer that means "gone"; EPERM means it
         * exists and is somebody else's. */
        if (kill((pid_t)pid, 0) == 0 || errno != ESRCH) {
            continue;
        }
        if (remove_buffer_at(rootfd, entry->d_name)) {
            ++removed;
        }
    }
    (void)closedir(handle);
    return removed;
}
