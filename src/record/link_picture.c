/* See link_picture.h. */
#include "link_picture.h"

#include <string.h>

#define BAR 160 /* pixels, at 1280 x 720 */

/* Where to look: so many pixels at each of these columns, in every ROW_STEPth row. Not close to where the picture begins:
   its edge bleeds a little into the bars. */
#define SPOT      16
#define ROW_FIRST 24
#define ROW_STEP  48

/* The bars are generated, so they are not only dark but flat. A dark picture has noise. */
#define BAR_BRIGHTEST 24
#define BAR_UNEVEN    2
/* And the picture begins beside them, all at once: in so many of the rows looked at, on both sides, it is that much brighter
   just inside than just outside. (The sides of a dark picture may be black, but it does not begin there.) */
#define EDGE_AWAY  8 /* pixels to either side of it are left out */
#define EDGE_WIDTH 8
#define EDGE_STEP  16
#define EDGE_ROWS  3
/* Bars that are known are believed until something beside the picture is as bright as this. */
#define NO_BAR 40

/* So many frames in a row have to say so. (For bars, frames too dark to see an edge in are left out.) The link never draws into the bars, not even when it breaks up: whatever
   is there is the picture. */
#define FRAMES_FOR_PICTURE   3
#define FRAMES_FOR_BARS      8 /* the first time; then FRAMES_FOR_BARS_GROW times as many each time, up to the most */
#define FRAMES_FOR_BARS_GROW 4
#define FRAMES_FOR_BARS_MOST 300

typedef struct {
    int darkest, brightest;
} range;

static void widen(range *r, const uint8_t *pixels) {
    int i;

    for (i = 0; i < SPOT; i++) {
        if (pixels[i] < r->darkest)
            r->darkest = pixels[i];
        if (pixels[i] > r->brightest)
            r->brightest = pixels[i];
    }
}

/* Does the picture begin at this column, seen from outside (step 1: to the right, -1: to the left)? */
static bool begins_at(const uint8_t *row, int column, int step) {
    int outside = 0, inside = 0, i;

    for (i = EDGE_AWAY; i < EDGE_AWAY + EDGE_WIDTH; i++) {
        inside += row[column + step * i];
        outside += row[column - step * i];
    }
    return inside - outside >= EDGE_STEP * EDGE_WIDTH;
}

bool link_picture_init(link_picture *p, int width, int height, int rows_sent) {
    memset(p, 0, sizeof *p);
    p->width = width;
    p->height = height;
    p->rows_sent = rows_sent;
    p->needed = FRAMES_FOR_BARS;
    return rows_sent == height || (width == 1280 && height == 720 && rows_sent == 540);
}

bool link_picture_look(link_picture *p, const uint8_t *luma, int stride) {
    static const int beside[] = {8, 72, 104, 1280 - 104 - SPOT, 1280 - 72 - SPOT, 1280 - 8 - SPOT};
    range sides = {255, 0};
    int left = 0, right = 0, y;
    bool says_otherwise, dark_and_flat;
    unsigned i;

    if (p->width != 1280 || p->height != 720)
        return false; /* no bars known at other sizes */
    for (y = ROW_FIRST; y < p->height; y += ROW_STEP) {
        const uint8_t *row = luma + (size_t)y * (size_t)stride;

        for (i = 0; i < sizeof beside / sizeof beside[0]; i++)
            widen(&sides, row + beside[i]);
        left += begins_at(row, BAR, 1);
        right += begins_at(row, p->width - 1 - BAR, -1);
    }
    dark_and_flat = sides.brightest <= BAR_BRIGHTEST && sides.brightest - sides.darkest <= BAR_UNEVEN;
    if (p->bars)
        says_otherwise = sides.brightest >= NO_BAR;
    else
        says_otherwise = dark_and_flat && left >= EDGE_ROWS && right >= EDGE_ROWS;
    if (says_otherwise)
        p->against++;
    else if (p->bars || !dark_and_flat)
        p->against = 0;
    if (p->against < (p->bars ? FRAMES_FOR_PICTURE : p->needed))
        return false;
    if (p->bars) {
        p->needed *= FRAMES_FOR_BARS_GROW;
        if (p->needed > FRAMES_FOR_BARS_MOST)
            p->needed = FRAMES_FOR_BARS_MOST;
    }
    p->bars = !p->bars;
    p->against = 0;
    return true;
}

link_area link_picture_area(const link_picture *p) {
    link_area a = {0, p->width, BK_AS_SENT, BK_AS_SENT};

    if (p->rows_sent != p->height)
        a.down = BK_4_FOR_3;
    if (p->bars) {
        a.x = BAR;
        a.width = p->width - 2 * BAR;
        a.across = a.down; /* 4:3 as it was sent: the same both ways */
    } else if ((p->width == 1280 && p->height == 720) || (p->width == 1920 && p->height == 1080))
        a.across = BK_4_FOR_3;
    return a;
}
