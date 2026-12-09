# 0036. One Python installer for other distros, patching the distro's packages

Status: Accepted, narrowed by 0040

## Context

`ubuntu/install.sh` set up GNOME on Ubuntu, and `arch/install.sh` (#10) set up
Plasma on Arch Linux and CachyOS. About two thirds of the two Bash scripts
were the same: the Mesa build, weaselwayd, the releases, the units and the
environment. Each supported one desktop, Ubuntu's mutter was unpatched, and
features such as the Flatpak GL extension existed on one distro only.

## Decision

- `distro/install.py` replaces both scripts. It is one file, standard library
  only, so it runs with the distro's `python3` and nothing else. It is typed
  and checked with `mypy --strict`; the version logic has doctests.
- A `Distro` class per package manager (`Ubuntu`, `Fedora`, `Arch`) installs
  packages and rebuilds a package with patches. The rest is shared.
- Every desktop (GNOME, Plasma, Hyprland) and every option (Flatpak,
  Bluetooth) works on every distro, except Hyprland on Fedora, which has no
  Hyprland packages. Options not given on the command line
  are asked for; without a terminal the script stops instead.
- The compositor packages get the same patch series as the overlay, from
  `patches/index.json`, picked by upstream version (0013). A version that no
  series covers stops the script. FreeRDP's patches stay in `nix/`, picked
  in `BACKPORTS`. Ubuntu builds the source package with a
  `+weaselway1` version, Arch builds its PKGBUILD with `.1` appended to
  `pkgrel` and patches the tree between `makepkg --nobuild` and
  `--noextract`, so Arch's own `prepare()` stays untouched. makepkg has no
  directory for user patches.
- FreeRDP is rebuilt only where it links FFmpeg (Arch), for the PCM fix,
  and only before 3.34.2, which has the fix.
  The drdynvc patch from #10 is gone: weaselwayd has not called
  `drdynvc_server_start` since `187b0ea`.
- The Bluetooth modules need wsl-kernel's toolchain and prepared trees, which
  a distro does not have. Releases attach them per kernel
  (`wsl-bluetooth-<kernel>.tar.gz`, built from `nix/bluetooth-modules.nix`),
  and the script downloads them from the latest release.
- `--quick-build` compiles without optimization for CI.

## Consequences

- The script holds the patched packages (0040), so they get the distro's
  updates only when it runs again.
- New compositor releases need a patch series, as in the overlay; the
  daily patch update makes it when the patches apply cleanly.
- `--bluetooth` only works with a release that has the tarballs, the first
  one after this change.
- Releases carry the Bluetooth tarballs besides the two images (0027).
