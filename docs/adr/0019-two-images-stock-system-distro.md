# 0019. Two images, GNOME and Plasma, on WSL's stock system distro

Status: Accepted

## Context

Once the transport was derived in the user distro (see 0003), the custom WSLg
system image was no longer needed: the shared memory exists whenever GUI
applications are enabled, and the stock system distro's Weston and PulseAudio
do not get in the way. Installing Plasma on the GNOME image means a long build
of the patched KWin, and GNOME and Plasma conflict in NixOS on
`programs.ssh.askPassword` and `services.orca.enable`.

GitHub limits a release asset to 2 GiB.

## Decision

- Two images are built and released per architecture,
  `nixos-weaselway-gnome-<arch>-<tag>.wsl` and
  `nixos-weaselway-plasma-<arch>-<tag>.wsl`, with `<arch>` `amd64` or
  `arm64`. They differ only in `configuration.nix`. Releases up to v1.12.2
  name them without the architecture. The Plasma one sets
  `services.desktopManager.plasma6.enable` and `weaselway.session = "plasma"`,
  and does not install GNOME.
- A system runs one desktop, turned on with its stock NixOS option. The module
  has no fixes for both together, and applies its Plasma fixes (see 0014)
  whenever Plasma is on. `weaselway.plasma.enable` is an alias for the stock
  option, for configurations written before.
- The custom system image and `ww-install-system-image` are gone.
- The images leave out what is large and rarely needed: Orca and
  speech-dispatcher (about 650 MB of voices, `f59a539`), and in the Plasma
  image Elisa,
  the X11 KWin, krdp, extra wallpapers, the PIM runtime and Discover
  (`224be3a`). Orca is turned off in each `configuration.nix`, which says how
  to add them back.
- dxgdrm's package carries no reference to the kernel tree (see dxgdrm 0010).

## Consequences

- The images of v1.11.1 are 1.27 GiB (GNOME) and 1.69 GiB (Plasma). The
  kernel toolchain or the voices would each push an image over the limit if
  they found their way back into the closure; the kernel tree would add about
  130 MB.
- The module enables no desktop; each image's `configuration.nix` does
  (`edb74dd`). A system built from the module alone has to enable one, and
  `weaselway.session` defaults to `gnome`. An assertion checks that the
  session's desktop is on.
- A system with both desktops fails to evaluate until it settles
  `programs.ssh.askPassword` and `services.orca.enable` itself.
  `ww-start-session plasma` on the GNOME image points to the Plasma image.
- WSL's system distro keeps running its own Weston and PulseAudio next to the
  session.
