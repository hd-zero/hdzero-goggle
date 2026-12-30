/* See osd_reader.h. */
#include "osd_reader.h"

#include "osd_mix.h"
#include "repair_sys.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <log/log.h>

#define FB_DEVICE      "/dev/fb0"
#define FB_PIXEL_BYTES 4

#define PASS_US      100000 /* a pass over the frame buffer starts at most once in this time */
#define BAND_ROWS    16     /* rows read at a time; then the thread rests, */
#define DUTY_PERCENT 20     /* long enough to take no more than this share of a core */
#define REST_MIN_US  500    /* and at least this long */
#define READER_NICE  10     /* below the threads that work on frames (0) */

/*
 * Three conversions go round: the thread fills one, the caller lays one over frames, and the
 * third is in `exchange`, the newest finished one if FRESH is set. Each side swaps the one it
 * is done with against the one in `exchange` in a single atomic step.
 */
#define MIXES      3
#define FRESH      4u /* added to the index in `exchange`: finished, and not yet taken */
#define INDEX_MASK 3u

struct osd_reader {
    /* set before the thread starts, and not changed while it runs */
    pthread_t thread;
    int fd;
    const uint8_t *mem; /* the frame buffer */
    size_t mem_len;
    int width, height;
    osd_mix *mix[MIXES];

    atomic_uint exchange;
    unsigned filling; /* the thread's: index of the conversion it fills */
    unsigned shown;   /* the caller's: index of the one it lays over frames */

    atomic_uint passes, cpu_us, worst_us;
    unsigned passes_taken, cpu_us_taken; /* the caller's: as of the last osd_reader_take_stats */

    pthread_mutex_t lock; /* guards `stop` */
    pthread_cond_t wake;  /* signalled when `stop` is set */
    bool stop;
};

/* Wait this long, or until told to stop. Returns true when told to stop. */
static bool rest(osd_reader *r, int64_t us) {
    int64_t until_us = repair_now_us() + us;
    struct timespec until;
    bool stop;
    int err = 0;

    until.tv_sec = (time_t)(until_us / 1000000);
    until.tv_nsec = (long)(until_us % 1000000) * 1000;
    pthread_mutex_lock(&r->lock);
    while (!r->stop && err == 0)
        err = pthread_cond_timedwait(&r->wake, &r->lock, &until);
    stop = r->stop;
    pthread_mutex_unlock(&r->lock);
    return stop;
}

static int64_t max_i64(int64_t a, int64_t b) {
    return a > b ? a : b;
}

/* Read the frame buffer once, into the conversion being filled. Returns false when told to stop. */
static bool read_pass(osd_reader *r) {
    osd_mix *mix = r->mix[r->filling];
    int pitch = r->width * FB_PIXEL_BYTES; /* the menu program's rows are as long as the picture's */
    int64_t cpu_us = 0;
    int row;

    osd_mix_begin(mix);
    for (row = 0; row < r->height; row += BAND_ROWS) {
        int rows = r->height - row < BAND_ROWS ? r->height - row : BAND_ROWS;
        int64_t band_us = repair_thread_cpu_us();

        osd_mix_rows(mix, r->mem + (size_t)row * (size_t)pitch, pitch, row, rows);
        band_us = repair_thread_cpu_us() - band_us;
        cpu_us += band_us;
        if (rest(r, max_i64(band_us * (100 - DUTY_PERCENT) / DUTY_PERCENT, REST_MIN_US)))
            return false;
    }
    osd_mix_end(mix);

    r->filling = atomic_exchange(&r->exchange, r->filling | FRESH) & INDEX_MASK;

    atomic_fetch_add(&r->passes, 1);
    atomic_fetch_add(&r->cpu_us, (unsigned)cpu_us);
    if ((unsigned)cpu_us > atomic_load(&r->worst_us))
        atomic_store(&r->worst_us, (unsigned)cpu_us);
    return true;
}

static void *reader_main(void *arg) {
    osd_reader *r = arg;

    repair_thread_setup("osd-reader", READER_NICE);
    for (;;) {
        int64_t began = repair_now_us();

        if (!read_pass(r) || rest(r, max_i64(began + PASS_US - repair_now_us(), REST_MIN_US)))
            return NULL;
    }
}

/* Open and map the frame buffer. False, with the reason in the log, if it does not hold a
   picture of this size. */
static bool map_frame_buffer(osd_reader *r) {
    struct fb_var_screeninfo var;
    struct fb_fix_screeninfo fix;
    unsigned long page = (unsigned long)sysconf(_SC_PAGESIZE);
    void *mem;

    memset(&var, 0, sizeof var);
    memset(&fix, 0, sizeof fix);
    r->fd = open(FB_DEVICE, O_RDONLY | O_CLOEXEC);
    if (r->fd < 0) {
        LOGE("breakup repair: no OSD: cannot open " FB_DEVICE " (%s)", strerror(errno));
        return false;
    }
    if (ioctl(r->fd, FBIOGET_VSCREENINFO, &var) != 0 || ioctl(r->fd, FBIOGET_FSCREENINFO, &fix) != 0) {
        LOGE("breakup repair: no OSD: " FB_DEVICE " does not tell its size (%s)", strerror(errno));
        return false;
    }
    LOGD("breakup repair: OSD frame buffer %ux%u (virtual %ux%u), %u bits per pixel, rows of %u bytes, %u bytes",
         var.xres, var.yres, var.xres_virtual, var.yres_virtual, var.bits_per_pixel, fix.line_length, fix.smem_len);
    /* The row length the kernel reports is not checked: the menu program does not use it either
       (its rows are as long as the picture's, from the start of the memory, whatever mode the
       display is in; src/driver/fbtools.c, src/ui/ui_porting.c). */
    if (var.bits_per_pixel != 8 * FB_PIXEL_BYTES ||
        (uint64_t)fix.smem_len < (uint64_t)r->width * (uint64_t)r->height * FB_PIXEL_BYTES) {
        LOGE("breakup repair: no OSD: the frame buffer does not hold a %dx%d picture of 32-bit pixels", r->width, r->height);
        return false;
    }
    /* mapped as the menu program maps it (fb_open): its rows start at the start of this */
    r->mem_len = (size_t)fix.smem_len + (size_t)(fix.smem_start & (page - 1));
    mem = mmap(NULL, r->mem_len, PROT_READ, MAP_SHARED, r->fd, 0);
    if (mem == MAP_FAILED) {
        LOGE("breakup repair: no OSD: cannot map the frame buffer (%s)", strerror(errno));
        return false;
    }
    r->mem = mem;
    return true;
}

/* Everything but the thread and its lock: also for a reader that is only partly set up. */
static void release(osd_reader *r) {
    int i;

    for (i = 0; i < MIXES; i++)
        if (r->mix[i] != NULL)
            osd_mix_destroy(r->mix[i]);
    if (r->mem != NULL)
        munmap((void *)r->mem, r->mem_len);
    if (r->fd >= 0)
        close(r->fd);
    free(r);
}

static bool init_sync(osd_reader *r) {
    pthread_condattr_t attr;
    bool ok;

    if (pthread_condattr_init(&attr) != 0)
        return false;
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC); /* the clock rest() goes by */
    ok = pthread_cond_init(&r->wake, &attr) == 0;
    pthread_condattr_destroy(&attr);
    if (ok && pthread_mutex_init(&r->lock, NULL) != 0) {
        pthread_cond_destroy(&r->wake);
        ok = false;
    }
    return ok;
}

osd_reader *osd_reader_start(int width, int height, bool vu) {
    osd_reader *r = calloc(1, sizeof *r);
    int i, err;

    if (r == NULL) {
        LOGE("breakup repair: no OSD: out of memory");
        return NULL;
    }
    r->width = width;
    r->height = height;
    if (!map_frame_buffer(r)) {
        release(r);
        return NULL;
    }
    for (i = 0; i < MIXES; i++) {
        r->mix[i] = osd_mix_create(width, height, vu ? 1 : 0);
        if (r->mix[i] == NULL) {
            LOGE("breakup repair: no OSD: not for a %dx%d picture, or out of memory", width, height);
            release(r);
            return NULL;
        }
    }
    r->filling = 0;
    r->shown = 1;
    atomic_init(&r->exchange, 2); /* all three are empty: nothing to lay over a frame yet */
    if (!init_sync(r)) {
        LOGE("breakup repair: no OSD: no lock for its thread");
        release(r);
        return NULL;
    }
    err = repair_thread_start(&r->thread, reader_main, r);
    if (err != 0) {
        LOGE("breakup repair: no OSD: no thread for it (%s)", strerror(err));
        pthread_cond_destroy(&r->wake);
        pthread_mutex_destroy(&r->lock);
        release(r);
        return NULL;
    }
    LOGD("breakup repair: the OSD goes into the picture");
    return r;
}

void osd_reader_stop(osd_reader *r) {
    if (r == NULL)
        return;
    pthread_mutex_lock(&r->lock);
    r->stop = true;
    pthread_cond_signal(&r->wake);
    pthread_mutex_unlock(&r->lock);
    pthread_join(r->thread, NULL);
    pthread_cond_destroy(&r->wake);
    pthread_mutex_destroy(&r->lock);
    release(r);
}

int osd_reader_apply(osd_reader *r, uint8_t *luma, uint8_t *colour, int stride) {
    int pixels;

    if (atomic_load(&r->exchange) & FRESH) /* only this side clears FRESH, so it is still set below */
        r->shown = atomic_exchange(&r->exchange, r->shown) & INDEX_MASK;
    pixels = osd_mix_pixels(r->mix[r->shown]);
    if (pixels > 0)
        osd_mix_apply(r->mix[r->shown], luma, stride, colour, stride);
    return pixels;
}

void osd_reader_take_stats(osd_reader *r, osd_reader_stats *stats) {
    unsigned passes = atomic_load(&r->passes), cpu_us = atomic_load(&r->cpu_us);

    stats->passes = passes - r->passes_taken;
    stats->cpu_us = cpu_us - r->cpu_us_taken;
    stats->worst_us = atomic_exchange(&r->worst_us, 0);
    r->passes_taken = passes;
    r->cpu_us_taken = cpu_us;
}
