/* See frame_repair.h. */
#include "frame_repair.h"

#include "breakup.h"
#include "frame_cache.h"
#include "link_picture.h"
#include "osd_reader.h"
#include "repair_budget.h"
#include "repair_sys.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <log/log.h>

#define TINT 240 /* REPAIR_DEBUG_TINT: both colour values where something was repaired (a pink) */

typedef struct {
    int count;
    int64_t sum_us;
    int worst_us;
} timing;

struct frame_repair {
    repair_options options;
    int cache; /* for frame_cache_flush */

    /* the picture, as the first frame showed it */
    unsigned width, height;
    PIXEL_FORMAT_E format;
    bool writable; /* a layout this code knows, so the CPU may write into frames */

    /* the repair */
    bk_state *state; /* NULL: frames go through unrepaired */
    link_picture picture;
    link_area area; /* what the repair works on; the state is made for it */
    repair_budget budget;
    uint8_t *flags;         /* with REPAIR_DEBUG_TINT, per unit of 16 x 8 pixels sent: repaired in this frame, */
    uint8_t *waiting_flags; /* and in the frame that waits */
    bool restart;           /* the next frame has no past: the one before was not repaired, or is too old */

    osd_reader *osd; /* NULL: frames go out without the OSD */

    struct {
        VIDEO_FRAME_INFO_S frame;
        bool present;
        bool finished; /* nothing left to do on it but to send it */
        bool cached;   /* the CPU has read or written it since it was captured */
        bool tint;     /* waiting_flags has units to tint */
        int64_t since_us;
    } waiting;

    bool said_no_address;

    /* for the log, since the last time */
    unsigned frames, passed, lost, again, limited, units;
    timing repair_time, osd_time;
    int osd_pixels;
};

static void timing_add(timing *t, int us) {
    t->count++;
    t->sum_us += us;
    if (us > t->worst_us)
        t->worst_us = us;
}

static int timing_mean(const timing *t) {
    return t->count != 0 ? (int)(t->sum_us / t->count) : 0;
}

static int unit_count(const frame_repair *r) {
    return bk_rows(r->state) * bk_cols(r->state);
}

static void stop_repair(frame_repair *r) {
    if (r->state != NULL)
        bk_destroy(r->state);
    r->state = NULL;
    free(r->flags);
    free(r->waiting_flags);
    r->flags = r->waiting_flags = NULL;
}

static void stop_osd(frame_repair *r) {
    osd_reader_stop(r->osd);
    r->osd = NULL;
}

/* ---- finishing the frame that waits ----------------------------------------------------- */

/* REPAIR_DEBUG_TINT: give every repaired unit a colour cast. */
static void tint(const frame_repair *r, const VIDEO_FRAME_S *f) {
    int rows = bk_rows(r->state), cols = bk_cols(r->state), row, col;

    for (row = 0; row < rows; row++)
        for (col = 0; col < cols; col++) {
            int x, y, width, height, line;

            if (!r->waiting_flags[row * cols + col])
                continue;
            bk_unit_area(r->state, row, col, &x, &y, &width, &height); /* (all even) */
            for (line = y / 2; line < (y + height) / 2; line++)
                memset((uint8_t *)f->mpVirAddr[1] + (size_t)line * f->mWidth + r->area.x + x, TINT, (size_t)width);
        }
}

/* Returns how long it took, in microseconds. */
static int lay_osd(frame_repair *r, const VIDEO_FRAME_S *f) {
    int64_t start = repair_now_us();
    int pixels = osd_reader_apply(r->osd, f->mpVirAddr[0], f->mpVirAddr[1], (int)f->mWidth);
    int us = (int)(repair_now_us() - start);

    if (pixels > 0) {
        r->waiting.cached = true;
        r->osd_pixels = pixels;
        timing_add(&r->osd_time, us);
    }
    return us;
}

/* Without the flush, an encoder may miss what the CPU wrote and the CPU may read an old
   picture: when it is refused, no frame is read or written from then on. Returns false then. */
static bool flush(frame_repair *r, const VIDEO_FRAME_S *f) {
    size_t luma = (size_t)f->mWidth * f->mHeight;
    bool first = frame_cache_flush(r->cache, f->mpVirAddr[0], luma);
    bool second = frame_cache_flush(r->cache, f->mpVirAddr[1], luma / 2); /* (even if the first was refused) */

    if (first && second)
        return true;
    if (r->writable) {
        LOGE("breakup repair: cache flush refused (%s): frames pass through unrepaired%s", strerror(errno),
             r->osd != NULL ? " and without the OSD" : "");
        repair_give_up();
    }
    r->writable = false;
    stop_repair(r);
    stop_osd(r);
    return false;
}

/*
 * The frame that waits is nobody's past any more: do what is left to do on it. The order
 * matters: the tint and the OSD would look like damage to the repair, so only now; the OSD on
 * top of the tint; the flush after everything the CPU does. Does nothing the second time.
 * Returns the time the OSD took, in microseconds.
 */
static int finish_waiting(frame_repair *r) {
    const VIDEO_FRAME_S *f = &r->waiting.frame.VFrame;
    bool writable = r->writable && f->mpVirAddr[0] != NULL && f->mpVirAddr[1] != NULL;
    int osd_us = 0;

    if (!r->waiting.present || r->waiting.finished)
        return 0;
    r->waiting.finished = true;
    if (r->waiting.tint && r->state != NULL && writable) {
        tint(r, f);
        r->waiting.cached = true;
    }
    if (r->osd != NULL && writable && (r->waiting.cached || flush(r, f))) /* (the flush: see repair) */
        osd_us = lay_osd(r, f);
    if (r->waiting.cached) /* (even if one was refused before: this one is owed) */
        flush(r, f);
    return osd_us;
}

/* The repair has failed for good, here or elsewhere (repair_sys.h). From now on no frame is touched any
   more: the menu program is about to have the FPGA put the OSD into the picture, where the repair
   would take it for damage, and where it must not be a second time. */
static void stop_touching(frame_repair *r) {
    LOGE("breakup repair: given up: frames pass through untouched");
    finish_waiting(r);
    stop_repair(r);
    stop_osd(r);
    r->writable = false;
}

/* ---- the picture ------------------------------------------------------------------------- */

/* A picture this code can read and write? Two planes, the colour as pairs, and rows that
   follow each other without a gap. */
static bool known_layout(const VIDEO_FRAME_S *f) {
    unsigned plane = f->mWidth * f->mHeight;

    if (f->mPixelFormat != MM_PIXEL_FORMAT_YVU_SEMIPLANAR_420 && f->mPixelFormat != MM_PIXEL_FORMAT_YUV_SEMIPLANAR_420)
        return false;
    /* The vendor library puts the size of the plane into mStride (0x1fa400 for a 1080p luma
       plane, 1920 x 1080), not the length of a row; a library that puts the row length there is
       fine, too. Anything else means rows with padding, which 1280 and 1920 do not need. */
    return (f->mStride[0] == 0 || f->mStride[0] == f->mWidth || f->mStride[0] >= plane) &&
           (f->mStride[1] == 0 || f->mStride[1] == f->mWidth || f->mStride[1] >= plane / 2);
}

static void start_repair(frame_repair *r) {
    r->area = link_picture_area(&r->picture);
    r->state = bk_create(r->area.width, (int)r->height, r->area.across, r->area.down);
    if (r->state == NULL) {
        LOGE("breakup repair: out of memory: frames pass through unrepaired");
        return;
    }
    LOGD("breakup repair: the link's picture is at x %d, %d wide, sent as %dx%d", r->area.x, r->area.width,
         bk_cols(r->state) * 16, r->options.rows_sent);
    repair_budget_most_work(&r->budget, bk_most_work(r->state));
    /* the top and the bottom half of each frame at the same time, one on each core */
    if (bk_set_threads(r->state, 2) != 0)
        LOGW("breakup repair: on one core only");
    if (r->options.debug == REPAIR_DEBUG_TINT) {
        r->flags = malloc((size_t)unit_count(r));
        r->waiting_flags = malloc((size_t)unit_count(r));
        if (r->flags == NULL || r->waiting_flags == NULL) {
            free(r->flags);
            free(r->waiting_flags);
            r->flags = r->waiting_flags = NULL;
            LOGE("breakup repair: no memory for the tint");
        } else
            LOGW("breakup repair: repair_debug=%d, what is repaired is tinted", r->options.debug);
    }
}

/* The first frame, or one of another size: set everything up for it. */
static void start_picture(frame_repair *r, const VIDEO_FRAME_S *f) {
    finish_waiting(r); /* it is of the old size: with the OSD for that size, before that goes */
    r->waiting.tint = false;
    stop_osd(r);
    stop_repair(r);
    r->width = f->mWidth;
    r->height = f->mHeight;
    r->format = f->mPixelFormat;
    r->restart = true;
    repair_budget_init(&r->budget); /* measures the frame rate, whether there will be a repair or not */

    LOGD("breakup repair: frame %ux%u format %d stride %u,%u at %p,%p (phys %x,%x) pts %llu",
         f->mWidth, f->mHeight, (int)f->mPixelFormat, f->mStride[0], f->mStride[1],
         f->mpVirAddr[0], f->mpVirAddr[1], f->mPhyAddr[0], f->mPhyAddr[1], (unsigned long long)f->mpts);

    r->writable = known_layout(f);
    if (!r->writable) {
        LOGE("breakup repair: a picture layout this code does not know: frames pass through unrepaired and without the OSD");
        repair_give_up();
        return;
    }
    if (r->options.debug == REPAIR_DEBUG_IDLE) {
        LOGW("breakup repair: repair_debug=%d, frames pass through untouched%s", r->options.debug,
             r->options.osd ? ", without the OSD" : "");
        return;
    }
    if (r->options.osd) {
        r->osd = osd_reader_start((int)f->mWidth, (int)f->mHeight, f->mPixelFormat == MM_PIXEL_FORMAT_YVU_SEMIPLANAR_420);
        if (r->osd == NULL) {
            LOGE("breakup repair: frames cannot get the OSD back");
            repair_give_up(); /* better an OSD without the repair than the other way round */
            return;
        }
    }
    if (!link_picture_init(&r->picture, (int)r->width, (int)r->height, r->options.rows_sent)) {
        LOGE("breakup repair: no telling what the link sent for a %ux%u picture (%d rows?): frames pass through unrepaired",
             r->width, r->height, r->options.rows_sent);
        return;
    }
    start_repair(r);
}

/* The link's picture turned out to have bars beside it, or not to: go on with a repair for that. */
static void restart_repair(frame_repair *r) {
    finish_waiting(r); /* with the tint of the old one, before that goes */
    r->waiting.tint = false;
    stop_repair(r);
    if (r->writable) /* (else the cache flush was refused just now) */
        start_repair(r);
    r->restart = true;
}

/* ---- the repair -------------------------------------------------------------------------- */

/* Can this frame be repaired, now? Says so in the log if not (once). */
static bool can_repair(frame_repair *r, const VIDEO_FRAME_S *f) {
    if (r->state == NULL)
        return false;
    /* what the vendor library does once the input has been enabled a second time */
    if (f->mpVirAddr[0] == NULL || f->mpVirAddr[1] == NULL) {
        if (!r->said_no_address) {
            LOGE("breakup repair: frames arrive without addresses: they pass through unrepaired");
            repair_give_up();
        }
        r->said_no_address = true;
        return false;
    }
    return !repair_budget_paused(&r->budget, repair_now_us());
}

/* Repair a frame in place against the one that waits, and finish that one. False if the frame
   could not be touched. */
static bool repair(frame_repair *r, const VIDEO_FRAME_S *f) {
    const VIDEO_FRAME_S *past;
    int stride = (int)f->mWidth, flagged, osd_us, pause_s, x, i;
    int64_t start = repair_now_us();
    repair_cost cost;

    /* The input wrote this frame past the cache. Lines of the buffer that the CPU has fetched
       ahead on its own since it was last flushed are old: they go before the first read. */
    if (!flush(r, f))
        return false;
    if (link_picture_look(&r->picture, f->mpVirAddr[0], stride)) {
        restart_repair(r);
        if (r->state == NULL)
            return true; /* the CPU has read it, so it is to be flushed like the others */
    }
    bk_set_max_hold(r->state, repair_budget_max_hold(&r->budget));
    bk_set_work_limit(r->state, repair_budget_work_limit(&r->budget));
    past = r->waiting.present && !r->waiting.finished && !r->restart ? &r->waiting.frame.VFrame : NULL;
    for (i = 0; past != NULL && i < r->budget.missing; i++)
        bk_let_go(r->state); /* lost at the input: the same to the repair */
    x = r->area.x;           /* (the same in bytes for both planes: the colour has a pair for two pixels) */
    flagged = bk_process_nv(r->state, (uint8_t *)f->mpVirAddr[0] + x, stride, (uint8_t *)f->mpVirAddr[1] + x, stride,
                            past != NULL ? (const uint8_t *)past->mpVirAddr[0] + x : NULL, stride,
                            past != NULL ? (const uint8_t *)past->mpVirAddr[1] + x : NULL, stride, r->flags);
    osd_us = finish_waiting(r);
    cost.repair_us = (int)(repair_now_us() - start) - osd_us;
    cost.other_us = osd_us;
    r->restart = false;
    r->units += flagged > 0 ? (unsigned)flagged : 0; /* (never negative: the arguments were checked in can_repair) */
    if (r->state == NULL)
        return true; /* the flush of the frame before was refused: this was the last one */

    cost.work = bk_last_work(r->state);
    cost.limited = bk_last_limited(r->state) != 0;
    r->limited += cost.limited ? 1 : 0;
    cost.again = bk_last_again(r->state) != 0;
    cost.twice = bk_comes_twice(r->state) != 0;
    if (cost.again) { /* (it takes next to no time, which would hide what the others take) */
        r->again++;
    } else
        timing_add(&r->repair_time, cost.repair_us);
    cost.compared = past != NULL;
    pause_s = repair_budget_spent(&r->budget, &cost, repair_now_us());
    if (pause_s != 0 && repair_budget_untimed(&r->budget))
        LOGW("breakup repair: frames arrive without usable times (pts %llu), off for %d s", (unsigned long long)f->mpts, pause_s);
    else if (pause_s != 0)
        LOGW("breakup repair: too slow (%d us for a frame every %d us%s, and %d us for the OSD), off for %d s",
             cost.repair_us, repair_budget_period_us(&r->budget), cost.twice ? ", each picture twice" : "", osd_us, pause_s);

    if (r->flags != NULL) { /* they wait with the frame; the other array is free for the next one */
        uint8_t *t = r->flags;
        r->flags = r->waiting_flags;
        r->waiting_flags = t;
    }
    return true;
}

/* ---- the interface ----------------------------------------------------------------------- */

frame_repair *frame_repair_create(const repair_options *options) {
    frame_repair *r = calloc(1, sizeof *r);

    if (r == NULL) {
        LOGE("breakup repair: out of memory");
        return NULL;
    }
    r->options = *options;
    r->restart = true;
    r->cache = frame_cache_open();
    if (r->cache < 0) {
        LOGE("breakup repair: no way to flush the CPU cache (%s)", strerror(errno));
        free(r);
        return NULL;
    }
    return r;
}

void frame_repair_destroy(frame_repair *r) {
    if (r == NULL)
        return;
    stop_osd(r);
    stop_repair(r);
    frame_cache_close(r->cache);
    free(r);
}

static bool same_picture(const frame_repair *r, const VIDEO_FRAME_S *f) {
    return f->mWidth == r->width && f->mHeight == r->height && f->mPixelFormat == r->format;
}

bool frame_repair_push(frame_repair *r, const VIDEO_FRAME_INFO_S *frame, VIDEO_FRAME_INFO_S *ready) {
    const VIDEO_FRAME_S *f = &frame->VFrame;
    bool repaired, had_one;

    if (!same_picture(r, f))
        start_picture(r, f);
    if (r->writable && !known_layout(f)) { /* the same size, but the rows lie differently now */
        LOGE("breakup repair: the picture layout has changed to one this code does not know (stride %u,%u)", f->mStride[0], f->mStride[1]);
        repair_give_up();
        stop_touching(r); /* (whether or not that could be noted) */
    }
    if (r->writable && repair_given_up())
        stop_touching(r);
    if (!repair_budget_clock(&r->budget, f->mpts))
        r->restart = true;
    r->frames++;
    r->lost += (unsigned)r->budget.missing;

    repaired = can_repair(r, f) && repair(r, f);
    if (!repaired) {
        r->passed++;
        r->restart = true;
    }

    had_one = frame_repair_take(r, ready);
    r->waiting.frame = *frame;
    r->waiting.present = true;
    r->waiting.finished = false;
    r->waiting.cached = repaired;
    r->waiting.tint = repaired && r->waiting_flags != NULL;
    r->waiting.since_us = repair_now_us();
    return had_one;
}

bool frame_repair_take(frame_repair *r, VIDEO_FRAME_INFO_S *ready) {
    if (!r->waiting.present)
        return false;
    finish_waiting(r);
    *ready = r->waiting.frame;
    r->waiting.present = false;
    return true;
}

int64_t frame_repair_waiting_us(const frame_repair *r) {
    return r->waiting.present ? repair_now_us() - r->waiting.since_us : -1;
}

void frame_repair_skipped(frame_repair *r) {
    r->restart = true;
}

void frame_repair_log(frame_repair *r) {
    LOGD("breakup repair: %u frames (one every %d us), %u passed through, %u lost before it, %u the same picture again; "
         "%u places repaired; %d us per frame but for those, worst %d us; %u frames cut short; a clean frame takes %d us, a unit of work %d ns",
         r->frames, repair_budget_period_us(&r->budget), r->passed, r->lost, r->again, r->units, timing_mean(&r->repair_time),
         r->repair_time.worst_us, r->limited, r->budget.clean_us, r->budget.unit_ns);
    if (r->osd != NULL) {
        osd_reader_stats stats;

        osd_reader_take_stats(r->osd, &stats);
        LOGD("breakup repair: OSD over %d frames, %d pixels; %d us per frame, worst %d us; "
             "%u reads of the frame buffer, %u us each, worst %u us",
             r->osd_time.count, r->osd_pixels, timing_mean(&r->osd_time), r->osd_time.worst_us,
             stats.passes, stats.passes != 0 ? stats.cpu_us / stats.passes : 0, stats.worst_us);
    }
    if (r->passed == 0)
        repair_budget_forgive(&r->budget);
    r->frames = r->passed = r->lost = r->again = r->limited = r->units = 0;
    memset(&r->repair_time, 0, sizeof r->repair_time);
    memset(&r->osd_time, 0, sizeof r->osd_time);
}
