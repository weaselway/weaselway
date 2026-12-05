# 0031. The viewer's vblank sets the phase of dxgdrm's

Status: Accepted

## Context

dxgdrm's virtual vblank runs at the monitor's rate (0029, dxgdrm 0019), but
in a random phase to the monitor's vblank, and the two drift apart. On the
HD 630 at 1440p60 the phase moved by about 0.8 ms per second, through a whole
frame in 20 s, and jumped by a frame each time it wrapped. A frame that is
ready just after the monitor's vblank waits a whole refresh to be shown.

## Decision

- The viewer measures, for every frame it presents with vsync, how long
  before the monitor's next vblank the frame was ready: the time its upload
  finished (`QueryPerformanceCounter`) against the vblank of the monitor the
  window is on: a thread waits for it with `IDXGIOutput::WaitForVBlank` and
  follows the window to another monitor. DWM's timing
  (`DwmGetCompositionTimingInfo`) would be simpler, but it is the primary
  monitor's only. About twice a second the viewer sends the 10th percentile
  in the `PRESENT_TIMING` PDU on `wwdisplay`, for each window under its
  monitor index.
- weaselwayd moves that output's vblank (`DXGDRM_SHIFT_VBLANK`, dxgdrm 0020) by
  half the difference to a target of 3 ms, at most 1 ms per step, and not at
  all within 0.5 ms of it. A later vblank makes the frames later and the
  slack smaller. The cap was 2 ms per step at first; at 120 Hz the larger
  steps made the loop overshoot after load changes. The logic is in
  `weaselwayd/pacing.c`, with unit tests.
- The viewer also measures the monitor's real refresh period: a
  least-squares line through 10 s of vblank times against their count
  (WaitForVBlank's wake-ups, or DWM's refresh counter). It sends the slope
  in the `VBLANK_PERIOD` PDU after each window that fits a line well, and 0
  when it has none it trusts: after a move to another monitor, or 30 s
  without a good fit. weaselwayd passes the period to dxgdrm, which runs the
  vblank at that rate, once two reports in a row agree within 50 ppm and the
  period is within 1% of the mode's. A period further off is another
  monitor's, or nonsense, and so is the slack measured against it; then
  weaselwayd uses neither. With a dxgdrm before 1.4, or a viewer that sends
  no period, the loop runs as before.
- A feedback loop on what the viewer sees, not a mapping of the two clocks:
  it needs no estimate of how long a frame takes to get from mutter to the
  viewer, and it corrects the drift on its own.

## Consequences

- On the HD 630 with a light client the 10th percentile stays at 2-3.5 ms
  and the median at 3-4.5 ms, against 0-16 ms drifting without the loop. It
  finds the phase within a few seconds. The frame rate is unchanged (60 fps
  light, 43 fps GPU-bound with 16 taps).
- Without the period the loop only moves the phase and keeps working against
  the drift. The drift comes from the rate dxgdrm runs at: on the HD 630,
  `QueryDisplayConfig` reports 60.048 Hz and the viewer measures 60.055 Hz.
  With the period, weaselwayd moved the vblank about once every 10 s in a
  steady load instead of every second or two. The measured periods agree
  within about 20 ppm.
- At 120 Hz on the Arc 140V the period comes from DWM (8333330 ns, stable
  within 1 ppm). After the load changes, the slack still swings by a few ms
  for 5-10 s, and the loop follows it; mutter changing its own frame
  timing under the new load is the likely cause [Unverified]. A loop with a
  quarter of the error per step settled no faster. Against the earlier loop
  (2 ms steps, a quarter frame per vblank in dxgdrm), egl-load at 4.4 ms
  per frame dropped 1-2 frames in the first 10 s instead of about 13 in
  26 s.
- When the compositor cannot keep up with the refresh rate, frames are not
  tied to the vblank, and the loop only moves the phase around. That costs
  nothing.
- The viewer has one more thread per window, which wakes on every vblank
  once frames are measured, and keeps running for the window. Its wake-up delay counts
  as slack.
- Without vsync (`/sdl-no-vsync`) the viewer sends nothing.
