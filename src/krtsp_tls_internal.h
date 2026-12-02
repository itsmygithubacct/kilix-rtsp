#ifndef KRTSP_TLS_INTERNAL_H
#define KRTSP_TLS_INTERNAL_H

#include "kilix_rtsp.h"

#include <stdbool.h>
#include <stddef.h>

/* "rtsps://host:port" or "https://host:port", lower case, default port
 * filled in.  False for a URL without TLS or without a usable host. */
bool krtsp_tls_endpoint_key(const char *url, char *out, size_t capacity)
    __attribute__((visibility("hidden")));

/* Make a newly loaded configuration's endpoints the ones lookups see,
 * replacing whatever an earlier load recorded. */
void krtsp_tls_remember_config(const krtsp_config *config)
    __attribute__((visibility("hidden")));

/* The rtsp:// URL FFmpeg is given for a relay listening on `port`. */
bool krtsp_tls_local_url(const char *url, unsigned port, char *out,
                         size_t capacity)
    __attribute__((visibility("hidden")));

/* krtsp_tls_relay_start(), giving up early when `cancel` (or -1 for
 * none) becomes readable. */
bool krtsp_tls_relay_open(krtsp_tls_relay **relay, const char *url,
                          const krtsp_tls_policy *policy, int cancel,
                          char *local_url, size_t local_capacity,
                          char *error, size_t error_capacity)
    __attribute__((visibility("hidden")));

#endif
