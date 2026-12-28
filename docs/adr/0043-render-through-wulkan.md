# 0043. The desktop can render through wulkan, and its frames need no copy

Status: Accepted, experimental (`weaselway.wulkan.enable`)

## Context

By default OpenGL runs on Mesa's d3d12 driver and Vulkan on dzn, both from a
fork with many fixes (0040). weaselwayd copies each frame's damage into a
texture of the viewer (0039).

wulkan (https://github.com/weaselway/wulkand) runs Mesa's Venus (Vulkan over
virtio-gpu) in the distro and executes the commands with the Windows Vulkan
driver, in a normal Windows process (`wulkan-host.exe`). OpenGL is Zink on
top of that. All images live in that process, so it can place a scanout
buffer in a texture that other Windows processes can open.

## Decision

- `weaselway.wulkan.enable` replaces dxgdrm with wulkan's kernel module and
  the Mesa fork with nixpkgs' own Mesa plus the patches in `patches/mesa`
  (`weaselway-mesa-wulkan`). Off is the default.
- The Mesa patches are not upstream yet and are kept like the compositors'
  (0013). Zink kept a deleted OpenGL program as long as one of its shaders was
  still in use, and contexts that share programs raced. Venus could not share
  semaphores and images as `OPAQUE_FD`, which Chromium needs for WebGPU. A
  nixpkgs whose Mesa has no series does not evaluate with wulkan enabled.
- No Linux program loads the Windows drivers then. The driver libraries, the
  libraries they need (OpenSSL among them) and `LD_LIBRARY_PATH` are left out.
- wulkan's module has a virtual display of its own, which started as a copy of
  dxgdrm's. The compositor sees one DRM device that renders and displays, so
  Mesa and the compositors need no change for it. A fix for the display of one module
  has to be ported to the other by hand.
- weaselwayd reads the frames of both modules with the same code. So the
  structs in wulkan's `proto/wulkan_display.h` stay the same as those in
  `dxgdrm_drm.h`.
- A buffer that the compositor allocates for scanout is a Direct3D 12 texture
  of `wulkan-host.exe` with a name, `Local\wulkan-<id>`. For each commit,
  weaselwayd sends the viewer a `HOST_PRESENT` message on the `wwdisplay`
  channel (0029) with that id, the texture's size, the damage and the frame's
  colour tag. The viewer opens the texture by its name and draws from it.
  weaselwayd does not touch the pixels.
- The viewer sends `VAIL_ACK` once its GPU has finished the draws that read
  the texture before, and weaselwayd acknowledges the commit to the kernel
  only then. The compositor cannot draw into a buffer that is still read.
- Compositors commit about 1 ms before the vblank, so this acknowledgement
  often comes after it. For wulkan the module then completes the page flip at
  once, with the time of the vblank just missed. Waiting for the next one
  halved the frame rate.
- There is no second path for these frames. A viewer that does not announce
  `HOST_PRESENT` gets an error in weaselwayd's log. Dumb buffers, the cursor
  and the placeholder screens go the ways they went before.
- `wulkand` and `wulkan-host` are system services. The second one starts the
  Windows program through WSL's interop, so WSL has to be started from the
  Windows desktop, as for the viewer.

## Consequences

- Measured on an Arc 140V in the eco power mode with GNOME 50.6 and a
  fullscreen client that redraws every refresh: 300 of 300 frames in 5 s at
  60 Hz and 600 of 600 at 120 Hz, and 2.9 ms from the frame's arrival to the
  present at 120 Hz. Windows shows the frames in a hardware overlay.
- HDR works up to the viewer's PQ swap chain, with 10-bit scanout buffers.
  It was tested with a simulated HDR monitor only.
- Direct3D 12 can share the 10-bit format with red first, not the one with
  blue first. Mesa's EGL lists only one of the two, so the host does not offer
  rendering in the other.
- If `wulkan-host.exe` ends, the session ends too. The device is back after
  about 2 s, and `ww-start-session` works again.
- Plasma 6.8.4, niri 26.04 and Hyprland 0.57.2 run too, follow the size of the
  viewer window, and show about 60 and 120 frames per second at 60 and 120 Hz.
- GNOME runs on two monitors, tested as two viewer windows on one screen. A
  fullscreen client on each at the same time shows about 60 and 120 frames per
  second at 60 and 120 Hz.
- The cursor plane takes only buffers that the CPU can read. Hyprland renders
  its cursor on the GPU, so it needs its option `cursor:use_cpu_buffer`.
- Video decoding on the GPU does not work.
- Only x86_64 and only one Intel GPU are tested.
- The kernel is shared by all distros, and so is the vsock port. Only one
  distro at a time can use wulkan.
