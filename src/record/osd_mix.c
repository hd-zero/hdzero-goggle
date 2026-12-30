/*
 * See osd_mix.h. How it works:
 *
 * The frame buffer is read two rows at a time, sixteen pixels across (a "chunk": two luma pieces
 * and one colour piece of the frame). A chunk without any OSD pixel is skipped; that is nearly all
 * of them, so the cost of a conversion is mostly reading the frame buffer once. For a chunk with
 * OSD pixels it keeps:
 *   - per row that has any: a luma piece, the row, the column, the sixteen luma values and a mask
 *     (0xff where the OSD is, 0 where the picture stays);
 *   - one colour piece: the colour row, the column and, for each of the eight colour pairs (sixteen
 *     bytes, in the frame's order of U and V), the value c the OSD gives it and its weight w, the
 *     number of the pair's four luma pixels under the OSD (0..4).
 * Laying it over a frame touches only those pieces:
 *     luma:   out = mask ? y : frame
 *     colour: out = (frame * (4 - w) + c * w + 2) >> 2
 *
 * Colours, limited range BT.709, in whole numbers (R, G, B of the frame buffer, 0..255):
 *     Y = 16 + ((47 R + 157 G + 16 B + 128) >> 8)                       16..235
 *     U = 128 + ((-26 R - 87 G + 113 B + 128) >> 8), shift rounding down, 16..240
 *     V = 128 + ((112 R - 102 G - 10 B + 128) >> 8), shift rounding down, 16..240
 * A colour pair's c is the average of U (or V) over the pair's OSD pixels, rounded half up.
 * U and V are worked out with 128 * 256 added before the shift, so that nothing shifted is negative.
 *
 * All memory is taken in osd_mix_create, enough for an OSD covering the whole picture; the pages
 * an OSD never needs are, on Linux, never touched and so never really taken.
 */
#include "osd_mix.h"

#include <stddef.h>
#include <stdlib.h>

/* As in breakup.c: NEON on ARM, unless BK_NO_SIMD (or OSD_NO_SIMD) asks for the plain C. Both give
 * the same bytes. */
#if defined(__ARM_NEON) && !defined(BK_NO_SIMD) && !defined(OSD_NO_SIMD)
#include <arm_neon.h>
#define OSD_NEON 1
#endif

#define OSD_PIECE    16                /* pixels across a piece */
#define OSD_MAX_SIZE 4096              /* the largest width or height taken */
#define OSD_KEY      0x7f              /* each of B, G, R of an empty frame buffer pixel */
#define OSD_AHEAD    6                 /* pieces: how far ahead osd_mix_apply asks for the frame's memory */
#define OSD_BIAS     (128 * 256 + 128) /* added before the colour shift: 128 after it, and the rounding */

struct osd_luma {
    uint16_t row, x;
    uint8_t y[OSD_PIECE];
    uint8_t mask[OSD_PIECE];
};

struct osd_colour {
    uint16_t row, x; /* the colour plane's row; x: the byte in it (equal to the luma column) */
    uint8_t c[OSD_PIECE];
    uint8_t w[OSD_PIECE];
};

struct osd_mix {
    int width, height, vu;
    int converting; /* between osd_mix_begin and osd_mix_end */
    int next_row;   /* the first row not converted yet (even) */
    int luma_count, luma_capacity;
    int colour_count, colour_capacity;
    long pixels;
    struct osd_luma *luma;
    struct osd_colour *colour;
};

osd_mix *osd_mix_create(int width, int height, int vu) {
    osd_mix *m;
    if (width < OSD_PIECE || width > OSD_MAX_SIZE || width % OSD_PIECE || height < 2 || height > OSD_MAX_SIZE ||
        height % 2)
        return NULL;
    m = calloc(1, sizeof *m);
    if (!m)
        return NULL;
    m->width = width;
    m->height = height;
    m->vu = vu != 0;
    m->luma_capacity = width / OSD_PIECE * height;
    m->colour_capacity = width / OSD_PIECE * (height / 2);
    m->luma = malloc((size_t)m->luma_capacity * sizeof *m->luma);
    m->colour = malloc((size_t)m->colour_capacity * sizeof *m->colour);
    if (!m->luma || !m->colour) {
        osd_mix_destroy(m);
        return NULL;
    }
    return m;
}

void osd_mix_destroy(osd_mix *m) {
    if (!m)
        return;
    free(m->luma);
    free(m->colour);
    free(m);
}

void osd_mix_begin(osd_mix *m) {
    if (!m)
        return;
    m->converting = 1;
    m->next_row = 0;
    m->luma_count = 0;
    m->colour_count = 0;
    m->pixels = 0;
}

void osd_mix_end(osd_mix *m) {
    if (m)
        m->converting = 0;
}

int osd_mix_pixels(const osd_mix *m) { return m && !m->converting ? (int)m->pixels : 0; }

/* ---- conversion ---------------------------------------------------------------------------- */

/* Room for one more piece of each kind: never short, as every chunk is converted at most once
   (rows only go forward), but checked all the same. */
static int room(const osd_mix *m) {
    return m->luma_count + 2 <= m->luma_capacity && m->colour_count < m->colour_capacity;
}

#ifdef OSD_NEON
/* the multiplier for dividing by w (0..4) as (x * multiplier) >> 15, high and low bytes: 32768 / w,
   and 10923 for 3, which is exact for every x below 32768 (10923 * 3 = 32768 + 1) */
static const uint8_t recip_hi[8] = {0, 0x80, 0x40, 0x2a, 0x20, 0, 0, 0};
static const uint8_t recip_lo[8] = {0, 0x00, 0x00, 0xab, 0x00, 0, 0, 0};

static uint8x16_t osd_present(uint8x16x4_t p) {
    uint8x16_t key = vdupq_n_u8(OSD_KEY);
    return vmvnq_u8(vandq_u8(vandq_u8(vceqq_u8(p.val[0], key), vceqq_u8(p.val[1], key)), vceqq_u8(p.val[2], key)));
}

static uint8x16_t luma_neon(uint8x16x4_t p) {
    uint16x8_t lo = vmull_u8(vget_low_u8(p.val[2]), vdup_n_u8(47)), hi = vmull_u8(vget_high_u8(p.val[2]), vdup_n_u8(47));
    lo = vmlal_u8(lo, vget_low_u8(p.val[1]), vdup_n_u8(157));
    hi = vmlal_u8(hi, vget_high_u8(p.val[1]), vdup_n_u8(157));
    lo = vmlal_u8(lo, vget_low_u8(p.val[0]), vdup_n_u8(16));
    hi = vmlal_u8(hi, vget_high_u8(p.val[0]), vdup_n_u8(16));
    /* at most 220 * 255 + 128 before the shift: 16..235 after it, no clamp needed */
    return vaddq_u8(vcombine_u8(vrshrn_n_u16(lo, 8), vrshrn_n_u16(hi, 8)), vdupq_n_u8(16));
}

/* bias + a * first - b * second - c * third, shifted and clamped; every partial result of the sum
   stays within 0..65535 (the bias is 32896, each product at most 113 * 255) */
static uint8x16_t chroma_neon(uint8x16_t first, uint8x16_t second, uint8x16_t third, uint8_t a, uint8_t b, uint8_t c) {
    uint16x8_t lo = vdupq_n_u16(OSD_BIAS), hi = vdupq_n_u16(OSD_BIAS);
    uint8x16_t out;
    lo = vmlal_u8(lo, vget_low_u8(first), vdup_n_u8(a));
    hi = vmlal_u8(hi, vget_high_u8(first), vdup_n_u8(a));
    lo = vmlsl_u8(lo, vget_low_u8(second), vdup_n_u8(b));
    hi = vmlsl_u8(hi, vget_high_u8(second), vdup_n_u8(b));
    lo = vmlsl_u8(lo, vget_low_u8(third), vdup_n_u8(c));
    hi = vmlsl_u8(hi, vget_high_u8(third), vdup_n_u8(c));
    out = vcombine_u8(vshrn_n_u16(lo, 8), vshrn_n_u16(hi, 8));
    return vminq_u8(vmaxq_u8(out, vdupq_n_u8(16)), vdupq_n_u8(240));
}

/* the rounded average of the pairs' values over their OSD pixels: (sum + w / 2) / w, 0 if w is 0 */
static uint8x8_t average_neon(uint16x8_t sum, uint16x8_t w, uint16x8_t multiplier) {
    uint16x8_t x = vaddq_u16(sum, vshrq_n_u16(w, 1));
    uint32x4_t lo = vmull_u16(vget_low_u16(x), vget_low_u16(multiplier));
    uint32x4_t hi = vmull_u16(vget_high_u16(x), vget_high_u16(multiplier));
    return vmovn_u16(vcombine_u16(vshrn_n_u32(lo, 15), vshrn_n_u32(hi, 15)));
}

/* Rows r and r + 1 (p0, p1: their first pixels), all of the picture's width. Returns the OSD
   pixels found. */
static long convert_pair(osd_mix *m, const uint8_t *p0, const uint8_t *p1, int r) {
    const uint8x8_t tab_hi = vld1_u8(recip_hi), tab_lo = vld1_u8(recip_lo);
    const uint8x16_t one = vdupq_n_u8(1);
    uint32x4_t found = vdupq_n_u32(0);
    uint64x2_t total;
    int x;
    for (x = 0; x < m->width; x += OSD_PIECE) {
        uint8x16x4_t a, b;
        uint8x16_t on0, on1, u0, u1, v0, v1;
        uint8x8_t any, w8, cu, cv;
        uint8x8x2_t zc, zw;
        uint16x8_t w, su, sv, multiplier;
        uint64_t rows_hit;
        struct osd_colour *cp;
        /* The goggles' frame buffer is not cached: asking for it ahead would do nothing. What
           counts is few, long reads; each of these is two of 32 bytes, and nothing is read twice. */
        a = vld4q_u8(p0 + 4 * x);
        b = vld4q_u8(p1 + 4 * x);
        on0 = osd_present(a);
        on1 = osd_present(b);
        /* bytes 0..3: row r has OSD pixels here, bytes 4..7: row r + 1 */
        any = vpmax_u8(vorr_u8(vget_low_u8(on0), vget_high_u8(on0)), vorr_u8(vget_low_u8(on1), vget_high_u8(on1)));
        rows_hit = vget_lane_u64(vreinterpret_u64_u8(any), 0);
        if (!rows_hit)
            continue;
        if (!room(m))
            break;
        if ((uint32_t)rows_hit) {
            struct osd_luma *lp = &m->luma[m->luma_count++];
            lp->row = (uint16_t)r;
            lp->x = (uint16_t)x;
            vst1q_u8(lp->y, vandq_u8(luma_neon(a), on0));
            vst1q_u8(lp->mask, on0);
        }
        if (rows_hit >> 32) {
            struct osd_luma *lp = &m->luma[m->luma_count++];
            lp->row = (uint16_t)(r + 1);
            lp->x = (uint16_t)x;
            vst1q_u8(lp->y, vandq_u8(luma_neon(b), on1));
            vst1q_u8(lp->mask, on1);
        }
        u0 = vandq_u8(chroma_neon(a.val[0], a.val[2], a.val[1], 113, 26, 87), on0);
        u1 = vandq_u8(chroma_neon(b.val[0], b.val[2], b.val[1], 113, 26, 87), on1);
        v0 = vandq_u8(chroma_neon(a.val[2], a.val[1], a.val[0], 112, 102, 10), on0);
        v1 = vandq_u8(chroma_neon(b.val[2], b.val[1], b.val[0], 112, 102, 10), on1);
        w = vpadalq_u8(vpaddlq_u8(vandq_u8(on0, one)), vandq_u8(on1, one));
        su = vpadalq_u8(vpaddlq_u8(u0), u1);
        sv = vpadalq_u8(vpaddlq_u8(v0), v1);
        w8 = vmovn_u16(w);
        multiplier = vorrq_u16(vshll_n_u8(vtbl1_u8(tab_hi, w8), 8), vmovl_u8(vtbl1_u8(tab_lo, w8)));
        cu = average_neon(su, w, multiplier);
        cv = average_neon(sv, w, multiplier);
        zc = m->vu ? vzip_u8(cv, cu) : vzip_u8(cu, cv);
        zw = vzip_u8(w8, w8);
        cp = &m->colour[m->colour_count++];
        cp->row = (uint16_t)(r / 2);
        cp->x = (uint16_t)x;
        vst1q_u8(cp->c, vcombine_u8(zc.val[0], zc.val[1]));
        vst1q_u8(cp->w, vcombine_u8(zw.val[0], zw.val[1]));
        found = vpadalq_u16(found, w);
    }
    total = vpaddlq_u32(found);
    return (long)(vgetq_lane_u64(total, 0) + vgetq_lane_u64(total, 1));
}
#else
static int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

static int luma_of(int r, int g, int b) { return clampi(16 + ((47 * r + 157 * g + 16 * b + 128) >> 8), 16, 235); }
static int u_of(int r, int g, int b) { return clampi((113 * b - 26 * r - 87 * g + OSD_BIAS) >> 8, 16, 240); }
static int v_of(int r, int g, int b) { return clampi((112 * r - 102 * g - 10 * b + OSD_BIAS) >> 8, 16, 240); }

/* Rows r and r + 1 (p0, p1: their first pixels), all of the picture's width. Returns the OSD
   pixels found. */
static long convert_pair(osd_mix *m, const uint8_t *p0, const uint8_t *p1, int r) {
    long found = 0;
    int x, i;
    for (x = 0; x < m->width; x += OSD_PIECE) {
        const uint8_t *row[2];
        uint8_t on[2][OSD_PIECE];
        int hit[2] = {0, 0}, k;
        struct osd_colour *cp;
        row[0] = p0 + 4 * x;
        row[1] = p1 + 4 * x;
        for (k = 0; k < 2; k++)
            for (i = 0; i < OSD_PIECE; i++) {
                const uint8_t *p = row[k] + 4 * i;
                on[k][i] = (p[0] == OSD_KEY && p[1] == OSD_KEY && p[2] == OSD_KEY) ? 0 : 0xff;
                hit[k] |= on[k][i];
            }
        if (!hit[0] && !hit[1])
            continue;
        if (!room(m))
            break;
        for (k = 0; k < 2; k++) {
            struct osd_luma *lp;
            if (!hit[k])
                continue;
            lp = &m->luma[m->luma_count++];
            lp->row = (uint16_t)(r + k);
            lp->x = (uint16_t)x;
            for (i = 0; i < OSD_PIECE; i++) {
                const uint8_t *p = row[k] + 4 * i;
                lp->y[i] = (uint8_t)(luma_of(p[2], p[1], p[0]) & on[k][i]);
                lp->mask[i] = on[k][i];
            }
        }
        cp = &m->colour[m->colour_count++];
        cp->row = (uint16_t)(r / 2);
        cp->x = (uint16_t)x;
        for (i = 0; i < OSD_PIECE / 2; i++) {
            int w = 0, su = 0, sv = 0, cu = 0, cv = 0, j;
            for (k = 0; k < 2; k++)
                for (j = 2 * i; j < 2 * i + 2; j++)
                    if (on[k][j]) {
                        const uint8_t *p = row[k] + 4 * j;
                        w++;
                        su += u_of(p[2], p[1], p[0]);
                        sv += v_of(p[2], p[1], p[0]);
                    }
            if (w) {
                cu = (su + (w >> 1)) / w;
                cv = (sv + (w >> 1)) / w;
            }
            cp->c[2 * i] = (uint8_t)(m->vu ? cv : cu);
            cp->c[2 * i + 1] = (uint8_t)(m->vu ? cu : cv);
            cp->w[2 * i] = cp->w[2 * i + 1] = (uint8_t)w;
            found += w;
        }
    }
    return found;
}
#endif

void osd_mix_rows(osd_mix *m, const uint8_t *rows, int pitch, int first_row, int count) {
    long long end;
    int r;
    if (!m || !m->converting || !rows || count <= 0 || (first_row & 1) || pitch < m->width * 4)
        return;
    end = ((long long)first_row + count) & ~1LL; /* an odd last row is left out */
    if (end > m->height)
        end = m->height;
    /* rows already converted, and rows above the picture, are skipped */
    r = first_row > m->next_row ? first_row : m->next_row;
    for (; r < end; r += 2) {
        const uint8_t *p0 = rows + ((ptrdiff_t)r - first_row) * pitch;
        m->pixels += convert_pair(m, p0, p0 + pitch, r);
        m->next_row = r + 2;
    }
}

/* ---- laying over ---------------------------------------------------------------------------- */

void osd_mix_apply(const osd_mix *m, uint8_t *luma, int luma_stride, uint8_t *colour, int colour_stride) {
    int i;
    if (!m || m->converting || !luma || !colour || luma_stride < m->width || colour_stride < m->width)
        return;
    /* The frame is mostly not in the cache: its bytes under the pieces a few ahead are asked
       for early, so that the waits for memory overlap. */
    for (i = 0; i < m->luma_count; i++) {
        const struct osd_luma *lp = &m->luma[i];
        uint8_t *p = luma + (ptrdiff_t)lp->row * luma_stride + lp->x;
        if (i + OSD_AHEAD < m->luma_count)
            __builtin_prefetch(luma + (ptrdiff_t)lp[OSD_AHEAD].row * luma_stride + lp[OSD_AHEAD].x, 1);
#ifdef OSD_NEON
        vst1q_u8(p, vbslq_u8(vld1q_u8(lp->mask), vld1q_u8(lp->y), vld1q_u8(p)));
#else
        int k;
        for (k = 0; k < OSD_PIECE; k++)
            p[k] = (uint8_t)((p[k] & ~lp->mask[k]) | (lp->y[k] & lp->mask[k]));
#endif
    }
    for (i = 0; i < m->colour_count; i++) {
        const struct osd_colour *cp = &m->colour[i];
        uint8_t *p = colour + (ptrdiff_t)cp->row * colour_stride + cp->x;
        if (i + OSD_AHEAD < m->colour_count)
            __builtin_prefetch(colour + (ptrdiff_t)cp[OSD_AHEAD].row * colour_stride + cp[OSD_AHEAD].x, 1);
#ifdef OSD_NEON
        uint8x16_t f = vld1q_u8(p), c = vld1q_u8(cp->c), w = vld1q_u8(cp->w);
        uint8x16_t keep = vsubq_u8(vdupq_n_u8(4), w);
        uint16x8_t lo = vmlal_u8(vmull_u8(vget_low_u8(f), vget_low_u8(keep)), vget_low_u8(c), vget_low_u8(w));
        uint16x8_t hi = vmlal_u8(vmull_u8(vget_high_u8(f), vget_high_u8(keep)), vget_high_u8(c), vget_high_u8(w));
        vst1q_u8(p, vcombine_u8(vrshrn_n_u16(lo, 2), vrshrn_n_u16(hi, 2)));
#else
        int k;
        for (k = 0; k < OSD_PIECE; k++)
            p[k] = (uint8_t)((p[k] * (4 - cp->w[k]) + cp->c[k] * cp->w[k] + 2) >> 2);
#endif
    }
}
