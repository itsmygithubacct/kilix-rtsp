#ifndef KRTSP_SEGMENTS_INTERNAL_H
#define KRTSP_SEGMENTS_INTERNAL_H

#include "kilix_rtsp.h"

/* Caller owns the sorted array. A failed scan sets count to SIZE_MAX. */
krtsp_segment *krtsp_refresh_segments(const char *dir, const krtsp_buffer_plan *plan,
                                      time_t now, size_t keep_newest, size_t *count,
                                      uint64_t *bytes, size_t *removed);

#endif
