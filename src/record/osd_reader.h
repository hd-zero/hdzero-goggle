/*
 * Reads the OSD the menu program draws and lays it over frames.
 *
 * The menu program draws the OSD into the frame buffer /dev/fb0, from which the FPGA lays it
 * over the screens (and, while the breakup repair is off, over the recorder's picture). With
 * the repair on, the recorder's picture comes without it, and this puts it back afterwards.
 *
 * A thread of its own reads the frame buffer over and over and converts it (osd_mix.h). It is
 * made to stay out of the way of the threads that work on frames: it runs at a lower
 * priority, never takes more than a fifth of a core, and shares no lock with them. Finished
 * conversions are handed over by swapping one of three buffers in a single atomic step, so
 * neither side ever waits for the other.
 *
 * The OSD laid over a frame lags the screens by up to two passes over the frame buffer. That
 * memory is not cached, and how fast it is to read has never been measured on goggles. Going by
 * similar processors a pass takes 9 to 37 ms of processor time at 720p and 21 to 83 ms at 1080p,
 * and with the rests in between five times that: a lag of 0.2 to 0.4 s and 0.2 to 0.8 s. The log
 * line every 600 frames tells how many passes there were. (Reading it is what costs; there is
 * a way to have the kernel map it cached, FBIO_ENABLE_CACHE, but the menu program's drawing
 * would then need flushes to reach the screens.)
 *
 * The menu program writes the frame buffer while it is read: a pass may catch an OSD half
 * updated, as the FPGA may.
 */
#ifndef OSD_READER_H
#define OSD_READER_H

#include <stdbool.h>
#include <stdint.h>

typedef struct osd_reader osd_reader;

typedef struct {
    unsigned passes; /* complete readings of the frame buffer */
    unsigned cpu_us; /* processor time they took together (wraps after 71 minutes of it) */
    unsigned worst_us;
} osd_reader_stats;

/* Start reading, for frames of this size with their colour as VU pairs (NV21) or UV (NV12).
   NULL, with the reason in the log, if that cannot be done. */
osd_reader *osd_reader_start(int width, int height, bool vu);

/* Stop the thread, wait for it (at most one band of rows, about a millisecond), and let go of
   everything. NULL is ignored. */
void osd_reader_stop(osd_reader *r);

/* Lay the newest OSD over a frame of the size and layout given to osd_reader_start, with rows
   of `stride` bytes in both planes. Returns how many pixels it covered; 0 means that the frame
   was not written to. Only one thread may call this. */
int osd_reader_apply(osd_reader *r, uint8_t *luma, uint8_t *colour, int stride);

/* What the thread has done since the last call. */
void osd_reader_take_stats(osd_reader *r, osd_reader_stats *stats);

#endif
