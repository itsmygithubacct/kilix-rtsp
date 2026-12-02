/* A bounded, shell-free ffprobe invocation for the command-line probe. */

#include "krtsp_probe.h"

#include "krtsp_exec.h"

#include "krtsp_input.h"
#include "kilix_rtsp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

int krtsp_run_ffprobe(const char *url, bool force_tcp, char *output,
                      size_t capacity, int timeout_ms)
{
    return krtsp_run_ffprobe_checked(url, NULL, force_tcp, output, capacity,
                                     timeout_ms, NULL, 0u);
}

int krtsp_run_ffprobe_checked(const char *url, const krtsp_tls_policy *tls,
                              bool force_tcp, char *output, size_t capacity,
                              int timeout_ms, char *error,
                              size_t error_capacity)
{
    const char *binary = getenv("KILIX_RTSP_FFPROBE");
    char *argv[40];
    size_t at = 0u;
    int input_fd = -1;
    int result;
    krtsp_tls_policy policy;
    krtsp_tls_relay *relay = NULL;
    char relayed[KRTSP_URL_MAX + 64];
    char scratch[320];

    if (error == NULL || error_capacity == 0u) {
        error = scratch;
        error_capacity = sizeof(scratch);
    }
    error[0] = '\0';
    if (url == NULL || url[0] == '\0') {
        return KRTSP_EXEC_ERROR;
    }
    if (tls != NULL) {
        policy = *tls;
    } else {
        krtsp_tls_policy_for_url(url, &policy);
    }
    /* The probe opens the camera the same way the stream will: a checked
     * rtsps:// endpoint only through its relay. */
    if (krtsp_tls_needs_relay(url, &policy)) {
        if (!krtsp_tls_relay_start(&relay, url, &policy, relayed,
                                   sizeof(relayed), error, error_capacity)) {
            return KRTSP_EXEC_TLS;
        }
        url = relayed;
    } else if (strncasecmp(url, "https://", 8) == 0 &&
               policy.mode == KRTSP_TLS_PIN) {
        (void)snprintf(error, error_capacity,
                       "tls_pin applies to rtsps:// streams; use tls_ca");
        return KRTSP_EXEC_TLS;
    }
    if (binary == NULL || binary[0] == '\0') {
        binary = "ffprobe";
    }
    argv[at++] = (char *)binary;
    argv[at++] = (char *)"-hide_banner";
    argv[at++] = (char *)"-loglevel";
    argv[at++] = (char *)"error";
    /* Credentials stay off the command line, as for every other spawn. */
    if (krtsp_url_has_userinfo(url) &&
        (is_rtsp_url(url) || is_http_url(url))) {
        krtsp_args_request request;

        krtsp_args_request_init(&request);
        request.url = url;
        request.tls = &policy;
        input_fd = krtsp_open_input(&request, force_tcp);
        if (input_fd < 0) {
            krtsp_tls_relay_stop(relay);
            return KRTSP_EXEC_ERROR;
        }
        argv[at++] = (char *)"-f";
        argv[at++] = (char *)"concat";
        argv[at++] = (char *)"-safe";
        argv[at++] = (char *)"0";
        argv[at++] = (char *)"-protocol_whitelist";
        argv[at++] = (char *)krtsp_input_whitelist(url, true);
        force_tcp = false;
        url = "/dev/stdin";
    }
    if (force_tcp && is_rtsp_url(url)) {
        argv[at++] = (char *)"-rtsp_transport";
        argv[at++] = (char *)"tcp";
    }
    /* A socket timeout is a socket option: the file protocol has none, and
     * ffprobe exits rather than ignoring an option it does not know.  So a
     * local recording could not be probed at all. */
    if (input_fd < 0 &&
        (strncmp(url, "rtsp://", 7) == 0 || strncmp(url, "rtsps://", 8) == 0 ||
        strncmp(url, "http://", 7) == 0 || strncmp(url, "https://", 8) == 0)) {
        argv[at++] = (char *)"-timeout";
        argv[at++] = (char *)"5000000";
        argv[at++] = (char *)"-protocol_whitelist";
        argv[at++] = (char *)krtsp_input_whitelist(url, false);
        if (strncmp(url, "https://", 8) == 0 &&
            policy.mode == KRTSP_TLS_VERIFY) {
            argv[at++] = (char *)"-tls_verify";
            argv[at++] = (char *)"1";
            if (policy.ca_file[0] != '\0') {
                argv[at++] = (char *)"-ca_file";
                argv[at++] = policy.ca_file;
            }
        }
    }
    /* Low-bitrate substreams need enough input to determine geometry. */
    argv[at++] = (char *)"-analyzeduration";
    argv[at++] = (char *)"5000000";
    argv[at++] = (char *)"-probesize";
    argv[at++] = (char *)"5000000";
    argv[at++] = (char *)"-show_entries";
    argv[at++] = (char *)
        "stream=index,codec_type,codec_name,profile,width,height,"
        "pix_fmt,r_frame_rate,avg_frame_rate,has_b_frames,sample_rate,"
        "channels";
    argv[at++] = (char *)"-of";
    argv[at++] = (char *)"default=noprint_wrappers=0";
    argv[at++] = (char *)url;
    argv[at] = NULL;

    result = krtsp_exec_capture(binary, argv, output, capacity, timeout_ms, input_fd);
    if (input_fd >= 0) close(input_fd);
    if (relay != NULL) {
        /* A reconnection the relay refused explains a failed probe. */
        if (krtsp_tls_relay_error(relay, error, error_capacity) &&
            result == 0) {
            error[0] = '\0';
        }
        krtsp_tls_relay_stop(relay);
    }
    return result;
}
