/* See repair_budget.h. */
#include "repair_budget.h"

#include <string.h>

/* In percent of the time between two frames. Frames that arrive while one is worked on wait in the input: it keeps one for sure, mostly
   two, and loses what comes on top. So a frame must be finished before two more have come. */
#define LATEST_PERCENT 190

/* Timestamps this far apart are taken as a frame rate (5 to 500 per second). */
#define STEP_MIN_US       2000
#define STEP_MAX_US       200000
#define PERIOD_ASSUMED_US 16667
#define GAP_PERIODS       4 /* a frame later than this many periods is not compared with the one before */
/* This many frames in a row with others missing before them: no, the period was measured wrong. (When the input loses frames, it
   still has one or two that follow each other.) */
#define GAPS_IN_DOUBT 8

#define HOLD_US         500000 /* a block is held this long at most, then shown as received */
#define HOLD_MIN        8      /* pictures */
#define HOLD_MAX        60

/* What a unit of work takes until that is known, and what can be believed. (By the model of the goggles it is 600 to 800.) */
#define UNIT_NS     1000
#define UNIT_NS_MIN 200
#define UNIT_NS_MAX 10000
/* The least work a frame is allowed is this part of the most: more than nearly every clean frame needs for the places it has
   to look at more closely (measured on real video). A frame that did no more is taken as clean. */
#define LEAST_PART 128
/* A frame that did this part of the most tells what a unit takes. */
#define TELLS_PART 64

/* Strikes: a clean frame that took longer than there is time is worth 2, one that did not takes 1 back. (Damage says
   nothing: that passes, and the work on it is limited.) */
#define STRIKES_MAX 12

#define SINCE_AGAIN_MAX 1000 /* frames: only whether it is odd counts, and by then not even that */

#define UNTIMED_MAX 100 /* frames in a row without a usable timestamp: there is no point in reading them */

#define PAUSE_MIN_S 5
#define PAUSE_MAX_S 60

static int max_int(int a, int b) {
    return a > b ? a : b;
}

static int min_int(int a, int b) {
    return a < b ? a : b;
}

static int64_t min_int64(int64_t a, int64_t b) {
    return a < b ? a : b;
}

static int least_work(const repair_budget *b) {
    return max_int(b->most_work / LEAST_PART, 1);
}

void repair_budget_init(repair_budget *b) {
    memset(b, 0, sizeof *b);
    b->unit_ns = UNIT_NS;
    b->pause_s = PAUSE_MIN_S;
}

void repair_budget_most_work(repair_budget *b, int most_work) {
    b->most_work = most_work;
    b->clean_us = 0;
}

bool repair_budget_clock(repair_budget *b, uint64_t pts) {
    /* unsigned: a timestamp that jumps back gives a huge step, which is out of range too */
    uint64_t step = pts - b->last_pts;
    bool first = !b->ticking;
    int step_us, steps;

    b->last_pts = pts;
    b->ticking = true;
    b->missing = 0;
    b->untimed++;
    if (first || step <= STEP_MIN_US || step >= STEP_MAX_US) {
        b->late_us = 0;
        return false;
    }

    step_us = (int)step;
    if (b->period_us == 0) {
        b->period_us = step_us;
        b->untimed = 0;
        return true;
    }
    steps = max_int((step_us + b->period_us / 2) / b->period_us, 1);
    if (steps == 1) {
        b->gaps = 0;
        /* (one that is clearly shorter is the true one, and those before had frames missing) */
        b->period_us = step_us < b->period_us * 3 / 4 ? step_us : (b->period_us * 7 + step_us) / 8;
    } else if (++b->gaps >= GAPS_IN_DOUBT) {
        b->gaps = 0;
        b->period_us = step_us;
        steps = 1;
    }
    if (steps > GAP_PERIODS) {
        b->late_us = 0;
        return false;
    }
    b->untimed = 0;
    b->missing = steps - 1;
    b->since_again = min_int(b->since_again + steps, SINCE_AGAIN_MAX);
    b->late_us = max_int(b->late_us - b->missing * b->period_us, 0); /* those lost need no time */
    return true;
}

bool repair_budget_paused(repair_budget *b, int64_t now_us) {
    if (b->paused && now_us >= b->pause_end_us) {
        b->paused = false; /* whatever took the time may be over; if not, it stops again soon */
        b->late_us = b->strikes = b->untimed = 0;
    }
    return b->paused;
}

/* The time from one new picture to the next. */
static int picture_period_us(const repair_budget *b) {
    return repair_budget_period_us(b) * (b->twice ? 2 : 1);
}

/* What a clean frame takes; as long as none was seen, half of the time. */
static int clean_us(const repair_budget *b) {
    return b->clean_us != 0 ? b->clean_us : picture_period_us(b) / 2;
}

int repair_budget_work_limit(const repair_budget *b) {
    int period = repair_budget_period_us(b), longest = period / 100 * LATEST_PERCENT - b->late_us - b->osd_us;
    int64_t units;

    /* The second time a picture comes, when the first was lost: the frame after it shows a new one again, which must be in time, too. */
    if (b->twice && b->since_again % 2 == 0)
        longest -= max_int(clean_us(b) + b->osd_us - period, 0);
    units = (int64_t)max_int(longest - clean_us(b), 0) * 1000 / b->unit_ns;

    return units < b->most_work ? max_int((int)units, least_work(b)) : max_int(b->most_work, 1);
}

int repair_budget_period_us(const repair_budget *b) {
    return b->period_us != 0 ? b->period_us : PERIOD_ASSUMED_US;
}

int repair_budget_max_hold(const repair_budget *b) {
    return min_int(max_int(HOLD_US / picture_period_us(b), HOLD_MIN), HOLD_MAX);
}

/* Learn from a frame what a clean one takes, or a unit of work. */
static void learn(repair_budget *b, const repair_cost *cost) {
    const bool clean = cost->work <= least_work(b) && (!cost->limited || b->clean_us == 0);
    int off, one;

    if (clean || cost->repair_us < b->clean_us) {
        /* (a frame that was held up by something else must not count for much) */
        off = b->clean_us != 0 ? cost->repair_us - b->clean_us : 0;
        b->clean_us = b->clean_us != 0 ? b->clean_us + min_int(off, b->clean_us / 2) / 8 : max_int(cost->repair_us, 1);
    } else if (cost->work > 0 && (cost->work >= b->most_work / TELLS_PART || cost->limited)) {
        /* (limited: else a limit that is too low would stay so; that may have left time for nothing at all) */
        one = (int)min_int64((int64_t)(cost->repair_us - clean_us(b)) * 1000 / cost->work, min_int(2 * b->unit_ns, UNIT_NS_MAX));
        /* dearer than thought is believed sooner than cheaper, but not all at once: the frame may have been held up */
        b->unit_ns += (max_int(one, UNIT_NS_MIN) - b->unit_ns) / (one > b->unit_ns ? 2 : 8);
    }
}

/*
 * Being late is no reason to stop, and neither is damage that takes long. Only when clean frames take longer than there is
 * time, again and again, is the repair stopped for a while: it could never catch up, and frames would get lost all the time.
 */
int repair_budget_spent(repair_budget *b, const repair_cost *cost, int64_t now_us) {
    int period = repair_budget_period_us(b), took = cost->repair_us + cost->other_us, time_us, pause_s;
    bool clean = cost->work <= least_work(b) && !cost->again;

    if (!repair_budget_untimed(b)) {
        if (b->period_us == 0)
            return 0; /* nothing to judge against yet */

        b->osd_us = cost->other_us;
        b->twice = cost->twice;
        if (cost->again) {
            b->again_us = took;
            b->since_again = 0;
        } else if (cost->compared)
            learn(b, cost);
        time_us = picture_period_us(b) - (b->twice ? b->again_us : 0);
        b->late_us = min_int(max_int(b->late_us + took - period, 0), 2 * period); /* (later than that it cannot be: see LATEST_PERCENT) */
        /* (with gaps the frame rate is in doubt; but if pictures come twice, it is always a new one that comes after a gap) */
        if (clean && b->gaps <= (b->twice ? 1 : 0))
            b->strikes = took > time_us ? b->strikes + 2 : max_int(b->strikes - 1, 0);
        if (b->strikes < STRIKES_MAX)
            return 0;
    }
    pause_s = b->pause_s;
    b->paused = true;
    b->pause_end_us = now_us + (int64_t)pause_s * 1000000;
    b->pause_s = min_int(pause_s * 2, PAUSE_MAX_S);
    return pause_s;
}

bool repair_budget_untimed(const repair_budget *b) {
    return b->untimed > UNTIMED_MAX;
}

void repair_budget_forgive(repair_budget *b) {
    b->pause_s = PAUSE_MIN_S;
}
