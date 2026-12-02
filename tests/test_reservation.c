#include "kilix_rtsp.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    char name[64];
    krtsp_frame *frame = NULL;
    snprintf(name, sizeof(name), "reserve-%ld", (long)getpid());
    if (argc > 1) {
        /* Only in our private one-MiB tmpfs. */
        if (krtsp_frame_init_shared(&frame, name, 1024, 1024, 1)) {
            krtsp_frame_free(frame);
            fputs("oversized ring accepted\n", stderr);
            return 1;
        }
        char object[96];
        snprintf(object, sizeof(object), "%s%s", KRTSP_FRAME_NAME_PREFIX, name);
        int leftover = shm_open(object, O_RDONLY, 0);
        if (leftover >= 0) close(leftover);
        if (frame || leftover >= 0 || errno != ENOENT) return 1;
    }
    (void)argv;
    if (!krtsp_frame_init_shared(&frame, name, 128, 128, 1)) return 1;
    int fd = shm_open(krtsp_frame_name(frame), O_RDONLY, 0);
    struct stat st;
    int reserved = fd >= 0 && fstat(fd, &st) == 0 && st.st_blocks * 512 >= st.st_size;
    if (fd >= 0) close(fd);
    krtsp_frame_free(frame);
    if (!reserved) fputs("frame pages unreserved\n", stderr);
    return reserved ? 0 : 1;
}
