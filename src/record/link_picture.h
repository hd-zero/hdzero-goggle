/*
 * Where the link's picture is in a captured frame, and how the goggles stretched it: the breakup
 * repair needs to know which pixels came out of one block of the link (breakup.h).
 *
 * How many rows the link sends follows from the camera mode, which the menu program knows. How
 * wide the picture is does not: a 4:3 camera may have black bars beside it. So that is seen from
 * the frames themselves.
 *
 *     captured    rows sent   without bars              with bars, 160 pixels each
 *     1280x720    720         960 x 720, 4/3 across     960 x 720, as sent
 *     1280x720    540         960 x 540, 4/3 both ways  720 x 540, 4/3 both ways
 *     1920x1080   1080        1440 x 1080, 4/3 across   -
 *     another     the same    as sent                   -
 *
 * Measured on recordings: the first and the last without bars, and the second with; the only camera with 540 rows
 * is a 4:3 one (of its rows the link sends 536, all that are whole blocks). The others follow from the same rules.
 */
#ifndef LINK_PICTURE_H
#define LINK_PICTURE_H

#include <stdbool.h>
#include <stdint.h>

#include "breakup.h"

typedef struct {
    int x, width; /* its columns in the frame; it is as high as the frame */
    bk_stretch across, down;
} link_area;

typedef struct {
    int width, height, rows_sent;
    bool bars;   /* there are bars, as far as is known */
    int against; /* frames in a row that say otherwise (not counting those that say nothing) */
    int needed;  /* so many have to, for bars to be believed: more each time they turned out to be none */
} link_picture;

/* For frames of this size. Returns false if it is not known what the link's picture looks like there. */
bool link_picture_init(link_picture *p, int width, int height, int rows_sent);

/* Look at a frame's luma, at a few places only. Returns true if the area is another one from this frame on. */
bool link_picture_look(link_picture *p, const uint8_t *luma, int stride);

link_area link_picture_area(const link_picture *p);

#endif
