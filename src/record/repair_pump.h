/*
 * The breakup repair's way from the video input to the encoders.
 *
 * Normally each encoder (the DVR's, the WiFi stream's) has a video input channel of its own
 * bound straight to it, and the media library moves the frames. With the repair on, the
 * encoders are fed by this pump instead: one thread fetches each frame from one input
 * channel, has it repaired once (frame_repair.h), and sends it to every encoder.
 *
 * All input channels hand out the same buffers, so a frame cannot be repaired for one encoder
 * and left alone for another: either all encoders are fed by the pump, or none. Whoever sets
 * the encoders up sees to that (vi2venc.c).
 *
 * One encoder's way through the pump, always from the same thread (the program's main thread):
 *
 *     repair_pump_attach     while it is set up. All of the pump's that can fail happens here: if it
 *                            does, the encoder can still get an input channel of its own.
 *     repair_pump_feed       once it receives pictures
 *     repair_pump_unfeed     before it stops
 *     (the encoder is stopped and reset: it hands back the frames it still has)
 *     repair_pump_detach     once it is destroyed, or has refused that. The pump stops with its last
 *                            encoder.
 *
 * A frame counts as returned only when it is known to be: the encoder has handed it back, or does not
 * exist any more. Should that never happen, the pump leaves its input channel open rather than have
 * the vendor library wait for the frame for ever; repair_pump_needs_restart says so then.
 */
#ifndef REPAIR_PUMP_H
#define REPAIR_PUMP_H

#include "frame_repair.h"

#include <stdbool.h>

#include <media/mm_comm_venc.h>
#include <media/mm_comm_vi.h>

#define REPAIR_PUMP_NO_SINK 0 /* sinks count from 1 */

/* Set the pump up for one more encoder; the first one starts it, on this input device (which
   must be running) and with these options. Returns the encoder's sink, for the other calls, or
   REPAIR_PUMP_NO_SINK, with the reason in the log and nothing left behind. */
int repair_pump_attach(VI_DEV dev, const repair_options *options);

/* From now on the encoder `chn` gets frames. */
void repair_pump_feed(int sink, VENC_CHN chn);

/* It gets no more of them once this returns. */
void repair_pump_unfeed(int sink);

/* The encoder was destroyed, or (`destroyed` false) could not be: then it may still have frames. Stops
   the pump if this was the last one, and waits for it. REPAIR_PUMP_NO_SINK is ignored. */
void repair_pump_detach(int sink, bool destroyed);

/* Is something left that only the end of the program cleans up? Then leave the video input alone,
   and end the program once nothing is being recorded or streamed; script/record.sh starts it again. */
bool repair_pump_needs_restart(void);

/* Does the pump feed encoders from this input device? */
bool repair_pump_runs_on(VI_DEV dev);

/* An encoder has handed a frame back (MPP_EVENT_RELEASE_VIDEO_BUFFER). From any thread: takes
   one lock for a moment, and calls nothing of the media library. */
void repair_pump_frame_back(VENC_CHN chn, const VIDEO_FRAME_INFO_S *frame);

#ifdef REPAIR_SIMULATOR
void repair_pump_forget(void);
#endif

#endif
