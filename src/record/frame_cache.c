/* See frame_cache.h. */
#include "frame_cache.h"

#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define ION_DEVICE "/dev/ion"

/* From Allwinner's Linux 4.9, drivers/staging/android/ion/sunxi: ION_IOC_SUNXI_FLUSH_RANGE and
   its argument, a range of addresses in the calling program. The number is a bare 5, not one
   made with _IOWR. */
#define ION_IOC_SUNXI_FLUSH_RANGE 5
typedef struct {
    long start;
    long end;
} sunxi_cache_range;

int frame_cache_open(void) {
    return open(ION_DEVICE, O_RDONLY | O_CLOEXEC);
}

void frame_cache_close(int fd) {
    if (fd >= 0)
        close(fd);
}

bool frame_cache_flush(int fd, const void *start, size_t size) {
    sunxi_cache_range range;

    /* addresses: the sum may pass the largest long, which is no overflow for an unsigned one */
    range.start = (long)start;
    range.end = (long)((unsigned long)start + size);
    return ioctl(fd, ION_IOC_SUNXI_FLUSH_RANGE, &range) == 0;
}
