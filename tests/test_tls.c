/*
 * Camera certificates are checked by the library, not by FFmpeg.
 *
 * A local TLS "camera" answers RTSP requests with 404 and counts what
 * reaches it.  The property under test is the one FFmpeg's own RTSPS
 * lacks: no application byte - no request, no credential - reaches a
 * server whose certificate is untrusted, issued for another host, or not
 * the pinned one, through the relay, the supervised source (decode and
 * record) or the probe.
 *
 * Real ffmpeg and ffprobe are used when they are on PATH; the stand-in
 * covers the same plumbing everywhere.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "kilix_rtsp.h"
#include "krtsp_exec.h"
#include "krtsp_probe.h"
#include "krtsp_tls_internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#define CHECK(condition)                                                      \
    do {                                                                      \
        if (!(condition)) {                                                   \
            (void)fprintf(stderr, "%s:%d: check failed: %s\n",                \
                          __FILE__, __LINE__, #condition);                    \
            return false;                                                     \
        }                                                                     \
    } while (false)

static char fixtures[PATH_MAX];

static const char *fixture(const char *name)
{
    static char paths[8][PATH_MAX + 64];
    static unsigned next;
    char *out = paths[next++ % 8u];

    (void)snprintf(out, PATH_MAX + 64, "%s/%s", fixtures, name);
    return out;
}

/* ------------------------------ the camera ------------------------------ */

typedef struct camera {
    int listener;
    unsigned port;
    SSL_CTX *context;
    pthread_t thread;
    atomic_bool stop;
    atomic_int handshakes;
    atomic_int requests;
    atomic_long application_bytes;
    pthread_mutex_t lock;
    char certificate[16];         /* fixture stem served next */
    char first_request[512];
} camera;

static SSL_CTX *server_context(const char *stem)
{
    SSL_CTX *context = SSL_CTX_new(TLS_server_method());
    char certificate[32];
    char key[32];

    (void)snprintf(certificate, sizeof(certificate), "%s.pem", stem);
    (void)snprintf(key, sizeof(key), "%s.key", stem);
    if (context == NULL ||
        SSL_CTX_use_certificate_file(context, fixture(certificate),
                                     SSL_FILETYPE_PEM) != 1 ||
        SSL_CTX_use_PrivateKey_file(context, fixture(key),
                                    SSL_FILETYPE_PEM) != 1) {
        SSL_CTX_free(context);
        return NULL;
    }
    return context;
}

static void serve(camera *cam, int fd)
{
    struct timeval timeout = {5, 0};
    char stem[16];
    SSL_CTX *context;
    SSL *ssl;
    char buffer[4096];
    size_t used = 0u;

    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    pthread_mutex_lock(&cam->lock);
    memcpy(stem, cam->certificate, sizeof(stem));
    pthread_mutex_unlock(&cam->lock);
    context = server_context(stem);
    ssl = context != NULL ? SSL_new(context) : NULL;
    if (ssl == NULL || SSL_set_fd(ssl, fd) != 1 || SSL_accept(ssl) != 1) {
        goto done;
    }
    atomic_fetch_add(&cam->handshakes, 1);
    for (;;) {
        int got = SSL_read(ssl, buffer + used, (int)(sizeof(buffer) - 1u - used));
        char *end;

        if (got <= 0) {
            break;
        }
        atomic_fetch_add(&cam->application_bytes, (long)got);
        used += (size_t)got;
        buffer[used] = '\0';
        while ((end = strstr(buffer, "\r\n\r\n")) != NULL) {
            const char *cseq = strstr(buffer, "CSeq:");
            char reply[128];
            size_t consumed = (size_t)(end + 4 - buffer);
            int length;

            pthread_mutex_lock(&cam->lock);
            if (cam->first_request[0] == '\0') {
                size_t line = strcspn(buffer, "\r\n");

                if (line >= sizeof(cam->first_request)) {
                    line = sizeof(cam->first_request) - 1u;
                }
                memcpy(cam->first_request, buffer, line);
                cam->first_request[line] = '\0';
            }
            pthread_mutex_unlock(&cam->lock);
            atomic_fetch_add(&cam->requests, 1);
            length = snprintf(reply, sizeof(reply),
                              "RTSP/1.0 404 Not Found\r\nCSeq: %d\r\n\r\n",
                              cseq != NULL ? atoi(cseq + 5) : 0);
            if (SSL_write(ssl, reply, length) <= 0) {
                goto done;
            }
            memmove(buffer, buffer + consumed, used - consumed + 1u);
            used -= consumed;
        }
        if (used + 1u >= sizeof(buffer)) {
            break;
        }
    }
done:
    if (ssl != NULL) {
        (void)SSL_shutdown(ssl);
        SSL_free(ssl);
    }
    SSL_CTX_free(context);
    (void)close(fd);
    ERR_clear_error();
}

static void *camera_main(void *argument)
{
    camera *cam = argument;
    sigset_t pipe_only;

    /* The camera's own writes to a closed relay must not end the test;
     * the relay under test gets no such help. */
    sigemptyset(&pipe_only);
    sigaddset(&pipe_only, SIGPIPE);
    (void)pthread_sigmask(SIG_BLOCK, &pipe_only, NULL);

    while (!atomic_load(&cam->stop)) {
        struct pollfd item = {cam->listener, POLLIN, 0};
        int fd;

        if (poll(&item, 1u, 50) <= 0) {
            continue;
        }
        fd = accept(cam->listener, NULL, NULL);
        if (fd >= 0) {
            serve(cam, fd);
        }
    }
    return NULL;
}

static bool camera_start(camera *cam, const char *stem)
{
    struct sockaddr_in address;
    socklen_t length = sizeof(address);
    int one = 1;

    memset(cam, 0, sizeof(*cam));
    (void)pthread_mutex_init(&cam->lock, NULL);
    (void)snprintf(cam->certificate, sizeof(cam->certificate), "%s", stem);
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    cam->listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    (void)setsockopt(cam->listener, SOL_SOCKET, SO_REUSEADDR, &one,
                     sizeof(one));
    if (cam->listener < 0 ||
        bind(cam->listener, (struct sockaddr *)&address, sizeof(address)) != 0 ||
        listen(cam->listener, 8) != 0 ||
        getsockname(cam->listener, (struct sockaddr *)&address, &length) != 0) {
        return false;
    }
    cam->port = ntohs(address.sin_port);
    return pthread_create(&cam->thread, NULL, camera_main, cam) == 0;
}

static void camera_serve(camera *cam, const char *stem)
{
    pthread_mutex_lock(&cam->lock);
    (void)snprintf(cam->certificate, sizeof(cam->certificate), "%s", stem);
    pthread_mutex_unlock(&cam->lock);
}

static void camera_stop(camera *cam)
{
    atomic_store(&cam->stop, true);
    (void)pthread_join(cam->thread, NULL);
    (void)close(cam->listener);
    (void)pthread_mutex_destroy(&cam->lock);
}

static void first_request(camera *cam, char *out, size_t capacity)
{
    pthread_mutex_lock(&cam->lock);
    (void)snprintf(out, capacity, "%s", cam->first_request);
    pthread_mutex_unlock(&cam->lock);
}

/* ------------------------------- helpers -------------------------------- */

static void verify_with_ca(krtsp_tls_policy *policy)
{
    krtsp_tls_policy_init(policy);
    (void)snprintf(policy->ca_file, sizeof(policy->ca_file), "%s",
                   fixture("ca.pem"));
}

static bool pin_of(const char *pem, unsigned char out[32])
{
    FILE *file = fopen(fixture(pem), "r");
    X509 *certificate = file != NULL ? PEM_read_X509(file, NULL, NULL, NULL)
                                     : NULL;
    unsigned int length = 0u;
    bool ok;

    if (file != NULL) (void)fclose(file);
    ok = certificate != NULL &&
         X509_digest(certificate, EVP_sha256(), out, &length) == 1 &&
         length == 32u;
    X509_free(certificate);
    return ok;
}

static void camera_url(const camera *cam, const char *host, char *out,
                       size_t capacity)
{
    (void)snprintf(out, capacity, "rtsps://cam1:secret@%s:%u/stream", host,
                   cam->port);
}

static int connect_local(const char *local_url)
{
    const char *port = strrchr(local_url, ':');
    struct sockaddr_in address;
    struct timeval timeout = {5, 0};
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);

    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons((unsigned short)atoi(port + 1));
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    if (fd < 0 ||
        connect(fd, (struct sockaddr *)&address, sizeof(address)) != 0) {
        if (fd >= 0) (void)close(fd);
        return -1;
    }
    return fd;
}

/* One OPTIONS through the relay; the reply's status line, or "". */
static void exchange(const char *local_url, char *reply, size_t capacity)
{
    char request[600];
    size_t got = 0u;
    int fd = connect_local(local_url);
    int length;

    reply[0] = '\0';
    if (fd < 0) {
        return;
    }
    length = snprintf(request, sizeof(request),
                      "OPTIONS %s RTSP/1.0\r\nCSeq: 7\r\n\r\n", local_url);
    if (send(fd, request, (size_t)length, MSG_NOSIGNAL) == length) {
        while (got + 1u < capacity) {
            ssize_t step = read(fd, reply + got, capacity - 1u - got);

            if (step <= 0) break;
            got += (size_t)step;
            reply[got] = '\0';
            if (strstr(reply, "\r\n\r\n") != NULL) break;
        }
    }
    reply[got] = '\0';
    reply[strcspn(reply, "\r\n")] = '\0';
    (void)close(fd);
}

static bool on_path(const char *program)
{
    const char *path = getenv("PATH");
    char candidate[PATH_MAX];

    while (path != NULL && *path != '\0') {
        size_t length = strcspn(path, ":");

        if (snprintf(candidate, sizeof(candidate), "%.*s/%s", (int)length,
                     path, program) < (int)sizeof(candidate) &&
            access(candidate, X_OK) == 0) {
            return true;
        }
        path += length + (path[length] == ':' ? 1u : 0u);
    }
    return false;
}

static bool file_contains(const char *path, const char *needle)
{
    char body[16384];
    FILE *file = fopen(path, "r");
    size_t length;

    if (file == NULL) {
        return false;
    }
    length = fread(body, 1u, sizeof(body) - 1u, file);
    (void)fclose(file);
    body[length] = '\0';
    return strstr(body, needle) != NULL;
}

static void sleep_ms(int milliseconds)
{
    struct timespec pause = {milliseconds / 1000,
                             (long)(milliseconds % 1000) * 1000000L};

    while (nanosleep(&pause, &pause) != 0 && errno == EINTR) {
    }
}

static bool wait_for(atomic_int *counter, int at_least, int timeout_ms)
{
    for (int waited = 0; waited < timeout_ms; waited += 20) {
        if (atomic_load(counter) >= at_least) {
            return true;
        }
        sleep_ms(20);
    }
    return atomic_load(counter) >= at_least;
}

/* -------------------------------- tests --------------------------------- */

static bool test_policy_text(void)
{
    unsigned char pin[32];
    char text[160];

    CHECK(krtsp_tls_parse_pin(
        "sha256:00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:"
        "00:11:22:33:44:55:66:77:88:99:aa:bb:cc:dd:ee:ff", pin));
    CHECK(pin[0] == 0x00u && pin[10] == 0xAAu && pin[31] == 0xFFu);
    CHECK(krtsp_tls_parse_pin(
        "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff",
        pin));
    CHECK(!krtsp_tls_parse_pin("sha256:0011", pin));
    CHECK(!krtsp_tls_parse_pin(
        "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff00",
        pin));
    CHECK(!krtsp_tls_parse_pin(
        "0011223344556677 8899aabbccddeeff00112233445566778899aabbccddeeff",
        pin));
    CHECK(!krtsp_tls_parse_pin(
        "00112233445566778899aabbccddeeff00112233445566778899aabbccddeef:",
        pin));

    CHECK(krtsp_tls_endpoint_key("rtsps://u:p@Cam1.Example.Invalid/x", text,
                                 sizeof(text)));
    CHECK(strcmp(text, "rtsps://cam1.example.invalid:322") == 0);
    CHECK(krtsp_tls_endpoint_key("rtsps://[::1]:8322/x", text, sizeof(text)));
    CHECK(strcmp(text, "rtsps://[::1]:8322") == 0);
    CHECK(krtsp_tls_endpoint_key("https://example.invalid/x", text,
                                 sizeof(text)));
    CHECK(strcmp(text, "https://example.invalid:443") == 0);
    CHECK(!krtsp_tls_endpoint_key("rtsp://example.invalid/x", text,
                                  sizeof(text)));
    CHECK(!krtsp_tls_endpoint_key("rtsps://ex%41mple.invalid/x", text,
                                  sizeof(text)));
    CHECK(!krtsp_tls_endpoint_key("rtsps://example.invalid:0/x", text,
                                  sizeof(text)));

    /* The relay URL keeps userinfo (a password may hold '@'), path and
     * query, and swaps only the scheme and authority. */
    CHECK(krtsp_tls_local_url("rtsps://u:p@ss@example.invalid:8322/a/b?c=1",
                              4321u, text, sizeof(text)));
    CHECK(strcmp(text, "rtsp://u:p@ss@127.0.0.1:4321/a/b?c=1") == 0);
    CHECK(krtsp_tls_local_url("rtsps://example.invalid", 4321u, text,
                              sizeof(text)));
    CHECK(strcmp(text, "rtsp://127.0.0.1:4321") == 0);

    {
        krtsp_tls_policy policy;

        krtsp_tls_policy_init(&policy);
        CHECK(policy.mode == KRTSP_TLS_VERIFY);
        CHECK(krtsp_tls_needs_relay("rtsps://example.invalid/x", NULL));
        CHECK(krtsp_tls_needs_relay("RTSPS://example.invalid/x", &policy));
        CHECK(!krtsp_tls_needs_relay("rtsp://example.invalid/x", &policy));
        CHECK(!krtsp_tls_needs_relay("https://example.invalid/x", &policy));
        policy.mode = KRTSP_TLS_INSECURE;
        CHECK(!krtsp_tls_needs_relay("rtsps://example.invalid/x", &policy));
    }
    return true;
}

static bool test_trusted_certificate_is_relayed(void)
{
    camera cam;
    krtsp_tls_policy policy;
    krtsp_tls_relay *relay = NULL;
    char url[256];
    char local[300];
    char error[320];
    char reply[256];
    char seen[512];
    char expected[64];

    CHECK(camera_start(&cam, "good"));
    verify_with_ca(&policy);
    for (int literal = 0; literal < 2; ++literal) {
        /* By name and by address: the certificate names both. */
        camera_url(&cam, literal ? "127.0.0.1" : "localhost", url,
                   sizeof(url));
        CHECK(krtsp_tls_relay_start(&relay, url, &policy, local,
                                    sizeof(local), error, sizeof(error)));
        CHECK(strncmp(local, "rtsp://cam1:secret@127.0.0.1:", 29) == 0);
        CHECK(strstr(local, "/stream") != NULL);
        exchange(local, reply, sizeof(reply));
        CHECK(strcmp(reply, "RTSP/1.0 404 Not Found") == 0);
        CHECK(!krtsp_tls_relay_error(relay, error, sizeof(error)));
        krtsp_tls_relay_stop(relay);
        relay = NULL;
    }
    CHECK(atomic_load(&cam.requests) == 2);
    first_request(&cam, seen, sizeof(seen));
    (void)snprintf(expected, sizeof(expected), "OPTIONS rtsp://cam1:secret@127.0.0.1:");
    CHECK(strncmp(seen, expected, strlen(expected)) == 0);
    camera_stop(&cam);
    return true;
}

/* The refusals.  Each must happen before any application byte. */
static bool refused(const char *served, const char *host,
                    const krtsp_tls_policy *policy, const char *reason)
{
    camera cam;
    krtsp_tls_relay *relay = NULL;
    char url[256];
    char local[300] = "unchanged";
    char error[320];

    CHECK(camera_start(&cam, served));
    camera_url(&cam, host, url, sizeof(url));
    CHECK(!krtsp_tls_relay_start(&relay, url, policy, local, sizeof(local),
                                 error, sizeof(error)));
    CHECK(relay == NULL);
    CHECK(local[0] == '\0');
    if (strstr(error, reason) == NULL) {
        (void)fprintf(stderr, "error was: %s\n", error);
    }
    CHECK(strstr(error, reason) != NULL);
    CHECK(strstr(error, "secret") == NULL);
    CHECK(strstr(error, "refused") != NULL);
    sleep_ms(100);
    CHECK(atomic_load(&cam.application_bytes) == 0);
    CHECK(atomic_load(&cam.requests) == 0);
    camera_stop(&cam);
    return true;
}

static bool test_untrusted_certificate_is_refused(void)
{
    krtsp_tls_policy policy;

    verify_with_ca(&policy);
    CHECK(refused("self", "localhost", &policy, "certificate rejected"));
    /* The test CA is in no system store, so without tls_ca the signed
     * certificate is untrusted too. */
    krtsp_tls_policy_init(&policy);
    CHECK(refused("good", "localhost", &policy, "certificate rejected"));
    return true;
}

static bool test_wrong_host_is_refused(void)
{
    krtsp_tls_policy policy;

    verify_with_ca(&policy);
    CHECK(refused("wronghost", "localhost", &policy, "hostname mismatch"));
    CHECK(refused("wronghost", "127.0.0.1", &policy, "mismatch"));
    return true;
}

static bool test_pinned_fingerprint(void)
{
    camera cam;
    krtsp_tls_policy policy;
    krtsp_tls_relay *relay = NULL;
    char url[256];
    char local[300];
    char error[320];
    char reply[256];

    /* A self-signed camera certificate is accepted by its pin alone. */
    krtsp_tls_policy_init(&policy);
    policy.mode = KRTSP_TLS_PIN;
    CHECK(pin_of("self.pem", policy.pin_sha256));
    CHECK(camera_start(&cam, "self"));
    camera_url(&cam, "localhost", url, sizeof(url));
    CHECK(krtsp_tls_relay_start(&relay, url, &policy, local, sizeof(local),
                                error, sizeof(error)));
    exchange(local, reply, sizeof(reply));
    CHECK(strcmp(reply, "RTSP/1.0 404 Not Found") == 0);
    krtsp_tls_relay_stop(relay);
    camera_stop(&cam);

    /* Any other certificate is refused, CA-signed or not, and the error
     * shows what was presented so an operator can compare it. */
    CHECK(refused("good", "localhost", &policy, "does not match tls_pin"));
    {
        unsigned char other[32];
        char text[120];
        camera again;

        CHECK(pin_of("good.pem", other));
        CHECK(camera_start(&again, "good"));
        camera_url(&again, "localhost", url, sizeof(url));
        CHECK(!krtsp_tls_relay_start(&relay, url, &policy, local,
                                     sizeof(local), error, sizeof(error)));
        (void)snprintf(text, sizeof(text), "sha256:%02X:%02X:%02X", other[0],
                       other[1], other[2]);
        CHECK(strstr(error, text) != NULL);
        camera_stop(&again);
    }
    return true;
}

/* Every connection through a relay is checked, not just the first: a
 * certificate swapped between FFmpeg's reconnections is refused too. */
static bool test_each_connection_is_checked(void)
{
    camera cam;
    krtsp_tls_policy policy;
    krtsp_tls_relay *relay = NULL;
    char url[256];
    char local[300];
    char error[320];
    char reply[256];
    long before;

    verify_with_ca(&policy);
    CHECK(camera_start(&cam, "good"));
    camera_url(&cam, "localhost", url, sizeof(url));
    CHECK(krtsp_tls_relay_start(&relay, url, &policy, local, sizeof(local),
                                error, sizeof(error)));
    /* This camera serves one connection at a time. Reconnect immediately
     * so the new client can arrive with the previous client's EOF. */
    for (int i = 1; i <= 5; i++) {
        exchange(local, reply, sizeof(reply));
        CHECK(strcmp(reply, "RTSP/1.0 404 Not Found") == 0);
        CHECK(atomic_load(&cam.handshakes) == i);
    }

    camera_serve(&cam, "self");
    sleep_ms(100);
    before = atomic_load(&cam.application_bytes);
    exchange(local, reply, sizeof(reply));
    CHECK(reply[0] == '\0');
    CHECK(atomic_load(&cam.application_bytes) == before);
    CHECK(krtsp_tls_relay_error(relay, error, sizeof(error)));
    CHECK(strstr(error, "certificate rejected") != NULL);
    krtsp_tls_relay_stop(relay);
    camera_stop(&cam);
    return true;
}

/* A relay is stopped promptly even with FFmpeg still connected. */
static bool test_relay_stops_with_a_client_attached(void)
{
    camera cam;
    krtsp_tls_policy policy;
    krtsp_tls_relay *relay = NULL;
    char url[256];
    char local[300];
    char error[320];
    int fd;

    verify_with_ca(&policy);
    CHECK(camera_start(&cam, "good"));
    camera_url(&cam, "localhost", url, sizeof(url));
    CHECK(krtsp_tls_relay_start(&relay, url, &policy, local, sizeof(local),
                                error, sizeof(error)));
    fd = connect_local(local);
    CHECK(fd >= 0);
    sleep_ms(50);
    krtsp_tls_relay_stop(relay);
    {
        char byte;

        /* The relay closed its end. */
        CHECK(read(fd, &byte, 1u) <= 0);
    }
    (void)close(fd);
    camera_stop(&cam);
    return true;
}

/* -------------------------- source and probe ---------------------------- */

typedef struct source_run {
    const char *ffmpeg;           /* stand-in or "ffmpeg" */
    unsigned roles;
    const char *served;           /* certificate stem */
    const char *host;
    krtsp_tls_policy policy;
    int requests;                 /* reached the camera */
    bool tls_error;
    char error[320];
    char log[PATH_MAX];
    char first[512];
} source_run;

static bool run_source(source_run *run, int wait_ms)
{
    camera cam;
    krtsp_source_options options;
    krtsp_source *source = NULL;
    char url[256];
    char record_dir[] = "/tmp/krtsp-tls-record-XXXXXX";
    char log_template[] = "/tmp/krtsp-tls-log-XXXXXX";
    int fd = mkstemp(log_template);

    CHECK(fd >= 0);
    (void)close(fd);
    (void)snprintf(run->log, sizeof(run->log), "%s", log_template);
    CHECK(mkdtemp(record_dir) != NULL);
    CHECK(camera_start(&cam, run->served));
    camera_url(&cam, run->host, url, sizeof(url));
    krtsp_source_options_init(&options);
    options.width = 64;
    options.height = 36;
    options.roles = run->roles;
    options.record_dir = (run->roles & KRTSP_ROLE_RECORD) ? record_dir : NULL;
    options.ffmpeg_path = run->ffmpeg;
    options.log_path = run->log;
    options.backoff_min_ms = 200;
    options.backoff_max_ms = 400;
    options.tls = &run->policy;
    CHECK(krtsp_source_start(&source, url, &options));
    (void)wait_for(&cam.requests, 1, wait_ms);
    run->tls_error = krtsp_source_tls_error(source, run->error,
                                            sizeof(run->error));
    krtsp_source_stop(source);
    run->requests = atomic_load(&cam.requests);
    first_request(&cam, run->first, sizeof(run->first));
    if (atomic_load(&cam.requests) == 0) {
        CHECK(atomic_load(&cam.application_bytes) == 0);
    }
    camera_stop(&cam);
    {
        char command[PATH_MAX + 16];

        (void)snprintf(command, sizeof(command), "rm -rf '%s'", record_dir);
        (void)system(command);
    }
    return true;
}

static bool source_case(const char *ffmpeg, unsigned roles)
{
    source_run run;
    const char *stems[] = {"self", "wronghost"};
    const char *reasons[] = {"certificate rejected", "hostname mismatch"};

    /* Trusted: the request reaches the camera through the relay, as plain
     * RTSP addressed to loopback. */
    memset(&run, 0, sizeof(run));
    run.ffmpeg = ffmpeg;
    run.roles = roles;
    run.served = "good";
    run.host = "localhost";
    verify_with_ca(&run.policy);
    CHECK(run_source(&run, 8000));
    CHECK(run.requests >= 1);
    /* FFmpeg sends credentials in a header, not in the request URI. */
    if (strstr(run.first, " rtsp://") == NULL ||
        strstr(run.first, "127.0.0.1:") == NULL) {
        (void)fprintf(stderr, "first request: %s\n", run.first);
    }
    CHECK(strstr(run.first, " rtsp://") != NULL);
    CHECK(strstr(run.first, "127.0.0.1:") != NULL);
    CHECK(!run.tls_error);
    (void)unlink(run.log);

    for (size_t i = 0u; i < 2u; ++i) {
        memset(&run, 0, sizeof(run));
        run.ffmpeg = ffmpeg;
        run.roles = roles;
        run.served = stems[i];
        run.host = "localhost";
        verify_with_ca(&run.policy);
        CHECK(run_source(&run, 1500));
        CHECK(run.requests == 0);
        CHECK(run.tls_error);
        CHECK(strstr(run.error, reasons[i]) != NULL);
        /* Said in the log too, where an operator looks first. */
        CHECK(file_contains(run.log, "kilix-rtsp: TLS to localhost:"));
        CHECK(file_contains(run.log, reasons[i]));
        CHECK(!file_contains(run.log, "secret"));
        (void)unlink(run.log);
    }
    return true;
}

static bool test_source_through_the_stand_in(void)
{
    const char *fake = getenv("KRTSP_FAKE_FFMPEG");
    char argv_log[] = "/tmp/krtsp-tls-argv-XXXXXX";
    int fd = mkstemp(argv_log);

    CHECK(fake != NULL);
    CHECK(fd >= 0);
    (void)close(fd);
    (void)setenv("FAKE_FFMPEG_RTSP_OPTIONS", "1", 1);
    (void)setenv("FAKE_FFMPEG_ARGV_LOG", argv_log, 1);
    (void)setenv("FAKE_FFMPEG_MODE", "die", 1);
    (void)setenv("FAKE_FFMPEG_FRAMES", "1", 1);
    CHECK(source_case(fake, KRTSP_ROLE_DECODE));
    CHECK(source_case(fake, KRTSP_ROLE_RECORD));
    /* FFmpeg was given loopback plain RTSP that cannot open TLS. */
    CHECK(file_contains(argv_log, "\t-protocol_whitelist\tfile,rtsp,tcp,udp,rtp\t"));
    CHECK(!file_contains(argv_log, ",tls"));
    CHECK(!file_contains(argv_log, "rtsps"));
    CHECK(!file_contains(argv_log, "secret"));
    (void)unsetenv("FAKE_FFMPEG_RTSP_OPTIONS");
    (void)unsetenv("FAKE_FFMPEG_ARGV_LOG");
    (void)unsetenv("FAKE_FFMPEG_MODE");
    (void)unsetenv("FAKE_FFMPEG_FRAMES");
    (void)unlink(argv_log);
    return true;
}

static bool test_source_through_real_ffmpeg(void)
{
    source_run run;

    if (!on_path("ffmpeg")) {
        (void)printf("# skipped: no ffmpeg on PATH\n");
        return true;
    }
    CHECK(source_case("ffmpeg", KRTSP_ROLE_DECODE));
    CHECK(source_case("ffmpeg", KRTSP_ROLE_RECORD));

    /* The opt-out is real: FFmpeg's own RTSPS talks to a certificate
     * nobody checked.  This is the behaviour the relay exists to stop. */
    memset(&run, 0, sizeof(run));
    run.ffmpeg = "ffmpeg";
    run.roles = KRTSP_ROLE_DECODE;
    run.served = "self";
    run.host = "localhost";
    krtsp_tls_policy_init(&run.policy);
    run.policy.mode = KRTSP_TLS_INSECURE;
    CHECK(run_source(&run, 8000));
    CHECK(run.requests >= 1);
    CHECK(strstr(run.first, " rtsps://localhost:") != NULL);
    (void)unlink(run.log);
    return true;
}

static bool probe_case(const char *binary)
{
    const char *stems[] = {"good", "self", "wronghost"};

    (void)setenv("KILIX_RTSP_FFPROBE", binary, 1);
    for (size_t i = 0u; i < 3u; ++i) {
        camera cam;
        krtsp_tls_policy policy;
        char url[256];
        char output[4096];
        char error[320];
        int result;

        verify_with_ca(&policy);
        CHECK(camera_start(&cam, stems[i]));
        camera_url(&cam, "localhost", url, sizeof(url));
        result = krtsp_run_ffprobe_checked(url, &policy, true, output,
                                           sizeof(output), 10000, error,
                                           sizeof(error));
        if (i == 0u) {
            /* Reached the camera, which answered 404. */
            CHECK(result != KRTSP_EXEC_TLS);
            CHECK(atomic_load(&cam.requests) >= 1);
            CHECK(error[0] == '\0');
        } else {
            CHECK(result == KRTSP_EXEC_TLS);
            CHECK(strstr(error, "refused") != NULL);
            CHECK(atomic_load(&cam.application_bytes) == 0);
        }
        camera_stop(&cam);
    }
    (void)unsetenv("KILIX_RTSP_FFPROBE");
    return true;
}

static bool test_probe(void)
{
    const char *fake = getenv("KRTSP_FAKE_FFMPEG");

    CHECK(fake != NULL);
    (void)unsetenv("FAKE_FFPROBE_MODE");
    (void)setenv("FAKE_FFMPEG_RTSP_OPTIONS", "1", 1);
    (void)setenv("FAKE_FFMPEG_MODE", "startfail", 1);
    CHECK(probe_case(fake));
    (void)unsetenv("FAKE_FFMPEG_RTSP_OPTIONS");
    (void)unsetenv("FAKE_FFMPEG_MODE");
    if (on_path("ffprobe")) {
        CHECK(probe_case("ffprobe"));
    } else {
        (void)printf("# skipped: no ffprobe on PATH\n");
    }
    return true;
}

typedef bool (*test_function)(void);

typedef struct test_case {
    const char *name;
    test_function function;
} test_case;

int main(void)
{
    static const test_case tests[] = {
        {"policy text", test_policy_text},
        {"trusted certificate is relayed",
         test_trusted_certificate_is_relayed},
        {"untrusted certificate is refused",
         test_untrusted_certificate_is_refused},
        {"wrong host is refused", test_wrong_host_is_refused},
        {"pinned fingerprint", test_pinned_fingerprint},
        {"each connection is checked", test_each_connection_is_checked},
        {"relay stops with a client attached",
         test_relay_stops_with_a_client_attached},
        {"source through the stand-in", test_source_through_the_stand_in},
        {"source through real ffmpeg", test_source_through_real_ffmpeg},
        {"probe", test_probe},
    };
    const char *directory = getenv("KRTSP_TLS_FIXTURES");
    char home[] = "/tmp/krtsp-tls-home-XXXXXX";
    size_t passed = 0u;

    if (realpath(directory != NULL ? directory : "build/tls", fixtures) ==
        NULL) {
        (void)fprintf(stderr, "test-tls: fixtures not found\n");
        return 1;
    }
    /* Never consult the account's real camera configuration. */
    if (mkdtemp(home) == NULL) {
        return 1;
    }
    (void)setenv("KILIX_RTSP_HOME", home, 1);
    for (size_t index = 0u; index < sizeof(tests) / sizeof(tests[0]); ++index) {
        const bool ok = tests[index].function();

        (void)printf("%s %s\n", ok ? "ok" : "not ok", tests[index].name);
        if (ok) {
            ++passed;
        }
    }
    (void)rmdir(home);
    (void)printf("%zu/%zu passed\n", passed, sizeof(tests) / sizeof(tests[0]));
    return passed == sizeof(tests) / sizeof(tests[0]) ? 0 : 1;
}
