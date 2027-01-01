# Weaselway reference

This document describes how weaselway is put together: the path a frame takes, where each component
comes from, what the NixOS module configures and why, and how to build and debug the image. It is
for people who work on weaselway. For installation and day-to-day use, see the [README](README.md).

## Architecture

<!-- IMAGE: optional. If the Mermaid diagram below renders too small on GitHub,
     export it as an SVG (docs/images/frame-path.svg) and link that instead. -->

```mermaid
flowchart TD
    comp["compositor (mutter, KWin, sway, ...)<br/>on its KMS backend"]
    dxgdrm["dxgdrm<br/>KMS + render node"]
    input["/dev/input/event*<br/>(uinput)"]
    wwd["weaselwayd"]
    audio["PipeWire<br/>(audio)"]
    viewer["sdl-freerdp.exe<br/>(Windows)"]

    comp -- "gbm + EGL (Mesa d3d12)" --> dxgdrm
    dxgdrm -- "commit: buffer, damage,<br/>cursor, mode" --> wwd
    wwd -- "frames in shared GPU textures,<br/>or in shared memory" --> viewer
    viewer -- "RDP on a vsock: input,<br/>layout, refresh rate, vblank timing" --> wwd
    wwd -- "creates uinput devices" --> input
    input -- "libinput" --> comp
    wwd <--> audio
```

The compositor runs on its regular KMS (kernel mode setting, the Linux interface for driving
displays) backend and has no knowledge of Windows. Mesa's d3d12 driver renders its frames on the
GPU that Windows exposes to WSL. weaselwayd takes each finished frame from dxgdrm and hands it to
the viewer, a Windows build of FreeRDP. The two talk RDP over a vsock (a socket between the VM
and Windows), which carries input, audio, the clipboard and the viewer's monitor layout.

### The virtual display

dxgdrm is a kernel module that presents a virtual display with four outputs. Each is a CRTC (the
display controller that scans a buffer out), a primary plane with `FB_DAMAGE_CLIPS` (the changed
rectangles of each frame), a cursor plane with a hotspot, and a connector. Output 0 is connected
from the start; weaselwayd connects the others when the viewer has more than one monitor.

Each output is a monitor of the viewer's layout and is kept apart from end to end: its own mode,
vblank and flip pacing in dxgdrm, its own frame state, shared textures and gfxredir pool in
weaselwayd, and its own window in the viewer. Output `i` is monitor `i` of the layout, gfxredir
window `i` and pool `i + 1` ([0037](docs/adr/0037-one-gfxredir-window-per-output.md)).

The scanout buffers are D3D12 textures. weaselwayd waits for a commit on the dxgdrm node and
imports the buffer into its own GL context, which also runs on Mesa's d3d12 driver.

The primary planes take 8-bit and 10-bit formats. weaselwayd gives each output an EDID (the data
block a monitor uses to describe itself) through `DXGDRM_SET_MODE`. While Windows has HDR on for the
monitor the viewer's window is on, the EDID offers HDR10 with that monitor's colours and luminance,
which the viewer reports in a `HDR_INFO` message. The desktop then offers its HDR switch. Each frame
carries the colour tag the compositor set on the connector (`Colorspace` and the transfer curve in
`HDR_OUTPUT_METADATA`), and the viewer sets its swap chain to match: HDR10, BT.2020 with gamma 2.2,
or sRGB ([0042](docs/adr/0042-hdr-follows-windows.md), dxgdrm 0027).

While no compositor owns the display, the viewer gets a screen with "No compositor running". While
the compositor has the display off, it gets "Screen is off"
([0026](docs/adr/0026-placeholder-without-a-compositor.md)).

A KMS compositor needs a logind session on `seat0` that owns the devices. `ww-start-session`
creates one by running the compositor in a transient system unit with a PAM (the Linux login
framework) session, as a display manager would.

### Frames in shared GPU textures

By default the frames stay on the GPU ([0039](docs/adr/0039-gpu-buffers-over-vail.md)). The
viewer makes the textures that the frames end up in, and shares them with the VM over VAIL, the
part of dxgkrnl (the Windows GPU driver behind WSL's `/dev/dxg`) that passes GPU objects between
Windows and the VM.

For each output, weaselwayd tells the viewer the size and the host adapter its GPU work runs on,
in a `VAIL_TARGET` message on the viewer's own channel, `Weaselway::Display`. The viewer makes two
Direct3D 12 textures on that adapter, always in the 10-bit `R10G10B10A2` format, and shares each with the VM through `D3DKMTDuplicateHandle`,
which returns a token. weaselwayd trades the tokens with dxgdrm for file descriptors of the
textures and imports them into its GL context.

For each frame, weaselwayd copies the damaged region from the scanout buffer into the texture the
viewer does not show, waits for the GPU, and names that texture and the damage in a
`VAIL_PRESENT`, with the frame's colour tag. The viewer draws from that texture from then on, and acknowledges once it no
longer reads the other one. weaselwayd reads nothing back.

When the frames are rendered on another adapter than the one the viewer draws on, for example a
laptop's NVIDIA GPU, the viewer makes the textures on the rendering adapter. It then copies each
frame to its own adapter through a buffer in system memory.

### Frames of wulkan

With `weaselway.wulkan.enable`, the desktop renders through
wulkan instead of d3d12 ([0043](docs/adr/0043-render-through-wulkan.md)): Mesa's Venus and Zink in
the distro, and the Windows Vulkan driver in `wulkan-host.exe`. wulkan's kernel module takes
dxgdrm's place and has a virtual display of its own.

The compositor's scanout buffers are then Direct3D 12 textures of `wulkan-host.exe`. weaselwayd
sends the viewer the number of the texture, the damage and the colour tag in a `HOST_PRESENT`
message. The viewer opens the texture by its name, `Local\wulkan-<number>`, and draws from it.
Nothing is copied before that.

### Frames in shared memory

The frames go through shared memory in the gfxredir format (the frame format of WSLg's RDP
extension) whenever the GPU textures are not available: with the viewer's `-sdl-vail`, with
dxgdrm older than 1.3, for dumb buffers (buffers the compositor draws with the CPU), for the
placeholder screens, and after any failure of the shared textures, for the rest of the
connection.

weaselwayd then reads the damaged region back into a pixel buffer, with a compute shader where the
context has OpenGL ES 3.1 and with `glReadPixels` otherwise
([0007](docs/adr/0007-damage-readback-paced-by-the-client.md)). It copies the pixels into a
gfxredir buffer in the shared memory that the viewer maps. SDR frames use 8-bit `ARGB_8888`; HDR and
wide-colour frames use one of two weaselway formats with 10 bits per channel, which only the compute
readback can fill. The viewer opens that memory as a
Direct3D 12 heap and copies the damaged rectangles on the GPU into the texture it draws. Layouts
it cannot open that way go through a CPU copy.

### Frame pacing

weaselwayd acknowledges each frame to dxgdrm, and dxgdrm withholds the compositor's page-flip event
until then and completes it on its next virtual vblank. weaselwayd holds the acknowledgement back
while it owes damage that it cannot pass on yet: the output's previous readback or present is
still in flight, or the viewer holds every buffer of the pool. A slow viewer therefore slows the
compositor down, and frames do not queue up.

The acknowledgement goes out before the readback is issued, and with nothing owed, weaselwayd
acknowledges the next frame in advance. The compositor commits only about a millisecond before
the vblank, and waking weaselwayd up can take longer than that.

The viewer reports three things about the monitor each window is on, on `Weaselway::Display`:

- its refresh rate, which weaselwayd uses as the mode's rate
  ([0029](docs/adr/0029-refresh-rate-from-the-viewer.md));
- its real refresh period, measured over 10 s, at which dxgdrm then runs the vblank, since the
  rate Windows reports can be off by about 100 ppm
  ([0031](docs/adr/0031-vblank-phase-from-the-viewer.md));
- how long before that monitor's vblank each frame was ready. weaselwayd shifts dxgdrm's vblank to
  keep this at about 3 ms (same ADR).

The size of each screen follows its viewer window: weaselwayd sets the output's mode on dxgdrm,
and the compositor sees a hotplug event.

### Input

The viewer's keyboard, mouse and touchpad become uinput devices (input devices created from user
space), which libinput handles like any others
([0008](docs/adr/0008-input-through-uinput.md)). The viewer sends sizes, positions and mouse
events in physical pixels, whatever scale Windows uses.

A pointer position is a point in the viewer's desktop. weaselwayd finds the output it is on and
moves the uinput pointer, whose absolute axes span all outputs, to the same spot on that output.
The compositor maps those axes onto its logical layout (where it placed the outputs, in units
that already include each output's scale). weaselwayd reads that layout as a Wayland client with
`xdg-output`, which mutter, KWin and the wlroots compositors offer. The output named `Virtual-N`
is dxgdrm output N-1. Until the compositor has reported every output, weaselwayd places them at
the viewer's positions with the size of their mode.

Windows stops the cursor at the edge of the screen, so pushing on past the edge (GNOME's hot
corner) reaches the session as RDP relative mouse events. The viewer reads them from Raw Input,
and weaselwayd writes them to a second, relative uinput pointer. With `/mouse:relative` the viewer
sends all motion that way. weaselwayd then reports where the pointer went, from the cursor plane
of the output it is on, and the viewer holds the Windows cursor at that spot.

With `/sdl-touchpad-raw` the viewer sends every touchpad contact, not only gestures of three or
more fingers, and libinput moves the pointer with them. weaselwayd reports the position the same
way while fingers move it.

Normally the viewer makes the cursor plane's image the Windows cursor, which Windows draws at the
mouse with the plane's hotspot (the pixel of the image that points). niri never sets the hotspot,
so dxgdrm reports 0,0 and Windows draws such a cursor shifted right and down by its real hotspot.
With `/sdl-draw-cursor` the viewer draws the image itself instead, on its swap chain, where the
plane is ([0041](docs/adr/0041-viewer-draws-the-cursor.md)). weaselwayd sends the position on the
`wwdisplay` channel on every move of the plane.

### Clipboard

The clipboard needs the compositor's cooperation, and no protocol for it exists that every
compositor implements. weaselwayd runs two backends and uses the one that finds its compositor
([0009](docs/adr/0009-clipboard-backends.md)):

- With mutter, it uses the D-Bus interface that gnome-remote-desktop uses
  (`org.gnome.Mutter.RemoteDesktop`). It creates a session object with the clipboard enabled and
  never starts it, so gnome-shell shows no screen-sharing indicator.
- With KWin and the wlroots compositors, it is a Wayland client with `ext-data-control-v1`. It
  watches `$XDG_RUNTIME_DIR` for `wayland-*` sockets and connects to the first compositor that
  offers the protocol. mutter does not offer it and is left alone. The layout for the pointer is
  read over a second connection, found the same way (`wayland-watch.c`), because it also needs
  mutter.

Text, HTML and images are converted between Windows clipboard formats and MIME types.

## Components

The NixOS image takes everything from the flake.

| Component | Source | Where it runs |
|---|---|---|
| Mesa with the d3d12 changes | `weaselway/mesa`, the branch for nixpkgs' Mesa (see [Repositories](#repositories)) | user distro (`/run/opengl-driver`) |
| dxgdrm kernel module | `weaselway/dxgdrm` flake | user distro kernel, loaded from the store |
| weaselwayd | [weaselwayd/](weaselwayd) in this repo | user distro, as a unit of the user manager |
| mutter | nixpkgs, plus three patches (`patches/mutter`) | user distro (gnome-shell links it) |
| KWin (optional) | nixpkgs, plus a damage patch picked by version | user distro |
| aquamarine, Hyprland (optional) | nixpkgs, plus their patches, picked by version | user distro |
| Windows viewer `sdl-freerdp.exe` | `weaselway/freerdp` flake, `packages.sdl-freerdp` | Windows, started from the store through interop |

[distro/install.py](distro/install.py) sets up the same session on Ubuntu, Fedora, Arch Linux and
CachyOS, see [Other distros](#other-distros).

### The shared-memory share

WSL creates the `wslg` shared-memory device only when GUI applications are enabled, which is the
default (`guiApplications` in `.wslconfig`). The device is virtiofs (a file system shared between
the VM and Windows) with DAX (direct mapping of the host's memory), and nothing in the guest can
create it. The gfxredir frames go through it
([0004](docs/adr/0004-gfxredir-shared-memory-no-codec.md)). weaselwayd needs the share at
startup, also when the frames later go through shared GPU textures. Without it, weaselwayd logs
"the shared-memory share is not mounted" and exits.

WSL's system distro keeps running its own Weston and PulseAudio next to the session. Weston
allocates on the same share and takes its RDP connection on a socket that WSL hands it, so neither
interferes with weaselwayd.

### Values the guest derives

| Value | Source |
|---|---|
| vsock port | fixed: `WEASELWAY_VSOCK_PORT=3389` |
| VM ID | `wslinfo --vm-id -n` |
| shared-memory NT path for the client | `WSL\<VM ID, no braces>\wslg` |
| virtiofs tag | always `wslg` |

Windows matches the shared-memory path case-sensitively. WSL up to 3.0 writes the VM ID in
upper case, WSL 3.1 in lower case, so `ww-start-viewer` checks which of the two exists.

A vsock is a socket between the VM and Windows. The port is set in
[environment.d/10-weaselway.conf](environment.d/10-weaselway.conf). NixOS-WSL has no
`/bin/wslinfo`, so `ww-start-viewer` falls back to `exec -a wslinfo /init --vm-id -n` when
`wslinfo` is not on the `PATH`.

`prep-session.sh` mounts the share at `/run/wsl/virtiofs-mounts/weaselway-wslg`, private, with
`/mnt/wslg-shared-memory` a link to it. The mount is private because WSL unmounts other virtiofs
mounts when the first `wsl.exe` of the other elevation starts.

### Compositor patches

A compositor needs no patch to run on the virtual display. The patches the image carries fix
problems that show up there but are unrelated to RDP. They live in [patches/](patches/README.md)
as one patch series per upstream release series plus one for upstream main, and the overlay
applies the series that covers nixpkgs' version
([0013](docs/adr/0013-compositor-patches-as-nixpkgs-patches.md)):

- mutter: the overview keeps its old size when the stage is resized, which happens whenever the
  viewer's window is resized. A failed device open closed fd 0, which hung GNOME when WSL's vgem
  came back through udev. With several monitors, every view but the last had a viewport past its
  framebuffer, which Intel Gen9's D3D12 driver draws squeezed, leaving trails. The viewport patch
  needs mutter 50.4 or newer.
- KWin: it told the kernel that the whole buffer changed, so every frame was read back in full. The
  first patch sets `FB_DAMAGE_CLIPS`, and leaves the clips out when a plane keeps its buffer, so
  dxgdrm does not take a cursor move for a new cursor image. When only the cursor moves, KWin
  still commits the primary plane again with its current buffer (upstream does this because amdgpu
  gives no valid page flip timestamp for a commit without a plane), and dxgdrm sends each such
  commit to the viewer as a frame. The second patch commits only the CRTC in that case. KWin also
  drew the unchanged cursor again for most moves: its frame loop often ran before the cursor-only
  update, cancelled it, and rendered the cursor layer into a new buffer, which dxgdrm took for a new
  cursor image. The third patch commits the cursor plane at its new position with the buffer it has.
- aquamarine and Hyprland: Hyprland kept the size it started with, because aquamarine ignored new
  modes of a connector that stays connected, and Hyprland tested a larger mode with the last frame's
  smaller buffer, which dxgdrm rejects ([0030](docs/adr/0030-hyprland-follows-the-window-size.md)).
  No image includes Hyprland. The patches apply when a configuration enables it.
- Hyprland, cursor moves: when only the hardware cursor moved, Hyprland drew nothing into its next
  buffer and committed that buffer without damage clips. The kernel reads a new buffer without
  clips as a full-screen update, so dxgdrm sent a full frame to the viewer for each cursor move. A
  second Hyprland patch commits the buffer on screen again in that case; dxgdrm takes the same
  buffer without clips for no change. The series for Hyprland 0.53, 0.55 and 0.57 and for main
  have this patch; 0.54 and 0.56 run without it. aquamarine needs no change for it.
- aquamarine, HDR: aquamarine read a connector's EDID only when it connected, so Hyprland never saw
  the HDR blocks that weaselwayd adds and removes as Windows turns HDR on and off. The patch reads
  the EDID again after each hotplug, and Hyprland applies its monitor rule again when it changed
  ([0042](docs/adr/0042-hdr-follows-windows.md)). The release series up to 0.16 have this patch.
  Upstream main reconnects an output whose EDID changed (commit b17d57d), so the main series
  leaves the patch out.

[distro/install.py](distro/install.py) applies the same patch files (see
[Other distros](#other-distros)). A daily workflow, `update-patches.yml`, ports the series to new
upstream releases and to upstream main with `patches/weaselway-patches.py`. It opens a pull request
for clean ports and an issue with the label `patch-conflict` for a patch that does not apply.

## Repositories

- **weaselway** (this repository): the flake, the NixOS modules, the overlay, the image
  configuration, weaselwayd, the shell scripts and the install script for other distros.
- **mesa**: three branches carry the same commits: `mesa-26.2.8-wsl`, `mesa-26.3.3-wsl` (on the
  26.3.3 tag) and `main` (on upstream main). The overlay builds the branch that matches nixpkgs'
  Mesa with nixpkgs' package definition, because that definition only builds the Mesa release it
  targets. As of 2026-12-28, both nixpkgs inputs have Mesa 26.3 and get `mesa-26.3.3-wsl`. Mesa 27
  or newer will get `main`, and an older nixpkgs stops with an error. `mesa-26.2.8-wsl` is for
  the other distros and the Flatpak extension.
  The release branches also carry the upstream d3d12 and dzn fixes that their tag lacks, listed
  in `wsl-backports.json` on `main`.
  The commits change d3d12 and dzn (Mesa's Vulkan driver on D3D12):
  - scanout buffers on the dxgdrm KMS node, with a GEM handle (the kernel's buffer handle) and a
    linear modifier, and dma-bufs between d3d12 processes: real dma-bufs from dxgdrm that wrap
    the D3D12 shared handles, so a client can attach its fence for compositors without
    linux-drm-syncobj-v1, such as niri (dxgdrm ADR 0021);
  - fences exported as sync_files and DRM syncobjs through dxgdrm, and dzn presenting through
    dma-bufs;
  - dxgkrnl context priorities ([0033](docs/adr/0033-gpu-priority-through-dxgkrnl-contexts.md))
    and write-back upload heaps on GPUs that share memory with the CPU;
  - the driver's compiled pipeline states in the Mesa shader cache, off on NVIDIA, whose driver
    crashes when asked for them. `MESA_D3D12_PSO_CACHE=0` or `1` overrides the default;
  - multiViewport, `VK_EXT_provoking_vertex` and logic ops in dzn, which Blender's Vulkan backend
    needs, and dzn keeping Intel's driver libraries loaded, because a second load of Intel's
    compiler aborts in its LLVM 14;
  - fixes for Chromium, Firefox, dma-buf export to GTK 4 and Intel's video driver. Intel's video
    driver keeps writing to its command buffer through a pointer from before it unlocked the
    buffer, so in a process that decodes video on Intel, Mesa keeps every locked allocation
    mapped until it is destroyed (Mesa `wsl-adr/0021`).
- **dxgdrm**: `main`. It builds against the kernel trees from wsl-kernel. `dxgdrm_drm.h` in that
  repository is the interface that weaselwayd and mesa use.
- **wsl-kernel**: `main`. It provides the prepared WSL kernel trees and `mkModules`, which dxgdrm
  and the Bluetooth modules are built with. The trees use the toolchain the WSL kernel itself is
  built with, the kernel.org crosstool gcc 13.2.0 with binutils 2.41, because the kernel sets
  `CONFIG_MODVERSIONS` (symbol checksums) and rejects a module built with nixpkgs' gcc. The
  configure phase compares the regenerated `.config` with the captured one. References to the
  kernel tree are stripped from the modules; the tree would add about 130 MB to the image. wsl-kernel
  pins its own nixpkgs, so nixpkgs updates do not rebuild the trees.
- **freerdp**: `main`. Its flake provides a Windows cross-compilation dev shell and
  `packages.sdl-freerdp`, which runs `build-freerdp.sh` with the SDL3, SDL3_ttf and OpenSSL archives
  fetched by Nix beforehand. Versions and hashes are read from the script. The commits change the
  SDL3 client:
  - a Direct3D 11 presenter on a render thread;
  - the shared GPU textures for the frames ([0039](docs/adr/0039-gpu-buffers-over-vail.md),
    `-sdl-vail` turns them off), and a note at startup that names the path the frames take;
  - gfxredir buffers copied on the GPU through a Direct3D 12 heap on the shared memory
    (`-sdl-zero-copy` turns that off);
  - the `wwdisplay` channel (`Weaselway::Display`), which reports each monitor's refresh rate and
    vblank timing, trades the shared textures, and receives the session's sleep and idle
    inhibitors;
  - gfxredir with several pools, each window drawn from its own, and `/sdl-windows:<n>`, which
    shows the desktop as n monitors in n windows;
  - touchpad gestures, Alt+F4 sent to the session, and the signed 16-bit PCM fix.
- **mutter**, **kde-kwin**, **aquamarine** and **Hyprland**: archived forks, no longer used.
  The compositor patches moved to `patches/` (see [Compositor patches](#compositor-patches)).
  The `*-wslg` branches of mutter contain the retired RDP backend, from which weaselwayd's RDP and
  audio code was ported.
- **NixOS-WSL**: upstream, used unmodified as a flake input.

## Flake layout

### Inputs

- `nixpkgs` (nixos-26.11) and `nixpkgs-unstable` (nixos-unstable), in one lock
  ([0032](docs/adr/0032-stable-and-unstable-nixpkgs.md)).
- `nixos-wsl` and `freerdp`, which follow `nixpkgs`.
- `dxgdrm`, which does not follow `nixpkgs`. It brings `wsl-kernel` along, and the Bluetooth module
  uses that.

`freerdp` is fetched as `git+https://…?ref=…&shallow=1` and not as a `github:` input. GitHub
tarballs of repositories with `eol=` rules in `.gitattributes` produce different NAR hashes with
different Nix versions, and CI then fails with "NAR hash mismatch". mesa is not an input: the
overlay fetches it with `fetchFromGitHub`, a fixed-output derivation that the Nix version does not
affect ([0015](docs/adr/0015-forks-fetched-with-git.md)).

### Overlay

[nix/overlay.nix](nix/overlay.nix) defines these packages:

- `weaselway-mesa`: nixpkgs' mesa with `src` replaced and the driver list reduced to d3d12,
  llvmpipe, softpipe and zink, plus the `microsoft-experimental` and swrast Vulkan drivers. rusticl,
  teflon, intel-rt and the tools are disabled. LLVM is linked statically: Intel's driver brings its
  own `libLLVM-14`, and with a shared `libLLVM` loaded first, the Intel driver used that library's
  symbols and crashed. `weaselway-mesa` does not replace `pkgs.mesa`. The module passes it to
  `hardware.graphics.package`, so no other package is rebuilt.
- `mutter`: nixpkgs' mutter with the three patches. It replaces `pkgs.mutter`, so gnome-shell links
  it.
- `kdePackages.kwin`: nixpkgs' KWin with the damage patch for its release. It is only built when
  Plasma is enabled.
- `aquamarine` and `hyprland`: nixpkgs' packages with their patches, the Hyprland one picked by
  version. They are only built when a configuration enables Hyprland.
- `weaselwayd`: built from [weaselwayd/](weaselwayd) with its Makefile, against nixpkgs' libglvnd
  and libgbm (which load the patched mesa at run time), `weaselway-freerdp`, and the uapi header from
  the dxgdrm input. The gfxredir server channel is compiled in from
  [weaselwayd/gfxredir](weaselwayd/gfxredir), because distributions build FreeRDP without it.
  weaselwayd is a GLib program with one main loop. It uses GIO for D-Bus and sockets, libpng for
  images on the clipboard, and libwayland-client for the clipboard of compositors other than
  mutter. The build runs `make check`.
- `weaselway-freerdp`: nixpkgs' freerdp plus
  [nix/freerdp-dsp-ffmpeg-pcm-s16.patch](nix/freerdp-dsp-ffmpeg-pcm-s16.patch) before FreeRDP
  3.34.2, which has the fix. Only weaselwayd links it.
- `weaselway-viewer`: `freerdp.packages.<build system>.sdl-freerdp`. The outputs are Windows
  binaries, so the build platform does not matter.
- `weaselway-scripts`: `ww-start-session`, `ww-start-viewer`, `ww-install-viewer-link` and
  `ww-disable-touchpad-gestures`, wrapped with `writeShellApplication`. The wrapper for `ww-start-viewer` sets `WEASELWAY_VIEWER` to the
  executable in the store.

### Modules and configurations

- `nixosModules.weaselway` (also `nixosModules.default`) imports [nix/module.nix](nix/module.nix)
  and [nix/bluetooth.nix](nix/bluetooth.nix) and adds the overlay. See
  [The NixOS module](#the-nixos-module).
- [nix/image-gnome/](nix/image-gnome) and [nix/image-plasma/](nix/image-plasma) each contain a
  `configuration.nix` and a `flake.nix`, which the image ships as its `/etc/nixos`. The image flake
  takes nixpkgs and NixOS-WSL from weaselway's lock and builds the same toplevel as
  `nixosConfigurations.wsl-gnome` or `wsl-plasma`, or their arm64 twins `wsl-gnome-arm64` and
  `wsl-plasma-arm64`. On first boot `nix/image-lock.nix` writes a `hardware-configuration.nix`
  next to them that sets `nixpkgs.hostPlatform`. The hostname is `nixos`, so `nixos-rebuild`
  builds `#nixos`. Switching the image flake to `weaselway.inputs.nixpkgs-unstable` is a one-line
  change, and `wsl-gnome-unstable` and `wsl-plasma-unstable` build the same systems on it.
- The two `flake.nix` files are identical, and the desktop is selected in `configuration.nix`. The
  Plasma one sets `services.desktopManager.plasma6.enable` and `weaselway.session`, and does not install GNOME.
  There are two directories because `wsl.tarball.configPath` takes a source directory and copies
  all of it.
- [nix/image-lock.nix](nix/image-lock.nix) is `nixosModules.image`, imported by both
  configurations. On activation it writes `/etc/nixos/flake.lock` if none exists. The lock pins
  `github:weaselway/weaselway` to the commit being built (`self.rev`, `self.narHash`), with
  weaselway's own lock nested under it. The result is identical to what `nix flake lock` writes for
  that commit (verified against `5d8b960`).
  - The lock cannot be part of the tarball. `wsl.tarball.configPath` is read through
    `lib.cleanSource`, and a generated directory there is an import-from-derivation.
  - A build from a dirty tree has no `self.rev` and ships without a lock.
  - The `narHash` of a git checkout equals that of GitHub's tarball only because weaselway has no
    `.gitattributes`. Adding `eol=` or `export-ignore` rules would break this (see
    [Inputs](#inputs)).

### Outputs

- `packages.<system>`: `weaselway-mesa`, `mutter`, `weaselwayd`, `weaselway-scripts`,
  `weaselway-viewer`, `tarballBuilder-gnome` and `tarballBuilder-plasma`. CI also builds
  `dxgdrm-all`, `gnome-shell`, `gnome-control-center`, `kwin`, `plasma-workspace` and
  `plasma-desktop` from here in jobs of their own (see [CI](#ci)).
- `nixosConfigurations`: `wsl-gnome`, `wsl-plasma`, `wsl-gnome-unstable` and
  `wsl-plasma-unstable`.
- `devShells.<system>.default`: shellcheck and the build dependencies of weaselwayd.
- `checks.<system>`: `shellcheck` runs shellcheck on the scripts with `--severity=error`, and
  `usbipd-auto-attach` runs the doctests of
  [libexec/usbipd-auto-attach.py](libexec/usbipd-auto-attach.py).

## The NixOS module

Most settings in [nix/module.nix](nix/module.nix) work around a specific failure that was observed
on a WSL installation. This section records those failures. The module's options are
`weaselway.enable`, `weaselway.adapter` (the GPU), `weaselway.session` (the default session of
`ww-start-session`), `weaselway.usbip.devices` and `weaselway.idle.leaveToWindows` (no idle
lock or screen off in the desktop, see [ADR 0038](docs/adr/0038-session-inhibitors-reach-windows.md)). [nix/bluetooth.nix](nix/bluetooth.nix) adds
`weaselway.bluetooth.enable`.

### Graphics

- `wsl.useWindowsDriver` adds `libd3d12`, `libdxcore` and `libd3d12core` to
  `/run/opengl-driver/lib`.
- `LD_LIBRARY_PATH=/run/opengl-driver/lib` is set in `environment.sessionVariables` and in
  `/etc/environment.d/05-weaselway-nixos.conf`, which covers the user manager and therefore the
  session. mesa and the Windows drivers call `dlopen` with bare library names, and NixOS has no
  search path on which they would be found. Without the variable, d3d12 fails silently and rendering
  falls back to llvmpipe or kms_swrast. Stock nixpkgs mesa fails the same way. `ww-start-session`
  passes the variable on to the session's unit.
- `weaselway.adapter` sets `MESA_D3D12_DEFAULT_ADAPTER_NAME`, which d3d12 and dzn both read, to a
  substring of the GPU's name. Unset, both take the first integrated adapter, else the first.
- KWin's setcap wrapper is disabled when Plasma is enabled. NixOS's wrappers drop
  `LD_LIBRARY_PATH`, and KWin then cannot create its gbm device. The wrapper's `CAP_SYS_NICE`
  let KWin run its main and commit threads as `SCHED_RR`; `LimitRTPRIO=1` on `user@.service`
  and on the session's unit allows the same. Without it the commit thread waits behind other
  processes and misses vblanks.
- Hyprland's setcap wrapper, which `programs.hyprland.enable` adds, is disabled for the same
  reason. With it, Hyprland renders with llvmpipe.
- `wslDriverCompat` adds `libedit.so.2`, a link to nixpkgs' `libedit.so.0`, to
  `/run/opengl-driver/lib`. Intel's WSL driver ships a `libLLVM-9.so` that requires the Debian
  soname. Without it the Intel user-mode driver fails to load and d3d12 cannot create a device.
  It also adds `libz.so.1`, which the same driver needs. GL processes load zlib anyway through
  Mesa, but a Vulkan process with dzn does not, and the device fails with
  `DXGI_ERROR_UNSUPPORTED`. The last link is `libssl.so.3`, to nixpkgs' OpenSSL 3: AMD's WSL
  driver loads OpenSSL by name at runtime for its MD5 and SHA functions, and without it d3d12
  cannot create a device. The build fails once nixpkgs' `openssl` no longer provides it.
  Drivers from other vendors may need other libraries under their Debian names; check with `ldd` on
  `/usr/lib/wsl/drivers/*/*.so`.
- Verified on an Intel HD 630: `eglinfo` reports `D3D12 (Intel(R) HD Graphics 630)`.

- `weaselway.wulkan.enable` uses `weaselway-mesa-wulkan`, which is nixpkgs' Mesa with the Zink
  and Venus fixes in [patches/mesa](patches/README.md), and sets the variables that select Zink, Venus and
  GTK's Vulkan renderer. Only `wulkan-host.exe` loads the Windows drivers then, so
  `wsl.useWindowsDriver`, `wslDriverCompat` and `LD_LIBRARY_PATH` are left out.
  It adds the services `wulkand`, which holds the memory shared with Windows, and `wulkan-host`,
  which runs `wulkan-host.exe` from the store, or a copy with `weaselway.copyTo`. The DRM device
  exists only while the two are connected.

### Kernel modules and device nodes

- The module is keyed on the kernel release. `weaselway-prep` loads
  `dxgdrm-all/lib/modules/$(uname -r)/extra/dxgdrm.ko`, and dxgdrm is built for every release the
  `wsl-kernel` flake lists in its `kernels.json` (see
  [wsl-kernel's kernel releases](https://github.com/weaselway/wsl-kernel#kernel-releases)). On any other kernel the file does not exist, the unit
  logs that, and `ww-start-session` refuses to start for lack of the KMS node. A new WSL kernel
  arrives as a pull request from wsl-kernel's daily `update-kernels.yml`; after merging it, update
  dxgdrm's and weaselway's locks.
- `6.18.40.1` has no DRM core, and `6.18.54.1` and later have it but no KMS helpers. For
  those kernels the package also contains what is missing (`hdmi.ko`, `drm.ko`,
  `drm_kms_helper.ko`, or only the last), built from the same kernel source, and a `modules.dep`
  that loads them before `dxgdrm`. From `6.18.54.1` on, WSL's built-in `vgem` takes `card0` and
  `renderD128`, and dxgdrm gets the next nodes. Nothing in weaselway relies on the numbers.
- Where it is a module, `drm.ko` has to be loaded before systemd-logind starts. logind's device
  policy (`DeviceAllow=char-drm`) only covers device classes that are registered at that moment,
  and without it logind refuses to open dxgdrm's KMS node for the compositor. A drop-in for
  `modprobe@drm.service`, which logind already orders itself after, loads it from the package.
- `services.udev.enable` is set because NixOS-WSL disables udev, and dxgdrm's rule, which sets mode
  0666 on its nodes, needs it.
- The user is a member of `render` and `video` in case a node appears before udev applies the rule.
  The user is also in `input`: a udev rule assigns `/dev/uinput` to that group, so that weaselwayd
  can create its devices without root.
- `weaselway-prep.service` runs [libexec/prep-session.sh](libexec/prep-session.sh) once per boot,
  with `DXGDRM_ROOT` set to the store path of the `dxgdrm-all` package. The script:
  - loads dxgdrm with `modprobe -d "$DXGDRM_ROOT"`, because WSL's `/lib/modules` is an overlay
    that does not contain it;
  - loads `evdev` and `uinput` from WSL's own `/lib/modules`, where both are modules that nothing
    else loads. The arm64 WSL kernels have no `evdev`, so the script loads the one dxgdrm ships
    for them from `$DXGDRM_ROOT`;
  - loads `vhci_hcd`, the USB/IP client that `usbipd attach --wsl` needs. usbipd would run
    `modprobe` itself, but NixOS has none on root's `PATH`;
  - sets the scheduler's preemption mode to `full` through debugfs;
  - takes `/tmp/.X11-unix` back from WSL's read-only bind mount, so that the compositor can create
    its X socket there;
  - mounts the `wslg` share. If the share is missing, the unit fails with a message that points to
    `guiApplications`.
- The NixOS-WSL bind mount for X0 (`tmp-.X11\x2dunix-X0.mount`) is masked for the same reason.
- WSL's generated `wslg.service` is masked as well. It bind-mounts `/mnt/wslg/.X11-unix` over
  `/tmp/.X11-unix` unless `X0` exists there. `nixos-rebuild switch` starts it again, and after a
  switch without a running session the next compositor could not create its X socket. The mount
  WSL makes at boot is still removed by `prep-session.sh`.

### USB devices and Bluetooth

- With `weaselway.usbip.devices` set to a list of VID:PID pairs,
  `weaselway-usbipd-auto-attach.service` runs
  [libexec/usbipd-auto-attach.py](libexec/usbipd-auto-attach.py). It polls `usbipd.exe list`
  every second and attaches the listed devices that are not attached, so they come back after they
  are plugged in again. systemd services do not get the Windows `PATH`, so the service calls
  usbipd-win by its full path under `C:\Program Files`.
- WSL's kernel has no rfkill, so GNOME hides a working Bluetooth adapter.
  `weaselway.bluetooth.enable` builds rfkill, the Bluetooth core and the USB Bluetooth drivers for
  every supported kernel with wsl-kernel's `mkModules`, and `wsl-bluetooth-modules.service` loads
  them before udev and bluetoothd can load the stock ones
  ([0035](docs/adr/0035-bluetooth-modules-with-rfkill.md)). The kernel cannot read firmware from
  `/nix/store`, so a udev rule answers its firmware requests from `hardware.firmware`, which holds
  Realtek's `rtl_bt` files.

### Session

- There is no display manager. [bin/ww-start-session.sh](bin/ww-start-session.sh) runs the session
  command (`gnome-session`, `startplasma-wayland` or `custom-weaselway-session`) in a transient
  system unit, `weaselway-session.service`, with `PAMName=login` and `XDG_SEAT=seat0` on `tty7`.
  This makes it a logind session on the seat, and logind gives the compositor the KMS node and the
  input devices. Creating the unit requires `sudo`.
- The VTs (virtual terminals) belong to the kernel, which all WSL distros share. Another distro
  with systemd runs a getty on `tty1`, and that getty hangs the VT up when it starts, which ends a
  session on it. So the session is on `tty7`. The script switches to that VT with `chvt` before it
  starts the session, because a compositor whose session is not the active one on the seat does not
  render. With this, the order in which distros are started does not matter (tested with Ubuntu
  started before and after the session).
- The unit starts with an empty environment. The script passes on `PATH` (without the Windows
  directories), `XDG_DATA_DIRS`, `LD_LIBRARY_PATH`, the d3d12 variables and the adapter.
- The script first removes `WAYLAND_DISPLAY` and `DISPLAY` from the user manager's environment. A
  compositor that finds them there, left over from a previous session, tries to run nested.
- `weaselwayd.service` is a unit of the user manager, wanted by `default.target`. It waits for a
  compositor and keeps running when the compositor exits, so it is not bound to the session.
  `ConditionUser=` limits it to the desktop user. A copy in another user's session, such as root's
  after `wsl -u root`, could not get the vsock port and would restart forever.
- weaselwayd sets its nice value to -11 before it starts any thread, so all its threads inherit it,
  Mesa's and FreeRDP's included. `LimitNICE=-11` on `user@.service` allows this. rtkit, which
  PipeWire uses, raises single threads only and sets `SCHED_RESET_ON_FORK`, so threads that Mesa
  and FreeRDP start would stay at nice 0. Without the limit weaselwayd logs it and runs at nice 0.
- On the GPU, our Mesa sets the dxgkrnl priority of every D3D12 context it creates to -3, and to 0
  for GL processes and Vulkan queues that request high priority through `EGL_IMG_context_priority`
  or `VK_KHR_global_priority`. weaselwayd and the compositors request it. D3D12's own queue priority has
  no effect on WSL. See [ADR 0033](docs/adr/0033-gpu-priority-through-dxgkrnl-contexts.md).
- `/etc/environment.d/10-weaselway.conf` is the environment of the user manager, and therefore of
  weaselwayd and the desktop's services: `GALLIUM_DRIVER=d3d12`, `GSK_RENDERER=gl`,
  `WEBKIT_DISABLE_SANDBOX_THIS_IS_DANGEROUS=1` and the vsock port. WebKit's sandbox does not bind
  `/dev/dxg`, so its web process cannot create an EGL display and crashes. The file explains this in
  detail.
- The module enables no desktop. Each image's `configuration.nix` enables one, and a system built
  from the module alone has to do the same.
- `ww-start-viewer` runs `sdl-freerdp.exe` from the store through `\\wsl.localhost`. Windows loads
  `SDL3.dll` and `SDL3_ttf.dll` from the same directory. The script passes
  `/sdl-allow-screensaver`. Without it, SDL holds a display power request, and Windows keeps the
  monitor on while the viewer runs, even when Windows is locked.
- weaselwayd watches the session's inhibitors in gnome-session, PowerDevil and logind
  (`weaselwayd/inhibit.c`) and sends them to the viewer in a `wwdisplay` PDU. The viewer turns
  them into Windows power requests and drops the display request while Windows is locked. See
  [ADR 0038](docs/adr/0038-session-inhibitors-reach-windows.md).
- `weaselway.copyTo` sets `WEASELWAY_VIEWER_COPY_TO` in the session variables.
  `ww-start-viewer` then copies the directory of `WEASELWAY_VIEWER` to a subdirectory named after
  its store hash, and runs the copy. `libexec/copy-to-windows.sh` does the copying. It copies into a
  temporary directory and renames it, so a cut-short copy is never used, and it never replaces a
  directory that exists. The `wulkan-host` service uses the same script for `wulkan-host.exe`. It
  runs the script as the default user, because root would own the directory it creates, and
  `ww-start-viewer` could not write to it.

### WSL integration

- `wslg-session.service` is masked (`systemd.user.units."wslg-session.service".enable = false`).
  WSL's user generator creates this unit. It links `$XDG_RUNTIME_DIR/pulse/native`, `wayland-0` and
  `wayland-0.lock` into `/mnt/wslg/runtime-dir`, for the PulseAudio and Weston of the system
  distro. It runs after `pipewire-pulse.socket` is listening and replaces the socket's directory
  entry. The socket keeps listening, but clients follow the link to the system distro's PulseAudio,
  and the desktop shows none of the session's audio devices.
- `PULSE_SERVER` is unset in `environment.loginShellInit`. WSL sets it in every process it starts,
  pointing at the system distro's PulseAudio. An unset in `environment.extraInit` has no effect:
  NixOS-WSL's shell wrapper runs `set-environment` before the shell starts. A command started
  without a login shell, as in `wsl -d Weaselway -- <program>`, keeps the variable.
- `wsl.interop.register = true`. systemd mounts its own `binfmt_misc` at boot, after WSL has
  registered `WSLInterop`, and the handler is lost. Running any `.exe`, including the viewer, then
  fails with "Exec format error".
- `systemd-binfmt.service` is started with `/etc/binfmt.d/nixos.conf` as its argument, and its
  `ExecStop` is cleared. WSL bind-mounts a read-only file over `/proc/sys/fs/binfmt_misc/status`.
  Without an argument systemd-binfmt first flushes all rules through that file and exits with the
  error, although the registration succeeds. The unit was then failed at every boot, and
  `nixos-rebuild switch` exited with status 4.
- Hyper-V passes the host's battery into the VM over ACPI: `/sys/class/power_supply/BAT1`
  ("Microsoft Hyper-V Virtual Battery") and `AC1`, with the host's charge and state. The desktops
  show it through UPower, which the module enables. NixOS's GNOME and Plasma modules only enable
  UPower with `powerManagement.enable`, and NixOS-WSL turns that off. UPower's critical action is
  `Ignore`; its default, `HybridSleep` with `PowerOff` as fallback, would stop the distro while
  Windows handles the critical battery itself.
- Sleep is disabled in `systemd-sleep.conf` (`AllowSuspend=no` and the other `Allow*`). logind
  then reports suspend as unavailable, and GNOME and Plasma neither offer it nor suspend the idle
  session. Windows suspends the machine, and the distro with it.
- The GNOME image disables NetworkManager and wpa_supplicant in its `configuration.nix`, not the
  module. GNOME enables them, wpa_supplicant fails to start in WSL, and that failure makes every
  `nixos-rebuild switch` fail. WSL manages the network itself.

### Audio

- PipeWire runs with its PulseAudio server and WirePlumber.
- [pipewire/pipewire.conf.d/10-weaselway-rdp-audio.conf](pipewire/pipewire.conf.d/10-weaselway-rdp-audio.conf)
  is installed through `services.pipewire.configPackages` and ends up in
  `/etc/pipewire/pipewire.conf.d/`.
- It defines a permanent null sink, "Remote Desktop Audio", and two `protocol-simple` servers on
  127.0.0.1: port 4711 for playback (S16LE, stereo, 44.1 kHz) and port 4712 for the microphone
  (S16LE, mono, 44.1 kHz). It also caps the quantum (the block size PipeWire processes at a time)
  at 512 frames, see [Known issues](#known-issues).
- weaselwayd connects to both while a viewer with audio is attached
  ([weaselwayd/audio.c](weaselwayd/audio.c)).

## Image configuration

[nix/image-gnome/configuration.nix](nix/image-gnome/configuration.nix) and
[nix/image-plasma/configuration.nix](nix/image-plasma/configuration.nix) set the following:

- The user is `nixos` with uid 1000. WSL only sets up `/run/user/1000`.
- `weaselway.enable` is set. `weaselway.adapter` is present but commented out.
- The desktop is enabled without its display manager. The Plasma file also sets
  `weaselway.session = "plasma"`. gnome-shell only locks the screen when GDM runs, so the GNOME
  image has no lock screen. Users lock Windows instead.
- speech-dispatcher and Orca are disabled in both files, because the voices take about
  650 MB. A comment explains how to restore them.
- The Plasma file leaves out Elisa, KRdp, the extra wallpapers, KWin for X11, KDE PIM and fwupd, to
  keep the image under GitHub's 2 GiB limit for release assets.
- Flakes are enabled, channels are disabled, and git is installed because the flake has git inputs.
- The user's password is `nixos`. sshd is disabled. Uncomment the line in `configuration.nix` to
  debug over SSH, and change the password with `passwd` first. With mirrored WSL networking the
  distro is reachable from the LAN.

## Other distros

[distro/install.py](distro/install.py) installs the session into an Ubuntu, Fedora, Arch Linux or
CachyOS distro, with the steps in [distro/README.md](distro/README.md). It is one Python file
without dependencies beyond the standard library, typed and checked with `mypy --strict`. A
`Distro` class per package manager (`Ubuntu`, `Fedora`, `Arch`) installs packages, rebuilds a
source package with weaselway's changes, and holds the rebuilt packages; everything else is shared.
GNOME, Plasma, Hyprland (not on Fedora) or niri (not on Ubuntu) and PipeWire come from the
distro. The script compiles weaselwayd, and downloads a dxgdrm release for the running kernel and
a viewer release into `/opt/weaselway`. It installs the same units, environment files and
PipeWire drop-in as the NixOS module. It also installs OpenSSL 3 for AMD's driver: Fedora 45 and
Arch ship OpenSSL 4 and keep OpenSSL 3 in `openssl3-libs` and `openssl-3`. On Ubuntu an apt pin keeps out the packages the desktops recommend that do not work in WSL,
GDM, SDDM and NetworkManager among them.

Mesa is rebuilt from the distro's source package with the upstream tarball replaced by
`git archive` of the fork's branch for the same release series (`MESA_REVS`, ADR 0040). The
distro's packaging then builds it, edited down to the drivers of the NixOS image: `debian/rules`
on Ubuntu, the spec's `with_` macros, meson options and file lists on Fedora, and the PKGBUILD's
meson options, `pkgname` list and `_pick` on Arch. The distro's own Mesa patches are left out,
since the fork has the upstream fixes they carry. Each edit stops the script when its pattern no
longer matches. Mesa builds after the compositors: their build dependencies pull Mesa's `-devel`
packages, which require the distro's Mesa of the same version.

The compositor packages get the same patch series as the overlay, picked by the upstream version
from `patches/index.json`. FreeRDP's patches are in `nix/`, picked through `BACKPORTS`. On Ubuntu
the script builds the source package from `apt-get source` with a `+weaselway1` version; on Fedora it builds the source RPM from `dnf
download --source`, with the patches applied at the start of `%build` and `.weaselway1` appended to
`Release`; on Arch it builds Arch's PKGBUILD at the repository's version, patches the tree after
Arch's own `prepare()` (`makepkg --nobuild`, then `--noextract`) and appends `.1` to `pkgrel`. A
stamp file per package in the build directory records the version, the patches or Mesa commit, and
the packages installed from the build, so a rerun only rebuilds when one changed. After the builds
the script holds the rebuilt packages (`apt-mark hold`, `dnf versionlock`, or a marked `IgnorePkg`
line in `/etc/pacman.conf`), and a rerun releases the holds first. Arch's FreeRDP links FFmpeg and
gets `freerdp-dsp-ffmpeg-pcm-s16.patch` the same way; Ubuntu's and Fedora's do not link it. FreeRDP
3.33.1 to 3.34.1 also gets `freerdp-sdl-3.4.22-events.patch`: their SDL3 client names events that
Arch's SDL 3.4.22 lacks and does not build. The overlay does not need it. FreeRDP 3.34.2 has both
fixes, and the script does not rebuild it.

With `--bluetooth` the script installs the Bluetooth modules from `nix/bluetooth-modules.nix`,
which `release-image.yml` attaches to every release as `wsl-bluetooth-<kernel>.tar.gz`, and loads
them with `weaselway-bluetooth.service` like the NixOS module does.

With `--flatpak` the script builds the Mesa fork's 26.2 branch (with `--venus` the 26.3 branch and
the patches in `patches/mesa`) in each `org.freedesktop.Sdk`
branch in `FLATPAK_BRANCHES` and installs it as the unmaintained GL extension
`org.freedesktop.Platform.GL.host` in `/var/lib/flatpak/extension`, which Flatpak activates for
every app and prefers over `GL.default`. A sandbox has no `/dev/dxg` and no `/usr/lib/wsl`, so
`prep-session.sh` copies the dxg node to `/dev/dri/dxg`, which `--device=dri` exposes, and binds
`/usr/lib/wsl/lib` and `/usr/lib/wsl/drivers` into the extension's `wsl/` directory. Mesa's
`wsl_sandbox.c` links `/dev/dxg` to that copy inside the sandbox, loads WSL's libraries from
`wsl/`, and rewrites the driver paths `libd3d12core.so` passes to `dlopen` through its GOT. The
extension also carries `libedit.so.2`, which Intel's driver needs and the runtimes lack.

`DXGDRM_VERSION`, `VIEWER_VERSION` and `MESA_REVS` in the script need updating when those
components change.

## Building

```sh
sudo nix run .#tarballBuilder-gnome    # writes nixos.wsl, with GNOME
sudo nix run .#tarballBuilder-plasma   # the same with Plasma
```

Images are also available from CI runs and releases, see [CI](#ci).

Several packages are not on cache.nixos.org and take time to build: the kernel trees for dxgdrm,
mesa, mutter, gnome-shell (which is relinked against mutter), KWin and what links it, and the
viewer. CI pushes them to weaselway.cachix.org. A machine that uses it as a
substituter (`extra-substituters`; the key is in [nix/module.nix](nix/module.nix)) downloads them
for any commit that CI has built.

To build against unpushed commits of `freerdp` or `dxgdrm`, override the input, for example
`--override-input freerdp 'git+file:../freerdp?ref=main'`. For mesa, point `src` of
`weaselway-mesa` in [nix/overlay.nix](nix/overlay.nix) at a local checkout for the build, for
example `builtins.fetchGit { url = "/path/to/mesa"; ref = "mesa-26.3.3-wsl"; }`, and build with
`--impure`.

### Building on aarch64

On an aarch64 machine, the commands above build the arm64 image for Windows on ARM, natively:
`packages.aarch64-linux` takes its packages from `nixosConfigurations.wsl-gnome-arm64` and
`wsl-plasma-arm64`. That image has the arm64 viewer (`sdl-freerdp-arm64` from the freerdp flake)
and dxgdrm built for the arm64 WSL kernels (`dxgdrm-all-arm64`). The arm64 WSL kernel has rfkill
built in, so `weaselway.bluetooth` loads its stock Bluetooth modules there. CI builds and caches
the arm64 images on arm runners.

Do not build the x86_64 image under qemu-user emulation on an aarch64 machine. On Apple
silicon, with its 16K pages, the emulated build crashes while loading `libavcodec`, which breaks
mutter's g-ir-scanner, and gcc segfaults partway through mesa. Use an x86_64 machine as a remote
store instead:

```sh
nix build --eval-store auto --store ssh-ng://<user>@<builder> --no-link --print-out-paths \
  .#nixosConfigurations.wsl-gnome.config.system.build.toplevel .#tarballBuilder-gnome
# on the builder, as root:
cd /tmp && sudo /nix/store/<hash>-nixos-wsl-tarball-builder/bin/nixos-wsl-tarball-builder nixos.wsl
```

### Building weaselwayd alone

Run `make` in [weaselwayd/](weaselwayd). It needs `DXGDRM_INCLUDE` set to a dxgdrm checkout, and
FreeRDP 3, GLib, libpng, EGL, GLES, gbm, libdrm, wayland-client and wayland-protocols
from pkg-config, and `wayland-scanner`. `nix develop` provides all of these.

- `make check` tests the format conversions of the clipboard.
- [tests/clipboard-rdp.sh](weaselwayd/tests/clipboard-rdp.sh) copies and pastes text, HTML and an
  image in both directions without Windows or a GPU. xfreerdp on Xvfb acts as the client, a headless
  mutter as the session, and `tests/rdp-harness` is weaselwayd's RDP server and clipboard without
  the screen. `CLIPBOARD_TEST_COMPOSITOR=kwin` runs a virtual KWin instead of mutter.
- [tests/selection-mutter.sh](weaselwayd/tests/selection-mutter.sh) tests the mutter side alone.
- [tests/selection-kwin.sh](weaselwayd/tests/selection-kwin.sh) tests the `ext-data-control-v1`
  side alone against KWin, with `wl-copy` and `wl-paste` as the other clients. It also restarts
  KWin to check that weaselwayd finds the new one.
- [tests/egl-load.c](weaselwayd/tests/egl-load.c) (`make tests/egl-load`) is a fullscreen EGL
  window that redraws every pixel every frame, as GPU load for measuring the frame path.

The shell tests are not part of the build. They need mutter or KWin, D-Bus and, for
`clipboard-rdp.sh`, an X server.

## CI

Work happens on the `dev` branch, and `main` holds the latest release (see
[Development](README.md#development)).
[build-image.yml](.github/workflows/build-image.yml) runs on pushes to `dev` and on pull requests.
It does not run on `main`, which only gets commits that `dev` has built.
[release-image.yml](.github/workflows/release-image.yml) runs on `v*` tags and attaches
`nixos-weaselway-<desktop>-<arch>-<tag>.wsl` to the release, for the desktops `gnome` and `plasma`
and the architectures `amd64` and `arm64`. Both use the composite action
[.github/actions/build-image](.github/actions/build-image) once per desktop and architecture:
amd64 on the `ubuntu-26.04` runner, arm64 natively on `ubuntu-26.04-arm`. They set up Nix and Cachix with
[.github/actions/setup-nix](.github/actions/setup-nix). actionlint does not know the runner label
yet, but it exists.

- Before the images, build-image.yml builds what cache.nixos.org lacks in four jobs per
  architecture: the kernel trees with dxgdrm and the Windows viewer, mesa with weaselwayd's
  freerdp, the patched GNOME packages, and the patched Plasma packages. Each pushes to Cachix, and the image jobs only download them. The
  viewer is built with llvm-mingw, a prebuilt toolchain the freerdp flake downloads, so no job
  compiles a compiler.
- The images of a build run are kept as artifacts for one day, the shortest GitHub allows.
- The `unstable` jobs build the same two amd64 systems on `nixpkgs-unstable`
  (`nixosConfigurations.wsl-*-unstable`), only to fill the cache: they are not packed, kept or
  released. The viewer and NixOS-WSL follow the stable `nixpkgs`, and dxgdrm's kernel trees come
  from wsl-kernel with a nixpkgs of their own, so both channels share them
  ([ADR 0032](docs/adr/0032-stable-and-unstable-nixpkgs.md)). Updating `nixpkgs` does not rebuild
  the kernel trees.
- The `extra` jobs, one per channel, build what no image has, for amd64: Hyprland with the patched
  aquamarine ([ADR 0030](docs/adr/0030-hyprland-follows-the-window-size.md)) and Mesa for
  `weaselway.wulkan` ([ADR 0043](docs/adr/0043-render-through-wulkan.md)). The stable one also
  builds wulkan itself, which is the same on both channels. They
  fill the cache and notice when a nixpkgs update breaks those patches.
- [update-nixpkgs.yml](.github/workflows/update-nixpkgs.yml) runs `nix flake update nixpkgs` on
  Fridays and `nix flake update nixpkgs-unstable` on Saturdays, calls build-image.yml with the
  new lock, and commits the lock to `dev` only if that build passes. The push uses
  `GITHUB_TOKEN`, so it starts no further build.
- [distro-install.yml](.github/workflows/distro-install.yml) runs `distro/install.py` with
  `--quick-build` (no optimization) in fresh Ubuntu 26.04, Fedora 45 and Arch Linux distros, once
  per desktop, on `windows-2025` runners, restarts WSL and checks what the script set up. One job per
  distro (Hyprland on Ubuntu, niri on Fedora and Arch) installs with `--venus`, which builds
  another Mesa and loads wulkan instead of dxgdrm.
  It runs on pushes to `dev` and `main` that change what the script installs. The runs on `main`
  store the compiler caches for the patch port branches, because a branch can read only its own
  caches and those of `main`. The runner has no
  GPU, so it tests the install and the preparation at boot, not a session on the viewer. Each job keeps a
  ccache (a compiler cache that reuses an object file when the source, the headers and the flags
  are the same) in the GitHub Actions cache, so the packages are still rebuilt on every run, but
  mostly from cached objects. After the build, the job evicts what the run did not use and deletes
  its older cache entries, so each job keeps one entry of 60 MB to 0.9 GB. A separate Linux job
  per Flatpak runtime branch and architecture runs `install.py --flatpak-only <branch>`, which
  builds only the Flatpak GL extension. It pushes the tarball to `ghcr.io/weaselway/flatpak-gl`,
  tagged `<branch>-<arch>-<commit>`. Two more jobs build the extension for `--venus`, tagged
  `<branch>-amd64-venus-<commit>`. With `--flatpak`, `install.py` downloads both tarballs of
  its architecture from there without a login, for users and for the CI jobs alike. The extension
  depends only on `install.py` and `patches/mesa`, so the script takes the newest commit with a
  build, from its checkout's HEAD back to their last change. It builds the extension itself if
  they have local changes or no such build exists. The CI jobs check that they downloaded
  it.
- Windows on Arm runners have no WSL2, so the `install-arm64` job in the same workflow runs
  `install.py` for GNOME with `--flatpak` directly on the `ubuntu-26.04-arm` runner. Its
  `--ci-kernel` option skips the check for WSL and installs dxgdrm for a WSL kernel instead of the
  runner's kernel. Nothing can load the module or start a session there, so the job checks only
  that the rebuilt packages, the arm64 module and the Flatpak extension are installed.
- The release workflow builds the two images in separate jobs and creates the release in a third,
  so a release is never published with only one of them.
- The images of v1.11.1 are 1.27 GiB (GNOME) and 1.69 GiB (Plasma). GitHub limits release assets to
  2 GiB, so check the closure size after changes: the kernel tree (about 130 MB), the kernel toolchain
  or Orca's voices (about 650 MB) grow the image when they end up in the closure again.
- The workflows push every path they build, except separate `-debug` outputs, to
  weaselway.cachix.org with `cachix/cachix-action`. The token is the `CACHIX_AUTH_TOKEN` secret,
  which is passed to the composite action as an input because composite actions cannot read
  secrets. A run with an empty cache took about 45 minutes. With a warm cache only the changed
  packages are compiled. Pull requests from forks receive no secrets and only read from the cache.
- The module configures the same cache as a substituter, so `nixos-rebuild` on a WSL machine
  downloads these paths too. An installation that predates this setting gets it with its first
  rebuild after updating. That rebuild still compiles everything unless it is run with
  `--option extra-substituters https://weaselway.cachix.org --option extra-trusted-public-keys <key>`.
- Cachix's free tier has limited storage and evicts the least recently used paths first. A kernel
  tree takes about 30 MB there, since wsl-kernel keeps only what module builds need.

## Debugging

### Deploying a build to a test machine

A build can be copied to a running installation without going through a full image.

- Only `root` is a trusted Nix user in the image, so `nix copy` as `nixos` is rejected. Copy to
  `ssh-ng://<host>?remote-program=sudo%20nix-daemon` instead.
- Activate it with `sudo nix-env -p /nix/var/nix/profiles/system --set <toplevel>` followed by
  `sudo <toplevel>/bin/switch-to-configuration switch`.
- Only switch to a toplevel that was built from the same configuration as the machine's
  `/etc/nixos`. The image configuration does not enable sshd. A machine that enabled it in its own
  `/etc/nixos` loses it, and with it your access, when it is switched to a build of the repository's
  configuration. Compare the two first.

### Checks

```sh
systemctl status weaselway-prep                 # dxgdrm loaded, share mounted?
ls -l /dev/dri; mountpoint /mnt/wslg-shared-memory
GALLIUM_DRIVER=d3d12 EGL_LOG_LEVEL=debug nix shell nixpkgs#mesa-demos -c eglinfo -B -p surfaceless
LD_DEBUG=libs …                                 # which WSL/driver .so fails to load
strace -f -e trace=openat …                     # which vendor UMD / dependency is missing
cat /proc/sys/fs/binfmt_misc/WSLInterop         # interop handler present?
ls -la /run/user/1000/pulse/                    # native must be a socket, not a symlink into /mnt/wslg
wpctl status; pw-top -b -n 3                    # sink present, graph running, ERR column
ls -l /dev/dri/by-path /dev/uinput              # platform-dxgdrm-{card,render}; uinput group input
loginctl; loginctl seat-status seat0            # the session is on seat0 and owns the devices
journalctl -u weaselway-session -b              # the compositor
journalctl --user -u weaselwayd -b              # weaselwayd: …, rdp: …, audio: …, clipboard: …
```

### weaselwayd

`weaselwayd --verbose` logs one line per frame that is read back (the buffer, the share of the
screen that changed, and the duration of the readback) and every step of a copy and paste.
`G_MESSAGES_DEBUG=clipboard` (or `rdp`, `audio`, `weaselwayd`) enables the same output for one
part.

The statistics line every 5 seconds names the frame path of each output: `VAIL` for the shared
textures, `compute` or `glReadPixels` for a readback, or `dumb`. "frames go to the client's
textures" marks the start of the shared textures for an output, and "VAIL: <reason>; gfxredir
from now on" a failure. The viewer logs the path it draws from as `frames: …` and shows it in a
note at startup: green when the frames stay on one GPU, yellow when they go through system
memory.

At startup weaselwayd times memcpy against non-temporal stores (stores that bypass the CPU cache)
for the copy into the gfxredir pool and logs which one frames use. `G_MESSAGES_DEBUG=copy` (or `--verbose`)
adds the copy bandwidth every 5 seconds, by rect width and by kind of copy, for example
`copy: 1024-2047 px wide with non-temporal stores: 290 rect(s), 870.0 MiB, 210 us each, 14.98 GB/s`.

To run weaselwayd by hand, stop the unit first with `systemctl --user stop weaselwayd`. `--tcp N`
listens on 127.0.0.1 instead of the vsock, for a client on the Linux side. `--no-clipboard` keeps the
two clipboards separate.

For clipboard problems, the log states whether a compositor granted access ("sharing the session's
clipboard"), and through which backend.

- With mutter, `busctl --user tree org.gnome.Mutter.RemoteDesktop` shows the session object. mutter
  closes the session object when the screen is locked. weaselwayd requests a new one every three
  seconds until it succeeds.
- With KWin, the message names the socket. `G_MESSAGES_DEBUG=clipboard` also logs the sockets that
  were skipped because their compositor lacks `ext-data-control-v1`, and `WAYLAND_DEBUG=client` on
  weaselwayd shows the protocol traffic.

`ww-start-viewer /sdl-show-stats:2` and `/sdl-show-damage` show the client's view of the same data.
The statistics overlay also shows the busy and wait time of each upload and its path (`vail`,
`zero copy` for gfxredir through a Direct3D 12 heap, or `cpu copy`).

### The session

`WEASELWAY_SESSION_ENV="NAME=value …" ww-start-session` adds variables to the session's unit, for
example `QT_LOGGING_RULES=kwin_*.debug=true`.

### The audio bridge

`protocol-simple` accepts additional clients, so the stream that weaselwayd receives can be recorded
without a viewer. Play a tone into the sink and capture port 4711:

```sh
nix shell nixpkgs#sox -c sox -n -r 48000 -c 2 /tmp/tone.wav synth 8 sine 440 vol 0.3
(sleep 1; pw-play /tmp/tone.wav) & nix shell nixpkgs#socat -c timeout 5 socat -u TCP:127.0.0.1:4711 OPEN:/tmp/cap.raw,creat,trunc
```

Analyse `/tmp/cap.raw` as S16LE stereo at 44.1 kHz. It should contain 5 s of a 440 Hz tone with a
peak of about 9800.

## Design notes

These decisions and fixes are easy to undo by accident.

- **No codec fallback.** The client either supports gfxredir or is disconnected, with the reason in
  weaselwayd's log.
- **The connection is not encrypted.** weaselwayd offers only standard RDP security (the
  protocol's mode without TLS), and marks every client as local, so FreeRDP turns encryption off.
  FreeRDP's server still refuses to initialise a peer without an RSA-2048 certificate, so
  `rdp.c` contains a fixed self-signed one whose private key was thrown away. Nothing encrypts
  with it. The thread-safe channel writes (see below) rely on this: legacy RDP encryption keeps
  RC4 state that two threads must not share.
- **Access to the channel manager is serialised.** weaselwayd's playback thread and its main loop
  both drain FreeRDP's virtual channel manager, and a lock keeps them apart.
- **Alt+F4 goes to the session.** On Windows, SDL turns Alt+F4 into a close request for the viewer's
  window unless it is told not to. The viewer disables this.
- **16-bit PCM is signed.** nixpkgs builds FreeRDP with FFmpeg. FreeRDP's FFmpeg DSP backend mapped
  16-bit PCM to `AV_CODEC_ID_PCM_U16LE`, which is unsigned. rdpsnd passes every packet through
  `freerdp_dsp_encode()`, even when source and target format are identical, so every sample was
  shifted by 32768 and speech was unintelligible. The microphone (audin, in the decode direction)
  was affected in the same way. The fix is the patch in `weaselway-freerdp`, which weaselwayd links.
  Upstream has the same fix since 3.34.2
  ([FreeRDP#14492](https://github.com/FreeRDP/FreeRDP/pull/14492)), so the viewer has it too. A small C program against `libfreerdp3` reproduced
  the shift and confirmed byte-identical output with the fix.

## Known issues

The limitations that affect users are listed in the
[README](README.md#limitations). This section adds the detail that matters
when working on the code.

- Two features of the RDP backend that mutter used to carry have not been ported: the client's
  scale factor (the viewer sends one per monitor, and weaselwayd ignores it), and the error frame (a client is disconnected instead, with the reason in the log).
  There is no touchscreen device: the viewer sends a touchscreen's contacts over RDPEI (the RDP
  touch input channel), and weaselwayd puts them on its uinput touchpad like a touchpad's. This
  was tested with contacts injected by `InjectTouchInput`, not with a real touchscreen.
- The clipboard does not carry files, and needs mutter or a compositor with `ext-data-control-v1`.
  - A client that connects with text or an image on its clipboard replaces the session's clipboard
    content.
  - weaselwayd decides whether the clipboard is its own by whether its data source was cancelled.
    This relies on the compositor cancelling the old source before it announces the new selection,
    which KWin does but the protocol does not require.
  - Klipper takes the clipboard over when the application that owned it exits. The client then
    receives the same formats a second time.
  - Tested against mutter 50.4 and KWin 6.7.5 with xfreerdp as the client
    ([tests/clipboard-rdp.sh](weaselwayd/tests/clipboard-rdp.sh)), and against Plasma with KWin
    6.6.6 on WSL with the Windows viewer. wlroots compositors are untested.
  - KWin gives X11 clients a clipboard that a Wayland client owns only while an X11 window has
    focus. This applies to what comes from Windows too.
- Browsers ask PipeWire for the largest quantum, and the Windows viewer plays each block as it
  arrives, with no jitter buffer. At a 2048-frame quantum the audio left in 43 ms bursts and popped;
  mpv asks for less and did not. The PipeWire drop-in caps the quantum at 512 frames, which stopped
  the popping with Cider. Drift between the WSL clock and the Windows audio device is unmeasured.
- The microphone opens, but samples from a real microphone have not been verified.
- On niri the cursor shows shifted right and down by its hotspot (issue #14): smithay, niri's
  compositor library, never sets the cursor plane's `HOTSPOT_X`/`HOTSPOT_Y`. The viewer option
  `/sdl-draw-cursor` draws the cursor where the plane is instead, which costs latency in absolute
  mouse mode ([0041](docs/adr/0041-viewer-draws-the-cursor.md)).
- The section objects of the shared memory live in the namespace of the Windows logon session that
  started the VM (`\Sessions\<n>\BaseNamedObjects\WSL\<VM ID>\wslg`), and a client in another
  session cannot open them, not even by that full path. `ww-start-viewer` checks for the directory
  and refuses with a message box instead of showing a white window.
- WSL stops a distro 15 seconds after the last Windows process that asked for it exits, whatever
  runs inside. `ww-start-session` therefore starts a hidden `wsl.exe` that loops while the session
  unit is active. It is started through PowerShell so that it is not attached to the terminal's
  console, which would take it along when closed.
- KWin's damage patch has been built on 6.6, 6.7, 6.8 and on upstream master (December 2026).
  Rotated outputs and direct scanout are untested with it.
- PipeWire runs without realtime scheduling. rtkit is enabled and running, but `data-loop.0` stays
  at `SCHED_OTHER`.
- dxgdrm's udev rule is not always applied in time. On one boot the render node had mode `0666`, as
  the rule intends. On another it was `root:render`. The group memberships cover both cases.
- Compositors other than mutter, KWin and Hyprland have seen little testing on the virtual display.
- sway and other wlroots compositors send a full frame to the viewer for each cursor move, for the
  reason Hyprland did (see [Compositor patches](#compositor-patches)). The fix would go into
  wlroots' scene graph; weaselway does not patch wlroots.
- The shared GPU textures have been tested on one laptop only: with GNOME rendering on its Intel
  HD 630 and on its GeForce 940MX, which takes the copy across adapters, and with Plasma (KWin
  6.8.3). Hyprland is untested with them. They rely on undocumented dxgkrnl calls and messages
  ([0039](docs/adr/0039-gpu-buffers-over-vail.md)).
- nixpkgs' Blender crashes on Intel GPUs with its OpenGL backend when EEVEE compiles shaders. It
  links LLVM 19 and libclang-cpp without symbol versioning, and their `llvm::` symbols take the
  place of those in the LLVM 14 that Intel's shader compiler brings. Mesa cannot fix this. The
  blender.org build hides its LLVM symbols and works. nixpkgs' Blender with `--gpu-backend vulkan`
  is untested.
- wulkan ([0043](docs/adr/0043-render-through-wulkan.md)) has no video decoding on the GPU. All WSL
  distros share one kernel and one vsock port, so only one running distro at a time can use it. It
  has been tested with one Intel GPU, and with HDR only on a simulated HDR monitor.
- HDR ([0042](docs/adr/0042-hdr-follows-windows.md)):
  - dxgdrm sets `hotplug_mode_update`, so mutter keeps its current configuration on a hotplug
    instead of the saved one. After Windows turns HDR off and on, GNOME stays in SDR until the user
    turns HDR on again.
  - When Windows turns HDR on, it reports the panel's SDR primaries and peak for about half a
    second. The guest gets two EDIDs, about 1 s apart.
  - On a laptop panel, DXGI reports luminance relative to an SDR white of 80 nits, and the values
    follow the brightness slider. Each change is a new EDID and a hotplug event. With an external
    monitor attached, the same panel once reported 1107 nits at 10% brightness, which looks
    absolute; the cause is not known.
  - The compositor's SDR white level is not set from Windows'. weaselwayd converts a PQ cursor
    image to sRGB with the image's brightest channel as white.
  - `DXGDRM_READ_PIXELS` hands dumb buffers over as `XRGB8888`, so a compositor on software
    rendering that picks a 10-bit format would show wrong colours. Untested.
  - Tested on an Intel Arc 140V only, with Plasma, GNOME 50.6, Hyprland and niri (which has no HDR
    output). The brightness on screen was not measured: Desktop Duplication does not capture the
    viewer's frames.
