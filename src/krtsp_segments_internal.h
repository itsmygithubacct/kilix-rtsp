#ifndef KRTSP_SEGMENTS_INTERNAL_H
#define KRTSP_SEGMENTS_INTERNAL_H

#include "kilix_rtsp.h"

#include <dirent.h>

/* Caller owns the sorted array. A failed scan sets count to SIZE_MAX. */
krtsp_segment *krtsp_refresh_segments(const char *dir, const krtsp_buffer_plan *plan,
                                      time_t now, size_t keep_newest, size_t *count,
                                      uint64_t *bytes, size_t *removed);

/*
 * The writer's half of the segment index (see krtsp_record.c).
 *
 * One session per recorder spawn.  begin() allocates a name no other
 * session in the directory holds and takes the lease; the lease
 * descriptor must reach the ffmpeg child so that it is held while either
 * process lives.  poll() records each segment the muxer has opened since
 * the last call, and end() - called only once the child is reaped -
 * closes the last one and releases the lease.
 */
typedef struct krtsp_record_session {
    int lease;                                /* the locked index, or -1 */
    int dir;
    char id[KRTSP_SESSION_ID_LENGTH + 1];
    long next;                                /* first number not yet seen */
    int64_t open_start;                       /* start of segment next-1 */
} krtsp_record_session;

void krtsp_record_session_init(krtsp_record_session *session);
bool krtsp_record_session_begin(krtsp_record_session *session, const char *dir);
bool krtsp_record_session_active(const krtsp_record_session *session);
void krtsp_record_session_poll(krtsp_record_session *session);
void krtsp_record_session_end(krtsp_record_session *session);

/* The same, at a given wall-clock time: tests step the clock with these. */
bool krtsp_record_session_begin_at(krtsp_record_session *session,
                                   const char *dir, int64_t now_ns);
void krtsp_record_session_poll_at(krtsp_record_session *session, int64_t now_ns);
void krtsp_record_session_end_at(krtsp_record_session *session, int64_t now_ns);

int64_t krtsp_wall_ns(void);

/* <session>-NNNNNN.mkv: the session and the number. */
bool krtsp_segment_name_parse(const char *name, char *session,
                              size_t session_size, long *number);

/* %Y-%m-%d_%H.%M.%S.mkv, the pattern before sessions: its local start. */
bool krtsp_segment_legacy_start(const char *name, time_t *start);

/* The index, or one being created: recorder bookkeeping, not footage. */
bool krtsp_segment_file_is_bookkeeping(const char *name);

/* krtsp_segments_list() and krtsp_segments_remove() on an open directory. */
krtsp_segment *krtsp_segments_list_fd(int dir, size_t *count);
/* The same over a directory already open, without reopening it. */
krtsp_segment *krtsp_segments_list_dir(DIR *handle, size_t *count);
bool krtsp_segments_remove_fd(int dir, const krtsp_segment *segment);

#endif
