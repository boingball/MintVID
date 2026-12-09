/* Pins core/mr_video_budget.h: Smoosh's audio budget and Adaptive's levels. */
#include "../core/mr_video_budget.h"

#include <stdio.h>

static int failures;
static void expect(int ok, const char *what)
{
    if (!ok) { fprintf(stderr, "FAIL: %s\n", what); failures++; }
}

/* Play 30 fps media for a while with a given cost per level. Returns the
 * number of level changes. */
static int run(mr_adaptive *a, mr_video_budget *b, const unsigned long cost[5],
               unsigned seconds, uint64_t *now)
{
    int changes = 0;
    uint64_t end = *now + seconds * 1000000ull;
    while (*now < end) {
        unsigned long us = cost[a->level];
        /* With keyframes only, mrplay skips the other pictures unmeasured. */
        mr_video_budget_note(b, a->level == MR_ADAPTIVE_KEYFRAMES, us);
        *now += us > 33333 ? us : 33333;
        changes += mr_adaptive_update(a, b, 33333, us > 33333, *now);
    }
    return changes;
}

int main(void)
{
    static const unsigned long hopeless[5] = {900000, 500000, 450000, 450000, 0};
    static const unsigned long marginal[5] = {50000, 30000, 25000, 25000, 0};
    static const unsigned long easy[5] = {10000, 8000, 6000, 6000, 6000};
    static const unsigned long tempting[5] = {60000, 40000, 10000, 10000, 10000};
    mr_video_budget b = {0, 0, 0};
    mr_adaptive a;
    uint64_t now = 1000000;
    int changes;

    expect(mr_video_budget_need_ms(&b, 5000) == 200, "unmeasured cost keeps the reserve");
    expect(!mr_video_budget_drop(&b, 200, 5000, 0), "reserve alone allows a picture");
    mr_video_budget_note(&b, 1, 800000);
    mr_video_budget_note(&b, 0, 400000);
    expect(mr_video_budget_need_ms(&b, 5000) == 1400, "need covers a picture and a keyframe");
    expect(mr_video_budget_need_ms(&b, 2000) == 1000, "need leaves room in a small buffer");
    expect(mr_video_budget_drop(&b, 900, 5000, 500000), "short sound drops the picture");
    expect(!mr_video_budget_drop(&b, 1400, 5000, 0), "enough sound decodes it");
    expect(!mr_video_budget_drop(&b, 700, 5000, 1500000), "an overdue picture needs only its own cost");
    expect(mr_video_budget_drop(&b, 300, 5000, 1500000), "but never empties the buffer");
    expect(!mr_video_budget_drop(&b, 0, 5000, 4500000), "the picture never stops for good");
    mr_video_budget_note(&b, 0, 100000);
    expect(b.picture_us == 325000, "cost falls gradually");

    b = (mr_video_budget){0, 0, 0};
    mr_adaptive_init(&a, now);
    mr_video_budget_note(&b, 1, 2000000);
    expect(!mr_adaptive_update(&a, &b, 33333, 0, now), "a slow keyframe alone decides nothing");
    mr_video_budget_note(&b, 0, 900000);
    expect(mr_adaptive_update(&a, &b, 33333, 0, now) && a.level == MR_ADAPTIVE_KEYFRAMES,
           "a hopeless cost goes straight to keyframes");
    expect(run(&a, &b, hopeless, 120, &now) == 0, "and stays there");

    b = (mr_video_budget){0, 0, 0};
    mr_adaptive_init(&a, now);
    mr_video_budget_note(&b, 0, 150000);
    expect(mr_adaptive_update(&a, &b, 33333, 0, now) && a.level == MR_ADAPTIVE_SMOOSH,
           "a heavy cost goes to Smoosh");
    expect(!mr_adaptive_update(&a, &b, 33333, 1, now + 2000000), "Smoosh gets time to settle");
    expect(mr_adaptive_update(&a, &b, 33333, 1, now + 3000000) &&
           a.level == MR_ADAPTIVE_KEYFRAMES, "then gives way to keyframes");

    b = (mr_video_budget){0, 0, 0};
    mr_adaptive_init(&a, now);
    run(&a, &b, marginal, 60, &now);
    expect(a.level == MR_ADAPTIVE_FAST, "mild overload settles one step down");

    b = (mr_video_budget){0, 0, 0};
    mr_adaptive_init(&a, now);
    expect(run(&a, &b, easy, 60, &now) == 0 && a.level == MR_ADAPTIVE_QUALITY,
           "a fast CPU keeps Quality");
    a.level = MR_ADAPTIVE_SMOOSH;
    run(&a, &b, easy, 60, &now);
    expect(a.level == MR_ADAPTIVE_QUALITY, "and gets back to it");

    b = (mr_video_budget){0, 0, 0};
    mr_adaptive_init(&a, now);
    changes = run(&a, &b, tempting, 300, &now);
    expect(changes <= 16, "failed upgrades back off");

    /* A 144p live stream on Smoosh: ordinary pictures 20 ms, keyframes 60 ms.
     * A stall pushes it to keyframes, where only keyframes are measured. It
     * must come back once things are calm, not stay a slideshow. */
    b = (mr_video_budget){0, 0, 0};
    mr_adaptive_init(&a, now);
    a.level = MR_ADAPTIVE_SMOOSH;
    mr_video_budget_note(&b, 0, 20000);
    mr_video_budget_note(&b, 1, 60000);
    {
        uint64_t end = now + 5000000;
        for (; now < end; now += 33333)
            mr_adaptive_update(&a, &b, 33333, 1, now);
        expect(a.level == MR_ADAPTIVE_KEYFRAMES, "a stall gives way to keyframes");
        end = now + 30000000;
        for (; now < end && a.level == MR_ADAPTIVE_KEYFRAMES; now += 33333) {
            mr_video_budget_note(&b, 1, 60000);
            mr_adaptive_update(&a, &b, 33333, 0, now);
        }
        expect(a.level == MR_ADAPTIVE_SMOOSH, "and calm brings Smoosh back");
    }
    /* 360p on a 68060: ordinary pictures cost many frame periods, so
     * keyframes stay (a slideshow with sound beat pausing in Smoosh). */
    b = (mr_video_budget){0, 0, 0};
    mr_adaptive_init(&a, now);
    a.level = MR_ADAPTIVE_KEYFRAMES;
    mr_video_budget_note(&b, 0, 450000);
    mr_video_budget_note(&b, 1, 900000);
    {
        uint64_t end = now + 120000000;
        changes = 0;
        for (; now < end; now += 33333)
            changes += mr_adaptive_update(&a, &b, 33333, 0, now);
        expect(!changes && a.level == MR_ADAPTIVE_KEYFRAMES,
               "a costly picture keeps keyframes");
    }

    if (failures) return 1;
    puts("video budget checks passed");
    return 0;
}
