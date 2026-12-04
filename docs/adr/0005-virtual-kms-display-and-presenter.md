# 0005. The compositor runs unmodified on a virtual KMS display

Status: Accepted, supersedes 0001

## Context

The RDP backend in mutter (see 0001) limited Weaselway to GNOME on a forked
mutter, and the backend had to be rebased for every mutter release. Every
Wayland compositor has a KMS backend, and dxgdrm already provided a render
node for Mesa's d3d12 driver.

## Decision

- dxgdrm also provides a virtual display: four outputs, each a CRTC with a
  primary plane with `FB_DAMAGE_CLIPS`, a cursor plane with a hotspot, and a
  connector. The compositor drives it on its regular KMS backend, like a set
  of monitors (see dxgdrm 0011 and 0023).
- weaselwayd is the userspace half of that display. It waits for each commit
  on the dxgdrm node and hands the frame to the Windows client, each output
  in a window of its own (see 0037): in textures the client shares with the
  VM (see 0039), or read back into shared memory (see 0004 and 0007). The
  client's input comes back as uinput devices (see 0008).
- The RDP server, audio and clipboard code were ported from mutter's backend
  into weaselwayd.
- This started as a spike (`31b432c`, 3 October 2026) and became the default a
  day later (`9293e03`). The mutter fork's backend is no longer built.

## Consequences

- GNOME, Plasma and any other compositor with a KMS backend run without
  changes. The compositor patches the image carries fix problems unrelated
  to RDP (see 0013 and 0030).
- The clipboard is the only feature that needs the compositor's cooperation
  (see 0009).
- A KMS compositor needs a logind session on `seat0` that owns the devices
  (see 0011).
- weaselwayd is a long-running daemon that is not bound to the compositor. It
  keeps running when the compositor exits and serves the next one.
- Two features of the old backend were not ported: the client's scale factor
  and the error frame.
