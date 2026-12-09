/*
 * Decides how much H.264 work a slow CPU can afford. Pure arithmetic, so
 * tests/mr_video_budget_check.c can drive it on the host.
 *
 * mr_video_budget measures what one picture costs, from decode to display.
 * Smoosh uses it to decode a picture only when the buffered sound covers the
 * work. A fixed 200 ms limit was shorter than one 640x360 picture on a 50 MHz
 * 68060, so every picture emptied Paula: two seconds of sound, then a pause.
 *
 * mr_adaptive picks Adaptive's level: Quality, Fast, Turbo, Smoosh, then
 * keyframes only (Turbo+). It goes straight to Smoosh or keyframes when a
 * picture costs many frame periods, one step at a time under milder pressure,
 * and back up only after a calm spell. An upgrade that fails doubles the next
 * wait, so it does not oscillate. From keyframes it goes back to Smoosh unless
 * ordinary pictures cost many frame periods: at that level only keyframes are
 * measured, and comparing their cost with the usual limit kept a 144p live
 * stream showing keyframes for good after one stall a few minutes in. On a real 50 MHz 68060, YouTube 360p was
 * watchable with keyframes only and kept pausing with Smoosh, while Smoosh
 * suited 160p Twitch.
 */
#ifndef MR_VIDEO_BUDGET_H
#define MR_VIDEO_BUDGET_H

#include <stdint.h>

#define MR_BUDGET_RESERVE_MS 200ul
#define MR_BUDGET_MAX_MS 3000ul
#define MR_BUDGET_RUN_US 1000000ull       /* prefer a picture this often      */
#define MR_BUDGET_MAX_RUN_US 4000000ull   /* and insist on one after this     */

typedef struct {
    unsigned long picture_us;   /* ordinary P/B picture, rises at once,      */
    unsigned long key_us;       /* falls gradually. Same for keyframes.      */
    unsigned pictures;          /* ordinary pictures measured                */
} mr_video_budget;

static inline void mr_video_budget_note(mr_video_budget *b, int key,
                                        unsigned long us)
{
    unsigned long *cost = key ? &b->key_us : &b->picture_us;
    if (us >= *cost) *cost = us;
    else *cost -= (*cost - us) / 4;
    if (!key) b->pictures++;
}

/* Sound to have in hand before decoding a droppable picture. A keyframe can
 * never be dropped, so one arriving next has to be covered as well. */
static inline unsigned long mr_video_budget_need_ms(const mr_video_budget *b,
                                                    unsigned long capacity_ms)
{
    unsigned long need = MR_BUDGET_RESERVE_MS +
                         (b->picture_us + b->key_us) / 1000;
    unsigned long most = capacity_ms / 2;
    if (most > MR_BUDGET_MAX_MS) most = MR_BUDGET_MAX_MS;
    if (need > most) need = most;
    return need < MR_BUDGET_RESERVE_MS ? MR_BUDGET_RESERVE_MS : need;
}

/* Whether to drop a droppable picture to protect the sound. */
static inline int mr_video_budget_drop(const mr_video_budget *b,
                                       unsigned long audio_ms,
                                       unsigned long capacity_ms,
                                       uint64_t since_picture_us)
{
    if (audio_ms >= mr_video_budget_need_ms(b, capacity_ms)) return 0;
    if (since_picture_us > MR_BUDGET_MAX_RUN_US) return 0;
    return since_picture_us <= MR_BUDGET_RUN_US ||
           audio_ms < MR_BUDGET_RESERVE_MS + b->picture_us / 1000;
}

enum { MR_ADAPTIVE_QUALITY, MR_ADAPTIVE_FAST, MR_ADAPTIVE_TURBO,
       MR_ADAPTIVE_SMOOSH, MR_ADAPTIVE_KEYFRAMES };

#define MR_ADAPTIVE_SETTLE_US 700000ull
#define MR_ADAPTIVE_SMOOSH_SETTLE_US 3000000ull
#define MR_ADAPTIVE_KEYFRAME_PERIODS 8ul  /* a picture costing this many     */
#define MR_ADAPTIVE_CALM_US 8000000ull
#define MR_ADAPTIVE_CALM_MAX_US 64000000ull

typedef struct {
    int      level;
    int      raised;            /* the last change was an upgrade            */
    uint64_t changed_us;
    uint64_t calm_from_us;
    uint64_t calm_needed_us;
} mr_adaptive;

static inline void mr_adaptive_init(mr_adaptive *a, uint64_t now_us)
{
    a->level = MR_ADAPTIVE_QUALITY;
    a->raised = 0;
    a->changed_us = a->calm_from_us = now_us;
    a->calm_needed_us = MR_ADAPTIVE_CALM_US;
}

/* pressure: the sound is running short or the picture is clearly late.
 * Returns nonzero when the level changed. */
static inline int mr_adaptive_update(mr_adaptive *a, const mr_video_budget *b,
                                     unsigned long period_us, int pressure,
                                     uint64_t now_us)
{
    int level = a->level;
    unsigned long limit = a->level == MR_ADAPTIVE_QUALITY ? period_us * 3
                                                          : period_us * 2;
    /* Nothing but keyframes is measured at the lowest level, so the way back
     * judges the ordinary pictures last measured: Smoosh drops them itself
     * when the sound runs short, so it only has to be possible at all. */
    int affordable = level == MR_ADAPTIVE_KEYFRAMES
        ? b->picture_us <= period_us * MR_ADAPTIVE_KEYFRAME_PERIODS
        : b->picture_us < period_us * 2 / 5;
    if (b->pictures && level < MR_ADAPTIVE_SMOOSH && b->picture_us > limit)
        level = b->picture_us > period_us * MR_ADAPTIVE_KEYFRAME_PERIODS
            ? MR_ADAPTIVE_KEYFRAMES : MR_ADAPTIVE_SMOOSH;
    else if (pressure) {
        a->calm_from_us = now_us;
        if (level < MR_ADAPTIVE_KEYFRAMES &&
            now_us - a->changed_us >= (level == MR_ADAPTIVE_SMOOSH
                ? MR_ADAPTIVE_SMOOSH_SETTLE_US : MR_ADAPTIVE_SETTLE_US))
            level++;
    } else if (level > MR_ADAPTIVE_QUALITY && affordable &&
               now_us - a->calm_from_us >= a->calm_needed_us)
        level--;
    if (level == a->level) return 0;
    if (level > a->level && a->raised && a->calm_needed_us < MR_ADAPTIVE_CALM_MAX_US)
        a->calm_needed_us *= 2;
    a->raised = level < a->level;
    a->level = level;
    a->changed_us = a->calm_from_us = now_us;
    return 1;
}

#endif /* MR_VIDEO_BUDGET_H */
