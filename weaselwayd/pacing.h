/*
 * Lining dxgdrm's vblank up with the client's monitor, from what the client
 * measures there: when before its vblank the frames were ready (the slack),
 * and how long its vblank period is. No I/O, so `make check` can run it.
 *
 * dxgdrm's vblank runs at the mode's rate in a random phase to the client's
 * monitor. The mode's rate is the one Windows reports, which can be off from
 * the monitor's real one by a few hundred ppm, so the two drift apart. With
 * the client's period, dxgdrm runs at the real rate and the phase holds;
 * moving its vblank later by a millisecond makes the slack a millisecond
 * less.
 */

#ifndef WEASELWAY_PACING_H
#define WEASELWAY_PACING_H

#include <stdbool.h>
#include <stdint.h>

/* How long before the client's vblank the frames should be ready. */
#define PACING_TARGET_SLACK_US 3000
/* Closer than this to the target, the slack is left alone. */
#define PACING_DEADBAND_US 500
/* The most one step moves the vblank. */
#define PACING_MAX_SHIFT_US 1000

struct pacing {
    /* The client's last two VBLANK_PERIODs, newest first, in ns; 0: none. */
    uint32_t reported_ns[2];
    /* The period dxgdrm has been given; 0 for the mode's. */
    uint32_t period_ns;
};

/* A VBLANK_PERIOD from the client; 0 when it has none it trusts. */
void pacing_report_period(struct pacing *pacing, uint32_t period_ns);

/*
 * A PRESENT_TIMING from the client: @slack_us is how long before its vblank
 * the frames were ready. @refresh_mhz is the rate of dxgdrm's mode, 0 when
 * unknown. @can_period: dxgdrm takes a period.
 *
 * True when dxgdrm's vblank has to change: DXGDRM_SHIFT_VBLANK with
 * @shift_ns and @period_ns (0 for the mode's period).
 *
 * The period is used only once two reports in a row agree within 50 ppm and
 * it is within 1% of the mode's. A period further off is another monitor's
 * (or nonsense), and so is the slack measured against it: then neither is
 * used.
 */
bool pacing_step(struct pacing *pacing, uint32_t refresh_mhz, int32_t slack_us, bool can_period,
                 int64_t *shift_ns, uint32_t *period_ns);

#endif
