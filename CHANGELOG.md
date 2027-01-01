# Changelog

Notable changes per release. Pre-releases (`-rcN`) are folded into the
release they led to. Weekly nixpkgs updates are not listed.

## v1.15.0 - 2027-01-01

- The images are built on NixOS 26.11 instead of 26.05. An installed image
  moves to 26.11 with its next `nix flake update`; leave
  `system.stateVersion` in `/etc/nixos/configuration.nix` as it is. This
  brings GNOME 51, Plasma 6.8 and Mesa 26.3.3. For this update, run
  `sudo env -u LD_LIBRARY_PATH nixos-rebuild switch`: without `env -u`,
  it stops with ``version `OPENSSL_3.6.0' not found``.
- weaselway no longer builds on NixOS 26.05: a system with a nixpkgs of its
  own needs one with Mesa 26.3 or newer.
- The installer builds Mesa 26.3.3 on Arch and Fedora 45, with the same
  weaselway changes. Fedora 45 has moved from Mesa 26.2 to 26.3.
- OpenGL on d3d12 gets fixes from upstream Mesa for stream output
  (transform feedback), query results, `gl_PrimitiveID` when drawing quads,
  and copies of multisampled stencil buffers that flip the image. Mesa
  26.3.3 has them, and the Mesa 26.2 build for Ubuntu 26.04 gets them as
  backports.
- The viewer no longer closes a working connection now and then. When it
  sent mouse or keyboard input at the moment another thread found no new
  data to read, it could take that for a broken connection. Its log then
  shows `BIO_read returned a system error 11: Resource temporarily
  unavailable`. The error is reproduced in a test on Linux, but not in the
  Windows viewer.
- The images and the installer's viewer, now v1.10.0, are built on FreeRDP
  3.35.0 instead of 3.34.1.
- The installer on Arch works again with FreeRDP 3.35.0. That version needs
  no weaselway patch, and the installer then did not install FreeRDP at all,
  so weaselwayd did not build.
- The option `weaselway.viewer.copyTo` is now called `weaselway.copyTo`. The
  old name still works, and `nixos-rebuild` warns about it.
- New option `weaselway.mesaExtensionOverrides`: OpenGL extensions that Mesa
  reports or hides, whatever the driver supports.
- New option `weaselway.wulkan.enable` (experimental, NixOS on x86_64):
  the desktop renders with the Windows Vulkan driver through wulkan, and the
  viewer draws the compositor's frames without a copy. GNOME, Plasma, niri
  and Hyprland are tested, on one Intel GPU. Video decoding on the GPU does
  not work with it. It uses nixpkgs' Mesa with fixes for Zink
  (OpenGL on Vulkan): deleted OpenGL programs no longer stay in memory, and
  programs with several OpenGL contexts no longer crash now and then.
  Fixes for Mesa's Vulkan driver Venus let Chromium use the GPU for WebGPU if
  you start it with `--use-angle=vulkan` and
  `--enable-features=Vulkan,DefaultANGLEVulkan,VulkanFromANGLE`.
  `weaselway.copyTo` also applies to `wulkan-host.exe`, its Windows program.
- New installer option `--venus` (experimental, Ubuntu, Fedora and Arch on
  x86_64, tested on Ubuntu 26.04 and 26.10, Fedora 45 and Arch): sets up
  wulkan instead of d3d12, including the Flatpak extension.
- The viewer's stats overlay (`/sdl-show-stats`) shows when each frame was
  ready, against the refresh of the monitor it was for, instead of the time
  between frames. It names the way the frames take to the screen, and shows
  only the numbers that way has. The count of late frames is stricter than
  before: it has every frame that was not ready before its refresh, and
  every refresh that was missed.
- New viewer option `/hdr:<mode>`. With `/hdr:always`, the desktop can render
  HDR while Windows has HDR off, and the viewer tone maps the picture to SDR.
  White windows then look light grey, and strong colours paler.
  `/hdr:tonemap` tone maps even while Windows has HDR on, and `/hdr:off` never
  offers HDR to the desktop. The default, `/hdr:auto`, is what the viewer did
  before.

## v1.14.1 - 2026-12-20

- Development moved to the `dev` branch, and `main` now only moves at a
  release. A system whose flake follows `github:weaselway/weaselway` gets
  the latest release from `nix flake update`, not the newest commit.
- Hardware video decoding on Intel GPUs no longer crashes now and then
  at startup. mpv with VA-API crashed in about 3 of 70 starts on an
  Arc 140V; the crash was in Intel's video driver. HEVC decoding in ffmpeg
  also got faster, from 509 to about 1100 frames per second on that GPU.
- HEVC (H.265) hardware encoding through VA-API works on Intel GPUs. It
  hung after a few frames before, in ffmpeg (`hevc_vaapi`) and GStreamer
  (`vah265enc`). Tested on an Arc 140V.
- Vulkan apps that draw to an 8-bit BGRA window no longer crash at their
  first frame. This broke in v1.14.0; `vkcube` under X11 crashed every
  time. Tested on an Arc 140V.
- AMD GPUs render with d3d12 on Fedora 45 and Arch instead of falling back
  to llvmpipe (software rendering). AMD's Windows driver loads OpenSSL 3
  at runtime, and those distros ship OpenSSL 4, so the installer now adds
  OpenSSL 3 (`openssl3-libs` on Fedora, `openssl-3` on Arch). The NixOS
  images link it next to the driver libraries. Reported and tested by
  @goshitsarch-eng on a Ryzen 5 7430U (Vega) with Fedora 45 (#15).
- The Mesa 26.2 and 26.3 builds get fixes from upstream Mesa for d3d12 and
  dzn (Mesa's Vulkan driver on D3D12). They fix AV1 hardware decoding of videos with film
  grain, superres or uniform tile spacing, and stale buffers after an app
  replaces a buffer's storage while several GL contexts share it. In dzn
  they fix barriers that missed subresources or used invalid sync scopes,
  and depth writes while the depth test is off. Systems on Mesa 26.2 also
  get upstream's fixes for GPU memory residency and for crashes when a
  video decoder or encoder is destroyed. The fixes are compile-tested only.
- Vulkan apps present frames faster. dzn no longer makes the GPU queue
  wait for work that the same queue already finishes first, and it skips
  several calls to the Windows host when fences are already signalled.
  On an Arc 140V, vkmark's score went from about 2300 to 4300 in GNOME
  and from about 1900 to 2900 in Plasma (4796 on Windows), and each frame
  takes about 15% less CPU time at 60 Hz.
- OpenGL apps no longer wait for the GPU to finish each frame before
  they hand it to the compositor. d3d12 puts the frame's fence into the
  buffer (a dma-buf) instead, and the compositor waits for it. It also
  asks Windows for the GPU memory budget at most every 100 ms instead of
  twice per submission. On an Arc 140V in Plasma, glmark2's score went
  from 886 to 1689 (1383 on Windows).
- The kernel trees that dxgdrm and the Bluetooth modules build against
  keep only what those builds need: about 30 MB to download per kernel
  release instead of 260 MB, for systems that build the modules
  themselves. The modules are unchanged, except that the Bluetooth
  modules no longer carry BTF type data, like dxgdrm's since v1.6.4.

## v1.14.0 - 2026-12-16

- Desktops can draw in 10 bits per colour channel. dxgdrm offers 10-bit
  framebuffer formats, and weaselwayd and the viewer pass frames on with
  all 10 bits. Plasma uses them by default, Hyprland with `bitdepth, 10`
  in its monitor rule. Tested on an Intel Arc 140V. This needs the new
  viewer and dxgdrm.
- The virtual monitors now have an EDID, named "Weaselway" from the
  vendor "WWY". Because the monitors look new to the desktop, it may
  forget their saved scale and arrangement once after the update.
- HDR. When Windows has HDR on for the monitor the viewer's window is
  on, the desktop can turn HDR on too, as on a real HDR monitor. Plasma,
  GNOME and Hyprland (with `cm, hdr`) offer it. The desktop falls back to
  SDR when Windows turns HDR off or the window moves to a monitor without
  HDR. On a laptop, the desktop gets the new peak brightness when you
  change Windows' brightness. After Windows turns HDR off and on again,
  GNOME needs HDR turned on again in its settings. Tested on an Intel Arc
  140V with an OLED laptop panel and an external HDR monitor. This needs
  viewer v1.9.0 and dxgdrm v1.7.0.
- After its first notification, the viewer names the hotkey that lists
  all hotkeys (Right Ctrl+Right Shift+H by default).
- Firefox plays HDR video when its `gfx.color_management.hdr` setting is
  on. Before, its window stayed empty in that mode, because Mesa refused
  the linear buffers (buffers with a plain row-by-row pixel layout)
  Firefox asks for. Tested with YouTube on Plasma on an Intel Arc 140V.
- Blender 5.1 runs with its Vulkan backend (`--gpu-backend vulkan`).
  Before, it stopped at startup on Intel GPUs with "Option ... registered
  more than once". Mesa's Vulkan driver now has the features Blender
  needs (several viewports, a choice of which triangle corner supplies
  flat-shaded values, and logic ops), and the viewport no longer shows
  noise on Intel GPUs. Tested with the blender.org build on an Intel Arc
  140V.
- `distro/install.py` works again on Fedora 45. Fedora's Mesa package
  26.3.2-2 splits its build recipe into several files, and the script
  failed to read them.

## v1.13.0 - 2026-12-12

This release adds three things:

- **Windows on ARM.** weaselway runs on arm64 Windows: there are arm64
  NixOS images, `distro/install.py` works in arm64 Ubuntu and Fedora, and
  the viewer and dxgdrm have arm64 builds.
- **WSL 3.1.** weaselway works with WSL 3.1 and its kernel 6.18.64.2,
  tested on an Intel Arc 140V.
- **Performance.** Moving the pointer no longer sends a new frame or
  cursor image to the viewer on every refresh on niri, Plasma and
  Hyprland. In tests, a few seconds of pointer movement went from 200
  to 440 frames to 19 or fewer.

**WSL 3.1**

- The viewer works with WSL 3.1. WSL 3.1 names the shared memory that
  carries the frames with the VM ID in lower case, where earlier releases
  used upper case, and Windows matches these names case-sensitively.
  `ww-start-viewer` asked for the upper-case name, so it reported that
  WSL was started from another Windows session and did not start the
  viewer. It now uses whichever name exists.
- The NixOS images and the installer load dxgdrm on WSL kernel 6.18.64.2,
  the kernel of WSL 3.1.

**Windows on ARM**

- The flake builds an arm64 NixOS image for Windows on ARM:
  `nixosConfigurations.wsl-gnome-arm64` and `wsl-plasma-arm64`, and on
  aarch64 machines `nix run .#tarballBuilder-gnome`. It has an arm64
  viewer and dxgdrm for the arm64 WSL kernels. CI builds the arm64 images
  on arm runners, and releases attach them.
- The images carry the architecture in their names:
  `nixos-weaselway-<desktop>-amd64-<tag>.wsl` and
  `nixos-weaselway-<desktop>-arm64-<tag>.wsl`.
- `distro/install.py` runs in arm64 Ubuntu and Fedora distros on Windows
  on ARM. It installs the arm64 dxgdrm module, the arm64 viewer and the
  stock Bluetooth modules.
- On the arm64 WSL kernels, dxgdrm loads and the session gets input.
  dxgdrm v1.6.4 removes the BTF type data from its modules: the arm64
  kernels reject modules whose BTF does not match their own, and
  `modprobe` failed with "Invalid argument". The arm64 kernels also lack
  `evdev`, the module that passes input devices to the compositor, so
  dxgdrm now ships it, and the NixOS images and the installer load it
  from there.

**Performance**

- On niri, moving the pointer no longer sends a frame to the viewer on
  every refresh. niri commits the screen again with each cursor move,
  together with the damaged areas of its last real frame, and dxgdrm took
  that for a new frame. dxgdrm v1.6.1 ignores such commits. In a test, 2 s
  of pointer movement went from about 200 frames to 9.
- On Plasma, moving the pointer no longer sends a frame to the viewer on
  every refresh. When only the cursor moved, KWin committed its unchanged
  screen buffer again (upstream does this for AMD GPUs), and dxgdrm sent
  each such commit to the viewer. A new KWin patch commits only the display
  controller (CRTC) in that case. In a test, 4 s of pointer movement went
  from about 300 frames to none.
- On Plasma, moving the pointer no longer sends the cursor image to the
  viewer again on every move. Our KWin damage patch sent damage for the
  unchanged cursor buffer, so dxgdrm took each move for a new cursor
  image. In a test, 4 s of pointer movement went from 469 cursor image
  updates to none.
- On Plasma, KWin no longer draws the cursor again for each pointer move.
  Its frame loop often ran before the cursor-only update, cancelled it, and
  drew the unchanged cursor into a new buffer, which went to the viewer as
  a new cursor image. A new KWin patch moves the cursor with the buffer it
  has. In a test on Arch Linux, 4 s of pointer movement went from about 350
  cursor image updates to none.
- On Hyprland 0.53, 0.55 and 0.57, moving the pointer no longer sends the
  whole screen to the viewer on every refresh. Hyprland committed a new,
  unchanged buffer for each cursor move; a new patch commits the buffer on
  screen again instead. In a test with 0.55, 4 s of pointer movement went
  from about 440 frames to 19, the ones where something on screen changed.

**Other changes**

- Images on nixos-unstable and the installer on Arch build Mesa 26.3.2
  instead of 26.3.1, with the same weaselway changes. 26.3.2 already has
  31 upstream fixes the fork carried, and upstream's versions of three of
  the fork's own fixes, so the fork's 26.3 branch drops those 34 commits.
- weaselwayd shares the clipboard again after you log out of GNOME and
  log back in. GNOME stops the user's D-Bus (the message bus desktop
  programs talk over) at logout, and weaselwayd kept its connection to
  the stopped bus. It now connects to the new bus, so the session's
  requests to keep Windows awake reach it again too.
- `distro/install.py` installs packages it rebuilt without a version
  change, such as Mesa after a new commit of the Mesa fork. apt and dnf
  skipped them as installed already, so the old build stayed.
- `distro/install.py` builds Mesa on Ubuntu with OpenGL ES 1, which
  Ubuntu leaves out. Without it, Mesa offered no EGL config (the pixel
  formats an app can draw into) that GTK 4 accepts, so GTK's GL renderer
  failed with "No EGL configuration available" and GTK fell back to
  another renderer. Existing installs rebuild Mesa on the next run.
- `distro/install.py --flatpak` downloads the Flatpak GL extension that CI
  built for the checkout from `ghcr.io/weaselway/flatpak-gl`, instead of
  building it for about 15 minutes. It still builds it if `install.py` has
  local changes or CI has no build for it. `--flatpak-tarballs` is gone.
- The installer uses viewer v1.8.3, which has a native arm64 build and is
  built with clang from llvm-mingw, and dxgdrm v1.6.4.
- The image's `/etc/nixos/configuration.nix` no longer sets
  `nixpkgs.hostPlatform`. A `hardware-configuration.nix` written on first
  boot sets it. Existing installs keep their files.
- The viewer in the NixOS images is built with clang from llvm-mingw
  instead of gcc.
- `distro/install.py --usbip-devices VID:PID,...` keeps the listed USB
  devices attached from Windows with usbipd-win, like
  `weaselway.usbip.devices` on NixOS.
- On NixOS, Hyprland from `programs.hyprland.enable` renders with d3d12
  instead of llvmpipe (Mesa's CPU renderer). Its setcap wrapper made glibc
  ignore `LD_LIBRARY_PATH`, so Mesa did not find the Windows driver. The
  weaselway module now turns the wrapper off, as it does for KWin. The
  README has an example configuration for Hyprland.
- `ww-disable-touchpad-gestures` turns off Windows' three- and four-finger
  touchpad swipes and taps for the current Windows user, after asking.
- `distro/install.py --desktop niri` installs niri on Arch Linux and
  Fedora (Ubuntu has no niri packages). niri needs no patched package. The
  script writes `/etc/niri/config.kdl`, niri's default configuration with
  dxgdrm's render node as the GPU, and starts niri through
  `ww-start-session custom`.
- The viewer option `/sdl-draw-cursor` draws the desktop's cursor in the
  viewer, where the compositor puts it, instead of handing it to Windows.
  On niri this fixes cursors such as the resize arrows showing a few pixels
  right of and below the pointer (#14). The cursor trails the mouse
  slightly. It needs weaselwayd from this release and a viewer with the
  option, v1.8.2 or later.
- Flatpak apps from `distro/install.py --flatpak` render on the GPU with
  Intel's Xe2 driver (tested on an Arc 140V). They fell back to softpipe,
  Mesa's CPU renderer, because that driver loads its own libraries from
  `/usr/lib/wsl/drivers`, a path that does not exist in the sandbox. The
  Mesa fork now redirects those loads into the GL extension too.
- The compositor patches moved from the forks of mutter, KWin, Hyprland
  and aquamarine into `patches/` in this repository, as one patch series
  per upstream release series plus one for upstream main.
  `patches/weaselway-patches.py` maintains them, and `patches/README.md`
  explains how. `distro/install.py` and the flake pick the series that
  covers the installed compositor version. A daily workflow ports the
  series to new upstream releases and opens a pull request, or an issue
  if a patch no longer applies. The forks are archived.
- `docs/VIEWER.md` lists the viewer's options and hotkeys.
- `distro/install.py` stops and disables an enabled display manager, such
  as GDM on Fedora 45. Its login screen took seat0 (the set of input and
  display devices of the local session), so the desktop showed but clicks
  did not reach it. On an existing install, run
  `sudo systemctl disable --now display-manager.service` and restart WSL.
  (By goshitsarch-eng, #15.)
- `distro/install.py --desktop gnome` installs ibus, which GNOME Shell
  starts at login for input methods. (By goshitsarch-eng, #15.)
- The desktop shortcut from `ww-install-viewer-link` shows its console if
  sudo needs a password, so you see the prompt of `ww-start-session`.
  Before, the console started minimized and a double click seemed to do
  nothing. Where sudo needs no password, as on the NixOS images, it still
  starts minimized. Run `ww-install-viewer-link` again to update the
  shortcut. (By goshitsarch-eng, #15.)
- `ww-start-viewer` finds the viewer that `distro/install.py` installs also
  when it runs outside a login shell, for example with
  `wsl -d <distro> -- ww-start-viewer`. (By goshitsarch-eng, #15.)
- `ww-start-session` keeps `GALLIUM_DRIVER` and `LIBVA_DRIVER_NAME` if they
  are set. `GALLIUM_DRIVER=llvmpipe ww-start-session` runs the session on
  Mesa's CPU renderer, for example to tell a d3d12 problem from another
  one. (By goshitsarch-eng, #15.)

## v1.12.2 - 2026-12-07

- `distro/install.py` supports Fedora 45, with GNOME or Plasma.
- `distro/install.py` rebuilds the distro's own Mesa package from
  weaselway's Mesa fork, instead of installing a second Mesa to
  `/opt/weaselway/mesa`. Running it removes that directory. The packages
  for drivers weaselway does not build, such as OpenCL and the Vulkan
  drivers for other GPUs, are removed.
- `distro/install.py` holds the rebuilt Mesa and compositor packages, so
  distro updates no longer replace them with unpatched ones. Run the script
  again to update them to the distro's current versions.
- The mouse moves again with the viewer option `/mouse:relative`. Since
  FreeRDP 3.34.1, the viewer held the cursor but never switched to relative
  mode, so it sent no motion. `distro/install.py` uses viewer v1.8.1, which
  has the fix.
- Chromium and other GL apps no longer show flickering or stale areas on
  niri. niri sometimes drew a frame before the GPU had finished it, because
  the app's fence (its "frame done" signal) could not be attached to the
  buffer. Mesa now hands out buffers that can carry the fence.
- Mesa carries 10 more fixes from upstream Mesa for the d3d12 (OpenGL) and
  dzn (Vulkan) drivers and their shader compiler. OpenGL tessellation
  shaders with per-patch values no longer overflow the stack. D3D12 no
  longer rejects tessellation pipelines where the control shader writes
  more components than the evaluation shader reads. Polygons drawn as lines
  or points (`glPolygonMode`) read flat-shaded values correctly. A CPU
  write to a buffer waits for a GPU copy into that buffer to finish. dzn
  reports a lost GPU as `VK_ERROR_DEVICE_LOST` instead of an unknown error,
  and clears of multisampled images with extended usage no longer corrupt
  values.

## v1.12.1 - 2026-12-06

- Copying formatted text in the guest, such as part of a web page, puts
  plain text into the Windows clipboard. Before, Windows got the HTML
  source as text ([#12](https://github.com/weaselway/weaselway/issues/12)).
  The viewer takes two fixes from upstream FreeRDP for this.
- The viewer is built on FreeRDP 3.34.1 instead of 3.33.1.
- The installer uses viewer v1.8.0, which brings the two changes above.

## v1.12.0 - 2026-12-05

- Mesa carries 14 fixes from upstream Mesa for the d3d12 (OpenGL) and dzn
  (Vulkan) drivers and their shader compiler. They fix wrong shader output
  for 64-bit arrays and tessellation shaders that use atomics, a race on
  buffer state between threads, and crashes when memory runs out. dzn also
  turns on bindless descriptors (shaders index resources from one large
  table) for the Vulkan 1.2 descriptor indexing features.
- `DEBUG=1 ww-start-viewer` prints the viewer's log in a terminal that
  `wsl.exe` opened, such as Windows Terminal. Before, the log showed only
  when the output went to a file or a pipe.
- Frame pacing at 120 Hz works on monitors whose driver does not wait for
  the vblank (the moment the monitor starts a new frame), such as the Intel
  Arc 140V. The viewer measured no time left before the vblank there, and
  weaselwayd kept moving its frame timing, which dropped about two frames
  per second. The viewer now takes the vblank timing from the Windows
  desktop compositor (DWM) on such monitors.
- The guest's vblank runs at the monitor's measured refresh rate. Windows
  reports a rate that can be off by about 100 ppm (60.048 Hz instead of
  60.055 Hz on an Intel HD 630), so the guest's frames drifted against the
  monitor's and weaselwayd had to move them every second or two. The viewer
  now measures the real period over 10 s and sends it; weaselwayd uses it
  only when two measurements in a row agree and it is within 1% of the
  reported rate. weaselwayd also moves the frames in smaller steps (at most
  1 ms per step, spread over several frames), which drops fewer frames at
  120 Hz after the load changes. Needs dxgdrm 1.4 and the new viewer;
  otherwise the timing works as before.
- The installer uses dxgdrm v1.6.0 and viewer v1.7.0, which bring the
  frame pacing changes above.

## v1.11.1 - 2026-12-04

- KWin runs its compositing and commit threads at realtime priority, as on
  a normal Plasma install. Before, its commits could wait behind other
  processes, such as the file indexer, and miss the vblank.
- dxgdrm applies a compositor's page flip in the compositor's own thread
  when it can, instead of in a kernel worker that could start too late. In a
  fullscreen load test with Plasma, together with the change above, frames
  that slipped by one refresh went from 4-23 to 2-6 per 40 s.
- The installer uses dxgdrm v1.5.2, which brings the two dxgdrm changes
  above and the textures the viewer shares over VAIL.
- The installer uses viewer v1.6.1, which brings the viewer changes
  below.
- weaselwayd frees the viewer's VAIL textures as soon as the viewer
  disconnects. Before, it kept two screen-sized textures per output in GPU
  memory until the next viewer connected.
- dxgdrm frees a texture that the viewer shared but nobody took 10 s after
  the share. Before, it stayed in GPU memory until the next share.
- dxgdrm v1.5.0 crashed while loading on CPUs with IBT (Indirect Branch
  Tracking, a CPU check on indirect calls that the WSL kernel turns on).
  v1.5.1 loads there.
- Fewer skipped frames under load. The compositor's next frame no longer
  waits for weaselwayd to wake up when weaselwayd is ready for it. In a
  fullscreen load test with Plasma, page flips that waited past the vblank
  for weaselwayd went from 12 to 0-2 per 40 s.
- The installer works on Arch again. Arch's SDL 3.4.22 broke the build of
  the patched FreeRDP package, so the installer now applies upstream
  FreeRDP's fix.
- Mesa 26.2.8. Images on nixos-unstable stay on Mesa 26.3.1 and get the
  dzn, d3d12 and VA fixes that 26.2.8 brings.
- Hardware video decoding (VA-API) works in more players and for more
  videos. Firefox decodes in hardware when its media sandbox is off,
  instead of falling back to software. GStreamer hands decoded frames to
  the display without copying them, so 1080p60 H.264, HEVC and VP9 play at
  60 fps without dropped frames. mpv no longer crashes when it starts
  VA-API decoding, and it shows 10-bit video through the dma-buf path.
  VP9 videos smaller than 64x64 decode in hardware, and VP9 videos with
  chroma quantizer deltas get the right colours. On an Intel HD 630, HEVC
  videos that change their stream parameters no longer hang the decoder.
- mpv's `--vo=gpu-next` works on NVIDIA GPUs. It failed with
  `VK_ERROR_OUT_OF_HOST_MEMORY` when ending a command buffer.
- `ww-start-viewer /hotkey-mod:lctrl+lalt` changes the keys you hold for
  the viewer's hotkeys, which are Right Shift+Right Ctrl by default. It
  takes `lctrl`, `rctrl`, `lshift`, `rshift`, `lalt`, `ralt`, `lwin` and
  `rwin`, joined by `+`. The images and the installer now use viewer
  v1.5.1, which adds the option.
- Frames stay on the GPU. The viewer shares two GPU textures per window
  with the WSL VM, and weaselwayd draws each finished frame into one of
  them on the GPU. Before, weaselwayd read every frame back into shared
  memory, which took about 10 ms per frame at 2560x1440 on an Intel HD
  630. It needs no
  service and no administrator rights. It also works when the desktop
  renders on a GPU without the display, such as a laptop's NVIDIA GPU; the
  viewer then copies each frame through system memory.
  `ww-start-viewer -sdl-vail` turns it off for one run. This needs a new
  viewer and dxgdrm 1.3.
- When the first frame arrives, the viewer shows for four seconds how
  frames reach it: "GPU sharing: zero copy over VAIL" in green, or in
  yellow GPU sharing copied from another GPU or "Shared memory". It shows
  the message again when that changes. This needs a new viewer.
- The viewer's stats overlay (`/sdl-show-stats`) no longer makes the
  desktop skip frames. It was drawn on the thread that shows the frames
  and held it up for about 30 ms twice a second. With the texture sharing
  above, that cost about two frames a second. The overlay's graphs now update
  ten times a second instead of twice. The GPU now draws the overlay's
  card and shadow, so each update takes about 4 ms of CPU time instead of
  32 ms. This needs a new viewer.
- `ww-start-session` without `--adapter` uses the GPU from
  `weaselway.adapter`, or the default one, even after an earlier session
  was started with `--adapter`. GNOME and Plasma copied the adapter into
  the user's systemd manager, and later sessions kept it.

## v1.11.0 - 2026-11-27

- GNOME's hot corner works in a fullscreen viewer: pushing the mouse into
  the top-left corner opens the overview. GNOME waits for the pointer to
  push against the edge, and the Windows cursor stops there, so the viewer
  now sends that push. This needs a new viewer.
- `ww-start-viewer /mouse:relative` captures the mouse and keyboard while
  the viewer has the focus and sends the mouse's motion as it is, for games
  and 3D views. The cursor stays visible where the desktop's pointer is.
  Right Shift+Right Ctrl+G releases it, and a note at the bottom of the
  window shows while it is released. This needs a new viewer.
- The viewer's notifications, such as "Mouse and keyboard captured", fade
  and slide in and out instead of appearing at once. This needs a new
  viewer.
- `ww-start-viewer /sdl-touchpad-raw` (experimental) forwards every finger on
  the touchpad, not only gestures of three or more, so the desktop handles
  pointer motion, taps and scrolling as on a Linux laptop.
  Right Ctrl+Right Shift+T turns it off and on. This needs a new viewer.
- Touchscreen input, and touchpad input with `/sdl-touchpad-raw`, reaches
  the desktop as often as the device reports it, instead of about 32 times
  a second, so dragging and scrolling with fingers move smoothly. This
  needs a new viewer.
- `nix/cosmic-comp-1.11-mode-changes.patch` makes the COSMIC desktop follow
  the size of the viewer window. The images do not apply it; the README
  shows how to run COSMIC with it.
- dxgdrm v1.4.1 adds WSL kernel 6.18.64.1, which Microsoft published on
  2026-11-23. No WSL release ships it yet; once one does, the NixOS images
  and the installer can load dxgdrm on it.
- Installs on Ubuntu and Arch get viewer v1.5.0. It is the new viewer that
  the hot corner, mouse capture, notification, touchpad and touch entries
  above need.

## v1.10.0 - 2026-11-25

- When an application in the session asks the desktop not to sleep or not
  to blank the screen, such as a video player or a download manager, the
  viewer asks Windows the same. Windows then does not go to sleep, and
  keeps the display on unless it is locked. This works with GNOME, Plasma
  and logind inhibitors (`systemd-inhibit`), and needs a new viewer.
- The NixOS Plasma image and the installer's Plasma now include
  PowerDevil, Plasma's power management, so Plasma's power settings work.
- Plasma no longer locks or turns off the screen when idle, and GNOME no
  longer goes idle; Windows locks and turns off the monitor instead.
  `weaselway.idle.leaveToWindows = false` on NixOS and
  `install.py --no-leave-idle-to-windows` bring back the desktops' own
  defaults.
- Mouse pointers with soft edges, such as the Bibata cursor themes, no
  longer show a gray fringe around their outline. weaselwayd and the viewer
  each darkened the edge pixels; both are fixed, so the full fix needs a
  new viewer.
- Installs on Ubuntu and Arch get viewer v1.4.0, built on FreeRDP 3.33.1.
  It is the new viewer that the sleep and cursor entries above need.

## v1.9.1 - 2026-11-23

- The RDP connection between the viewer and weaselwayd no longer uses TLS.
  It never leaves the machine, and the viewer ignored the certificate, so
  TLS protected nothing. weaselwayd no longer generates a certificate at
  startup and no longer needs libcrypto.
- The images build the viewer on FreeRDP 3.33.1. Installs on Ubuntu and
  Arch keep viewer v1.3.0.
- Images on nixos-unstable, where Mesa is 26.3, build the Mesa fixes on
  Mesa 26.3.1 instead of 26.3.0.
- d3d12 takes a lock when it allocates and frees sampler descriptors. GL
  apps create samplers on their own thread while Mesa's driver thread
  frees deleted ones into the same pool, so a sampler could end up with a
  descriptor that was still in use.

## v1.9.0 - 2026-11-20

- Viewer v1.3.0 for installs on Ubuntu and Arch, with the viewer changes
  below.
- Several monitors: `ww-start-viewer /sdl-windows:2` shows the desktop as two
  monitors, each in a window of its own that can sit on a different Windows
  monitor. Up to four work. Right Shift+Right Ctrl+N opens one more window,
  Right Shift+Right Ctrl+X closes the focused one. dxgdrm has four outputs
  for it, and weaselwayd reads back and sends each one on its own.
- With several monitors, the pointer lands where it is in the viewer's window
  when the desktop gives the monitors different scales, or arranges them
  differently from the viewer's windows, as Plasma and Hyprland do.
- With several monitors, moving the pointer fast from one viewer window to
  the other no longer opens GNOME's overview. The viewer sent the pointer to
  the top left corner for a moment.
- GNOME patches mutter so that each monitor is drawn with a viewport inside
  its framebuffer. With several monitors, Intel HD/UHD 620/630 GPUs left
  trails of dragged windows on all but the rightmost monitor.
- d3d12 reuses idle textures instead of allocating a new one every frame,
  which made GTK's GL renderer slow. `eglExportDMABUFImageMESA` works on GL
  textures that were not created as shared.
- GTK 4 apps that draw with GL, such as Video Player and Resources, no
  longer flicker with wrong icons, text in place of icons, or black boxes.
  d3d12 freed texture descriptors without taking the lock that guards them,
  so two textures could end up sharing one descriptor.
- dzn gains `fullDrawIndexUint32`, `dualSrcBlend` and
  `VK_KHR_swapchain_mutable_format`, and blends correctly with MIN and MAX.
- The laptop's battery shows in GNOME's quick settings and Plasma's battery
  applet. Hyper-V already passed it into WSL; the image now runs UPower to
  read it. UPower takes no action on a critical battery, Windows does.
- With NumLock on, touchpad gestures that Windows turns into arrow keys typed
  8, 4 or 6 in the desktop. They send the arrow keys now (#8).
- The viewer's stats overlay (`/sdl-show-stats`) draws a bar per frame with
  the time each stage took, and one with the time since the frame before,
  scaled to the monitor's refresh rate. It shows the latency from a frame's
  arrival to its display, late and dropped frames, and how evenly frames
  arrive. With several monitors, each window shows its own numbers.
- Viewer hotkeys: Right Shift+Right Ctrl+A turns the stats overlay on and
  off, Right Shift+Right Ctrl+P outlines the regions each frame updates, and
  Right Shift+Right Ctrl+H lists all hotkeys. The viewer says when the
  keyboard grab changes, and shows each window's monitor number after a
  window is opened or closed.
- `weaselway.viewer.copyTo = "/mnt/c/work"` makes `ww-start-viewer` copy
  the viewer and its DLLs to `C:\work\<hash>\` and run it from there,
  instead of from the store over `\\wsl.localhost`. `<hash>` is the store
  hash of the viewer build.
- The desktop no longer offers to suspend, or suspends when idle. Windows
  suspends the machine.
- X11 applications work in a session started after `nixos-rebuild switch`.
  The switch mounted WSLg's read-only `/tmp/.X11-unix` again when no session
  was running.

## v1.8.0 - 2026-11-16

- Mesa 26.2.7. Images on nixos-unstable, where Mesa is 26.3.0, get the same
  fixes on Mesa 26.3.0.
- dzn reports Vulkan 1.3 on GPUs with Shader Model 6.6. It gains demote,
  terminate_invocation, zero_initialize_workgroup_memory, image_robustness,
  pipeline_creation_feedback, maintenance4, extended_dynamic_state 1 and 2,
  inline_uniform_block and vulkan_memory_model.
- d3d12 GL fixes from a GL CTS run: tessellation and geometry shader
  primitive counts, binding slots and ranges, stencil copies of array
  layers, clip and cull distances.
- dzn imports fds and orders timeline syncobjs correctly on dxgdrm.
- VA-API: all VADisplays of a process share one lock.
- `distro/install.py` replaces `ubuntu/install.sh` and installs weaselway on
  Ubuntu, Arch Linux and CachyOS (Arch support by Jexelus, #10). It asks for
  the desktop (`--desktop gnome|kde|hyprland`), for Flatpak support
  (`--flatpak`) and for Bluetooth (`--bluetooth`), or takes them as options.
  It rebuilds the distro's mutter, KWin or aquamarine and Hyprland with the
  same patches as the NixOS image, and on Arch FreeRDP with the PCM fix. See
  `distro/README.md`.
- With `--flatpak` the installer builds weaselway's Mesa as a local Flatpak
  GL extension for the `25.08` and `26.08` runtimes, so Flatpak apps such as
  Flathub's Chromium and Firefox render on the GPU. It no longer adds the
  xtradeb PPA or Mozilla's repository on Ubuntu. Existing installs keep them
  until you remove `/etc/apt/sources.list.d/mozilla.sources`,
  `/etc/apt/preferences.d/{xtradeb,mozilla}` and run
  `sudo add-apt-repository -r ppa:xtradeb/apps`.
- Releases carry the Bluetooth modules with rfkill as
  `wsl-bluetooth-<kernel>.tar.gz`, for `distro/install.py --bluetooth`.
- GNOME no longer hangs when WSL's vgem device is announced again, for
  example when another distro starts in the same WSL VM. mutter closed its
  own display connection and spun at 100% CPU with a black viewer.
- weaselwayd shows "Screen is off" while the compositor has the display off,
  for example when the desktop blanks the screen after idling. The viewer
  kept the last frame before.
- `ww-start-viewer` passes `/sdl-allow-screensaver`, so Windows can turn the
  monitor off again while the viewer runs. It stayed on before, even with
  Windows locked.
- A "Remote Desktop Microphone" no longer stays behind in PipeWire after
  each viewer reconnect.
- weaselwayd no longer leaks a file descriptor (an eventfd) per viewer
  session.
- The "Remote Desktop Microphone" comes back after PipeWire restarts, also
  while the client sends no samples.

## v1.7.1 - 2026-11-10

- `weaselway.usbip.devices` keeps the listed USB devices (by VID:PID)
  attached from Windows with usbipd-win, also after they are plugged in
  again. The service is only installed when the list is not empty.
- PipeWire: the quantum is capped at 512 frames. Browsers asked for 2048, and
  the viewer plays each block as it arrives, so their audio popped.

## v1.7.0 - 2026-11-10

- `weaselway.bluetooth.enable` loads Bluetooth modules rebuilt with rfkill
  for every supported WSL kernel. WSL's kernel has no rfkill, so GNOME hid a
  working adapter. Realtek Bluetooth firmware is included, so common USB
  sticks (Realtek, Barrot, Actions, CSR clones) work.
- `vhci_hcd` is loaded at boot, so `usbipd attach --wsl` works on NixOS,
  where usbipd could not find `modprobe`.
- WSL kernel 6.18.58.1 (WSL 3.0.5), with dxgdrm v1.3.2.
- The kernel trees dxgdrm builds against come from the new
  [wsl-kernel](https://github.com/weaselway/wsl-kernel) flake, which pins its
  own nixpkgs, so nixpkgs updates no longer rebuild them.
- Mesa: `eglExportDMABUFImageMESA` fails with `EGL_BAD_ALLOC` when d3d12
  cannot share the texture, instead of returning success without fds. GTK 4
  apps (ptyxis, for example) closed one of their own fds after that, which
  flooded the next terminal with garbage and dropped pasted text.
- Mesa: d3d12 waits for GPU writes to every buffer presented without a fence,
  even after the process exported a fence for another one. Imports smaller
  than their dma-buf are copied once per batch instead of before every draw.
  The software EGL device reports the dxgdrm node only when d3d12 runs, and
  llvmpipe on surfaceless and device displays uses drisw again. When GL and
  Vulkan both load, each keeps its own context priority. dzn signals its
  queue fence when a submit fails halfway, and its sync thread no longer
  blocks queue teardown on a point that never comes.
- Mesa: d3d12 keeps the driver's compiled pipeline states in the Mesa shader
  cache, so a program's second start skips most of the Windows driver's
  shader compile (on Intel HD 630 a new state drops from about 16 ms to
  3 ms, a large shader from 1.4 s to 0.4 s). Off on NVIDIA, whose driver
  crashes when asked for the blob; `MESA_D3D12_PSO_CACHE=0/1` overrides. Two
  fixes in the shader compiler: the last varying slot is compared, and a
  failed sysvalue allocation no longer leaks.
- dxgdrm v1.3.1: sync files from dzn no longer signal before the GPU work is
  done. `PRIME_FD_TO_HANDLE` accepts only dxgkrnl shared resources. A
  process that only opens the card node no longer counts as a compositor
  taking over. A failed `GET_FRAME` keeps the damage for the next call.

## v1.6.0 - 2026-11-09

- Mesa with dzn presenting through dma-bufs, and dxgdrm v1.3.0.
- Module: `libz.so.1` for Intel's WSL driver.
- ADRs for dma-buf presentation, preemption limits and CPU priority.

## v1.5.0 - 2026-11-05

- Mesa 26.2.6, linked statically against LLVM.
- Mesa: dxgkrnl context priorities, write-back upload heaps, exportable VA
  surfaces for Chromium, dzn write-back host-visible memory on UMA GPUs, and
  a fix to dzn adapter enumeration.
- FreeRDP 3.33.0 and viewer v1.2.0.
- weaselwayd: dxgdrm's vblank lines up with the viewer's monitor, a frame is
  acknowledged before its readback is issued, all threads run at nice -11
  and request high GPU priority. `egl-load` generates GPU load for testing.
- Full preemption is set when the session starts.
- Images are built and cached on nixos-unstable too.
- Ubuntu: dxgdrm v1.2.2 and viewer v1.2.0.

## v1.4.1 - 2026-10-30

- weaselwayd: FreeRDP ExtSecurity off, the viewer failed logon with FreeRDP
  3.32.
- Ubuntu 26.04 install script: no snapd, Chromium from the xtradeb PPA,
  Firefox from Mozilla's apt repository.

## v1.4.0 - 2026-10-14

- The refresh rate follows the monitor the viewer is on.
- Hyprland follows the window size and gets a hardware cursor.
- Readback through a compute shader where the GPU has ES 3.1.
- WSL kernel 6.18.54.1: dxgdrm v1.2.0, VA-API on dxgdrm, no card0.
- Scripts moved to `bin/`.

## v1.3.0 - 2026-10-08

- Plasma is enabled with its stock option, one desktop per system.
- The networking setup is left to the GNOME image.
- PipeWire applies the sink volume to the forwarded monitor.

## v1.2.0 - 2026-10-08

- A Plasma image next to the GNOME one. The custom system image is gone.
- The session runs on tty7 and keeps the distro running while it lasts. It
  no longer has to be the first distro.
- Clipboard sharing with KWin through `ext-data-control-v1`.
- The viewer returns once it is running (`DEBUG=1` keeps it in the
  foreground).
- The images set the password `nixos`, for the lock screen.
- Architecture decision records in `docs/adr`.

## v1.1.0 - 2026-10-06

- The KMS session is the default: weaselwayd presents the virtual KMS
  display to the viewer over RDP, so any compositor with a KMS backend works.
  The Ubuntu setup is dropped.
- weaselwayd: audio, clipboard sharing with Windows, damage-only frames,
  fence-paced readback, a "No compositor running" placeholder.
- Custom sessions for other compositors.
- Commands carry a `ww-` prefix.
- A desktop shortcut for the viewer.
- dxgdrm v1.1.0, support for the 6.18.40.1 WSL kernel.

## v1.0.0 - 2026-10-02

- First release: a NixOS-WSL image running GNOME on mutter's RDP backend,
  with the patched Mesa, mutter and FreeRDP fetched from the weaselway forks.
- Windows viewer shipped in the image, audio and microphone through
  PipeWire, touchpad gestures, clipboard.
- Binary cache on weaselway.cachix.org.
