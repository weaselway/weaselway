# 0039. The viewer shares its textures with the VM over VAIL

Status: Accepted

## Context

Before this decision, every frame went through gfxredir's shared memory
(0004). weaselwayd read each frame back from the GPU, with `glReadPixels` where the context has no
OpenGL ES 3.1, and the viewer copied the pixels onto the GPU again. At
2560x1440 on an Intel HD 630 the readback alone took about 10 ms a frame.

dxgkrnl (the Windows GPU kernel driver behind WSL's `/dev/dxg`) can share
GPU objects between the host and the VM in both directions.

- From the guest to the host, the guest calls `LX_DXSHAREOBJECTWITHHOST`,
  and dxgkrnl puts an NT handle to the object into the VM's VAIL process.
  Only a process holding `NT VIRTUAL MACHINE\Virtual Machines` can register
  as that process with `D3DKMTRegisterVailProcess()`. WSL never grants that
  to a user, so this direction needs a LocalSystem service that borrows the
  token of the VM's worker process `vmwp.exe`. An earlier version of this
  decision did that with `weaselway-vail.exe`.
- From the host to the guest, any process can pass the NT handle of a
  shared resource to `D3DKMTDuplicateHandle` with the GUID of a VM. dxgkrnl
  sends the resource to the VM in a message and returns a token. The
  call needs no elevation. The GUID is on the command line of the user's
  `wslhost.exe` (`--vm-id`), which processes of the same user may read.
  dxgkrnl in the guest drops the message, so dxgdrm 1.3 catches it and
  trades the token for a file descriptor
  (dxgdrm [0024](https://github.com/weaselway/dxgdrm/blob/main/docs/adr/0024-resources-shared-by-the-host.md)).

## Decision

- The viewer makes the textures, and the compositor's frames are drawn into
  them. For each output, weaselwayd sends `VAIL_TARGET` on the `wwdisplay`
  channel (0029) with the size, the format (always `ABGR2101010`, which is
  Direct3D's `R10G10B10A2`, see 0042) and the LUID (the locally unique
  ID Windows gives each adapter) of the host adapter it renders on. The
  viewer makes two Direct3D 12 textures on that adapter, shares them with
  `D3DKMTDuplicateHandle`, and sends a `VAIL_BUFFER` with the token of
  each. A new size or adapter gets a new `VAIL_TARGET`, whose textures
  replace the old ones.
- weaselwayd trades each token with dxgdrm for a file descriptor and
  imports the texture into its GL context. It does that as soon as both
  tokens are there, not on the next frame, because dxgdrm drops a texture
  that nobody claims within 10 s. For each frame it copies the
  damaged region, plus whatever the texture missed since it was last
  shown, from the scanout buffer into the texture the viewer does not
  show. When the copy's fence signals, which the main loop watches as it
  does for a readback (0007), it sends `VAIL_PRESENT` with the texture,
  the damage and the frame's colour tag (0042). Only one present per output is in flight.
  When the viewer disconnects, weaselwayd frees its textures.
- The viewer's Direct3D 11 presenter draws from the texture it was last
  given. It sends `VAIL_ACK` once the GPU has finished the draws that
  sampled the other texture, and only then may weaselwayd draw into that
  one.
- The compositor can render on another GPU than the one that drives the
  display, for example a laptop's NVIDIA GPU with
  `weaselway.adapter = "nvidia"`. The viewer then makes the textures with a
  Direct3D 12 device on that adapter. For each present, a copy queue there
  copies the changed rectangle into a buffer in a heap shared across
  adapters (it lives in system memory). The presenter's queue waits on a
  fence shared across adapters and copies from that buffer into its own
  texture.
- gfxredir stays the fallback. The viewer announces VAIL when it finds a
  WSL VM, and `-sdl-vail` turns it off. Without a LUID from dxgdrm (older
  than 1.3), for dumb buffers, the placeholder screens (0026) and after
  every failure (a texture that cannot be made, shared, claimed or shown),
  frames go through gfxredir. After a failure, weaselwayd uses gfxredir for
  the rest of the connection. While the textures for a `VAIL_TARGET` are on
  their way, frames wait for them for up to 2 s instead, and go through
  gfxredir only after that. The textures arrived 16 to 26 ms after
  `VAIL_TARGET` on the test laptop. A viewer that takes VAIL frames gets a
  gfxredir pool (three screen-sized buffers in shared memory) only for a
  placeholder screen.

## Consequences

- weaselwayd reads no frames back. It still copies each frame's damage
  once on the GPU, into the viewer's texture. Measured on an Intel HD 630
  at 1440x900 with a fullscreen client that redraws every refresh: with
  gfxredir, the readback takes 6.0 ms a frame; with VAIL, every frame
  reaches the screen in the next refresh at 60 fps, and the viewer spends
  0.07 ms a frame on it. Rendering on the GeForce 940MX, the copy across
  adapters takes the viewer 0.44 ms a frame, also at 60 fps.
- The viewer logs the path its frames take (`frames: …`) and names it in a
  note at startup, green for shared textures on one GPU and yellow for a
  path through system memory.
- Nothing needs installing or elevation. The `weaselway-vail.exe` service,
  its MSI and `ww-install-vail` are gone.
- The path depends on undocumented Windows internals:
  `D3DKMTDuplicateHandle` with a VM GUID, the `wslhost.exe` command line,
  and the message dxgkrnl sends the VM. A Windows update can break any of
  them; the viewer then falls back to gfxredir.
- dxgdrm takes the message from dxgkrnl through kernel probes on the
  VMBus packet functions (dxgdrm ADR 0024). A first version scanned the
  channel before dxgkrnl and missed messages that arrived while dxgkrnl
  read it; `D3DKMTDuplicateHandle` then failed after 5 s.
- The main loop keeps running while the GPU copies. With a 1280x768
  client that redraws at 60 fps on the Intel HD 630, the copy takes about
  1.5 ms from issue to fence. An earlier version waited for it with
  `glFinish`, which blocked input, audio and the clipboard for that time.
- Tested with GNOME on one laptop with an Intel HD 630 and a GeForce
  940MX: one fullscreen window, two windows (`/sdl-windows:2`), resizing
  (including widths whose rows are not a multiple of 256 bytes),
  `-sdl-vail`, dxgdrm 1.2 and `wsl --shutdown`. Also tested with Plasma
  (KWin 6.8.3): one fullscreen window at 60 fps, two windows, and 74
  resizes of a window in a row. Hyprland is untested.
