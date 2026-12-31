/*
 * Lays the goggles' OSD over a video frame, the way the FPGA used to mix it into the
 * picture the recorder gets.
 *
 * While the breakup repair is on, the FPGA leaves the OSD out of the recorder's picture
 * (an OSD digit that changes would look like breakup). The record program repairs the
 * clean picture and then, if "Record OSD" is on, puts the OSD back with this.
 *
 * The OSD comes from the menu program's frame buffer (/dev/fb0): 32-bit pixels, bytes
 * B, G, R, X, rows of `pitch` bytes. A pixel of exactly 0x7f7f7f (the fourth byte is
 * ignored) is empty; every other pixel replaces the picture's pixel. The FPGA writes the
 * OSD at limited range (16..235) with BT.709 colours, and so does this.
 *
 * The OSD is converted once into a compact list of 16-pixel pieces (osd_mix_begin,
 * osd_mix_rows, osd_mix_end), which can be laid over many frames (osd_mix_apply). The
 * cost of laying it over grows with the area the OSD covers, not with the picture size.
 *
 * Frame: 8-bit YUV 4:2:0, luma, then one plane of interleaved colour pairs (NV12: U then
 * V; NV21: V then U). Width must be a multiple of 16 and height a multiple of 2.
 *
 * Plain C with NEON for the inner loops; no dependencies, no threads. An osd_mix must not
 * be applied while it is being converted (between osd_mix_begin and osd_mix_end): to
 * convert in one thread and apply in another, keep two and swap them.
 */
#ifndef OSD_MIX_H
#define OSD_MIX_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OSD_MIX_EMPTY 0x7f7f7fu /* the frame buffer's "no OSD here" colour, as 0xRRGGBB */

typedef struct osd_mix osd_mix;

/* For pictures of width x height. vu: 1 if the colour plane holds V before U (NV21), 0
   for NV12. Returns NULL if the size is unsupported (width a multiple of 16, height even,
   both at most 4096) or memory runs out. All memory is taken here, enough for an OSD over
   the whole picture: 36 bytes per 16 x 1 luma piece and per 16 x 2 colour piece, about
   7 MB at 1920x1080 and 3 MB at 1280x720, of which only what an OSD uses is ever touched.
   An osd_mix starts out empty (applying it changes nothing). */
osd_mix *osd_mix_create(int width, int height, int vu);
void osd_mix_destroy(osd_mix *m);

/* Convert an OSD: osd_mix_begin, then osd_mix_rows for the rows in order, from row 0 to
   the last, in as many calls as wanted; each call takes an even number of rows starting
   at an even row. osd_mix_end completes it. Rows never handed in count as empty.
   `rows` points at the first of the rows handed in; `pitch` is the bytes from one row
   to the next (at least width * 4). The frame buffer is only read, and only the rows
   handed in, width * 4 bytes of each. Calls that break these rules are ignored, as are
   rows already converted, rows outside the picture, an odd last row, and calls outside
   osd_mix_begin .. osd_mix_end. osd_mix_begin also starts over a conversion not ended. */
void osd_mix_begin(osd_mix *m);
void osd_mix_rows(osd_mix *m, const uint8_t *rows, int pitch, int first_row, int count);
void osd_mix_end(osd_mix *m);

/* Lay the converted OSD over a frame. luma: the luma plane, rows of luma_stride
   bytes; colour: the colour plane, rows of colour_stride bytes (height / 2 rows). Luma
   pixels under the OSD are replaced; each colour pair is mixed by how many of its four
   luma pixels the OSD covers (a quarter for each). Writes only the 16-byte pieces the OSD
   touches, within the picture's width. Does nothing between osd_mix_begin and osd_mix_end,
   or if a stride is below the width or a plane is missing. */
void osd_mix_apply(const osd_mix *m, uint8_t *luma, int luma_stride,
                   uint8_t *colour, int colour_stride);

/* Of the converted OSD: how many pixels it covers (0: nothing to lay over; also 0 while
   a conversion is under way). */
int osd_mix_pixels(const osd_mix *m);

#ifdef __cplusplus
}
#endif

#endif
