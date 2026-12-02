/* Run the library's generated FFmpeg arguments on a local integration fixture. */
#include "kilix_rtsp.h"
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    krtsp_args_request request;
    char *args[KRTSP_ARGV_MAX];
    char storage[KRTSP_ARGV_STORAGE_MAX];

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
