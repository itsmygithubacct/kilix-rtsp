#ifndef KRTSP_INPUT_H
#define KRTSP_INPUT_H

#include <stdbool.h>
#include <strings.h>

static inline bool is_rtsp_url(const char *url)
{
    return strncasecmp(url, "rtsp://", 7) == 0 || strncasecmp(url, "rtsps://", 8) == 0;
}

static inline bool is_http_url(const char *url)
{
    return strncasecmp(url, "http://", 7) == 0 || strncasecmp(url, "https://", 8) == 0;
}

#endif
