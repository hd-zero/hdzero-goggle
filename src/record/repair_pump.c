/* See repair_pump.h. */
#include "repair_pump.h"

#include "repair_sys.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <log/log.h>
#include <media/mpi_venc.h>
#include <media/mpi_vi.h>

#define MAX_SINKS 4 /* the DVR and the WiFi stream, and as many again that refused to be destroyed */
#define MAX_HELD  8 /* the input has 7 buffers: no more frames than that can be out */

/* Frames one encoder may hold at once: one to encode, one queued. It gets the next one when it
   hands one back. The input lets at most 5 of its 7 buffers out: with both encoders holding two
   and one waiting in frame_repair, it skips frames until one comes back. */
#define MAX_PER_SINK 2

#define FETCH_IDLE_MS      200     /* how long to wait for a frame when there is nothing else to do: */
#define FETCH_BUSY_MS      20      /* and when frames are out, which must go back to the input soon */
#define WAITING_MAX_US     100000  /* a repaired frame waits this long for the next; then it is sent alone */
#define FRAME_LATE_US      2500000 /* an encoder that keeps a frame this long is worth a line in the log */
#define BACKOFF_FIRST_US   1000    /* the rest after a fetch that failed at once; doubled each time, */
#define BACKOFF_MAX_US     100000  /* up to this */
#define FAILURES_TO_REPORT 10      /* this many of those in a row are worth a line */
#define LOG_FRAMES         600     /* a line with figures every so many frames fetched */

/*
 * An encoder that is fed by hand keeps the frame after AW_MPI_VENC_SendFrame and hands it back
 * later through MPP_EVENT_RELEASE_VIDEO_BUFFER (jpegenc.c does the same for snapshots). Only
 * then may the frame go back to the video input, which would otherwise capture into it under
 * the encoder's hands. So frames that are out are kept here until every encoder that took
 * them has returned them.
 */
typedef struct {
    VIDEO_FRAME_INFO_S frame;
    bool used;
    unsigned out; /* one bit per sink that still holds it */
    bool late;    /* out for so long that the log already says so */
    bool refused; /* the input did not take it back, which the log already says */
    int64_t since_us;
} held_frame;

typedef enum {
    SINK_FREE,     /* nobody's */
    SINK_ATTACHED, /* belongs to an encoder that gets no frames: not yet, or no more */
    SINK_FED,
    SINK_LOST, /* its encoder could not be destroyed, and may still have frames */
} sink_state;

typedef struct {
    sink_state state;
    VENC_CHN chn;
    unsigned missed; /* frames it did not get because it was behind or did not take them, since the last log line */
} pump_sink;

/*
 * Two locks. `send_lock` is held while a frame is sent to the encoders, so that
 * repair_pump_unfeed can wait for that; it is taken before `lock`, never after. `lock` guards
 * the fields below it. An encoder's own thread takes `lock` too (repair_pump_frame_back), and
 * may hold locks of the media library while it does: so nothing of the media library is ever
 * called with `lock` held, and nothing that takes long is done under it.
 */
static struct {
    pthread_mutex_t send_lock;

    pthread_mutex_t lock;
    bool stop;
    pump_sink sinks[MAX_SINKS];
    held_frame held[MAX_HELD];

    /* the main thread's; the pump thread reads the first four, which do not change while it runs */
    VI_DEV dev;
    VI_CHN chn;
    repair_options options;
    frame_repair *repair;
    bool running;
    bool needs_restart;
    pthread_t thread;
} pump = {
    .send_lock = PTHREAD_MUTEX_INITIALIZER,
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .dev = MM_INVALID_DEV,
    .chn = MM_INVALID_CHN,
};

/* ---- frames out at the encoders ---------------------------------------------------------- */

void repair_pump_frame_back(VENC_CHN chn, const VIDEO_FRAME_INFO_S *frame) {
    unsigned bit = 0;
    int i;

    pthread_mutex_lock(&pump.lock);
    for (i = 0; i < MAX_SINKS; i++)
        if (pump.sinks[i].state != SINK_FREE && pump.sinks[i].chn == chn)
            bit = 1u << i;
    for (i = 0; i < MAX_HELD; i++) {
        held_frame *held = &pump.held[i];

        if (held->used && (held->out & bit) != 0 && held->frame.mId == frame->mId) {
            held->out &= ~bit;
            break;
        }
    }
    pthread_mutex_unlock(&pump.lock);
}

/* Keep a frame here until the sinks in `out` have returned it; with none, until the next give_back.
   Call with pump.lock held. */
static void hold(const VIDEO_FRAME_INFO_S *frame, unsigned out) {
    int i = 0;

    while (i < MAX_HELD && pump.held[i].used)
        i++;
    if (i == MAX_HELD) /* the input has fewer buffers than that: the bookkeeping here is wrong */
        abort();       /* (it would end in a hang or a torn picture; this way record.sh starts afresh) */
    pump.held[i].frame = *frame;
    pump.held[i].out = out;
    pump.held[i].since_us = repair_now_us();
    pump.held[i].late = pump.held[i].refused = false;
    pump.held[i].used = true;
}

/*
 * Give every frame that all encoders have returned back to the video input. A frame an encoder
 * still has stays out, however long, and so does one the input does not take: it is offered again
 * the next time. Returns how many are still out.
 */
static int give_back(void) {
    int64_t now_us = repair_now_us();
    int still_out = 0, i;

    for (i = 0; i < MAX_HELD; i++) {
        held_frame *held = &pump.held[i];
        AW_S32 err;
        unsigned out;

        if (!held->used) /* only this thread changes `used`, and everything else once `out` is 0 */
            continue;
        pthread_mutex_lock(&pump.lock);
        out = held->out;
        pthread_mutex_unlock(&pump.lock);

        if (out != 0) {
            still_out++;
            if (!held->late && now_us - held->since_us > FRAME_LATE_US) {
                held->late = true;
                LOGW("breakup repair: frame %u has been out for over %d ms (encoders: bits %x)", held->frame.mId,
                     FRAME_LATE_US / 1000, out);
            }
            continue;
        }
        err = AW_MPI_VI_ReleaseFrame(pump.dev, pump.chn, &held->frame);
        if (err != SUCCESS) {
            still_out++;
            if (!held->refused)
                LOGE("breakup repair: the input does not take frame %u back (%x)", held->frame.mId, (unsigned)err);
            held->refused = true;
            continue;
        }
        pthread_mutex_lock(&pump.lock);
        held->used = false;
        pthread_mutex_unlock(&pump.lock);
    }
    return still_out;
}

/* A frame no encoder gets goes straight back. */
static void let_go(const VIDEO_FRAME_INFO_S *frame) {
    pthread_mutex_lock(&pump.lock);
    hold(frame, 0);
    pthread_mutex_unlock(&pump.lock);
    give_back();
}

/*
 * The encoders that take the next frame, one bit per sink: fed, and holding fewer than
 * MAX_PER_SINK. One that is behind (or stuck) misses frames until it returns one, and ties up
 * only that many of the input's buffers; it does not hold up the other encoder (which may miss
 * frames too, though, while the input is short of buffers). Call with pump.lock held.
 */
static unsigned takers(void) {
    unsigned bits = 0;
    int i, k;

    for (i = 0; i < MAX_SINKS; i++) {
        int holds = 0;

        for (k = 0; k < MAX_HELD; k++)
            holds += pump.held[k].used && (pump.held[k].out & (1u << i)) != 0;
        if (pump.sinks[i].state == SINK_FED && holds < MAX_PER_SINK)
            bits |= 1u << i;
    }
    return bits;
}

static bool anyone_takes(void) {
    bool any;

    pthread_mutex_lock(&pump.lock);
    any = takers() != 0;
    pthread_mutex_unlock(&pump.lock);
    return any;
}

static bool anyone_fed(void) {
    bool any = false;
    int i;

    pthread_mutex_lock(&pump.lock);
    for (i = 0; i < MAX_SINKS; i++)
        any = any || pump.sinks[i].state == SINK_FED;
    pthread_mutex_unlock(&pump.lock);
    return any;
}

/* Send a frame to every encoder that takes one now. With no taker, the next give_back returns
   it to the input. */
static void send_frame(VIDEO_FRAME_INFO_S *frame) {
    VENC_CHN chns[MAX_SINKS];
    unsigned out;
    int i;

    /* Note the frame as out before sending it: an encoder may hand it back, on its own thread,
       before AW_MPI_VENC_SendFrame even returns. */
    pthread_mutex_lock(&pump.send_lock);
    pthread_mutex_lock(&pump.lock);
    out = takers();
    for (i = 0; i < MAX_SINKS; i++) {
        chns[i] = pump.sinks[i].chn;
        if (pump.sinks[i].state == SINK_FED && (out & (1u << i)) == 0)
            pump.sinks[i].missed++;
    }
    hold(frame, out);
    pthread_mutex_unlock(&pump.lock);

    for (i = 0; i < MAX_SINKS; i++)
        if ((out & (1u << i)) != 0 && AW_MPI_VENC_SendFrame(chns[i], frame, 0) != SUCCESS) {
            repair_pump_frame_back(chns[i], frame); /* it will not hand back what it did not take */
            pthread_mutex_lock(&pump.lock);
            pump.sinks[i].missed++;
            pthread_mutex_unlock(&pump.lock);
        }
    pthread_mutex_unlock(&pump.send_lock);
}

/* ---- the pump thread ---------------------------------------------------------------------- */

static bool stopping(void) {
    bool stop;

    pthread_mutex_lock(&pump.lock);
    stop = pump.stop;
    pthread_mutex_unlock(&pump.lock);
    return stop;
}

/* The frame that waits for its next one goes out after all, if it has waited long enough. With every
   encoder behind that means back to the input, which is short of buffers by then. */
static void send_overdue(void) {
    VIDEO_FRAME_INFO_S ready;

    if (frame_repair_waiting_us(pump.repair) > WAITING_MAX_US && frame_repair_take(pump.repair, &ready)) {
        frame_repair_skipped(pump.repair);
        send_frame(&ready);
    }
}

/*
 * A fetch without a frame is normal when it took the whole time asked for: no signal. One that
 * fails at once would have this thread spin, so then it rests, longer each time in a row.
 */
static void after_failed_fetch(AW_S32 err, bool at_once, int *failures) {
    int us = BACKOFF_MAX_US;

    if (!at_once) {
        *failures = 0;
        return;
    }
    if (++*failures == FAILURES_TO_REPORT)
        LOGE("breakup repair: the input refuses to hand out frames (%x)", (unsigned)err);
    if (*failures < 8)
        us = BACKOFF_FIRST_US << (*failures - 1);
    usleep((useconds_t)(us < BACKOFF_MAX_US ? us : BACKOFF_MAX_US));
}

static void log_figures(unsigned nobody_took) {
    unsigned missed[MAX_SINKS];
    VENC_CHN chns[MAX_SINKS];
    int i;

    pthread_mutex_lock(&pump.lock);
    for (i = 0; i < MAX_SINKS; i++) {
        missed[i] = pump.sinks[i].missed; /* (also of one that has stopped since) */
        chns[i] = pump.sinks[i].chn;
        pump.sinks[i].missed = 0;
    }
    pthread_mutex_unlock(&pump.lock);

    frame_repair_log(pump.repair);
    if (nobody_took != 0)
        LOGW("breakup repair: every encoder was behind: %u frames let go", nobody_took);
    for (i = 0; i < MAX_SINKS; i++)
        if (missed[i] != 0)
            LOGW("breakup repair: encoder %d was behind or refused frames, and missed %u", chns[i], missed[i]);
}

static void *pump_main(void *arg) {
    VIDEO_FRAME_INFO_S frame, ready;
    unsigned frames = 0, nobody_took = 0;
    int failures = 0;

    (void)arg;
    repair_thread_setup("repair-pump", 0);
    LOGD("breakup repair: pump on dev[%d] chn[%d]", pump.dev, pump.chn);

    while (!stopping()) {
        bool busy = give_back() > 0 || frame_repair_waiting_us(pump.repair) >= 0;
        int timeout_ms = busy ? FETCH_BUSY_MS : FETCH_IDLE_MS;
        int64_t began_us = repair_now_us();
        AW_S32 err = AW_MPI_VI_GetFrame(pump.dev, pump.chn, &frame, timeout_ms);

        if (err != SUCCESS) {
            after_failed_fetch(err, repair_now_us() - began_us < timeout_ms * 1000 / 2, &failures);
            send_overdue();
            continue;
        }
        failures = 0;
        give_back();
        if (++frames > LOG_FRAMES) {
            log_figures(nobody_took);
            frames = 1;
            nobody_took = 0;
        }

        if (!anyone_takes()) {
            /* Every encoder is behind: this frame is not worth repairing. The one that waits
               stays for a while, and goes out with the next frame an encoder takes, but is not
               that one's past any more. (Before the first encoder is fed, that is no news.) */
            let_go(&frame);
            frame_repair_skipped(pump.repair);
            nobody_took += anyone_fed() ? 1 : 0;
            send_overdue();
            continue;
        }
        if (frame_repair_push(pump.repair, &frame, &ready))
            send_frame(&ready);
    }

    /* every encoder has been stopped and emptied by now: all frames go back to the input */
    if (frame_repair_take(pump.repair, &ready))
        let_go(&ready);
    give_back();
    if (frames != 0)
        log_figures(nobody_took);
    LOGD("breakup repair: pump stopped");
    return NULL;
}

/* ---- starting and stopping (the main thread) ----------------------------------------------- */

/* Something of the media library's could not be taken down. Ending the program does that. */
static void ask_for_restart(const char *why) {
    LOGE("breakup repair: %s: this program must start again, and the repair stays off", why);
    pump.needs_restart = true;
    repair_give_up();
}

static void close_input(int still_out) {
    AW_MPI_VI_DisableVirChn(pump.dev, pump.chn);
    if (still_out != 0) /* destroying it would wait for them, without a time limit */
        ask_for_restart("frames never came back");
    else if (AW_MPI_VI_DestoryVirChn(pump.dev, pump.chn) != SUCCESS)
        ask_for_restart("the input channel cannot be destroyed");
    pump.chn = MM_INVALID_CHN;
}

/* When the pump does not start after all. The library may wait without a time limit here, too. */
static void abandon_input(void) {
    repair_watchdog(REPAIR_HANG_SECONDS);
    close_input(0);
    repair_watchdog(0);
}

/* An input channel of the pump's own: the first that is free. */
static bool open_input(void) {
    AW_S32 err = SUCCESS;
    VI_CHN chn;

    for (chn = 0; chn < VIU_MAX_CHN_NUM; chn++) {
        err = AW_MPI_VI_CreateVirChn(pump.dev, chn, NULL);
        if (err == SUCCESS)
            break;
    }
    if (chn == VIU_MAX_CHN_NUM) {
        LOGE("breakup repair: no input channel (%x)", (unsigned)err);
        return false;
    }
    pump.chn = chn;
    err = AW_MPI_VI_EnableVirChn(pump.dev, chn);
    if (err != SUCCESS) {
        LOGE("breakup repair: input channel %d does not start (%x)", chn, (unsigned)err);
        abandon_input();
        return false;
    }
    return true;
}

static bool start_pump(VI_DEV dev, const repair_options *options) {
    if (repair_given_up() || pump.needs_restart) {
        LOGE("breakup repair: stays off until the next power cycle: it failed, or the program crashed while it ran (" REPAIR_OFF_FILE ")");
        return false;
    }
    repair_note_running(true); /* before anything that could crash */
    pump.dev = dev;
    pump.options = *options;
    pump.stop = false;
    pump.repair = frame_repair_create(options);
    if (pump.repair != NULL && open_input()) {
        int err = repair_thread_start(&pump.thread, pump_main, NULL);
        if (err == 0) {
            pump.running = true;
            return true;
        }
        LOGE("breakup repair: no thread (%s)", strerror(err));
        abandon_input();
    }
    frame_repair_destroy(pump.repair);
    pump.repair = NULL;
    repair_note_running(false);
    repair_give_up(); /* so that the menu program has the OSD recorded its own way again */
    return false;
}

static void stop_pump(void) {
    pthread_mutex_lock(&pump.lock);
    pump.stop = true;
    pthread_mutex_unlock(&pump.lock);
    pthread_join(pump.thread, NULL);
    pump.running = false;
    close_input(give_back());       /* (the pump's thread is gone: this one may) */
    pthread_mutex_lock(&pump.lock); /* an encoder that could not be destroyed may still hand frames back */
    memset(pump.held, 0, sizeof pump.held);
    memset(pump.sinks, 0, sizeof pump.sinks); /* from now on what it says is ignored */
    pthread_mutex_unlock(&pump.lock);
    frame_repair_destroy(pump.repair);
    pump.repair = NULL;
    pump.dev = MM_INVALID_DEV;
    repair_note_running(false);
}

int repair_pump_attach(VI_DEV dev, const repair_options *options) {
    int i = 0;

    while (i < MAX_SINKS && pump.sinks[i].state != SINK_FREE) /* only this thread frees or takes one */
        i++;
    if (i == MAX_SINKS || (pump.running && pump.dev != dev)) {
        LOGE("breakup repair: the pump has no room for this encoder");
        return REPAIR_PUMP_NO_SINK;
    }
    if (!pump.running) {
        if (!start_pump(dev, options))
            return REPAIR_PUMP_NO_SINK;
    } else if (options->debug != pump.options.debug || options->osd != pump.options.osd)
        LOGW("breakup repair: repair_debug=%d, repair_osd=%d ignored: the pump runs with %d, %d until all encoders have stopped",
             options->debug, options->osd, pump.options.debug, pump.options.osd);

    pthread_mutex_lock(&pump.lock);
    pump.sinks[i].chn = MM_INVALID_CHN;
    pump.sinks[i].missed = 0;
    pump.sinks[i].state = SINK_ATTACHED;
    pthread_mutex_unlock(&pump.lock);
    return i + 1;
}

void repair_pump_feed(int sink, VENC_CHN chn) {
    pthread_mutex_lock(&pump.lock);
    pump.sinks[sink - 1].chn = chn;
    pump.sinks[sink - 1].state = SINK_FED;
    pthread_mutex_unlock(&pump.lock);
}

void repair_pump_unfeed(int sink) {
    pthread_mutex_lock(&pump.send_lock); /* waits for a frame that is being sent right now */
    pthread_mutex_lock(&pump.lock);
    pump.sinks[sink - 1].state = SINK_ATTACHED;
    pthread_mutex_unlock(&pump.lock);
    pthread_mutex_unlock(&pump.send_lock);
}

void repair_pump_detach(int sink, bool destroyed) {
    bool last = true;
    int i;

    if (sink == REPAIR_PUMP_NO_SINK)
        return;
    if (!destroyed)
        ask_for_restart("an encoder cannot be destroyed");
    pthread_mutex_lock(&pump.lock);
    if (destroyed)
        for (i = 0; i < MAX_HELD; i++)
            pump.held[i].out &= ~(1u << (sink - 1)); /* it has nothing any more, whatever it has said */
    pump.sinks[sink - 1].state = destroyed ? SINK_FREE : SINK_LOST;
    for (i = 0; i < MAX_SINKS; i++)
        last = last && (pump.sinks[i].state == SINK_FREE || pump.sinks[i].state == SINK_LOST);
    pthread_mutex_unlock(&pump.lock);
    if (last)
        stop_pump();
}

bool repair_pump_needs_restart(void) {
    return pump.needs_restart;
}

#ifdef REPAIR_SIMULATOR
/* The program has been started again (the simulator's idea of it). */
void repair_pump_forget(void) {
    pump.needs_restart = false;
}
#endif

bool repair_pump_runs_on(VI_DEV dev) {
    return pump.running && pump.dev == dev;
}
