/* Run the library's generated FFmpeg arguments on a local integration fixture. */
#include "kilix_rtsp.h"
#include <stdio.h>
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
    }
    if (!krtsp_build_argv(&request, args, KRTSP_ARGV_MAX, storage,
                          sizeof(storage))) {
        return 2;
    }
    execvp(args[0], args);
    return 1;
}
