/*
 * Checked TLS for camera streams.
 *
 * FFmpeg's RTSPS demuxer opens its TLS layer without the tls_verify and
 * ca_file options, so setting them changes nothing: FFmpeg 7.1.5 sends
 * DESCRIBE, with the camera's credentials, to whatever certificate it is
 * shown.  The check therefore happens here.  For each FFmpeg process the
 * source starts a relay: a loopback listener whose every connection is
 * joined to its own TLS connection to the camera, opened and checked by
 * this code before a single byte is passed.  FFmpeg is given plain
 * rtsp:// to the listener and a protocol whitelist without TLS, so a
 * redirect cannot take it to an unchecked server either.
 *
 * The relay is one thread per stream running a non-blocking poll loop.
 * Both directions are bounded by one buffer each, so a slow FFmpeg slows
 * the camera's TCP window rather than growing memory, and a TLS record
 * that needs the other direction (a key update, a session ticket) cannot
 * deadlock it the way a blocking SSL_read would.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "kilix_rtsp.h"
#include "krtsp_tls_internal.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#define RELAY_CONNECTIONS 4
#define RELAY_BUFFER 16384
#define CONNECT_TIMEOUT_MS 10000
#define ENDPOINT_MAX 300
#define REGISTRY_MAX 128

/* ------------------------------- policy -------------------------------- */

void krtsp_tls_policy_init(krtsp_tls_policy *policy)
{
    if (policy != NULL) {
        memset(policy, 0, sizeof(*policy));
        policy->mode = KRTSP_TLS_VERIFY;
    }
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool krtsp_tls_parse_pin(const char *text, unsigned char out[32])
{
    size_t got = 0u;

    if (text == NULL || out == NULL) {
        return false;
    }
    if (strncasecmp(text, "sha256:", 7) == 0) {
        text += 7;
    }
    while (*text != '\0') {
        int high;
        int low;

        if (got == 32u) {
            return false;
        }
        high = hex_value(text[0]);
        low = high < 0 ? -1 : hex_value(text[1]);
        if (low < 0) {
            return false;
        }
        out[got++] = (unsigned char)(high * 16 + low);
        text += 2;
        /* A separator only between pairs, never doubled or trailing. */
        if (*text == ':' && text[1] != '\0') {
            text++;
        }
    }
    return got == 32u;
}

/* ------------------------------ endpoints ------------------------------ */

typedef struct endpoint {
    char scheme[8];              /* "rtsps" or "https", lower case */
    char host[256];              /* brackets removed */
    unsigned port;
    bool literal;                /* an IP address, not a name */
    const char *userinfo;        /* into the URL, or NULL */
    size_t userinfo_length;      /* including the '@' */
    const char *rest;            /* path, query and fragment */
} endpoint;

static bool parse_endpoint(const char *url, endpoint *out)
{
    const char *authority;
    const char *authority_end;
    const char *host;
    const char *host_end;
    const char *port_text = NULL;
    const char *last_at = NULL;
    size_t length;

    memset(out, 0, sizeof(*out));
    if (url == NULL) {
        return false;
    }
    if (strncasecmp(url, "rtsps://", 8) == 0) {
        memcpy(out->scheme, "rtsps", 6u);
        out->port = 322u;          /* FFmpeg's RTSPS default */
        authority = url + 8;
    } else if (strncasecmp(url, "https://", 8) == 0) {
        memcpy(out->scheme, "https", 6u);
        out->port = 443u;
        authority = url + 8;
    } else {
        return false;
    }
    authority_end = authority + strcspn(authority, "/?#");
    for (const char *scan = authority; scan < authority_end; ++scan) {
        if (*scan == '@') {
            last_at = scan;
        }
    }
    host = authority;
    if (last_at != NULL) {
        out->userinfo = authority;
        out->userinfo_length = (size_t)(last_at + 1 - authority);
        host = last_at + 1;
    }
    if (*host == '[') {
        const char *close = memchr(host, ']', (size_t)(authority_end - host));

        if (close == NULL) {
            return false;
        }
        host_end = close;
        host++;
        if (close + 1 < authority_end) {
            if (close[1] != ':') {
                return false;
            }
            port_text = close + 2;
        }
    } else {
        host_end = memchr(host, ':', (size_t)(authority_end - host));
        if (host_end != NULL) {
            port_text = host_end + 1;
        } else {
            host_end = authority_end;
        }
    }
    length = (size_t)(host_end - host);
    if (length == 0u || length >= sizeof(out->host)) {
        return false;
    }
    for (size_t i = 0u; i < length; ++i) {
        unsigned char c = (unsigned char)host[i];

        /* A name, an IPv4 address or (bracketed) an IPv6 address.  No
         * percent escapes and no zone identifiers. */
        if (!isalnum(c) && c != '.' && c != '-' && c != '_' && c != ':') {
            return false;
        }
        out->host[i] = (char)tolower(c);
    }
    out->host[length] = '\0';
    if (port_text != NULL) {
        unsigned long port = 0ul;

        if (port_text == authority_end) {
            return false;
        }
        for (const char *scan = port_text; scan < authority_end; ++scan) {
            if (*scan < '0' || *scan > '9') {
                return false;
            }
            port = port * 10ul + (unsigned long)(*scan - '0');
            if (port > 65535ul) {
                return false;
            }
        }
        if (port == 0ul) {
            return false;
        }
        out->port = (unsigned)port;
    }
    {
        unsigned char address[sizeof(struct in6_addr)];

        out->literal = inet_pton(AF_INET, out->host, address) == 1 ||
                       inet_pton(AF_INET6, out->host, address) == 1;
    }
    if (strchr(out->host, ':') != NULL && !out->literal) {
        return false;
    }
    out->rest = authority_end;
    return true;
}

bool krtsp_tls_endpoint_key(const char *url, char *out, size_t capacity)
{
    endpoint parsed;
    int printed;

    if (out == NULL || capacity == 0u || !parse_endpoint(url, &parsed)) {
        return false;
    }
    printed = snprintf(out, capacity, "%s://%s%s%s:%u", parsed.scheme,
                       strchr(parsed.host, ':') ? "[" : "", parsed.host,
                       strchr(parsed.host, ':') ? "]" : "", parsed.port);
    return printed > 0 && (size_t)printed < capacity;
}

bool krtsp_tls_local_url(const char *url, unsigned port, char *out,
                         size_t capacity)
{
    endpoint parsed;
    int printed;

    if (out == NULL || capacity == 0u || !parse_endpoint(url, &parsed) ||
        strcmp(parsed.scheme, "rtsps") != 0) {
        return false;
    }
    printed = snprintf(out, capacity, "rtsp://%.*s127.0.0.1:%u%s",
                       (int)parsed.userinfo_length,
                       parsed.userinfo != NULL ? parsed.userinfo : "",
                       port, parsed.rest);
    return printed > 0 && (size_t)printed < capacity;
}

bool krtsp_tls_needs_relay(const char *url, const krtsp_tls_policy *policy)
{
    return url != NULL && strncasecmp(url, "rtsps://", 8) == 0 &&
           (policy == NULL || policy->mode != KRTSP_TLS_INSECURE);
}

/* ------------------------------ registry ------------------------------- */

/* What the loaded configuration says per endpoint.  Bounded: a full table
 * leaves an endpoint on the default, which is the strict policy. */
static pthread_mutex_t registry_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    char key[ENDPOINT_MAX];
    krtsp_tls_policy policy;
} registry[REGISTRY_MAX];
static size_t registry_used;

void krtsp_tls_remember_config(const krtsp_config *config)
{
    size_t used = 0u;
    static struct {
        char key[ENDPOINT_MAX];
        krtsp_tls_policy policy;
    } next[REGISTRY_MAX];
    static pthread_mutex_t build_lock = PTHREAD_MUTEX_INITIALIZER;

    pthread_mutex_lock(&build_lock);
    for (size_t i = 0u; i < krtsp_config_camera_count(config); ++i) {
        const krtsp_camera *camera = krtsp_config_camera_at(config, i);
        const char *urls[2] = {camera->url_main, camera->url_sub};

        for (size_t u = 0u; u < 2u && used < REGISTRY_MAX; ++u) {
            if (krtsp_tls_endpoint_key(urls[u], next[used].key,
                                       sizeof(next[used].key))) {
                next[used++].policy = camera->tls;
            }
        }
    }
    pthread_mutex_lock(&registry_lock);
    memcpy(registry, next, used * sizeof(next[0]));
    registry_used = used;
    pthread_mutex_unlock(&registry_lock);
    pthread_mutex_unlock(&build_lock);
}

static bool registry_find(const char *key, krtsp_tls_policy *out)
{
    bool found = false;

    pthread_mutex_lock(&registry_lock);
    for (size_t i = 0u; i < registry_used; ++i) {
        if (strcmp(registry[i].key, key) == 0) {
            *out = registry[i].policy;
            found = true;
            break;
        }
    }
    pthread_mutex_unlock(&registry_lock);
    return found;
}

void krtsp_tls_policy_for_url(const char *url, krtsp_tls_policy *out)
{
    char key[ENDPOINT_MAX];

    if (out == NULL) {
        return;
    }
    krtsp_tls_policy_init(out);
    if (!krtsp_tls_endpoint_key(url, key, sizeof(key)) ||
        registry_find(key, out)) {
        return;
    }
    /* Nothing loaded yet in this process: the default configuration is
     * where the stream came from in every caller that did not load one.
     * Loading it records its endpoints.  Look without creating the state
     * directory the way krtsp_paths_dir() would: a lookup has no business
     * making one. */
    {
        const char *root = getenv("KILIX_RTSP_HOME");
        const char *home = getenv("HOME");
        krtsp_config *config = NULL;
        char path[600];
        char error[256];
        int printed;

        if (root != NULL && root[0] != '\0') {
            printed = snprintf(path, sizeof(path), "%s/config/cameras.conf",
                               root);
        } else if (home != NULL && home[0] != '\0') {
            printed = snprintf(path, sizeof(path),
                               "%s/.local/gpu_terminal/kilix-rtsp/config/"
                               "cameras.conf", home);
        } else {
            return;
        }
        if (printed > 0 && (size_t)printed < sizeof(path) &&
            access(path, F_OK) == 0 &&
            krtsp_config_load(&config, path, error, sizeof(error))) {
            krtsp_config_free(config);
            (void)registry_find(key, out);
        }
    }
}

/* ------------------------------ connecting ----------------------------- */

static long long now_ms(void)
{
    struct timespec now;

    (void)clock_gettime(CLOCK_MONOTONIC, &now);
    return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static int remaining_ms(long long deadline)
{
    long long left = deadline - now_ms();

    return left <= 0 ? 0 : (int)(left > 60000 ? 60000 : left);
}

/* Wait for `events`, the deadline, or `cancel` becoming readable (a
 * stop request), whichever comes first. */
static bool wait_fd(int fd, short events, long long deadline, int cancel)
{
    for (;;) {
        struct pollfd items[2] = {
            {.fd = fd, .events = events, .revents = 0},
            {.fd = cancel, .events = POLLIN, .revents = 0},
        };
        int ready = poll(items, cancel >= 0 ? 2u : 1u,
                         remaining_ms(deadline));

        if (ready > 0) {
            if (cancel >= 0 && items[1].revents != 0) {
                errno = ECANCELED;
                return false;
            }
            return true;
        }
        if (ready == 0) {
            errno = ETIMEDOUT;
            return false;
        }
        if (errno != EINTR) {
            return false;
        }
    }
}

static int connect_tcp(const endpoint *target, long long deadline,
                       int cancel, char *error, size_t capacity)
{
    struct addrinfo hints;
    struct addrinfo *found = NULL;
    char port[8];
    int last_error = 0;
    int rc;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    (void)snprintf(port, sizeof(port), "%u", target->port);
    rc = getaddrinfo(target->host, port, &hints, &found);
    if (rc != 0) {
        (void)snprintf(error, capacity, "cannot resolve %.120s: %s",
                       target->host, gai_strerror(rc));
        return -1;
    }
    for (struct addrinfo *at = found; at != NULL; at = at->ai_next) {
        int fd = socket(at->ai_family,
                        at->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC,
                        at->ai_protocol);

        if (fd < 0) {
            last_error = errno;
            continue;
        }
        if (connect(fd, at->ai_addr, at->ai_addrlen) == 0 ||
            (errno == EINPROGRESS && wait_fd(fd, POLLOUT, deadline, cancel))) {
            int soerror = 0;
            socklen_t length = sizeof(soerror);

            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerror, &length) == 0 &&
                soerror == 0) {
                freeaddrinfo(found);
                return fd;
            }
            last_error = soerror != 0 ? soerror : errno;
        } else {
            last_error = errno;
        }
        (void)close(fd);
        if (last_error == ECANCELED) {
            break;
        }
    }
    freeaddrinfo(found);
    (void)snprintf(error, capacity, "cannot connect: %s",
                   strerror(last_error != 0 ? last_error : ECONNREFUSED));
    return -1;
}

static void fingerprint_text(const unsigned char digest[32], char *out,
                             size_t capacity)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t used = 0u;

    if (capacity < 7u + 32u * 3u) {
        if (capacity > 0u) out[0] = '\0';
        return;
    }
    memcpy(out, "sha256:", 7u);
    used = 7u;
    for (size_t i = 0u; i < 32u; ++i) {
        out[used++] = hex[digest[i] >> 4];
        out[used++] = hex[digest[i] & 0x0Fu];
        if (i + 1u < 32u) out[used++] = ':';
    }
    out[used] = '\0';
}

/* Writing to a socket the camera has reset raises SIGPIPE, and OpenSSL
 * writes with write(2).  Block it for the calling thread only, and drop
 * any instance raised meanwhile. */
static void block_sigpipe(sigset_t *previous)
{
    sigset_t pipe_only;

    sigemptyset(&pipe_only);
    sigaddset(&pipe_only, SIGPIPE);
    (void)pthread_sigmask(SIG_BLOCK, &pipe_only, previous);
}

static void restore_sigpipe(const sigset_t *previous)
{
    if (!sigismember(previous, SIGPIPE)) {
        sigset_t pipe_only;
        struct timespec zero = {0, 0};

        sigemptyset(&pipe_only);
        sigaddset(&pipe_only, SIGPIPE);
        while (sigtimedwait(&pipe_only, NULL, &zero) > 0) {
        }
    }
    (void)pthread_sigmask(SIG_SETMASK, previous, NULL);
}

static SSL_CTX *make_context(const krtsp_tls_policy *policy, char *error,
                             size_t capacity)
{
    SSL_CTX *context = SSL_CTX_new(TLS_client_method());

    if (context == NULL) {
        (void)snprintf(error, capacity, "cannot create a TLS context");
        return NULL;
    }
    (void)SSL_CTX_set_min_proto_version(context, TLS1_2_VERSION);
    SSL_CTX_set_mode(context, SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    if (policy->mode == KRTSP_TLS_VERIFY) {
        SSL_CTX_set_verify(context, SSL_VERIFY_PEER, NULL);
        if (policy->ca_file[0] != '\0'
                ? SSL_CTX_load_verify_locations(context, policy->ca_file,
                                                NULL) != 1
                : SSL_CTX_set_default_verify_paths(context) != 1) {
            if (policy->ca_file[0] != '\0') {
                (void)snprintf(error, capacity, "cannot read tls_ca %s",
                               policy->ca_file);
            } else {
                (void)snprintf(error, capacity,
                               "cannot load the system certificate store");
            }
            SSL_CTX_free(context);
            return NULL;
        }
    } else {
        /* The fingerprint is compared after the handshake instead. */
        SSL_CTX_set_verify(context, SSL_VERIFY_NONE, NULL);
    }
    return context;
}

/* Connect, handshake and check.  On failure nothing has been written to
 * the camera but the handshake itself. */
static bool open_checked(SSL_CTX *context, const endpoint *target,
                         const krtsp_tls_policy *policy, int timeout_ms,
                         int cancel, int *fd_out, SSL **ssl_out, char *error,
                         size_t capacity)
{
    const long long deadline = now_ms() + timeout_ms;
    char reason[200] = "";
    SSL *ssl = NULL;
    sigset_t previous;
    bool ok = false;
    int fd = -1;

    block_sigpipe(&previous);
    fd = connect_tcp(target, deadline, cancel, reason, sizeof(reason));
    if (fd < 0) {
        goto done;
    }
    ssl = SSL_new(context);
    if (ssl == NULL || SSL_set_fd(ssl, fd) != 1) {
        (void)snprintf(reason, sizeof(reason), "cannot create a TLS session");
        goto done;
    }
    if (!target->literal) {
        (void)SSL_set_tlsext_host_name(ssl, target->host);
    }
    if (policy->mode == KRTSP_TLS_VERIFY) {
        X509_VERIFY_PARAM *param = SSL_get0_param(ssl);

        X509_VERIFY_PARAM_set_hostflags(
            param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        if ((target->literal
                 ? X509_VERIFY_PARAM_set1_ip_asc(param, target->host)
                 : X509_VERIFY_PARAM_set1_host(param, target->host, 0)) !=
            1) {
            (void)snprintf(reason, sizeof(reason),
                           "cannot set the expected host name");
            goto done;
        }
    }
    ERR_clear_error();
    for (;;) {
        int rc = SSL_connect(ssl);
        int wanted;

        if (rc == 1) {
            break;
        }
        wanted = SSL_get_error(ssl, rc);
        if ((wanted == SSL_ERROR_WANT_READ &&
             wait_fd(fd, POLLIN, deadline, cancel)) ||
            (wanted == SSL_ERROR_WANT_WRITE &&
             wait_fd(fd, POLLOUT, deadline, cancel))) {
            continue;
        }
        if (wanted == SSL_ERROR_WANT_READ || wanted == SSL_ERROR_WANT_WRITE) {
            (void)snprintf(reason, sizeof(reason), "%s",
                           errno == ECANCELED ? "cancelled"
                                              : "TLS handshake timed out");
        } else if (policy->mode == KRTSP_TLS_VERIFY &&
                   SSL_get_verify_result(ssl) != X509_V_OK) {
            (void)snprintf(reason, sizeof(reason),
                           "certificate rejected: %s",
                           X509_verify_cert_error_string(
                               SSL_get_verify_result(ssl)));
        } else {
            unsigned long code = ERR_peek_last_error();
            char text[160] = "the connection closed";

            if (code != 0ul) {
                ERR_error_string_n(code, text, sizeof(text));
            }
            (void)snprintf(reason, sizeof(reason), "TLS handshake failed: %s",
                           text);
        }
        goto done;
    }
    {
        X509 *certificate = SSL_get0_peer_certificate(ssl);
        unsigned char digest[EVP_MAX_MD_SIZE];
        unsigned int length = 0u;

        if (certificate == NULL ||
            X509_digest(certificate, EVP_sha256(), digest, &length) != 1 ||
            length != 32u) {
            (void)snprintf(reason, sizeof(reason),
                           "the server presented no certificate");
            goto done;
        }
        if (policy->mode == KRTSP_TLS_VERIFY &&
            SSL_get_verify_result(ssl) != X509_V_OK) {
            (void)snprintf(reason, sizeof(reason),
                           "certificate rejected: %s",
                           X509_verify_cert_error_string(
                               SSL_get_verify_result(ssl)));
            goto done;
        }
        if (policy->mode == KRTSP_TLS_PIN &&
            CRYPTO_memcmp(digest, policy->pin_sha256, 32u) != 0) {
            char seen[7u + 32u * 3u];

            fingerprint_text(digest, seen, sizeof(seen));
            (void)snprintf(reason, sizeof(reason),
                           "certificate fingerprint %s does not match tls_pin",
                           seen);
            goto done;
        }
    }
    ok = true;

done:
    if (!ok) {
        bool v6 = strchr(target->host, ':') != NULL;

        (void)snprintf(error, capacity, "TLS to %s%s%s:%u refused: %s",
                       v6 ? "[" : "", target->host, v6 ? "]" : "",
                       target->port, reason);
        if (ssl != NULL) {
            SSL_free(ssl);
        }
        if (fd >= 0) {
            (void)close(fd);
        }
        ERR_clear_error();
        restore_sigpipe(&previous);
        return false;
    }
    *fd_out = fd;
    *ssl_out = ssl;
    restore_sigpipe(&previous);
    return true;
}

/* -------------------------------- relay -------------------------------- */

typedef struct relay_connection {
    int client;
    int camera;
    SSL *ssl;
    unsigned char up[RELAY_BUFFER];       /* FFmpeg to camera */
    size_t up_length;
    size_t up_offset;
    unsigned char down[RELAY_BUFFER];     /* camera to FFmpeg */
    size_t down_length;
    size_t down_offset;
    bool write_wants_read;
    bool write_wants_write;
    bool read_wants_read;
    bool read_wants_write;
    bool camera_closed;
    bool client_gone;        /* FFmpeg hung up */
    bool camera_hung_up;     /* stop polling; the next read reports it */
} relay_connection;

struct krtsp_tls_relay {
    SSL_CTX *context;
    endpoint target;
    krtsp_tls_policy policy;
    int listener;
    int wake[2];
    pthread_t thread;
    bool thread_started;
    /* The connection checked by start, waiting for FFmpeg. */
    int spare_fd;
    SSL *spare_ssl;
    relay_connection *connections[RELAY_CONNECTIONS];
    pthread_mutex_t lock;
    char error[320];
};

static void close_connection(relay_connection *connection)
{
    if (connection == NULL) {
        return;
    }
    if (connection->ssl != NULL) {
        /* Best effort and non-blocking: a close_notify if it fits. */
        (void)SSL_shutdown(connection->ssl);
        SSL_free(connection->ssl);
    }
    if (connection->camera >= 0) (void)close(connection->camera);
    if (connection->client >= 0) (void)close(connection->client);
    free(connection);
}

static bool would_block(void)
{
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
}

/* Move whatever can move without blocking.  False ends the connection. */
static bool pump(relay_connection *c)
{
    bool progress;

    if (c->client_gone) {
        return false;
    }
    do {
        progress = false;
        if (c->up_length == 0u) {
            ssize_t got = recv(c->client, c->up, sizeof(c->up), 0);

            if (got > 0) {
                c->up_length = (size_t)got;
                c->up_offset = 0u;
                progress = true;
            } else if (got == 0 || !would_block()) {
                return false;              /* FFmpeg has gone */
            }
        }
        if (c->up_length > c->up_offset) {
            int sent;

            ERR_clear_error();
            sent = SSL_write(c->ssl, c->up + c->up_offset,
                             (int)(c->up_length - c->up_offset));
            c->write_wants_read = false;
            c->write_wants_write = false;
            if (sent > 0) {
                c->up_offset += (size_t)sent;
                if (c->up_offset == c->up_length) {
                    c->up_length = 0u;
                    c->up_offset = 0u;
                }
                progress = true;
            } else {
                int wanted = SSL_get_error(c->ssl, sent);

                if (wanted == SSL_ERROR_WANT_READ) {
                    c->write_wants_read = true;
                } else if (wanted == SSL_ERROR_WANT_WRITE) {
                    c->write_wants_write = true;
                } else {
                    return false;
                }
            }
        }
        if (c->down_length == 0u && !c->camera_closed) {
            int got;

            ERR_clear_error();
            got = SSL_read(c->ssl, c->down, (int)sizeof(c->down));
            c->read_wants_read = false;
            c->read_wants_write = false;
            if (got > 0) {
                c->down_length = (size_t)got;
                c->down_offset = 0u;
                progress = true;
            } else {
                int wanted = SSL_get_error(c->ssl, got);

                if (wanted == SSL_ERROR_WANT_READ) {
                    c->read_wants_read = true;
                } else if (wanted == SSL_ERROR_WANT_WRITE) {
                    c->read_wants_write = true;
                } else {
                    c->camera_closed = true;
                    progress = true;
                }
            }
        }
        if (c->down_length > c->down_offset) {
            ssize_t sent = send(c->client, c->down + c->down_offset,
                                c->down_length - c->down_offset,
                                MSG_NOSIGNAL);

            if (sent > 0) {
                c->down_offset += (size_t)sent;
                if (c->down_offset == c->down_length) {
                    c->down_length = 0u;
                    c->down_offset = 0u;
                }
                progress = true;
            } else if (sent == 0 || !would_block()) {
                return false;
            }
        }
        if (c->camera_closed && c->down_length == 0u) {
            return false;                  /* delivered everything */
        }
    } while (progress);
    return true;
}

static void set_relay_error(krtsp_tls_relay *relay, const char *text)
{
    pthread_mutex_lock(&relay->lock);
    (void)snprintf(relay->error, sizeof(relay->error), "%s", text);
    pthread_mutex_unlock(&relay->lock);
}

static void accept_client(krtsp_tls_relay *relay)
{
    struct sockaddr_storage peer;
    socklen_t peer_length = sizeof(peer);
    relay_connection *connection;
    size_t slot = RELAY_CONNECTIONS;
    int client = accept4(relay->listener, (struct sockaddr *)&peer,
                         &peer_length, SOCK_NONBLOCK | SOCK_CLOEXEC);

    if (client < 0) {
        return;
    }
    if (peer.ss_family != AF_INET ||
        ntohl(((struct sockaddr_in *)&peer)->sin_addr.s_addr) >> 24 != 127u) {
        (void)close(client);
        return;
    }
    for (size_t i = 0u; i < RELAY_CONNECTIONS; ++i) {
        if (relay->connections[i] == NULL) {
            slot = i;
            break;
        }
    }
    connection = slot < RELAY_CONNECTIONS ? calloc(1u, sizeof(*connection))
                                          : NULL;
    if (connection == NULL) {
        (void)close(client);
        return;
    }
    connection->client = client;
    connection->camera = -1;
    if (relay->spare_ssl != NULL) {
        connection->camera = relay->spare_fd;
        connection->ssl = relay->spare_ssl;
        relay->spare_fd = -1;
        relay->spare_ssl = NULL;
    } else {
        char error[320];

        /* Every connection is checked, not only the first: a certificate
         * that changes between reconnections is refused the same way. */
        if (!open_checked(relay->context, &relay->target, &relay->policy,
                          CONNECT_TIMEOUT_MS, relay->wake[0],
                          &connection->camera,
                          &connection->ssl, error, sizeof(error))) {
            set_relay_error(relay, error);
            close_connection(connection);
            return;
        }
    }
    relay->connections[slot] = connection;
}

static void *relay_main(void *argument)
{
    krtsp_tls_relay *relay = argument;
    sigset_t pipe_only;
    bool pending_client = false;

    sigemptyset(&pipe_only);
    sigaddset(&pipe_only, SIGPIPE);
    (void)pthread_sigmask(SIG_BLOCK, &pipe_only, NULL);

    for (;;) {
        struct pollfd items[2 + 2 * RELAY_CONNECTIONS];
        relay_connection *owner[2 + 2 * RELAY_CONNECTIONS];
        bool is_client[2 + 2 * RELAY_CONNECTIONS];
        nfds_t count = 0u;

        for (size_t i = 0u; i < RELAY_CONNECTIONS; ++i) {
            if (relay->connections[i] != NULL &&
                !pump(relay->connections[i])) {
                close_connection(relay->connections[i]);
                relay->connections[i] = NULL;
            }
        }
        /* A reconnect and the previous client's EOF can arrive together.
         * Release the old session before opening the next one. A camera
         * serving one session at a time can otherwise wait for the first
         * to close while we wait for the second handshake. */
        if (pending_client) {
            pending_client = false;
            accept_client(relay);
            continue;
        }
        items[count] = (struct pollfd){relay->wake[0], POLLIN, 0};
        owner[count] = NULL;
        is_client[count++] = false;
        items[count] = (struct pollfd){relay->listener, POLLIN, 0};
        owner[count] = NULL;
        is_client[count++] = false;
        for (size_t i = 0u; i < RELAY_CONNECTIONS; ++i) {
            relay_connection *c = relay->connections[i];
            short client_events = 0;
            short camera_events = 0;

            if (c == NULL) {
                continue;
            }
            if (c->up_length == 0u) client_events |= POLLIN;
            if (c->down_length > c->down_offset) client_events |= POLLOUT;
            if ((c->down_length == 0u && c->read_wants_read) ||
                c->write_wants_read) {
                camera_events |= POLLIN;
            }
            if (c->write_wants_write || c->read_wants_write) {
                camera_events |= POLLOUT;
            }
            items[count] = (struct pollfd){c->client, client_events, 0};
            owner[count] = c;
            is_client[count++] = true;
            /* A negative descriptor is skipped: a camera that hung up while
             * its data waits on FFmpeg must not wake the loop forever. */
            items[count] = (struct pollfd){
                c->camera_hung_up ? -1 : c->camera, camera_events, 0};
            owner[count] = c;
            is_client[count++] = false;
        }
        if (poll(items, count, -1) < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (items[0].revents != 0) {
            break;                          /* stop requested */
        }
        for (nfds_t i = 2u; i < count; ++i) {
            if ((items[i].revents & (POLLHUP | POLLERR | POLLNVAL)) == 0 ||
                (items[i].revents & items[i].events) != 0) {
                continue;
            }
            if (is_client[i]) {
                owner[i]->client_gone = true;
            } else {
                owner[i]->camera_hung_up = true;
            }
        }
        pending_client = (items[1].revents & POLLIN) != 0;
    }
    for (size_t i = 0u; i < RELAY_CONNECTIONS; ++i) {
        close_connection(relay->connections[i]);
        relay->connections[i] = NULL;
    }
    return NULL;
}

static void free_relay(krtsp_tls_relay *relay)
{
    if (relay->spare_ssl != NULL) SSL_free(relay->spare_ssl);
    if (relay->spare_fd >= 0) (void)close(relay->spare_fd);
    if (relay->listener >= 0) (void)close(relay->listener);
    if (relay->wake[0] >= 0) (void)close(relay->wake[0]);
    if (relay->wake[1] >= 0) (void)close(relay->wake[1]);
    if (relay->context != NULL) SSL_CTX_free(relay->context);
    pthread_mutex_destroy(&relay->lock);
    free(relay);
}

bool krtsp_tls_relay_start(krtsp_tls_relay **out, const char *url,
                           const krtsp_tls_policy *policy,
                           char *local_url, size_t local_capacity,
                           char *error, size_t error_capacity)
{
    return krtsp_tls_relay_open(out, url, policy, -1, local_url,
                                local_capacity, error, error_capacity);
}

bool krtsp_tls_relay_open(krtsp_tls_relay **out, const char *url,
                          const krtsp_tls_policy *policy, int cancel,
                          char *local_url, size_t local_capacity,
                          char *error, size_t error_capacity)
{
    char scratch[320];
    krtsp_tls_relay *relay;
    struct sockaddr_in address;
    socklen_t length = sizeof(address);

    if (error == NULL || error_capacity == 0u) {
        error = scratch;
        error_capacity = sizeof(scratch);
    }
    error[0] = '\0';
    if (out == NULL || local_url == NULL || local_capacity == 0u) {
        (void)snprintf(error, error_capacity, "invalid relay arguments");
        return false;
    }
    *out = NULL;
    local_url[0] = '\0';
    if (!krtsp_tls_needs_relay(url, policy)) {
        (void)snprintf(error, error_capacity,
                       "not an rtsps:// stream with a checked policy");
        return false;
    }
    relay = calloc(1u, sizeof(*relay));
    if (relay == NULL) {
        (void)snprintf(error, error_capacity, "out of memory");
        return false;
    }
    relay->listener = -1;
    relay->wake[0] = relay->wake[1] = -1;
    relay->spare_fd = -1;
    (void)pthread_mutex_init(&relay->lock, NULL);
    if (policy != NULL) {
        relay->policy = *policy;
    } else {
        krtsp_tls_policy_init(&relay->policy);
    }
    if (!parse_endpoint(url, &relay->target)) {
        (void)snprintf(error, error_capacity,
                       "cannot read the host and port of the rtsps:// URL");
        free_relay(relay);
        return false;
    }
    /* The rest of the URL stays in the caller's string; only the parts
     * the relay itself needs were copied. */
    relay->target.userinfo = NULL;
    relay->target.userinfo_length = 0u;
    relay->target.rest = "";
    relay->context = make_context(&relay->policy, error, error_capacity);
    if (relay->context == NULL) {
        free_relay(relay);
        return false;
    }
    if (!open_checked(relay->context, &relay->target, &relay->policy,
                      CONNECT_TIMEOUT_MS, cancel, &relay->spare_fd,
                      &relay->spare_ssl, error, error_capacity)) {
        free_relay(relay);
        return false;
    }
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    relay->listener = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK |
                                          SOCK_CLOEXEC, 0);
    if (relay->listener < 0 ||
        bind(relay->listener, (struct sockaddr *)&address,
             sizeof(address)) != 0 ||
        listen(relay->listener, RELAY_CONNECTIONS) != 0 ||
        getsockname(relay->listener, (struct sockaddr *)&address,
                    &length) != 0 ||
        pipe2(relay->wake, O_CLOEXEC) != 0) {
        (void)snprintf(error, error_capacity,
                       "cannot open the loopback relay: %s", strerror(errno));
        free_relay(relay);
        return false;
    }
    if (!krtsp_tls_local_url(url, ntohs(address.sin_port), local_url,
                             local_capacity)) {
        (void)snprintf(error, error_capacity, "relay URL too long");
        free_relay(relay);
        return false;
    }
    {
        sigset_t all;
        sigset_t previous;
        int rc;

        /* The thread starts with every signal blocked; it unblocks
         * nothing, so a signal meant for the program is never delivered
         * into the relay. */
        sigfillset(&all);
        (void)pthread_sigmask(SIG_SETMASK, &all, &previous);
        rc = pthread_create(&relay->thread, NULL, relay_main, relay);
        (void)pthread_sigmask(SIG_SETMASK, &previous, NULL);
        if (rc != 0) {
            (void)snprintf(error, error_capacity,
                           "cannot start the relay thread");
            local_url[0] = '\0';
            free_relay(relay);
            return false;
        }
    }
    relay->thread_started = true;
    *out = relay;
    return true;
}

bool krtsp_tls_relay_error(krtsp_tls_relay *relay, char *out,
                           size_t capacity)
{
    bool have;

    if (relay == NULL || out == NULL || capacity == 0u) {
        return false;
    }
    pthread_mutex_lock(&relay->lock);
    have = relay->error[0] != '\0';
    (void)snprintf(out, capacity, "%s", relay->error);
    pthread_mutex_unlock(&relay->lock);
    return have;
}

void krtsp_tls_relay_stop(krtsp_tls_relay *relay)
{
    if (relay == NULL) {
        return;
    }
    if (relay->thread_started) {
        ssize_t wrote;

        do {
            wrote = write(relay->wake[1], "x", 1u);
        } while (wrote < 0 && errno == EINTR);
        (void)pthread_join(relay->thread, NULL);
    }
    free_relay(relay);
}
