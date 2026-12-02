#ifndef KRTSP_EXEC_H
#define KRTSP_EXEC_H

#include <stddef.h>
#include "kilix_rtsp.h"

int krtsp_open_input(const krtsp_args_request *request, bool tcp)
    __attribute__((visibility("hidden")));

/* -protocol_whitelist for an input given directly or through a manifest. */
const char *krtsp_input_whitelist(const char *url, bool manifest)
    __attribute__((visibility("hidden")));

/* Internal subprocess result codes.  Non-negative values are ordinary child
 * exit statuses. */
#define KRTSP_EXEC_ERROR (-1)
#define KRTSP_EXEC_TIMEOUT (-2)
#define KRTSP_EXEC_TRUNCATED (-3)
#define KRTSP_EXEC_TLS (-4)

/*
 * Run `path` directly (never through a shell), capture stdout, and enforce a
 * monotonic wall-clock deadline.  stdin uses input_fd when supplied. Otherwise it and stderr use
 * /dev/null.  Output is always NUL-terminated when capacity is nonzero.
 */
int krtsp_exec_capture(const char *path, char *const argv[], char *output,
                       size_t capacity, int timeout_ms, int input_fd)
    __attribute__((visibility("hidden")));

#endif
