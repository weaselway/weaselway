# 0040. The installer rebuilds the distro's Mesa package from the fork and holds it

Status: Accepted

## Context

`distro/install.py` (0036) compiled the Mesa fork with meson into
`/opt/weaselway/mesa` and put that directory first in the library search
path with `/etc/ld.so.conf.d/00-weaselway-mesa.conf`. The distro's Mesa
packages stayed installed. That needed workarounds: `LIBVA_DRIVERS_PATH`
for the VA-API driver, a link for the dzn Vulkan driver's manifest, and an
`LD_LIBRARY_PATH` fix on Ubuntu so that package builds did not pick up the
second Mesa. The package manager did not know about the files, and the
script pinned one Mesa commit (`MESA_REV`) for every distro, although
Ubuntu 26.04 and Fedora 45 ship Mesa 26.2 and Arch ships 26.3.

The rebuilt compositor packages had a second problem: a distro update
replaced them with the unpatched ones, and the desktop broke until the
script ran again. The same would happen to a Mesa package. Without the
fork's Mesa, the desktop does not render on the GPU, so the package must
stay.

Fedora 45 was asked for as a third distro. Its repositories have Mesa
26.2.8, mutter 51.1 and KWin 6.8.4, and no Hyprland.

## Decision

- The script rebuilds Mesa like the compositors: from the distro's source
  package, with the distro's packaging. It replaces the upstream tarball in
  the source package with `git archive` of the fork, under the same file
  name and top directory, and leaves out the distro's Mesa patches, whose
  upstream fixes the fork already has.
- `MESA_REVS` maps an upstream release series to the fork's branch for it:
  26.2 to `mesa-26.2.8-wsl`, 26.3 to `mesa-26.3.3-wsl`. A patch release of
  the same series builds from that branch. A series without a branch stops
  the script, like a compositor version without a backport.
- The packaging is edited down to the drivers of the NixOS image (d3d12,
  llvmpipe, softpipe and zink for OpenGL; dzn and lavapipe for Vulkan): in
  `debian/rules` on Ubuntu, in the spec on Fedora and in the PKGBUILD on
  Arch. Every edit matches a pattern in the packaging and stops the script
  when the pattern is gone, so a packaging change shows up as an error, not
  as a wrong build.
- Mesa builds after the compositors. Their build dependencies include
  Mesa's `-devel` packages, which require the distro's Mesa of the same
  version, and installing them would downgrade the rebuilt Mesa.
- After the builds the script holds every package it installed from a
  rebuild: `apt-mark hold` on Ubuntu, `dnf versionlock add` on Fedora, and
  an `IgnorePkg` line marked as the script's in `/etc/pacman.conf` on Arch.
  A rerun releases the holds, installs the distro's updates, rebuilds and
  holds again. No distro has a local hook that patches a package on every
  update, so a rerun is the update path.
- `Fedora` is a third `Distro` class. It installs without weak
  dependencies, which keeps out GDM, SDDM and NetworkManager, builds the
  source RPM with `rpmbuild` and appends `.weaselway1` to the release. It
  offers GNOME and Plasma.
- A rerun removes `/opt/weaselway/mesa` and its `ld.so.conf.d` file and
  manifest link, which earlier versions installed.
- The Flatpak GL extension still builds the fork's 26.2 branch (26.3 with
  `--venus`) with meson, since it builds inside the freedesktop SDK, not for
  the distro.

## Consequences

- One Mesa is installed, owned by the package manager, and the
  `LIBVA_DRIVERS_PATH` and `LD_LIBRARY_PATH` workarounds are gone.
- Mesa's packages for drivers outside the list, such as OpenCL and the
  Vulkan drivers for other GPUs, are removed when the rebuilt Mesa replaces
  them.
- Distro updates skip the held packages, including their security fixes,
  until the script runs again.
- On Arch, a held Mesa can block an upgrade that moves LLVM to a new major
  version; running the script first resolves it.
- A new Mesa series in a distro needs a fork branch and an entry in
  `MESA_REVS` before the script works there again.
- A change in a distro's Mesa packaging can stop the script until its
  edits are updated.
