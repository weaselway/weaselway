#include "pacing.h"

static bool
near(uint64_t a, uint64_t b, uint64_t tolerance)
{
    return (a > b ? a - b : b - a) <= tolerance;
}

void
pacing_report_period(struct pacing *pacing, uint32_t period_ns)
{
    pacing->reported_ns[1] = pacing->reported_ns[0];
    pacing->reported_ns[0] = period_ns;
}

bool
pacing_step(struct pacing *pacing, uint32_t refresh_mhz, int32_t slack_us, bool can_period,
            int64_t *shift_ns, uint32_t *period_ns)
{
    uint64_t mode_ns = refresh_mhz ? 1000000000000ull / refresh_mhz : 0;
    uint32_t reported = pacing->reported_ns[0], before = pacing->reported_ns[1];
    int32_t error_us = slack_us - PACING_TARGET_SLACK_US;
    uint32_t want = 0;
    bool changed;

    if (reported && mode_ns) {
        if (!near(reported, mode_ns, mode_ns / 100))
            error_us = 0;
        else if (can_period && near(reported, before, reported / 20000))
            want = reported;
    }

    *shift_ns = 0;
    /* Half the error per step, so the frames already on their way do not
     * make it overshoot. */
    if (error_us <= -PACING_DEADBAND_US || error_us >= PACING_DEADBAND_US) {
        int32_t step = error_us / 2;

        if (step > PACING_MAX_SHIFT_US)
            step = PACING_MAX_SHIFT_US;
        if (step < -PACING_MAX_SHIFT_US)
            step = -PACING_MAX_SHIFT_US;
        *shift_ns = (int64_t)step * 1000;
    }

    changed = want != pacing->period_ns;
    pacing->period_ns = want;
    *period_ns = want;
    return *shift_ns || changed;
}
