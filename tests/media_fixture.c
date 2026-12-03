/* Run the library's generated FFmpeg arguments on a local integration fixture. */
#include "kilix_rtsp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    krtsp_args_request request;
    char *args[KRTSP_ARGV_MAX];
    char storage[KRTSP_ARGV_STORAGE_MAX];

    if (argc == 4 && strcmp(argv[1], "--watch") == 0) {
        krtsp_source_options opts;
        krtsp_source *source;
        krtsp_source_stats stats = {0};
        krtsp_source_options_init(&opts);
        opts.roles = KRTSP_ROLE_RECORD;
        opts.record_dir = argv[3];
        opts.segment_seconds = 1;
        opts.segment_stall_ms = 1500;
        opts.grace_ms = 0;
        if (!krtsp_source_start(&source, argv[2], &opts)) return 1;
        sleep(5);
        krtsp_source_get_stats(source, &stats);
        bool healthy = krtsp_source_status(source) == KRTSP_ONLINE && stats.stalls == 0;
        krtsp_source_stop(source);
        if (!healthy) fputs("healthy long GOP interrupted\n", stderr);
        return healthy ? 0 : 1;
    }
    if (argc == 4 && strcmp(argv[1], "--timestamps") == 0) {
        /* Every frame of a local file with its presentation time, one
         * line each, read by a consumer slower than the decoder. */
        krtsp_source_options opts;
        krtsp_source *source;
        uint64_t last = 0u;

        if (!krtsp_ffmpeg_supports_frame_timestamps(NULL)) return 3;
        krtsp_source_options_init(&opts);
        opts.width = 64;
        opts.height = 48;
        opts.realtime = false;
        opts.timestamps = true;
        opts.sequential = true;
        opts.seek_seconds = atoi(argv[3]);
        opts.max_consecutive_failures = 1;
        opts.stable_ms = 1 << 30;
        if (!krtsp_source_start(&source, argv[2], &opts)) return 1;
        for (int waited = 0; waited < 20000; waited += 30) {
            krtsp_frame_info info;
            krtsp_source_stats stats;
            /* Read the status first: once it has failed, every frame the
             * decoder will ever deliver has been published. */
            bool over = krtsp_source_status(source) == KRTSP_FAILED;
            const uint8_t *pixels = krtsp_source_borrow_frame(source, &info, NULL);

            if (pixels != NULL) {
                if (info.sequence != last) {
                    last = info.sequence;
                    if (!info.has_pts) printf("none\n");
                    else printf("%lld\n", (long long)info.pts_us);
                }
                krtsp_source_release(source);
            }
            krtsp_source_get_stats(source, &stats);
            if (over && stats.frames == last) break;
            usleep(30000);
        }
        krtsp_source_stop(source);
        return 0;
    }
    if (argc != 3 && argc != 2) {
        return 2;
    }
    krtsp_args_request_init(&request);
    request.url = argv[1];
    request.width = 64;
    request.height = 48;
    request.realtime = false;
    if (argc == 3) {
        request.roles = KRTSP_ROLE_DECODE | KRTSP_ROLE_RECORD;
        request.record_dir = argv[2];
        request.record_audio = true;
    }
    if (!krtsp_build_argv(&request, args, KRTSP_ARGV_MAX, storage,
                          sizeof(storage))) {
        return 2;
    }
    execvp(args[0], args);
    return 1;
}
