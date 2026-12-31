/*
 * Breakup detection and repair for HDZero video, as a streaming C library.
 *
 * It has no dependencies and is meant to sit between a raw video source and an
 * encoder (the goggles' record/WiFi path). Feed frames in order; each one is
 * repaired in place.
 *
 * A frame is 8-bit YUV 4:2:0 with the colour as one plane of interleaved pairs,
 * NV12 or NV21: luma at full size, then height / 2 rows of width / 2 pairs.
 *
 * The link carries the picture in units of 16 x 8 pixels: two blocks of luma and one of each colour,
 * which break mostly independently of each other. What the goggles show and record may be
 * stretched (720p is sent with 960 pixels to a row and shown with 1280), and then a unit is not
 * 16 pixels wide any more. So the caller says how the picture was stretched: with the wrong
 * answer, the library looks for damage in the wrong places and misses most of it. The picture has to
 * begin where the link's does, at its top left corner; if there are black bars beside it, pass only what
 * is between them.
 *
 * The library keeps no copy of the picture, only a small version of it. The caller hands back the
 * previous frame, as this library left it, with each new one: broken blocks are repaired from it.
 * The caller's frame is read once, front to back, and written only where a unit is repaired; the
 * previous frame is only read, and only there.
 *
 * In some camera modes every picture comes twice. The library sees that by itself: the second one gets the repairs of
 * the first, in a small part of the time.
 *
 * Threads: calls for one state must come one after the other, from whichever thread; states
 * do not know of each other. A thread inside bk_process_nv must not be cancelled, and with two
 * threads a state cannot be used in a child process after fork().
 */
#ifndef BREAKUP_H
#define BREAKUP_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct bk_state bk_state;

/* How the picture was stretched, across or down, between the link and here. */
typedef enum {
    BK_AS_SENT = 0,
    BK_4_FOR_3 = 1 /* 4 pixels were made out of 3: 960 sent, 1280 shown */
} bk_stretch;

/* width x height: the picture as shown, both even. As sent, its width must be a multiple of 16, at
 * least 96, and its height at least 32 (rows of units at the bottom that are not whole are left alone).
 * Returns NULL if the size is unsupported or memory runs out. All memory is taken here. */
bk_state *bk_create(int width, int height, bk_stretch across, bk_stretch down);
void bk_destroy(bk_state *state);

/* Forget the past: the next frame is treated as the first, whether a past comes with it or not.
 * Use after frames were skipped. */
void bk_reset(bk_state *state);

/* A frame was lost, or let go: it comes neither to bk_process_nv nor after it as the past. The next one is compared with the last that
 * did, and everything in it has moved further (if pictures come twice, the library works out how many are missing). Call it once for each; after more than a few in a row, bk_reset is better. */
void bk_let_go(bk_state *state);

/* The longest a block may be repaired without a break, in frames (1..250; default 30): it is then shown as received until
 * it has been seen healthy. Set it from the frame rate. */
void bk_set_max_hold(bk_state *state, int frames);

/*
 * Work on two cores: the top and the bottom half of each frame at the same time, the bottom on
 * a thread the library starts (and stops in bk_destroy). The results are the same as with one.
 * Needs a build with BK_THREADS defined (and -pthread). Returns 0 if that is how it will work,
 * nonzero if not (frames too small, no threads in this build, or the thread could not start).
 */
int bk_set_threads(bk_state *state, int threads);

/*
 * Limit the part of the work per frame that grows with the damage: a close look at the blocks that a
 * quick one leaves open, and the repairs. A badly damaged frame costs several times a clean one;
 * this is how a caller with a fixed time per frame keeps that bounded. The closest calls get the
 * close look first, for the others the quick one decides; the most visible damage is repaired
 * first, and what there is no time for is shown as received.
 *
 * Work is counted in units that take about equally long, whatever they are spent on (breakup.c,
 * BK_WORK_JUDGE). A frame never takes more than bk_most_work units, which depends only on its
 * size, and never more than the limit. 0, the default: no limit. A little of the work grows with the damage without being
 * counted (looking further for motion): it is bounded by the size of the picture only.
 */
void bk_set_work_limit(bk_state *state, int units);
int bk_most_work(const bk_state *state);

/* Units per frame, and where one lies in the picture shown (luma pixels, all even). Units next to each other may share a
 * row or column of pixels that was made out of both. */
int bk_rows(const bk_state *state);
int bk_cols(const bk_state *state);
void bk_unit_area(const bk_state *state, int row, int col, int *x, int *y, int *width, int *height);

/* After a frame: how many units of work it took, and whether the limit left anything undone. */
int bk_last_work(const bk_state *state);
int bk_last_limited(const bk_state *state);

/* Did the last frame show the same picture as the one before (it then took no work), and do pictures come twice, as far as is known? */
int bk_last_again(const bk_state *state);
int bk_comes_twice(const bk_state *state);

/*
 * Judge one frame and repair it in place: every block found to be breakup is overwritten with its
 * content in the previous frame, from where the motion around it says that was; but for those that
 * would look the same, those held for too long, and those there was no time for.
 *
 * past_luma / past_chroma: the frame passed in the previous call, as that call left it, and
 * unchanged since. NULL when there is none (the first frame, or after frames were skipped): then
 * nothing is judged, and the frame is only taken as the past for the next one. The same goes
 * for the first call and the first after bk_reset.
 *
 * flags, if not NULL, receives one byte per unit, row by row (bk_rows x bk_cols): 0 = as received,
 * otherwise a bit for each block that was repaired (1, 2: the left and the right luma block; 4, 8:
 * the first and the second colour of the pairs). Returns the number of units with repairs; -1, with
 * nothing done, if a plane of the frame is missing or a stride is shorter than the picture is wide.
 */
int bk_process_nv(bk_state *state,
                  uint8_t *luma, int luma_stride, uint8_t *chroma, int chroma_stride,
                  const uint8_t *past_luma, int past_luma_stride,
                  const uint8_t *past_chroma, int past_chroma_stride,
                  uint8_t *flags);

#ifdef BK_LOG /* research builds: what the library knew about every unit, to train it */
int bk_log_size(void);
void bk_set_log(bk_state *state, int32_t *log);
#endif

#ifdef __cplusplus
}
#endif

#endif
