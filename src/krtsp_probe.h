#ifndef KRTSP_PROBE_H
#define KRTSP_PROBE_H

#include <stdbool.h>
#include <stddef.h>

#include "kilix_rtsp.h"

/* Internal ffprobe front end.  Result codes are the child exit status or one
 * of KRTSP_EXEC_* from krtsp_exec.h. */
int krtsp_run_ffprobe(const char *url, bool force_tcp, char *output,
                      size_t capacity, int timeout_ms)
    __attribute__((visibility("hidden")));

/* The same under an explicit certificate policy (NULL: the one configured
 * for the URL's endpoint).  KRTSP_EXEC_TLS, with the reason in `error`,
 * when the camera's certificate is refused. */
int krtsp_run_ffprobe_checked(const char *url, const krtsp_tls_policy *tls,
                              bool force_tcp, char *output, size_t capacity,
                              int timeout_ms, char *error,
                              size_t error_capacity)
    __attribute__((visibility("hidden")));

#endif
