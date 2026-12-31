/*
 * What happens to each frame between the video input and the encoders: the breakup repair
 * (breakup.h), the OSD (osd_reader.h) and the CPU cache (frame_cache.h).
 *
 * It is a delay line of one frame. The repair compares each frame with the one before, as
 * repaired, so that one waits here until then; it must not change, or go back to the input,
 * before. Once it has served, it is finished (the OSD laid over it, its cache lines written
 * out) and handed out, ready for the encoders:
 *
 *     frame n   ---push--->  repaired against frame n-1, then waits
 *     frame n-1 <--ready---  finished
 *
 * A frame the repair cannot handle goes through the same way untouched, and so does every
 * frame while the repair takes too long (repair_budget.h). It never fails to hand a frame on that
 * was pushed.
 *
 * All calls for one frame_repair come from one thread. It does not touch the video input or
 * the encoders: who fetches, sends and releases frames is not its business.
 */
#ifndef FRAME_REPAIR_H
#define FRAME_REPAIR_H

#include <stdbool.h>
#include <stdint.h>

#include <media/mm_comm_video.h>

typedef struct {
    int debug;              /* [vi] repair_debug in record.conf, for a first test on a device: */
#define REPAIR_DEBUG_TINT 1 /* what is repaired is tinted, so a recording shows where */
#define REPAIR_DEBUG_IDLE 2 /* frames go through untouched: the path alone, without repair or OSD */
    bool osd;               /* [vi] repair_osd: lay the OSD over every frame */
    int rows_sent;          /* [vi] repair_rows: how many rows of pixels the link sends in this camera mode */
} repair_options;

typedef struct frame_repair frame_repair;

/* NULL, with the reason in the log, if there is no memory or no way to flush the CPU cache. */
frame_repair *frame_repair_create(const repair_options *options);

/* Take the frame that waits out first (frame_repair_take): it is only forgotten here. NULL is
   ignored. */
void frame_repair_destroy(frame_repair *r);

/* A new frame, which then waits. Returns true if another one was waiting: that is now finished
   and in *ready. */
bool frame_repair_push(frame_repair *r, const VIDEO_FRAME_INFO_S *frame, VIDEO_FRAME_INFO_S *ready);

/* Take out the frame that waits, finished, without a next one. False if none waits. */
bool frame_repair_take(frame_repair *r, VIDEO_FRAME_INFO_S *ready);

/* How long the frame that waits has done so, in microseconds; -1 if none waits. */
int64_t frame_repair_waiting_us(const frame_repair *r);

/* Frames went back unread after the last one pushed: the next is not compared with it. */
void frame_repair_skipped(frame_repair *r);

/* Write the figures since the last call to the log. */
void frame_repair_log(frame_repair *r);

#endif
