#include "kilix_rtsp.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(condition)                                                      \
    do {                                                                      \
        if (!(condition)) {                                                   \
            (void)fprintf(stderr, "%s:%d: check failed: %s\n",                \
                          __FILE__, __LINE__, #condition);                    \
            return false;                                                     \
        }                                                                     \
    } while (false)

static char storage[KRTSP_ARGV_STORAGE_MAX];
static char *argv[KRTSP_ARGV_MAX];

/* A URL shaped like the ones on a real install: credentials in the
 * userinfo, which is what makes a camera URL a secret. */
static const char sample_url[] = "rtsp://operator:hunter2@203.0.113.9:554/ch1";

static bool has_arg(size_t count, const char *needle)
{
    for (size_t index = 0u; index < count; ++index) {
        if (strcmp(argv[index], needle) == 0) {
            return true;
        }
    }
    return false;
}

/* True when `first` appears immediately followed by `second`. */
static bool has_pair(size_t count, const char *first, const char *second)
{
    for (size_t index = 0u; index + 1u < count; ++index) {
        if (strcmp(argv[index], first) == 0 &&
            strcmp(argv[index + 1], second) == 0) {
            return true;
        }
    }
    return false;
}

static size_t count_arg(size_t count, const char *needle)
{
    size_t found = 0u;

    for (size_t index = 0u; index < count; ++index) {
        if (strcmp(argv[index], needle) == 0) {
            ++found;
        }
    }
    return found;
}

/* Rebuild into the shared argv/storage; every role test compares the
 * argv the library would actually spawn. */
static size_t build(const krtsp_args_request *request)
{
    return krtsp_build_argv(request, argv, KRTSP_ARGV_MAX, storage,
                            sizeof(storage));
}

static bool
test_defaults(void)
{
    krtsp_args_request request;
    size_t count;

    krtsp_args_request_init(&request);
    CHECK(request.low_latency);
    CHECK(!request.strict_decode);
    CHECK(request.pixfmt == KRTSP_PIXFMT_RGBA);
    CHECK(!request.legacy_timeout_flag);

    request.url = sample_url;
    count = krtsp_build_argv(&request, argv, KRTSP_ARGV_MAX, storage,
                             sizeof(storage));
    CHECK(count > 0u);
    CHECK(argv[count] == NULL);
    CHECK(strcmp(argv[0], "ffmpeg") == 0);

    /* The robustness flags are not optional; a camera fleet finds every
     * one of them eventually. */
    CHECK(has_pair(count, "-rtsp_transport", "tcp"));
    CHECK(has_pair(count, "-timeout", "10000000"));
    CHECK(has_pair(count, "-fflags", "+genpts+discardcorrupt+nobuffer"));
    CHECK(count_arg(count, "-fflags") == 1u);
    CHECK(has_pair(count, "-avoid_negative_ts", "make_zero"));
    CHECK(has_pair(count, "-threads", "2"));
    CHECK(!has_arg(count, "-err_detect:v"));
    CHECK(has_arg(count, "-nostdin"));

    /* Display, not recording: low latency on, no wallclock timestamps. */

    CHECK(has_pair(count, "-flags", "low_delay"));
    CHECK(!has_arg(count, "-use_wallclock_as_timestamps"));

    CHECK(has_pair(count, "-filter_threads", "1"));
    CHECK(has_pair(count, "-threads:v", "1"));
    /* The consumer is a framebuffer presenter, not a detector. */
    CHECK(has_pair(count, "-f", "rawvideo"));
    CHECK(has_pair(count, "-pix_fmt", "rgba"));
    CHECK(has_arg(count, "-an"));
    CHECK(strcmp(argv[count - 1u], "-") == 0);

    /* The URL appears exactly once, and only as the -i operand. */
    CHECK(count_arg(count, sample_url) == 1u);
    CHECK(has_pair(count, "-i", sample_url));
    return true;
}

/*
 * A local input is not a camera and must not be handed camera options.
 *
 * ffmpeg exits 1 on a demuxer option the demuxer does not have, so the
 * unconditional -rtsp_transport meant a file could never be a source -
 * and a recording standing in for a camera is how everything built on
 * this gets tested without hardware.
 */
static bool
test_a_local_file_is_not_given_rtsp_options(void)
{
    krtsp_args_request request;
    size_t count;

    /* Reusing a request must not seek the next file to an earlier offset. */
    request.seek_seconds = 3600;
    krtsp_args_request_init(&request);
    request.url = "/srv/footage/yesterday.mkv";
    count = krtsp_build_argv(&request, argv, KRTSP_ARGV_MAX, storage,
                             sizeof(storage));
    CHECK(count > 0u);
    CHECK(!has_arg(count, "-rtsp_transport"));
    CHECK(!has_arg(count, "-timeout"));
    CHECK(!has_arg(count, "-stimeout"));
    CHECK(!has_arg(count, "-user_agent"));
    /* Paced by default, so the ring sees it at the rate it was shot. */
    CHECK(has_arg(count, "-re"));
    CHECK(!has_arg(count, "-ss"));
    /* Everything that is not RTSP-specific still applies. */
    CHECK(has_pair(count, "-fflags", "+genpts+discardcorrupt"));
    CHECK(has_pair(count, "-avoid_negative_ts", "make_zero"));
    CHECK(has_pair(count, "-i", "/srv/footage/yesterday.mkv"));

    /* And scanning a file wants it as fast as it will go. */
    request.realtime = false;
    count = krtsp_build_argv(&request, argv, KRTSP_ARGV_MAX, storage,
                             sizeof(storage));
    CHECK(count > 0u);
    CHECK(!has_arg(count, "-re"));

    /* Seeking into a recording: before -i, and pacing still applies. */
    krtsp_args_request_init(&request);
    request.url = "/srv/footage/yesterday.mkv";
    request.seek_seconds = 900;
    count = krtsp_build_argv(&request, argv, KRTSP_ARGV_MAX, storage,
                             sizeof(storage));
    CHECK(has_pair(count, "-ss", "900"));
    CHECK(has_arg(count, "-re"));
    {
        /* Before the input, or ffmpeg decodes everything up to the offset
         * and throws it away - nine hours of work for a nine-hour-old
         * moment. */
        size_t seek = 0u;
        size_t input = 0u;

        for (size_t i = 0u; i < count; i++) {
            if (strcmp(argv[i], "-ss") == 0) { seek = i; }
            if (strcmp(argv[i], "-i") == 0) { input = i; }
        }
        CHECK(seek > 0u && input > 0u && seek < input);
    }
    /* A camera has no beginning to seek from. */
    krtsp_args_request_init(&request);
    request.url = "rtsp://camera.example/stream";
    request.seek_seconds = 900;
    count = krtsp_build_argv(&request, argv, KRTSP_ARGV_MAX, storage,
                             sizeof(storage));
    CHECK(!has_arg(count, "-ss"));

    /* rtsps is still a camera, when its certificate is explicitly left
     * unchecked; a checked one is given as its relay's rtsp:// URL. */
    {
        krtsp_tls_policy insecure;

        krtsp_tls_policy_init(&insecure);
        insecure.mode = KRTSP_TLS_INSECURE;
        krtsp_args_request_init(&request);
        request.url = "rtsps://camera.example/stream";
        request.tls = &insecure;
        count = krtsp_build_argv(&request, argv, KRTSP_ARGV_MAX, storage,
                                 sizeof(storage));
        CHECK(has_pair(count, "-rtsp_transport", "tcp"));
        CHECK(!has_arg(count, "-re"));
    }
    return true;
}

/*
 * FFmpeg's RTSPS ignores tls_verify, so the builder must never hand it a
 * checked rtsps:// stream, and a plain rtsp:// input (a relay, or a camera
 * that might redirect) must not be able to open TLS of its own.
 */
static bool
test_tls_inputs_follow_the_policy(void)
{
    krtsp_args_request request;
    krtsp_tls_policy policy;
    char directory[] = "/tmp/krtsp-tls-args-XXXXXX";
    char path[128];
    char body[2048];
    FILE *file;
    size_t count;
    size_t length;

    CHECK(mkdtemp(directory) != NULL);
    (void)snprintf(path, sizeof(path), "%s/in.ffconcat", directory);

    /* rtsps:// under the default, VERIFY or PIN: refused, on argv and in a
     * manifest alike. */
    krtsp_args_request_init(&request);
    request.url = "rtsps://cam1:secret@example.invalid/stream";
    CHECK(build(&request) == 0u);
    CHECK(!krtsp_write_input_file(&request, path));
    CHECK(access(path, F_OK) != 0);
    krtsp_tls_policy_init(&policy);
    request.tls = &policy;
    CHECK(build(&request) == 0u);
    policy.mode = KRTSP_TLS_PIN;
    CHECK(build(&request) == 0u);
    request.input_file = "/dev/stdin";
    CHECK(build(&request) == 0u);
    /* Only the explicit opt-out reaches FFmpeg, and then with TLS allowed. */
    policy.mode = KRTSP_TLS_INSECURE;
    count = build(&request);
    CHECK(count > 0u);
    CHECK(has_pair(count, "-protocol_whitelist",
                   "file,rtsp,rtsps,tcp,udp,rtp,tls,crypto"));

    /* A relayed stream: plain RTSP to loopback, no TLS protocol at all. */
    krtsp_tls_policy_init(&policy);
    request.url = "rtsp://cam1:secret@127.0.0.1:40000/stream";
    request.input_file = "/dev/stdin";
    count = build(&request);
    CHECK(count > 0u);
    CHECK(has_pair(count, "-protocol_whitelist", "file,rtsp,tcp,udp,rtp"));
    request.url = "rtsp://127.0.0.1:40000/stream";
    request.input_file = NULL;
    count = build(&request);
    CHECK(count > 0u);
    CHECK(has_pair(count, "-protocol_whitelist", "rtsp,tcp,udp,rtp"));
    CHECK(has_pair(count, "-i", "rtsp://127.0.0.1:40000/stream"));

    /* https:// is checked by FFmpeg's HTTP stack, which honours these. */
    request.url = "https://example.invalid/live.mjpeg";
    (void)snprintf(policy.ca_file, sizeof(policy.ca_file), "/tmp/ca.pem");
    count = build(&request);
    CHECK(count > 0u);
    CHECK(has_pair(count, "-tls_verify", "1"));
    CHECK(has_pair(count, "-ca_file", "/tmp/ca.pem"));
    request.url = "https://cam1:secret@example.invalid/live.mjpeg";
    CHECK(krtsp_write_input_file(&request, path));
    file = fopen(path, "r");
    CHECK(file != NULL);
    length = fread(body, 1u, sizeof(body) - 1u, file);
    (void)fclose(file);
    body[length] = '\0';
    (void)unlink(path);
    CHECK(strstr(body, "option tls_verify 1\n") != NULL);
    CHECK(strstr(body, "option ca_file /tmp/ca.pem\n") != NULL);
    policy.mode = KRTSP_TLS_INSECURE;
    request.url = "https://example.invalid/live.mjpeg";
    count = build(&request);
    CHECK(count > 0u);
    CHECK(!has_arg(count, "-tls_verify"));
    /* Pinning is not something FFmpeg's HTTPS can do. */
    policy.mode = KRTSP_TLS_PIN;
    CHECK(build(&request) == 0u);
    (void)rmdir(directory);
    return true;
}

static bool
test_pixel_format_follows_the_consumer(void)
{
    krtsp_args_request request;
    size_t count;

    /* soft-raster's canvas is 0xAARRGGBB, which on little-endian is the
     * byte order B,G,R,A - so a frame headed for sr_canvas_wrap() must be
     * bgra.  Hardcoding either format gives a program that looks right in
     * one mode and channel-swapped in the other. */
    krtsp_args_request_init(&request);
    request.url = sample_url;
    request.pixfmt = KRTSP_PIXFMT_BGRA;
    count = krtsp_build_argv(&request, argv, KRTSP_ARGV_MAX, storage,
                             sizeof(storage));
    CHECK(count > 0u);
    CHECK(has_pair(count, "-pix_fmt", "bgra"));
    CHECK(!has_pair(count, "-pix_fmt", "rgba"));
    return true;
}

static bool
test_scale_and_fps(void)
{
    krtsp_args_request request;
    size_t count;

    krtsp_args_request_init(&request);
    request.url = sample_url;

    /* Neither: no filter at all. */
    count = krtsp_build_argv(&request, argv, KRTSP_ARGV_MAX, storage,
                             sizeof(storage));
    CHECK(count > 0u);
    CHECK(!has_arg(count, "-vf"));

    /* Scale only. */
    request.width = 320;
    request.height = 180;
    count = krtsp_build_argv(&request, argv, KRTSP_ARGV_MAX, storage,
                             sizeof(storage));
    CHECK(count > 0u);
    CHECK(has_pair(count, "-vf", "scale=320:180"));

    /* Scale and cap. */
    request.fps_cap = 10;
    count = krtsp_build_argv(&request, argv, KRTSP_ARGV_MAX, storage,
                             sizeof(storage));
    CHECK(count > 0u);
    CHECK(has_pair(count, "-vf", "scale=320:180,fps=10"));

    /* Cap only. */
    request.width = 0;
    request.height = 0;
    count = krtsp_build_argv(&request, argv, KRTSP_ARGV_MAX, storage,
                             sizeof(storage));
    CHECK(count > 0u);
    CHECK(has_pair(count, "-vf", "fps=10"));
    return true;
}

static bool
test_strict_decode(void)
{
    krtsp_args_request request;
    krtsp_args_request_init(&request);
    request.url = sample_url;
    request.strict_decode = true;
    request.record_dir = "/tmp/rec";

    const unsigned modes[] = {KRTSP_ROLE_DECODE, KRTSP_ROLE_RECORD,
                              KRTSP_ROLE_DECODE | KRTSP_ROLE_RECORD};
    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); ++i) {
        request.roles = modes[i];
        size_t count = build(&request);
        CHECK(count > 0u);
        size_t input = 0;
        while (input < count && strcmp(argv[input], "-i") != 0) ++input;
        CHECK(input < count);
        if (request.roles & KRTSP_ROLE_DECODE) {
            CHECK(has_pair(input, "-threads", "1"));
            CHECK(has_pair(input, "-err_detect:v", "explode"));
            CHECK(count_arg(count, "-err_detect:v") == 1u);
        } else {
            CHECK(!has_arg(count, "-err_detect:v"));
            CHECK(has_pair(input, "-threads", "2"));
        }
        if (request.roles & KRTSP_ROLE_RECORD) CHECK(has_pair(count, "-c", "copy"));
    }
    return true;
}

static bool
test_low_latency_off(void)
{
    krtsp_args_request request;
    size_t count;

    krtsp_args_request_init(&request);
    request.url = sample_url;
    request.low_latency = false;
    count = krtsp_build_argv(&request, argv, KRTSP_ARGV_MAX, storage,
                             sizeof(storage));
    CHECK(count > 0u);
    CHECK(!has_pair(count, "-fflags", "nobuffer"));
    CHECK(!has_pair(count, "-flags", "low_delay"));
    /* The robustness fflags survive; only the latency pair goes. */
    CHECK(has_pair(count, "-fflags", "+genpts+discardcorrupt"));
    return true;
}

static bool
test_legacy_timeout_flag(void)
{
    krtsp_args_request request;
    size_t count;

    /* ffmpeg renamed this at libavformat 59.  The reference install runs
     * a different build from the development machine, so it has to be
     * selectable rather than assumed. */
    krtsp_args_request_init(&request);
    request.url = sample_url;
    request.legacy_timeout_flag = true;
    count = krtsp_build_argv(&request, argv, KRTSP_ARGV_MAX, storage,
                             sizeof(storage));
    CHECK(count > 0u);
    CHECK(has_pair(count, "-stimeout", "10000000"));
    CHECK(!has_arg(count, "-timeout"));
    return true;
}

static bool
test_rejections(void)
{
    krtsp_args_request request;
    char small_storage[16];
    char *small_argv[4];

    krtsp_args_request_init(&request);

    /* No URL. */
    CHECK(krtsp_build_argv(&request, argv, KRTSP_ARGV_MAX, storage,
                           sizeof(storage)) == 0u);
    request.url = "";
    CHECK(krtsp_build_argv(&request, argv, KRTSP_ARGV_MAX, storage,
                           sizeof(storage)) == 0u);

    /* A half-specified scale silently changes aspect ratio, and the
     * caller sizes frame buffers from these numbers. */
    request.url = sample_url;
    request.width = 320;
    request.height = 0;
    CHECK(krtsp_build_argv(&request, argv, KRTSP_ARGV_MAX, storage,
                           sizeof(storage)) == 0u);

    /* Negatives. */
    request.width = -1;
    request.height = -1;
    CHECK(krtsp_build_argv(&request, argv, KRTSP_ARGV_MAX, storage,
                           sizeof(storage)) == 0u);
    request.width = 0;
    request.height = 0;
    request.fps_cap = -5;
    CHECK(krtsp_build_argv(&request, argv, KRTSP_ARGV_MAX, storage,
                           sizeof(storage)) == 0u);
    request.fps_cap = 0;

    /* Insufficient capacity fails rather than truncating: a truncated
     * argv is a subtly wrong ffmpeg invocation, not an obvious error. */
    CHECK(krtsp_build_argv(&request, small_argv, 4u, storage,
                           sizeof(storage)) == 0u);
    CHECK(krtsp_build_argv(&request, argv, KRTSP_ARGV_MAX, small_storage,
                           sizeof(small_storage)) == 0u);

    /* NULL arguments. */
    CHECK(krtsp_build_argv(NULL, argv, KRTSP_ARGV_MAX, storage,
                           sizeof(storage)) == 0u);
    CHECK(krtsp_build_argv(&request, NULL, KRTSP_ARGV_MAX, storage,
                           sizeof(storage)) == 0u);
    CHECK(krtsp_build_argv(&request, argv, KRTSP_ARGV_MAX, NULL,
                           sizeof(storage)) == 0u);
    return true;
}

static bool
test_url_redaction(void)
{
    char out[256];

    /* The password must not survive; the username may, because knowing
     * which account a camera uses is useful in a log and is not the
     * secret. */
    CHECK(krtsp_url_redact(sample_url, out, sizeof(out)));
    CHECK(strstr(out, "hunter2") == NULL);
    CHECK(strstr(out, "operator") != NULL);
    CHECK(strstr(out, "203.0.113.9") != NULL);
    CHECK(strcmp(out, "rtsp://operator:***@203.0.113.9:554/ch1") == 0);

    /* Userinfo with no password. */
    CHECK(krtsp_url_redact("rtsp://admin@203.0.113.9/1", out, sizeof(out)));
    CHECK(strcmp(out, "rtsp://admin@203.0.113.9/1") == 0);

    /* No userinfo at all: unchanged. */
    CHECK(krtsp_url_redact("rtsp://203.0.113.9:554/live", out, sizeof(out)));
    CHECK(strcmp(out, "rtsp://203.0.113.9:554/live") == 0);

    /* A password containing an @ must not end the userinfo early - the
     * LAST @ inside the authority is the delimiter.  Using the first one
     * leaks the tail of the password into what looks like the host, so
     * assert on every fragment, not just the whole string: checking only
     * for "p@ss" passes against an implementation that emits
     * "rtsp://u:***@ss@203.0.113.9/1". */
    CHECK(krtsp_url_redact("rtsp://u:p@ss@203.0.113.9/1", out, sizeof(out)));
    CHECK(strcmp(out, "rtsp://u:***@203.0.113.9/1") == 0);
    CHECK(strstr(out, "p@ss") == NULL);
    CHECK(strstr(out, "ss") == NULL);

    /* An '@' in the path is not userinfo and must not be treated as a
     * delimiter. */
    CHECK(krtsp_url_redact("rtsp://203.0.113.9/live@2", out, sizeof(out)));
    CHECK(strcmp(out, "rtsp://203.0.113.9/live@2") == 0);

    /* Userinfo plus an '@' later in the path. */
    CHECK(krtsp_url_redact("rtsp://u:pw@203.0.113.9/a@b", out, sizeof(out)));
    CHECK(strcmp(out, "rtsp://u:***@203.0.113.9/a@b") == 0);
    CHECK(strstr(out, "pw") == NULL);

    /* Too small: empty, never a truncated prefix that might still show
     * the start of a password. */
    CHECK(!krtsp_url_redact(sample_url, out, 8u));
    CHECK(out[0] == '\0');

    CHECK(!krtsp_url_redact(NULL, out, sizeof(out)));
    CHECK(out[0] == '\0');
    return true;
}

static bool
test_password_escaping(void)
{
    char out[512];

    /* An unescaped '@' in a password ends the userinfo early: ffmpeg
     * parses "ss@203.0.113.9" as the host and reports a connection error
     * naming somewhere that does not exist.  That reads as a network
     * fault, which is why this has to be handled rather than diagnosed. */
    CHECK(krtsp_url_escape_password("rtsp://u:p@ss@203.0.113.9/1", out,
                                    sizeof(out)));
    CHECK(strcmp(out, "rtsp://u:p%40ss@203.0.113.9/1") == 0);

    /* ':' is recoverable: the first ':' in the authority separates user
     * from password, so any later one is part of the password. */
    CHECK(krtsp_url_escape_password("rtsp://u:a:b@203.0.113.9/1", out,
                                    sizeof(out)));
    CHECK(strcmp(out, "rtsp://u:a%3Ab@203.0.113.9/1") == 0);

    /*
     * '/' '?' and '#' are NOT recoverable, and pretending otherwise
     * would be worse than leaving them alone.  Each ends the authority,
     * so "rtsp://u:a/b@host/1" genuinely parses as user "u", no
     * password, host "u", path "/b@host/1" - Python's urlsplit and every
     * other conforming parser agree.  No amount of cleverness can tell
     * that apart from a URL that really does have a path.
     *
     * So the URL is passed through unchanged and the operator must
     * percent-encode those characters in the configuration file.  The
     * alternative - scanning for the last '@' anywhere in the string -
     * misparses "rtsp://host:554/live@2" as a password of "554/live",
     * which is a real URL shape.
     */
    CHECK(krtsp_url_escape_password("rtsp://u:a/b@203.0.113.9/1", out,
                                    sizeof(out)));
    CHECK(strcmp(out, "rtsp://u:a/b@203.0.113.9/1") == 0);
    CHECK(krtsp_url_escape_password("rtsp://u:a?c@203.0.113.9/1", out,
                                    sizeof(out)));
    CHECK(strcmp(out, "rtsp://u:a?c@203.0.113.9/1") == 0);

    /* A host:port followed by a path containing '@' must never be read
     * as userinfo. */
    CHECK(krtsp_url_escape_password("rtsp://host:554/live@2", out,
                                    sizeof(out)));
    CHECK(strcmp(out, "rtsp://host:554/live@2") == 0);

    /* Unreserved characters are left alone, so an ordinary password stays
     * readable in a process listing and in a log. */
    CHECK(krtsp_url_escape_password("rtsp://u:Aa0-._~@203.0.113.9/1", out,
                                    sizeof(out)));
    CHECK(strcmp(out, "rtsp://u:Aa0-._~@203.0.113.9/1") == 0);

    /* A space becomes %20, not '+': in userinfo a '+' is a literal plus,
     * so form encoding would silently change the password. */
    CHECK(krtsp_url_escape_password("rtsp://u:a b@203.0.113.9/1", out,
                                    sizeof(out)));
    CHECK(strcmp(out, "rtsp://u:a%20b@203.0.113.9/1") == 0);

    /* Configuration must percent-encode '/', '?' and '#'.  Preserve valid
     * triplets: encoding '%' again silently changes the actual password. */
    CHECK(krtsp_url_escape_password(
        "rtsp://u:a%2Fb%3Fc%23d@203.0.113.9/1", out, sizeof(out)));
    CHECK(strcmp(out,
                 "rtsp://u:a%2Fb%3Fc%23d@203.0.113.9/1") == 0);
    /* A malformed triplet is a literal percent and must still be escaped. */
    CHECK(krtsp_url_escape_password("rtsp://u:a%2G@203.0.113.9/1", out,
                                    sizeof(out)));
    CHECK(strcmp(out, "rtsp://u:a%252G@203.0.113.9/1") == 0);

    /* Nothing to do when there is no password, or no userinfo at all. */
    CHECK(krtsp_url_escape_password("rtsp://admin@203.0.113.9/1", out,
                                    sizeof(out)));
    CHECK(strcmp(out, "rtsp://admin@203.0.113.9/1") == 0);
    CHECK(krtsp_url_escape_password("rtsp://203.0.113.9/live", out,
                                    sizeof(out)));
    CHECK(strcmp(out, "rtsp://203.0.113.9/live") == 0);

    /* An '@' in the path is not userinfo. */
    CHECK(krtsp_url_escape_password("rtsp://203.0.113.9/live@2", out,
                                    sizeof(out)));
    CHECK(strcmp(out, "rtsp://203.0.113.9/live@2") == 0);

    /* Too small fails empty rather than emitting a half-escaped URL,
     * which would connect somewhere unintended. */
    CHECK(!krtsp_url_escape_password("rtsp://u:p@ss@203.0.113.9/1", out, 12u));
    CHECK(out[0] == '\0');
    CHECK(!krtsp_url_escape_password(NULL, out, sizeof(out)));
    return true;
}

static bool
test_argv_escapes_the_url(void)
{
    krtsp_args_request request;
    size_t count;
    bool found = false;

    /* The builder must apply escaping itself: a caller that forgets gets
     * a confusing connection error rather than an obvious mistake. */
    krtsp_args_request_init(&request);
    request.url = "rtsp://u:p@ss@203.0.113.9:554/ch1";
    count = krtsp_build_argv(&request, argv, KRTSP_ARGV_MAX, storage,
                             sizeof(storage));
    CHECK(count > 0u);
    CHECK(has_pair(count, "-i", "rtsp://u:p%40ss@203.0.113.9:554/ch1"));

    /* The raw form must not survive anywhere in the argv. */
    for (size_t index = 0u; index < count; ++index) {
        if (strcmp(argv[index], request.url) == 0) {
            found = true;
        }
    }
    CHECK(!found);
    return true;
}

/* The record sink exists so one ffmpeg, on one RTSP session, can feed a
 * viewer and write an archive.  These pin the argv it produces. */
static bool
test_record_role_adds_a_copy_sink(void)
{
    krtsp_args_request request;
    size_t count;

    krtsp_args_request_init(&request);
    request.url = sample_url;
    request.width = 640;
    request.height = 360;
    request.roles = (unsigned)KRTSP_ROLE_DECODE | (unsigned)KRTSP_ROLE_RECORD;
    request.record_dir = "/tmp/rec";
    count = build(&request);
    CHECK(count > 0u);

    size_t shifts = 0u;
    bool input = false, after_raw = false;
    for (size_t i = 0; i < count; i++) {
        if (!strcmp(argv[i], "-i")) input = true;
        if (!strcmp(argv[i], "-")) after_raw = true;
        if (!strcmp(argv[i], "-avoid_negative_ts")) {
            CHECK(input && (shifts == 0u || after_raw));
            shifts++;
        }
    }
    CHECK(shifts == 2u);
    /* Both sinks on one input: the decode pipe survives untouched... */
    CHECK(has_pair(count, "-f", "rawvideo"));
    CHECK(has_arg(count, "-"));
    /* ...and the archive copies rather than re-encodes, which is the
     * whole point: re-encoding at the same resolution measurably
     * produces larger files for a core's worth of CPU. */
    CHECK(has_pair(count, "-c", "copy"));
    CHECK(has_pair(count, "-f", "segment"));
    CHECK(has_pair(count, "-segment_time", "10"));
    CHECK(has_pair(count, "-reset_timestamps", "1"));
    CHECK(has_pair(count, "-strftime", "1"));
    CHECK(has_pair(count, "-map", "0:v"));
    /* one input only, so exactly one -i */
    CHECK(count_arg(count, "-i") == 1u);
    return true;
}

static bool
test_record_only_never_decodes(void)
{
    krtsp_args_request request;
    size_t count;

    krtsp_args_request_init(&request);
    request.url = sample_url;
    request.roles = (unsigned)KRTSP_ROLE_RECORD;
    request.record_dir = "/tmp/rec";
    count = build(&request);
    CHECK(count > 0u);

    /* No decode sink at all: this camera costs I/O and nothing else. */
    CHECK(!has_pair(count, "-f", "rawvideo"));
    CHECK(!has_arg(count, "-pix_fmt"));
    CHECK(!has_arg(count, "-vf"));
    CHECK(has_pair(count, "-f", "segment"));

    /* Low-latency input flags trade buffering for promptness, which an
     * archive has no use for and something to lose by. */
    CHECK(!has_pair(count, "-fflags", "nobuffer"));
    CHECK(!has_pair(count, "-flags", "low_delay"));
    return true;
}

static bool
test_record_audio_and_container(void)
{
    krtsp_args_request request;
    size_t count;

    krtsp_args_request_init(&request);
    request.url = sample_url;
    request.roles = (unsigned)KRTSP_ROLE_RECORD;
    request.record_dir = "/tmp/rec";
    count = build(&request);
    CHECK(count > 0u);
    /* Video only by default: pairing audio with the wrong container fails
     * the whole process rather than just the audio. */
    CHECK(has_pair(count, "-map", "0:v"));
    CHECK(!has_pair(count, "-map", "0:a?"));
    /* Default pattern is Matroska and flat, both deliberately: mp4 cannot
     * mux the pcm_alaw these cameras carry, and a flat pattern needs no
     * directory creation, which not every ffmpeg can do. */
    CHECK(has_arg(count, "/tmp/rec/%Y-%m-%d_%H.%M.%S.mkv"));

    CHECK(!has_arg(count, "-copyinkf:a"));
    CHECK(!has_arg(count, "-max_interleave_delta"));
    request.record_audio = true;
    count = build(&request);
    CHECK(count > 0u);
    /* '?' so a camera without an audio track still records. */
    CHECK(has_pair(count, "-map", "0:a?"));
    CHECK(has_arg(count, "-copyinkf:a"));
    CHECK(has_pair(count, "-max_interleave_delta", "500000"));
    CHECK(has_pair(count, "-segment_format_options",
                   "cluster_time_limit=500:flush_packets=1:max_interleave_delta=500000"));

    request.record_pattern = "%Y/%m/%d.mkv";
    request.segment_seconds = 30;
    count = build(&request);
    CHECK(count > 0u);
    CHECK(has_arg(count, "/tmp/rec/%Y/%m/%d.mkv"));
    CHECK(has_pair(count, "-segment_time", "30"));
    return true;
}

/* -strftime_mkdir does not exist in every ffmpeg - 5.1 lacks it - and
 * passing a flag the binary does not know fails the spawn outright.  It
 * is emitted only when the caller reports the binary has it. */
static bool
test_segment_mkdir_is_opt_in(void)
{
    krtsp_args_request request;
    size_t count;

    krtsp_args_request_init(&request);
    request.url = sample_url;
    request.roles = (unsigned)KRTSP_ROLE_RECORD;
    request.record_dir = "/tmp/rec";
    count = build(&request);
    CHECK(count > 0u);
    CHECK(!has_arg(count, "-strftime_mkdir"));

    request.segment_mkdir = true;
    count = build(&request);
    CHECK(count > 0u);
    CHECK(has_pair(count, "-strftime_mkdir", "1"));
    return true;
}

/* The archive's timestamp fill is a setts bitstream filter on the
 * segment output only, after the stream copy is chosen and before the
 * muxer; ffmpeg before 4.4 lacks the filter, so it is opt-in. */
static bool
test_timestamp_fill_is_opt_in(void)
{
    krtsp_args_request request;
    size_t count;
    size_t bsf = 0u, copy = 0u, muxer = 0u;

    krtsp_args_request_init(&request);
    request.url = sample_url;
    request.roles = (unsigned)KRTSP_ROLE_RECORD;
    request.record_dir = "/tmp/rec";
    count = build(&request);
    CHECK(count > 0u);
    CHECK(!has_arg(count, "-bsf:v"));

    request.record_fill_timestamps = true;
    count = build(&request);
    CHECK(count > 0u);
    for (size_t i = 0u; i + 1u < count; i++) {
        if (strcmp(argv[i], "-c") == 0 && strcmp(argv[i + 1], "copy") == 0) copy = i;
        if (strcmp(argv[i], "-bsf:v") == 0) bsf = i;
        if (strcmp(argv[i], "-f") == 0 && strcmp(argv[i + 1], "segment") == 0) muxer = i;
    }
    CHECK(copy > 0u && bsf > copy && muxer > bsf);
    CHECK(strcmp(argv[bsf + 1],
                 "setts=pts=if(eq(PTS\\,NOPTS)\\,if(eq(DTS\\,NOPTS)\\,"
                 "if(eq(PREV_OUTPTS\\,NOPTS)\\,0\\,PREV_OUTPTS+1)\\,DTS)\\,PTS)") == 0);
    return true;
}

static bool
test_segment_list_is_opt_in(void)
{
    krtsp_args_request request;
    size_t count;

    krtsp_args_request_init(&request);
    request.url = sample_url;
    request.roles = (unsigned)KRTSP_ROLE_RECORD;
    request.record_dir = "/tmp/rec";
    count = build(&request);
    CHECK(count > 0u);
    CHECK(!has_arg(count, "-segment_list"));

    request.segment_list = "/tmp/rec/.segments";
    count = build(&request);
    CHECK(count > 0u);
    CHECK(has_pair(count, "-segment_list", "/tmp/rec/.segments"));
    /* Bounded: a supervisor stats this for liveness, and it must not grow
     * without limit over a month of uptime. */
    CHECK(has_pair(count, "-segment_list_size", "8"));
    CHECK(has_pair(count, "-segment_list_flags", "+live"));
    return true;
}

static bool
test_role_rejections(void)
{
    krtsp_args_request request;

    krtsp_args_request_init(&request);
    request.url = sample_url;
    request.width = 640;
    request.height = 360;

    /* A recording sink with nowhere to write would spawn a process
     * guaranteed to fail; refusing reports it as the configuration error
     * it is. */
    request.roles = (unsigned)KRTSP_ROLE_RECORD;
    request.record_dir = NULL;
    CHECK(build(&request) == 0u);
    request.record_dir = "";
    CHECK(build(&request) == 0u);

    request.record_dir = "/tmp/rec";
    request.segment_seconds = -1;
    CHECK(build(&request) == 0u);
    request.segment_seconds = 0;

    /* An unknown role bit is a caller error, not something to ignore. */
    request.roles = 0x80u;
    CHECK(build(&request) == 0u);

    /* Zero means decode, which is what every caller predating the record
     * sink asked for. */
    request.roles = 0u;
    CHECK(build(&request) > 0u);
    CHECK(has_pair(build(&request), "-f", "rawvideo"));
    return true;
}

typedef bool (*test_function)(void);

static bool
test_input_file_keeps_the_url_off_argv(void)
{
    krtsp_args_request request;
    char directory[] = "/tmp/krtsp-test-XXXXXX";
    char path[128];
    char body[1024];
    struct stat info;
    FILE *file;
    size_t count;
    size_t length;

    CHECK(krtsp_url_has_userinfo(sample_url));
    CHECK(!krtsp_url_has_userinfo("rtsp://203.0.113.9/ch1"));
    CHECK(mkdtemp(directory) != NULL);
    (void)snprintf(path, sizeof(path), "%s/in.ffconcat", directory);
    krtsp_args_request_init(&request);
    request.url = "rtsp://operator:it's@1/x@203.0.113.9:554/ch1";
    CHECK(krtsp_write_input_file(&request, path));
    CHECK(stat(path, &info) == 0);
    CHECK((info.st_mode & 0777) == 0600);
    file = fopen(path, "r");
    CHECK(file != NULL);
    length = fread(body, 1u, sizeof(body) - 1u, file);
    (void)fclose(file);
    body[length] = '\0';
    (void)unlink(path);
    (void)rmdir(directory);
    CHECK(strncmp(body, "ffconcat version 1.0\n", 21) == 0);
    CHECK(strstr(body, "file 'rtsp://operator:it%27s@") != NULL);
    CHECK(strstr(body, "option rtsp_transport tcp\n") != NULL);
    CHECK(strstr(body, "option timeout 10000000\n") != NULL);
    CHECK(strstr(body, "fpsprobesize") == NULL);

    request.url = sample_url;
    request.input_file = "/run/user/1/kilix-rtsp/1-0.ffconcat";
    count = build(&request);
    CHECK(count > 0u);
    for (size_t index = 0u; index < count; ++index) {
        CHECK(strstr(argv[index], "hunter2") == NULL);
        CHECK(strstr(argv[index], "203.0.113.9") == NULL);
    }
    CHECK(has_pair(count, "-f", "concat"));
    CHECK(has_pair(count, "-i", "/run/user/1/kilix-rtsp/1-0.ffconcat"));
    CHECK(!has_arg(count, "-rtsp_transport"));
    return true;
}

static bool
test_numbered_rtsp_probe(void)
{
    krtsp_args_request request;
    char directory[] = "/tmp/krtsp-probe-XXXXXX";
    char path[128];
    char body[1024];
    size_t count, length, probe, input;
    FILE *file;

    krtsp_args_request_init(&request);
    request.url = sample_url;
    request.roles = KRTSP_ROLE_RECORD;
    request.record_dir = "/tmp/recordings";
    count = build(&request);
    CHECK(count > 0u && !has_arg(count, "-fpsprobesize"));

    request.record_session = "recording";
    count = build(&request);
    CHECK(count > 0u && has_pair(count, "-fpsprobesize", "2"));
    CHECK(has_pair(count, "-c", "copy"));
    CHECK(!has_arg(count, "-analyzeduration"));

    /* Check the input inside the manifest and its outer demuxer.
     * Exercise the argument budget with both output sinks enabled. */
    CHECK(mkdtemp(directory) != NULL);
    (void)snprintf(path, sizeof(path), "%s/source.ffconcat", directory);
    request.input_file = path;
    request.roles |= KRTSP_ROLE_DECODE;
    request.width = 640;
    request.height = 360;
    request.letterbox = true;
    request.strict_decode = true;
    request.frame_timestamps = "pipe:3";
    request.record_fill_timestamps = true;
    request.record_audio = true;
    request.segment_list = "/tmp/recordings/.segments";
    CHECK(krtsp_write_input_file(&request, path));
    file = fopen(path, "r");
    CHECK(file != NULL);
    length = fread(body, 1u, sizeof(body) - 1u, file);
    CHECK(fclose(file) == 0);
    CHECK(unlink(path) == 0);
    CHECK(rmdir(directory) == 0);
    body[length] = '\0';
    CHECK(strstr(body, "option fpsprobesize 2\n") != NULL);
    CHECK(strstr(body, "analyzeduration") == NULL);
    count = build(&request);
    CHECK(count > 0u && has_pair(count, "-fpsprobesize", "2"));
    CHECK(count_arg(count, "-fpsprobesize") == 1u);
    CHECK(!has_arg(count, "-analyzeduration"));
    CHECK(has_pair(count, "-map", "0:a?"));
    CHECK(has_pair(count, "-c", "copy"));
    CHECK(has_pair(count, "-err_detect:v", "explode"));
    CHECK(has_pair(count, "-i", path));
    probe = input = count;
    for (size_t i = 0; i < count; ++i) {
        if (strcmp(argv[i], "-fpsprobesize") == 0) {
            probe = i;
        }
        if (strcmp(argv[i], "-i") == 0) {
            input = i;
        }
    }
    CHECK(probe < input && input < count);

    request.input_file = NULL;
    request.record_pattern = "fixed-%Y-%m-%d.mkv";
    count = build(&request);
    CHECK(count > 0u && !has_arg(count, "-fpsprobesize"));
    request.record_pattern = NULL;
    request.url = "http://example.invalid/feed";
    count = build(&request);
    CHECK(count > 0u && !has_arg(count, "-fpsprobesize"));
    request.url = "movie.mkv";
    count = build(&request);
    CHECK(count > 0u && !has_arg(count, "-fpsprobesize"));
    request.url = sample_url;
    request.roles = KRTSP_ROLE_DECODE;
    count = build(&request);
    CHECK(count > 0u && !has_arg(count, "-fpsprobesize"));
    return true;
}

static bool
test_log_text_is_redacted(void)
{
    char out[256];

    CHECK(krtsp_redact_text("Impossible to open 'rtsp://u:p@10.0.0.1:554/a'",
                            out, sizeof(out)));
    CHECK(strcmp(out, "Impossible to open 'rtsp://u:***@10.0.0.1:554/a'") == 0);
    CHECK(krtsp_redact_text("x rtsp://u:a@b@h/1 and rtsps://v:hunter2@h2/2\n",
                            out, sizeof(out)));
    CHECK(strstr(out, "hunter2") == NULL);
    CHECK(strstr(out, "a@b") == NULL);
    CHECK(strcmp(out, "x rtsp://u:***@h/1 and rtsps://v:***@h2/2\n") == 0);
    CHECK(krtsp_redact_text("rtsp://h:554/no-secret", out, sizeof(out)));
    CHECK(strcmp(out, "rtsp://h:554/no-secret") == 0);
    CHECK(krtsp_redact_text("plain text, no url", out, sizeof(out)));
    CHECK(strcmp(out, "plain text, no url") == 0);
    CHECK(!krtsp_redact_text("rtsp://u:p@h/x", out, 8u));
    CHECK(out[0] == '\0');
    return true;
}

static bool
test_frame_timestamps_are_opt_in(void)
{
    krtsp_args_request request;
    size_t count;
    size_t output = 0u;
    size_t stats = 0u;

    krtsp_args_request_init(&request);
    CHECK(request.frame_timestamps == NULL);
    request.url = "/tmp/clip.mkv";
    request.width = 640;
    request.height = 360;
    count = build(&request);
    CHECK(count > 0u);
    CHECK(!has_arg(count, "-fps_mode"));
    CHECK(!has_arg(count, "-stats_enc_pre:v"));

    /* The longest command line this library builds, with timestamps on,
     * still fits the documented bounds. */
    request.url = sample_url;
    request.fps_cap = 5;
    request.letterbox = true;
    request.roles = (unsigned)(KRTSP_ROLE_DECODE | KRTSP_ROLE_RECORD);
    request.strict_decode = true;
    request.record_dir = "/tmp/recordings";
    request.record_audio = true;
    request.segment_mkdir = true;
    request.segment_list = "/tmp/recordings/.segments";
    request.frame_timestamps = "pipe:3";
    count = build(&request);
    CHECK(count > 0u);
    CHECK(has_pair(count, "-fps_mode", "passthrough"));
    CHECK(has_pair(count, "-enc_time_base:v", "1/1000000"));
    CHECK(has_pair(count, "-stats_enc_pre:v", "pipe:3"));
    CHECK(has_pair(count, "-stats_enc_pre_fmt:v", "{n} {pts} {tb}"));
    /* Per-output options: they belong to the decode sink, ahead of its
     * "-", and never to the record sink after it. */
    for (size_t index = 0u; index < count; ++index) {
        if (strcmp(argv[index], "-") == 0) {
            output = index;
        } else if (strcmp(argv[index], "-stats_enc_pre:v") == 0) {
            stats = index;
        }
    }
    CHECK(output > 0u && stats > 0u && stats < output);
    CHECK(count_arg(count, "-fps_mode") == 1u);
    return true;
}

typedef struct test_case {
    const char *name;
    test_function function;
} test_case;

int
main(void)
{
    static const test_case tests[] = {
        {"defaults", test_defaults},
        {"a local file is not given rtsp options",
         test_a_local_file_is_not_given_rtsp_options},
        {"pixel format follows the consumer",
         test_pixel_format_follows_the_consumer},
        {"scale and fps", test_scale_and_fps},
        {"low latency off", test_low_latency_off},
        {"strict video decoding", test_strict_decode},
        {"legacy timeout flag", test_legacy_timeout_flag},
        {"rejections", test_rejections},
        {"record role adds a copy sink", test_record_role_adds_a_copy_sink},
        {"record only never decodes", test_record_only_never_decodes},
        {"record audio and container", test_record_audio_and_container},
        {"segment mkdir is opt in", test_segment_mkdir_is_opt_in},
        {"timestamp fill is opt in", test_timestamp_fill_is_opt_in},
        {"segment list is opt in", test_segment_list_is_opt_in},
        {"role rejections", test_role_rejections},
        {"url redaction", test_url_redaction},
        {"password escaping", test_password_escaping},
        {"argv escapes the url", test_argv_escapes_the_url},
        {"log text is redacted", test_log_text_is_redacted},
        {"numbered RTSP probe", test_numbered_rtsp_probe},
        {"input file keeps the url off argv",
         test_input_file_keeps_the_url_off_argv},
        {"frame timestamps are opt in", test_frame_timestamps_are_opt_in},
        {"tls inputs follow the policy", test_tls_inputs_follow_the_policy}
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
