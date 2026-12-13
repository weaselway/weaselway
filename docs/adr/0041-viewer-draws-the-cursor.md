# 0041. The viewer can draw the guest's cursor itself

Status: Accepted

## Context

weaselwayd sends the image of the compositor's cursor plane to the viewer,
and the viewer makes it the Windows cursor. Windows draws that cursor at the
mouse position, with its hotspot (the pixel of the image that points) on the
mouse. This keeps the cursor free of lag, because it never waits for the
guest. It needs the hotspot, which compositors set in the cursor plane's
`HOTSPOT_X` and `HOTSPOT_Y` properties. dxgdrm offers them on every cursor
plane (dxgdrm `dxgdrm_kms.c`), and mutter and KWin set them.

niri does not. Its compositor library, smithay, places the plane at the
pointer position minus the hotspot and never writes the properties. dxgdrm
then reports 0,0, and Windows draws the cursor's top-left corner at the
mouse. A centered cursor, such as the resize arrows at a splitter in IntelliJ
IDEA, shows shifted right and down by its hotspot (issue #14, reproduced on
x1win with niri and IDEA 2026.2.4). On real hardware this does not show,
because the GPU draws the plane where the compositor put it.

A fix in smithay has to carry the hotspot from the pointer code down to the
DRM code, which only sees an element that is already shifted. It would reach
users of the distro installer only after niri releases it.

## Decision

- The viewer option `/sdl-draw-cursor` makes the viewer draw the cursor
  itself, like a GPU draws a cursor plane. The Direct3D 11 presenter draws
  the image last, over the desktop and the overlays, at the position
  weaselwayd reports minus the image's hotspot, scaled like the desktop.
  While the swap chain is HDR10, the image is converted from sRGB to PQ at
  Windows' SDR white level (0042). The
  Windows cursor is hidden over the viewer's windows. Where the hotspot is
  0,0 the reported position is the plane's corner, so the image still lands
  where the compositor put it.
- The `wwdisplay` channel (0029) gets two PDUs. The viewer sends
  `CURSOR_CAPS` with `WWDISPLAY_CURSOR_DRAWN` when the channel opens.
  weaselwayd sends the flags it takes back, and the viewer starts drawing
  only then, so an older weaselwayd keeps the Windows cursor. From then on
  weaselwayd sends `CURSOR_POSITION` (monitor, x, y) on every move of the
  plane.
- A move from a commit that also changed the picture carries
  `WWDISPLAY_CURSOR_FRAME_FOLLOWS`. The viewer then draws the new position
  with that frame, waiting up to 20 ms for it. A present for the cursor
  alone would take the swap chain's slot (the waitable swap chain takes one
  frame per refresh), and the frame would show one refresh later. Other
  moves get a present of their own at once. These presents do not count as
  frames in the stats overlay or in the timing the viewer reports to
  weaselwayd (0031).
- With `/mouse:relative` the viewer still holds the hidden Windows cursor
  at the reported position, as before, so it comes back there on release.
- The option is off by default and does nothing without the presenter or in
  RemoteApp.

## Consequences

- On niri the cursor shows where the compositor draws it.
- In absolute mouse mode the drawn cursor trails the mouse: each move goes to
  the guest and back before it shows, about one compositor frame and the
  channel's latency. With `/mouse:relative` it already worked that way.
- Only the plane of the output the pointer is on is drawn. While the pointer
  crosses between monitors, a GPU would show both halves.
- A fix in smithay that sets the hotspot would make the option unneeded for
  niri; the option would stay for any other compositor that leaves the
  hotspot unset.
