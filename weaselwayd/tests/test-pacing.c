/*
 * The vblank pacing, which needs nothing to run. `make check` runs it.
 */

#include <assert.h>
#include <stdio.h>

#include "pacing.h"

#define HZ120 120000 /* mHz */
#define P120 8333333 /* ns */

static bool
step(struct pacing *p, int32_t slack_us, bool can_period, int64_t *shift_ns, uint32_t *period_ns)
{
    return pacing_step(p, HZ120, slack_us, can_period, shift_ns, period_ns);
}

static void
test_slack(void)
{
    struct pacing p = { 0 };
    int64_t shift;
    uint32_t period;

    /* Inside the deadband nothing happens. */
    assert(!step(&p, 3400, true, &shift, &period));
    assert(!step(&p, 2600, true, &shift, &period));
    /* Half the error, at most a millisecond either way. */
    assert(step(&p, 4000, true, &shift, &period) && shift == 500000 && period == 0);
    assert(step(&p, 2000, true, &shift, &period) && shift == -500000);
    assert(step(&p, 9000, true, &shift, &period) && shift == 1000000);
    assert(step(&p, -8000, true, &shift, &period) && shift == -1000000);
}

static void
test_period(void)
{
    struct pacing p = { 0 };
    int64_t shift;
    uint32_t period;

    /* One report is not enough. */
    pacing_report_period(&p, P120 + 2000);
    assert(!step(&p, 3000, true, &shift, &period));
    /* Two that agree within 50 ppm are used, once. */
    pacing_report_period(&p, P120 + 2100);
    assert(step(&p, 3000, true, &shift, &period) && shift == 0 && period == P120 + 2100);
    assert(!step(&p, 3000, true, &shift, &period));
    /* The slack loop keeps running alongside. */
    assert(step(&p, 4000, true, &shift, &period) && shift == 500000 && period == P120 + 2100);

    /* A jump of more than 50 ppm goes back to the mode's period. */
    pacing_report_period(&p, P120 + 2100 + 500);
    assert(step(&p, 3000, true, &shift, &period) && shift == 0 && period == 0);
    pacing_report_period(&p, P120 + 2100 + 510);
    assert(step(&p, 3000, true, &shift, &period) && period == P120 + 2610);

    /* The client lost its measurement: the mode's period. */
    pacing_report_period(&p, 0);
    assert(step(&p, 3000, true, &shift, &period) && period == 0);
    assert(!step(&p, 3000, true, &shift, &period));
}

static void
test_garbage(void)
{
    struct pacing p = { 0 };
    int64_t shift;
    uint32_t period;

    /* A 60 Hz period on a 120 Hz mode is another monitor's: neither it nor
     * the slack measured against it is used. */
    pacing_report_period(&p, 16666666);
    pacing_report_period(&p, 16666667);
    assert(!step(&p, 9000, true, &shift, &period));
    /* 1% off is the limit. */
    pacing_report_period(&p, P120 + P120 / 100 + 1);
    pacing_report_period(&p, P120 + P120 / 100 + 1);
    assert(!step(&p, 9000, true, &shift, &period));
    pacing_report_period(&p, P120 + P120 / 100 - 1);
    pacing_report_period(&p, P120 + P120 / 100 - 1);
    assert(step(&p, 3000, true, &shift, &period) && period == P120 + P120 / 100 - 1);
    /* Huge values do not overflow. */
    pacing_report_period(&p, UINT32_MAX);
    pacing_report_period(&p, UINT32_MAX);
    assert(step(&p, 3000, true, &shift, &period) && shift == 0 && period == 0);

    /* Without the mode's rate the period cannot be checked, so the slack
     * loop runs as before. */
    p = (struct pacing){ 0 };
    pacing_report_period(&p, 16666666);
    pacing_report_period(&p, 16666666);
    assert(pacing_step(&p, 0, 4000, true, &shift, &period) && shift == 500000 && period == 0);

    /* A dxgdrm that takes no period. */
    p = (struct pacing){ 0 };
    pacing_report_period(&p, P120);
    pacing_report_period(&p, P120);
    assert(!step(&p, 3000, false, &shift, &period));
}

int
main(void)
{
    test_slack();
    test_period();
    test_garbage();
    printf("pacing tests passed\n");
    return 0;
}
