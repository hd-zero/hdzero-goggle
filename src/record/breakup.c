/*
 * See breakup.h. The method, in short:
 *
 *   The link carries the picture in units: 16 x 8 pixels of the picture as it is SENT, which are
 *   two 8 x 8 blocks of luma and one block of each colour. These four break mostly independently
 *   of each other, so each gets a verdict of its own. The picture that is SHOWN may be a stretched
 *   one (960 pixels sent, 1280 shown), so the blocks are looked for in the picture brought back
 *   to the size it was sent in.
 *
 *   What there is to say about a block: how far its borders jump; how lively it is; how well the
 *   previous frame explains it, once the motion there is followed, in its level and in its
 *   details; the same for the unit's other blocks, for those next to it and in a wide
 *   surrounding; and how much of all that looks broken. No single piece of evidence decides. What
 *   each is worth was learned from footage with known damage and is kept in
 *   breakup_weights.h, in whole numbers.
 *
 *   Broken blocks get their content from the previous frame, from where the motion around says it
 *   was; for a limited number of frames in a row.
 *
 * How a frame is handled, and what it costs. On the goggles' processor (in-order cores, about
 * 1 GB/s of memory copy) every pass over a whole picture is expensive, so there is exactly one:
 *   1. read: the frame is read once, band by band (one row of units). Each band is brought to the
 *      size it was sent in, in a buffer that stays in the cache; there the steps at the borders are
 *      measured, and a small picture is made: luma at half size, colour at half its own. Everything
 *      up to the repairs works on those numbers and the small pictures.
 *   2. scene: how the camera moved, from 40 samples.
 *   3. first: every unit is compared with the previous small picture, following the motion, and
 *      a quick score settles most of the blocks: clean. survey: what is usual around each place.
 *   4. judge: a second quick score, which knows the surroundings, settles most of the rest. A small
 *      neural network decides the closest calls, as many as there is time for (bk_set_work_limit).
 *   5. repair: broken blocks are copied from the previous frame into this one, those first that
 *      stand out most. Nothing else touches the previous frame at full size.
 */
#include "breakup.h"

#include "breakup_weights.h"

#include <stdlib.h>
#include <string.h>

/* The goggles' compiler (GCC 6) does not turn the inner loops into SIMD by itself, so on ARM
 * they are written out with NEON. Define BK_NO_SIMD to get the plain C everywhere. */
#if defined(__ARM_NEON) && !defined(BK_NO_SIMD)
#include <arm_neon.h>
#define BK_NEON 1
#endif

/* Per-stage timing, for benchmarks; compiled out unless BK_PROFILE is defined. */
#ifdef BK_PROFILE
#include <time.h>
double bk_profile_seconds[24];
const char *bk_profile_names[24];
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
/* timed only in a part that counts (with two threads, the one on the caller's thread) */
#define BK_PART_TIMED(part, slot, name, statement) \
    do {                                           \
        if ((part)->timed)                         \
            BK_TIMED(slot, name, statement);       \
        else                                       \
            statement;                             \
    } while (0)

#ifdef BK_THREADS
#include <pthread.h>
#include <signal.h>
#endif

#define BK_BLOCK    8  /* the link's transform block, luma pixels as sent */
#define BK_MB       16 /* motion is followed per macroblock: one unit wide, two high (link pixels) */
#define BK_MAX_SIZE 4096
#define BK_MOST_UNITS (BK_MAX_SIZE / 16)

#define BK_DEFAULT_MAX_HOLD 30
#define BK_LONGEST_HOLD     250 /* ages are kept in a byte */

#define BK_MAX_COARSE   63 /* small pixels, either way */
/* A match as close as is typical of the scene (the median of the frame before; summed over 64 small pixels, and between
 * these) is not searched further, and is good enough for its units, too. */
#define BK_GOOD_ENOUGH_FROM 192
#define BK_GOOD_ENOUGH_TO   512
#define BK_HINT_FRAMES  8  /* for this many frames a macroblock's motion is still worth trying */
#define BK_FURTHEST     4  /* frames: the motion since a past further back than this is not reckoned with */
#define BK_PRINT_FACTOR 0x9e3779b1u /* any odd number with bits all over */
#define BK_MANY_STEPS   1000 /* frames: more missing in a row need not be told apart */
#define BK_SAMPLES_WIDE 8  /* macroblocks sampled to estimate the scene's motion: 8 x 5 */
#define BK_SAMPLES_HIGH 5
#define BK_SAMPLES_AGREE 8  /* so many must say the same before it is believed */
#define BK_SMALLEST_SPLIT 20 /* bands; a picture with fewer is not worth two threads */

_Static_assert(BK_MAX_COARSE <= INT8_MAX, "motion is kept in an int8_t");
_Static_assert(BK_LONGEST_HOLD < UINT8_MAX, "ages are kept in a uint8_t");
_Static_assert(BK_MOST_UNITS <= 32 * 8, "a row's units, eight at a time, are counted in 32 bits (repair_band)");

/*
 * What each kind of work counts for against the limit (bk_set_work_limit): roughly the time it
 * takes on the goggles' processor.
 */
#define BK_WORK_JUDGE   1  /* one block the filter leaves open */
#define BK_WORK_REPAIR  3  /* one unit copied */

/* The blocks of a unit, and the bits of its flags: two of luma, side by side, and one of each colour plane. */
enum { BK_LEFT, BK_RIGHT, BK_COLOUR, BK_COLOUR_2, BK_PER_UNIT };
#define BK_IS_COLOUR(b) ((b) >= BK_COLOUR)

/* The evidence about a block, in the order of the tables in breakup_weights.h. There are two sets of tables, for
 * luma and for colour blocks; "partner" is the unit's other luma block, or the other colour of the same one. */
enum {
    /* this frame alone */
    BK_E_ACTIVITY, /* differences between neighbouring pixels inside the block */
    BK_E_SECOND,   /* the second smallest step at its borders: a broken block jumps on more than one side */
    BK_QUICK,      /* from here on what the quick scores go by */
    BK_E_TOP = BK_QUICK, /* the steps at the block's borders */
    BK_E_BOTTOM,
    BK_E_LEFT,
    BK_E_RIGHT,
    BK_E_OTHERS, /* for luma the borders of both colours, for colour those of both luma blocks */
    /* with the past */
    BK_E_PAST_ACTIVITY, /* of the last good content at this place */
    BK_E_UNLIKE,                   /* the difference to the past, pixel by pixel */
    BK_E_LEVEL,                    /* the difference of the means: often a block has only the wrong level */
    BK_E_UNLIKE_OTHERS,            /* the first of the two for the unit's other kind of blocks */
    BK_QUICK_END,                  /* up to here */
    /* and more about it */
    BK_E_ROUGH = BK_QUICK_END, /* the difference to the past, but for its mean */
    BK_E_NEAR_UNLIKE,   /* what is usual around here: the median of the eight blocks around, of the difference, */
    BK_E_NEAR_ROUGH,    /* of its rough part, */
    BK_E_LEVEL_APART,   /* and how far this block's level is from theirs */
    BK_OWN,        /* how many there are up to here */
    /* What the first opinions (the quick scores) of all blocks add up to. In heavy breakup most of the blocks right around
     * may be broken, so the surroundings here are wide, and those that look broken count less. These are levels already. */
    BK_E_WIDE_LEVEL = BK_OWN, /* how far this block's level is from what is usual there, */
    BK_E_WIDE_UNLIKE,              /* the difference to the past usual there, */
    BK_E_WIDE_ROUGH,               /* its rough part, */
    BK_E_WIDE_DAMAGE,              /* and how much of them looks broken */
    BK_E_FRAME_DAMAGE,             /* the same for the whole frame, */
    BK_E_UNIT_DAMAGE,              /* for the unit's other blocks, */
    BK_E_NEAR_DAMAGE,              /* and for the units next to this one */
    BK_ALL
};

_Static_assert(BK_QUICK_END - BK_QUICK == BK_IN_FILTER && BK_ALL == BK_IN_JUDGE, "breakup_weights.h is for this evidence");

/*
 * The frame is worked on in two parts, the top and the bottom half, which may run at the same
 * time on the processor's two cores. Each reads, measures and judges its own bands, step by step
 * (run_step): no part begins a step before both have finished the one before. Within a step a part
 * only uses what no part changes in it, or what is its own; so the result does not depend on how
 * the parts are timed, and one thread and two give the same answer.
 */
#define BK_AT_ONCE 8 /* units are judged eight at a time */
enum { BK_LUMA_1, BK_LUMA_2, BK_GROUP_COLOUR, BK_GROUP_COLOUR_2, BK_GROUPS }; /* their blocks, in four groups of eight */

/* One group of eight blocks the quick look has not settled: what it knows about them, for the judge. */
typedef struct {
    int16_t row, col; /* of the first of the units */
    uint8_t group;
    uint8_t open; /* a bit for each block still open */
#ifdef BK_LOG
    uint8_t settled, sifted;
    int16_t quick[8];
#endif
    int16_t damage[8];
    uint8_t levels[BK_IN_FILTER][8];
} bk_open;

/* The surroundings are added up in cells of 4 x 4 units, for each plane: weights, and weight times level, difference and
 * rough part. */
#define BK_CELL 4
#define BK_SUM_ROWS 2 /* every second row of units tells enough */
typedef struct {
    int32_t sum[4][4]; /* each as four sums of a quarter, for the vectors' sake */
} bk_cell;

/* the four sums of a cell */
typedef struct {
    int32_t sum[4];
} bk_total;

/* and what is usual in a cell and the eight around it: a sum, and levels */
typedef struct {
    int16_t level, unlike, rough, damage;
} bk_usual;

/* What repairing a unit is worth (worth), counted in steps, and which calls are the closest (sift). */
#define BK_UNSEEN      3  /* grey levels: a block no further from the older content is left as it is */
#define BK_PLAIN       32 /* one that far away or further is as plain to see as any */
#define BK_WORTH_STEPS 64
#define BK_CLOSENESS   8 /* one step, in 1 / BK_QUICK_ONE of the score */
#define BK_CLOSE_STEPS 64
#define BK_SOON        3 /* so many repairs wait for the memory at a time */

/* Tells one picture from another: see take_print. */
typedef struct {
    uint32_t lane[16];
} bk_print;

typedef struct bk_part {
    int lo, hi;          /* its bands */
    int mb_lo, mb_hi;    /* macroblock rows it finds the motion of */
    int work, work_left; /* done, and still allowed: see BK_WORK_JUDGE */
    int limited;         /* something was left undone for that reason */
    int flagged;         /* units repaired */
    int timed;           /* counts towards the per-stage timing (BK_PROFILE) */
    bk_open *open;       /* the groups with blocks still open, and how many */
    int opens;
    bk_cell *cells[3];         /* of the row of cells it is at */
    uint32_t damage;           /* how broken all its blocks look, added up */
    int close[BK_CLOSE_STEPS]; /* how many blocks are how close a call, by the second quick score */
    int looks_broken;          /* units, by that score (marked in `broken` until the repairs are planned) */
    int worth[BK_WORTH_STEPS]; /* how many units are worth how much to repair */
    uint8_t *luma_buffer, *colour_buffer; /* a band at the size sent, below the last two rows of the band before */
    int same; /* see compare_part */
} bk_part;

#define BK_WITH_SCENE 127 /* moves like the scene */

struct bk_state {
    int width, height;       /* of the picture shown, luma */
    bk_stretch across, down; /* how it was stretched from the one sent */
    int lw;                  /* the picture sent: width; its height is 8 * rows, and what may be left over is ignored */
    int rows, cols;          /* units */
    int blocks;              /* luma blocks per row: 2 * cols */
    int hw, hh;              /* the small picture: luma; the colour has hw bytes per row and hh / 2 rows */
    int mb_rows, mb_cols;
    int max_hold;
    int work_limit;         /* per frame, see bk_set_work_limit; never above what a frame can ask for */
    int past_valid;         /* small_past is the frame before (or was taken as the first) */
    int steps;               /* frames since the last one that came here, this one counted (see bk_let_go) */
    int distance, last_distance; /* how many pictures ago the past was: now, and for the picture before (see count_pictures) */
    int twice;               /* each picture comes twice, as far as is known */
    int since_again;         /* with that: frames since the last one that repeated a picture */
    int again;               /* the latest frame did */
    bk_print print, print_past; /* of this frame as received, and of the picture before */
    int repaired;               /* units, in the latest picture */
    int work, limited;      /* of the latest frame */
    /* the scene's motion in this frame, small pixels: a shift, and how it changes from unit to unit (turning and
     * coming closer look like that). At unit (r, c): shift + per_col * c + per_row * r */
    struct bk_plane {
        float shift, per_col, per_row;
    } scene_x, scene_y;
    int8_t *scene_dx, *scene_dy; /* that at every unit, in whole small pixels */
    int good_enough;      /* how well following the motion explains a macroblock of this scene, see BK_GOOD_ENOUGH_FROM */
    int scene_moves;      /* the scene's motion is not 0 */
    int scene_still;      /* the samples say it stands still */
    uint32_t scene_frame; /* the frame that was found in: badly damaged ones do not show it */
    uint32_t frame;         /* counts frames; motion carries the frame it was found in */

    /* the frames of the current call */
    uint8_t *luma, *chroma;
    const uint8_t *past_luma, *past_chroma;
    int ls, cs, pls, pcs;

    void *memory; /* everything below lives in this one allocation */
    /* small pictures: this frame, and the previous one as repaired */
    uint8_t *small, *small_colour;
    uint8_t *small_past, *small_past_colour;

    int8_t *motion_x, *motion_y; /* per macroblock, small pixels: where its content was in the previous frame */
    uint32_t *motion_frame;      /* the frame that was found in */
    uint16_t *residual;          /* difference left after following it, summed over 64 pixels */

    /*
     * What is known about each block, plane by plane: luma, first and second colour of the pairs (plane_of, place).
     * Where a block is in them says block_at(). They have room around the picture, as blocks are worked on eight at a time.
     */
    int pitch[3];            /* from one row to the next */
    uint16_t *left_right[3]; /* the step at each block's left border, and at the last one's right */
    uint16_t *top_bottom[3]; /* the step at each block's top border, and at the lowest one's bottom */
    uint16_t *activity[3], *activity_past[3];
    uint8_t *age[3];
    int16_t *score[3]; /* above 0: breakup */
    /* the difference to the past: pixel by pixel; but for its mean; and its sum. The blocks around the picture have those
     * of the ones next to them */
    int16_t *apart[3], *rough[3], *level[3];
    int cell_rows, cell_cols;
    bk_total *totals[3]; /* a row more than there are: where the two parts meet each has its own */
    bk_usual *usual[3];
    int frame_damage; /* as a level */
    uint16_t *damage; /* per unit, added up over its blocks (256 each); in rows as for a colour, and as far around */
    /* per macroblock with broken units: where to take its older content from; source_x may be BK_WITH_SCENE */
    int8_t *source_x, *source_y;
    uint32_t *source_frame; /* the frame that was found for */
    /* per unit, a bit for each block */
    uint8_t *broken;
    uint32_t *received; /* of each unit repaired, what tells its content as received from another: see unit_print */
    uint8_t *left_broken; /* distrust, as it was after the picture before: the past is broken there */
    int any_left_broken;
    uint8_t *distrust; /* held too long or not repaired in time, so shown as received until seen clean */

    int seam;        /* the first band of the bottom part; 0 = the frame is too small to split */
    bk_part part[2]; /* top, bottom */
    bk_part whole;   /* for the scene's motion: on one thread */
    int threads;
#ifdef BK_LOG
    int32_t *log;  /* research: all evidence and the scores of every unit, BK_ALL + 3 numbers each */
#endif
#ifdef BK_THREADS
    pthread_t worker;
    pthread_mutex_t lock;
    pthread_cond_t wake, done;
    void (*step)(bk_state *s, bk_part *p); /* what the worker is to do with its part */
    int started, job, finished, quit;
#endif
};

/*
 * Where block x of row r is in the tables of its plane. There is a row above the first and one below the last. A row
 * starts with room for eight blocks, the last of which is the one left of the picture, and is a multiple of eight long: the
 * two threads, each in its own rows, never touch the same numbers, even where eight reach beyond the picture.
 */
#define BK_LEAD 8
static inline int block_at(const bk_state *s, int plane, int r, int x) { return (r + 1) * s->pitch[plane] + BK_LEAD + x; }

/* ---- eight numbers at a time ----------------------------------------------------------------- */

/*
 * The evidence is worked out for eight blocks at a time, in vectors of 16 bits (GCC and Clang know +, -, & and the
 * like for them). The few operations below exist as NEON instructions and in plain C, with the same results.
 */
#ifdef BK_NEON
typedef int16x8_t v8;
static inline v8 v_load(const void *from) { return vld1q_s16((const int16_t *)from); }
static inline void v_store(void *to, v8 v) { vst1q_s16((int16_t *)to, v); }
static inline v8 v_bytes(const uint8_t *from) { return vreinterpretq_s16_u16(vmovl_u8(vld1_u8(from))); }
static inline v8 v_all(int v) { return vdupq_n_s16((int16_t)v); }
static inline v8 v_min(v8 a, v8 b) { return vminq_s16(a, b); }
static inline v8 v_max(v8 a, v8 b) { return vmaxq_s16(a, b); }
static inline v8 v_abs(v8 v) { return vabsq_s16(v); }
static inline v8 v_apart(v8 a, v8 b) { return vabdq_s16(a, b); }
static inline v8 v_between(v8 a, v8 b) { return vhaddq_s16(a, b); }
static inline v8 v_add_full(v8 a, v8 b) { return vqaddq_s16(a, b); }
static inline v8 v_part(v8 a, v8 b) { return vqdmulhq_s16(a, b); }
static inline v8 v_swap(v8 v) { return vrev32q_s16(v); }
static inline v8 v_twice(v8 v, int upper) { int16x8x2_t z = vzipq_s16(v, v); return z.val[upper]; }
static inline v8 v_pairs(v8 a, v8 b) {
    return vcombine_s16(vpadd_s16(vget_low_s16(a), vget_high_s16(a)), vpadd_s16(vget_low_s16(b), vget_high_s16(b)));
}
static inline void v_store_bytes(uint8_t *to, v8 v) { vst1_u8(to, vmovn_u16(vreinterpretq_u16_s16(v))); }
static inline v8 v_shift_right(v8 v, int by) { return vshlq_s16(v, vdupq_n_s16((int16_t)-by)); }
/* a bit for each number that is not below the limit */
static inline unsigned v_reach(v8 v, int limit) {
    static const uint8_t bit[8] = {1, 2, 4, 8, 16, 32, 64, 128};
    uint8x8_t m = vand_u8(vmovn_u16(vcgeq_s16(v, vdupq_n_s16((int16_t)limit))), vld1_u8(bit));
    m = vpadd_u8(m, m);
    m = vpadd_u8(m, m);
    return vget_lane_u8(vpadd_u8(m, m), 0);
}
#else
typedef int16_t v8 __attribute__((vector_size(16)));
static inline v8 v_load(const void *from) { v8 v; memcpy(&v, from, sizeof v); return v; }
static inline void v_store(void *to, v8 v) { memcpy(to, &v, sizeof v); }
#define V_EACH(expression)     \
    do {                       \
        int16_t out_[8];       \
        int i;                 \
        for (i = 0; i < 8; i++) \
            out_[i] = (int16_t)(expression); \
        return v_load(out_);   \
    } while (0)
static inline v8 v_bytes(const uint8_t *from) { V_EACH(from[i]); }
static inline v8 v_all(int v) { V_EACH(v); }
static inline v8 v_min(v8 a, v8 b) { V_EACH(a[i] < b[i] ? a[i] : b[i]); }
static inline v8 v_max(v8 a, v8 b) { V_EACH(a[i] > b[i] ? a[i] : b[i]); }
static inline v8 v_abs(v8 v) { V_EACH(v[i] < 0 ? -v[i] : v[i]); }
static inline v8 v_apart(v8 a, v8 b) { V_EACH(a[i] > b[i] ? a[i] - b[i] : b[i] - a[i]); }
static inline v8 v_between(v8 a, v8 b) { V_EACH((a[i] + b[i]) >> 1); }
static inline v8 v_add_full(v8 a, v8 b) { V_EACH(a[i] + b[i] > INT16_MAX ? INT16_MAX : a[i] + b[i] < INT16_MIN ? INT16_MIN : a[i] + b[i]); }
static inline v8 v_part(v8 a, v8 b) { V_EACH((a[i] * b[i]) >> 15); } /* (never both the lowest number) */
static inline v8 v_swap(v8 v) { V_EACH(v[i ^ 1]); }
static inline v8 v_twice(v8 v, int upper) { V_EACH(v[4 * upper + i / 2]); }
static inline v8 v_pairs(v8 a, v8 b) { V_EACH(i < 4 ? a[2 * i] + a[2 * i + 1] : b[2 * i - 8] + b[2 * i - 7]); }
static inline void v_store_bytes(uint8_t *to, v8 v) {
    int i;
    for (i = 0; i < 8; i++)
        to[i] = (uint8_t)v[i];
}
static inline v8 v_shift_right(v8 v, int by) { V_EACH(v[i] >> by); }
static inline unsigned v_reach(v8 v, int limit) {
    unsigned bits = 0;
    int i;
    for (i = 0; i < 8; i++)
        bits |= (unsigned)(v[i] >= limit) << i;
    return bits;
}
#endif

static int absdiff(int a, int b) { return a > b ? a - b : b - a; }
static int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
static int mini(int a, int b) { return a < b ? a : b; }
static int maxi(int a, int b) { return a > b ? a : b; }

#ifdef BK_NEON
static int sum_lanes(uint16x8_t v) { /* one transfer to a core register, at the end */
    uint32x4_t w = vpaddlq_u16(v);
    uint32x2_t p = vpadd_u32(vget_low_u32(w), vget_high_u32(w));
    return (int)vget_lane_u32(vpadd_u32(p, p), 0);
}
#endif

/* The excess of the step between b and m over the larger step beside it: | m - b | - max(| b - a |, | d - m |), not below 0. */
static int excess(int a, int b, int m, int d) {
    int before = absdiff(b, a), after = absdiff(d, m), cross = absdiff(m, b);
    int beside = before > after ? before : after;
    return cross > beside ? cross - beside : 0;
}

/* ---- from the picture shown to the picture sent -------------------------------------------- */

/*
 * The goggles stretch what the link sends: 3 pixels to 4. Averaging back undoes that
 * well enough to put every border between two units where it was: between two pixels. All
 * averages are the processor's halving adds, in SIMD and out of it alike.
 */
static int up(int a, int b) { return (a + b + 1) >> 1; }
static int nearer(int a, int b) { return up(a, (a + b) >> 1); } /* three quarters a, one quarter b */

/* Reading a picture is mostly waiting for the memory: ask for what comes this many bytes later. */
#define BK_AHEAD 256
static inline void ask(const uint8_t *at) {
#ifdef BK_NEON
    __builtin_prefetch(at);
#else
    (void)at;
#endif
}
static inline void ask_ahead(const uint8_t *in) { ask(in + BK_AHEAD); }

/* In a loop over what is left at the end of a row: keeps the compiler from making vectors of it by itself. GCC 6, which the
 * firmware is built with, then reads a few bytes more than the loop does, beyond the end of the picture. */
#define BK_ONE_BY_ONE __asm__ volatile("")

/* n luma pixels as sent, out of a row as shown that begins at a whole group of pixels. (clang's analyzer does not know that
 * bk_create made sure the row as shown is long enough for n: hence the NOLINT.) */
static void narrow_luma(const uint8_t *in, int n, uint8_t *out) {
    int x = 0;
#ifdef BK_NEON
    for (; x + 48 <= n; x += 48, in += 64) {
        ask_ahead(in);
        uint8x16x4_t p = vld4q_u8(in);
        uint8x16x3_t q;
        q.val[0] = vrhaddq_u8(p.val[0], vhaddq_u8(p.val[0], p.val[1]));
        q.val[1] = vrhaddq_u8(p.val[1], p.val[2]);
        q.val[2] = vrhaddq_u8(p.val[3], vhaddq_u8(p.val[3], p.val[2]));
        vst3q_u8(out + x, q);
    }
#endif
    for (; x < n; x += 3, in += 4) {
        BK_ONE_BY_ONE;
        out[x] = (uint8_t)nearer(in[0], in[1]); /* NOLINT(clang-analyzer-core.CallAndMessage) */
        out[x + 1] = (uint8_t)up(in[1], in[2]);
        out[x + 2] = (uint8_t)nearer(in[3], in[2]);
    }
}

/* The same for a row of colour pairs; n in bytes. */
static void narrow_colour(const uint8_t *in, int n, uint8_t *out) {
    int x = 0, k;
#ifdef BK_NEON
    for (; x + 48 <= n; x += 48, in += 64) {
        ask_ahead(in);
        uint16x8x4_t w = vld4q_u16((const uint16_t *)(const void *)in);
        uint8x16_t a = vreinterpretq_u8_u16(w.val[0]), b = vreinterpretq_u8_u16(w.val[1]);
        uint8x16_t c = vreinterpretq_u8_u16(w.val[2]), d = vreinterpretq_u8_u16(w.val[3]);
        uint16x8x3_t q;
        q.val[0] = vreinterpretq_u16_u8(vrhaddq_u8(a, vhaddq_u8(a, b)));
        q.val[1] = vreinterpretq_u16_u8(vrhaddq_u8(b, c));
        q.val[2] = vreinterpretq_u16_u8(vrhaddq_u8(d, vhaddq_u8(d, c)));
        vst3q_u16((uint16_t *)(void *)(out + x), q);
    }
#endif
    for (; x < n; x += 6, in += 8)
        for (k = 0; k < 2; k++) {
            BK_ONE_BY_ONE;
            out[x + k] = (uint8_t)nearer(in[k], in[2 + k]);
            out[x + 2 + k] = (uint8_t)up(in[2 + k], in[4 + k]);
            out[x + 4 + k] = (uint8_t)nearer(in[6 + k], in[4 + k]);
        }
}

/* n bytes of the average of two rows: phase 0 is mostly a, 1 half and half, 2 mostly b */
static void blend_rows(const uint8_t *a, const uint8_t *b, int phase, int n, uint8_t *out) {
    int x = 0;
#ifdef BK_NEON
    if (phase == 2) { /* the same the other way round */
        const uint8_t *c = a;
        a = b;
        b = c;
    }
    for (; x + 64 <= n; x += 64) {
        uint8x16_t p[4], q[4];
        int k;
        ask_ahead(a + x);
        ask_ahead(b + x);
        for (k = 0; k < 4; k++) {
            p[k] = vld1q_u8(a + x + 16 * k);
            q[k] = vld1q_u8(b + x + 16 * k);
        }
        if (phase != 1)
            for (k = 0; k < 4; k++)
                q[k] = vhaddq_u8(p[k], q[k]);
        for (k = 0; k < 4; k++)
            vst1q_u8(out + x + 16 * k, vrhaddq_u8(p[k], q[k]));
    }
    if (phase == 2)
        phase = 0;
#endif
    for (; x < n; x++)
        out[x] = (uint8_t)(phase == 1 ? up(a[x], b[x]) : phase == 0 ? nearer(a[x], b[x]) : nearer(b[x], a[x]));
}

/* How many of something shown make up `sent` of it as sent (a whole number of groups, or rounded down). */
static int shown(int sent, bk_stretch stretch) {
    return stretch == BK_4_FOR_3 ? sent * 4 / 3 : sent;
}

/* `count` rows of the picture as sent, from row `first`, to `out`, s->lw bytes each. `colour`: of the plane of colour pairs. */
static void rows_as_sent(const bk_state *s, int colour, int first, int count, uint8_t *out) {
    const uint8_t *plane = colour ? s->chroma : s->luma;
    const int ps = colour ? s->cs : s->ls;
    uint8_t mixed[BK_MAX_SIZE];
    int y;
    for (y = first; y < first + count; y++, out += s->lw) {
        const uint8_t *row;
        if (s->down == BK_4_FOR_3) {
            row = plane + (size_t)(y / 3 * 4 + y % 3) * ps;
            blend_rows(row, row + ps, y % 3, s->width, mixed);
            row = mixed;
        } else
            row = plane + (size_t)y * ps;
        if (s->across == BK_AS_SENT)
            memcpy(out, row, (size_t)s->lw);
        else if (colour)
            narrow_colour(row, s->lw, out);
        else
            narrow_luma(row, s->lw, out);
    }
}

/* ---- the borders, measured as the frame is read -------------------------------------------- */

/*
 * A border step is how much the difference across a border exceeds the larger of the two
 * differences right beside it, summed along the border; held in 1 / BK_STEP_UNIT grey levels.
 *
 * Side borders. The four pixels around border x are x - 2 .. x + 1. Loaded four bytes apart
 * from x - 2 (VLD4), every second lane of the four registers holds exactly those four pixels
 * of one border: half the arithmetic is wasted, against seven eighths when every column is
 * worked out. One load of 64 bytes covers eight borders of one row, and one cache line.
 */
static void luma_sides(const uint8_t *band, int stride, int width, uint16_t *lr, const uint8_t *next_band) {
    const int cols = width / BK_BLOCK;
    int y, c;
#ifdef BK_NEON
    if (width >= 80) {
        int s = 6, last = width - 66; /* the first chunk's borders are x = 8 .. 64; the last one ends at the row's end */
        for (;; s += 64) {
            uint16x8_t lo = vdupq_n_u16(0), hi = vdupq_n_u16(0);
            uint16x8x2_t even;
            if (s > last)
                s = last;
            for (y = 0; y < BK_BLOCK; y++) {
                uint8x16x4_t v = vld4q_u8(band + y * stride + s);
                uint8x16_t ex = vqsubq_u8(vabdq_u8(v.val[2], v.val[1]),
                                          vmaxq_u8(vabdq_u8(v.val[1], v.val[0]), vabdq_u8(v.val[3], v.val[2])));
                lo = vaddw_u8(lo, vget_low_u8(ex));
                hi = vaddw_u8(hi, vget_high_u8(ex));
                if (next_band)
                    __builtin_prefetch(next_band + y * stride + s);
            }
            even = vuzpq_u16(lo, hi);
            vst1q_u16(lr + (s + 2) / BK_BLOCK, even.val[0]);
            if (s == last)
                break;
        }
        lr[0] = lr[cols] = 0;
        return;
    }
#endif
    (void)next_band;
    for (c = 1; c < cols; c++) {
        const uint8_t *p = band + c * BK_BLOCK;
        int sum = 0;
        for (y = 0; y < BK_BLOCK; y++, p += stride)
            sum += excess(p[-2], p[-1], p[0], p[1]);
        lr[c] = (uint16_t)sum;
    }
    lr[0] = lr[cols] = 0;
}

/* Top borders of a band of luma blocks; `row` is the band's first row, the two above it were read just before. */
static void luma_tops(const uint8_t *row, int stride, int width, uint16_t *tb) {
    int x0 = 0, c;
#ifdef BK_NEON
    for (; x0 + 32 <= width; x0 += 32) {
        uint16x4_t sums[2];
        int k;
        for (k = 0; k < 2; k++) {
            const uint8_t *p = row + x0 + 16 * k;
            uint8x16_t a = vld1q_u8(p - 2 * stride), b = vld1q_u8(p - stride), m = vld1q_u8(p), d = vld1q_u8(p + stride);
            uint8x16_t ex = vqsubq_u8(vabdq_u8(m, b), vmaxq_u8(vabdq_u8(b, a), vabdq_u8(d, m)));
            uint16x8_t pairs = vpaddlq_u8(ex);
            sums[k] = vpadd_u16(vget_low_u16(pairs), vget_high_u16(pairs)); /* sums of four columns */
        }
        vst1_u16(tb + x0 / BK_BLOCK, vpadd_u16(sums[0], sums[1])); /* sums of eight: four blocks */
    }
#endif
    for (c = x0 / BK_BLOCK; c < width / BK_BLOCK; c++) {
        const uint8_t *p = row + c * BK_BLOCK;
        int sum = 0, i;
        for (i = 0; i < BK_BLOCK; i++, p++)
            sum += excess(p[-2 * stride], p[-stride], p[0], p[stride]);
        tb[c] = (uint16_t)sum;
    }
}

/*
 * The same for the colour: one plane of interleaved pairs, NV12 / NV21. A colour block is 8
 * pairs wide (16 luma pixels) and 4 rows high. Sums over 4 rows are doubled, so that both
 * kinds of border are in eighths. The two planes' steps go to lr_a / lr_b in the pairs' order.
 */
static void colour_sides(const uint8_t *band, int stride, int pairs, uint16_t *lr_a, uint16_t *lr_b, const uint8_t *next_band) {
    const int ccols = pairs / 8, hb = BK_BLOCK / 2;
    int y, c;
#ifdef BK_NEON
    if (pairs >= 48) {
        int s = 6, last = pairs - 34; /* in pairs; one chunk of 32 pairs holds four borders */
        for (;; s += 32) {
            uint16x8_t lo = vdupq_n_u16(0), hi = vdupq_n_u16(0);
            uint32x4x2_t even;
            uint16x8x2_t planes;
            if (s > last)
                s = last;
            for (y = 0; y < hb; y++) {
                uint16x8x4_t w = vld4q_u16((const uint16_t *)(const void *)(band + y * stride) + s);
                uint8x16_t v0 = vreinterpretq_u8_u16(w.val[0]), v1 = vreinterpretq_u8_u16(w.val[1]);
                uint8x16_t v2 = vreinterpretq_u8_u16(w.val[2]), v3 = vreinterpretq_u8_u16(w.val[3]);
                uint8x16_t ex = vqsubq_u8(vabdq_u8(v2, v1), vmaxq_u8(vabdq_u8(v1, v0), vabdq_u8(v3, v2)));
                lo = vaddw_u8(lo, vget_low_u8(ex));
                hi = vaddw_u8(hi, vget_high_u8(ex));
                if (next_band)
                    __builtin_prefetch(next_band + y * stride + 2 * s);
            }
            /* lanes of lo, as 32 bits: the (first, second) sums of chunk lanes 0..3; hi: 4..7. Borders are the even ones. */
            even = vuzpq_u32(vreinterpretq_u32_u16(lo), vreinterpretq_u32_u16(hi));
            planes = vuzpq_u16(vreinterpretq_u16_u32(even.val[0]), vreinterpretq_u16_u32(even.val[0]));
            vst1_u16(lr_a + (s + 2) / 8, vshl_n_u16(vget_low_u16(planes.val[0]), 1));
            vst1_u16(lr_b + (s + 2) / 8, vshl_n_u16(vget_low_u16(planes.val[1]), 1));
            if (s == last)
                break;
        }
        lr_a[0] = lr_a[ccols] = lr_b[0] = lr_b[ccols] = 0;
        return;
    }
#endif
    (void)next_band;
    for (c = 1; c < ccols; c++) {
        const uint8_t *p = band + 2 * 8 * c;
        int sa = 0, sb = 0;
        for (y = 0; y < hb; y++, p += stride) {
            sa += excess(p[-4], p[-2], p[0], p[2]);
            sb += excess(p[-3], p[-1], p[1], p[3]);
        }
        lr_a[c] = (uint16_t)(2 * sa);
        lr_b[c] = (uint16_t)(2 * sb);
    }
    lr_a[0] = lr_a[ccols] = lr_b[0] = lr_b[ccols] = 0;
}

static void colour_tops(const uint8_t *row, int stride, int pairs, uint16_t *tb_a, uint16_t *tb_b) {
    int x0 = 0, c;
#ifdef BK_NEON
    for (; x0 + 32 <= pairs; x0 += 32) { /* 32 pairs: four colour blocks */
        uint16x4_t sums[2][2];
        int k, p;
        for (k = 0; k < 2; k++) {
            const uint8_t *q = row + 2 * (x0 + 16 * k);
            uint8x16x2_t a = vld2q_u8(q - 2 * stride), b = vld2q_u8(q - stride), m = vld2q_u8(q), d = vld2q_u8(q + stride);
            for (p = 0; p < 2; p++) {
                uint8x16_t ex = vqsubq_u8(vabdq_u8(m.val[p], b.val[p]), vmaxq_u8(vabdq_u8(b.val[p], a.val[p]), vabdq_u8(d.val[p], m.val[p])));
                uint16x8_t two = vpaddlq_u8(ex);
                sums[p][k] = vpadd_u16(vget_low_u16(two), vget_high_u16(two));
            }
        }
        vst1_u16(tb_a + x0 / 8, vpadd_u16(sums[0][0], sums[0][1]));
        vst1_u16(tb_b + x0 / 8, vpadd_u16(sums[1][0], sums[1][1]));
    }
#endif
    for (c = x0 / 8; c < pairs / 8; c++) {
        const uint8_t *p = row + 2 * 8 * c;
        int sa = 0, sb = 0, i;
        for (i = 0; i < 8; i++, p += 2) {
            sa += excess(p[-2 * stride], p[-stride], p[0], p[stride]);
            sb += excess(p[1 - 2 * stride], p[1 - stride], p[1], p[1 + stride]);
        }
        tb_a[c] = (uint16_t)sa;
        tb_b[c] = (uint16_t)sb;
    }
}

/* ---- the small picture ---------------------------------------------------------------------- */

/*
 * One half-size pixel from a 2 x 2 square, the pair in each row averaged first, then the two
 * rows (rounding up each time): how VRHADD works, three of them for sixteen pixels. Both frames
 * are made the same way, so the slight upward rounding does not show in their differences.
 */
static uint8_t quad(const uint8_t *a, const uint8_t *b) {
    return (uint8_t)((((a[0] + a[1] + 1) >> 1) + ((b[0] + b[1] + 1) >> 1) + 1) >> 1);
}

/* `rows` rows of the half-size picture, out of 2 * rows rows of luma. */
static void halve_rows(const uint8_t *src, int stride, int width, int rows, uint8_t *dst) {
    int x, y;
    for (y = 0; y < rows; y++) {
        const uint8_t *a = src + (size_t)(2 * y) * stride, *b = a + stride;
        uint8_t *out = dst + (size_t)y * (width / 2);
        x = 0;
#ifdef BK_NEON
        for (; x + 16 <= width / 2; x += 16) { /* as quad() */
            uint8x16x2_t p = vld2q_u8(a + 2 * x), q = vld2q_u8(b + 2 * x);
            vst1q_u8(out + x, vrhaddq_u8(vrhaddq_u8(p.val[0], p.val[1]), vrhaddq_u8(q.val[0], q.val[1])));
        }
#endif
        for (; x < width / 2; x++)
            out[x] = quad(a + 2 * x, b + 2 * x);
    }
}

/* `rows` rows of the small picture's colour (pairs, `width` / 2 bytes), out of 2 * rows rows of `width` bytes. */
static void halve_colour(const uint8_t *src, int stride, int width, int rows, uint8_t *dst) {
    int x, y, k;
    for (y = 0; y < rows; y++) {
        const uint8_t *a = src + (size_t)(2 * y) * stride, *b = a + stride;
        uint8_t *out = dst + (size_t)y * (width / 2);
        x = 0;
#ifdef BK_NEON
        for (; x + 16 <= width / 2; x += 16) {
            uint16x8x2_t p = vld2q_u16((const uint16_t *)(const void *)(a + 2 * x)), q = vld2q_u16((const uint16_t *)(const void *)(b + 2 * x));
            uint8x16_t upper = vrhaddq_u8(vreinterpretq_u8_u16(p.val[0]), vreinterpretq_u8_u16(p.val[1]));
            uint8x16_t lower = vrhaddq_u8(vreinterpretq_u8_u16(q.val[0]), vreinterpretq_u8_u16(q.val[1]));
            vst1q_u8(out + x, vrhaddq_u8(upper, lower));
        }
#endif
        for (; x < width / 2; x += 2)
            for (k = 0; k < 2; k++)
                out[x + k] = (uint8_t)up(up(a[2 * x + k], a[2 * x + 2 + k]), up(b[2 * x + k], b[2 * x + 2 + k]));
    }
}

/* What the first look wants to know about the inside of each block of a band, from its small picture. For the luma,
 * and for both colours. */
static void inside_luma(const uint8_t *small, int hw, uint16_t *activity) {
    int x = 0, y, i;
#ifdef BK_NEON
    static const uint8_t inner[8] = {255, 255, 255, 0, 255, 255, 255, 0};
    const uint8x16_t within = vcombine_u8(vld1_u8(inner), vld1_u8(inner));
    for (; x + 16 <= hw; x += 16) { /* four blocks */
        uint16x8_t lively = vdupq_n_u16(0);
        uint8x16_t row = vld1q_u8(small + x);
        for (y = 0; y < 4; y++) {
            const uint8_t *p = small + y * hw + x;
            lively = vpadalq_u8(lively, vandq_u8(vabdq_u8(row, vextq_u8(row, row, 1)), within));
            if (y < 3) {
                const uint8x16_t next = vld1q_u8(p + hw);
                lively = vpadalq_u8(lively, vabdq_u8(row, next));
                row = next;
            }
        }
        vst1_u16(activity + x / 4, vpadd_u16(vget_low_u16(lively), vget_high_u16(lively)));
    }
#endif
    for (; x < hw; x += 4) {
        int lively = 0;
        for (y = 0; y < 4; y++)
            for (i = 0; i < 4; i++) {
                const uint8_t *q = small + y * hw + x + i;
                lively += (i < 3 ? absdiff(q[0], q[1]) : 0) + (y < 3 ? absdiff(q[0], q[hw]) : 0);
            }
        activity[x / 4] = (uint16_t)lively;
    }
}

static void inside_colour(const uint8_t *small, int hw, uint16_t *const *activity) {
    int x = 0, y, i, k;
#ifdef BK_NEON
    static const uint8_t inner[8] = {255, 255, 255, 0, 255, 255, 255, 0};
    for (; x + 16 <= hw; x += 16) { /* two units */
        const uint8x8x2_t a = vld2_u8(small + x), b = vld2_u8(small + hw + x);
        for (k = 0; k < 2; k++) {
            uint16x4_t lively = vpaddl_u8(vand_u8(vabd_u8(a.val[k], vext_u8(a.val[k], a.val[k], 1)), vld1_u8(inner)));
            lively = vpadal_u8(lively, vand_u8(vabd_u8(b.val[k], vext_u8(b.val[k], b.val[k], 1)), vld1_u8(inner)));
            lively = vpadal_u8(lively, vabd_u8(a.val[k], b.val[k]));
            vst1_lane_u32((uint32_t *)(void *)(activity[k] + x / 8), vreinterpret_u32_u16(vpadd_u16(lively, lively)), 0);
        }
    }
#endif
    for (; x < hw; x += 8)
        for (k = 0; k < 2; k++) {
            int lively = 0;
            for (y = 0; y < 2; y++)
                for (i = 0; i < 8; i += 2) {
                    const uint8_t *q = small + y * hw + x + k + i;
                    lively += (i < 6 ? absdiff(q[0], q[2]) : 0) + (y < 1 ? absdiff(q[0], q[hw]) : 0);
                }
            activity[k][x / 8] = (uint16_t)lively;
        }
}

/* Read band r of the frame: everything the first look needs but the steps at its bottom borders. */
static void read_band(bk_state *s, const bk_part *p, int r) {
    const int bh = BK_BLOCK, ch = BK_BLOCK / 2, direct = s->across == BK_AS_SENT && s->down == BK_AS_SENT;
    uint16_t *const activity[2] = {s->activity[1] + block_at(s, 1, r, 0), s->activity[2] + block_at(s, 2, r, 0)};
    uint8_t *small = s->small + (size_t)(r * 4) * s->hw, *small_colour = s->small_colour + (size_t)(r * 2) * s->hw;
    const uint8_t *luma, *colour, *luma_next = NULL, *colour_next = NULL;
    int ls, cs;
    if (direct) { /* it is there already, with the rows above it */
        ls = s->ls;
        cs = s->cs;
        luma = s->luma + (size_t)(r * bh) * ls;
        colour = s->chroma + (size_t)(r * ch) * cs;
        if (r + 1 < s->rows) {
            luma_next = luma + bh * ls;
            colour_next = colour + ch * cs;
        }
    } else {
        /* the two rows above the band are in the buffer from the band before; a part's first band reads them itself */
        uint8_t *l = p->luma_buffer, *c = p->colour_buffer;
        const int more = r == p->lo && r > 0 ? 2 : 0;
        ls = cs = s->lw;
        if (r > p->lo) {
            memcpy(l, l + bh * ls, 2 * (size_t)ls);
            memcpy(c, c + ch * cs, 2 * (size_t)cs);
        }
        BK_PART_TIMED(p, 7, "r.sent", rows_as_sent(s, 0, r * bh - more, bh + more, l + (2 - more) * ls));
        BK_PART_TIMED(p, 7, "r.sent", rows_as_sent(s, 1, r * ch - more, ch + more, c + (2 - more) * cs));
        luma = l + 2 * ls;
        colour = c + 2 * cs;
    }
    BK_PART_TIMED(p, 8, "r.sides", luma_sides(luma, ls, s->lw, s->left_right[0] + block_at(s, 0, r, 0), luma_next));
    BK_PART_TIMED(p, 9, "r.csides", colour_sides(colour, cs, s->lw / 2, s->left_right[1] + block_at(s, 1, r, 0),
                                                 s->left_right[2] + block_at(s, 2, r, 0), colour_next));
    if (r > 0) {
        BK_PART_TIMED(p, 10, "r.tops", luma_tops(luma, ls, s->lw, s->top_bottom[0] + block_at(s, 0, r, 0)));
        BK_PART_TIMED(p, 11, "r.ctops", colour_tops(colour, cs, s->lw / 2, s->top_bottom[1] + block_at(s, 1, r, 0), s->top_bottom[2] + block_at(s, 2, r, 0)));
    }
    BK_PART_TIMED(p, 12, "r.small", halve_rows(luma, ls, s->lw, 4, small));
    BK_PART_TIMED(p, 12, "r.small", halve_colour(colour, cs, s->lw, 2, small_colour));
    BK_PART_TIMED(p, 13, "r.inside", inside_luma(small, s->hw, s->activity[0] + block_at(s, 0, r, 0)));
    BK_PART_TIMED(p, 13, "r.inside", inside_colour(small_colour, s->hw, activity));
}

/* ---- motion, found only where it is needed ------------------------------------------------ */

#ifdef BK_NEON
/* The lane sums of four accumulators, to out[0..3]. */
static void sums_of_four(uint16x8_t a, uint16x8_t b, uint16x8_t c, uint16x8_t d, int *out) {
    uint32x4_t wa = vpaddlq_u16(a), wb = vpaddlq_u16(b), wc = vpaddlq_u16(c), wd = vpaddlq_u16(d);
    uint32x2_t ab = vpadd_u32(vpadd_u32(vget_low_u32(wa), vget_high_u32(wa)), vpadd_u32(vget_low_u32(wb), vget_high_u32(wb)));
    uint32x2_t cd = vpadd_u32(vpadd_u32(vget_low_u32(wc), vget_high_u32(wc)), vpadd_u32(vget_low_u32(wd), vget_high_u32(wd)));
    vst1q_s32(out, vreinterpretq_s32_u32(vcombine_u32(ab, cd)));
}
#endif

/* The sum of absolute differences between 8 x 8 pixels: of every second row, times two, which tells as much. */
#define BK_THIN 2
static int sad_8x8(const uint8_t *a, int a_stride, const uint8_t *b, int b_stride) {
#ifdef BK_NEON
    uint16x8_t even = vdupq_n_u16(0), odd = vdupq_n_u16(0); /* two chains, so that one need not wait for the other */
    int y;
    for (y = 0; y < 8; y += 2 * BK_THIN, a += 2 * BK_THIN * a_stride, b += 2 * BK_THIN * b_stride) {
        even = vabal_u8(even, vld1_u8(a), vld1_u8(b));
        odd = vabal_u8(odd, vld1_u8(a + BK_THIN * a_stride), vld1_u8(b + BK_THIN * b_stride));
    }
    return BK_THIN * sum_lanes(vaddq_u16(even, odd));
#else
    int x, y, sum = 0;
    for (y = 0; y < 8; y += BK_THIN, a += BK_THIN * a_stride, b += BK_THIN * b_stride)
        for (x = 0; x < 8; x++)
            sum += absdiff(a[x], b[x]);
    return BK_THIN * sum;
#endif
}

/*
 * The same sums for the four positions next to b: one to the right, left, below and above (in
 * that order, into out). The caller makes sure all four lie inside the picture.
 */
static void sad_8x8_cross(const uint8_t *a, int a_stride, const uint8_t *b, int b_stride, int *out) {
#ifdef BK_NEON
    uint16x8_t right = vdupq_n_u16(0), left = right, below = right, above = right;
    int y;
    for (y = 0; y < 8; y += BK_THIN, a += BK_THIN * a_stride, b += BK_THIN * b_stride) {
        const uint8x8_t now = vld1_u8(a);
        right = vabal_u8(right, now, vld1_u8(b + 1));
        left = vabal_u8(left, now, vld1_u8(b - 1));
        below = vabal_u8(below, now, vld1_u8(b + b_stride));
        above = vabal_u8(above, now, vld1_u8(b - b_stride));
    }
    sums_of_four(vmulq_n_u16(right, BK_THIN), vmulq_n_u16(left, BK_THIN), vmulq_n_u16(below, BK_THIN), vmulq_n_u16(above, BK_THIN), out);
#else
    out[0] = sad_8x8(a, a_stride, b + 1, b_stride);
    out[1] = sad_8x8(a, a_stride, b - 1, b_stride);
    out[2] = sad_8x8(a, a_stride, b + b_stride, b_stride);
    out[3] = sad_8x8(a, a_stride, b - b_stride, b_stride);
#endif
}

/*
 * Where macroblock (mr, mc) lies in the small picture (8 x 8); the last row is moved inside it.
 * (Macroblocks go by row and column, never by number: the goggles' compiler targets a
 * processor without division, and turning a number into a row and column takes a slow call.)
 */
static void mb_origin(const bk_state *s, int mr, int mc, int *x0, int *y0) {
    *x0 = mc * (BK_MB / 2);
    *y0 = mini(mr * (BK_MB / 2), s->hh - BK_MB / 2);
}

/* The difference between a macroblock and the previous frame moved by (dx, dy); -1 if that leaves the picture. */
static int mb_cost(const bk_state *s, const uint8_t *mb, int x0, int y0, int dx, int dy) {
    const int size = BK_MB / 2;
    if (dx < -BK_MAX_COARSE || dx > BK_MAX_COARSE || dy < -BK_MAX_COARSE || dy > BK_MAX_COARSE ||
        x0 + dx < 0 || x0 + dx + size > s->hw || y0 + dy < 0 || y0 + dy + size > s->hh)
        return -1;
    return sad_8x8(mb, s->hw, s->small_past + (size_t)(y0 + dy) * s->hw + x0 + dx, s->hw);
}

/* From (x, y), which costs `best`, to the cheapest of the four places next to it, if one is cheaper. Returns the cost
 * there. */
static int step_downhill(const bk_state *s, const uint8_t *mb, int x0, int y0, int *x, int *y, int best) {
    static const int step_x[4] = {1, -1, 0, 0}, step_y[4] = {0, 0, 1, -1};
    const int from_x = *x, from_y = *y;
    int costs[4], k;
    if (best <= s->good_enough)
        return best;
    if (from_x > -BK_MAX_COARSE && from_x < BK_MAX_COARSE && from_y > -BK_MAX_COARSE && from_y < BK_MAX_COARSE &&
        x0 + from_x > 0 && x0 + from_x + BK_MB / 2 < s->hw && y0 + from_y > 0 && y0 + from_y + BK_MB / 2 < s->hh)
        sad_8x8_cross(mb, s->hw, s->small_past + (size_t)(y0 + from_y) * s->hw + x0 + from_x, s->hw, costs); /* all inside: together */
    else
        for (k = 0; k < 4; k++)
            costs[k] = mb_cost(s, mb, x0, y0, from_x + step_x[k], from_y + step_y[k]);
    for (k = 0; k < 4; k++)
        if (costs[k] >= 0 && costs[k] < best) {
            best = costs[k];
            *x = from_x + step_x[k];
            *y = from_y + step_y[k];
        }
    return best;
}

static float bounded(float v, float most) { return v < -most ? -most : v > most ? most : v; }
static int nearest(float v) { return (int)(v < 0 ? v - 0.5f : v + 0.5f); }

/* How the scene moves at a unit, in whole small pixels. */
static void scene_motion(const bk_state *s, int r, int c, int *x, int *y) {
    *x = s->scene_dx[r * s->cols + c];
    *y = s->scene_dy[r * s->cols + c];
}

/* That for all units, along one axis; worked out in 1/4096 pixels. (The bounds are far beyond any motion followed, also at
 * the edges of a scene that turns: they only keep the sums from overflowing.) */
static void spread_motion(const bk_state *s, const struct bk_plane *v, int8_t *to) {
    enum { ONE = 4096 };
    const int32_t step = (int32_t)(bounded(v->per_col, 100) * ONE);
    int r, c;
    for (r = 0; r < s->rows; r++, to += s->cols) {
        int32_t at = (int32_t)(bounded(v->shift + v->per_row * (float)r, 10000) * ONE) + ONE / 2;
        for (c = 0; c < s->cols; c++, at += step)
            to[c] = (int8_t)clampi(at >> 12, -BK_MAX_COARSE, BK_MAX_COARSE);
    }
}

/*
 * Where a macroblock's content was in the previous frame. Motion in a scene is smooth: the best of
 * a few guesses (staying put, the scene's motion, its own a few frames ago, that of its
 * neighbours) is usually right, and one step downhill from there settles it.
 */
static void find_motion(bk_state *s, const bk_part *p, int mr, int mc) {
    const int mb = mr * s->mb_cols + mc;
    const int near[4] = {mb, mb - 1, mb - s->mb_cols, mb - s->mb_cols + 1};
    const int there[4] = {1, mc > 0, mr > p->mb_lo, mr > p->mb_lo && mc < s->mb_cols - 1};
    int x0, y0, x = 0, y = 0, best, cost, k, sx = 0, sy = 0;
    int tried_x[6] = {0}, tried_y[6] = {0}, tried = 1; /* neighbours often agree */
    const uint8_t *now;
    mb_origin(s, mr, mc, &x0, &y0);
    now = s->small + (size_t)y0 * s->hw + x0;
    best = mb_cost(s, now, x0, y0, 0, 0); /* staying put is always possible, and wins ties */
    if (best > s->good_enough && s->scene_moves)
        scene_motion(s, 2 * mr, mc, &sx, &sy);
    if (sx || sy) {
        tried_x[tried] = sx;
        tried_y[tried++] = sy;
        cost = mb_cost(s, now, x0, y0, sx, sy);
        if (cost >= 0 && cost < best) {
            best = cost;
            x = sx;
            y = sy;
        }
    }
    for (k = 0; k < 4 && best > s->good_enough; k++) {
        const int from = near[k];
        int hx, hy, i;
        if (!there[k] || s->frame - s->motion_frame[from] > BK_HINT_FRAMES)
            continue;
        hx = s->motion_x[from];
        hy = s->motion_y[from];
        for (i = 0; i < tried && (tried_x[i] != hx || tried_y[i] != hy); i++)
            ;
        if (i < tried)
            continue;
        tried_x[tried] = hx;
        tried_y[tried++] = hy;
        cost = mb_cost(s, now, x0, y0, hx, hy);
        if (cost >= 0 && cost < best) {
            best = cost;
            x = hx;
            y = hy;
        }
    }
    best = step_downhill(s, now, x0, y0, &x, &y, best);
    s->motion_x[mb] = (int8_t)x;
    s->motion_y[mb] = (int8_t)y;
    s->motion_frame[mb] = s->frame;
    s->residual[mb] = (uint16_t)best;
}

/* One sampled macroblock: the unit it begins with, where it came from, and how far to believe it. */
typedef struct {
    float r, c, x, y, weight;
} bk_sample;

/*
 * The plane v = shift + per_col * c + per_row * r that fits the samples best, each counting by its
 * weight; `of_y`: for their y motion. Returns 0 if they do not span one.
 */
static int fit_plane(const bk_sample *at, int n, int of_y, float *shift, float *per_col, float *per_row) {
    float w = 0, mr = 0, mc = 0, mv = 0, rr = 0, cc = 0, rc = 0, rv = 0, cv = 0, det;
    int i;
    for (i = 0; i < n; i++) {
        w += at[i].weight;
        mr += at[i].weight * at[i].r;
        mc += at[i].weight * at[i].c;
        mv += at[i].weight * (of_y ? at[i].y : at[i].x);
    }
    if (w < 1.0f)
        return 0;
    mr /= w;
    mc /= w;
    mv /= w;
    for (i = 0; i < n; i++) {
        const float r = at[i].r - mr, c = at[i].c - mc, v = (of_y ? at[i].y : at[i].x) - mv;
        rr += at[i].weight * r * r;
        cc += at[i].weight * c * c;
        rc += at[i].weight * r * c;
        rv += at[i].weight * r * v;
        cv += at[i].weight * c * v;
    }
    det = rr * cc - rc * rc;
    if (det < 1.0f)
        return 0;
    *per_row = (rv * cc - cv * rc) / det;
    *per_col = (cv * rr - rv * rc) / det;
    *shift = mv - *per_row * mr - *per_col * mc;
    return 1;
}

/* A sample's distance from the scene's motion as known so far, squared. */
static float off_scene(const bk_state *s, const bk_sample *at) {
    const float dx = at->x - (s->scene_x.shift + s->scene_x.per_col * at->c + s->scene_x.per_row * at->r);
    const float dy = at->y - (s->scene_y.shift + s->scene_y.per_col * at->c + s->scene_y.per_row * at->r);
    return dx * dx + dy * dy;
}

static float median_of(const bk_sample *at, int n, int of_y) {
    float v[BK_SAMPLES_WIDE * BK_SAMPLES_HIGH] = {0};
    int i, j;
    for (i = 0; i < n; i++) { /* insertion sort, n is at most 40 */
        const float x = of_y ? at[i].y : at[i].x;
        for (j = i; j > 0 && v[j - 1] > x; j--)
            v[j] = v[j - 1];
        v[j] = x;
    }
    return v[n / 2];
}

/*
 * The scene's motion, from a few dozen macroblocks spread over the picture. Some of them are damaged, or
 * follow something that moves by itself: the fit starts from the middle of them all, and in each
 * round those far from it count less.
 */
static void estimate_scene(bk_state *s) {
    bk_sample at[BK_SAMPLES_WIDE * BK_SAMPLES_HIGH];
    int n = 0, i, j, x0, y0, round, agree = 0, still = 0;
    struct bk_plane old_x, old_y;
    for (j = 0; j < BK_SAMPLES_HIGH; j++)
        for (i = 0; i < BK_SAMPLES_WIDE; i++) {
            int my = (2 * j + 1) * s->mb_rows / (2 * BK_SAMPLES_HIGH), mx = (2 * i + 1) * s->mb_cols / (2 * BK_SAMPLES_WIDE);
            int mb = my * s->mb_cols + mx, x, y, lively;
            const uint8_t *now;
            mb_origin(s, my, mx, &x0, &y0);
            now = s->small + (size_t)y0 * s->hw + x0;
            lively = 0;
            for (y = 0; y < BK_MB / 2; y++)
                for (x = 0; x < BK_MB / 2; x++)
                    lively += (x ? absdiff(now[y * s->hw + x], now[y * s->hw + x - 1]) : 0) + (y ? absdiff(now[y * s->hw + x], now[(y - 1) * s->hw + x]) : 0);
            find_motion(s, &s->whole, my, mx);
            /* a flat piece fits anywhere, and a broken one nowhere: neither says how the scene moves */
            if (lively < 2 * 64 || s->residual[mb] > lively / 2 + 2 * 64)
                continue;
            at[n].r = (float)(2 * my);
            at[n].c = (float)mx;
            at[n].x = s->motion_x[mb];
            at[n].y = s->motion_y[mb];
            at[n++].weight = 1;
        }
    /* Too few agree? Then the motion is taken to go on as it did, for a few frames: a badly damaged
     * picture does not show it, but the camera does not stop for that. */
    old_x = s->scene_x;
    old_y = s->scene_y;
    s->scene_still = 0;
    if (n >= BK_SAMPLES_AGREE) {
        s->scene_x.shift = median_of(at, n, 0);
        s->scene_y.shift = median_of(at, n, 1);
        s->scene_x.per_col = s->scene_x.per_row = s->scene_y.per_col = s->scene_y.per_row = 0;
        for (round = 0; round < 4; round++) {
            const float reach = round < 2 ? 36.0f : 4.0f; /* squared: how far off still counts half */
            for (i = 0; i < n; i++)
                at[i].weight = reach / (reach + off_scene(s, &at[i]));
            if (!fit_plane(at, n, 0, &s->scene_x.shift, &s->scene_x.per_col, &s->scene_x.per_row) ||
                !fit_plane(at, n, 1, &s->scene_y.shift, &s->scene_y.per_col, &s->scene_y.per_row))
                break;
        }
        for (i = 0; i < n; i++) {
            agree += off_scene(s, &at[i]) < 2.5f;
            still += at[i].x == 0 && at[i].y == 0;
        }
        /* A few stray samples tilt the plane a little, and a picture that stands still would creep
         * with every repair: standing still is given up only for a plane that explains clearly more. */
        if (4 * still >= 3 * agree) {
            memset(&s->scene_x, 0, sizeof s->scene_x);
            memset(&s->scene_y, 0, sizeof s->scene_y);
            agree = still;
            s->scene_still = 2 * still >= n;
        }
    }
    if (agree >= BK_SAMPLES_AGREE && 2 * agree >= n)
        s->scene_frame = s->frame;
    else if (s->frame - s->scene_frame <= BK_HINT_FRAMES) {
        s->scene_x = old_x;
        s->scene_y = old_y;
    } else {
        memset(&s->scene_x, 0, sizeof s->scene_x);
        memset(&s->scene_y, 0, sizeof s->scene_y);
    }
    s->scene_moves = s->scene_x.shift != 0 || s->scene_x.per_col != 0 || s->scene_x.per_row != 0 ||
                     s->scene_y.shift != 0 || s->scene_y.per_col != 0 || s->scene_y.per_row != 0;
    spread_motion(s, &s->scene_x, s->scene_dx);
    spread_motion(s, &s->scene_y, s->scene_dy);
}

/* The past lies further back than it did for the frame before, or nearer: so does everything the motion then found is
 * a guess for. */
static void stretch_motion(bk_state *s) {
    struct bk_plane *const planes[2] = {&s->scene_x, &s->scene_y};
    const float by = (float)s->distance / (float)s->last_distance;
    int i;
    for (i = 0; i < 2; i++) {
        planes[i]->shift *= by;
        planes[i]->per_col *= by;
        planes[i]->per_row *= by;
    }
    spread_motion(s, &s->scene_x, s->scene_dx);
    spread_motion(s, &s->scene_y, s->scene_dy);
    for (i = 0; i < s->mb_rows * s->mb_cols; i++) {
        s->motion_x[i] = (int8_t)clampi(s->motion_x[i] * s->distance / s->last_distance, -BK_MAX_COARSE, BK_MAX_COARSE);
        s->motion_y[i] = (int8_t)clampi(s->motion_y[i] * s->distance / s->last_distance, -BK_MAX_COARSE, BK_MAX_COARSE);
    }
}

/* ---- the evidence of the past --------------------------------------------------------------- */

/* The difference between two units of the small picture, block by block: pixel by pixel; its sum, with the sign; and
 * what is left of it without its mean. */
typedef struct {
    int16_t apart[BK_PER_UNIT], level[BK_PER_UNIT], rough[BK_PER_UNIT];
} bk_unlike;

static void measure_unit(const uint8_t *a, const uint8_t *a_colour, int stride, const uint8_t *b, const uint8_t *b_colour, int b_stride, bk_unlike *u) {
#ifdef BK_NEON
    static const int16_t half[4] = {8, 8, 4, 4}, down[4] = {-4, -4, -3, -3};
    int16x8_t d[6], apart, level, rough, apart2, level2, rough2, mean, mean2;
    int16x8x2_t two;
    int16x4_t of_four;
    int k;
#define BK_FOUR_SUMS(luma, colour)                                                                   \
    (two = vuzpq_s16(colour, colour),                                                                \
     vpadd_s16(vpadd_s16(vget_low_s16(luma), vget_high_s16(luma)), vpadd_s16(vget_low_s16(two.val[0]), vget_low_s16(two.val[1]))))
    for (k = 0; k < 4; k++)
        d[k] = vreinterpretq_s16_u16(vsubl_u8(vld1_u8(a + k * stride), vld1_u8(b + k * b_stride)));
    for (k = 0; k < 2; k++)
        d[4 + k] = vreinterpretq_s16_u16(vsubl_u8(vld1_u8(a_colour + k * stride), vld1_u8(b_colour + k * b_stride)));
    level = vaddq_s16(vaddq_s16(d[0], d[1]), vaddq_s16(d[2], d[3]));
    level2 = vaddq_s16(d[4], d[5]);
    apart = vaddq_s16(vaddq_s16(vabsq_s16(d[0]), vabsq_s16(d[1])), vaddq_s16(vabsq_s16(d[2]), vabsq_s16(d[3])));
    apart2 = vaddq_s16(vabsq_s16(d[4]), vabsq_s16(d[5]));
    vst1_s16(u->apart, BK_FOUR_SUMS(apart, apart2));
    of_four = BK_FOUR_SUMS(level, level2);
    vst1_s16(u->level, of_four);
    of_four = vshl_s16(vadd_s16(of_four, vld1_s16(half)), vld1_s16(down));
    mean = vcombine_s16(vdup_lane_s16(of_four, 0), vdup_lane_s16(of_four, 1));
    mean2 = vreinterpretq_s16_s32(vdupq_lane_s32(vreinterpret_s32_s16(of_four), 1));
    rough = vabdq_s16(d[0], mean);
    for (k = 1; k < 4; k++)
        rough = vabaq_s16(rough, d[k], mean);
    rough2 = vabaq_s16(vabdq_s16(d[4], mean2), d[5], mean2);
    vst1_s16(u->rough, BK_FOUR_SUMS(rough, rough2));
#undef BK_FOUR_SUMS
#else
    int apart[BK_PER_UNIT] = {0, 0, 0, 0}, level[BK_PER_UNIT] = {0, 0, 0, 0}, rough[BK_PER_UNIT] = {0, 0, 0, 0}, mean[BK_PER_UNIT], x, y, k;
    for (y = 0; y < 4; y++)
        for (x = 0; x < 8; x++) {
            const int d = a[y * stride + x] - b[y * b_stride + x];
            apart[x / 4] += abs(d);
            level[x / 4] += d;
        }
    for (y = 0; y < 2; y++)
        for (x = 0; x < 8; x++) {
            const int d = a_colour[y * stride + x] - b_colour[y * b_stride + x];
            apart[2 + (x & 1)] += abs(d);
            level[2 + (x & 1)] += d;
        }
    for (k = 0; k < BK_PER_UNIT; k++)
        mean[k] = BK_IS_COLOUR(k) ? (level[k] + 4) >> 3 : (level[k] + 8) >> 4;
    for (y = 0; y < 4; y++)
        for (x = 0; x < 8; x++)
            rough[x / 4] += abs(a[y * stride + x] - b[y * b_stride + x] - mean[x / 4]);
    for (y = 0; y < 2; y++)
        for (x = 0; x < 8; x++)
            rough[2 + (x & 1)] += abs(a_colour[y * stride + x] - b_colour[y * b_stride + x] - mean[2 + (x & 1)]);
    for (k = 0; k < BK_PER_UNIT; k++) {
        u->apart[k] = (int16_t)apart[k];
        u->level[k] = (int16_t)level[k];
        u->rough[k] = (int16_t)rough[k];
    }
#endif
}

/* The small pixels of a unit moved by (dx, dy), in the past. Returns 0 if that leaves the picture. */
static int past_pixels(const bk_state *s, int r, int c, int dx, int dy, const uint8_t **luma, const uint8_t **colour) {
    const int x = c * 8 + dx, y = r * 4 + dy;
    int cx, cy;
    if (x < 0 || y < 0 || x + 8 > s->hw || y + 4 > s->hh)
        return 0;
    cx = clampi(c * 8 + 2 * ((dx >= 0 ? dx + 1 : dx) / 2), 0, s->hw - 8); /* whole pairs */
    cy = clampi(r * 2 + (dy >= 0 ? dy + 1 : dy) / 2, 0, s->hh / 2 - 2);
    *luma = s->small_past + (size_t)y * s->hw + x;
    *colour = s->small_past_colour + (size_t)cy * s->hw + cx;
    return 1;
}

/* How a unit differs from the past, its macroblock's motion followed; where that leaves the picture, from the same place. */
static void compare_unit(const bk_state *s, int r, int c, bk_unlike *u) {
    const int mb = (r / 2) * s->mb_cols + c;
    const uint8_t *now = s->small + (size_t)(r * 4) * s->hw + c * 8, *now_colour = s->small_colour + (size_t)(r * 2) * s->hw + c * 8;
    const uint8_t *luma, *colour;
    if (!past_pixels(s, r, c, s->motion_x[mb], s->motion_y[mb], &luma, &colour)) {
        luma = s->small_past + (now - s->small);
        colour = s->small_past_colour + (now_colour - s->small_colour);
    }
    measure_unit(now, now_colour, s->hw, luma, colour, s->hw, u);
}

/* Have the memory bring eight macroblocks of the small pictures (a cache line across), now and before, before they are used. */
static void ask_for_small(const bk_state *s, int mr, int mc) {
    int x0, y0, y, dx, dy;
    const uint8_t *past;
    if (mc >= s->mb_cols)
        return;
    mb_origin(s, mr, mc, &x0, &y0);
    scene_motion(s, 2 * mr, mc, &dx, &dy);
    past = s->small_past + (size_t)clampi(y0 + dy, 0, s->hh - 8) * s->hw + clampi(x0 + dx, 0, s->hw - 8);
    for (y = 0; y < 8; y++) {
        ask(s->small + (size_t)(y0 + y) * s->hw + x0);
        ask(past + (size_t)y * s->hw);
    }
    for (y = 0; y < 4; y++) {
        ask(s->small_colour + (size_t)(y0 / 2 + y) * s->hw + x0);
        ask(s->small_past_colour + (size_t)(y0 / 2 + y) * s->hw + x0);
    }
}

/* The blocks around the picture are the same as those next to them: of row r of a table (its numbers have 16 bits), the
 * ones left and right of it, */
static void repeat_sides(const bk_state *s, void *table, int plane, int r) {
    uint16_t *row = (uint16_t *)table + block_at(s, plane, r, 0);
    const int blocks = plane ? s->cols : s->blocks;
    row[-1] = row[0];
    row[blocks] = row[blocks - 1];
}

/* and once that is done for all rows, the rows above the first and below the last. */
static void repeat_ends(const bk_state *s, void *table, int plane) {
    uint16_t *numbers = (uint16_t *)table;
    const size_t bytes = (size_t)((plane ? s->cols : s->blocks) + 2) * sizeof *numbers;
    memcpy(numbers + block_at(s, plane, -1, -1), numbers + block_at(s, plane, 0, -1), bytes);
    memcpy(numbers + block_at(s, plane, s->rows, -1), numbers + block_at(s, plane, s->rows - 1, -1), bytes);
}

/* How every unit of a row of macroblocks differs from the past, its content's motion followed. */
static void match_row(bk_state *s, const bk_part *p, int mr) {
    int mc, r, k;
    for (mc = 0; mc < s->mb_cols; mc++) {
        if (mc % 8 == 0)
            ask_for_small(s, mr, mc + 8);
        find_motion(s, p, mr, mc);
    }
    for (r = 2 * mr; r < mini(2 * mr + 2, s->rows); r++) {
        for (mc = 0; mc < s->cols; mc++) {
            const int luma = block_at(s, 0, r, 2 * mc), colour = block_at(s, 1, r, mc);
            bk_unlike u;
            compare_unit(s, r, mc, &u);
            memcpy(s->apart[0] + luma, u.apart, 2 * sizeof(int16_t));
            memcpy(s->rough[0] + luma, u.rough, 2 * sizeof(int16_t));
            memcpy(s->level[0] + luma, u.level, 2 * sizeof(int16_t));
            for (k = 1; k < 3; k++) {
                s->apart[k][colour] = u.apart[1 + k];
                s->rough[k][colour] = u.rough[1 + k];
                s->level[k][colour] = u.level[1 + k];
            }
        }
        for (k = 0; k < 3; k++) {
            repeat_sides(s, s->apart[k], k, r);
            repeat_sides(s, s->rough[k], k, r);
            repeat_sides(s, s->level[k], k, r);
        }
    }
}

/* ---- the score ------------------------------------------------------------------------------ */

#define BK_CERTAIN 32767 /* the highest score */

/* The place in a table: 16 to every doubling, exact below 16. */
static int level_of(int v) {
    int e;
    if (v < 16)
        return v;
    e = 31 - __builtin_clz((unsigned)v);
    return mini((e - 3) * 16 + ((v >> (e - 4)) & 15), BK_LEVELS - 1);
}

/* The levels of eight numbers each, 0 or more, as bytes. */
static void to_levels(const v8 *from, uint8_t (*to)[8], int count) {
    int k = 0;
#ifdef BK_NEON
    /* The highest bit moved to the top, the four after it are the place within the doubling. (Below 16 v itself is
     * higher than what comes out.) Three at a time, as every instruction needs the result of the one before. */
    const int16x8_t base = vdupq_n_s16(176);
    const uint8x8_t fifteen = vdup_n_u8(15), most = vdup_n_u8(BK_LEVELS - 1);
#define BK_LEVELS_1(n) const int16x8_t v##n = from[k + n], z##n = vclzq_s16(v##n)
#define BK_LEVELS_2(n) const uint16x8_t t##n = vshlq_u16(vreinterpretq_u16_s16(v##n), z##n)
#define BK_LEVELS_3(n) int16x8_t p##n = vsubq_s16(base, vshlq_n_s16(z##n, 4))
#define BK_LEVELS_4(n) p##n = vreinterpretq_s16_u16(vsraq_n_u16(vreinterpretq_u16_s16(p##n), t##n, 11))
#define BK_LEVELS_5(n) const uint8x8_t b##n = vmin_u8(vqmovun_s16(v##n), fifteen), a##n = vqmovun_s16(p##n)
#define BK_LEVELS_6(n) vst1_u8(to[k + n], vmin_u8(vmax_u8(a##n, b##n), most))
#define BK_THREE(step) step(0); step(1); step(2)
    for (; k + 3 <= count; k += 3) {
        BK_THREE(BK_LEVELS_1);
        BK_THREE(BK_LEVELS_2);
        BK_THREE(BK_LEVELS_3);
        BK_THREE(BK_LEVELS_4);
        BK_THREE(BK_LEVELS_5);
        BK_THREE(BK_LEVELS_6);
    }
    for (; k < count; k++) {
        BK_LEVELS_1(0);
        BK_LEVELS_2(0);
        BK_LEVELS_3(0);
        BK_LEVELS_4(0);
        BK_LEVELS_5(0);
        BK_LEVELS_6(0);
    }
#else
    int i;
    for (; k < count; k++)
        for (i = 0; i < 8; i++)
            to[k][i] = (uint8_t)level_of(from[k][i]);
#endif
}

/*
 * A quick score of eight blocks: every piece of evidence adds slope * x + bend * x * x / 64, where x is its level counted
 * from the middle. The weights are scaled so that the sum fits 16 bits (checked where they are made); `unit` turns it into
 * 1 / BK_QUICK_ONE.
 */
static v8 quick_sum(v8 sum, const int8_t *slope, const int8_t *bend, const uint8_t (*levels)[8], int count) {
    int k;
#ifdef BK_NEON
    /* two at a time, each into a sum of its own: they would wait for each other */
    const uint8x8_t middle = vdup_n_u8(BK_LEVELS / 2);
    int16x8_t sum2 = vdupq_n_s16(0);
    for (k = 0; k + 2 <= count; k += 2) {
        const int8x8_t x = vreinterpret_s8_u8(vsub_u8(vld1_u8(levels[k]), middle));
        const int8x8_t x2 = vreinterpret_s8_u8(vsub_u8(vld1_u8(levels[k + 1]), middle));
        const int16x8_t square = vmull_s8(x, x), square2 = vmull_s8(x2, x2);
        sum = vmlal_s8(sum, x, vld1_dup_s8(slope + k));
        sum2 = vmlal_s8(sum2, x2, vld1_dup_s8(slope + k + 1));
        sum = vmlal_s8(sum, vshrn_n_s16(square, 6), vld1_dup_s8(bend + k));
        sum2 = vmlal_s8(sum2, vshrn_n_s16(square2, 6), vld1_dup_s8(bend + k + 1));
    }
    if (k < count) {
        const int8x8_t x = vreinterpret_s8_u8(vsub_u8(vld1_u8(levels[k]), middle));
        sum = vmlal_s8(sum, x, vld1_dup_s8(slope + k));
        sum = vmlal_s8(sum, vshrn_n_s16(vmull_s8(x, x), 6), vld1_dup_s8(bend + k));
    }
    sum = vaddq_s16(sum, sum2);
    return sum;
#else
    int16_t to[8];
    int i;
    v_store(to, sum);
    for (k = 0; k < count; k++)
        for (i = 0; i < 8; i++) {
            const int x = levels[k][i] - BK_LEVELS / 2;
            to[i] = (int16_t)(to[i] + slope[k] * x + bend[k] * (x * x >> 6));
        }
    return v_load(to);
#endif
}
static v8 quick_score(const bk_quick *w, const uint8_t (*levels)[8], int count) {
    return v_part(quick_sum(v_all(w->offset), w->slope, w->bend, levels, count), v_all(w->unit));
}
/* The same out of what the filter had and of the surroundings. */
static v8 wide_score(const bk_quick *w, const uint8_t (*levels)[8], const uint8_t (*around)[8]) {
    const v8 sum = quick_sum(v_all(w->offset), w->slope, w->bend, levels, BK_IN_FILTER);
    return v_part(quick_sum(sum, w->slope + BK_IN_FILTER, w->bend + BK_IN_FILTER, around, BK_ALL - BK_OWN), v_all(w->unit));
}

/*
 * The judge: a small network of three layers, in whole numbers. Every input is a level, counted from the middle;
 * each neuron adds up its inputs times its weights and passes on what is above 0. The weights are scaled so that
 * nothing can overflow (checked where they are made): in the first layer not within BK_NET_GROUP inputs in 16 bits.
 */
static int judge(const bk_net *n, const int8_t *in) {
#ifdef BK_NEON
    int32x4_t sum[BK_NET_1 / 4], two[BK_NET_2 / 4], last;
    int16x4_t one[BK_NET_1 / 4];
    int32x2_t pair;
    int i, k, from;
    for (k = 0; k < BK_NET_1 / 4; k++)
        sum[k] = vld1q_s32(n->bias1 + 4 * k);
    for (from = 0; from < n->inputs; from += BK_NET_GROUP) {
        const int to = mini(from + BK_NET_GROUP, n->inputs);
        int16x8_t part[BK_NET_1 / 8];
        for (k = 0; k < BK_NET_1 / 8; k++)
            part[k] = vdupq_n_s16(0);
        for (i = from; i < to; i++) {
            const int8x8_t x = vld1_dup_s8(in + i);
            for (k = 0; k < BK_NET_1 / 8; k++)
                part[k] = vmlal_s8(part[k], x, vld1_s8(n->weight1[i] + 8 * k));
        }
        for (k = 0; k < BK_NET_1 / 8; k++) {
            sum[2 * k] = vaddw_s16(sum[2 * k], vget_low_s16(part[k]));
            sum[2 * k + 1] = vaddw_s16(sum[2 * k + 1], vget_high_s16(part[k]));
        }
    }
    for (k = 0; k < BK_NET_1 / 4; k++) /* (as many as fit in 16 bits are above BK_NET_TOP already) */
        one[k] = vmin_s16(vmax_s16(vqshrn_n_s32(sum[k], BK_NET_SHIFT_1), vdup_n_s16(0)), vdup_n_s16(BK_NET_TOP));
    for (k = 0; k < BK_NET_2 / 4; k++)
        two[k] = vld1q_s32(n->bias2 + 4 * k);
    for (i = 0; i < BK_NET_1 / 4; i++) /* (lane by lane, so that they stay in the registers) */
        for (k = 0; k < BK_NET_2 / 4; k++) {
            two[k] = vmlal_lane_s16(two[k], vld1_s16(n->weight2[4 * i] + 4 * k), one[i], 0);
            two[k] = vmlal_lane_s16(two[k], vld1_s16(n->weight2[4 * i + 1] + 4 * k), one[i], 1);
            two[k] = vmlal_lane_s16(two[k], vld1_s16(n->weight2[4 * i + 2] + 4 * k), one[i], 2);
            two[k] = vmlal_lane_s16(two[k], vld1_s16(n->weight2[4 * i + 3] + 4 * k), one[i], 3);
        }
    last = vdupq_n_s32(0);
    for (k = 0; k < BK_NET_2 / 4; k++) {
        const int16x4_t x = vmin_s16(vmax_s16(vqshrn_n_s32(two[k], BK_NET_SHIFT), vdup_n_s16(0)), vdup_n_s16(BK_NET_TOP));
        last = vmlal_s16(last, x, vld1_s16(n->weight3 + 4 * k));
    }
    pair = vadd_s32(vget_low_s32(last), vget_high_s32(last));
    i = (vget_lane_s32(vpadd_s32(pair, pair), 0) + n->bias3) >> BK_NET_SHIFT;
    return clampi(i, -BK_CERTAIN, BK_CERTAIN);
#else
    int16_t one[BK_NET_1], two[BK_NET_2];
    int32_t sum;
    int i, k;
    for (k = 0; k < BK_NET_1; k++) {
        sum = n->bias1[k];
        for (i = 0; i < n->inputs; i++)
            sum += in[i] * n->weight1[i][k];
        one[k] = (int16_t)clampi(sum >> BK_NET_SHIFT_1, 0, BK_NET_TOP);
    }
    for (k = 0; k < BK_NET_2; k++) {
        sum = n->bias2[k];
        for (i = 0; i < BK_NET_1; i++)
            sum += one[i] * n->weight2[i][k];
        two[k] = (int16_t)clampi(sum >> BK_NET_SHIFT, 0, BK_NET_TOP);
    }
    sum = n->bias3;
    for (i = 0; i < BK_NET_2; i++)
        sum += two[i] * n->weight3[i];
    return clampi(sum >> BK_NET_SHIFT, -BK_CERTAIN, BK_CERTAIN);
#endif
}

/* Take so much work out of what the part may still do; 0 if there is not that much left. */
static int spend(bk_part *p, int work) {
    if (p->work_left < work) {
        p->limited = 1;
        return 0;
    }
    p->work_left -= work;
    p->work += work;
    return 1;
}

/* ---- repair --------------------------------------------------------------------------------- */

/* (Of a fixed size the compiler copies without a call; two that overlap make up any width from 8 to 32.) */
static void copy_rows(uint8_t *dst, int dst_stride, const uint8_t *src, int src_stride, int width, int height) {
    int y;
    for (y = 0; y < height; y++, dst += dst_stride, src += src_stride)
        if (width == 4)
            memcpy(dst, src, 4);
        else if (width >= 16) {
            memcpy(dst, src, 16);
            memcpy(dst + width - 16, src + width - 16, 16);
        } else {
            memcpy(dst, src, 8);
            memcpy(dst + width - 8, src + width - 8, 8);
        }
}

/* Where a unit lies in the picture shown, luma pixels: all it touches, so that no seam of it stays. */
void bk_unit_area(const bk_state *s, int row, int col, int *x, int *y, int *width, int *height) {
    int x0 = shown(col * 16, s->across), y0 = shown(row * 8, s->down);
    int x1 = shown(col * 16 + 16, s->across), y1 = shown(row * 8 + 8, s->down);
    if (s->across == BK_4_FOR_3 && (col + 1) % 3)
        x1++; /* it ends inside a pixel */
    if (s->down == BK_4_FOR_3 && (row + 1) % 3)
        y1++;
    x0 &= ~1; /* whole colour pairs, and rows of them */
    y0 &= ~1;
    *x = x0;
    *y = y0;
    *width = mini((x1 + 1) & ~1, s->width) - x0;
    *height = mini((y1 + 1) & ~1, s->height) - y0;
}

/*
 * What is healthy in and around a macroblock with broken units: a window of three by four units with it (moved inwards at
 * the ends of the picture and of the part), and a mask over its small luma pixels. The blocks of a unit break independently of each
 * other, so there is nearly always something to go by.
 */
#define BK_AROUND (3 * 8) /* small pixels across */
#define BK_BANDS  4
#define BK_ENOUGH 3       /* healthy blocks, to tell a motion from */
#define BK_EVERY 4        /* rows that far apart are enough to tell */
#define BK_MISFIT (400 / BK_EVERY) /* what one block may count at most: it may move by itself, or be broken after all */
#define BK_NEARER 1       /* a pixel further away must fit better by so much */
typedef struct {
    int x, y, bands, healthy;
    uint8_t mask[BK_BANDS][BK_AROUND];
} bk_healthy;

static void healthy_around(const bk_state *s, const bk_part *p, int mr, int mc, bk_healthy *h) {
    const int c0 = clampi(mc - 1, 0, s->cols - 3), r0 = maxi(mini(2 * mr - 1, p->hi - BK_BANDS), p->lo);
    int i, k;
    h->x = 8 * c0;
    h->y = 4 * r0;
    h->bands = mini(BK_BANDS, p->hi - r0);
    h->healthy = 0;
#ifdef BK_NEON
    {
        static const uint8_t which[3][8] = {{0, 0, 0, 0, 1, 1, 1, 1}, {2, 2, 2, 2, 3, 3, 3, 3}, {4, 4, 4, 4, 5, 5, 5, 5}};
        const int16_t *score = s->score[0] + block_at(s, 0, r0, 2 * c0);
        uint8x8_t count = vdup_n_u8(0);
        for (k = 0; k < h->bands; k++, score += s->pitch[0]) {
            const uint16x8_t six = vcombine_u16(vcle_s16(vld1_s16(score), vdup_n_s16(0)), vcle_s16(vreinterpret_s16_s32(vld1_lane_s32((const int32_t *)(const void *)(score + 4), vdup_n_s32(0x00010001), 0)), vdup_n_s16(0)));
            const uint8x8_t healthy = vmovn_u16(six); /* 255 for each healthy block; the last two are not there */
            for (i = 0; i < 3; i++)
                vst1_u8(h->mask[k] + 8 * i, vtbl1_u8(healthy, vld1_u8(which[i])));
            count = vsub_u8(count, healthy);
        }
        count = vpadd_u8(count, count);
        count = vpadd_u8(count, count);
        h->healthy = vget_lane_u8(vpadd_u8(count, count), 0);
        return;
    }
#endif
    for (k = 0; k < h->bands; k++)
        for (i = 0; i < 6; i++) {
            const int healthy = s->score[0][block_at(s, 0, r0 + k, 2 * c0 + i)] <= 0;
            const uint32_t four = healthy ? 0xffffffffu : 0;
            memcpy(h->mask[k] + 4 * i, &four, 4);
            h->healthy += healthy;
        }
}

/* How badly the past, moved by (dx, dy), fits what is healthy there. -1 if most of it would come from outside the picture,
 * or if it is `most` or worse. */
static int misfit(const bk_state *s, const bk_healthy *h, int dx, int dy, int most) {
    const uint8_t *now = s->small + (size_t)h->y * s->hw + h->x;
    const int inside = h->x + dx >= 0 && h->x + dx + BK_AROUND <= s->hw && h->y + dy >= 0 && h->y + dy + 4 * h->bands <= s->hh;
    int sum = 0, seen = 0, k, i, x, y;
#ifdef BK_NEON
    if (inside) {
        uint32x2_t sums = vdup_n_u32(0);
        const uint8_t *past = s->small_past + (size_t)(h->y + dy) * s->hw + h->x + dx;
        for (k = 0; k < h->bands; k++) {
            uint16x4_t all;
            const uint8x8x3_t mask = {{vld1_u8(h->mask[k]), vld1_u8(h->mask[k] + 8), vld1_u8(h->mask[k] + 16)}};
            uint16x4_t a = vdup_n_u16(0), b = a, c = a;
            for (y = 0; y < 4; y += BK_EVERY, now += BK_EVERY * s->hw, past += BK_EVERY * s->hw) {
                a = vpadal_u8(a, vand_u8(vabd_u8(vld1_u8(now), vld1_u8(past)), mask.val[0]));
                b = vpadal_u8(b, vand_u8(vabd_u8(vld1_u8(now + 8), vld1_u8(past + 8)), mask.val[1]));
                c = vpadal_u8(c, vand_u8(vabd_u8(vld1_u8(now + 16), vld1_u8(past + 16)), mask.val[2]));
            }
            all = vadd_u16(vmin_u16(vpadd_u16(a, b), vdup_n_u16(BK_MISFIT)), vmin_u16(vpadd_u16(c, vdup_n_u16(0)), vdup_n_u16(BK_MISFIT)));
            sums = vpadal_u16(sums, all);
        }
        sum = (int)vget_lane_u32(vpadd_u32(sums, sums), 0);
        return sum < most ? sum : -1;
    }
#endif
    for (k = 0; k < h->bands; k++)
        for (i = 0; i < 6; i++) {
            const int x0 = h->x + 4 * i, y0 = h->y + 4 * k;
            int one = 0;
            if (!h->mask[k][4 * i] || x0 + dx < 0 || x0 + dx + 4 > s->hw || y0 + dy < 0 || y0 + dy + 4 > s->hh)
                continue;
            for (y = y0; y < y0 + 4; y += BK_EVERY)
                for (x = x0; x < x0 + 4; x++)
                    one += absdiff(s->small[(size_t)y * s->hw + x], s->small_past[(size_t)(y + dy) * s->hw + x + dx]);
            sum += mini(one, BK_MISFIT);
            seen++;
        }
    (void)now;
    if (!inside)
        sum = 2 * seen < h->healthy ? INT32_MAX : sum * h->healthy / maxi(seen, 1);
    return sum < most ? sum : -1;
}

#define BK_TRUST 4 /* times good_enough: up to there a macroblock's motion explains it, and it has a vote on the others' */
#define BK_VOTES 2 /* so many must have one */

/* The middle one of n small numbers; the mean of the two in the middle if n is even. They are put in order. */
static int middle_of(int8_t *v, int n) {
    int i, k;
    for (i = 1; i < n; i++) {
        const int8_t one = v[i];
        for (k = i; k > 0 && v[k - 1] > one; k--)
            v[k] = v[k - 1];
        v[k] = one;
    }
    return n & 1 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) >> 1;
}

/* What most of the macroblocks around that are well explained agree on. Nothing if there are too few. */
static void common_motion(const bk_state *s, int mr, int mc, int *mx, int *my) {
    const int y1 = mini(mr + 2, s->mb_rows), x1 = mini(mc + 2, s->mb_cols);
    int8_t x[9], y[9];
    int r, c, n = 0;
    for (r = maxi(mr - 1, 0); r < y1; r++)
        for (c = maxi(mc - 1, 0); c < x1; c++) {
            const int i = r * s->mb_cols + c;
            if (s->residual[i] <= BK_TRUST * s->good_enough) {
                x[n] = s->motion_x[i];
                y[n++] = s->motion_y[i];
            }
        }
    if (n < BK_VOTES)
        return;
    *mx = middle_of(x, n);
    *my = middle_of(y, n);
}

/*
 * In flight the content has moved on since the previous frame. How far, the healthy blocks around tell: whichever fits them
 * best of the scene's motion, that common to the macroblocks here, and the macroblock's own (the search may have found it by
 * its healthy blocks). With too few of them it is the scene's.
 */
static void find_source(bk_state *s, const bk_part *p, int mr, int mc) {
    const int mb = mr * s->mb_cols + mc;
    bk_healthy around;
    int x[3], y[3], k, best;
    scene_motion(s, 2 * mr, mc, &x[0], &y[0]);
    s->source_x[mb] = BK_WITH_SCENE;
    s->source_frame[mb] = s->frame;
    if (s->scene_still)
        return;
    healthy_around(s, p, mr, mc, &around);
    if (around.healthy < BK_ENOUGH)
        return;
    best = misfit(s, &around, x[0], y[0], INT32_MAX);
    if (best >= 0 && best * 8 * BK_EVERY <= around.healthy * s->good_enough)
        return;
    if (best < 0)
        best = BK_MISFIT * BK_BANDS * 6; /* it came from outside the picture: anything is better */
    best += BK_NEARER * (abs(x[0]) + abs(y[0]));
    x[1] = s->motion_x[mb];
    y[1] = s->motion_y[mb];
    for (k = 1; k < 3; k++) {
        int away, cost;
        if (k == 2) {
            x[2] = x[1];
            y[2] = y[1];
            common_motion(s, mr, mc, &x[2], &y[2]);
        }
        if ((x[k] == x[0] && y[k] == y[0]) || (k == 2 && x[2] == x[1] && y[2] == y[1]))
            continue;
        away = BK_NEARER * (abs(x[k]) + abs(y[k]));
        cost = misfit(s, &around, x[k], y[k], best - away);
        if (cost < 0)
            continue;
        best = cost + away;
        s->source_x[mb] = (int8_t)x[k];
        s->source_y[mb] = (int8_t)y[k];
        if (cost * 8 * BK_EVERY <= around.healthy * s->good_enough)
            return;
    }
}

/* Where the older content of a unit is taken from: so many small pixels away, and more exactly. */
typedef struct {
    int dx, dy;
    float x, y;
} bk_source;

static bk_source older_content(bk_state *s, const bk_part *p, int r, int c) {
    const int mb = (r / 2) * s->mb_cols + c;
    bk_source from;
    if (s->source_frame[mb] != s->frame)
        find_source(s, p, r / 2, c);
    if (s->source_x[mb] == BK_WITH_SCENE) {
        scene_motion(s, r, c, &from.dx, &from.dy);
        from.x = bounded(s->scene_x.shift + s->scene_x.per_col * (float)c + s->scene_x.per_row * (float)r, BK_MAX_COARSE);
        from.y = bounded(s->scene_y.shift + s->scene_y.per_col * (float)c + s->scene_y.per_row * (float)r, BK_MAX_COARSE);
    } else {
        from.x = (float)(from.dx = s->source_x[mb]);
        from.y = (float)(from.dy = s->source_y[mb]);
    }
    return from;
}

/* The content of one unit: at full size, small, and how lively it is. */
typedef struct {
    uint8_t *luma, *colour, *small, *small_colour;
    int ls, cs, ss;     /* strides; of both small ones */
    uint16_t *activity[BK_PER_UNIT];
} bk_content;

/* The same to copy from. */
typedef struct {
    const uint8_t *luma, *colour, *small, *small_colour;
    int ls, cs, ss;
    const uint16_t *activity[BK_PER_UNIT];
} bk_older;

/* Which plane a block belongs to, and where it is in that plane's tables. */
static int plane_of(int b) { return b < BK_COLOUR ? 0 : b - 1; }
static int place(const bk_state *s, int r, int c, int b) { return block_at(s, plane_of(b), r, b < BK_COLOUR ? 2 * c + b : c); }
static bk_content content_now(const bk_state *s, int r, int c, int x, int y) {
    bk_content u;
    int b;
    u.luma = s->luma + (size_t)y * s->ls + x;
    u.colour = s->chroma + (size_t)(y / 2) * s->cs + x;
    u.small = s->small + (size_t)(r * 4) * s->hw + c * 8;
    u.small_colour = s->small_colour + (size_t)(r * 2) * s->hw + c * 8;
    u.ls = s->ls;
    u.cs = s->cs;
    u.ss = s->hw;
    for (b = 0; b < BK_PER_UNIT; b++)
        u.activity[b] = s->activity[plane_of(b)] + place(s, r, c, b);
    return u;
}

/* One colour out of interleaved pairs, the first or the second: every second byte. `width`: 8 or more. */
static void copy_colour(int which, uint8_t *to, int to_stride, const uint8_t *from, int from_stride, int width, int rows) {
    int x;
#ifdef BK_NEON
    const uint8x8_t mask = vreinterpret_u8_u16(vdup_n_u16(which ? 0xff00 : 0x00ff));
    for (; rows > 0; rows--, to += to_stride, from += from_stride)
        for (x = 0; x < width; x += 8) {
            const int at = mini(x, width - 8);
            vst1_u8(to + at, vbsl_u8(mask, vld1_u8(from + at), vld1_u8(to + at)));
        }
#else
    for (; rows > 0; rows--, to += to_stride, from += from_stride)
        for (x = which; x < width; x += 2)
            to[x] = from[x];
#endif
}

/* The blocks named in `blocks` of a unit that is w x h pixels where it is shown. `split`: where its second
 * luma block begins there; `left`: how wide its first one is, one more if they share a column of pixels. */
static void copy_content(const bk_older *from, const bk_content *to, int blocks, int w, int h, int split, int left) {
    const int luma = 1 << BK_LEFT | 1 << BK_RIGHT, colour = 1 << BK_COLOUR | 1 << BK_COLOUR_2;
    int b;
    for (b = 0; b < BK_PER_UNIT; b++)
        if (blocks >> b & 1)
            *to->activity[b] = *from->activity[b];
    if ((blocks & luma) == luma) {
        copy_rows(to->luma, to->ls, from->luma, from->ls, w, h);
        copy_rows(to->small, to->ss, from->small, from->ss, 8, 4);
        blocks &= ~luma;
    }
    if ((blocks & colour) == colour) {
        copy_rows(to->colour, to->cs, from->colour, from->cs, w, h / 2);
        copy_rows(to->small_colour, to->ss, from->small_colour, from->ss, 8, 2);
        blocks &= ~colour;
    }
    for (b = 0; b < BK_PER_UNIT; b++) {
        const int x = b == BK_RIGHT ? split : 0;
        if (!(blocks >> b & 1))
            continue;
        if (BK_IS_COLOUR(b)) {
            copy_colour(b - BK_COLOUR, to->colour, to->cs, from->colour, from->cs, w, h / 2);
            copy_colour(b - BK_COLOUR, to->small_colour, to->ss, from->small_colour, from->ss, 8, 2);
        } else {
            copy_rows(to->luma + x, to->ls, from->luma + x, from->ls, b == BK_LEFT ? left : w - split, h);
            copy_rows(to->small + 4 * b, to->ss, from->small + 4 * b, from->ss, 4, 4);
        }
    }
}

/* Where the unit's second luma block begins, from the unit's left edge as shown (bk_unit_area). */
static int split_at(const bk_state *s, int c) { return shown(c * 16 + 8, s->across) - (shown(c * 16, s->across) & ~1); }

/* Do the unit's luma blocks share a column of pixels, made out of both? */
static int split_is_shared(const bk_state *s, int c) { return s->across == BK_4_FOR_3 && (2 * c + 1) % 3 != 0; }

/* Were any of these blocks of the past left broken, if it is taken from there? (The blocks that make up most of it.) */
static int past_is_broken(const bk_state *s, int r, int c, int blocks, int dx, int dy) {
    const int x = clampi(c * 8 + dx, 0, s->hw - 8), y = clampi(r * 4 + dy, 0, s->hh - 4);
    const uint8_t *left = s->left_broken + (y + 2) / 4 * s->cols;
    const int one = (x + 2) / 4;
    return (blocks >> BK_LEFT & left[one / 2] >> (one & 1) & 1) | (blocks >> BK_RIGHT & left[(one + 1) / 2] >> ((one + 1) & 1) & 1) |
           (blocks & left[(x + 4) / 8] & (1 << BK_COLOUR | 1 << BK_COLOUR_2));
}

/* Where to take older content from instead, if the past is broken there: from where the scene as a whole was, or from the
 * same place. If it is broken there too, what is put in is not to be trusted either. */
static bk_source undamaged(bk_state *s, int r, int c, int blocks, bk_source move) {
    bk_source other[2] = {{0, 0, 0, 0}, {0, 0, 0, 0}};
    int k;
    if (!s->any_left_broken || !past_is_broken(s, r, c, blocks, move.dx, move.dy))
        return move;
    scene_motion(s, r, c, &other[0].dx, &other[0].dy);
    other[0].x = (float)other[0].dx;
    other[0].y = (float)other[0].dy;
    for (k = 0; k < 2; k++)
        if (!past_is_broken(s, r, c, blocks, other[k].dx, other[k].dy))
            return other[k];
    s->distrust[r * s->cols + c] |= (uint8_t)blocks;
    return move;
}

/* Where the older content of unit (r, c) is; it is shown at (x, y), w x h pixels. */
static bk_older content_older(bk_state *s, const bk_part *p, int r, int c, int blocks, int x, int y, int w, int h) {
    /* pixels shown for a small one */
    const float wide = s->across == BK_4_FOR_3 ? 8 / 3.0f : 2.0f, high = s->down == BK_4_FOR_3 ? 8 / 3.0f : 2.0f;
    const bk_source move = undamaged(s, r, c, blocks, older_content(s, p, r, c));
    const int small_x = clampi(c * 8 + move.dx, 0, s->hw - 8), small_y = clampi(r * 4 + move.dy, 0, s->hh - 4);
    bk_older from;
    int b;
    from.luma = s->past_luma + (size_t)clampi(y + nearest(move.y * high), 0, s->height - h) * s->pls + clampi(x + nearest(move.x * wide), 0, s->width - w);
    from.colour = s->past_chroma + (size_t)clampi(y / 2 + nearest(move.y * high / 2), 0, (s->height - h) / 2) * s->pcs +
                  2 * clampi(x / 2 + nearest(move.x * wide / 2), 0, (s->width - w) / 2);
    from.small = s->small_past + (size_t)small_y * s->hw + small_x;
    from.small_colour = s->small_past_colour + (size_t)(small_y / 2) * s->hw + (small_x & ~1);
    from.ls = s->pls;
    from.cs = s->pcs;
    from.ss = s->hw;
    for (b = 0; b < BK_PER_UNIT; b++)
        from.activity[b] = s->activity_past[plane_of(b)] +
                           block_at(s, plane_of(b), (small_y + 2) / 4, b < BK_COLOUR ? (small_x + 2) / 4 + b : (small_x + 4) / 8);
    return from;
}

/* The rows of luma and of colour looked at in row r of units. */
static size_t luma_row(const bk_state *s, int r) { return (size_t)shown(r * BK_BLOCK + BK_BLOCK / 2, s->down); }
static size_t colour_row(const bk_state *s, int r) { return (size_t)shown(r * BK_BLOCK / 2 + BK_BLOCK / 4, s->down); }

/* Tells what was received at a unit from something else: made out of 16 pixels of the rows above, where no repair of a
 * neighbour reaches. */
static uint32_t unit_print(const bk_state *s, int r, int c) {
    const int x = (shown(c * 16, s->across) & ~1) + (s->across == BK_4_FOR_3 ? 2 : 0);
    const uint8_t *from[2];
    uint32_t print = 0, four;
    int k;
    from[0] = s->luma + luma_row(s, r) * s->ls + x;
    from[1] = s->chroma + colour_row(s, r) * s->cs + x;
    for (k = 0; k < 32; k += 4) {
        memcpy(&four, from[k / 16] + k % 16, 4);
        print = print * BK_PRINT_FACTOR + four;
    }
    return print;
}

/* One unit to be repaired: which blocks, from where, to where; w x h pixels where it is shown. */
typedef struct {
    int r, c;
    int blocks, w, h, split, left;
    bk_older from;
    bk_content to;
} bk_repair;

/* Have the memory bring what a repair is going to use. */
static void ask_for(const bk_repair *j) {
    int k;
    if (j->blocks & (1 << BK_LEFT | 1 << BK_RIGHT))
        for (k = 0; k < j->h; k++) {
            ask(j->from.luma + k * j->from.ls);
            ask(j->to.luma + k * j->to.ls);
        }
    if (j->blocks & (1 << BK_COLOUR | 1 << BK_COLOUR_2))
        for (k = 0; k < j->h / 2; k++) {
            ask(j->from.colour + k * j->from.cs);
            ask(j->to.colour + k * j->to.cs);
        }
}

static void carry_out(bk_state *s, const bk_repair *j) {
    s->received[j->r * s->cols + j->c] = unit_print(s, j->r, j->c);
    copy_content(&j->from, &j->to, j->blocks, j->w, j->h, j->split, j->left);
}

/* ---- the verdict ---------------------------------------------------------------------------- */

#define BK_ALL_BLOCKS ((1 << BK_PER_UNIT) - 1)

/*
 * The evidence is gathered for eight units at a time, in four groups of eight blocks: the luma of the first four units
 * and of the last four, and the two colours. In the last groups of a row some lie beyond the picture; they are
 * worked out like the others and left out in the end.
 */

/* The evidence for the filter, for units c .. c + 7 of row r. */
static void quick_evidence(const bk_state *s, int r, int c, v8 e[BK_GROUPS][BK_ALL]) {
    v8 ends[BK_GROUPS], all[BK_GROUPS]; /* top and bottom; all four borders */
    int g;
    for (g = 0; g < BK_GROUPS; g++) {
        const int plane = g < BK_GROUP_COLOUR ? 0 : g - 1, x = g < BK_GROUP_COLOUR ? 2 * c + 8 * g : c;
        const int first = block_at(s, plane, r, x);
        const uint16_t *side = s->left_right[plane] + first, *top = s->top_bottom[plane] + first;
        v8 *to = e[g];
        to[BK_E_TOP] = v_load(top);
        to[BK_E_BOTTOM] = v_load(top + s->pitch[plane]);
        to[BK_E_LEFT] = v_load(side);
        to[BK_E_RIGHT] = v_load(side + 1);
        ends[g] = to[BK_E_TOP] + to[BK_E_BOTTOM];
        all[g] = ends[g] + to[BK_E_LEFT] + to[BK_E_RIGHT];
        to[BK_E_PAST_ACTIVITY] = v_load(s->activity_past[plane] + first);
        to[BK_E_UNLIKE] = v_load(s->apart[plane] + first);
        to[BK_E_LEVEL] = v_abs(v_load(s->level[plane] + first));
    }
    for (g = 0; g < 2; g++) {
        e[g][BK_E_OTHERS] = v_twice(all[BK_GROUP_COLOUR] + all[BK_GROUP_COLOUR_2], g);
        e[g][BK_E_UNLIKE_OTHERS] = v_twice(e[BK_GROUP_COLOUR][BK_E_UNLIKE] + e[BK_GROUP_COLOUR_2][BK_E_UNLIKE], g);
        e[BK_GROUP_COLOUR + g][BK_E_OTHERS] = v_pairs(ends[BK_LUMA_1], ends[BK_LUMA_2]);
        e[BK_GROUP_COLOUR + g][BK_E_UNLIKE_OTHERS] = v_pairs(e[BK_LUMA_1][BK_E_UNLIKE], e[BK_LUMA_2][BK_E_UNLIKE]);
    }
}

/* The middle of the eight around each of eight blocks, the first of them at `first`: the mean of the fourth and the fifth. */
static v8 v_middle(const int16_t *first, int pitch) {
    v8 v[8], low, high;
    int k;
#define BK_ORDER(a, b)              \
    do {                            \
        const v8 low_ = v_min(a, b); \
        b = v_max(a, b);            \
        a = low_;                   \
    } while (0)
    for (k = 0; k < 3; k++) {
        v[k] = v_load(first - pitch - 1 + k);
        v[5 + k] = v_load(first + pitch - 1 + k);
    }
    v[3] = v_load(first - 1);
    v[4] = v_load(first + 1);
    for (k = 0; k < 8; k += 4) {
        BK_ORDER(v[k], v[k + 1]);
        BK_ORDER(v[k + 2], v[k + 3]);
        BK_ORDER(v[k], v[k + 2]);
        BK_ORDER(v[k + 1], v[k + 3]);
        BK_ORDER(v[k + 1], v[k + 2]);
    }
#undef BK_ORDER
    /* two sorted fours: the fourth and fifth of all are the largest of the smaller and the smallest of the larger halves */
    low = v_max(v_max(v_min(v[0], v[7]), v_min(v[1], v[6])), v_max(v_min(v[2], v[5]), v_min(v[3], v[4])));
    high = v_min(v_min(v_max(v[0], v[7]), v_max(v[1], v[6])), v_min(v_max(v[2], v[5]), v_max(v[3], v[4])));
    return v_between(low, high);
}

/* More about the blocks of one group alone, for those that are still open. */
static void more_evidence(const bk_state *s, int r, int c, int g, v8 *to) {
    const int luma = g < BK_GROUP_COLOUR, plane = luma ? 0 : g - 1, x = luma ? 2 * c + 8 * g : c;
    const int first = block_at(s, plane, r, x), pitch = s->pitch[plane];
    const uint16_t *side = s->left_right[plane] + first, *top = s->top_bottom[plane] + first;
    const v8 above = v_load(top), below = v_load(top + pitch), left = v_load(side), right = v_load(side + 1);
    to[BK_E_SECOND] = v_min(v_max(v_min(above, below), v_min(left, right)), v_min(v_max(above, below), v_max(left, right)));
    to[BK_E_ACTIVITY] = v_load(s->activity[plane] + first);
    to[BK_E_ROUGH] = v_load(s->rough[plane] + first);
    to[BK_E_NEAR_UNLIKE] = v_middle(s->apart[plane] + first, pitch);
    to[BK_E_NEAR_ROUGH] = v_middle(s->rough[plane] + first, pitch);
    to[BK_E_LEVEL_APART] = v_apart(v_load(s->level[plane] + first), v_middle(s->level[plane] + first, pitch));
}

/* The evidence of eight blocks, given as levels, as the judge takes it: block by block, counted from the middle. */
static void inputs(const uint8_t (*levels)[8], int count, int8_t in[8][BK_NET_IN]) {
    int k, i;
#ifdef BK_NEON
    const uint8x8_t middle = vdup_n_u8(BK_LEVELS / 2);
    for (k = 0; k < count; k += 8) { /* (BK_NET_IN is a multiple of 8) */
        int8x8_t v[8];
        int8x8x2_t a, b, c, d;
        int16x4x2_t ac, bd, ac2, bd2;
        int32x2x2_t t;
        for (i = 0; i < 8; i++)
            v[i] = k + i < count ? vreinterpret_s8_u8(vsub_u8(vld1_u8(levels[k + i]), middle)) : vdup_n_s8(0);
        a = vtrn_s8(v[0], v[1]);
        b = vtrn_s8(v[2], v[3]);
        c = vtrn_s8(v[4], v[5]);
        d = vtrn_s8(v[6], v[7]);
        ac = vtrn_s16(vreinterpret_s16_s8(a.val[0]), vreinterpret_s16_s8(b.val[0]));
        ac2 = vtrn_s16(vreinterpret_s16_s8(c.val[0]), vreinterpret_s16_s8(d.val[0]));
        bd = vtrn_s16(vreinterpret_s16_s8(a.val[1]), vreinterpret_s16_s8(b.val[1]));
        bd2 = vtrn_s16(vreinterpret_s16_s8(c.val[1]), vreinterpret_s16_s8(d.val[1]));
#define BK_TWO(x, y, first)                                                                   \
    t = vtrn_s32(vreinterpret_s32_s16(x), vreinterpret_s32_s16(y));                           \
    vst1_s8(in[first] + k, vreinterpret_s8_s32(t.val[0]));                                    \
    vst1_s8(in[first + 4] + k, vreinterpret_s8_s32(t.val[1]))
        BK_TWO(ac.val[0], ac2.val[0], 0);
        BK_TWO(bd.val[0], bd2.val[0], 1);
        BK_TWO(ac.val[1], ac2.val[1], 2);
        BK_TWO(bd.val[1], bd2.val[1], 3);
#undef BK_TWO
    }
#else
    for (k = 0; k < count; k++)
        for (i = 0; i < 8; i++)
            in[i][k] = (int8_t)(levels[k][i] - BK_LEVELS / 2);
#endif
}

/* The weights of eight blocks, and these times their level, difference and rough part, added to the cell of the first
 * four and to that of the last four. */
static void add_products(bk_cell *a, bk_cell *b, v8 weight, v8 level, v8 apart, v8 rough, int blocks) {
    const v8 what[4] = {v_all(1), level, apart, rough};
    int k;
    if (!blocks)
        return;
    for (k = 0; k < 4; k++) {
#ifdef BK_NEON
        vst1q_s32(a->sum[k], vmlal_s16(vld1q_s32(a->sum[k]), vget_low_s16(weight), vget_low_s16(what[k])));
        vst1q_s32(b->sum[k], vmlal_s16(vld1q_s32(b->sum[k]), vget_high_s16(weight), vget_high_s16(what[k])));
#else
        int i;
        for (i = 0; i < 4; i++) {
            a->sum[k][i] += weight[i] * what[k][i];
            /* NOLINTNEXTLINE(clang-analyzer-core.UndefinedBinaryOperatorResult): it does not follow vectors in an array */
            b->sum[k][i] += weight[4 + i] * what[k][4 + i];
        }
#endif
    }
}

/*
 * The first opinion about units c .. c + 7 of row r (n of them in the picture): a quick score. It settles most of them:
 * clean. For the others, what is known so far is kept for the judge. All of them add to the picture of the damage.
 */
static void look_quickly(bk_state *s, bk_part *p, int r, int c, int n) {
    static const int16_t count[8] = {0, 1, 2, 3, 4, 5, 6, 7};
    const int cell = c / BK_CELL;
    v8 e[BK_GROUPS][BK_ALL], whole = v_all(0), of_luma[2];
    uint16_t *damage = s->damage + block_at(s, 1, r, c);
    int16_t sums[8];
    int g, k;
    for (g = 0; g < 3; g++) { /* what the reading left behind about the units after the next ones */
        const int soon = block_at(s, g, r, g ? c + 3 * BK_AT_ONCE : 2 * (c + 3 * BK_AT_ONCE));
        ask((const uint8_t *)(s->left_right[g] + soon));
        ask((const uint8_t *)(s->top_bottom[g] + soon + s->pitch[g]));
        ask((const uint8_t *)(s->activity_past[g] + soon));
    }
    quick_evidence(s, r, c, e);
    for (g = 0; g < BK_GROUPS; g++) {
        const int kind = g >= BK_GROUP_COLOUR, plane = kind ? g - 1 : 0, blocks = kind ? n : clampi(2 * n - 8 * g, 0, 8);
        const int first = block_at(s, plane, r, kind ? c : 2 * c + 8 * g);
        const v8 there = v_load(count) < v_all(blocks); /* all bits set */
        bk_open *o = &p->open[p->opens];
        v8 quick, broken;
        unsigned open;
        to_levels(e[g] + BK_QUICK, o->levels, BK_IN_FILTER);
        quick = quick_score(&bk_filter[kind], (const uint8_t(*)[8])o->levels, BK_IN_FILTER);
        open = v_reach(quick, bk_settled[kind]) & ((1u << blocks) - 1);
#ifdef BK_LOG
        v_store(o->quick, quick);
        o->settled = (uint8_t)~open;
        open = (1u << blocks) - 1;
#endif
        /* 0 .. 256: how broken it looks. 256 means a score of 2.0 or more */
        broken = v_min(v_max(quick + v_all(128), v_all(0)), v_all(256)) & there;
        if (r % BK_SUM_ROWS == 0) {
            /* eight blocks of luma are one cell, of a colour two (the second may lie beyond the picture: its weights are 0) */
            bk_cell *to = p->cells[plane] + cell + (kind ? 0 : g);
            add_products(to, kind && cell + 1 < s->cell_cols ? to + 1 : to, (v_all(256) - broken) & there, v_load(s->level[plane] + first),
                         e[g][BK_E_UNLIKE], v_load(s->rough[plane] + first), blocks);
        }
        if (kind)
            whole = whole + broken;
        else
            of_luma[g] = broken;
        if (open) {
            v_store(o->damage, broken);
            o->row = (int16_t)r;
            o->col = (int16_t)c;
            o->group = (uint8_t)g;
            o->open = (uint8_t)open;
            p->opens++;
        }
    }
    whole = whole + v_pairs(of_luma[0], of_luma[1]);
    v_store(sums, whole);
    for (k = 0; k < n; k++) {
        damage[k] = (uint16_t)sums[k];
        p->damage += (uint32_t)sums[k];
    }
}

/* The sums of the row of cells a part is at, once it is through with it: four each. */
static void add_up_cells(bk_state *s, bk_part *p, int row) {
    int k, i, n;
    for (k = 0; k < 3; k++) {
        bk_total *to = s->totals[k] + (row + (p != &s->part[0])) * s->cell_cols;
        for (i = 0; i < s->cell_cols; i++) {
#ifdef BK_NEON
            int32x2_t of[4];
            for (n = 0; n < 4; n++) {
                const int32x4_t four = vld1q_s32(p->cells[k][i].sum[n]);
                of[n] = vadd_s32(vget_low_s32(four), vget_high_s32(four));
            }
            vst1q_s32(to[i].sum, vcombine_s32(vpadd_s32(of[0], of[1]), vpadd_s32(of[2], of[3])));
#else
            for (n = 0; n < 4; n++) {
                const int32_t *four = p->cells[k][i].sum[n];
                to[i].sum[n] = four[0] + four[1] + four[2] + four[3];
            }
#endif
        }
        memset(p->cells[k], 0, (size_t)s->cell_cols * sizeof(bk_cell));
    }
}

/* That for band r. */
static void quick_band(bk_state *s, bk_part *p, int r) {
    int k, i, c;
    for (k = 0; k < 3; k++) {
        const int wide = k ? s->cols : s->blocks;
        int16_t *to = s->score[k] + block_at(s, k, r, 0);
        for (i = 0; i < wide; i++)
            to[i] = -BK_CERTAIN;
    }
    for (c = 0; c < s->cols; c += BK_AT_ONCE)
        look_quickly(s, p, r, c, mini(s->cols - c, BK_AT_ONCE));
    repeat_sides(s, s->damage, 1, r);
    if (r == p->hi - 1 || r % BK_CELL == BK_CELL - 1)
        add_up_cells(s, p, r / BK_CELL);
}

/* A step: how every unit differs from the past, and the first opinion about it. */
static void first_part(bk_state *s, bk_part *p) {
    int mr, r, k;
    p->opens = 0;
    p->damage = 0;
    for (k = 0; k < 3; k++)
        memset(p->cells[k], 0, (size_t)s->cell_cols * sizeof(bk_cell));
    for (mr = p->mb_lo; mr < p->mb_hi; mr++) {
        BK_PART_TIMED(p, 16, "f.match", match_row(s, p, mr));
        for (r = 2 * mr; r < mini(2 * mr + 2, s->rows); r++)
            BK_PART_TIMED(p, 17, "f.quick", quick_band(s, p, r));
    }
}

/* What is usual around each cell, and how broken the frame looks as a whole. */
static void survey(bk_state *s) {
    typedef int32_t bk_four __attribute__((vector_size(16)));
    const uint32_t damage = s->part[0].damage + s->part[1].damage;
    int k, i, j, n;
    for (k = 0; k < 3; k++) {
        bk_total *cells = s->totals[k];
        const int seam = s->part[1].lo / BK_CELL;
        if (s->part[1].lo < s->part[1].hi) { /* close the gap between the parts */
            if (s->part[1].lo % BK_CELL) {
                for (i = 0; i < s->cell_cols; i++)
                    for (n = 0; n < 4; n++)
                        cells[(seam + 1) * s->cell_cols + i].sum[n] += cells[seam * s->cell_cols + i].sum[n];
            }
            memmove(cells + seam * s->cell_cols, cells + (seam + 1) * s->cell_cols, (size_t)(s->cell_rows - seam) * s->cell_cols * sizeof *cells);
        }
        for (i = 0; i < s->cell_rows; i++) {
            const int y0 = maxi(i - 1, 0), y1 = mini(i + 2, s->cell_rows), rows = (mini(y1 * BK_CELL, s->rows) + BK_SUM_ROWS - 1) / BK_SUM_ROWS - y0 * BK_CELL / BK_SUM_ROWS;
            bk_four before = {0, 0, 0, 0}, here = before;
            for (j = 0; j <= s->cell_cols; j++) { /* column by column, each one the sum of up to three cells */
                bk_four next = {0, 0, 0, 0}, one, sum;
                bk_usual *u = s->usual[k] + i * s->cell_cols + j - 1;
                float share;
                int most;
                if (j < s->cell_cols)
                    for (n = y0; n < y1; n++) {
                        memcpy(&one, cells[n * s->cell_cols + j].sum, sizeof one);
                        next += one;
                    }
                sum = before + here + next;
                before = here;
                here = next;
                if (!j)
                    continue;
                most = rows * (mini(mini(j + 1, s->cell_cols) * BK_CELL, s->cols) - maxi(j - 2, 0) * BK_CELL) * (k ? 256 : 512);
                share = 1 / (float)(sum[0] + 64);
                u->level = (int16_t)((float)sum[1] * share);
                u->unlike = (int16_t)level_of((int)((float)sum[2] * share));
                u->rough = (int16_t)level_of((int)((float)sum[3] * share));
                u->damage = (int16_t)((float)(most - sum[0]) * (BK_LEVELS - 1) / (float)most);
            }
        }
    }
    s->frame_damage = level_of((int)((double)damage * 64 / (s->rows * s->cols)));
    repeat_ends(s, s->damage, 1);
    for (k = 0; k < 3; k++) {
        repeat_ends(s, s->apart[k], k);
        repeat_ends(s, s->rough[k], k);
        repeat_ends(s, s->level[k], k);
    }
}

static const int16_t bk_last_four[8] = {0, 0, 0, 0, -1, -1, -1, -1};

/* The evidence of that, for one group of blocks, as levels. */
static void wide_evidence(const bk_state *s, const bk_open *o, uint8_t (*to)[8]) {
    const int g = o->group, plane = g < BK_GROUP_COLOUR ? 0 : g - 1, r = o->row, c = o->col;
    const uint16_t *damage = s->damage + block_at(s, 1, r, c);
    const int cell = (r / BK_CELL) * s->cell_cols + c / BK_CELL + (g == BK_LUMA_2);
    const bk_usual *u = s->usual[plane] + mini(cell, (r / BK_CELL + 1) * s->cell_cols - 1);
    const bk_usual *u2 = plane && c / BK_CELL + 1 < s->cell_cols ? u + 1 : u; /* of the last four */
    const v8 last = v_load(bk_last_four);
    const v8 level = v_load(s->level[plane] + block_at(s, plane, r, plane ? c : 2 * c + 8 * g));
    const v8 apart = v_apart(level, (v_all(u->level) & ~last) | (v_all(u2->level) & last));
    v8 near = v_load(damage - 1) + v_load(damage + 1), unit = v_load(damage);
    near = near + near + v_load(damage - s->pitch[1]) + v_load(damage + s->pitch[1]);
    if (!plane) {
        near = v_twice(near, g);
        unit = v_twice(unit, g);
    }
    to_levels(&apart, to + BK_E_WIDE_LEVEL - BK_OWN, 1);
    memset(to[BK_E_WIDE_UNLIKE - BK_OWN], u->unlike, 4);
    memset(to[BK_E_WIDE_UNLIKE - BK_OWN] + 4, u2->unlike, 4);
    memset(to[BK_E_WIDE_ROUGH - BK_OWN], u->rough, 4);
    memset(to[BK_E_WIDE_ROUGH - BK_OWN] + 4, u2->rough, 4);
    memset(to[BK_E_WIDE_DAMAGE - BK_OWN], u->damage, 4);
    memset(to[BK_E_WIDE_DAMAGE - BK_OWN] + 4, u2->damage, 4);
    memset(to[BK_E_FRAME_DAMAGE - BK_OWN], s->frame_damage, 8);
    v_store_bytes(to[BK_E_UNIT_DAMAGE - BK_OWN], v_shift_right((unit - v_load(o->damage)) * v_all(5), 5)); /* 0 .. 120 */
    v_store_bytes(to[BK_E_NEAR_DAMAGE - BK_OWN], v_shift_right(near * v_all(5), 8));                          /* the same */
}

/*
 * Score what is open. Knowing the surroundings, another quick score settles most of it: clean, or broken beyond doubt.
 * What is left keeps that score too, for the case that there is no time for more, and is counted by how close it is.
 */
static void sift(bk_state *s, bk_part *p, bk_open *o) {
    const int g = o->group, kind = g >= BK_GROUP_COLOUR, plane = kind ? g - 1 : 0;
    int16_t *score = s->score[plane] + block_at(s, plane, o->row, kind ? o->col : 2 * o->col + 8 * g), scores[8];
    uint8_t around[BK_ALL - BK_OWN][8];
    unsigned clean, sure, left, bad;
    v8 wide;
#ifdef BK_LOG
    int i;
#endif
    wide_evidence(s, o, around);
    wide = wide_score(&bk_wide[kind], (const uint8_t(*)[8])o->levels, (const uint8_t(*)[8])around);
    v_store(scores, wide);
    clean = ~v_reach(wide, bk_settled_wide[kind]);
    sure = v_reach(wide, bk_sure[kind]) & o->open;
    left = o->open & ~(clean | sure);
    bad = v_reach(wide, 1) & o->open;
    for (; bad; bad &= bad - 1) { /* each unit once, however many of its blocks it is */
        uint8_t *seen = s->broken + o->row * s->cols + o->col + (kind ? __builtin_ctz(bad) : 4 * g + __builtin_ctz(bad) / 2);
        p->looks_broken += !*seen;
        *seen = 1; /* (plan_repairs writes all of it anew) */
    }
#ifdef BK_LOG
    o->sifted = (uint8_t)(clean | sure);
    for (i = 0; i < 8; i++)
        if (o->open >> i & 1)
            score[i] = (int16_t)(o->settled >> i & 1 ? -BK_CERTAIN : sure >> i & 1 ? BK_CERTAIN : -BK_CERTAIN);
    left &= ~(unsigned)o->settled; /* (the judge looks at all of them) */
#else
    for (; sure; sure &= sure - 1)
        score[__builtin_ctz(sure)] = BK_CERTAIN;
    o->open = (uint8_t)left;
#endif
    for (; left; left &= left - 1) {
        const int k = __builtin_ctz(left), v = scores[k];
        score[k] = (int16_t)clampi(v * (256 / BK_QUICK_ONE), 1 - BK_CERTAIN, BK_CERTAIN - 1);
        p->close[mini(abs(v) / BK_CLOSENESS, BK_CLOSE_STEPS - 1)]++;
    }
}

/* The judge's verdict on what is still open of a group, as far as it is among the closest calls (see judge_part). */
static void judge_open(bk_state *s, bk_part *p, const bk_open *o, int closest) {
    const int r = o->row, c = o->col, g = o->group, kind = g >= BK_GROUP_COLOUR, plane = kind ? g - 1 : 0;
    const int first = block_at(s, plane, r, kind ? c : 2 * c + 8 * g);
    int16_t *score = s->score[plane] + first;
    v8 e[BK_ALL];
    uint8_t levels[BK_ALL][8];
    int8_t in[8][BK_NET_IN];
    unsigned open = o->open;
#ifndef BK_LOG
    if (closest < BK_CERTAIN)
        open &= ~v_reach(v_abs(v_load(score)), closest);
#else
    int k;
    (void)closest;
#endif
    if (!open || !spend(p, __builtin_popcount(open) * BK_WORK_JUDGE))
        return;
    more_evidence(s, r, c, g, e);
    to_levels(e, levels, BK_QUICK);
    memcpy(levels + BK_QUICK, o->levels, sizeof o->levels);
    to_levels(e + BK_QUICK_END, levels + BK_QUICK_END, BK_OWN - BK_QUICK_END);
    wide_evidence(s, o, levels + BK_OWN);
    inputs((const uint8_t(*)[8])levels, BK_ALL, in);
    for (; open; open &= open - 1) {
        const int i = __builtin_ctz(open), verdict = judge(&bk_judge[kind], in[i]);
#ifdef BK_LOG
        if (s->log) {
            const int unit = r * s->cols + c + (kind ? i : 4 * g + i / 2), b = kind ? 1 + plane : i % 2;
            int32_t *to = s->log + (size_t)(unit * BK_PER_UNIT + b) * (BK_ALL + 3);
            for (k = 0; k < BK_ALL; k++)
                to[k] = in[i][k] + BK_LEVELS / 2;
            to[BK_ALL] = o->quick[i] * (256 / BK_QUICK_ONE);
            to[BK_ALL + 1] = verdict;
            to[BK_ALL + 2] = s->age[plane][first + i];
        }
        if ((o->settled | o->sifted) >> i & 1)
            continue;
#endif
        score[i] = (int16_t)verdict;
    }
}

/*
 * Which blocks of units c .. c + n - 1 of a row are to be repaired: a byte for each unit, a bit for each block.
 *
 * A block held too long is let go: a picture that looks healthy but no longer updates is worse than
 * one that looks broken. It then stays under distrust, shown as received, until it has been seen
 * clean; otherwise a long breakup would be frozen again the moment it was let go. The same goes
 * for a block that was not repaired in time. Returns whether there are any.
 */
static int to_repair(bk_state *s, int r, int c, int n, uint8_t *to) {
    uint8_t *distrust = s->distrust + r * s->cols + c;
    const int longest = maxi(s->max_hold + 1 - s->distance, 1); /* after a gap it would be held for all of that at once */
    uint64_t any = 0;
    int k, b;
#ifdef BK_NEON
    if (n == BK_AT_ONCE) { /* (where a row ends, distrust goes on with the next one, which may be the other part's) */
        const int in_luma = block_at(s, 0, r, 2 * c), in_colour = block_at(s, 1, r, c);
        const int16x8x2_t luma = vld2q_s16(s->score[0] + in_luma);
        const uint8x8x2_t held = vld2_u8(s->age[0] + in_luma);
        const int16x8_t none = vdupq_n_s16(0);
        const uint8x8_t most = vdup_n_u8((uint8_t)longest);
        uint8x8_t broken, too_long, trust;
#define BK_BIT(mask, b) vand_u8(mask, vdup_n_u8(1 << (b)))
        broken = vorr_u8(vorr_u8(BK_BIT(vmovn_u16(vcgtq_s16(luma.val[0], none)), BK_LEFT), BK_BIT(vmovn_u16(vcgtq_s16(luma.val[1], none)), BK_RIGHT)),
                         vorr_u8(BK_BIT(vmovn_u16(vcgtq_s16(vld1q_s16(s->score[1] + in_colour), none)), BK_COLOUR),
                                 BK_BIT(vmovn_u16(vcgtq_s16(vld1q_s16(s->score[2] + in_colour), none)), BK_COLOUR_2)));
        too_long = vorr_u8(vorr_u8(BK_BIT(vcge_u8(held.val[0], most), BK_LEFT), BK_BIT(vcge_u8(held.val[1], most), BK_RIGHT)),
                           vorr_u8(BK_BIT(vcge_u8(vld1_u8(s->age[1] + in_colour), most), BK_COLOUR), BK_BIT(vcge_u8(vld1_u8(s->age[2] + in_colour), most), BK_COLOUR_2)));
#undef BK_BIT
        trust = vand_u8(broken, vorr_u8(vld1_u8(distrust), too_long));
        vst1_u8(distrust, trust);
        vst1_u8(to, vbic_u8(broken, trust));
        memcpy(&any, to, 8);
        return any != 0;
    }
#endif
    for (k = 0; k < n; k++) {
        int broken = 0, too_long = 0;
        for (b = 0; b < BK_PER_UNIT; b++) {
            broken |= (s->score[plane_of(b)][place(s, r, c + k, b)] > 0) << b;
            too_long |= (s->age[plane_of(b)][place(s, r, c + k, b)] >= longest) << b;
        }
        distrust[k] = (uint8_t)(broken & (distrust[k] | too_long));
        to[k] = (uint8_t)(broken & ~distrust[k]);
    }
    for (; k < BK_AT_ONCE; k++)
        to[k] = 0;
    memcpy(&any, to, sizeof any);
    return any != 0;
}

/* How long each block of a row has been held now. */
static void grow_older(bk_state *s, int r, const uint8_t *repaired, int any) {
    int k, c, b;
    if (any)
        for (c = 0; c < s->cols; c++)
            for (b = 0; repaired[c] && b < BK_PER_UNIT; b++)
                if (repaired[c] >> b & 1)
                    s->age[plane_of(b)][place(s, r, c, b)] = (uint8_t)mini(s->age[plane_of(b)][place(s, r, c, b)] + s->distance, BK_LONGEST_HOLD + 1);
    for (k = 0; k < 3; k++) {
        const int wide = k ? s->cols : s->blocks;
        uint8_t *age = s->age[k] + block_at(s, k, r, 0);
        if (!any)
            memset(age, 0, (size_t)wide);
        else
            for (c = 0; c < wide; c++) {
                const int bit = k ? repaired[c] >> (k + 1) & 1 : repaired[c / 2] >> (c & 1) & 1;
                age[c] = bit ? age[c] : 0;
            }
    }
}

/* Have the memory bring the small pixels of eight units, now and where the past most likely has them. */
static void ask_for_small_units(const bk_state *s, int r, int c) {
    int dx, dy, k;
    const uint8_t *now = s->small + (size_t)(r * 4) * s->hw + c * 8, *past;
    scene_motion(s, r, c, &dx, &dy);
    past = s->small_past + (size_t)clampi(r * 4 + dy, 0, s->hh - 4) * s->hw + clampi(c * 8 + dx, 0, s->hw - 8);
    for (k = 0; k < 4; k++) {
        ask(now + k * s->hw);
        ask(past + k * s->hw);
    }
    now = s->small_colour + (size_t)(r * 2) * s->hw + c * 8;
    past = s->small_past_colour + (size_t)(clampi(r * 4 + dy, 0, s->hh - 4) / 2) * s->hw + clampi(c * 8 + dx, 0, s->hw - 8);
    for (k = 0; k < 2; k++) {
        ask(now + k * s->hw);
        ask(past + k * s->hw);
    }
}

/*
 * What repairing a unit is worth: how far its broken blocks are from the older content, in grey levels, added up. What
 * nobody would see is worth nothing, and nothing counts for more than BK_PLAIN.
 */
static int worth(const bk_state *s, int r, int c, int broken) {
    int b, sum = 0;
    for (b = 0; b < BK_PER_UNIT; b++)
        if (broken >> b & 1) {
            const int plane = plane_of(b), apart = s->apart[plane][place(s, r, c, b)] >> (plane ? 3 : 4);
            sum += apart < BK_UNSEEN ? 0 : mini(apart, BK_PLAIN);
        }
    return sum;
}

/*
 * What is to be repaired in row r (to s->broken), and how many units are worth how much (to p->worth).
 */
static void plan_repairs(bk_state *s, bk_part *p, int r) {
    uint8_t *row = s->broken + r * s->cols, units[BK_AT_ONCE];
    int c, k;
    for (c = 0; c < s->cols; c += BK_AT_ONCE) {
        const int n = mini(s->cols - c, BK_AT_ONCE);
        const int some = to_repair(s, r, c, n, units);
        for (k = 0; some && k < n; k++)
            if (units[k]) {
                const int value = worth(s, r, c + k, units[k]);
                if (value)
                    p->worth[value * BK_WORTH_STEPS / (BK_PER_UNIT * BK_PLAIN + 1)]++;
                else
                    units[k] = 0;
            }
        memcpy(row + c, units, (size_t)n);
    }
}

/* Repair row r: every unit worth at least the step `least`, and `more` of those worth one step less. */
static void repair_band(bk_state *s, bk_part *p, int r, int least, int *more) {
    uint8_t row[BK_MOST_UNITS];
    bk_repair jobs[BK_SOON];
    uint32_t any = 0; /* a bit for every eight units */
    int c, count = 0;
    memcpy(row, s->broken + r * s->cols, (size_t)s->cols);
    for (c = 0; c < s->cols; c++) {
        if (!row[c])
            continue;
        if (least > 0) {
            const int value = worth(s, r, c, row[c]) * BK_WORTH_STEPS / (BK_PER_UNIT * BK_PLAIN + 1);
            if (value < least - 1 || (value == least - 1 && --*more < 0)) {
                s->distrust[r * s->cols + c] |= row[c]; /* the next frame's past is broken there */
                row[c] = 0;
                continue;
            }
        }
        any |= 1u << (c / BK_AT_ONCE);
        p->flagged++;
    }
    for (c = 0; c < s->cols; c += BK_AT_ONCE)
        if (any >> (c / BK_AT_ONCE) & 1)
            ask_for_small_units(s, r, c);
    for (c = 0; any && c < s->cols; c++) {
        bk_repair *j = &jobs[count % BK_SOON];
        int x, y;
        if (!row[c])
            continue;
        if (count >= BK_SOON)
            carry_out(s, j);
        bk_unit_area(s, r, c, &x, &y, &j->w, &j->h);
        j->r = r;
        j->c = c;
        j->blocks = row[c];
        j->split = split_at(s, c);
        j->left = j->split + split_is_shared(s, c);
        j->to = content_now(s, r, c, x, y);
        j->from = content_older(s, p, r, c, j->blocks, x, y, j->w, j->h);
        ask_for(j);
        count++;
    }
    for (c = maxi(count - BK_SOON, 0); c < count; c++) {
        carry_out(s, &jobs[c % BK_SOON]);
    }
    memcpy(s->broken + r * s->cols, row, (size_t)s->cols);
    grow_older(s, r, row, any != 0);
}

/* ---- the frame ------------------------------------------------------------------------------ */

/* The first step of a part (run_step): reading the frame. */
/* cppcheck-suppress constParameterCallback ; the steps of run_step have one type */
static void read_part(bk_state *s, bk_part *p) {
    int r;
    for (r = p->lo; r < p->hi; r++)
        read_band(s, p, r);
}

/*
 * The verdicts. The judge takes the closest calls, as many as there is time for beside the repairs; for the others the
 * quick score decides. (Usually there is time for all.)
 */
static void judge_part(bk_state *s, bk_part *p) {
    int k, left, closest;
    p->looks_broken = 0;
    memset(p->close, 0, sizeof p->close);
    for (k = 0; k < p->opens; k++) {
        ask((const uint8_t *)&p->open[mini(k + 4, p->opens)]);
        ask((const uint8_t *)&p->open[mini(k + 4, p->opens)] + 64);
        sift(s, p, &p->open[k]);
    }
    left = (p->work_left - p->looks_broken * BK_WORK_REPAIR) / BK_WORK_JUDGE;
    for (k = 0; k < BK_CLOSE_STEPS && p->close[k] <= left; k++)
        left -= p->close[k];
    p->limited |= k < BK_CLOSE_STEPS;
    closest = k < BK_CLOSE_STEPS ? k * BK_CLOSENESS * (256 / BK_QUICK_ONE) : BK_CERTAIN;
    for (k = 0; k < p->opens && closest; k++) {
        ask((const uint8_t *)&p->open[mini(k + 4, p->opens)]);
        judge_open(s, p, &p->open[k], closest);
    }
}

/* Repair what the judge found, the units first that are worth it most, as far as there is time. Only when every verdict
 * is in: the evidence is about the frame as it was received. */
static void repair_part(bk_state *s, bk_part *p) {
    int r, k, left = p->work_left / BK_WORK_REPAIR, count = 0;
    memset(p->worth, 0, sizeof p->worth);
    for (r = p->lo; r < p->hi; r++)
        plan_repairs(s, p, r);
    for (k = BK_WORTH_STEPS; k > 0 && count + p->worth[k - 1] <= left; k--)
        count += p->worth[k - 1];
    p->limited |= k > 0;
    left -= count;
    for (r = p->lo; r < p->hi; r++)
        repair_band(s, p, r, k, &left);
    spend(p, p->flagged * BK_WORK_REPAIR);
}

#ifdef BK_THREADS
static void *worker_main(void *arg) {
    bk_state *s = (bk_state *)arg;
    pthread_mutex_lock(&s->lock);
    for (;;) {
        while (!s->job && !s->quit)
            pthread_cond_wait(&s->wake, &s->lock);
        if (s->quit)
            break;
        s->job = 0;
        pthread_mutex_unlock(&s->lock);
        s->step(s, &s->part[1]);
        pthread_mutex_lock(&s->lock);
        s->finished = 1;
        pthread_cond_signal(&s->done);
    }
    pthread_mutex_unlock(&s->lock);
    return NULL;
}
#endif

/* Set the parts up for this frame: which bands, which share of the work limit. */
static void plan_parts(bk_state *s) {
    bk_part *top = &s->part[0], *bottom = &s->part[1], *whole = &s->whole;
    const int h = s->seam ? s->seam : s->rows;
    top->lo = 0;
    top->hi = h;
    top->mb_lo = 0;
    top->mb_hi = s->seam ? h / 2 : s->mb_rows;
    bottom->lo = h;
    bottom->hi = s->rows;
    bottom->mb_lo = top->mb_hi;
    bottom->mb_hi = s->mb_rows;
    whole->mb_lo = 0;
    whole->mb_hi = s->mb_rows;
    top->work = bottom->work = whole->work = 0;
    top->limited = bottom->limited = whole->limited = 0;
    top->flagged = bottom->flagged = whole->flagged = 0;
    top->work_left = s->work_limit * h / s->rows;
    bottom->work_left = s->work_limit * (s->rows - h) / s->rows;
    top->timed = 1;
    bottom->timed = s->threads < 2;
    whole->timed = 1;
}

static void swap_pictures(uint8_t **a, uint8_t **b) {
    uint8_t *was = *a;
    *a = *b;
    *b = was;
}

static void swap_numbers(uint16_t **a, uint16_t **b) {
    uint16_t *was = *a;
    *a = *b;
    *b = was;
}

/* The median of what following the motion leaves in the macroblocks, in steps. */
static int typical_residual(const bk_state *s) {
    enum { STEP = 16, STEPS = BK_GOOD_ENOUGH_TO / STEP };
    const int mbs = s->mb_rows * s->mb_cols;
    int count[STEPS + 1] = {0}, i, sum = 0;
    for (i = 0; i < mbs; i++)
        count[mini(s->residual[i] / STEP, STEPS)]++;
    for (i = 0; i < STEPS && 2 * (sum += count[i]) < mbs; i++)
        ;
    return maxi(i * STEP, BK_GOOD_ENOUGH_FROM);
}

/* After the whole frame: add up what the parts did, and make this frame the past of the next. Returns how many units
 * were repaired. */
static int finish(bk_state *s) {
    int k;
    s->good_enough = typical_residual(s);
    s->work = s->part[0].work + s->part[1].work;
    s->limited = s->part[0].limited | s->part[1].limited;
    for (k = 0; k < 3; k++)
        swap_numbers(&s->activity[k], &s->activity_past[k]);
    return s->part[0].flagged + s->part[1].flagged;
}

/* ---- public -------------------------------------------------------------------------------- */

typedef struct {
    uint8_t *base; /* NULL: only counting */
    size_t used;
} arena;

/* The next `bytes` of it, from a 16-byte boundary. */
static void *carve(arena *a, size_t bytes) {
    size_t at = (a->used + 15) & ~(size_t)15;
    a->used = at + bytes;
    return a->base ? a->base + at : NULL;
}

/* How many numbers each table of a plane has: see block_at(). The last row may be read a little beyond its end. */
static size_t table_size(const bk_state *s, int plane) { return (size_t)(s->rows + 2) * s->pitch[plane] + BK_LEAD; }

/* Hand out the state's memory from `base`, which is on a 16-byte boundary, or with NULL only count it. Returns the size. */
static size_t lay_out(bk_state *s, uint8_t *base) {
    const size_t small = (size_t)s->hw * s->hh, units = (size_t)s->rows * s->cols, mbs = (size_t)s->mb_rows * s->mb_cols;
    arena a = {base, 0};
    int i;
    for (i = 0; i < 2; i++) { /* the buffers first: small, and used all the time */
        s->part[i].luma_buffer = carve(&a, (size_t)(BK_BLOCK + 2) * s->lw);
        s->part[i].colour_buffer = carve(&a, (size_t)(BK_BLOCK / 2 + 2) * s->lw);
    }
    s->small = carve(&a, small);
    s->small_colour = carve(&a, small / 2);
    s->small_past = carve(&a, small);
    s->small_past_colour = carve(&a, small / 2);
    s->motion_x = carve(&a, mbs);
    s->motion_y = carve(&a, mbs);
    s->motion_frame = carve(&a, mbs * sizeof(uint32_t));
    s->residual = carve(&a, mbs * sizeof(uint16_t));
    s->source_x = carve(&a, mbs);
    s->source_y = carve(&a, mbs);
    s->source_frame = carve(&a, mbs * sizeof(uint32_t));
    for (i = 0; i < 3; i++) { /* the rows of top_bottom at the picture's edges stay 0 */
        const size_t blocks = table_size(s, i);
        s->left_right[i] = carve(&a, blocks * sizeof(uint16_t));
        s->top_bottom[i] = carve(&a, blocks * sizeof(uint16_t));
        s->activity[i] = carve(&a, blocks * sizeof(uint16_t));
        s->activity_past[i] = carve(&a, blocks * sizeof(uint16_t));
        s->age[i] = carve(&a, blocks);
        s->score[i] = carve(&a, blocks * sizeof(int16_t));
        s->apart[i] = carve(&a, blocks * sizeof(int16_t));
        s->rough[i] = carve(&a, blocks * sizeof(int16_t));
        s->level[i] = carve(&a, blocks * sizeof(int16_t));
    }
    for (i = 0; i < 3; i++) {
        const size_t cells = (size_t)s->cell_rows * s->cell_cols;
        s->usual[i] = carve(&a, cells * sizeof(bk_usual));
        s->part[0].cells[i] = carve(&a, (size_t)s->cell_cols * sizeof(bk_cell));
        s->part[1].cells[i] = carve(&a, (size_t)s->cell_cols * sizeof(bk_cell));
        s->totals[i] = carve(&a, (cells + s->cell_cols) * sizeof(bk_total));
    }
    s->damage = carve(&a, table_size(s, 1) * sizeof(uint16_t));
    for (i = 0; i < 2; i++) { /* either part may be all of the picture, if that is too small to split */
        const int bands = s->seam ? (i ? s->rows - s->seam : s->seam) : i ? 0 : s->rows;
        s->part[i].open = carve(&a, ((size_t)bands * ((s->cols + BK_AT_ONCE - 1) / BK_AT_ONCE) * BK_GROUPS + 1) * sizeof(bk_open));
    }
    s->scene_dx = carve(&a, units);
    s->scene_dy = carve(&a, units);
    s->broken = carve(&a, units);
    s->received = carve(&a, units * sizeof(uint32_t));
    s->distrust = carve(&a, units);
    s->left_broken = carve(&a, units);
    return a.used;
}

/* The system may give a page its memory only when it is first written to. Do that now: the pages
 * for damaged blocks would otherwise all be asked for in the first badly damaged frame. */
static void claim(uint8_t *memory, size_t size) {
    volatile uint8_t *page = memory; /* (volatile: writing a 0 over a 0 must not be left out) */
    size_t at;
    for (at = 0; at < size; at += 4096)
        page[at] = 0;
}

/* The size as sent, 0 if the one shown cannot come from it. */
static int sent(int size, bk_stretch stretch) {
    if (stretch == BK_AS_SENT)
        return size;
    return size % 4 ? 0 : size / 4 * 3;
}

bk_state *bk_create(int width, int height, bk_stretch across, bk_stretch down) {
    bk_state *s;
    size_t size;
    int lw, lh;

    if (width < 2 * BK_MB || height < 2 * BK_MB || width > BK_MAX_SIZE || height > BK_MAX_SIZE || width % 2 || height % 2 ||
        (across != BK_AS_SENT && across != BK_4_FOR_3) || (down != BK_AS_SENT && down != BK_4_FOR_3))
        return NULL;
    lw = sent(width, across);
    lh = sent(height, down);
    if (lw < 6 * BK_MB || lw % BK_MB || lh < 2 * BK_MB)
        return NULL;
    s = (bk_state *)calloc(1, sizeof *s);
    if (!s)
        return NULL;
    s->width = width;
    s->height = height;
    s->across = across;
    s->down = down;
    s->lw = lw;
    s->rows = lh / BK_BLOCK;
    s->cols = lw / BK_MB;
    s->blocks = 2 * s->cols;
    s->pitch[1] = s->pitch[2] = (s->cols + BK_AT_ONCE - 1) / BK_AT_ONCE * BK_AT_ONCE + BK_LEAD;
    s->pitch[0] = 2 * (s->pitch[1] - BK_LEAD) + BK_LEAD;
    s->hw = lw / 2;
    s->hh = s->rows * (BK_BLOCK / 2);
    s->mb_rows = (s->rows + 1) / 2;
    s->mb_cols = s->cols;
    s->cell_rows = (s->rows + BK_CELL - 1) / BK_CELL;
    s->cell_cols = (s->cols + BK_CELL - 1) / BK_CELL;
    s->max_hold = BK_DEFAULT_MAX_HOLD;
    s->good_enough = BK_GOOD_ENOUGH_FROM;
    s->frame = BK_HINT_FRAMES + 1;
    s->steps = s->distance = s->last_distance = 1;
    s->threads = 1;
    bk_set_work_limit(s, 0);
    /* The seam: a whole number of macroblock rows, and where rows are stretched also of their groups, so
     * that no row of the picture shown belongs to both parts. */
    if (s->rows >= BK_SMALLEST_SPLIT)
        s->seam = down == BK_4_FOR_3 ? (s->rows + 6) / 12 * 6 : (s->rows + 3) / 4 * 2;

    size = lay_out(s, NULL);
    s->memory = calloc(1, size + 15); /* (on 32-bit systems it may begin on an 8-byte boundary) */
    if (!s->memory) {
        free(s);
        return NULL;
    }
    claim(s->memory, size);
    lay_out(s, (uint8_t *)s->memory + (-(uintptr_t)s->memory & 15));
    return s;
}

void bk_destroy(bk_state *s) {
    if (!s)
        return;
#ifdef BK_THREADS
    if (s->started) {
        pthread_mutex_lock(&s->lock);
        s->quit = 1;
        pthread_cond_signal(&s->wake);
        pthread_mutex_unlock(&s->lock);
        pthread_join(s->worker, NULL);
        pthread_cond_destroy(&s->wake);
        pthread_cond_destroy(&s->done);
        pthread_mutex_destroy(&s->lock);
    }
#endif
    free(s->memory);
    free(s);
}

void bk_reset(bk_state *s) {
    const size_t units = (size_t)s->rows * s->cols;
    int i;
    s->good_enough = BK_GOOD_ENOUGH_FROM;
    s->frame += BK_HINT_FRAMES + 1; /* the motion of earlier frames is no longer worth trying */
    memset(&s->scene_x, 0, sizeof s->scene_x);
    memset(&s->scene_y, 0, sizeof s->scene_y);
    s->scene_moves = 0;
    s->work = s->limited = 0;
    s->past_valid = 0;
    s->twice = s->again = 0;
    for (i = 0; i < 3; i++)
        memset(s->age[i], 0, table_size(s, i));
    memset(s->broken, 0, units);
    memset(s->distrust, 0, units);
}

void bk_let_go(bk_state *s) { s->steps = mini(s->steps + 1, BK_MANY_STEPS); }

void bk_set_max_hold(bk_state *s, int frames) { s->max_hold = clampi(frames, 1, BK_LONGEST_HOLD); }

#ifdef BK_THREADS
/* The library needs little stack: no recursion, no large arrays, no printing. The size is given all
 * the same, as the C library's default differs (musl: 80 KB, less in older versions). */
#ifndef BK_THREAD_STACK
#define BK_THREAD_STACK (128 * 1024)
#endif

static int create_worker(bk_state *s) {
    pthread_attr_t attr;
#ifndef _WIN32
    sigset_t all, before;
#endif
    int err = pthread_attr_init(&attr);
    if (err)
        return err;
    err = pthread_attr_setstacksize(&attr, BK_THREAD_STACK);
    if (!err) {
#ifndef _WIN32 /* it inherits this: the application's signals are not for the library's thread */
        sigfillset(&all);
        pthread_sigmask(SIG_SETMASK, &all, &before);
#endif
        err = pthread_create(&s->worker, &attr, worker_main, s);
#ifndef _WIN32
        pthread_sigmask(SIG_SETMASK, &before, NULL);
#endif
    }
    pthread_attr_destroy(&attr);
    return err;
}

/* The second thread and what it is woken with. Returns 0, or an error number with nothing left
 * behind, so that a later call may try again. */
static int start_worker(bk_state *s) {
    int err = pthread_mutex_init(&s->lock, NULL);
    if (err)
        return err;
    err = pthread_cond_init(&s->wake, NULL);
    if (!err) {
        err = pthread_cond_init(&s->done, NULL);
        if (!err) {
            err = create_worker(s);
            if (!err) {
                s->started = 1;
                return 0;
            }
            pthread_cond_destroy(&s->done);
        }
        pthread_cond_destroy(&s->wake);
    }
    pthread_mutex_destroy(&s->lock);
    return err;
}
#endif

int bk_set_threads(bk_state *s, int threads) {
    s->threads = 1;
    if (threads <= 1)
        return 0;
#ifdef BK_THREADS
    /* (no seam: the picture is too small for two halves) */
    if (s->seam && (s->started || !start_worker(s))) {
        s->threads = 2;
        return 0;
    }
#endif
    return 1;
}

/* Every block judged and every unit repaired. */
int bk_most_work(const bk_state *s) { return s->rows * s->cols * (BK_PER_UNIT * BK_WORK_JUDGE + BK_WORK_REPAIR); }

void bk_set_work_limit(bk_state *s, int units) {
    const int plenty = 2 * bk_most_work(s); /* so that rounding leaves neither part short */
    s->work_limit = units > 0 ? mini(units, plenty) : plenty;
}

int bk_rows(const bk_state *s) { return s->rows; }
int bk_cols(const bk_state *s) { return s->cols; }
int bk_last_work(const bk_state *s) { return s->work; }
int bk_last_limited(const bk_state *s) { return s->limited; }
int bk_last_again(const bk_state *s) { return s->again; }
int bk_comes_twice(const bk_state *s) { return s->twice; }
#ifdef BK_LOG
int bk_log_size(void) { return BK_ALL + 3; }
void bk_set_log(bk_state *s, int32_t *log) { s->log = log; }
#endif

/* One step with both parts, on two threads or one after the other; back when both are done. */
static void run_step(bk_state *s, void (*step)(bk_state *s, bk_part *p)) {
#ifdef BK_THREADS
    if (s->threads > 1) {
        pthread_mutex_lock(&s->lock);
        s->step = step;
        s->job = 1;
        s->finished = 0;
        pthread_cond_signal(&s->wake);
        pthread_mutex_unlock(&s->lock);
        step(s, &s->part[0]);
        pthread_mutex_lock(&s->lock);
        BK_TIMED(14, "wait", while (!s->finished) pthread_cond_wait(&s->done, &s->lock));
        pthread_mutex_unlock(&s->lock);
        return;
    }
#endif
    step(s, &s->part[0]);
    step(s, &s->part[1]);
}

/* Nothing to compare with: this frame only becomes the past. */
static void take_first_frame(bk_state *s) {
    int k;
    bk_reset(s);
    plan_parts(s);
    run_step(s, read_part);
    for (k = 0; k < 3; k++)
        swap_numbers(&s->activity[k], &s->activity_past[k]);
}

/*
 * In some camera modes the goggles deliver every picture twice, one frame after the other. The second one is as broken as
 * the first: it gets the same repairs, by copying them, which takes a small part of the time that judging it again would.
 *
 * That it is the same picture is found in two steps. Every frame leaves a print: numbers made out of its luma in some
 * places. When two frames in a row have the same, they are compared: one row of pixels in each row of units. Units repaired
 * in the first one have changed since, but left a print of their own (unit_print).
 *
 * No picture comes three times: a third one that looks the same is judged like any new one. So nothing is held for
 * longer than it may be, whatever slips through the comparison.
 */
enum { PRINTED = 64, PRINT_STEP = 4 * PRINTED }; /* so many bytes of every so many in a row */

static void add_to_print(bk_print *print, const uint8_t *from) {
    int k;
#ifdef BK_NEON
    for (k = 0; k < 16; k += 4)
        vst1q_u32(print->lane + k, vmlaq_n_u32(vreinterpretq_u32_u8(vld1q_u8(from + 4 * k)), vld1q_u32(print->lane + k), BK_PRINT_FACTOR));
#else
    for (k = 0; k < 16; k++) {
        uint32_t four;
        memcpy(&four, from + 4 * k, 4);
        print->lane[k] = print->lane[k] * BK_PRINT_FACTOR + four;
    }
#endif
}

static void take_print(bk_state *s) {
    int r, x;
    memset(&s->print, 0, sizeof s->print);
    for (r = 0; r < s->rows; r++) {
        const uint8_t *row = s->luma + luma_row(s, r) * s->ls;
        for (x = r * PRINTED % PRINT_STEP; x + PRINTED <= s->width; x += PRINT_STEP) {
            if (x + PRINT_STEP < s->width)
                ask(row + x + PRINT_STEP);
            add_to_print(&s->print, row + x);
        }
    }
}

/* Do so many bytes differ? (The goggles' C library compares one byte after the other.) */
static int differs(const uint8_t *a, const uint8_t *b, size_t n) {
#ifdef BK_NEON
    for (; n >= 64; n -= 64, a += 64, b += 64) {
        uint8x16_t d;
        uint8x8_t e;
        ask(a + 256);
        ask(b + 256);
        d = veorq_u8(vld1q_u8(a), vld1q_u8(b));
        d = vorrq_u8(d, veorq_u8(vld1q_u8(a + 16), vld1q_u8(b + 16)));
        d = vorrq_u8(d, veorq_u8(vld1q_u8(a + 32), vld1q_u8(b + 32)));
        d = vorrq_u8(d, veorq_u8(vld1q_u8(a + 48), vld1q_u8(b + 48)));
        e = vorr_u8(vget_low_u8(d), vget_high_u8(d));
        if (vget_lane_u64(vreinterpret_u64_u8(e), 0))
            return 1;
    }
#endif
    return memcmp(a, b, n) != 0;
}

/* Is this part of the picture the same as the one before was, as received? */
/* cppcheck-suppress constParameterCallback ; the steps of run_step have one type */
static void compare_part(bk_state *s, bk_part *p) {
    int r, c;
    p->same = 0;
    for (r = p->lo; r < p->hi; r++) {
        const uint8_t *broken = s->broken + (size_t)r * s->cols;
        const uint8_t *luma = s->luma + luma_row(s, r) * s->ls, *past_luma = s->past_luma + luma_row(s, r) * s->pls;
        const uint8_t *colour = s->chroma + colour_row(s, r) * s->cs, *past_colour = s->past_chroma + colour_row(s, r) * s->pcs;
        for (c = 0; c < s->cols; c++) {
            int left, right, top, width, height;
            if (broken[c]) {
                if (unit_print(s, r, c) != s->received[r * s->cols + c])
                    return;
                continue;
            }
            bk_unit_area(s, r, c, &left, &top, &width, &height);
            if (c > 0)
                left += 2; /* the pixels next to a repaired unit may have changed with it */
            while (c + 1 < s->cols && !broken[c + 1])
                c++;
            bk_unit_area(s, r, c, &right, &top, &width, &height);
            right += c + 1 < s->cols ? width - 2 : width;
            if (differs(luma + left, past_luma + left, (size_t)(right - left)) || differs(colour + left, past_colour + left, (size_t)(right - left)))
                return;
        }
    }
    p->same = 1;
}

static int is_again(bk_state *s) {
    if (s->again || s->steps > 1 || memcmp(&s->print, &s->print_past, sizeof s->print) != 0)
        return 0;
    plan_parts(s);
    BK_TIMED(20, "compare", run_step(s, compare_part));
    return s->part[0].same && s->part[1].same;
}

/* n bytes (16 or more) of some rows. They are not in the cache, and the C library of the goggles does not see ahead. */
static void copy_run(uint8_t *to, int to_stride, const uint8_t *from, int from_stride, int n, int rows) {
    for (; rows > 0; rows--, to += to_stride, from += from_stride) {
#ifdef BK_NEON
        int x;
        if (rows > 1) {
            ask(from + from_stride);
            ask(to + to_stride);
        }
        for (x = 0; x < n - 16; x += 16) {
            if (!(x & 48)) {
                ask(from + x + 192);
                ask(to + x + 192);
            }
            vst1q_u8(to + x, vld1q_u8(from + x));
        }
        vst1q_u8(to + n - 16, vld1q_u8(from + n - 16));
#else
        memcpy(to, from, (size_t)n);
#endif
    }
}

/* The repairs of the picture before, which this one is again: all that differs between the two. Luma and colour each only
 * where they were repaired, units side by side in one go. */
/* cppcheck-suppress constParameterCallback ; the steps of run_step have one type */
static void repeat_part(bk_state *s, bk_part *p) {
    static const uint8_t kinds[2] = {1 << BK_LEFT | 1 << BK_RIGHT, 1 << BK_COLOUR | 1 << BK_COLOUR_2};
    int r, c, k;
    for (r = p->lo; r < p->hi; r++) {
        const uint8_t *broken = s->broken + (size_t)r * s->cols;
        for (k = 0; k < 2; k++)
            for (c = 0; c < s->cols; c++) {
                int left, top, width, height, x;
                if (!(broken[c] & kinds[k]))
                    continue;
                bk_unit_area(s, r, c, &left, &top, &width, &height);
                x = left;
                while (c + 1 < s->cols && broken[c + 1] & kinds[k])
                    bk_unit_area(s, r, ++c, &x, &top, &width, &height);
                width += x - left;
                if (k)
                    copy_run(s->chroma + (size_t)(top / 2) * s->cs + left, s->cs, s->past_chroma + (size_t)(top / 2) * s->pcs + left, s->pcs, width, height / 2);
                else
                    copy_run(s->luma + (size_t)top * s->ls + left, s->ls, s->past_luma + (size_t)top * s->pls + left, s->pls, width, height);
            }
    }
}

/*
 * How many pictures ago the past was, for a frame that is a new one. That is how many frames ago, unless pictures come
 * twice: then it depends on which of the two each frame was. Counted from the last repeat, the frames 1 and 2 are the
 * next picture, 3 and 4 the one after that.
 */
static void count_pictures(bk_state *s) {
    int pictures = s->steps;
    if (s->twice) {
        const int before = s->since_again;
        s->since_again = before + s->steps;
        pictures = (s->since_again + 1) / 2 - (before + 1) / 2;
        s->since_again %= BK_MANY_STEPS; /* (an even number: which of the two it was stays known) */
        if (!pictures) { /* this should have been the second one, and is not: they do not come twice (any more) */
            s->twice = 0;
            pictures = s->steps;
        }
    }
    s->distance = clampi(pictures, 1, BK_FURTHEST);
}

/* What the picture before was left with. Before the verdicts on this one change it. */
static void note_left_broken(bk_state *s) {
    const int units = s->rows * s->cols;
    int k, any = 0;
    for (k = 0; k < units; k++)
        any |= s->left_broken[k] = s->distrust[k];
    s->any_left_broken = any;
}

/* Returns the number of units repaired. */
static int judge_frame(bk_state *s) {
    int flagged = 0;
    s->frame++;
    memset(s->broken, 0, (size_t)s->rows * s->cols);
    plan_parts(s);
    if (s->distance != s->last_distance)
        stretch_motion(s);
    BK_TIMED(1, "read", run_step(s, read_part));
    BK_TIMED(0, "scene", estimate_scene(s));
    BK_TIMED(3, "first", run_step(s, first_part));
    BK_TIMED(15, "survey", survey(s));
    BK_TIMED(4, "judge", run_step(s, judge_part));
    note_left_broken(s);
    BK_TIMED(5, "repair", run_step(s, repair_part));
    BK_TIMED(6, "finish", flagged = finish(s));
    return flagged;
}

int bk_process_nv(bk_state *s, uint8_t *luma, int luma_stride, uint8_t *chroma, int chroma_stride,
                  const uint8_t *past_luma, int past_luma_stride, const uint8_t *past_chroma, int past_chroma_stride,
                  uint8_t *flags) {
    const int first = !past_luma || !past_chroma || !s->past_valid;

    if (!luma || !chroma || luma_stride < s->width || chroma_stride < s->width ||
        (!first && (past_luma_stride < s->width || past_chroma_stride < s->width)))
        return -1;
    s->luma = luma;
    s->chroma = chroma;
    s->ls = luma_stride;
    s->cs = chroma_stride;
    s->past_luma = past_luma;
    s->past_chroma = past_chroma;
    s->pls = past_luma_stride;
    s->pcs = past_chroma_stride;
    BK_TIMED(19, "print", take_print(s));
    s->again = !first && is_again(s);
    if (s->again) {
        if (s->repaired)
            BK_TIMED(18, "repeat", run_step(s, repeat_part));
        s->twice = 1;
        s->since_again = 0;
        s->work = s->limited = 0;
    } else {
        s->repaired = 0;
        if (first)
            take_first_frame(s);
        else {
            count_pictures(s);
            s->repaired = judge_frame(s);
        }
        swap_pictures(&s->small, &s->small_past); /* this frame's small picture is the past of the next */
        swap_pictures(&s->small_colour, &s->small_past_colour);
        s->last_distance = first ? 1 : s->distance;
        s->print_past = s->print;
    }
    if (flags)
        memcpy(flags, s->broken, (size_t)s->rows * s->cols);
    s->past_valid = 1;
    s->steps = 1;
    return s->repaired;
}
