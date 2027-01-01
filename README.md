# Weaselway

[![Release](https://img.shields.io/github/v/release/weaselway/weaselway?include_prereleases)](https://github.com/weaselway/weaselway/releases)
[![Build](https://img.shields.io/github/actions/workflow/status/weaselway/weaselway/build-image.yml?branch=main)](https://github.com/weaselway/weaselway/actions/workflows/build-image.yml)
[![License](https://img.shields.io/github/license/weaselway/weaselway)](LICENSE)
[![Discord](https://img.shields.io/badge/Discord-Join%20the%20chat-5865F2?logo=discord&logoColor=white)](https://discord.gg/6HG8ac8XWZ)

Weaselway runs a GPU-accelerated Linux desktop on WSL2 and shows it in a
window on Windows. The releases are NixOS-WSL images with GNOME or Plasma.
This README explains how to install, use and configure it.
[ARCHITECTURE.md](ARCHITECTURE.md) explains how it works.

https://github.com/user-attachments/assets/c2fdf430-20aa-44d1-a933-d45aed222576

Chromium on the GNOME desktop runs a WebGL demo, while Windows' Task Manager
shows the GPU at work.

The compositor runs unmodified. The `dxgdrm` kernel module gives it a virtual
display that it drives like a monitor through KMS (the kernel interface for
display output). Mesa's `d3d12` driver (which runs OpenGL and Vulkan on
Direct3D 12) renders on the GPU that Windows exposes to WSL. The viewer is a
Windows build of FreeRDP (an open-source Remote Desktop client). It shares GPU
textures with the WSL VM, and the `weaselwayd` daemon draws each finished
frame into one of them, so the frame stays on the GPU. If the viewer cannot
share a texture, weaselwayd sends the frames through shared memory instead.
Keyboard, mouse, touchpad and audio go over the Remote Desktop connection.

Any Wayland compositor that can drive a display through KMS runs this way.
Besides GNOME and Plasma, sway, Weston, Hyprland and others start through a
session script you provide. See [Sessions](#sessions).

Each image contains the patched Mesa, the kernel module, weaselwayd, the audio
configuration and the viewer. You install nothing else, on Windows or in the
distro.

- [Quick start](#quick-start)
- [Requirements](#requirements)
- [Installation](#installation)
- [Using it](#using-it)
- [Sessions](#sessions)
- [Configuration](#configuration)
- [Updating](#updating)
- [Troubleshooting](#troubleshooting)
- [Limitations](#limitations)
- [Further reading](#further-reading)
- [Development](#development)

## Quick start

Download an image from the
[latest release](https://github.com/weaselway/weaselway/releases/latest),
then import and start it in PowerShell:

```powershell
wsl --install --from-file nixos-weaselway-<desktop>-<arch>-<version>.wsl --name Weaselway
wsl -d Weaselway
```

Inside the distro, start the desktop and open it in a window:

```sh
ww-start-session
ww-start-viewer
```

## Requirements

- Windows with WSL2. On Windows on ARM, use the `arm64` images, or the
  installer with Ubuntu or Fedora.
- A GPU with a Windows driver that supports WSL GPU compute (the same driver
  that provides GPU access to other WSL distros).
- One of the WSL kernels listed in
  [wsl-kernel's kernel releases](https://github.com/weaselway/wsl-kernel#kernel-releases).
  The `dxgdrm` module is built for these kernel releases, and another
  release cannot load it. A kernel added there reaches weaselway with its
  next release. Check yours with `uname -r` inside any WSL distro. [Updating](#updating) explains what
  to do when WSL updates its kernel.
- WSLg enabled, which is the default. weaselwayd needs a shared memory
  region that WSL creates only for WSLg, so
  `guiApplications=false` in `%USERPROFILE%\.wslconfig` does not work.
- Disk space for the image: the downloads are 1.3 GiB (GNOME) and 1.7 GiB
  (Plasma), and the imported distro takes more.
- For USB devices and Bluetooth only:
  [usbipd-win](https://github.com/dorssel/usbipd-win).

<!-- TODO(maintainer): add the minimum Windows build and WSL version that have
     been tested (the output of `wsl --version`), and a rough RAM figure. -->

## Installation

The release images are the quickest way in. To add weaselway to a NixOS-WSL
system you already have, see
[Into an existing NixOS-WSL system](#into-an-existing-nixos-wsl-system).
[distro/README.md](distro/README.md) installs it into an Ubuntu, Fedora, Arch
Linux or CachyOS distro instead.

By default, programs draw with the Windows Direct3D 12 driver. On x86_64 they
can use the Windows Vulkan driver instead, through
[wulkan](https://github.com/weaselway/wulkand) (experimental, see the
[limitations](#limitations)). Turn it on with `weaselway.wulkan.enable` in the
NixOS configuration, or with the installer's option `--venus`.

### From the image

1. Download `nixos-weaselway-gnome-amd64-<version>.wsl` or
   `nixos-weaselway-plasma-amd64-<version>.wsl` from the
   [latest release](https://github.com/weaselway/weaselway/releases/latest).
   The two differ only in the desktop they carry. The `arm64` images are for
   Windows on ARM. Releases up to v1.12.2 name the images without the
   architecture. Each CI run also uploads all four as the artifacts
   `nixos-weaselway-<desktop>-<arch>-<commit>`, which are kept for a day. To build one yourself, see [Building](ARCHITECTURE.md#building).

2. Import it in PowerShell:

   ```powershell
   wsl --install --from-file nixos-weaselway-<desktop>-<arch>-<version>.wsl --name Weaselway
   ```

3. Start the distro:

   ```powershell
   wsl -d Weaselway
   ```

   The shell runs as the user `nixos`, with the password `nixos`. Plasma asks
   for it on the lock screen; `sudo` does not ask for it. Change it with
   `passwd`. GNOME has no lock screen here: gnome-shell only locks when its
   display manager (GDM) runs, and the session starts without one. Lock
   Windows instead.

[Using it](#using-it) continues from here.

### Into an existing NixOS-WSL system

The weaselway flake (a Nix project whose inputs are pinned in `flake.lock`)
provides a NixOS module. This flake adds it to a NixOS-WSL system. Pick one of
the three `nixpkgs` lines;
[nixpkgs and the binary cache](#nixpkgs-and-the-binary-cache) explains the
difference.

```nix
{
  inputs = {
    weaselway.url = "github:weaselway/weaselway";
    # Only for the third option below.
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
  };

  outputs =
    inputs@{ weaselway, ... }:
    let
      # weaselway's stable nixpkgs, everything cached:
      nixpkgs = weaselway.inputs.nixpkgs;
      # weaselway's nixos-unstable, everything cached:
      # nixpkgs = weaselway.inputs.nixpkgs-unstable;
      # your own: Mesa, mutter, KWin and what links them compile locally:
      # nixpkgs = inputs.nixpkgs;
    in
    {
      nixosConfigurations.nixos = nixpkgs.lib.nixosSystem {
        modules = [
          weaselway.inputs.nixos-wsl.nixosModules.default
          weaselway.nixosModules.weaselway
          ./configuration.nix
        ];
      };
    };
}
```

`configuration.nix` needs at least `wsl.enable = true;`,
`weaselway.enable = true;` and a desktop, for example
`services.desktopManager.gnome.enable = true;`. The image's
[configuration.nix](nix/image-gnome/configuration.nix) is a complete example.

### Uninstalling

In PowerShell:

```powershell
wsl --unregister Weaselway
```

Then delete the desktop shortcut if you installed it.

## Using it

### Start and stop the desktop

`ww-start-session` starts the desktop on the virtual display and returns when
it is running. `ww-start-session stop` stops it.

The distro keeps running for as long as the session does, also with no WSL
window open. Once the session is stopped, WSL stops the distro after 15
seconds.

### Open the viewer

`ww-start-viewer` opens the desktop in a window on Windows and returns. The
viewer keeps running and writes its log to
`/run/user/1000/weaselway-viewer.log`. `DEBUG=1 ww-start-viewer` runs it in
the foreground and prints the log on the terminal instead.

The viewer, `sdl-freerdp.exe`, runs from inside the image, so nothing is
installed on the Windows side. Closing its window does not end the session.
To reconnect, run `ww-start-viewer` again.

![The GNOME desktop in its Windows window, showing Chromium's GPU status page and NetQuake](docs/screenshot.png)

### How the frames reach the viewer

The viewer shares two GPU textures per window with the WSL VM, and weaselwayd
draws the desktop's frames straight into them. Without these textures, each
frame goes through shared memory: it is copied from the GPU to memory and
back. Sharing saved about 10 ms of work per frame at 2560x1440 on an Intel
HD 630. It needs no installation and no administrator rights, but it relies
on undocumented parts of Windows
([0039](docs/adr/0039-gpu-buffers-over-vail.md)).

When the viewer starts, a note in its window names the path the frames take.
Green means they stay on the GPU. Yellow means they go through system memory:
through shared memory, or across GPUs when the desktop renders on another GPU
than the one the viewer draws on. The viewer falls back to shared memory
whenever it cannot share a texture, and `ww-start-viewer -sdl-vail` turns the
sharing off.

### HDR

When Windows has HDR on for the monitor the viewer's window is on, the
virtual monitor offers HDR to the desktop as well. Turn it on in the
desktop's display settings, as on a real HDR monitor. On Hyprland, set `cm`
to `hdr` and `bitdepth` to 10 in the monitor rule. When Windows turns HDR
off, or the window moves to a monitor without HDR, the desktop falls back to
SDR ([0042](docs/adr/0042-hdr-follows-windows.md)).

The desktop's SDR brightness (how bright it draws normal windows in HDR
mode) is not taken from Windows. To make normal windows and the mouse
pointer look as bright as in Windows, set it to Windows' SDR white level:

- On a laptop's built-in screen, use 80 nits and change the brightness with
  Windows' brightness slider.
- On an external monitor, use the value of Windows' SDR content brightness
  setting.

Plasma calls it "SDR brightness", in nits. GNOME's brightness slider sets
203 nits times its percentage, so 80 nits is about 39%.

Without HDR in Windows, `ww-start-viewer /hdr:always` lets the desktop render
HDR anyway, and the viewer fits the picture into SDR. `/hdr:off` never offers
HDR to the desktop. See [HDR](docs/VIEWER.md#hdr).

### Desktop shortcut

```sh
ww-install-viewer-link
```

This puts a shortcut named "Weaselway" on the Windows desktop;
`ww-install-viewer-link <name>` uses another name. The shortcut starts the
distro and the session if they are not running, then opens the viewer. A
console window stays open next to the viewer and closes with it. It starts
minimized if sudo needs no password, as on the NixOS images; otherwise it
shows the sudo prompt that starting the session needs.

<!-- IMAGE (small): the "Weaselway" shortcut on the Windows desktop. -->

### Keyboard, touchpad and audio

The session sees an ordinary keyboard. Set the layout in the desktop's own
keyboard settings, not in the viewer.

The viewer forwards touchpad gestures with three or more fingers, audio
playback and the microphone. The session sees a touchpad of its own, so the
desktop's swipe and pinch gestures work.

To leave all of the touchpad to the session, start the viewer with
`ww-start-viewer /sdl-touchpad-raw` (experimental). Then pointer motion, taps
and scrolling come from the desktop's touchpad settings too, not from
Windows'. Right Ctrl+Right Shift+T switches between this and Windows handling
one and two fingers.

If Windows' own three- and four-finger swipes and taps get in the way, run
`ww-disable-touchpad-gestures`. It asks first, then sets them to "Nothing"
for your Windows user and restarts Windows Explorer. Turn them back on in
Settings > Bluetooth & devices > Touchpad.

On a laptop, the desktop shows the battery's charge as Windows reports it.

<!-- VIDEO (short GIF, 5 s): a three-finger swipe opening the GNOME overview in
     the viewer. Touchpad gestures are unusual for a remote desktop and hard to
     explain in words. A screen recording of the trackpad is not needed, the
     desktop reacting is enough. -->

### USB devices and Bluetooth

usbipd-win shares USB devices from Windows with WSL. Its latest release,
5.3.0 from October 2025, does not work well with cameras. Install a newer
build from its
[Build workflow](https://github.com/dorssel/usbipd-win/actions/workflows/build-installer.yml?query=branch%3Amaster+is%3Asuccess)
instead: open the most recent run and download the artifact
`usbipd-win_<version>_x64.msi` (GitHub requires a login for this). Build
5.3.1 from there works with cameras. For
devices other than cameras, `winget install usbipd` installs the release.

Then share a device once, in a PowerShell with administrator rights:

```powershell
usbipd list
usbipd bind --busid <BUSID>
```

Sharing survives reboots. Attaching does not: `usbipd attach --wsl --busid
<BUSID>` connects the device until it is unplugged or WSL stops. Weaselway
loads `vhci_hcd` (the kernel's USB/IP client) at boot, which the attach needs.

To keep devices attached, list them in `weaselway.usbip.devices` by the
VID:PID that `usbipd list` shows:

```nix
weaselway.usbip.devices = [ "2357:0604" ];
```

A service then checks every second and attaches each listed device that is
shared but not attached, also after it is plugged in again. It runs only when
the list is not empty, and logs to `journalctl -u weaselway-usbipd-auto-attach`.
In a distro set up with `distro/install.py`, pass the list as
`--usbip-devices 2357:0604`.

WSL's kernel has no rfkill (the kernel's switch for radios), and GNOME hides a
Bluetooth adapter without it. `weaselway.bluetooth.enable = true;` loads
Bluetooth modules rebuilt with rfkill in place of WSL's own, plus the firmware
for Realtek adapters. Common USB sticks with Realtek, Barrot, Actions or CSR
chips work.

The rebuilt modules have to load before WSL's own, so attach the adapter after
the distro started. An adapter in `weaselway.usbip.devices` is attached late
enough. If it was attached earlier, `systemctl status wsl-bluetooth-modules`
says so. Then run `wsl --shutdown`, start the distro and attach it again.

## Sessions

`ww-start-session [session]` accepts the following sessions. Without an
argument it starts the one set in `weaselway.session`: `gnome` in the GNOME
image and `plasma` in the Plasma image.

| Session | What it starts |
|---|---|
| `gnome` | The GNOME desktop, as a display manager would start it |
| `plasma` | The Plasma desktop |
| `custom` | Your compositor, through `custom-weaselway-session` |
| `gnome-shell` | GNOME Shell alone, for debugging |
| `kwin` | KWin with a terminal, for debugging |

<!-- IMAGE (three thumbnails in a row, same width): GNOME, Plasma and sway, each
     in its Windows window. Shows the "any compositor" claim, which is only text
     today. Put them right above or below this table. -->

The two debugging sessions leave out the services that `gnome-session` and
Plasma start (settings daemon, keyring, portals and so on). Much of the
desktop does not work in them.

### Other compositors

`ww-start-session custom` runs the executable `custom-weaselway-session` from
your `PATH`. It runs in the same logind session on the seat as the built-in
sessions, so the compositor it starts gets the display and the input devices.
The script sets the environment the compositor needs and ends by executing
it. It points the compositor at dxgdrm's card, since from kernel 6.18.54.1 on
`card0` belongs to WSL's vgem (a virtual graphics device that cannot render):

```nix
environment.systemPackages = [
  pkgs.sway
  (pkgs.writeShellScriptBin "custom-weaselway-session" ''
    export XDG_CURRENT_DESKTOP=sway
    export WLR_DRM_DEVICES=/dev/dri/by-path/platform-dxgdrm-card
    exec sway "$@"
  '')
];
```

[examples/custom-weaselway-session](examples/custom-weaselway-session) does
the same for sway without a rebuild. Its `nix-shell` shebang fetches sway when
the session starts.

To make a custom session the default, set `weaselway.session = "custom"`.

niri takes the GPU from its config instead of the environment. This
configuration builds niri's default config with dxgdrm's render node added:

```nix
environment.systemPackages =
  let
    niriConfig = pkgs.runCommand "niri-config.kdl" { } ''
      cat ${pkgs.niri.src}/resources/default-config.kdl - > $out <<'EOF'
      debug {
          render-drm-device "/dev/dri/by-path/platform-dxgdrm-render"
      }
      EOF
    '';
  in
  [
    pkgs.niri
    pkgs.alacritty # Super+T in niri's default config
    pkgs.fuzzel # Super+D
    pkgs.waybar # started by the default config
    pkgs.xwayland-satellite # niri starts it for X11 apps
    (pkgs.writeShellScriptBin "custom-weaselway-session" ''
      export XDG_CURRENT_DESKTOP=niri
      exec niri --config ${niriConfig} "$@"
    '')
  ];
```

To keep the config in your home directory instead, copy niri's
[default config](https://github.com/YaLTeR/niri/blob/main/resources/default-config.kdl)
to `~/.config/niri/config.kdl`, add the `debug` block, and drop `--config`.

niri 26.04 was tested with this config on the GNOME image: the viewer shows
niri, the clipboard works, and niri follows the size of the viewer window.
Keyboard, mouse, audio and X11 apps have not been tested.

Hyprland takes the card from `AQ_DRM_DEVICES`. `programs.hyprland.enable`
installs Hyprland and aquamarine with weaselway's patches, see
[Compositor patches](ARCHITECTURE.md#compositor-patches). CI builds them
into the binary cache.

```nix
programs.hyprland.enable = true;
environment.systemPackages = [
  pkgs.kitty # Super+Q in Hyprland's default config
  (pkgs.writeShellScriptBin "custom-weaselway-session" ''
    export XDG_CURRENT_DESKTOP=Hyprland
    export AQ_DRM_DEVICES=/dev/dri/by-path/platform-dxgdrm-card
    exec Hyprland "$@"
  '')
];
```

With `weaselway.wulkan.enable`, both examples need another device path: the
number in `/dev/dri/by-path/platform-wulkan.<n>.auto-card` and `-render` can
change, so let the script find it with
`echo /dev/dri/by-path/platform-wulkan.*-card`. niri's config takes no
pattern; the script has to write the path into it. Hyprland also needs
`hl.config({ cursor = { use_cpu_buffer = 1 } })` in its `hyprland.lua`.
Without it, Hyprland draws the cursor into the picture and sends a frame for
every mouse move.

COSMIC runs as a custom session too. Its compositor, cosmic-comp, takes the
GPU as a device number, and it keeps its first size when the viewer window
changes size: it ignores new modes of a display that stays connected
([pop-os/cosmic-epoch#1351](https://github.com/pop-os/cosmic-epoch/issues/1351)).
The patch in [patches/cosmic-comp](patches/cosmic-comp), in the directory of
your cosmic-comp release series (such as `1.11`), fixes the resizing.
weaselway does not apply it: copy it to
`/etc/nixos/cosmic-comp-mode-changes.patch` and add it in `configuration.nix`:

```nix
services.desktopManager.cosmic.enable = true;
weaselway.session = "custom";
environment.systemPackages = [
  (pkgs.writeShellScriptBin "custom-weaselway-session" ''
    dev=$(stat -L -c '%Hr:%Lr' /dev/dri/by-path/platform-dxgdrm-render)
    export COSMIC_RENDER_DEVICE=$dev COSMIC_DRM_ALLOW_DEVICES=$dev
    exec start-cosmic "$@"
  '')
];
nixpkgs.overlays = [
  (final: prev: {
    cosmic-comp = prev.cosmic-comp.overrideAttrs (old: {
      patches = (old.patches or [ ]) ++ [ ./cosmic-comp-mode-changes.patch ];
      doCheck = false; # the test build needs more than 16 GB of memory
    });
  })
];
```

On the GNOME image, also set `services.orca.enable = lib.mkForce false;`,
because GNOME and COSMIC set it to different values. The patch is for
COSMIC 1.11, which is in nixos-unstable as of 2026-11-26. With it,
cosmic-comp is built from source, which takes about 20 minutes. It was tested
on the GNOME image: COSMIC follows the viewer window, but the panel and the
dock sometimes keep their old size until their content changes.

## Configuration

### Changing the system

The image ships its own NixOS configuration as a flake in `/etc/nixos`:

- `flake.nix` takes weaselway (`github:weaselway/weaselway`) as an input, and
  with it the matching nixpkgs and NixOS-WSL.
- `configuration.nix` is the system configuration, the same file the image
  was built from
  ([nix/image-gnome/configuration.nix](nix/image-gnome/configuration.nix) or
  [nix/image-plasma/configuration.nix](nix/image-plasma/configuration.nix)).
  It also selects the desktop.

To change the system, edit `configuration.nix` and rebuild:

```sh
sudo -e /etc/nixos/configuration.nix
sudo nixos-rebuild switch
```

The hostname is `nixos`, so `nixos-rebuild` selects
`nixosConfigurations.nixos` without a `#name` argument.

Everything else is standard NixOS: add packages to
`environment.systemPackages`, set `time.timeZone` and so on. The image
deviates from the NixOS defaults in two places:

- sshd is disabled. To log in over SSH, uncomment `services.openssh.enable`,
  and change the password with `passwd` or add a key first. With mirrored WSL
  networking the distro is reachable from the LAN.
- The screen reader is not installed, because Orca's voices add about 650 MB.
  To install it, delete the two lines marked in `configuration.nix`.

### Options

| Option | Default | Sets |
|---|---|---|
| `weaselway.enable` | `false`, `true` in the image | Mesa, dxgdrm, weaselwayd, audio and the scripts |
| `weaselway.adapter` | `null` | The GPU to render on |
| `weaselway.mesaExtensionOverrides` | `[ ]` | OpenGL extensions to report or hide |
| `weaselway.session` | `"gnome"` | The default session |
| `weaselway.bluetooth.enable` | `false` | Bluetooth modules with rfkill |
| `weaselway.usbip.devices` | `[ ]` | USB devices to keep attached |
| `weaselway.idle.leaveToWindows` | `true` | No idle lock or screen off in the desktop |
| `weaselway.copyTo` | `null` | Windows directory to run the viewer and wulkan from |
| `weaselway.wulkan.enable` | `false` | Rendering with the Windows Vulkan driver (experimental, x86_64) |
| `weaselway.wulkan.poolSize` | `2048` | MiB of memory for buffers the CPU can map, with wulkan |

- **`weaselway.adapter`** matches a part of the GPU's name, for example
  `"nvidia"` or `"Intel"`. `null` selects the first adapter Windows lists.
  `ww-start-session --adapter <name>` overrides it for one session without a
  rebuild.
- **`weaselway.session`** is the session `ww-start-session` starts when given
  none, one of those under [Sessions](#sessions).
- **`weaselway.bluetooth.enable`** and **`weaselway.usbip.devices`** are
  described under [USB devices and Bluetooth](#usb-devices-and-bluetooth).
  The service behind `weaselway.usbip.devices` expects usbipd-win in its
  default location, `C:\Program Files\usbipd-win`.
- **`weaselway.idle.leaveToWindows`** leaves locking and turning off the
  screen to Windows. GNOME then never counts as idle, and Plasma neither
  dims, turns off nor locks the screen when idle. These are defaults, which
  the desktop's settings can still change. Set it to `false` for the
  desktops' own defaults.
- **`weaselway.copyTo`** is described under [Viewer options](#viewer-options). It was
  called `weaselway.viewer.copyTo`; the old name still works, with a warning.
- **`weaselway.mesaExtensionOverrides`** goes into Mesa's
  `MESA_EXTENSION_OVERRIDE`. `"+GL_name"` reports an extension that the driver
  lacks, `"-GL_name"` hides one. With `weaselway.wulkan.enable`, OpenGL is 4.3
  on Intel GPUs, because Intel's Windows Vulkan driver lacks a vertex format.
  `[ "+GL_ARB_vertex_type_10f_11f_11f_rev" ]` makes it 4.6, but a program that
  uses the format can then draw wrong output or crash.

### Viewer options

`ww-start-viewer` appends its arguments to the `sdl-freerdp.exe` command line,
so any FreeRDP option can be added or overridden for one run. These are the
ones you are most likely to need:

| Option | Effect |
|---|---|
| `/f` | Start in fullscreen |
| `/w:<width> /h:<height>` | Window size at start, 1280x768 by default |
| `/sdl-windows:<count>` | The desktop as up to four monitors, one window each |
| `/mouse:relative` | Capture the mouse, for games and 3D views |
| `/sdl-touchpad-raw` | Send every touchpad finger to the desktop (experimental) |
| `/sdl-draw-cursor` | Draw the desktop's cursor in the viewer, for niri (experimental) |
| `/sdl-show-stats[:<scale>]` | Overlay with frame rate and timings |
| `/hdr:<mode>` | When to offer HDR to the desktop: `auto`, `always`, `tonemap` or `off` |
| `/sdl-allow-screensaver:off` | Keep the monitor on while the viewer runs |
| `/hotkey-mod:<keys>` | Keys to hold for the hotkeys, like `lctrl+lalt` |
| `-sdl-vail` | Do not share GPU textures with the VM, see [How the frames reach the viewer](#how-the-frames-reach-the-viewer) |

[docs/VIEWER.md](docs/VIEWER.md) explains each option and why you might use
it, and lists the hotkeys.

The desktop takes the size of the window, also when you resize it later.
The sections below and [Keyboard, touchpad and audio](#keyboard-touchpad-and-audio)
describe the options in more detail.

While the viewer has the focus, hold Right Shift+Right Ctrl and press one of
these keys:

| Key | Action |
|---|---|
| Enter | Fullscreen on or off |
| G | Capture or release the keyboard, and the mouse with `/mouse:relative` |
| N / X | Add a monitor window, or close the focused one |
| T | Switch the touchpad mode, with `/sdl-touchpad-raw` only |
| A | Stats overlay on or off |
| P | Outlines of the regions each frame changes on or off |
| M | Minimize |
| D | Disconnect and close the viewer |
| H | Show these keys in the window |

To hold other keys instead, pass them to `/hotkey-mod`, joined by `+`, for
example `ww-start-viewer /hotkey-mod:lctrl+lalt`. The names are `lctrl`,
`rctrl`, `lshift`, `rshift`, `lalt`, `ralt`, `lwin` and `rwin`. Each names
the left or right key only, because the viewer waits for every listed key.

The viewer lets Windows turn the monitor off and start the screen saver
(`/sdl-allow-screensaver`). Without that option, SDL keeps the monitor on
while the viewer runs, even when Windows is locked.

When an application in the desktop asks the desktop not to sleep or not to
blank the screen, for example a video player, the viewer passes this on.
Windows then does not go to sleep on its own, and keeps the monitor on
until you lock Windows. `powercfg /requests` lists the viewer while this holds.

`ww-start-viewer /sdl-windows:2` shows the desktop as two monitors, each in a
window of its own, which can be resized and moved to different Windows
monitors. Up to four work. Right Shift+Right Ctrl+N opens one more window at
runtime, and Right Shift+Right Ctrl+X closes the focused one, but never the
last. These keys also work without `/sdl-windows`, but not in fullscreen.
Each monitor can have its own scale in the desktop's display settings, and
the desktop can arrange the monitors differently from the windows. The
pointer still lands where it is in the viewer window.

`ww-start-viewer /mouse:relative` is for games and 3D views that turn the
camera with the mouse. While the viewer window has the focus, it captures
the mouse and the keyboard and sends the mouse's motion as it is, so the
mouse never stops at the edge of the screen. The cursor stays visible where
the desktop puts its pointer. Right Shift+Right Ctrl+G releases and
captures again, and switching to another window releases too. While the
mouse is not captured, a note at the bottom of the window says so.

With `/mouse:relative`, Windows applies no pointer speed or acceleration
("Enhance pointer precision") to the captured mouse. The desktop applies its
own instead, so you set both in its mouse settings, for example
Settings → Mouse & Touchpad in GNOME. With Mouse Acceleration off there, the
desktop only scales the motion by the pointer speed.

To run a different build of the viewer, set `WEASELWAY_VIEWER`:

```sh
WEASELWAY_VIEWER=/mnt/c/Weaselway/sdl-freerdp.exe ww-start-viewer
```

The viewer runs from the store, over `\\wsl.localhost`. To run it from a
Windows directory instead, set `weaselway.copyTo` in
`/etc/nixos/configuration.nix`:

```nix
weaselway.copyTo = "/mnt/c/work";
```

`ww-start-viewer` then copies the viewer and its DLLs to
`C:\work\<hash>\` and runs it from there. `<hash>` is the store hash of the
viewer build, so it changes only when the viewer changes. A directory that is
there is never replaced; old ones can be deleted. With
`weaselway.wulkan.enable`, `wulkan-host.exe` is copied and run the same way.

### nixpkgs and the binary cache

The image runs on the stable NixOS release. weaselway's lock also pins
nixos-unstable. CI builds both and pushes the results to
[weaselway.cachix.org](https://weaselway.cachix.org), a binary cache (a server
with prebuilt packages) that the image is configured to use. Both are updated
weekly, the stable one on Fridays and unstable on Saturdays, and CI commits a
new lock only after it has built it.

To switch the image to unstable, change this line in `/etc/nixos/flake.nix`
and rebuild:

```nix
nixosConfigurations.nixos = weaselway.inputs.nixpkgs-unstable.lib.nixosSystem {
```

A flake of your own selects nixpkgs the same way, see
[Into an existing NixOS-WSL system](#into-an-existing-nixos-wsl-system).

Some packages are not on cache.nixos.org: the patched Mesa and mutter,
gnome-shell (which links mutter), weaselwayd and the kernel tree dxgdrm is
built against. A configuration change that alters one of them compiles it
locally, which takes time and a few GB of disk space. Weaselway also patches
KWin, so enabling Plasma downloads KWin and the packages that depend on it
from the cache, or compiles them if CI has not built that combination.

The viewer and NixOS-WSL always come from weaselway's stable nixpkgs,
whichever one the system uses, so they stay cached. The kernel modules are
built with a nixpkgs pinned in
[wsl-kernel](https://github.com/weaselway/wsl-kernel). Do not set
`inputs.weaselway.inputs.nixpkgs.follows`: it would move the viewer and
NixOS-WSL to your nixpkgs as well, so that the viewer and NixOS-WSL are no
longer cached and compile on your machine.

## Updating

`/etc/nixos/flake.lock` pins weaselway to the commit the image was built from,
so a rebuild after a configuration change updates nothing. To update, move
the lock forward and rebuild:

```sh
sudo nix flake update --flake /etc/nixos
sudo nixos-rebuild switch
```

This updates weaselway together with nixpkgs, NixOS-WSL, Mesa, the kernel
module, weaselwayd and the viewer, to versions that were built and tested
together.

The first update of a system built on NixOS 26.05 (weaselway v1.14.1 or
older) needs one more word, or `nixos-rebuild` stops with
``version `OPENSSL_3.6.0' not found``:

```sh
sudo env -u LD_LIBRARY_PATH nixos-rebuild switch
```

The running system's OpenSSL, which `LD_LIBRARY_PATH` points at for the
Windows drivers, does not fit the new system's programs. Later updates use
the normal command.

After a rebuild, restart the session so that it uses the new Mesa:
`ww-start-session stop`, then `ww-start-session`. If the kernel module
changed, run `wsl --shutdown` instead.

To undo an update, switch back to the previous generation (the system build
NixOS kept from before the update):

```sh
sudo nixos-rebuild switch --rollback
```

`wsl --update` can install a WSL kernel that no Weaselway release supports
yet. The module is then missing, and no session starts until a release adds
that kernel, because each kernel needs its own build of `dxgdrm` with the
kernel's configuration and compiler. While you rely on Weaselway, hold off on
`wsl --update` until a release lists the new kernel under
[Requirements](#requirements).

## Troubleshooting

### The viewer window stays empty or closes immediately

Check `journalctl --user -u weaselwayd`. The message "waiting for the
compositor's first commit" means that no session is running; start one with
`ww-start-session`.

weaselwayd does not start without the shared memory region, and
`systemctl status weaselway-prep` reports why it is missing. Check that
`.wslconfig` does not contain `guiApplications=false`, and that you ran
`wsl --shutdown` after changing it.

### `ww-start-session` fails

`journalctl -u weaselway-session` contains the compositor's output.

If `systemctl status weaselway-prep` says that the dxgdrm module is missing for
this WSL kernel, `uname -r` differs from the kernels the release was built
for. This usually follows a `wsl --update`, see [Updating](#updating).

### The desktop shows no audio devices

`wpctl status` should list "Remote Desktop Audio", and
`/run/user/1000/pulse/native` should be a socket, not a symbolic link.

### The picture is wrong or slow

Two viewer options help with display problems. They can be combined.

```sh
ww-start-viewer /sdl-show-stats:2   # frame timings and graphs, text at 2x
ww-start-viewer /sdl-show-damage    # outline the regions updated in each frame
```

The value after `/sdl-show-stats` is the text scale and is optional. The
overlay shows `upload vail` while the viewer draws from shared GPU textures.
When the shared textures fail, weaselwayd logs the reason
("VAIL: <reason>; gfxredir from now on") to `journalctl --user -u weaselwayd`.
Right Shift+Right Ctrl+A and Right Shift+Right Ctrl+P turn the two overlays
on and off while the viewer runs. Right Shift+Right Ctrl+H lists all of the
viewer's hotkeys.

<!-- IMAGE + VIDEO: (1) a screenshot of a 2560x1440 session with the
     /sdl-show-stats overlay showing 60 fps, with the GPU named in the caption.
     That backs the performance claim on the profile page with numbers.
     (2) a short GIF of /sdl-show-damage while scrolling a page or moving a
     window: only the tinted rectangles are updated, which shows why the
     transfer is cheap. -->

[Debugging](ARCHITECTURE.md#debugging) in ARCHITECTURE.md lists further checks.

## Limitations

- Weaselway supports only the WSL kernel releases listed under
  [Requirements](#requirements). See [Updating](#updating) for `wsl --update`.
- The scale factor of the Windows display is not passed on. The viewer shows
  the desktop in physical pixels, so at 150% in Windows the desktop looks
  smaller than Windows applications. Set the scale in the desktop's display
  settings, per monitor if your Windows monitors use different scales.
- A touchscreen works like a touchpad: a finger moves the pointer from
  where it is, instead of touching the spot under it.
- The viewer works only in the Windows session that started WSL. If WSL was
  started over SSH, from Remote Desktop or by a scheduled task,
  `ww-start-viewer` says so. Then run `wsl --shutdown` and start the distro
  from the desktop.
- Compositors other than GNOME, Plasma and Hyprland have seen little testing. If one
  does not start on the virtual display, please open an issue.
- sway and other compositors built on wlroots send the whole screen to the
  viewer each time the mouse moves, which costs CPU time while you move it.
- On niri, cursors whose pointing pixel is not the top-left corner, such as
  the resize arrows, show a few pixels off. Start the viewer with
  `ww-start-viewer /sdl-draw-cursor` to fix that. The cursor then trails
  the mouse slightly.
- Sharing GPU textures with the VM has been tested on one laptop only: with
  GNOME on its Intel GPU and on its NVIDIA GPU, and with Plasma.
- On Intel GPUs, nixpkgs' Blender crashes with its OpenGL backend when it
  compiles shaders for the material preview. The build from blender.org
  works.
- HDR has been tested on an Intel GPU only. After Windows turns HDR off and
  on again, GNOME stays in SDR: turn HDR on again in its display settings.
  niri has no HDR output.
- wulkan (`weaselway.wulkan.enable`, or `--venus` in the installer) is
  experimental. It has been tested on one Intel GPU only. Video decoding on the
  GPU does not work with it, and only one running distro at a time can use it.

[Known issues](ARCHITECTURE.md#known-issues) in ARCHITECTURE.md has the
details.

## Further reading

- [ARCHITECTURE.md](ARCHITECTURE.md) describes how the parts fit together,
  [how to build](ARCHITECTURE.md#building) the images and
  [how to debug](ARCHITECTURE.md#debugging) them.
- [docs/adr](docs/adr) holds the architecture decision records, one file per
  design decision with its reasons.
- [CHANGELOG.md](CHANGELOG.md) lists the changes in each release.
- [distro/README.md](distro/README.md) installs weaselway on Ubuntu, Fedora,
  Arch Linux or CachyOS instead of NixOS.

## Development

Work happens on the `dev` branch. Commits, pushes and pull requests go to
`dev`, and CI builds and tests it like `main`. The weekly nixpkgs update and
the daily patch ports go to `dev` too. `main` holds the latest
release and gets no commits of its own: to release, tag the release commit on
`dev` and fast-forward `main` to it. A plain `git clone` and the flake input
`github:weaselway/weaselway` therefore get the latest release.

## A note on AI

AI was used heavily throughout this project. This is not meant to be a
beautiful piece of software. It is meant to solve a problem I have: I want
to be able to use GNOME on my Windows machine.
