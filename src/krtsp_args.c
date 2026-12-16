/*
 * ffmpeg argument construction.
 *
 * Kept free of I/O so the flag policy - which is where an RTSP client is
 * actually right or wrong - is testable without spawning anything.
 *
 * The RTSP flags come from Frigate, which has run them against a large
 * and varied fleet of cameras for years.  Each earns its place:
 *
 *   -rtsp_transport tcp      UDP loses packets on wifi cameras; TCP trades
 *                            latency for intact frames
 *   -fflags +discardcorrupt  drop damaged frames rather than render artifacts
 *   -fflags +genpts          many cameras emit broken or absent timestamps
 *   -avoid_negative_ts       negative timestamps break downstream muxers
 *   -timeout 10000000        10s socket timeout.  This is the defence against
 *                            the characteristic camera failure: wedging while
 *                            holding the TCP connection open, so the socket
 *                            stays valid and a read blocks forever
 *   -threads 2               fewer caused segment problems in Frigate (#5659)
 *
 * Two deliberate departures from Frigate's own defaults:
 *
 *   - rgba/bgra rather than yuv420p, because this frame is going to a
 *     terminal presenter and not to an object detector.
 *   - nobuffer/low_delay available by default, because Frigate's generic
 *     preset is tuned for recording integrity and this is tuned for
 *     latency.  Frigate's own low-latency restream preset is the closer
 *     precedent.
 *
 * -use_wallclock_as_timestamps is deliberately absent: it exists for
 * recording correctness, and nothing here muxes.  Frames are read in
 * order and the newest is presented.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "krtsp_input.h"
#include "kilix_rtsp.h"
#include "krtsp_exec.h"
#include <stdlib.h>

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

void krtsp_args_request_init(krtsp_args_request *request)
{
    if (request == NULL) {
        return;
    }
    request->url = NULL;
    request->width = 0;
    request->height = 0;
    request->fps_cap = 0;
    request->low_latency = true;
    request->strict_decode = false;
    /* A local file behaves like a camera unless told otherwise. */
    request->realtime = true;
    request->seek_seconds = 0;
    request->letterbox = false;
    request->pixfmt = KRTSP_PIXFMT_RGBA;
    request->legacy_timeout_flag = false;
    request->roles = (unsigned)KRTSP_ROLE_DECODE;
    request->record_dir = NULL;
    request->record_pattern = NULL;
    request->segment_seconds = 0;
    request->record_audio = false;
    request->segment_mkdir = false;
    request->record_fill_timestamps = false;
    request->segment_list = NULL;
    request->record_session = NULL;
    request->input_file = NULL;
    request->frame_timestamps = NULL;
    request->tls = NULL;
}

/*
 * What FFmpeg may be given for a TLS input under this policy.
 *
 * An rtsps:// URL only with the explicit insecure opt-out: FFmpeg's RTSPS
 * ignores tls_verify, so a checked stream arrives here as its relay's
 * rtsp:// URL instead.  https:// is checked by FFmpeg's own HTTP stack,
 * which cannot pin.
 */
static bool tls_input_allowed(const char *url, const krtsp_tls_policy *tls)
{
    krtsp_tls_mode mode = tls != NULL ? tls->mode : KRTSP_TLS_VERIFY;

    if (strncasecmp(url, "rtsps://", 8) == 0) {
        return mode == KRTSP_TLS_INSECURE;
    }
    if (strncasecmp(url, "https://", 8) == 0) {
        return mode != KRTSP_TLS_PIN;
    }
    return true;
}

static bool https_verified(const char *url, const krtsp_tls_policy *tls)
{
    return strncasecmp(url, "https://", 8) == 0 &&
           (tls == NULL || tls->mode == KRTSP_TLS_VERIFY);
}

/* Protocols an input may open.  Plain rtsp:// never negotiates TLS
 * inside FFmpeg, so neither a relayed stream nor a redirect from a
 * camera can reach a server nobody checked. */
static const char *input_whitelist(const char *url, bool manifest)
{
    if (strncasecmp(url, "rtsps://", 8) == 0) {
        return manifest ? "file,rtsp,rtsps,tcp,udp,rtp,tls,crypto"
                        : "rtsp,rtsps,tcp,udp,rtp,tls,crypto";
    }
    if (strncasecmp(url, "rtsp://", 7) == 0) {
        return manifest ? "file,rtsp,tcp,udp,rtp" : "rtsp,tcp,udp,rtp";
    }
    return manifest ? "file,http,https,tcp,tls,crypto"
                    : "http,https,tcp,tls,crypto";
}

const char *krtsp_input_whitelist(const char *url, bool manifest)
{
    return url != NULL ? input_whitelist(url, manifest) : NULL;
}

/* Append one NUL-terminated argument, pointing the next argv slot at it. */
typedef struct arg_writer {
    char **argv;
    size_t argv_capacity;
    size_t argv_count;
    char *storage;
    size_t storage_capacity;
    size_t storage_used;
    bool failed;
} arg_writer;

static void push_arg(arg_writer *w, const char *text)
{
    size_t length;

    if (w->failed) {
        return;
    }
    /* One slot is reserved for the NULL terminator. */
    if (w->argv_count + 1u >= w->argv_capacity) {
        w->failed = true;
        return;
    }
    length = strlen(text) + 1u;
    if (length > w->storage_capacity - w->storage_used) {
        w->failed = true;
        return;
    }
    memcpy(w->storage + w->storage_used, text, length);
    w->argv[w->argv_count++] = w->storage + w->storage_used;
    w->storage_used += length;
}

static void push_format(arg_writer *w, const char *format, ...)
    __attribute__((format(printf, 2, 3)));

static void push_format(arg_writer *w, const char *format, ...)
{
    char scratch[KRTSP_ARGV_STORAGE_MAX];
    va_list arguments;
    int printed;

    if (w->failed) {
        return;
    }
    va_start(arguments, format);
    printed = vsnprintf(scratch, sizeof(scratch), format, arguments);
    va_end(arguments);
    if (printed < 0 || (size_t)printed >= sizeof(scratch)) {
        w->failed = true;
        return;
    }
    push_arg(w, scratch);
}

/* The session index starts when the muxer opens the first file, but
 * stream copy also writes frames saved during input probing. Limit the
 * frame rate estimate at both input layers so the first pictures stay
 * close to their indexed times. Keep the full analysis window for codec
 * parameters and late audio tracks. */
#define RECORD_FPS_PROBE "2"

static bool numbered_recording(const krtsp_args_request *request)
{
    return (request->roles & (unsigned)KRTSP_ROLE_RECORD) != 0u &&
           (request->record_pattern == NULL || request->record_pattern[0] == '\0') &&
           request->record_session != NULL && request->record_session[0] != '\0';
}

size_t krtsp_build_argv(
    const krtsp_args_request *request,
    char **argv,
    size_t argv_capacity,
    char *storage,
    size_t storage_capacity)
{
    arg_writer writer;
    bool scaling;
    bool network_input;
    unsigned roles;

    if (request == NULL || argv == NULL || storage == NULL ||
        argv_capacity == 0u || storage_capacity == 0u) {
        return 0u;
    }
    if (request->url == NULL || request->url[0] == '\0') {
        return 0u;
    }
    if (!tls_input_allowed(request->url, request->tls)) {
        return 0u;
    }
    /* Either both dimensions or neither: a half-specified scale silently
     * changes aspect ratio, and the caller sizes frame buffers from these. */
    if ((request->width > 0) != (request->height > 0)) {
        return 0u;
    }
    if (request->width < 0 || request->height < 0 || request->fps_cap < 0) {
        return 0u;
    }
    roles = request->roles != 0u ? request->roles
                                 : (unsigned)KRTSP_ROLE_DECODE;
    {
        if ((roles & ~(unsigned)(KRTSP_ROLE_DECODE | KRTSP_ROLE_RECORD)) != 0u) {
            return 0u;
        }
        if ((roles & (unsigned)KRTSP_ROLE_DECODE) != 0u &&
            request->pixfmt != KRTSP_PIXFMT_RGBA &&
            request->pixfmt != KRTSP_PIXFMT_BGRA) {
            return 0u;
        }
        /* A recording sink with nowhere to write is a request that would
         * spawn a process guaranteed to fail; refusing here reports it as
         * the configuration error it is. */
        if ((roles & (unsigned)KRTSP_ROLE_RECORD) != 0u &&
            (request->record_dir == NULL || request->record_dir[0] == '\0')) {
            return 0u;
        }
        if (request->segment_seconds < 0) {
            return 0u;
        }
    }

    writer.argv = argv;
    writer.argv_capacity = argv_capacity;
    writer.argv_count = 0u;
    writer.storage = storage;
    writer.storage_capacity = storage_capacity;
    writer.storage_used = 0u;
    writer.failed = false;

    /* An RTSP url is the common case and the only one that takes RTSP
     * options.  rtsps:// too, and http(s):// carries a user agent but no
     * transport or socket timeout - everything else is local. */
    {
        const char *url = request->url != NULL ? request->url : "";

        network_input = is_rtsp_url(url);
    }
    push_arg(&writer, "ffmpeg");

    /* Global. */
    push_arg(&writer, "-hide_banner");
    push_arg(&writer, "-loglevel");
    push_arg(&writer, "warning");
    /* Frame threading can propagate a damaged reference to later pictures
     * before the decoder reports the error. Keep this an input option so
     * the archive continues to copy the camera's packets. */
    bool strict = request->strict_decode && (roles & (unsigned)KRTSP_ROLE_DECODE);
    push_arg(&writer, "-threads");
    push_arg(&writer, strict ? "1" : "2");
    if (strict) {
        push_arg(&writer, "-err_detect:v");
        push_arg(&writer, "explode");
    }
    /* Without this ffmpeg competes with the viewer for terminal input. */
    push_arg(&writer, "-nostdin");

    /* Each camera owns a process. Keep simple scaling and raw packet
     * output from each starting another machine-sized pool. */
    if (roles & (unsigned)KRTSP_ROLE_DECODE) {
        push_arg(&writer, "-filter_threads");
        push_arg(&writer, "1");
    }

    /* Input. */
    if ((network_input || is_http_url(request->url)) && request->input_file != NULL) {
        /* The URL and its RTSP options are in the private manifest; the
         * only input argument anyone can see is its path. */
        push_arg(&writer, "-f");
        push_arg(&writer, "concat");
        push_arg(&writer, "-safe");
        push_arg(&writer, "0");
        push_arg(&writer, "-protocol_whitelist");
        push_arg(&writer, input_whitelist(request->url, true));
    } else if (network_input) {
        /*
         * RTSP options go to RTSP inputs only.
         *
         * ffmpeg refuses a demuxer option the demuxer does not have -
         * "Option rtsp_transport not found", exit 1 - so passing these
         * unconditionally means a local file or a capture device can
         * never be a source.  That is not a hypothetical: a recording
         * standing in for a camera is how the pipelines above this get
         * tested without hardware, and how a person auditions a model
         * against footage they already have.
         */
        push_arg(&writer, "-user_agent");
        push_format(&writer, "kilix-rtsp/%d.%d.%d",
                    KILIX_RTSP_VERSION_MAJOR,
                    KILIX_RTSP_VERSION_MINOR,
                    KILIX_RTSP_VERSION_PATCH);
        push_arg(&writer, "-rtsp_transport");
        push_arg(&writer, "tcp");
        push_arg(&writer,
                 request->legacy_timeout_flag ? "-stimeout" : "-timeout");
        push_arg(&writer, "10000000");
        push_arg(&writer, "-protocol_whitelist");
        push_arg(&writer, input_whitelist(request->url, false));
    } else if (request->seek_seconds > 0) {
        /* Before -i on purpose: after it, ffmpeg decodes and throws away
         * everything up to the offset, which for a nine-hour-old moment
         * is nine hours of work nobody wanted. */
        push_arg(&writer, "-ss");
        push_format(&writer, "%d", request->seek_seconds);
        if (request->realtime) {
            push_arg(&writer, "-re");
        }
    } else if (request->realtime) {
        /*
         * A file read as fast as the disk allows is not a camera: it
         * fills the ring in a second and every consumer sees the end of
         * the recording.  -re paces it at its own frame rate, which is
         * what makes "point this at a recording" behave like pointing it
         * at the thing that recorded it.
         */
        push_arg(&writer, "-re");
    }
    /* FFmpeg's HTTP stack does check certificates when asked.  A manifest
     * carries the same options itself. */
    if (request->input_file == NULL &&
        https_verified(request->url, request->tls)) {
        push_arg(&writer, "-tls_verify");
        push_arg(&writer, "1");
        if (request->tls != NULL && request->tls->ca_file[0] != '\0') {
            push_arg(&writer, "-ca_file");
            push_arg(&writer, request->tls->ca_file);
        }
    }
    /* Keep probe packets for replay and stream copy: they may contain the
     * only keyframe in the segment. Low latency is for live views only. */
    bool low_latency = request->low_latency && network_input &&
                       roles == (unsigned)KRTSP_ROLE_DECODE;
    push_arg(&writer, "-fflags");
    push_arg(&writer, low_latency ? "+genpts+discardcorrupt+nobuffer"
                                  : "+genpts+discardcorrupt");
    if (low_latency) {
        push_arg(&writer, "-flags");
        push_arg(&writer, "low_delay");
    }
    if (network_input && numbered_recording(request)) {
        push_arg(&writer, "-fpsprobesize");
        push_arg(&writer, RECORD_FPS_PROBE);
    }
    push_arg(&writer, "-i");
    if ((network_input || is_http_url(request->url)) && request->input_file != NULL) {
        push_arg(&writer, request->input_file);
    } else {
        /* Escape the password rather than trusting the caller to have
         * done it.  An unescaped '@' or '/' in a password does not fail
         * loudly: ffmpeg parses a different host out of the URL and
         * reports a connection error naming somewhere that does not
         * exist, which reads as a network fault rather than a quoting
         * one. */
        char escaped[KRTSP_ARGV_STORAGE_MAX];

        if (!krtsp_url_escape_password(request->url, escaped,
                                       sizeof(escaped))) {
            return 0u;
        }
        push_arg(&writer, escaped);
    }

    /*
     * The decode sink.  Audio is dropped here: this output exists to feed
     * pixels to a frame ring, and a camera's audio track would have to be
     * discarded downstream anyway.  The record sink below keeps it when
     * asked.
     */
    if ((roles & (unsigned)KRTSP_ROLE_DECODE) != 0u) {
    push_arg(&writer, "-avoid_negative_ts");
    push_arg(&writer, "make_zero");
    push_arg(&writer, "-threads:v");
    push_arg(&writer, "1");
    push_arg(&writer, "-an");
    push_arg(&writer, "-f");
    push_arg(&writer, "rawvideo");
    push_arg(&writer, "-pix_fmt");
    push_arg(&writer,
             request->pixfmt == KRTSP_PIXFMT_BGRA ? "bgra" : "rgba");

    scaling = request->width > 0;
    if (scaling || request->fps_cap > 0) {
        char filters[192];
        int printed;

        if (scaling && request->letterbox) {
            /* Fit inside the box, then pad back out to it.  The output is
             * exactly width x height whatever the camera's aspect is. */
            printed = snprintf(filters, sizeof(filters),
                "scale=%d:%d:force_original_aspect_ratio=decrease,"
                "pad=%d:%d:(ow-iw)/2:(oh-ih)/2",
                request->width, request->height,
                request->width, request->height);
        } else if (scaling) {
            printed = snprintf(filters, sizeof(filters), "scale=%d:%d",
                               request->width, request->height);
        } else {
            printed = 0;
            filters[0] = '\0';
        }
        if (printed < 0 || (size_t)printed >= sizeof(filters)) {
            return 0u;
        }
        if (request->fps_cap > 0) {
            char with_fps[224];

            printed = snprintf(with_fps, sizeof(with_fps), "%s%sfps=%d",
                               filters, filters[0] != '\0' ? "," : "",
                               request->fps_cap);
            if (printed < 0 || (size_t)printed >= sizeof(with_fps)) {
                return 0u;
            }
            push_arg(&writer, "-vf");
            push_arg(&writer, with_fps);
        } else {
            push_arg(&writer, "-vf");
            push_arg(&writer, filters);
        }
    }

    if (request->frame_timestamps != NULL &&
        request->frame_timestamps[0] != '\0') {
        /* The input's own frames at their own times: the default for a
         * raw pipe is a constant rate, which repeats and drops frames of
         * a variable-rate recording until no frame on the pipe can be
         * trusted to be a distinct moment.  The encoder time base is
         * microseconds because the default, 1/frame-rate, rounds every
         * timestamp of such a recording to the nearest nominal frame.
         * The stats line is written, and flushed, before the frame
         * reaches the encoder, so it always precedes the frame's pixels. */
        push_arg(&writer, "-fps_mode");
        push_arg(&writer, "passthrough");
        push_arg(&writer, "-enc_time_base:v");
        push_arg(&writer, "1/1000000");
        push_arg(&writer, "-stats_enc_pre:v");
        push_arg(&writer, request->frame_timestamps);
        push_arg(&writer, "-stats_enc_pre_fmt:v");
        push_arg(&writer, "{n} {pts} {tb}");
    } else if ((roles & (unsigned)KRTSP_ROLE_RECORD) != 0u) {
        /* A rawvideo pipe defaults to constant frame rate. When RTSP
         * overestimates that rate, writing duplicate pixels can starve
         * the segment output. Pass each decoded frame through once.
         * Older FFmpeg supports -vsync; the archive uses stream copy,
         * so this only affects the rawvideo encoder. */
        push_arg(&writer, "-vsync");
        push_arg(&writer, "passthrough");
    }

    /* Frames go to stdout, where a fixed pixel format makes the pipe
     * self-framing. */
    push_arg(&writer, "-");
    }

    /*
     * The record sink.  One process, one RTSP session, a second output:
     * this is what lets a camera feed detection and archive itself
     * without opening a connection twice.
     *
     * -c copy is not an optimisation, it is the whole point.  The camera
     * already encoded these bytes; re-encoding them at the same
     * resolution measurably produces *larger* files while burning a core
     * to do it.  Copying costs neither.
     */
    if ((roles & (unsigned)KRTSP_ROLE_RECORD) != 0u) {
        const bool custom = request->record_pattern != NULL &&
                            request->record_pattern[0] != '\0';
        /* Numbered within a session rather than stamped with the clock:
         * the muxer truncates whatever already has the name it opens, and
         * a clock name repeats on a fast rotation, a reconnect or a clock
         * stepped back.  The times live in the session's index. */
        const bool numbered = numbered_recording(request);
        const char *pattern = custom ? request->record_pattern
                                     : "%Y-%m-%d_%H.%M.%S.mkv";
        int seconds = request->segment_seconds > 0
                          ? request->segment_seconds
                          : 10;

        push_arg(&writer, "-map");
        push_arg(&writer, "0:v");
        if (request->record_audio) {
            /* '?' keeps a camera with no audio track from failing the
             * whole process. */
            push_arg(&writer, "-map");
            push_arg(&writer, "0:a?");
            /* RTP AAC can deliver a whole stream without a key flag.
             * Start copying audio on its first packet. Video still waits
             * for a keyframe so the segment is independently playable. */
            push_arg(&writer, "-copyinkf:a");
            /* A silent audio track can leave both the segmenter and its
             * child muxer holding video for their interleave windows.
             * Bound each queue in microseconds. */
            push_arg(&writer, "-max_interleave_delta");
            push_arg(&writer, "500000");
        }
        push_arg(&writer, "-c");
        push_arg(&writer, "copy");
        if (request->record_fill_timestamps) {
            /* A video packet with neither time takes the decode time if it
             * has one, else follows the last packet written - 0 for the
             * first, which is where RTSP input starts the clock anyway.
             * Commas inside a filter's options are escaped for the
             * bitstream filter list parser. */
            push_arg(&writer, "-bsf:v");
            push_arg(&writer, "setts=pts=if(eq(PTS\\,NOPTS)\\,"
                              "if(eq(DTS\\,NOPTS)\\,"
                              "if(eq(PREV_OUTPTS\\,NOPTS)\\,0\\,PREV_OUTPTS+1)\\,"
                              "DTS)\\,PTS)");
        }
        push_arg(&writer, "-f");
        push_arg(&writer, "segment");
        /* Make progress observable between keyframes even on quiet,
         * low-bitrate streams. Raw packet flush alone cannot close a
         * buffered Matroska cluster. */
        const char *extension = strrchr(pattern, '.');
        push_arg(&writer, "-segment_format_options");
        push_format(&writer, "%sflush_packets=1%s",
                    extension && strcasecmp(extension, ".mkv") == 0
                        ? "cluster_time_limit=500:" : "",
                    request->record_audio ? ":max_interleave_delta=500000" : "");
        push_arg(&writer, "-segment_time");
        push_format(&writer, "%d", seconds);
        /* Each segment starts at zero, so a file is playable alone rather
         * than only as part of the sequence that preceded it. */
        push_arg(&writer, "-avoid_negative_ts");
        push_arg(&writer, "make_zero");
        push_arg(&writer, "-reset_timestamps");
        push_arg(&writer, "1");
        if (!numbered) {
            push_arg(&writer, "-strftime");
            push_arg(&writer, "1");
        }
        if (request->segment_list != NULL &&
            request->segment_list[0] != '\0') {
            /* Bounded and rewritten in place: a supervisor stats this one
             * file to know recording is alive, and it must not grow
             * without limit over a month of uptime. */
            push_arg(&writer, "-segment_list");
            push_arg(&writer, request->segment_list);
            push_arg(&writer, "-segment_list_size");
            push_arg(&writer, "8");
            push_arg(&writer, "-segment_list_flags");
            push_arg(&writer, "+live");
        }
        /* Only when the binary has it.  A hierarchical pattern needs the
         * muxer to create directories, and passing the flag to an ffmpeg
         * without it is an unrecognised-option failure at spawn. */
        if (request->segment_mkdir && !numbered) {
            push_arg(&writer, "-strftime_mkdir");
            push_arg(&writer, "1");
        }
        if (numbered) {
            /* The muxer expands %d itself, so a '%' of the directory's
             * own must reach it doubled. */
            char escaped[KRTSP_ARGV_STORAGE_MAX / 2];
            size_t used = 0u;

            for (const char *c = request->record_dir; *c != '\0'; c++) {
                if (used + 3u > sizeof(escaped)) {
                    writer.failed = true;
                    break;
                }
                if (*c == '%') {
                    escaped[used++] = '%';
                }
                escaped[used++] = *c;
            }
            escaped[used] = '\0';
            if (strchr(request->record_session, '/') != NULL ||
                strchr(request->record_session, '%') != NULL) {
                writer.failed = true;
            }
            push_format(&writer, "%s/%s-%%06d.mkv", escaped,
                        request->record_session);
        } else {
            push_format(&writer, "%s/%s", request->record_dir, pattern);
        }
    }

    if (writer.failed) {
        return 0u;
    }
    argv[writer.argv_count] = NULL;
    return writer.argv_count;
}

/*
 * Locate the userinfo in an absolute URL.
 *
 * Returns false when there is none.  On success `colon` points at the
 * separator between user and password, or NULL when the userinfo carries
 * no password, and `at` points at the '@' that ends it.
 *
 * The '@' taken is the LAST one inside the authority, not the first: '@'
 * is legal in a password, and taking the first one both truncates the
 * password and leaks its tail into what is then parsed as a hostname.
 */
static bool find_userinfo(
    const char *url, const char **colon, const char **at)
{
    const char *scheme_end = strstr(url, "://");
    const char *authority;
    const char *authority_end;
    const char *last_at = NULL;

    *colon = NULL;
    *at = NULL;
    if (scheme_end == NULL) {
        return false;
    }
    authority = scheme_end + 3;
    /* The authority ends at the first '/', '?' or '#'; anything after
     * that is path and cannot hold userinfo. */
    authority_end = authority + strcspn(authority, "/?#");
    for (const char *scan = authority; scan < authority_end; ++scan) {
        if (*scan == '@') {
            last_at = scan;
        }
    }
    if (last_at == NULL) {
        return false;
    }
    *at = last_at;
    *colon = memchr(authority, ':', (size_t)(last_at - authority));
    return true;
}

bool krtsp_url_escape_password(const char *url, char *out, size_t capacity)
{
    /* RFC 3986 unreserved set.  Everything else in the password is
     * encoded, which is always safe: a percent-encoded unreserved
     * character would also be understood, but leaving them alone keeps
     * ordinary passwords readable in a process listing. */
    static const char unreserved[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~";
    static const char hex[] = "0123456789ABCDEF";
    const char *colon;
    const char *at;
    size_t used = 0u;

    if (out == NULL || capacity == 0u) {
        return false;
    }
    out[0] = '\0';
    if (url == NULL) {
        return false;
    }
    if (!find_userinfo(url, &colon, &at) || colon == NULL) {
        /* No password to escape. */
        size_t length = strlen(url);

        if (length + 1u > capacity) {
            return false;
        }
        memcpy(out, url, length + 1u);
        return true;
    }

    /* Everything up to and including the ':' is copied unchanged. */
    {
        size_t prefix = (size_t)(colon + 1 - url);

        if (prefix + 1u > capacity) {
            return false;
        }
        memcpy(out, url, prefix);
        used = prefix;
    }

    for (const char *scan = colon + 1; scan < at; ++scan) {
        unsigned char character = (unsigned char)*scan;

        if (character == '%' && (size_t)(at - scan) >= 3u &&
            ((scan[1] >= '0' && scan[1] <= '9') ||
             (scan[1] >= 'a' && scan[1] <= 'f') ||
             (scan[1] >= 'A' && scan[1] <= 'F')) &&
            ((scan[2] >= '0' && scan[2] <= '9') ||
             (scan[2] >= 'a' && scan[2] <= 'f') ||
             (scan[2] >= 'A' && scan[2] <= 'F'))) {
            /* The config format requires '/', '?' and '#' in a password to
             * arrive percent-encoded because a URL parser cannot recover
             * their raw form.  Preserve a valid triplet rather than encoding
             * its '%' again and silently changing the password. */
            if (used + 4u > capacity) {
                out[0] = '\0';
                return false;
            }
            out[used++] = *scan++;
            out[used++] = *scan++;
            out[used++] = *scan;
        } else if (strchr(unreserved, character) != NULL && character != '\0') {
            if (used + 2u > capacity) {
                out[0] = '\0';
                return false;
            }
            out[used++] = (char)character;
        } else {
            /* Note: %20 for space rather than '+'.  A '+' in userinfo is
             * a literal plus, not a space, so form encoding would be
             * wrong here even though it is common elsewhere. */
            if (used + 4u > capacity) {
                out[0] = '\0';
                return false;
            }
            out[used++] = '%';
            out[used++] = hex[(character >> 4) & 0x0Fu];
            out[used++] = hex[character & 0x0Fu];
        }
    }

    {
        size_t tail = strlen(at);

        if (used + tail + 1u > capacity) {
            out[0] = '\0';
            return false;
        }
        memcpy(out + used, at, tail + 1u);
    }
    return true;
}

bool krtsp_url_redact(const char *url, char *out, size_t capacity)
{
    static const char mask[] = "***";
    const char *colon;
    const char *at;
    size_t prefix;
    size_t needed;
    const char *end;

    if (out == NULL || capacity == 0u) {
        return false;
    }
    out[0] = '\0';
    if (url == NULL) {
        return false;
    }
    end = strstr(url, "://");
    end = end != NULL ? end + strcspn(end, "?#") : url + strlen(url);
    if (!find_userinfo(url, &colon, &at)) {
        needed = (size_t)(end - url);
        if (needed + 1u > capacity) {
            return false;
        }
        memcpy(out, url, needed);
        out[needed] = '\0';
        return true;
    }

    /* Keep the username, mask the password: knowing which account a
     * camera uses is useful in a log and is not the secret. */
    prefix = colon != NULL
        ? (size_t)(colon + 1 - url)
        : (size_t)(at - url);

    needed = prefix + (colon != NULL ? sizeof(mask) - 1u : 0u) +
             (size_t)(end - at) + 1u;
    if (needed > capacity) {
        return false;
    }
    memcpy(out, url, prefix);
    if (colon != NULL) {
        memcpy(out + prefix, mask, sizeof(mask) - 1u);
        prefix += sizeof(mask) - 1u;
    }
    memcpy(out + prefix, at, (size_t)(end - at));
    out[needed - 1u] = '\0';
    return true;
}

bool krtsp_url_has_userinfo(const char *url)
{
    const char *colon;
    const char *at;

    return url != NULL && find_userinfo(url, &colon, &at);
}

/* ffconcat quoting: single quotes, with an embedded quote written as
 * '\''.  Returns false when the result does not fit. */
static bool quote_concat(const char *text, char *out, size_t capacity)
{
    size_t used = 0u;

    if (capacity < 3u) {
        return false;
    }
    out[used++] = '\'';
    for (const char *c = text; *c != '\0'; c++) {
        if (*c == '\n' || *c == '\r') {
            return false;
        }
        if (*c == '\'') {
            if (used + 4u >= capacity) {
                return false;
            }
            memcpy(out + used, "'\\''", 4u);
            used += 4u;
            continue;
        }
        if (used + 1u >= capacity) {
            return false;
        }
        out[used++] = *c;
    }
    if (used + 2u > capacity) {
        return false;
    }
    out[used++] = '\'';
    out[used] = '\0';
    return true;
}

static bool format_input(const krtsp_args_request *request, bool tcp, char *body, size_t size)
{
    char escaped[KRTSP_ARGV_STORAGE_MAX];
    char quoted[KRTSP_ARGV_STORAGE_MAX * 2];
    int printed;
    bool ca_option;

    if (request == NULL || request->url == NULL) return false;
    if (!tls_input_allowed(request->url, request->tls)) return false;
    ca_option = https_verified(request->url, request->tls) &&
                request->tls != NULL && request->tls->ca_file[0] != '\0';
    if (!krtsp_url_escape_password(request->url, escaped, sizeof(escaped)) ||
        !quote_concat(escaped, quoted, sizeof(quoted))) {
        return false;
    }
    printed = snprintf(body, size,
                       "ffconcat version 1.0\n"
                       "file %s\n"
                       "option user_agent kilix-rtsp/%d.%d.%d\n"
                       "%s"
                       "option %s 10000000\n"
                       "%s%s%s%s%s",
                       quoted, KILIX_RTSP_VERSION_MAJOR,
                       KILIX_RTSP_VERSION_MINOR, KILIX_RTSP_VERSION_PATCH,
                       tcp && is_rtsp_url(request->url) ? "option rtsp_transport tcp\n" : "",
                       is_http_url(request->url) ? "rw_timeout" :
                       request->legacy_timeout_flag ? "stimeout" : "timeout",
                       is_rtsp_url(request->url) && numbered_recording(request)
                           ? "option fpsprobesize " RECORD_FPS_PROBE "\n" : "",
                       https_verified(request->url, request->tls)
                           ? "option tls_verify 1\n" : "",
                       ca_option ? "option ca_file " : "",
                       ca_option ? request->tls->ca_file : "",
                       ca_option ? "\n" : "");
    return printed >= 0 && (size_t)printed < size;
}

static bool write_input(int fd, const char *body)
{
    size_t length = strlen(body);
    size_t written = 0u;

    while (written < length) {
        const ssize_t step = write(fd, body + written, length - written);

        if (step < 0 && errno == EINTR) {
            continue;
        }
        if (step <= 0) {
            return false;
        }
        written += (size_t)step;
    }
    return true;
}

/* Unlink the empty file before writing any credentials. Only the owning
 * process and its explicitly selected child retain a descriptor. */
int krtsp_open_input(const krtsp_args_request *request, bool tcp)
{
    char body[KRTSP_ARGV_STORAGE_MAX * 3];
    char temporary[] = "/tmp/krtsp-input-XXXXXX";
    int fd;

    if (!format_input(request, tcp, body, sizeof(body))) return -1;
    fd = mkostemp(temporary, O_CLOEXEC);
    if (fd < 0) return -1;
    if (unlink(temporary) != 0 || !write_input(fd, body) ||
        lseek(fd, 0, SEEK_SET) < 0) {
        close(fd);
        return -1;
    }
    if (fd <= STDERR_FILENO) {
        int moved = fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
        close(fd);
        return moved;
    }
    return fd;
}

bool krtsp_write_input_file(const krtsp_args_request *request,
                            const char *path)
{
    char temporary[4096];
    char body[KRTSP_ARGV_STORAGE_MAX * 3];
    int printed;
    int fd;

    if (path == NULL || !format_input(request, true, body, sizeof(body))) return false;
    printed = snprintf(temporary, sizeof(temporary), "%s.tmp", path);
    if (printed < 0 || (size_t)printed >= sizeof(temporary)) {
        return false;
    }
    (void)unlink(temporary);
    fd = open(temporary, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        return false;
    }
    bool ok = write_input(fd, body);
    if (close(fd) != 0 || !ok || rename(temporary, path) != 0) {
        (void)unlink(temporary);
        return false;
    }
    return true;
}

static bool url_stop(char c)
{
    return c == '\0' || c == '@' || c == '/' || c == ' ' || c == '\'' ||
           c == '"' || c == '\n' || c == '\t';
}

bool krtsp_redact_text(const char *text, char *out, size_t capacity)
{
    size_t used = 0u;
    const char *at = text;

    if (out == NULL || capacity == 0u) {
        return false;
    }
    out[0] = '\0';
    if (text == NULL) {
        return false;
    }
    while (*at != '\0') {
        const char *scheme = strstr(at, "://");
        const char *copy_to;
        const char *resume;

        if (scheme == NULL) {
            copy_to = at + strlen(at);
            resume = copy_to;
        } else {
            const char *start = scheme + 3;
            const char *end = start;
            const char *colon = NULL;

            /* The userinfo ends at the LAST '@' before the path, so a
             * password containing '@' is masked whole. */
            const char *last_at = NULL;

            for (const char *c = start; *c != '\0' && *c != '/' &&
                 *c != ' ' && *c != '\'' && *c != '"' && *c != '\n' &&
                 *c != '\t'; c++) {
                if (*c == '@') {
                    last_at = c;
                }
            }
            for (end = start; !url_stop(*end); end++) {
                if (*end == ':' && colon == NULL) {
                    colon = end;
                }
            }
            if (last_at != NULL && colon != NULL && colon < last_at) {
                copy_to = colon + 1;
                resume = last_at;
            } else {
                copy_to = start;
                resume = start;
            }
        }
        {
            const size_t span = (size_t)(copy_to - at);

            if (used + span + 4u > capacity) {
                out[0] = '\0';
                return false;
            }
            memcpy(out + used, at, span);
            used += span;
            if (resume != copy_to) {
                memcpy(out + used, "***", 3u);
                used += 3u;
            }
        }
        at = resume;
    }
    out[used] = '\0';
    return true;
}
