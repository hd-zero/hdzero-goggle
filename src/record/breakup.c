/*
 * See breakup.h. The method, in short (dvr_breakup.py explains it at length):
 *
 *   no neighbours  at least three of a block's four borders show a step that the
 *                  pixels beside the border do not prepare for
 *   no past        nothing like the block was at or near that place in the last
 *                  good picture, nor in the frame before
 *
 * A block failing both is breakup and keeps its last good content, for a limited
 * number of frames.
 *
 * How a frame is handled:
 *   1. It is copied once into the library's own picture `cur` (colour taken apart
 *      into two planes on the way) and halved for the motion search.
 *   2. Everything is measured on `cur` against `good`, the previous repaired picture.
 *   3. Broken blocks are copied from `good` into `cur` and into the caller's frame.
 *   4. `cur` becomes `good`.
 * So the caller's memory is read once, in order, which matters when it is slow
 * (capture buffers), and no picture is copied twice.
 *
 * Motion is followed per 16x16 macroblock by a small search instead of dense
 * optical flow, which is the one place this differs from the Python version.
 */
#include "breakup.h"

#include <stdlib.h>
#include <string.h>

/* The goggles' compiler (GCC 6) does not turn the inner loops into SIMD by itself, so on ARM
 * they are written out with NEON. Define BK_NO_SIMD to get the plain C everywhere. */
#if defined(__ARM_NEON) && !defined(BK_NO_SIMD)
#include <arm_neon.h>
#define BK_NEON 1
#endif

/* Per-stage timing for live/bench.py; compiled out unless BK_PROFILE is defined. */
#ifdef BK_PROFILE
#include <time.h>
double bk_profile_seconds[8];
const char *bk_profile_names[8];
static double bk_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}
#define BK_TIMED(slot, name, statement)             \
    do {                                            \
        double t0_ = bk_now();                      \
        statement;                                  \
        bk_profile_seconds[slot] += bk_now() - t0_; \
        bk_profile_names[slot] = name;              \
    } while (0)
#else
#define BK_TIMED(slot, name, statement) \
    do {                                \
        statement;                      \
    } while (0)
#endif

#define BK_MB       16 /* motion is followed per macroblock: 2 x 2 blocks, one colour block wide */
#define BK_PAD      32 /* spare bytes around each of the library's planes, so SIMD loads may overrun a row */
#define BK_MAX_SIZE 4096

/*
 * Thresholds: the same values and meaning as in dvr_breakup.py, but kept as whole numbers so
 * that nothing here needs floating point. A border step is held in eighths of a grey level, the
 * no-past measure in 64ths, and a macroblock's motion residual as its sum over 64 pixels.
 */
#define BK_STEP_UNIT                    8
#define BK_UNEXPLAINED_UNIT             64
#define BK_MIN_BORDER_STEP              (6 * BK_STEP_UNIT)
#define BK_MIN_UNEXPLAINED              (25 * BK_UNEXPLAINED_UNIT)
#define BK_CALM_BORDER_STEP             (3 * BK_STEP_UNIT)
#define BK_CALM_UNEXPLAINED             (12 * BK_UNEXPLAINED_UNIT)
#define BK_BORDER_STEP_OVER_CALM        6 /* a step counts if it is more than this many times the calm level */
/* The no-past measure counts if it is more than 5 times the calm level, where the calm level is
 * 1.5 times a macroblock's mean motion residual: 7.5 in all, written as 15 / 2. */
#define BK_UNEXPLAINED_OVER_RESIDUAL_X2 15
#define BK_NEIGHBOURHOOD                9 /* blocks; the calm level is the lower quartile over this square */
#define BK_RUN_PASSES                   2
#define BK_DEFAULT_MAX_HOLD             30

#define BK_MAX_WALK    8  /* half-size pixels the motion search may walk from its best guess */
#define BK_GOOD_ENOUGH 64 /* a match this close (summed over 64 pixels) is not searched further */

enum { BK_NOT_MEASURED = 0,
       BK_MEASURED = 1,
       BK_SKIPPED = 2 }; /* SKIPPED: wanted, but the work limit was reached */

struct bk_state {
    int width, height; /* luma */
    int cw, ch;        /* a colour plane */
    int hw, hh;        /* luma at half size */
    int rows, cols;    /* blocks */
    int mb_rows, mb_cols;
    int have_past;
    int max_hold, work_limit;
    int work, limited;            /* of the latest frame */
    int predicted_x, predicted_y; /* motion most of the previous frame had, half-size pixels */

    void *memory;     /* everything below lives in this one allocation */
    uint8_t *cur[3];  /* this frame: luma, colour, colour; becomes `good` once repaired */
    uint8_t *good[3]; /* the last repaired frame */
    uint8_t *raw[3];  /* what the blocks flagged last frame really contained (only those blocks are valid) */
    uint8_t *half_cur, *half_good;
    int8_t *coarse_x, *coarse_y; /* per macroblock, half-size pixels: where its content was in `good` */
    int8_t *motion_x, *motion_y; /* the same in luma pixels, settled to the pixel when first needed */
    uint8_t *settled;
    uint16_t *residual; /* per macroblock: difference left after following its motion, summed over 64 pixels */

    uint16_t *border_step;                   /* per block, in 1 / BK_STEP_UNIT grey levels */
    int32_t *unexplained;                    /* per block, in 1 / BK_UNEXPLAINED_UNIT grey levels; valid where measured */
    uint16_t *colour_step;                   /* scratch, per colour block */
    uint16_t *left_right[3], *top_bottom[3]; /* per plane: the steps at the blocks' side and top borders */
    uint8_t *measured;                       /* per block: BK_NOT_MEASURED / BK_MEASURED / BK_SKIPPED this frame */
    uint8_t *age, *broken, *seen;
    uint8_t *distrust; /* per block: shown as received although it may be damaged; not held again until seen clean */
    int any_distrust;
    int32_t *flagged, *flagged_before, *frontier; /* lists of block numbers */
    int flagged_count, flagged_before_count;

    /* Overlay: pixels drawn onto the picture after the link, such as an on-screen display. */
    uint8_t *overlay;      /* one bit per luma pixel: a byte per block column and pixel row, 0x80 the leftmost */
    uint8_t *overlaid;     /* per block: how many of its 64 pixels are overlay */
    uint8_t *mb_overlaid;  /* per macroblock: so much of it is overlay that its motion cannot be found from itself */
    int32_t *near_overlay; /* the blocks with overlay pixels, and their neighbours: their borders need a closer look */
    int near_count, any_overlay;
};

static int absdiff(int a, int b) { return a > b ? a - b : b - a; }
static int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
static int mini(int a, int b) { return a < b ? a : b; }

/* ---- overlay ----------------------------------------------------------------------- */

/*
 * An overlay (the goggles' OSD) is drawn onto the picture after the link, so it is neither
 * breakup nor something to judge breakup by: a digit that changes has sharp edges and no
 * past, exactly like a broken block. Its pixels are therefore left out of both tests, and
 * never overwritten. Everything here only runs for the few blocks an overlay touches.
 */

static int overlay_at(const bk_state *s, int x, int y) { return s->overlay[y * s->cols + (x >> 3)] & (0x80 >> (x & 7)); }

/* A colour sample belongs to 2 x 2 luma pixels: it is overlay if any of them is. */
static int overlay_at_colour(const bk_state *s, int x, int y) {
    int bits = s->overlay[(2 * y) * s->cols + (x >> 2)] | s->overlay[(2 * y + 1) * s->cols + (x >> 2)];
    return bits & (0xC0 >> ((2 * x) & 7));
}

/* Does a rectangle of luma pixels reach into a block that has overlay pixels? */
static int overlay_in(const bk_state *s, int x0, int y0, int w, int h) {
    int r0 = y0 >> 3, r1 = (y0 + h - 1) >> 3, c0 = x0 >> 3, c1 = (x0 + w - 1) >> 3, r, c;
    for (r = r0; r <= r1; r++)
        for (c = c0; c <= c1; c++)
            if (s->overlaid[r * s->cols + c])
                return 1;
    return 0;
}

/*
 * The step at one block border of the luma plane, judged only where none of the four pixels
 * across it is overlay. (x, y) is the border's first pixel on the far side; `down` says whether
 * the border runs down (between x - 1 and x) or across (between y - 1 and y).
 * Returns -1 if less than a quarter of the border can be seen.
 */
static int border_beside_overlay(const bk_state *s, int x, int y, int down) {
    int stride = down ? 1 : s->width, sum = 0, valid = 0, i, k;
    for (i = 0; i < BK_BLOCK; i++) {
        int px = down ? x : x + i, py = down ? y + i : y, hidden = 0;
        const uint8_t *q = s->cur[0] + py * s->width + px;
        int cross, before, after, excess;
        for (k = -2; k <= 1; k++)
            hidden |= down ? overlay_at(s, px + k, py) : overlay_at(s, px, py + k);
        if (hidden)
            continue;
        cross = absdiff(q[0], q[-stride]);
        before = absdiff(q[-stride], q[-2 * stride]);
        after = absdiff(q[stride], q[0]);
        excess = cross - (before > after ? before : after);
        if (excess > 0)
            sum += excess;
        valid++;
    }
    return valid >= BK_BLOCK / 4 ? sum * BK_BLOCK / valid : -1;
}

/*
 * Blocks with overlay pixels, and their neighbours, get their border step again from what can
 * be seen. A border that is hidden counts as the one border that is allowed not to jump; with
 * two hidden, both of the others must jump; with three, the block cannot start a run (it can
 * still join one). Colour is left out here: its samples are shared between pixels, overlay
 * and picture.
 */
static void borders_beside_overlay(bk_state *s) {
    int k, j;
    for (k = 0; k < s->near_count; k++) {
        int i = s->near_overlay[k], r = i / s->cols, c = i % s->cols, x = c * BK_BLOCK, y = r * BK_BLOCK;
        int step[4], known = 0, lowest = 0x7fffffff, second = 0x7fffffff;
        step[0] = c > 0 ? border_beside_overlay(s, x, y, 1) : 0;
        step[1] = c + 1 < s->cols ? border_beside_overlay(s, x + BK_BLOCK, y, 1) : 0;
        step[2] = r > 0 ? border_beside_overlay(s, x, y, 0) : 0;
        step[3] = r + 1 < s->rows ? border_beside_overlay(s, x, y + BK_BLOCK, 0) : 0;
        for (j = 0; j < 4; j++) {
            if (step[j] < 0)
                continue;
            known++;
            if (step[j] < lowest) {
                second = lowest;
                lowest = step[j];
            } else if (step[j] < second)
                second = step[j];
        }
        s->border_step[i] = (uint16_t)(known == 4 ? second : (known >= 2 ? lowest : 0));
    }
}

/*
 * The differences behind the no-past measure for one patch (BK_BLOCK wide, h high, in the luma
 * plane or a colour plane), over the pixels that are not overlay. A pixel is compared with the
 * same place and with the place the motion points to, unless that place is overlay; the better
 * of the two counts. Two sums: against the last good picture, and against the frame before as
 * it was received (see patch_difference_before).
 */
static void differences_beside_overlay(const bk_state *s, int plane, int x0, int y0, int h, int dx, int dy,
                                       int *against_good, int *against_before, int *valid) {
    int stride = plane ? s->cw : s->width, shift = plane ? 2 : 3;
    int x, y;
    for (y = 0; y < h; y++) {
        for (x = 0; x < BK_BLOCK; x++) {
            int sx = x0 + x, sy = y0 + y, mx = sx + dx, my = sy + dy, n, a, b, hidden;
            const uint8_t *from;
            if (plane ? overlay_at_colour(s, sx, sy) : overlay_at(s, sx, sy))
                continue;
            hidden = plane ? overlay_at_colour(s, mx, my) : overlay_at(s, mx, my);
            n = s->cur[plane][sy * stride + sx];
            a = absdiff(n, s->good[plane][sy * stride + sx]);
            b = hidden ? a : absdiff(n, s->good[plane][my * stride + mx]);
            *against_good += a < b ? a : b;
            from = s->age[(sy >> shift) * s->cols + (sx >> shift)] ? s->raw[plane] : s->good[plane];
            a = absdiff(n, from[sy * stride + sx]);
            from = s->age[(my >> shift) * s->cols + (mx >> shift)] ? s->raw[plane] : s->good[plane];
            b = hidden ? a : absdiff(n, from[my * stride + mx]);
            *against_before += a < b ? a : b;
            (*valid)++;
        }
    }
}

/* The no-past measure of a block that an overlay touches (or whose past lies under one), from
 * the pixels that can be seen, scaled as if all of them could. Too few: no verdict, 0. */
static int unexplained_beside_overlay(const bk_state *s, int r, int c, int dx, int dy) {
    int i = r * s->cols + c, cx = c / 2 * BK_BLOCK, cy = r * (BK_BLOCK / 2);
    int luma_good = 0, luma_before = 0, luma_valid = 0, colour_good = 0, colour_before = 0, colour_valid = 0, unused = 0;
    int value, before;

    differences_beside_overlay(s, 0, c * BK_BLOCK, r * BK_BLOCK, BK_BLOCK, dx, dy, &luma_good, &luma_before, &luma_valid);
    if (luma_valid < BK_BLOCK * BK_BLOCK / 4)
        return 0;
    differences_beside_overlay(s, 1, cx, cy, BK_BLOCK / 2, dx / 2, dy / 2, &colour_good, &colour_before, &colour_valid);
    differences_beside_overlay(s, 2, cx, cy, BK_BLOCK / 2, dx / 2, dy / 2, &colour_good, &colour_before, &unused);
    value = luma_good * (BK_BLOCK * BK_BLOCK) / luma_valid;
    before = luma_before * (BK_BLOCK * BK_BLOCK) / luma_valid;
    if (colour_valid >= BK_BLOCK) { /* luma over 64 pixels, colour over 32, as in measure_unexplained */
        value += 2 * (colour_good * (BK_BLOCK * BK_BLOCK / 2) / colour_valid);
        before += 2 * (colour_before * (BK_BLOCK * BK_BLOCK / 2) / colour_valid);
    }
    return !s->age[i] && before < value ? before : value;
}

/* ---- taking the frame in, and no neighbours ------------------------------------------ */

/*
 * A frame is far larger than the processor's cache, so every pass over it is paid for in memory
 * traffic. The frame is therefore taken in one band (one row of blocks) at a time, and whatever
 * needs the whole picture is done on the band while it is still in the cache: the copy, the
 * half-size picture, and the border measurements.
 */

/* `rows` rows of the half-size picture, out of 2 * rows rows of luma. */
static void halve_rows(const uint8_t *src, int width, int rows, uint8_t *dst) {
    int x, y;
    for (y = 0; y < rows; y++) {
        const uint8_t *a = src + 2 * y * width, *b = a + width;
        uint8_t *out = dst + y * (width / 2);
        x = 0;
#ifdef BK_NEON
        for (; x + 8 <= width / 2; x += 8) {
            uint16x8_t sum = vaddq_u16(vpaddlq_u8(vld1q_u8(a + 2 * x)), vpaddlq_u8(vld1q_u8(b + 2 * x)));
            vst1_u8(out + x, vrshrn_n_u16(sum, 2));
        }
#endif
        for (; x < width / 2; x++)
            out[x] = (uint8_t)((a[2 * x] + a[2 * x + 1] + b[2 * x] + b[2 * x + 1] + 2) >> 2);
    }
}

/* One row of the caller's colour into the two colour planes. step is 1 for separate planes, 2 for interleaved pairs. */
static void copy_colour_row(const uint8_t *a, const uint8_t *b, int step, int count, uint8_t *out_a, uint8_t *out_b) {
    int x = 0;
    if (step == 1) {
        memcpy(out_a, a, (size_t)count);
        memcpy(out_b, b, (size_t)count);
        return;
    }
#ifdef BK_NEON
    if (b == a + 1) {
        for (; x + 16 <= count; x += 16) {
            uint8x16x2_t pairs = vld2q_u8(a + 2 * x);
            vst1q_u8(out_a + x, pairs.val[0]);
            vst1q_u8(out_b + x, pairs.val[1]);
        }
    }
#endif
    for (; x < count; x++) {
        out_a[x] = a[2 * x];
        out_b[x] = b[2 * x];
    }
}

/*
 * A border step is how much the difference across a border exceeds the larger of the two
 * differences right beside it, averaged along the border (here: in 1 / BK_STEP_UNIT grey levels).
 *
 * The next two functions measure one band of 8 x bh blocks in one of the library's planes
 * (stride = width, padded). This one: the left border of every block, as cols + 1 values (the
 * last being the right border of the last block; the picture's own edges count as no step).
 */
static void band_left_right(const uint8_t *band, int width, int bh, uint16_t *lr) {
    const int bw = BK_BLOCK, cols = width / bw;
    const int scale = BK_BLOCK / bh; /* a border bh pixels long: its sum, times this, is in eighths */
    int i;
#ifdef BK_NEON
    int x0;
    /* All columns at once: the excess at every pixel, summed down the band. Only the columns that
     * are block borders are kept. Loads reach two bytes before and 17 after a 16-column group,
     * which the padding around the plane allows for. */
    for (x0 = 0; x0 < width; x0 += 16) {
        uint16x8_t low = vdupq_n_u16(0), high = vdupq_n_u16(0);
        for (i = 0; i < bh; i++) {
            const uint8_t *p = band + i * width + x0;
            uint8x16_t a = vld1q_u8(p - 2), b = vld1q_u8(p - 1), m = vld1q_u8(p), d = vld1q_u8(p + 1);
            uint8x16_t excess = vqsubq_u8(vabdq_u8(m, b), vmaxq_u8(vabdq_u8(b, a), vabdq_u8(d, m)));
            low = vaddw_u8(low, vget_low_u8(excess));
            high = vaddw_u8(high, vget_high_u8(excess));
        }
        lr[x0 / bw] = (uint16_t)(vgetq_lane_u16(low, 0) * scale);
        if (x0 + bw < width)
            lr[x0 / bw + 1] = (uint16_t)(vgetq_lane_u16(high, 0) * scale);
    }
#else
    int c;
    for (c = 1; c < cols; c++) {
        const uint8_t *p = band + c * bw;
        int sum = 0;
        for (i = 0; i < bh; i++, p += width) {
            int cross = absdiff(p[0], p[-1]);
            int before = absdiff(p[-1], p[-2]), after = absdiff(p[1], p[0]);
            int excess = cross - (before > after ? before : after);
            if (excess > 0)
                sum += excess;
        }
        lr[c] = (uint16_t)(sum * scale);
    }
#endif
    lr[0] = lr[cols] = 0;
}

/* And this one: the top border of every block of a band that is not the first. `row` is the band's first row. */
static void band_top(const uint8_t *row, int width, uint16_t *tb) {
    const int bw = BK_BLOCK;
#ifdef BK_NEON
    int x0;
    for (x0 = 0; x0 < width; x0 += 16) {
        uint8x16_t a = vld1q_u8(row - 2 * width + x0), b = vld1q_u8(row - width + x0);
        uint8x16_t m = vld1q_u8(row + x0), d = vld1q_u8(row + width + x0);
        uint8x16_t excess = vqsubq_u8(vabdq_u8(m, b), vmaxq_u8(vabdq_u8(b, a), vabdq_u8(d, m)));
        uint64x2_t sums = vpaddlq_u32(vpaddlq_u16(vpaddlq_u8(excess)));
        tb[x0 / bw] = (uint16_t)vgetq_lane_u64(sums, 0);
        if (x0 + bw < width)
            tb[x0 / bw + 1] = (uint16_t)vgetq_lane_u64(sums, 1);
    }
#else
    int c, i;
    for (c = 0; c < width / bw; c++) {
        const uint8_t *p = row + c * bw;
        int sum = 0;
        for (i = 0; i < bw; i++, p++) {
            int cross = absdiff(p[0], p[-width]);
            int before = absdiff(p[-width], p[-2 * width]), after = absdiff(p[width], p[0]);
            int excess = cross - (before > after ? before : after);
            if (excess > 0)
                sum += excess;
        }
        tb[c] = (uint16_t)sum;
    }
#endif
}

/*
 * Copy the caller's frame into `cur`, make the half-size picture, and (with `measure`) measure
 * every block border. step is 1 for separate colour planes, 2 for interleaved pairs.
 */
static void take_in(bk_state *s, const uint8_t *luma, int luma_stride, const uint8_t *chroma_a, int a_stride,
                    const uint8_t *chroma_b, int b_stride, int step, int measure) {
    const int hb = BK_BLOCK / 2, ccols = s->cols / 2;
    int r, y, p;
    for (r = 0; r < s->rows; r++) {
        uint8_t *band = s->cur[0] + (r * BK_BLOCK) * s->width;
        for (y = 0; y < BK_BLOCK; y++)
            memcpy(band + y * s->width, luma + (r * BK_BLOCK + y) * luma_stride, (size_t)s->width);
        for (y = r * hb; y < (r + 1) * hb; y++)
            copy_colour_row(chroma_a + y * a_stride, chroma_b + y * b_stride, step, s->cw,
                            s->cur[1] + y * s->cw, s->cur[2] + y * s->cw);
        halve_rows(band, s->width, hb, s->half_cur + (r * hb) * s->hw);
        if (!measure)
            continue;
        band_left_right(band, s->width, BK_BLOCK, s->left_right[0] + r * (s->cols + 1));
        if (r > 0) /* the two rows above are the band before, taken in a moment ago */
            band_top(band, s->width, s->top_bottom[0] + r * s->cols);
        for (p = 1; p < 3; p++) {
            const uint8_t *colour = s->cur[p] + (r * hb) * s->cw;
            band_left_right(colour, s->cw, hb, s->left_right[p] + r * (ccols + 1));
            if (r > 0)
                band_top(colour, s->cw, s->top_bottom[p] + r * ccols);
        }
    }
}

/*
 * Per block, the second smallest of its four border steps, so a high value means at least
 * three borders jump. top_bottom holds rows + 1 rows; the first and the last (the picture's
 * own edges) are never written and stay zero.
 */
static void second_smallest(const uint16_t *left_right, const uint16_t *top_bottom, int rows, int cols, uint16_t *out) {
    int r, c;
    for (r = 0; r < rows; r++) {
        const uint16_t *left = left_right + r * (cols + 1), *top = top_bottom + r * cols, *bottom = top + cols;
        uint16_t *to = out + r * cols;
        c = 0;
#ifdef BK_NEON
        for (; c + 8 <= cols; c += 8) {
            uint16x8_t l = vld1q_u16(left + c), rt = vld1q_u16(left + c + 1), t = vld1q_u16(top + c), b = vld1q_u16(bottom + c);
            uint16x8_t low1 = vminq_u16(l, rt), high1 = vmaxq_u16(l, rt), low2 = vminq_u16(t, b), high2 = vmaxq_u16(t, b);
            vst1q_u16(to + c, vminq_u16(vmaxq_u16(low1, low2), vminq_u16(high1, high2)));
        }
#endif
        for (; c < cols; c++) {
            int l = left[c], rt = left[c + 1], t = top[c], b = bottom[c];
            int low1 = l < rt ? l : rt, high1 = l < rt ? rt : l, low2 = t < b ? t : b, high2 = t < b ? b : t;
            int upper_low = low1 > low2 ? low1 : low2, lower_high = high1 < high2 ? high1 : high2;
            to[c] = (uint16_t)(upper_low < lower_high ? upper_low : lower_high);
        }
    }
}

/* Luma on the 8 x 8 grid, colour on its own grid; one colour block covers two luma blocks. */
static void measure_borders(bk_state *s) {
    int ccols = s->cols / 2, r, c;
    uint16_t *other = s->colour_step + s->rows * ccols;

    second_smallest(s->left_right[0], s->top_bottom[0], s->rows, s->cols, s->border_step);
    second_smallest(s->left_right[1], s->top_bottom[1], s->rows, ccols, s->colour_step);
    second_smallest(s->left_right[2], s->top_bottom[2], s->rows, ccols, other);
    for (r = 0; r < s->rows; r++) {
        const uint16_t *a = s->colour_step + r * ccols, *b = other + r * ccols;
        uint16_t *step = s->border_step + r * s->cols;
        for (c = 0; c < ccols; c++) {
            uint16_t both = (uint16_t)(a[c] + b[c]);
            if (both > step[2 * c])
                step[2 * c] = both;
            if (both > step[2 * c + 1])
                step[2 * c + 1] = both;
        }
    }
    if (s->any_overlay)
        borders_beside_overlay(s);
}

/* ---- no past ------------------------------------------------------------------- */

#ifdef BK_NEON
static int sum_u16x8(uint16x8_t v) {
    uint64x2_t wide = vpaddlq_u32(vpaddlq_u16(v));
    return (int)(vgetq_lane_u64(wide, 0) + vgetq_lane_u64(wide, 1));
}
#endif

/* Sums of absolute differences, with fixed sizes so that compilers which can, vectorise them. */
static int sad_8x8(const uint8_t *a, int a_stride, const uint8_t *b, int b_stride) {
#ifdef BK_NEON
    uint16x8_t sum = vdupq_n_u16(0);
    int y;
    for (y = 0; y < 8; y++, a += a_stride, b += b_stride)
        sum = vabal_u8(sum, vld1_u8(a), vld1_u8(b));
    return sum_u16x8(sum);
#else
    int x, y, sum = 0;
    for (y = 0; y < 8; y++, a += a_stride, b += b_stride)
        for (x = 0; x < 8; x++)
            sum += absdiff(a[x], b[x]);
    return sum;
#endif
}

/* 16 wide, every second row: enough to choose between neighbouring positions */
static int sad_16x8(const uint8_t *a, int a_stride, const uint8_t *b, int b_stride) {
#ifdef BK_NEON
    uint16x8_t sum = vdupq_n_u16(0);
    int y;
    for (y = 0; y < 8; y++, a += 2 * a_stride, b += 2 * b_stride) {
        uint8x16_t va = vld1q_u8(a), vb = vld1q_u8(b);
        sum = vabal_u8(sum, vget_low_u8(va), vget_low_u8(vb));
        sum = vabal_u8(sum, vget_high_u8(va), vget_high_u8(vb));
    }
    return sum_u16x8(sum);
#else
    int x, y, sum = 0;
    for (y = 0; y < 8; y++, a += 2 * a_stride, b += 2 * b_stride)
        for (x = 0; x < 16; x++)
            sum += absdiff(a[x], b[x]);
    return sum;
#endif
}

/*
 * For every macroblock, find roughly where its content was in the last good picture.
 *
 * At half size: start from the best of a few guesses (staying put, the scene's motion, what the
 * macroblocks to the left and above found), then walk downhill one pixel at a time. Motion in a
 * scene is smooth, so the guesses are usually right and the walk is short.
 *
 * Where the picture's height is not a whole number of macroblocks, the last row of them is
 * moved up so that it lies inside the picture.
 */
static void follow_motion(bk_state *s) {
    static const int step_x[4] = {1, -1, 0, 0}, step_y[4] = {0, 0, 1, -1};
    int hw = s->hw, hh = s->hh, half = BK_MB / 2;
    int my, mx, dx, dy, k;
    int hist_x[2 * 127 + 1], hist_y[2 * 127 + 1], seen, target, counted = 0;

    memset(hist_x, 0, sizeof hist_x);
    memset(hist_y, 0, sizeof hist_y);
    memset(s->settled, 0, (size_t)(s->mb_rows * s->mb_cols));

    for (my = 0; my < s->mb_rows; my++) {
        for (mx = 0; mx < s->mb_cols; mx++) {
            int mb = my * s->mb_cols + mx, x0 = mini(mx * half, hw - half), y0 = mini(my * half, hh - half);
            const uint8_t *now = s->half_cur + y0 * hw + x0;
            int best_x = 0, best_y = 0, best, walked, moved;
            int guess_x[3], guess_y[3];

            if (s->any_overlay && s->mb_overlaid[mb]) {
                /* An overlay does not move with the scene, and would hold the search in place. Go by
                 * the macroblock to the left, or by the scene, kept inside the picture. */
                int from_left = mx && !s->mb_overlaid[mb - 1];
                s->coarse_x[mb] = (int8_t)clampi(from_left ? s->coarse_x[mb - 1] : s->predicted_x, -x0, hw - half - x0);
                s->coarse_y[mb] = (int8_t)clampi(from_left ? s->coarse_y[mb - 1] : s->predicted_y, -y0, hh - half - y0);
                s->residual[mb] = 0xFFFF; /* says nothing about how calm it is here */
                continue;
            }
            guess_x[0] = s->predicted_x;
            guess_y[0] = s->predicted_y;
            guess_x[1] = mx ? s->coarse_x[mb - 1] : 0;
            guess_y[1] = mx ? s->coarse_y[mb - 1] : 0;
            guess_x[2] = my ? s->coarse_x[mb - s->mb_cols] : 0;
            guess_y[2] = my ? s->coarse_y[mb - s->mb_cols] : 0;
            best = sad_8x8(now, hw, s->half_good + y0 * hw + x0, hw); /* staying put wins ties */
            for (k = 0; k < 3; k++) {
                int cost;
                dx = guess_x[k];
                dy = guess_y[k];
                if ((dx == 0 && dy == 0) || (k && dx == guess_x[0] && dy == guess_y[0]))
                    continue;
                if (x0 + dx < 0 || x0 + dx + half > hw || y0 + dy < 0 || y0 + dy + half > hh)
                    continue;
                cost = sad_8x8(now, hw, s->half_good + (y0 + dy) * hw + x0 + dx, hw);
                if (cost < best) {
                    best = cost;
                    best_x = dx;
                    best_y = dy;
                }
            }
            for (walked = 0, moved = 1; moved && walked < BK_MAX_WALK && best > BK_GOOD_ENOUGH; walked++) {
                int from_x = best_x, from_y = best_y;
                moved = 0;
                for (k = 0; k < 4; k++) {
                    int cost;
                    dx = from_x + step_x[k];
                    dy = from_y + step_y[k];
                    if (x0 + dx < 0 || x0 + dx + half > hw || y0 + dy < 0 || y0 + dy + half > hh)
                        continue;
                    cost = sad_8x8(now, hw, s->half_good + (y0 + dy) * hw + x0 + dx, hw);
                    if (cost < best) {
                        best = cost;
                        best_x = dx;
                        best_y = dy;
                        moved = 1;
                    }
                }
            }
            best_x = clampi(best_x, -63, 63);
            best_y = clampi(best_y, -63, 63);
            s->coarse_x[mb] = (int8_t)best_x;
            s->coarse_y[mb] = (int8_t)best_y;
            s->residual[mb] = (uint16_t)best;
            hist_x[best_x + 127]++;
            hist_y[best_y + 127]++;
            counted++;
        }
    }

    /* the middle of what the macroblocks found is the scene's motion: next frame's starting guess */
    target = counted / 2;
    for (seen = 0, dx = 0; dx < 255; dx++) {
        seen += hist_x[dx];
        if (seen > target)
            break;
    }
    for (seen = 0, dy = 0; dy < 255; dy++) {
        seen += hist_y[dy];
        if (seen > target)
            break;
    }
    s->predicted_x = dx - 127;
    s->predicted_y = dy - 127;
}

/* Settle one macroblock's motion to the pixel at full size. Only needed where blocks are measured. */
static void settle_motion(bk_state *s, int mb) {
    int my = mb / s->mb_cols, mx = mb % s->mb_cols;
    int x0 = mini(mx * BK_MB, s->width - BK_MB), y0 = mini(my * BK_MB, s->height - BK_MB);
    const uint8_t *full = s->cur[0] + y0 * s->width + x0;
    int fx = 2 * s->coarse_x[mb], fy = 2 * s->coarse_y[mb], bx = fx, by = fy, dx, dy;
    int best;

    if (s->any_overlay && s->mb_overlaid[mb]) { /* its motion was not found from itself: nothing to refine */
        s->motion_x[mb] = (int8_t)fx;
        s->motion_y[mb] = (int8_t)fy;
        s->settled[mb] = 1;
        return;
    }
    best = sad_16x8(full, s->width, s->good[0] + (y0 + fy) * s->width + x0 + fx, s->width);
    for (dy = fy - 1; dy <= fy + 1 && best > 2 * BK_GOOD_ENOUGH; dy++) {
        int y = y0 + dy;
        if (y < 0 || y + BK_MB > s->height)
            continue;
        for (dx = fx - 1; dx <= fx + 1; dx++) {
            int x = x0 + dx, cost;
            if (x < 0 || x + BK_MB > s->width || (dx == fx && dy == fy))
                continue;
            cost = sad_16x8(full, s->width, s->good[0] + y * s->width + x, s->width);
            if (cost < best) {
                best = cost;
                bx = dx;
                by = dy;
            }
        }
    }
    s->motion_x[mb] = (int8_t)bx;
    s->motion_y[mb] = (int8_t)by;
    s->settled[mb] = 1;
}

/*
 * How badly `past` explains a patch of `now`, BK_BLOCK wide and h high: per pixel the better
 * of the same place and the place the motion points to, summed. Both are the library's own
 * planes of the same stride; the motion keeps the patch inside the picture.
 */
static int patch_difference(const uint8_t *now, const uint8_t *past, int stride, int x0, int y0, int h, int dx, int dy) {
    const uint8_t *n = now + y0 * stride + x0;
    const uint8_t *same = past + y0 * stride + x0;
    const uint8_t *moved = same + dy * stride + dx;
    int y;
#ifdef BK_NEON
    uint16x8_t total = vdupq_n_u16(0);
    if (dx == 0 && dy == 0) {
        for (y = 0; y < h; y++, n += stride, same += stride)
            total = vabal_u8(total, vld1_u8(n), vld1_u8(same));
        return sum_u16x8(total);
    }
    for (y = 0; y < h; y++, n += stride, same += stride, moved += stride) {
        uint8x8_t vn = vld1_u8(n);
        total = vaddw_u8(total, vmin_u8(vabd_u8(vn, vld1_u8(same)), vabd_u8(vn, vld1_u8(moved))));
    }
    return sum_u16x8(total);
#else
    int x, sum = 0;
    if (dx == 0 && dy == 0) {
        for (y = 0; y < h; y++, n += stride, same += stride)
            for (x = 0; x < BK_BLOCK; x++)
                sum += absdiff(n[x], same[x]);
        return sum;
    }
    for (y = 0; y < h; y++, n += stride, same += stride, moved += stride) {
        for (x = 0; x < BK_BLOCK; x++) {
            int a = absdiff(n[x], same[x]), b = absdiff(n[x], moved[x]);
            sum += a < b ? a : b;
        }
    }
    return sum;
#endif
}

/*
 * The frame before, as it was received, is not kept: it equals `good` everywhere except in the
 * blocks that were flagged then, and those are kept in `raw`. These two put it back together
 * for the rare patch that touches such a block.
 */
static int touches_flagged(const bk_state *s, int plane, int x0, int y0, int w, int h) {
    int shift = plane ? 2 : 3; /* pixels per block in this plane: 8 luma, 4 colour */
    int r0 = y0 >> shift, r1 = (y0 + h - 1) >> shift, c0 = x0 >> shift, c1 = (x0 + w - 1) >> shift;
    int r, c;
    for (r = r0; r <= r1; r++)
        for (c = c0; c <= c1; c++)
            if (s->age[r * s->cols + c])
                return 1;
    return 0;
}

static int patch_difference_before(const bk_state *s, int plane, int x0, int y0, int h, int dx, int dy) {
    int stride = plane ? s->cw : s->width, shift = plane ? 2 : 3;
    int x, y, sum = 0;
    for (y = 0; y < h; y++) {
        for (x = 0; x < BK_BLOCK; x++) {
            int n = s->cur[plane][(y0 + y) * stride + x0 + x];
            int sx = x0 + x, sy = y0 + y, mx = sx + dx, my = sy + dy, a, b;
            const uint8_t *from;
            from = s->age[(sy >> shift) * s->cols + (sx >> shift)] ? s->raw[plane] : s->good[plane];
            a = absdiff(n, from[sy * stride + sx]);
            from = s->age[(my >> shift) * s->cols + (mx >> shift)] ? s->raw[plane] : s->good[plane];
            b = absdiff(n, from[my * stride + mx]);
            sum += a < b ? a : b;
        }
    }
    return sum;
}

/*
 * The no-past measure of one block, worked out when first asked for: the mean difference
 * (luma plus both colour planes) to the best explanation the past offers. The last good picture
 * or the frame just before may explain a block, whichever does it better. But a block that
 * was just flagged cannot vouch for this one: damage can repeat.
 *
 * Returns 0 if the work limit does not allow another block.
 */
static int measure_unexplained(bk_state *s, int r, int c) {
    int i = r * s->cols + c, mb = (r / 2) * s->mb_cols + c / 2;
    int cx = c / 2 * BK_BLOCK, cy = r * (BK_BLOCK / 2); /* one colour block spans two luma blocks */
    int lx = c * BK_BLOCK, ly = r * BK_BLOCK;
    int dx, dy, luma, colour, value;

    if (s->measured[i] == BK_MEASURED)
        return 1;
    if (s->work_limit && s->work >= s->work_limit) {
        s->measured[i] = BK_SKIPPED;
        s->limited = 1;
        return 0;
    }
    if (!s->settled[mb])
        settle_motion(s, mb);
    dx = s->motion_x[mb];
    dy = s->motion_y[mb];

    if (s->any_overlay &&
        (overlay_in(s, lx, ly, BK_BLOCK, BK_BLOCK) || overlay_in(s, lx + dx, ly + dy, BK_BLOCK, BK_BLOCK) ||
         overlay_in(s, 2 * cx, ly, 2 * BK_BLOCK, BK_BLOCK) ||
         overlay_in(s, 2 * (cx + dx / 2), 2 * (cy + dy / 2), 2 * BK_BLOCK, BK_BLOCK))) {
        s->unexplained[i] = unexplained_beside_overlay(s, r, c, dx, dy);
        s->measured[i] = BK_MEASURED;
        s->work++;
        return 1;
    }
    luma = patch_difference(s->cur[0], s->good[0], s->width, lx, ly, BK_BLOCK, dx, dy);
    colour = patch_difference(s->cur[1], s->good[1], s->cw, cx, cy, BK_BLOCK / 2, dx / 2, dy / 2) +
             patch_difference(s->cur[2], s->good[2], s->cw, cx, cy, BK_BLOCK / 2, dx / 2, dy / 2);
    value = luma + 2 * colour; /* luma over 64 pixels, colour over 32: in 64ths of a grey level */

    /* At or below the calm floor the answer is already "has a past". Otherwise ask the frame
     * before as well, if it differed from the good picture anywhere this block looks. */
    if (!s->age[i] && value > BK_CALM_UNEXPLAINED &&
        (touches_flagged(s, 0, lx + dx, ly + dy, BK_BLOCK, BK_BLOCK) ||
         touches_flagged(s, 1, cx, cy, BK_BLOCK, BK_BLOCK / 2) ||
         touches_flagged(s, 1, cx + dx / 2, cy + dy / 2, BK_BLOCK, BK_BLOCK / 2))) {
        luma = patch_difference_before(s, 0, lx, ly, BK_BLOCK, dx, dy);
        colour = patch_difference_before(s, 1, cx, cy, BK_BLOCK / 2, dx / 2, dy / 2) +
                 patch_difference_before(s, 2, cx, cy, BK_BLOCK / 2, dx / 2, dy / 2);
        if (luma + 2 * colour < value)
            value = luma + 2 * colour;
    }
    s->unexplained[i] = value;
    s->measured[i] = BK_MEASURED;
    s->work++;
    return 1;
}

/* ---- the verdict ---------------------------------------------------------------- */

static int mirrored(int i, int n) { return i < 0 ? -i - 1 : (i >= n ? 2 * n - i - 1 : i); }

#ifdef BK_NEON
static unsigned vaddvq_u16_compat(uint16x8_t v) { /* the sum of the eight lanes (32-bit ARM has no vaddvq) */
    uint64x2_t wide = vpaddlq_u32(vpaddlq_u16(v));
    return (unsigned)(vgetq_lane_u64(wide, 0) + vgetq_lane_u64(wide, 1));
}
#endif

/*
 * Is the calm level around an entry below `level`? The calm level is the lower quartile of
 * `values` over a size x size neighbourhood (edges mirrored), so this only takes counting how
 * many of the neighbours lie below `level`.
 */
static int calmer_than(const uint16_t *values, int rows, int cols, int size, int r, int c, int level) {
    int reach = size / 2, needed = size * size / 4 + 1, below = 0, dr, dc;
    if (r >= reach && r < rows - reach && c >= reach && c < cols - reach) { /* the usual case: no edge nearby */
#ifdef BK_NEON
        if (size == 9) {
            uint16x8_t limit = vdupq_n_u16((uint16_t)level), count = vdupq_n_u16(0);
            for (dr = -reach; dr <= reach; dr++) {
                const uint16_t *line = values + (r + dr) * cols + c - reach;
                count = vsubq_u16(count, vcltq_u16(vld1q_u16(line), limit)); /* a match is all ones: minus one */
                below += line[8] < level;
            }
            return below + (int)vaddvq_u16_compat(count) >= needed;
        }
#endif
        for (dr = -reach; dr <= reach; dr++) {
            const uint16_t *line = values + (r + dr) * cols + c - reach;
            for (dc = 0; dc < size; dc++)
                below += line[dc] < level;
        }
        return below >= needed;
    }
    for (dr = -reach; dr <= reach; dr++) {
        const uint16_t *line = values + mirrored(r + dr, rows) * cols;
        for (dc = -reach; dc <= reach; dc++)
            below += line[mirrored(c + dc, cols)] < level;
    }
    return below >= needed;
}

/*
 * Where the surroundings are calm, a fainter broken block stands out, so the thresholds drop:
 * to a multiple of the calm level, between a floor and the normal value. Most blocks are below
 * the floor or above the normal value, and need no look at their surroundings at all.
 */
static int no_neighbours(const bk_state *s, int r, int c) {
    int step = s->border_step[r * s->cols + c];
    if (step <= BK_CALM_BORDER_STEP)
        return 0;
    if (step > BK_MIN_BORDER_STEP)
        return 1;
    /* calm level * BK_BORDER_STEP_OVER_CALM < step: the calm level is below step / 6, rounded up */
    return calmer_than(s->border_step, s->rows, s->cols, BK_NEIGHBOURHOOD, r, c,
                       (step + BK_BORDER_STEP_OVER_CALM - 1) / BK_BORDER_STEP_OVER_CALM);
}

/* 1: no past. 0: it has one. -1: not known, the work limit was reached. The calm level here
 * comes from what the motion search already knows: how well each macroblock was explained. */
static int no_past(bk_state *s, int r, int c) {
    int i = r * s->cols + c, answer, unexplained;
    if (!measure_unexplained(s, r, c))
        return -1;
    unexplained = s->unexplained[i];
    if (unexplained <= BK_CALM_UNEXPLAINED)
        answer = 0;
    else if (unexplained > BK_MIN_UNEXPLAINED)
        answer = 1;
    else /* residual * 15 / 2 < unexplained, both over 64 pixels: residual below 2 * unexplained / 15, rounded up */
        answer = calmer_than(s->residual, s->mb_rows, s->mb_cols, BK_NEIGHBOURHOOD / 2 + 1, r / 2, c / 2,
                             (2 * unexplained + BK_UNEXPLAINED_OVER_RESIDUAL_X2 - 1) / BK_UNEXPLAINED_OVER_RESIDUAL_X2);
    if (!answer)
        s->distrust[i] = 0; /* seen clean: it may be held again if it breaks */
    return answer;
}

/*
 * Working out the no-past measure is most of the cost, and most blocks cannot be flagged
 * whatever it says: a block needs either a border step of its own, or two flagged neighbours.
 * So it is only worked out for those.
 *
 * A block under distrust (let go after being held too long, or never measured because the work
 * limit was reached) is not flagged until it has been seen clean, or nothing suggests damage
 * there any more. Otherwise a long breakup would be frozen again the moment it was let go.
 */
static void verdict(bk_state *s) {
    int n = s->rows * s->cols, i, k, pass, r, c, from, until, found;

    memset(s->measured, BK_NOT_MEASURED, (size_t)n);
    memset(s->broken, 0, (size_t)n);
    s->work = s->limited = 0;
    s->flagged_count = 0;
    for (r = 0; r < s->rows; r++)
        for (c = 0; c < s->cols; c++) {
            i = r * s->cols + c;
            if (s->border_step[i] > BK_CALM_BORDER_STEP && no_neighbours(s, r, c) && no_past(s, r, c) == 1 && !s->distrust[i]) {
                s->broken[i] = 1;
                s->flagged[s->flagged_count++] = i;
            }
        }

    /* Damage comes in runs: inside one, garbage hides the step to its garbage neighbours. So a
     * block with no past that touches two flagged blocks is flagged as well. Only neighbours of
     * blocks flagged in the round before can newly qualify. */
    if (s->flagged_count)
        memset(s->seen, 0, (size_t)n);
    from = 0;
    for (pass = 0; pass < BK_RUN_PASSES && from < s->flagged_count; pass++) {
        until = s->flagged_count;
        found = 0;
        for (k = from; k < until; k++) {
            static const int dr[4] = {-1, 1, 0, 0}, dc[4] = {0, 0, -1, 1};
            int side;
            r = s->flagged[k] / s->cols;
            c = s->flagged[k] % s->cols;
            for (side = 0; side < 4; side++) {
                int nr = r + dr[side], nc = c + dc[side], touching;
                if (nr < 0 || nr >= s->rows || nc < 0 || nc >= s->cols)
                    continue;
                i = nr * s->cols + nc;
                if (s->broken[i] || s->seen[i] == pass + 1)
                    continue;
                s->seen[i] = (uint8_t)(pass + 1);
                touching = (nr > 0 && s->broken[i - s->cols]) + (nr < s->rows - 1 && s->broken[i + s->cols]) +
                           (nc > 0 && s->broken[i - 1]) + (nc < s->cols - 1 && s->broken[i + 1]);
                if (touching >= 2 && no_past(s, nr, nc) == 1 && !s->distrust[i])
                    s->frontier[found++] = i;
            }
        }
        for (k = 0; k < found; k++) { /* they count from the next round on */
            s->broken[s->frontier[k]] = 1;
            s->flagged[s->flagged_count++] = s->frontier[k];
        }
        from = until;
    }

    if (s->any_distrust || s->limited) {
        s->any_distrust = 0;
        for (i = 0; i < n; i++) {
            if (s->measured[i] == BK_SKIPPED)
                s->distrust[i] = 1; /* unknown, shown as received */
            else if (s->measured[i] == BK_NOT_MEASURED)
                s->distrust[i] = 0; /* nothing pointed at it this frame */
            s->any_distrust |= s->distrust[i];
        }
    }
}

/* ---- repair, and keeping the result ------------------------------------------------ */

static void copy_block(uint8_t *dst, int dst_stride, const uint8_t *src, int src_stride, int width, int height) {
    int y;
    for (y = 0; y < height; y++)
        memcpy(dst + y * dst_stride, src + y * src_stride, (size_t)width);
}

/* The same as in repair() for one block, but the overlay's pixels stay as they were received. */
static void repair_around_overlay(bk_state *s, int r, int c, uint8_t *luma, int luma_stride, uint8_t *chroma_a, int a_stride,
                                  uint8_t *chroma_b, int b_stride, int step) {
    const int hb = BK_BLOCK / 2;
    int lx = c * BK_BLOCK, ly = r * BK_BLOCK, x, y, p;

    copy_block(s->raw[0] + ly * s->width + lx, s->width, s->cur[0] + ly * s->width + lx, s->width, BK_BLOCK, BK_BLOCK);
    for (y = ly; y < ly + BK_BLOCK; y++)
        for (x = lx; x < lx + BK_BLOCK; x++)
            if (!overlay_at(s, x, y))
                luma[y * luma_stride + x] = s->cur[0][y * s->width + x] = s->good[0][y * s->width + x];
    for (y = 0; y < hb; y++)
        for (x = 0; x < hb; x++) {
            const uint8_t *q = s->cur[0] + (ly + 2 * y) * s->width + lx + 2 * x;
            s->half_cur[(r * hb + y) * s->hw + c * hb + x] = (uint8_t)((q[0] + q[1] + q[s->width] + q[s->width + 1] + 2) >> 2);
        }
    for (p = 1; p < 3; p++) {
        int out_stride = p == 1 ? a_stride : b_stride;
        uint8_t *out = p == 1 ? chroma_a : chroma_b;
        copy_block(s->raw[p] + (r * hb) * s->cw + c * hb, s->cw, s->cur[p] + (r * hb) * s->cw + c * hb, s->cw, hb, hb);
        for (y = r * hb; y < (r + 1) * hb; y++)
            for (x = c * hb; x < (c + 1) * hb; x++)
                if (!overlay_at_colour(s, x, y))
                    out[y * out_stride + x * step] = s->cur[p][y * s->cw + x] = s->good[p][y * s->cw + x];
    }
}

static int repair(bk_state *s, uint8_t *luma, int luma_stride, uint8_t *chroma_a, int a_stride,
                  uint8_t *chroma_b, int b_stride, int step, uint8_t *flags) {
    const int hb = BK_BLOCK / 2;
    int k, p, x, y, kept = 0;
    uint8_t *swap;
    int32_t *swap_list;

    /* A block held too long is let go: a picture that looks healthy but no longer updates is
     * worse than one that looks broken. */
    for (k = 0; k < s->flagged_count; k++) {
        int i = s->flagged[k];
        if (s->age[i] >= s->max_hold) {
            s->broken[i] = 0;
            s->distrust[i] = 1;
            s->any_distrust = 1;
        } else
            s->flagged[kept++] = i;
    }
    s->flagged_count = kept;
    for (k = 0; k < s->flagged_before_count; k++) /* a block's age is how long it has been held without a break */
        if (!s->broken[s->flagged_before[k]])
            s->age[s->flagged_before[k]] = 0;
    if (flags)
        memcpy(flags, s->broken, (size_t)(s->rows * s->cols));

    for (k = 0; k < s->flagged_count; k++) {
        int i = s->flagged[k], r = i / s->cols, c = i % s->cols;
        s->age[i]++;
        if (s->any_overlay && s->overlaid[i]) {
            repair_around_overlay(s, r, c, luma, luma_stride, chroma_a, a_stride, chroma_b, b_stride, step);
            continue;
        }
        /* keep what was received (the next frame may ask), then put the good content into our
         * picture, its half-size copy, and the caller's frame */
        copy_block(s->raw[0] + (r * BK_BLOCK) * s->width + c * BK_BLOCK, s->width,
                   s->cur[0] + (r * BK_BLOCK) * s->width + c * BK_BLOCK, s->width, BK_BLOCK, BK_BLOCK);
        copy_block(s->cur[0] + (r * BK_BLOCK) * s->width + c * BK_BLOCK, s->width,
                   s->good[0] + (r * BK_BLOCK) * s->width + c * BK_BLOCK, s->width, BK_BLOCK, BK_BLOCK);
        copy_block(luma + (r * BK_BLOCK) * luma_stride + c * BK_BLOCK, luma_stride,
                   s->good[0] + (r * BK_BLOCK) * s->width + c * BK_BLOCK, s->width, BK_BLOCK, BK_BLOCK);
        copy_block(s->half_cur + (r * hb) * s->hw + c * hb, s->hw, s->half_good + (r * hb) * s->hw + c * hb, s->hw, hb, hb);
        for (p = 1; p < 3; p++) {
            const uint8_t *good = s->good[p] + (r * hb) * s->cw + c * hb;
            int out_stride = p == 1 ? a_stride : b_stride;
            uint8_t *out = (p == 1 ? chroma_a : chroma_b) + (r * hb) * out_stride + c * hb * step;
            copy_block(s->raw[p] + (r * hb) * s->cw + c * hb, s->cw, s->cur[p] + (r * hb) * s->cw + c * hb, s->cw, hb, hb);
            copy_block(s->cur[p] + (r * hb) * s->cw + c * hb, s->cw, good, s->cw, hb, hb);
            for (y = 0; y < hb; y++)
                for (x = 0; x < hb; x++)
                    out[y * out_stride + x * step] = good[y * s->cw + x];
        }
    }

    swap_list = s->flagged_before;
    s->flagged_before = s->flagged;
    s->flagged_before_count = s->flagged_count;
    s->flagged = swap_list;
    s->flagged_count = 0;
    for (p = 0; p < 3; p++) {
        swap = s->good[p];
        s->good[p] = s->cur[p];
        s->cur[p] = swap;
    }
    swap = s->half_good;
    s->half_good = s->half_cur;
    s->half_cur = swap;
    return kept;
}

static int process(bk_state *s, uint8_t *luma, int luma_stride, uint8_t *chroma_a, int a_stride,
                   uint8_t *chroma_b, int b_stride, int step, uint8_t *flags) {
    int flagged = 0;

    BK_TIMED(0, "take in", take_in(s, luma, luma_stride, chroma_a, a_stride, chroma_b, b_stride, step, s->have_past));
    if (!s->have_past) { /* nothing to compare the first frame with */
        memset(s->broken, 0, (size_t)(s->rows * s->cols));
        s->flagged_count = 0;
        s->have_past = 1;
        s->work = s->limited = 0;
        return repair(s, luma, luma_stride, chroma_a, a_stride, chroma_b, b_stride, step, flags);
    }
    BK_TIMED(1, "borders", measure_borders(s));
    BK_TIMED(2, "motion", follow_motion(s));
    BK_TIMED(3, "verdict", verdict(s));
    BK_TIMED(4, "repair", flagged = repair(s, luma, luma_stride, chroma_a, a_stride, chroma_b, b_stride, step, flags));
    return flagged;
}

/* ---- public --------------------------------------------------------------------- */

bk_state *bk_create(int width, int height) {
    bk_state *s;
    size_t total = 0, offset[40], luma, colour, half, blocks, mbs;
    int count = 0, i;
    uint8_t *base;

    if (width < 2 * BK_MB || height < 2 * BK_MB || width > BK_MAX_SIZE || height > BK_MAX_SIZE ||
        width % BK_MB || height % BK_BLOCK)
        return NULL;
    s = (bk_state *)calloc(1, sizeof *s);
    if (!s)
        return NULL;
    s->width = width;
    s->height = height;
    s->cw = width / 2;
    s->ch = height / 2;
    s->hw = width / 2;
    s->hh = height / 2;
    s->rows = height / BK_BLOCK;
    s->cols = width / BK_BLOCK;
    s->mb_rows = (height + BK_MB - 1) / BK_MB;
    s->mb_cols = width / BK_MB;
    s->max_hold = BK_DEFAULT_MAX_HOLD;

    luma = (size_t)width * height;
    colour = (size_t)s->cw * s->ch;
    half = (size_t)s->hw * s->hh;
    blocks = (size_t)s->rows * s->cols;
    mbs = (size_t)s->mb_rows * s->mb_cols;

/* one allocation, carved up: each piece starts on a 16-byte boundary with padding around it */
#define BK_PIECE(bytes)                        \
    do {                                       \
        total = (total + 15) & ~(size_t)15;    \
        offset[count++] = total + BK_PAD;      \
        total += (size_t)(bytes) + 2 * BK_PAD; \
    } while (0)
    for (i = 0; i < 3; i++) /* 0..2: cur, good, raw luma */
        BK_PIECE(luma);
    for (i = 0; i < 6; i++) /* 3..8: cur, good, raw colour, two planes each */
        BK_PIECE(colour);
    BK_PIECE(half);         /* 9 half_cur */
    BK_PIECE(half);         /* 10 half_good */
    for (i = 0; i < 5; i++) /* 11..15: coarse x/y, motion x/y, settled */
        BK_PIECE(mbs);
    BK_PIECE(mbs * sizeof(uint16_t));                          /* 16 residual */
    BK_PIECE(blocks * sizeof(uint16_t));                       /* 17 border_step */
    BK_PIECE(blocks * sizeof(int32_t));                        /* 18 unexplained */
    BK_PIECE(blocks * sizeof(uint16_t));                       /* 19 colour_step: two grids of half the columns */
    BK_PIECE((blocks + s->rows + s->cols) * sizeof(uint16_t)); /* 20 left_right */
    BK_PIECE((blocks + s->rows + s->cols) * sizeof(uint16_t)); /* 21 top_bottom */
    for (i = 0; i < 5; i++)                                    /* 22..26: measured, age, broken, seen, distrust */
        BK_PIECE(blocks);
    for (i = 0; i < 3; i++) /* 27..29: flagged, flagged_before, frontier */
        BK_PIECE(blocks * sizeof(int32_t));
    for (i = 0; i < 4; i++) /* 30..33: left_right and top_bottom of the two colour planes */
        BK_PIECE((blocks + s->rows + s->cols) * sizeof(uint16_t));
    BK_PIECE((size_t)height * s->cols); /* 34 overlay */
    BK_PIECE(blocks);                   /* 35 overlaid */
    BK_PIECE(mbs);                      /* 36 mb_overlaid */
    BK_PIECE(blocks * sizeof(int32_t)); /* 37 near_overlay */
#undef BK_PIECE

    base = (uint8_t *)calloc(1, total);
    if (!base) {
        free(s);
        return NULL;
    }
    s->memory = base;
    s->cur[0] = base + offset[0];
    s->good[0] = base + offset[1];
    s->raw[0] = base + offset[2];
    s->cur[1] = base + offset[3];
    s->cur[2] = base + offset[4];
    s->good[1] = base + offset[5];
    s->good[2] = base + offset[6];
    s->raw[1] = base + offset[7];
    s->raw[2] = base + offset[8];
    s->half_cur = base + offset[9];
    s->half_good = base + offset[10];
    s->coarse_x = (int8_t *)(base + offset[11]);
    s->coarse_y = (int8_t *)(base + offset[12]);
    s->motion_x = (int8_t *)(base + offset[13]);
    s->motion_y = (int8_t *)(base + offset[14]);
    s->settled = base + offset[15];
    s->residual = (uint16_t *)(base + offset[16]);
    s->border_step = (uint16_t *)(base + offset[17]);
    s->unexplained = (int32_t *)(base + offset[18]);
    s->colour_step = (uint16_t *)(base + offset[19]);
    s->left_right[0] = (uint16_t *)(base + offset[20]);
    s->top_bottom[0] = (uint16_t *)(base + offset[21]);
    s->left_right[1] = (uint16_t *)(base + offset[30]);
    s->left_right[2] = (uint16_t *)(base + offset[31]);
    s->top_bottom[1] = (uint16_t *)(base + offset[32]);
    s->top_bottom[2] = (uint16_t *)(base + offset[33]);
    s->measured = base + offset[22];
    s->age = base + offset[23];
    s->broken = base + offset[24];
    s->seen = base + offset[25];
    s->distrust = base + offset[26];
    s->flagged = (int32_t *)(base + offset[27]);
    s->flagged_before = (int32_t *)(base + offset[28]);
    s->frontier = (int32_t *)(base + offset[29]);
    s->overlay = base + offset[34];
    s->overlaid = base + offset[35];
    s->mb_overlaid = base + offset[36];
    s->near_overlay = (int32_t *)(base + offset[37]);
    return s;
}

void bk_destroy(bk_state *s) {
    if (!s)
        return;
    free(s->memory);
    free(s);
}

void bk_reset(bk_state *s) {
    size_t blocks = (size_t)s->rows * s->cols, mbs = (size_t)s->mb_rows * s->mb_cols;
    s->have_past = 0;
    s->predicted_x = s->predicted_y = 0;
    s->work = s->limited = 0;
    s->any_distrust = 0;
    s->flagged_count = s->flagged_before_count = 0;
    memset(s->age, 0, blocks);
    memset(s->distrust, 0, blocks);
    memset(s->coarse_x, 0, mbs);
    memset(s->coarse_y, 0, mbs);
}

void bk_set_max_hold(bk_state *s, int frames) { s->max_hold = clampi(frames, 1, 250); }

void bk_overlay_rows(bk_state *s, int first_row, int rows, const uint8_t *bits) {
    int r, c, y, mb, last_row;
    uint8_t *mine;

    if (first_row < 0 || rows <= 0 || first_row + rows > s->height)
        return;
    mine = s->overlay + (size_t)first_row * s->cols;
    if (bits) {
        if (!memcmp(mine, bits, (size_t)rows * s->cols))
            return; /* the usual case: nothing moved */
        memcpy(mine, bits, (size_t)rows * s->cols);
    } else
        memset(mine, 0, (size_t)rows * s->cols);

    /* per block: how much of it is overlay */
    last_row = (first_row + rows - 1) / BK_BLOCK;
    for (r = first_row / BK_BLOCK; r <= last_row; r++)
        for (c = 0; c < s->cols; c++) {
            int count = 0;
            for (y = r * BK_BLOCK; y < (r + 1) * BK_BLOCK; y++) {
                unsigned b = s->overlay[y * s->cols + c];
                for (; b; b &= b - 1)
                    count++;
            }
            s->overlaid[r * s->cols + c] = (uint8_t)count;
        }

    /* which macroblocks cannot find their own motion, and which blocks have overlay beside them */
    memset(s->mb_overlaid, 0, (size_t)(s->mb_rows * s->mb_cols));
    s->near_count = s->any_overlay = 0;
    for (r = 0; r < s->rows; r++)
        for (c = 0; c < s->cols; c++) {
            int i = r * s->cols + c, weight;
            if (s->overlaid[i] || (c && s->overlaid[i - 1]) || (c + 1 < s->cols && s->overlaid[i + 1]) ||
                (r && s->overlaid[i - s->cols]) || (r + 1 < s->rows && s->overlaid[i + s->cols]))
                s->near_overlay[s->near_count++] = i;
            if (!s->overlaid[i])
                continue;
            s->any_overlay = 1;
            mb = (r / 2) * s->mb_cols + c / 2; /* an eighth of a macroblock is enough to mislead its search */
            weight = s->mb_overlaid[mb] + (s->overlaid[i] + 7) / 8;
            s->mb_overlaid[mb] = (uint8_t)(weight > 255 ? 255 : weight);
        }
    for (mb = 0; mb < s->mb_rows * s->mb_cols; mb++)
        s->mb_overlaid[mb] = s->mb_overlaid[mb] >= BK_MB * BK_MB / 8 / 8;
}

void bk_bits_from_bgrx(const uint8_t *pixels, int width, uint32_t empty, uint8_t *bits) {
    const uint8_t blue = (uint8_t)empty, green = (uint8_t)(empty >> 8), red = (uint8_t)(empty >> 16);
    int x = 0, k;
#ifdef BK_NEON
    static const uint8_t weight[16] = {0x80, 0x40, 0x20, 0x10, 8, 4, 2, 1, 0x80, 0x40, 0x20, 0x10, 8, 4, 2, 1};
    const uint8x16_t weights = vld1q_u8(weight), vb = vdupq_n_u8(blue), vg = vdupq_n_u8(green), vr = vdupq_n_u8(red);
    for (; x + 16 <= width; x += 16) {
        uint8x16x4_t p = vld4q_u8(pixels + 4 * x);
        uint8x16_t same = vandq_u8(vandq_u8(vceqq_u8(p.val[0], vb), vceqq_u8(p.val[1], vg)), vceqq_u8(p.val[2], vr));
        uint64x2_t sums = vpaddlq_u32(vpaddlq_u16(vpaddlq_u8(vbicq_u8(weights, same))));
        bits[x / 8] = (uint8_t)vgetq_lane_u64(sums, 0);
        bits[x / 8 + 1] = (uint8_t)vgetq_lane_u64(sums, 1);
    }
#endif
    for (; x + 8 <= width; x += 8) {
        unsigned byte = 0;
        for (k = 0; k < 8; k++) {
            const uint8_t *q = pixels + 4 * (x + k);
            byte = byte << 1 | (q[0] != blue || q[1] != green || q[2] != red);
        }
        bits[x / 8] = (uint8_t)byte;
    }
}
void bk_set_work_limit(bk_state *s, int blocks) { s->work_limit = blocks > 0 ? blocks : 0; }
int bk_rows(const bk_state *s) { return s->rows; }
int bk_cols(const bk_state *s) { return s->cols; }
int bk_last_work(const bk_state *s) { return s->work; }
int bk_last_limited(const bk_state *s) { return s->limited; }

int bk_process(bk_state *s, uint8_t *luma, int luma_stride, uint8_t *chroma_a, int chroma_a_stride,
               uint8_t *chroma_b, int chroma_b_stride, uint8_t *flags) {
    return process(s, luma, luma_stride, chroma_a, chroma_a_stride, chroma_b, chroma_b_stride, 1, flags);
}

int bk_process_nv(bk_state *s, uint8_t *luma, int luma_stride, uint8_t *chroma, int chroma_stride, uint8_t *flags) {
    return process(s, luma, luma_stride, chroma, chroma_stride, chroma + 1, chroma_stride, 2, flags);
}
