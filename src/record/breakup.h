/*
 * Breakup detection and repair for HDZero video, as a streaming C library.
 *
 * This is the method of dvr_breakup.py with no dependencies, meant to sit between
 * a raw video source and an encoder (the goggles' record/WiFi path). Feed frames
 * in order; each one is repaired in place.
 *
 * A frame is 8-bit YUV 4:2:0: luma at full size, colour at half size in both
 * directions, either as two planes (bk_process) or as one plane of interleaved
 * pairs, NV12 or NV21 (bk_process_nv).
 *
 * The frame must be the picture as the link sent it, not scaled: the method works
 * on the link's 8x8 pixel blocks, starting at the top left corner. Width must be a
 * multiple of 16 and height a multiple of 8 (1280x720 and 1920x1080 both are).
 *
 * The caller's frame is read once, front to back, and written only where a block
 * is repaired. Everything else happens on the library's own copy.
 */
#ifndef BREAKUP_H
#define BREAKUP_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BK_BLOCK 8 /* the link's transform block, luma pixels */

typedef struct bk_state bk_state;

/* Returns NULL if the size is unsupported or memory runs out. All memory is taken here. */
bk_state *bk_create(int width, int height);
void bk_destroy(bk_state *state);

/* Forget the past: the next frame is treated as the first. Use after frames were skipped. */
void bk_reset(bk_state *state);

/* The longest a block may be held, in frames (1..250; default 30). Set it from the frame rate. */
void bk_set_max_hold(bk_state *state, int frames);

/*
 * Limit the expensive part of the work per frame: at most this many blocks are compared with
 * the past (0, the default, means no limit). Blocks beyond the limit are shown as received.
 * A badly damaged frame costs several times a clean one; this is how a caller with a fixed
 * time per frame keeps that bounded.
 */
void bk_set_work_limit(bk_state *state, int blocks);

/*
 * Overlay: pixels that were drawn onto the picture after the link, such as the goggles' OSD.
 * They are not judged (a digit that changes looks like breakup) and never overwritten: a block
 * the overlay touches is still repaired, around it.
 *
 * The overlay is a bitmap, one bit per luma pixel: each picture row is width / 8 bytes, the
 * leftmost pixel of a byte in its top bit; 1 = overlay. bk_overlay_rows sets `rows` rows of it
 * from `first_row` on (bits = NULL clears them); the other rows keep what they had. It costs
 * next to nothing when the rows have not changed. bk_reset leaves the overlay alone.
 */
void bk_overlay_rows(bk_state *state, int first_row, int rows, const uint8_t *bits);
#define BK_OVERLAY_MAX_BYTES 512 /* the longest row of that bitmap: the widest picture is 4096 */

/*
 * One row of such a bitmap from one row of a picture with four bytes per pixel (blue, green,
 * red, unused), as a frame buffer has: every pixel whose colour is not `empty` (0xRRGGBB)
 * is overlay. Writes width / 8 bytes.
 */
void bk_bits_from_bgrx(const uint8_t *pixels, int width, uint32_t empty, uint8_t *bits);

/* Blocks per frame: (height / BK_BLOCK) rows of (width / BK_BLOCK). */
int bk_rows(const bk_state *state);
int bk_cols(const bk_state *state);

/* After a frame: how many blocks were compared with the past, and whether the limit was hit. */
int bk_last_work(const bk_state *state);
int bk_last_limited(const bk_state *state);

/*
 * Judge one frame and repair it in place: every block found to be breakup is
 * overwritten with its last good content.
 *
 * flags, if not NULL, receives one byte per block, row by row: 1 = breakup.
 * Returns the number of blocks flagged.
 */
int bk_process(bk_state *state,
               uint8_t *luma, int luma_stride,
               uint8_t *chroma_a, int chroma_a_stride,
               uint8_t *chroma_b, int chroma_b_stride,
               uint8_t *flags);

/* The same for NV12 / NV21: `chroma` holds width / 2 interleaved colour pairs per row. */
int bk_process_nv(bk_state *state,
                  uint8_t *luma, int luma_stride,
                  uint8_t *chroma, int chroma_stride,
                  uint8_t *flags);

#ifdef __cplusplus
}
#endif

#endif
