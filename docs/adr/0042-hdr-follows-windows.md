# 0042. HDR follows the Windows monitor the viewer's window is on

Status: Accepted

## Context

Windows shows HDR (high dynamic range: brighter highlights and a wider colour
range) on a monitor when the user turns it on in its display settings. An
application then presents in HDR10: PQ (the transfer curve HDR10 uses to
encode brightness in absolute nits) with BT.2020 primaries (a colour space
wider than sRGB), in a 10-bit swap chain. KWin, mutter and Hyprland render
HDR10 when the output's EDID (the data block a monitor uses to describe
itself) offers it and the user turns HDR on.

Before this decision, every frame went from the guest to the viewer in 8-bit
sRGB, and the virtual monitors had no EDID. dxgdrm 0027 adds the kernel side:
an EDID that the presenter sets, the `Colorspace` and `HDR_OUTPUT_METADATA`
properties, and 10-bit framebuffer formats.

## Decision

- **By default, the guest sees HDR only when Windows can show it.** The
  viewer reads the HDR state of the Windows monitor its window is on and
  sends it in a `HDR_INFO` message on the `wwdisplay` channel (0029).
  weaselwayd builds an EDID per output and sets it with `DXGDRM_SET_MODE`.
  The EDID has the HDR blocks only while the viewer reports HDR on for that
  monitor, so the desktop offers its HDR switch only then.
- **The viewer reads the state from Windows' own values.** It takes the
  colour space, the luminance and the primaries from
  `IDXGIOutput6::GetDesc1`, on a DXGI factory made for each query, because an
  older factory and the swap chain's output keep stale values after a
  change. It takes the SDR white level from `DisplayConfigGetDeviceInfo`.
  Windows sends no message for a brightness change, so the viewer queries
  once a second, at once after `WM_DISPLAYCHANGE`, and 300 ms after the last
  move of its window, so that a window on the edge between two screens does
  not switch back and forth. A window that draws through the SDL renderer
  instead of the Direct3D 11 presenter reports HDR off.
- **The EDID is fixed apart from the HDR blocks.** Vendor "WWY", product 1,
  the output index plus 1 as serial (KWin treats serial 0 as none and matches
  outputs by it), one 1920x1080 timing whatever the mode, and no physical
  size, so a resized window does not change it. With HDR on, a CTA-861
  extension adds BT.2020 colorimetry and the HDR static metadata (PQ, peak,
  full-frame and minimum luminance), and the base block holds the monitor's
  primaries; with HDR off, it holds sRGB. weaselwayd sends a new EDID
  whenever its bytes change.
- **Luminance goes on as Windows reports it.** On an external monitor DXGI
  reports absolute nits. On a laptop panel it reports values relative to an
  SDR white of 80 nits, which follow the brightness slider: 160 nits at 100%
  and 20000 at 0% on an OLED panel. The ratio of peak to SDR white is the
  real headroom, so weaselwayd passes the values on unchanged. The EDID's
  luminance code ends at 12526 nits, where higher values are cut. With an
  external monitor attached, the same panel once reported 1107 nits at 10%
  brightness, which looks absolute; the cause is not known.
- **Each frame carries a colour tag.** weaselwayd takes the connector's
  `Colorspace` and the transfer curve from `HDR_OUTPUT_METADATA` with each
  frame (`GET_FRAME`), and passes them on: in `VAIL_PRESENT` for shared
  textures (0039), and as the buffer format for gfxredir. The viewer sets its
  swap chain's colour space from the tag: PQ BT.2020 for HDR10, gamma 2.2
  BT.2020 for wide colour without HDR, and sRGB otherwise. It sets no HDR
  metadata: Microsoft's documentation says Windows does not promise to pass
  `SetHDRMetaData` on to the monitor.
- **10 bits on both frame paths.** The shared textures and the viewer's swap
  chain are always `R10G10B10A2` (DRM's `ABGR2101010`): on an Intel Arc 140V,
  copies cost the same as in 8 bits, and Windows still scans the swap chain
  out directly on an HDR desktop. gfxredir keeps 8-bit `ARGB_8888` for SDR
  frames and uses two weaselway formats for tagged ones,
  `0x57570001` (`R10G10B10A2`, PQ, BT.2020) and `0x57570002` (`R10G10B10A2`,
  gamma 2.2, BT.2020). The compute readback (0007) packs 10 bits per channel
  into the same 4 bytes. The `glReadPixels` readback stays 8-bit, so
  weaselwayd ignores `HDR_INFO` where the compute readback is missing.
- **SDR content drawn by the viewer is converted.** While the swap chain is
  PQ, the viewer converts its overlays (stats, notifications and the drawn
  cursor, 0041) from sRGB to PQ at Windows' SDR white level.
- **The cursor image goes back to sRGB.** In HDR mode mutter renders the
  cursor plane in PQ with BT.2020 primaries, and Windows takes every cursor
  as sRGB. weaselwayd converts a cursor image from PQ to sRGB while the
  output's tag is PQ with BT.2020. It takes the image's brightest channel as
  white, or 203 nits if that is below 80, because it does not know the
  compositor's SDR white level. An image brighter than 1000 nits is left
  alone: Hyprland before 0.57 draws its cursor plane in sRGB.
- **Hyprland needs a patch.** KWin and mutter read the EDID again on every
  hotplug event; aquamarine read it only when a connector connected. The
  aquamarine patch reads it again after each hotplug, and Hyprland then
  applies its monitor rule again, so `cm, hdr` follows Windows. Upstream
  aquamarine main reconnects an output whose EDID changed (commit b17d57d),
  so the first release with that commit needs no patch for this. Hyprland
  then sees the switch as an unplug and replug.
- **`/hdr` changes when HDR is offered.** `auto` follows Windows as above,
  and `off` always reports HDR off. With `always` while Windows has HDR off,
  and with `tonemap` in any case, the viewer reports a made-up monitor:
  BT.2020 primaries, a peak of 1000 nits, and 203 nits for SDR white and the
  full-frame peak. 203 nits is the reference white of ITU-R BT.2408 and
  mutter's default SDR white, and KWin takes its default from the full-frame
  peak. A pixel shader then tone maps the PQ frames into the sRGB swap chain
  with AgX, with 203 nits as 1.0. AgX is a polynomial there, so it needs no
  lookup table. This is not the default, because it also changes SDR windows:
  their white becomes 202 of 255.
- **No version negotiation.** weaselwayd needs dxgdrm 1.5 for any of this,
  and without it sends no EDID and ignores `HDR_INFO`. The viewer and
  weaselway are released together, so the messages carry no capability flags.

## Consequences

- The EDID makes the virtual monitors look new to the desktop, so it may
  forget their saved scale and arrangement once after the update.
- After Windows turns HDR off and on again, GNOME stays in SDR until the user
  turns HDR on again in Settings (dxgdrm 0027). Plasma and Hyprland follow by
  themselves.
- When Windows turns HDR on, it reports the panel's SDR primaries and peak
  for about half a second, then its HDR values. The guest gets two EDIDs and
  two hotplug events, about 1 s apart.
- On a laptop, every brightness change is a new EDID and a hotplug event,
  about one per second while the slider moves. External monitors report a
  fixed peak and cause none.
- The compositor's SDR white level is not set from Windows. To make SDR
  windows look as in Windows, the user sets the desktop's SDR brightness to
  Windows' SDR white level by hand. On a laptop panel that is 80 nits.
- With the BT.2020 colorimetry in the EDID, Hyprland's default `cm auto` with
  `bitdepth, 10` renders wide colour without HDR, and KWin offers a
  wide-colour switch. Both tag the frames gamma 2.2 BT.2020.
- niri 26.04 has no HDR output and resets both properties, so its frames stay
  sRGB.
- A compositor on software rendering that picks a 10-bit format shows wrong
  colours, because `DXGDRM_READ_PIXELS` hands dumb buffers over as
  `XRGB8888` whatever their format. This was not tested.
- Tested on an Intel Arc 140V with an OLED laptop panel and an external HDR
  monitor, with Plasma, GNOME 50.6, Hyprland and niri. AMD and NVIDIA GPUs
  are untested. The brightness that reaches the screen was not measured,
  because Desktop Duplication does not capture the viewer's frames.
