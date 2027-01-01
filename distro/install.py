#!/usr/bin/env python3
"""Install weaselway into an Ubuntu, Fedora or Arch Linux (and CachyOS) WSL distro.

The desktop (GNOME, Plasma or Hyprland) and PipeWire come from the distro.
The distro's Mesa and compositor packages are rebuilt here, Mesa from
weaselway's fork and the compositors with weaselway's patches, and held so
that distro updates do not replace them. weaselwayd is compiled here; the
dxgdrm module, the Windows viewer and the Bluetooth modules come from GitHub
releases. See distro/README.md.

Run it from a checkout of this repository, as your user; it uses sudo where
needed. Options that are not given on the command line are asked for.
Running it again rebuilds and reinstalls, e.g. after a WSL kernel update, and
lets the distro update the held packages first.
"""

from __future__ import annotations

import argparse
import configparser
import enum
import hashlib
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.error
import urllib.request
from abc import ABC, abstractmethod
from collections.abc import Callable, Iterable, Mapping, Sequence
from dataclasses import dataclass
from datetime import UTC, datetime
from pathlib import Path
from typing import ClassVar, Final, NoReturn

# The versions the NixOS image ships (flake.lock, nix/overlay.nix).
DXGDRM_VERSION: Final = "v1.7.0"
VIEWER_VERSION: Final = "v1.10.0"
# wulkan's modules, wulkand and wulkan-host.exe, for --venus.
WULKAN_VERSION: Final = "v0.1.0"

# MiB of the memory for buffers that the CPU can map, which wulkand takes from
# Windows: weaselway.wulkan.poolSize of the NixOS image.
WULKAN_POOL: Final = 2048
# Mesa on wulkan's device, as wulkanEnv in nix/module.nix: Venus for Vulkan,
# and Zink on it for OpenGL.
VENUS_ENV: Final = {
    "WEASELWAY_KMOD": "wulkan",
    # Fedora's has the architecture in the name, see install_configuration.
    "VK_DRIVER_FILES": "/usr/share/vulkan/icd.d/virtio_icd.json",
    # Mesa's own choice for a virtio_gpu device is virgl.
    "MESA_LOADER_DRIVER_OVERRIDE": "zink",
    "GALLIUM_DRIVER": "zink",
    "ZINK_DEBUG": "flushsync",
    # The kernel waits for a frame on the GPU, not the client on the CPU.
    "venus_implicit_fencing": "true",
    # No video decoding: d3d12's would work on another device.
    "LIBVA_DRIVER_NAME": "none",
    # GTK's own default. 10-weaselway.conf sets gl because of dzn.
    "GSK_RENDERER": "vulkan",
}

# The runtime branches the Flatpak GL extension is built for; apps on other
# branches get the runtime's own Mesa.
FLATPAK_BRANCHES: Final = ("25.08", "26.08")
# CI builds the extension on pushes to main and pushes it here, tagged
# <branch>-<amd64|arm64>-<commit> (.github/workflows/distro-install.yml).
FLATPAK_GL_IMAGE: Final = "weaselway/flatpak-gl"
# Intel's Windows driver needs libedit.so.2, which the Flatpak runtimes lack.
LIBEDIT_URL: Final = "https://thrysoee.dk/editline/libedit-20260512-3.1.tar.gz"
LIBEDIT_SHA256: Final = "432d5e7ea8b0116dd39f2eca7bc11d0eed77faa6b77ea526ace89907c23ea4a0"

# Built for every supported x86_64 kernel by release-image.yml. Not pinned: the
# modules depend on the kernel release only. The arm64 kernel has rfkill built
# in and needs none.
BLUETOOTH_URL: Final = "https://github.com/weaselway/weaselway/releases/latest/download/wsl-bluetooth-{kernel}.tar.gz"

PREFIX: Final = Path("/opt/weaselway")
REPO: Final = Path(__file__).resolve().parent.parent
NIX: Final = REPO / "nix"
# The compositor patch series, with an index that weaselway-patches.py writes
# (patches/README.md). nix/overlay.nix applies the same files.
PATCHES: Final = REPO / "patches"
BUILD: Final = Path(os.environ.get("XDG_CACHE_HOME") or Path.home() / ".cache") / "weaselway-build"
# x86_64 or aarch64, as Linux, Flatpak and the multiarch library paths name it.
MACHINE: Final = os.uname().machine
ARM64: Final = MACHINE == "aarch64"
# The architecture in the names of the dxgdrm and viewer release assets. WSL
# runs the same architecture as Windows, so it picks the viewer too.
ASSET_ARCH: Final = "arm64" if ARM64 else "amd64"

# Marks files this script writes, so it does not overwrite a user's own.
MARKER: Final = "Installed by weaselway (distro/install.py)"


class InstallError(Exception):
    pass


def die(message: str) -> NoReturn:
    raise InstallError(message)


def step(message: str) -> None:
    print(f"\n==> {message}", flush=True)


def run(
    *args: str | Path,
    cwd: Path | None = None,
    env: Mapping[str, str] | None = None,
    check: bool = True,
    capture: bool = False,
) -> subprocess.CompletedProcess[str]:
    argv = [str(arg) for arg in args]
    full_env = {**os.environ, **env} if env else None
    return subprocess.run(argv, cwd=cwd, env=full_env, check=check, text=True, capture_output=capture)


def retried(action: Callable[[], None], what: str, tries: int = 5, pause: float = 60) -> None:
    """Run action, and again after a pause when a command in it fails.

    >>> calls = []
    >>> def flaky() -> None:
    ...     calls.append(1)
    ...     if len(calls) < 3:
    ...         raise subprocess.CalledProcessError(100, "apt-get")
    >>> retried(flaky, "flaky", pause=0)
    flaky failed, trying again
    flaky failed, trying again
    >>> retried(flaky, "flaky", tries=1)
    >>> calls.clear()
    >>> retried(flaky, "flaky", tries=2, pause=0)  # doctest: +IGNORE_EXCEPTION_DETAIL
    Traceback (most recent call last):
    subprocess.CalledProcessError: Command 'apt-get' returned non-zero exit status 100.
    """
    for attempt in range(1, tries + 1):
        try:
            action()
            return
        except subprocess.CalledProcessError:
            if attempt == tries:
                raise
            print(f"{what} failed, trying again", flush=True)
            time.sleep(pause)


def output(*args: str | Path, cwd: Path | None = None) -> str:
    return run(*args, cwd=cwd, capture=True).stdout.strip()


def sudo(*args: str | Path, env: Mapping[str, str] | None = None) -> None:
    # sudo resets the environment, so variables go on its command line.
    assignments = [f"{key}={value}" for key, value in (env or {}).items()]
    run("sudo", *assignments, *args)


def write_root(path: Path | str, content: str, mode: int = 0o644) -> None:
    with tempfile.NamedTemporaryFile("w", delete=False) as file:
        file.write(content)
    try:
        sudo("install", "-D", f"-m{mode:o}", file.name, path)
    finally:
        os.unlink(file.name)


def install_file(source: Path, destination: Path | str, mode: int = 0o644) -> None:
    # A checkout on the Windows drive has CRLF line endings, and a script with
    # "#!/usr/bin/env bash\r" does not run.
    write_root(destination, source.read_text().replace("\r\n", "\n"), mode)


def download(url: str, destination: Path, missing: str) -> None:
    print(f"downloading {url}", flush=True)
    try:
        with urllib.request.urlopen(url) as response, destination.open("wb") as file:
            shutil.copyfileobj(response, file)
    except urllib.error.HTTPError as error:
        if error.code == 404:
            die(missing)
        raise


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def unit_exists(name: str) -> bool:
    # Exits 1 when nothing matches.
    return bool(run("systemctl", "list-unit-files", "--no-legend", name, check=False, capture=True).stdout.strip())


# --- options ------------------------------------------------------------------


class Desktop(enum.StrEnum):
    GNOME = "gnome"
    KDE = "kde"
    HYPRLAND = "hyprland"
    NIRI = "niri"

    @property
    def session(self) -> str:
        """The ww-start-session argument that starts this desktop."""
        return {Desktop.GNOME: "gnome", Desktop.KDE: "plasma"}.get(self, "custom")


@dataclass(frozen=True)
class Options:
    desktop: Desktop
    flatpak: bool
    bluetooth: bool
    jobs: int
    quick_build: bool
    leave_idle_to_windows: bool
    usbip_devices: tuple[str, ...] | None
    # The WSL kernel release the modules are for.
    kernel: str
    venus: bool = False

    @property
    def driver(self) -> str:
        """The kernel module with the display, and the name of its directory in PREFIX."""
        return "wulkan" if self.venus else "dxgdrm"


def ask(question: str, choices: Sequence[str], default: str) -> str:
    while True:
        answer = input(f"{question} [{'/'.join(choices)}] (default {default}): ").strip().lower()
        if not answer:
            return default
        matches = [choice for choice in choices if choice.startswith(answer)]
        if len(matches) == 1:
            return matches[0]
        print(f"please answer one of {', '.join(choices)}")


def ask_bool(question: str) -> bool:
    return ask(question, ["yes", "no"], "no") == "yes"


def hardware_ids(value: str) -> tuple[str, ...]:
    """USB devices by VID:PID, comma-separated, as `usbipd list` shows them.

    >>> hardware_ids("2357:0604, 18D1:4EED"), hardware_ids("")
    (('2357:0604', '18d1:4eed'), ())
    >>> hardware_ids("2357")  # doctest: +IGNORE_EXCEPTION_DETAIL
    Traceback (most recent call last):
    ArgumentTypeError: 2357 is not a VID:PID such as 2357:0604
    """
    ids = tuple(part.strip().lower() for part in value.split(",") if part.strip())
    for hw_id in ids:
        if not re.fullmatch(r"[0-9a-f]{4}:[0-9a-f]{4}", hw_id):
            raise argparse.ArgumentTypeError(f"{hw_id} is not a VID:PID such as 2357:0604")
    return ids


def make_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Install weaselway into an Ubuntu, Fedora or Arch Linux WSL distro. See distro/README.md.",
        epilog="Options that are not given are asked for interactively.",
    )
    parser.add_argument("--desktop", choices=[d.value for d in Desktop], help="the desktop to install")
    parser.add_argument(
        "--venus",
        action="store_true",
        help="render with the Windows Vulkan driver through wulkan (Mesa's Venus and Zink) instead of d3d12; "
        "x86_64 only",
    )
    parser.add_argument(
        "--flatpak",
        action=argparse.BooleanOptionalAction,
        help="install Flatpak and Mesa for Flatpak apps, downloaded from CI; built here (about 4 GB and 15 minutes more) "
        "if CI has no build for this checkout",
    )
    parser.add_argument(
        "--bluetooth",
        action=argparse.BooleanOptionalAction,
        help="install bluez and Bluetooth modules with rfkill for adapters attached with usbipd",
    )
    parser.add_argument(
        "--usbip-devices",
        type=hardware_ids,
        metavar="VID:PID,...",
        help="keep these USB devices attached from Windows with usbipd-win; an empty list turns it off "
        "(default: keep the current setting)",
    )
    parser.add_argument(
        "--jobs",
        type=int,
        default=min(os.cpu_count() or 1, 8),
        help="parallel compile jobs (default: CPU threads, at most 8, since a WSL VM with 8 GiB swaps with more)",
    )
    parser.add_argument(
        "--leave-idle-to-windows",
        action=argparse.BooleanOptionalAction,
        default=True,
        help="keep the desktop from locking and turning off the screen when idle, and leave both to Windows (default)",
    )
    parser.add_argument(
        "--quick-build",
        action="store_true",
        help="compile without optimization, for CI: faster to build, slower to run",
    )
    parser.add_argument(
        "--flatpak-only",
        choices=FLATPAK_BRANCHES,
        metavar="BRANCH",
        help="only build the Flatpak GL extension for a runtime branch into a tarball, for CI; needs flatpak",
    )
    parser.add_argument(
        "--ci-kernel",
        metavar="RELEASE",
        help="for CI on Linux without WSL: skip the check for WSL and install the modules for this WSL kernel "
        "release instead of the running kernel's",
    )
    return parser


def complete_options(parser: argparse.ArgumentParser, args: argparse.Namespace) -> Options:
    missing = [name for name in ("desktop", "flatpak", "bluetooth") if getattr(args, name) is None]
    if missing and not sys.stdin.isatty():
        parser.error(f"not interactive, give {', '.join('--' + name for name in missing)}")
    if args.desktop is None:
        args.desktop = ask("Desktop?", [d.value for d in Desktop], Desktop.GNOME.value)
    if args.flatpak is None:
        args.flatpak = ask_bool("Install Mesa for Flatpak apps?")
    if args.bluetooth is None:
        args.bluetooth = ask_bool("Install Bluetooth support for adapters attached with usbipd?")
    if args.jobs < 1:
        parser.error("--jobs must be at least 1")

    return Options(
        desktop=Desktop(args.desktop),
        flatpak=args.flatpak,
        bluetooth=args.bluetooth,
        jobs=args.jobs,
        quick_build=args.quick_build,
        leave_idle_to_windows=args.leave_idle_to_windows,
        usbip_devices=args.usbip_devices,
        kernel=args.ci_kernel or os.uname().release,
        venus=args.venus,
    )


# --- patched packages ---------------------------------------------------------

Version = tuple[int, ...]


def upstream_version(version: str) -> Version:
    """The upstream part of a package version.

    >>> upstream_version("4:6.6.6-0ubuntu0.1"), upstream_version("0.53.3+ds-4"), upstream_version("51.1")
    ((6, 6, 6), (0, 53, 3), (51, 1))
    """
    version = version.split(":", 1)[-1]
    match = re.match(r"\d+(\.\d+)*", version)
    if not match:
        die(f"cannot parse the version {version}")
    return tuple(int(part) for part in match.group().split("."))


@dataclass(frozen=True)
class Backport:
    """weaselway patches for the upstream versions since <= v < until."""

    since: Version
    until: Version
    patches: tuple[str, ...]


# Patch files in nix/ for FreeRDP. A version outside every range stops the
# script until a backport is added. The compositors' patches are in patches/.
BACKPORTS: Final[Mapping[str, Sequence[Backport]]] = {
    # FreeRDP's FFmpeg backend treats 16-bit PCM as unsigned, which garbles audio
    # both ways, until 3.34.2 (FreeRDP/FreeRDP#14492). Only where FreeRDP links
    # FFmpeg, see Distro.freerdp_uses_ffmpeg.
    # From 3.33.1 on, its SDL3 client names events that SDL 3.4.22 lacks and does
    # not build with it, until 3.34.2 (not in nix/overlay.nix). From 3.34.2 on
    # FreeRDP needs no patch, and the script does not rebuild it.
    "freerdp": [
        Backport((3,), (3, 33, 1), ("freerdp-dsp-ffmpeg-pcm-s16.patch",)),
        Backport(
            (3, 33, 1),
            (3, 34, 2),
            ("freerdp-dsp-ffmpeg-pcm-s16.patch", "freerdp-sdl-3.4.22-events.patch"),
        ),
        Backport((3, 34, 2), (4,), ()),
    ],
}

# The Mesa fork's commit for each upstream release series. Each branch is an
# upstream release with weaselway's fixes on top (WEASELWAY.md in the fork),
# and replaces the source of the distro's Mesa package of that series.
MESA_REVS: Final[Mapping[Version, str]] = {
    (26, 2): "e707f5950798d1f3afe460f76bb91e5234446c45",  # branch mesa-26.2.8-wsl
    (26, 3): "9b24873c936b6aa582b809339ff0df4fe372fe79",  # branch mesa-26.3.3-wsl
}
# The release of MESA_REVS that --venus builds: wulkan needs 26.3 or newer.
MESA_VENUS_VERSION: Final = "26.3.3"
# Bump when the changes to the distros' Mesa packaging change, so that
# existing installs rebuild Mesa.
MESA_PACKAGING: Final = 2
# The series the Flatpak GL extension is built from, for every runtime branch.
FLATPAK_MESA_SERIES: Final = (26, 2)
# The drivers of the NixOS image: d3d12 on the GPU, llvmpipe without one.
MESA_GALLIUM_DRIVERS: Final = ("d3d12", "llvmpipe", "softpipe", "zink")
MESA_VULKAN_DRIVERS: Final = ("microsoft-experimental", "swrast")

COMPOSITOR_PACKAGES: Final[Mapping[Desktop, Sequence[str]]] = {
    Desktop.GNOME: ["mutter"],
    Desktop.KDE: ["kwin"],
    Desktop.HYPRLAND: ["aquamarine", "hyprland"],
    # niri needs no patch: dxgdrm handles its commits.
    Desktop.NIRI: [],
}


def backport_patches(package: str, version: str) -> list[Path]:
    """The patches for a version of a package, or an error if there are none.

    >>> [str(p.relative_to(PATCHES).parent) for p in backport_patches("kwin", "4:6.6.6-0ubuntu0.1")]
    ['kwin/6.6', 'kwin/6.6', 'kwin/6.6']
    >>> [len(backport_patches("mutter", v)) for v in ("50.3-0ubuntu1", "50.4-1", "51.0-1")]
    [2, 3, 3]
    >>> [p.parent.name for p in backport_patches("aquamarine", "0.16.0")]
    ['0.16', '0.16']
    >>> [len(backport_patches("hyprland", v)) for v in ("0.53.3+ds-4", "0.54.3", "0.57.2-1")]
    [2, 1, 2]
    >>> [len(backport_patches("freerdp", v)) for v in ("2:3.33.0-1", "2:3.33.1-2", "2:3.34.2-1", "2:3.35.0-1")]
    [1, 2, 0, 0]
    >>> backport_patches("kwin", "6.9.0")  # doctest: +IGNORE_EXCEPTION_DETAIL
    Traceback (most recent call last):
    InstallError: weaselway has no patch for kwin 6.9.0 yet
    """
    upstream = upstream_version(version)
    if package in BACKPORTS:
        for backport in BACKPORTS[package]:
            if backport.since <= upstream < backport.until:
                return [NIX / name for name in backport.patches]
        die(
            f"weaselway has no patch for {package} {version} yet; "
            f"add a backport to nix/ and to BACKPORTS in {Path(__file__).name}"
        )

    def covers(since: str | None, until: str | None) -> bool:
        return (since is None or upstream_version(since) <= upstream) and (
            until is None or upstream < upstream_version(until)
        )

    index = json.loads((PATCHES / "index.json").read_text())
    for series in index[package]["series"]:
        if covers(series["since"], series["until"]):
            return [PATCHES / p["file"] for p in series["patches"] if covers(p["since"], p["until"])]
    die(
        f"weaselway has no patch for {package} {version} yet; "
        "port the patches with patches/weaselway-patches.py (patches/README.md)"
    )


def patch_digest(patches: Iterable[Path]) -> str:
    return hashlib.sha256(b"".join(patch.read_bytes() for patch in patches)).hexdigest()[:16]


def mesa_rev(version: str) -> str:
    """The Mesa fork's commit for the release series of a package version.

    >>> mesa_rev("26.2.4-1ubuntu1~26.04.1")[:8], mesa_rev("1:26.3.1-3")[:8]
    ('e707f595', '9b24873c')
    >>> mesa_rev("26.4.0-1")  # doctest: +IGNORE_EXCEPTION_DETAIL
    Traceback (most recent call last):
    InstallError: weaselway has no Mesa branch for 26.4.0-1 yet
    """
    rev = MESA_REVS.get(upstream_version(version)[:2])
    if rev is None:
        die(
            f"weaselway has no Mesa branch for {version} yet; "
            f"add one to the Mesa fork and to MESA_REVS in {Path(__file__).name}"
        )
    return rev


def weaselway_changes(package: str, version: str, venus: bool = False) -> tuple[list[Path], str]:
    """The patches for a package version, and a digest of what weaselway changes.

    Mesa's source is replaced with the fork's, which has the fixes for d3d12;
    those for Venus and Zink are patches.

    >>> [len(weaselway_changes("mesa", "26.3.3-0", venus)[0]) for venus in (False, True)]
    [0, 7]
    """
    if package == "mesa":
        digest = f"{mesa_rev(version)[:16]}.{MESA_PACKAGING}"
        if not venus:
            return [], digest
        patches = backport_patches(package, version)
        return patches, f"{digest}.{patch_digest(patches)}"
    patches = backport_patches(package, version)
    return patches, patch_digest(patches)


def substitute(
    pattern: str, replacement: str | Callable[[re.Match[str]], str], text: str, what: str, count: int = 0
) -> str:
    """re.sub on lines, or an error if the pattern is not in the text."""
    text, found = re.subn(pattern, replacement, text, count=count, flags=re.MULTILINE)
    if not found:
        die(f"{what} has changed, it has no match for {pattern!r}; update {Path(__file__).name}")
    return text


def meson_options(text: str, options: Mapping[str, str], what: str) -> str:
    r"""Changes meson options in a build recipe; each one must be there.

    >>> print(meson_options("  -D gallium-drivers=all\n  -Dteflon=true \\\n", {"gallium-drivers": "d3d12", "teflon": "false"}, "x"))
      -D gallium-drivers=d3d12
      -Dteflon=false \
    <BLANKLINE>
    """
    for option, value in options.items():
        text = substitute(rf"^(\s*-D ?{re.escape(option)}=)\S+", rf"\g<1>{value}", text, what)
    return text


def mesa_tarball(rev: str, path: Path, prefix: str) -> None:
    """Replaces a source package's Mesa tarball with the fork's source."""
    if not path.name.endswith(".tar.xz"):
        die(f"expected Mesa's source as a .tar.xz, not {path.name}")
    source = fetch_mesa(rev)
    path.unlink(missing_ok=True)
    run("git", "-C", source, "-c", "tar.tar.xz.command=xz -T0 -c", "archive", f"--prefix={prefix}/", "-o", path, rev)


def vulkan_drivers(venus: bool) -> tuple[str, ...]:
    return (*MESA_VULKAN_DRIVERS, "virtio") if venus else MESA_VULKAN_DRIVERS


def trim_debian_rules(rules: str, venus: bool = False) -> str:
    r"""Debian's and Ubuntu's debian/rules for Mesa, for weaselway's drivers only.

    The rules move each driver's drirc file in a loop that only fails on the
    last one, so the last of each list must exist.

    >>> print(trim_debian_rules("GALLIUM_DRIVERS = softpipe\nconfflags_GLES = -Dgles1=disabled\nempty:=\n  -Dbuild-tests=true \\\n"))
    GALLIUM_DRIVERS = softpipe
    confflags_GLES = -Dgles1=enabled
    # weaselway: only the drivers for WSL.
    GALLIUM_DRIVERS = d3d12 llvmpipe softpipe zink
    GALLIUM_DEFAULTS = d3d12 zink
    VULKAN_DRIVERS = microsoft-experimental swrast
    VULKAN_DEFAULTS = lavapipe dzn
    confflags_GALLIUM := $(filter-out -Dgallium-rusticl=true,$(confflags_GALLIUM))
    confflags_TEFLON = -Dteflon=false
    empty:=
      -Dbuild-tests=false \
    <BLANKLINE>
    """
    drivers = (
        "# weaselway: only the drivers for WSL.\n"
        f"GALLIUM_DRIVERS = {' '.join(MESA_GALLIUM_DRIVERS)}\n"
        "GALLIUM_DEFAULTS = d3d12 zink\n"
        f"VULKAN_DRIVERS = {' '.join(vulkan_drivers(venus))}\n"
        f"VULKAN_DEFAULTS = lavapipe dzn{' venus' if venus else ''}\n"
        "confflags_GALLIUM := $(filter-out -Dgallium-rusticl=true,$(confflags_GALLIUM))\n"
        # arm64 turns it on, for NPU drivers that are not built.
        "confflags_TEFLON = -Dteflon=false\n"
    )
    if venus:
        # Gone in Mesa 26.3, which is newer than Ubuntu 26.10's packaging.
        drivers += "VULKAN_LAYERS := $(filter-out anti-lag,$(VULKAN_LAYERS))\n"
    what = "Mesa's debian/rules"
    rules = substitute(r"^empty:=\n", lambda match: drivers + match.group(), rules, what, count=1)
    # Ubuntu builds without GLES 1. Then no EGL config has EGL_OPENGL_ES_BIT,
    # the default EGL_RENDERABLE_TYPE, and GTK 4 asks for none: its GL renderer
    # finds "No EGL configuration available" and it falls back to Vulkan on dzn.
    rules = re.sub(r"-Dgles1=disabled\b", "-Dgles1=enabled", rules)
    return substitute(r"-Dbuild-tests=true", "-Dbuild-tests=false", rules, what)


# What the drivers above install, for Fedora's mesa.spec.
FEDORA_MESA_FILES: Final[Mapping[str, str]] = {
    "dri-drivers": (
        "%{_libdir}/libgallium-*.so\n%{_libdir}/gbm/dri_gbm.so\n%{_libdir}/dri/*_dri.so\n"
        "%{_libdir}/dri/*_drv_video.so\n%{_datadir}/drirc.d/00-mesa-defaults.conf\n"
        "%{_datadir}/drirc.d/00-d3d12-defaults.conf\n%{_datadir}/drirc.d/00-zink-defaults.conf\n"
    ),
    "vulkan-drivers": (
        "%{_libdir}/libvulkan_*.so\n%{_libdir}/libVkLayer_MESA_*.so\n%{_datadir}/vulkan/icd.d/*.json\n"
        "%{_datadir}/vulkan/implicit_layer.d/*.json\n%{_datadir}/drirc.d/00-lavapipe-defaults.conf\n"
        "%{_datadir}/drirc.d/00-dzn-defaults.conf\n"
    ),
}
# The with_ macros of Fedora's mesa.spec that stay; the others turn on drivers
# and features weaselway does not build. SPIRV-Tools is only a build
# dependency for the drivers that go.
FEDORA_MESA_KEEP: Final = ("hardware", "va", "d3d12", "libunwind", "lmsensors", "vulkan_layers_anti_lag")


def spec_files_section(spec: str, package: str, files: str) -> str:
    r"""Replaces the file list of a subpackage in an RPM spec.

    The list ends before the next %files or %changelog, without the %if lines
    that open around it.

    >>> spec = "%files a\n/x\n%if 1\n/y\n%endif\n\n%if 1\n%files b\n/z\n%endif\n"
    >>> print(spec_files_section(spec, "a", "/w\n"))
    %files a
    /w
    <BLANKLINE>
    %if 1
    %files b
    /z
    %endif
    <BLANKLINE>
    """
    lines = spec.splitlines(keepends=True)
    header = f"%files {package}\n"
    if header not in lines:
        die(f"the spec has no {header.strip()}; update {Path(__file__).name}")
    start = lines.index(header)
    depth, end = 0, start + 1
    for index in range(start + 1, len(lines)):
        line = lines[index]
        if line.startswith(("%files", "%changelog")):
            break
        if re.match(r"%if", line):
            depth += 1
        elif line.startswith("%endif"):
            depth -= 1
        if depth == 0:
            end = index + 1
    return "".join([*lines[:start], header, files, "\n", *lines[end:]])


def trim_mesa_spec(spec: str, venus: bool = False) -> str:
    r"""Fedora's mesa.spec, for weaselway's drivers only.

    %{?with_x:...} only asks whether a macro is defined, so turning something
    off means deleting the line that defines it.

    >>> spec = ("%global with_d3d12 1\n%global with_virtio 1\n%global with_opencl 1\nPatch1: x.patch\n"
    ...         "  -Dgallium-drivers=llvmpipe,virgl \\\n  -Dvulkan-drivers=%{?vulkan_drivers} \\\n"
    ...         "%files dri-drivers\n/a\n%files vulkan-drivers\n/b\n")
    >>> print(trim_mesa_spec(spec))  # doctest: +ELLIPSIS
    %global with_d3d12 1
      -Dgallium-drivers=d3d12,llvmpipe,softpipe,zink \
      -Dvulkan-drivers=microsoft-experimental,swrast \
    %files dri-drivers
    %{_libdir}/libgallium-*.so
    ...
    %files vulkan-drivers
    %{_libdir}/libvulkan_*.so
    ...
    >>> with_venus = trim_mesa_spec(spec, venus=True)
    >>> "with_virtio" in with_venus, "swrast,virtio " in with_venus, "00-venus-defaults.conf" in with_venus
    (True, True, True)
    """
    what = "Fedora's mesa.spec"
    # with_virtio also pulls in venus-protocol-devel.
    keep = "|".join((*FEDORA_MESA_KEEP, *(["virtio"] if venus else [])))
    spec = substitute(rf"^%global with_(?!(?:{keep})\s)\w+\s.*\n", "", spec, what)
    # The fork has the fixes the distro picked from upstream.
    spec = re.sub(r"^Patch\d*:.*\n", "", spec, flags=re.MULTILINE)
    spec = meson_options(
        spec,
        {"gallium-drivers": ",".join(MESA_GALLIUM_DRIVERS), "vulkan-drivers": ",".join(vulkan_drivers(venus))},
        what,
    )
    for package, files in FEDORA_MESA_FILES.items():
        if venus and package == "vulkan-drivers":
            files += "%{_datadir}/drirc.d/00-venus-defaults.conf\n"
        spec = spec_files_section(spec, package, files)
    return spec


def trim_pkgbuild(pkgbuild: str, integrity: Iterable[str], venus: bool = False) -> str:
    r"""Arch's mesa PKGBUILD, for weaselway's drivers only and the fork's source.

    >>> options = "-D gallium-drivers=all -D gallium-rusticl=true -D html-docs=enabled -D intel-rt=enabled"
    >>> pkgbuild = trim_pkgbuild(options.replace(" -D", "\n-D") + "\n-D vulkan-drivers=amd\n", ["b2sums"])
    >>> print(pkgbuild)  # doctest: +ELLIPSIS
    -D gallium-drivers=d3d12,llvmpipe,softpipe,zink
    -D gallium-rusticl=false
    -D html-docs=disabled
    -D intel-rt=disabled
    -D vulkan-drivers=microsoft-experimental,swrast
    ...
    b2sums[0]=SKIP
    <BLANKLINE>
    >>> with_venus = trim_pkgbuild(options.replace(" -D", "\n-D") + "\n-D vulkan-drivers=amd\n", [], venus=True)
    >>> "swrast,virtio\n" in with_venus, "vulkan-mesa-layers vulkan-virtio)" in with_venus
    (True, True)
    """
    pkgbuild = meson_options(
        pkgbuild,
        {
            "gallium-drivers": ",".join(MESA_GALLIUM_DRIVERS),
            "vulkan-drivers": ",".join(vulkan_drivers(venus)),
            "gallium-rusticl": "false",
            "html-docs": "disabled",
            # Needs the Intel Vulkan driver.
            "intel-rt": "disabled",
        },
        "Arch's mesa PKGBUILD",
    )
    # Later definitions win when makepkg sources the PKGBUILD. The fork has the
    # fixes Arch picked from upstream, so prepare() skips Arch's patches, and
    # _pick skips the files of the drivers that are not built.
    return (
        pkgbuild
        + (
            "\n# weaselway: only the drivers for WSL, from the fork's source.\n"
            "pkgname=(mesa vulkan-dzn vulkan-swrast vulkan-mesa-implicit-layers vulkan-mesa-layers"
            f"{' vulkan-virtio' if venus else ''})\n"
            "prepare() {\n"
            "  cd mesa-$_pkgver\n"
            '  echo "$_pkgver-arch$epoch.$pkgrel" >VERSION\n'
            "}\n"
            "_pick() {\n"
            '  local p="$1" f d; shift\n'
            "  for f; do\n"
            "    [[ -e $f ]] || continue\n"
            '    d="$srcdir/$p/${f#$pkgdir/}"\n'
            '    mkdir -p "$(dirname "$d")"\n'
            '    mv "$f" "$d"\n'
            '    rmdir -p --ignore-fail-on-non-empty "$(dirname "$f")"\n'
            "  done\n"
            "}\n"
        )
        + "".join(f"{key}[0]=SKIP\n" for key in integrity)
    )


def rpm_release(spec: str) -> str:
    r"""An RPM spec with weaselway's suffix on its release.

    >>> rpm_release("Release:        %autorelease\n"), rpm_release("Release: 1%{?dist}\n")
    ('Release:        %{autorelease}.weaselway1\n', 'Release: 1%{?dist}.weaselway1\n')
    """
    spec = re.sub(r"^(Release:[ \t]*)%autorelease[ \t]*$", r"\1%{autorelease}", spec, flags=re.MULTILINE)
    return substitute(r"^(Release:[ \t]*\S+)[ \t]*$", r"\1.weaselway1", spec, "the spec's Release", count=1)


def pacman_conf(conf: str, ignored: Sequence[str]) -> str:
    r"""pacman.conf with weaselway's IgnorePkg line for the packages, or without one.

    >>> conf = "[options]\nHoldPkg = pacman\n"
    >>> held = pacman_conf(conf, ["mesa", "mutter"])
    >>> held.splitlines()[2]
    'IgnorePkg = mesa mutter'
    >>> pacman_conf(held, []) == conf
    True
    """
    comment = f"# {MARKER}: the packages it rebuilt. Run it again to update them.\n"
    conf = re.sub(rf"^{re.escape(comment)}IgnorePkg = .*\n", "", conf, flags=re.MULTILINE)
    if not ignored:
        return conf
    block = f"{comment}IgnorePkg = {' '.join(ignored)}\n"
    return substitute(r"^\[options\]\n", lambda match: match.group() + block, conf, "/etc/pacman.conf", count=1)


def source_tree(directory: Path, patch: Path) -> Path:
    """The directory below an unpacked source package the patch applies to."""
    for candidate in sorted(directory.iterdir()):
        if not candidate.is_dir() or candidate.is_symlink():
            continue
        dry_run = run("patch", "-p1", "--dry-run", "-s", "-f", "-i", patch, cwd=candidate, check=False, capture=True)
        if dry_run.returncode == 0:
            return candidate
    die(f"{patch.name} applies to no source tree in {directory}")


# --- distros ------------------------------------------------------------------


class Distro(ABC):
    name: str
    freerdp_uses_ffmpeg: bool
    base_packages: Sequence[str]
    desktop_packages: ClassVar[Mapping[Desktop, Sequence[str]]]
    flatpak_packages: Sequence[str] = ("flatpak",)
    bluetooth_packages: Sequence[str]

    @abstractmethod
    def install_packages(self, options: Options) -> None:
        """The desktop, PipeWire and what the builds need."""

    @abstractmethod
    def build_patched(self, package: str, options: Options) -> list[str]:
        """Rebuild a distro source package with weaselway's changes and install it.

        Returns the installed packages built from it.
        """

    @abstractmethod
    def hold(self, packages: Sequence[str]) -> None:
        """Keep distro updates from replacing the rebuilt packages."""

    @abstractmethod
    def release_holds(self) -> None:
        """Let distro updates replace the rebuilt packages again."""

    def packages(self, options: Options) -> list[str]:
        packages = [*self.base_packages, *self.desktop_packages[options.desktop]]
        if options.flatpak:
            packages += self.flatpak_packages
        if options.bluetooth:
            packages += self.bluetooth_packages
        return packages

    def patched_packages(self, options: Options) -> list[str]:
        packages = ["freerdp"] if self.freerdp_uses_ffmpeg else []
        # Mesa last: the compositors' build dependencies include Mesa's -devel
        # packages, which require the distro's Mesa of the same version and
        # would downgrade a rebuilt Mesa. The Mesa rebuild replaces them too.
        return packages + list(COMPOSITOR_PACKAGES[options.desktop]) + ["mesa"]

    @staticmethod
    def stamp(package: str) -> Path:
        """Records the version and the changes of the last build, and the packages it installed."""
        return BUILD / "packages" / f"{package}.stamp"

    def up_to_date(self, package: str, key: str, installed: bool) -> list[str] | None:
        """The packages of the last build, if that is installed and has the same key."""
        stamp = self.stamp(package)
        lines = stamp.read_text().splitlines() if installed and stamp.exists() else []
        if len(lines) != 2 or lines[0] != key:
            return None
        print(f"the rebuilt {package} {key.split()[0]} is installed already")
        return lines[1].split()

    def record(self, package: str, key: str, installed: Sequence[str]) -> None:
        self.stamp(package).write_text(f"{key}\n{' '.join(installed)}\n")

    @staticmethod
    def recorded() -> set[str]:
        """The packages the last builds installed, which the script held."""
        names: set[str] = set()
        for stamp in (BUILD / "packages").glob("*.stamp"):
            lines = stamp.read_text().splitlines()
            names.update(lines[1].split() if len(lines) == 2 else [])
        return names

    @staticmethod
    def build_env(options: Options) -> dict[str, str]:
        return {
            "MAKEFLAGS": f"-j{options.jobs}",
            "CMAKE_BUILD_PARALLEL_LEVEL": str(options.jobs),
        }


def change_summary(package: str, version: str, patches: Sequence[Path]) -> str:
    names = ", ".join(p.name for p in patches)
    if package == "mesa":
        source = f"source from the Mesa fork at {mesa_rev(version)[:12]}, WSL drivers only"
        return f"{source}, {names}" if names else source
    return names


class Ubuntu(Distro):
    name = "Ubuntu"
    # Ubuntu's freerdp3 is built without FFmpeg, and its PCM is right.
    freerdp_uses_ffmpeg = False
    base_packages = (
        "pipewire-pulse", "wireplumber", "upower", "mesa-utils", "mesa-vulkan-drivers", "vulkan-tools", "kbd", "curl",
        "git", "unzip", "build-essential", "pkg-config", "freerdp3-dev", "libwinpr3-dev", "libglib2.0-dev",
        "libpng-dev", "libwayland-dev", "wayland-protocols", "libgbm-dev", "libdrm-dev", "libegl-dev",
        "libgles-dev",
        # AMD's Windows driver dlopens OpenSSL 3; without it d3d12 cannot create a device.
        "libssl3t64",
    )  # fmt: skip
    desktop_packages: ClassVar[Mapping[Desktop, Sequence[str]]] = {
        Desktop.GNOME: (
            "gnome-session", "gnome-shell", "gnome-terminal", "nautilus", "gnome-control-center",
            "gnome-text-editor", "gnome-backgrounds", "ibus", "xdg-desktop-portal-gnome",
        ),
        Desktop.KDE: (
            "plasma-desktop", "plasma-workspace", "kwin-wayland", "konsole", "dolphin", "xdg-desktop-portal-kde",
            # Keeps the apps' sleep and idle inhibitors, which weaselwayd reads.
            "powerdevil",
        ),
        Desktop.HYPRLAND: ("hyprland", "kitty", "xdg-desktop-portal-hyprland"),
        # Ubuntu has no niri.
    }  # fmt: skip
    bluetooth_packages = ("bluez",)

    # What the desktops recommend that does not work in WSL: a display manager
    # would take the display, NetworkManager the network.
    blocked = (
        "gdm3", "sddm", "network-manager", "modemmanager", "wpasupplicant", "cups", "cups-daemon", "bluez",
        "plymouth", "snapd",
    )  # fmt: skip

    def apt_get(self, *args: str) -> None:
        # unattended-upgrades can hold the lock for minutes.
        sudo("apt-get", "-o", "DPkg::Lock::Timeout=900", *args, env={"DEBIAN_FRONTEND": "noninteractive"})

    def install_packages(self, options: Options) -> None:
        blocked = [p for p in self.blocked if not (options.bluetooth and p in self.bluetooth_packages)]
        write_root(
            "/etc/apt/preferences.d/weaselway",
            f"# {MARKER}: what the desktops recommend that does not work in WSL.\n"
            f"Package: {' '.join(blocked)}\nPin: release *\nPin-Priority: -1\n",
        )
        # The WSL image ships snapd, and the pin only stops new installs. Snaps
        # bring their own Mesa without d3d12 on dxgdrm.
        self.apt_get("purge", "-y", "--auto-remove", "snapd")
        # The rebuilt packages' build dependencies come from their source
        # packages.
        sudo("sed", "-i", "s/^Types: deb$/Types: deb deb-src/", "/etc/apt/sources.list.d/ubuntu.sources")
        # While Ubuntu's mirrors sync, which can take an hour, some serve index
        # files that do not match the release file. Another try often gets
        # one that has caught up.
        retried(lambda: self.apt_get("update"), "apt-get update")
        self.apt_get("install", "-y", *self.packages(options))

    @staticmethod
    def trim_mesa(tree: Path, venus: bool) -> None:
        debian = tree / "debian"
        rules = debian / "rules"
        rules.write_text(trim_debian_rules(rules.read_text(), venus))
        # The fork has the fixes Ubuntu picked from upstream.
        series = debian / "patches" / "series"
        if series.exists():
            series.write_text("")
        # Packages of what is not built stay empty; dh_install fails on files
        # that are missing, and dh_missing on files no package takes.
        for package in ("mesa-opencl-icd", "mesa-drm-shim", "mesa-teflon-delegate"):
            (debian / f"{package}.install").write_text("")
        if venus:
            # Mesa's own copy of wayland-protocols installs itself too.
            (debian / "not-installed").write_text(
                "usr/include/wayland-protocols\nusr/share/wayland-protocols\n"
                "usr/share/pkgconfig/wayland-protocols.pc\n"
            )
        with (debian / "mesa-vulkan-drivers.install").open("a") as install:
            install.write("usr/bin/spirv2dxil\nusr/lib/*/libspirv_to_dxil.*\n")

    def build_patched(self, package: str, options: Options) -> list[str]:
        work = BUILD / "packages" / package
        shutil.rmtree(work, ignore_errors=True)
        work.mkdir(parents=True)
        run("apt-get", "source", "-q", "--download-only", package, cwd=work)
        (dsc,) = work.glob("*.dsc")
        match = re.search(r"^Version: (\S+)$", dsc.read_text(), re.MULTILINE)
        if not match:
            die(f"{dsc.name} has no version")
        version = match.group(1)
        # wulkan needs a newer Mesa than Ubuntu's: the fork's release in Ubuntu's packaging.
        newer_mesa = package == "mesa" and options.venus
        if newer_mesa:
            version = f"{MESA_VENUS_VERSION}-0"
        patches, digest = weaselway_changes(package, version, options.venus)
        target = f"{version}+weaselway1"
        key = f"{target} {digest}"

        # The binary packages of this source that are installed.
        installed = {}
        query = "${db:Status-Status} ${Package} ${source:Package} ${Version}\n"
        for line in output("dpkg-query", "-W", "-f", query).splitlines():
            status, name, source, installed_version = line.split()
            if status == "installed" and source == package:
                installed[name] = installed_version
        current = self.up_to_date(package, key, set(installed.values()) == {target})
        if current is not None:
            return current

        if newer_mesa:
            # A binary build does not need the source package's orig tarball.
            mesa_tarball(mesa_rev(version), work / "fork.tar.xz", "mesa")
            run("tar", "-xf", "fork.tar.xz", cwd=work)
            (debian,) = work.glob("*.debian.tar.xz")
            run("tar", "-xf", debian, "-C", "mesa", cwd=work)
            fetch_venus_protocol(work / "mesa")
            fetch_wayland_protocols(work / "mesa")
        elif package == "mesa":
            (orig,) = work.glob("*.orig.tar.xz")
            mesa_tarball(mesa_rev(version), orig, "mesa")
            # --no-check: the tarball no longer has the checksum in the .dsc.
            run("dpkg-source", "--no-check", "--skip-patches", "-x", dsc.name, cwd=work)
        else:
            run("dpkg-source", "-x", dsc.name, cwd=work)
        (tree,) = [d for d in work.iterdir() if d.is_dir()]
        if package == "mesa":
            self.trim_mesa(tree, options.venus)
        for patch in patches:
            run("patch", "-p1", "-i", patch, cwd=tree)
        distribution = output("dpkg-parsechangelog", "-S", "Distribution", cwd=tree)
        changelog = tree / "debian" / "changelog"
        date = datetime.now(UTC).strftime("%a, %d %b %Y %H:%M:%S +0000")
        entry = (
            f"{package} ({target}) {distribution}; urgency=medium\n\n"
            f"  * weaselway: {change_summary(package, version, patches)}\n\n"
            f" -- weaselway <weaselway@localhost>  {date}\n\n"
        )
        changelog.write_text(entry + changelog.read_text())

        self.apt_get("build-dep", "-y", str(tree))
        build_options = ["nocheck", "nodoc", "noautodbgsym", f"parallel={options.jobs}"]
        if options.quick_build:
            build_options.append("noopt")
        run("dpkg-buildpackage", "-b", "-uc", "-us", cwd=tree, env={"DEB_BUILD_OPTIONS": " ".join(build_options)})

        # Hyprland builds against aquamarine, and its -dev package wants the
        # library of the same version.
        def wanted(name: str) -> bool:
            return name in installed or (package == "aquamarine" and name.endswith("-dev"))

        debs = {output("dpkg-deb", "-f", deb, "Package"): deb for deb in sorted(work.glob("*.deb"))}
        debs = {name: deb for name, deb in debs.items() if wanted(name)}
        if not debs:
            die(f"none of the packages built from {package} is installed")
        # --reinstall: a rebuild after weaselway's changes changed keeps the
        # version, and apt would skip it as installed already.
        self.apt_get("install", "-y", "--reinstall", "--allow-downgrades", *[str(deb) for deb in debs.values()])
        self.record(package, key, list(debs))
        return list(debs)

    def hold(self, packages: Sequence[str]) -> None:
        sudo("apt-mark", "hold", *packages)

    def release_holds(self) -> None:
        held = set(output("apt-mark", "showhold").split()) & self.recorded()
        if held:
            sudo("apt-mark", "unhold", *sorted(held))


class Fedora(Distro):
    name = "Fedora"
    # Fedora's FreeRDP is built without FFmpeg.
    freerdp_uses_ffmpeg = False
    base_packages = (
        "pipewire-pulseaudio", "pipewire-utils", "wireplumber", "upower", "egl-utils", "glx-utils",
        "mesa-vulkan-drivers", "vulkan-tools", "kbd", "curl", "git", "unzip", "patch", "gcc", "make",
        "pkgconf-pkg-config", "freerdp-devel", "libwinpr-devel", "glib2-devel", "libpng-devel", "wayland-devel",
        "wayland-protocols-devel", "mesa-libgbm-devel", "libdrm-devel", "libglvnd-devel",
        # For rebuilding and holding packages.
        "rpm-build", "dnf5-command(builddep)", "dnf5-command(versionlock)",
        # AMD's Windows driver dlopens OpenSSL 3; without it d3d12 cannot create a device.
        # Fedora 45 ships OpenSSL 4 and has OpenSSL 3 in openssl3-libs.
        "libssl.so.3()(64bit)",
    )  # fmt: skip
    # Fedora has no Hyprland. Without weak dependencies, niri's default
    # config misses the apps it starts.
    desktop_packages: ClassVar[Mapping[Desktop, Sequence[str]]] = {
        Desktop.GNOME: (
            "gnome-session", "gnome-shell", "gnome-terminal", "nautilus", "gnome-control-center",
            "gnome-text-editor", "gnome-backgrounds", "gnome-keyring", "ibus", "xdg-desktop-portal-gnome",
        ),
        Desktop.KDE: (
            "plasma-desktop", "plasma-workspace", "plasma-integration", "kwin", "kglobalacceld",
            "xdg-desktop-portal", "xdg-desktop-portal-kde", "konsole", "dolphin", "powerdevil",
        ),
        Desktop.NIRI: (
            "niri", "alacritty", "fuzzel", "waybar", "xdg-desktop-portal-gnome", "xdg-desktop-portal-gtk",
        ),
    }  # fmt: skip
    bluetooth_packages = ("bluez",)

    def install_packages(self, options: Options) -> None:
        # Without weak dependencies: the desktops recommend a display manager,
        # which would take the display, and NetworkManager, which would take
        # the network.
        sudo("dnf", "install", "-y", "--setopt=install_weak_deps=False", *self.packages(options))

    def build_patched(self, package: str, options: Options) -> list[str]:
        work = BUILD / "packages" / package
        shutil.rmtree(work, ignore_errors=True)
        work.mkdir(parents=True)
        run("dnf", "download", "-q", "--source", f"--destdir={work}", package)
        (srpm,) = work.glob("*.src.rpm")
        version, release = output("rpm", "-qp", "--qf", "%{VERSION} %{RELEASE}", srpm).split()
        patches, digest = weaselway_changes(package, version, options.venus)
        target = f"{version}-{release}.weaselway1"
        key = f"{target} {digest}"

        # The binary packages of this source that are installed.
        installed = {}
        for line in output("rpm", "-qa", "--qf", "%{NAME} %{SOURCERPM} %{VERSION}-%{RELEASE}\n").splitlines():
            name, source, installed_version = line.split()
            if source.rsplit("-", 2)[0] == package:
                installed[name] = installed_version
        current = self.up_to_date(package, key, set(installed.values()) == {target})
        if current is not None:
            return current

        topdir = work / "rpmbuild"
        define = ["--define", f"_topdir {topdir}"]
        run("rpm", "-i", *define, srpm)
        (spec,) = (topdir / "SPECS").glob("*.spec")
        text = spec.read_text()
        if package == "mesa":
            (tarball,) = (topdir / "SOURCES").glob("mesa-*.tar.xz")
            mesa_tarball(mesa_rev(version), tarball, tarball.name.removesuffix(".tar.xz"))
            text = trim_mesa_spec(text, options.venus)
        if patches:
            # %build starts in the unpacked source, after %prep.
            commands = "# weaselway\n" + "".join(f"patch -p1 -i {shlex.quote(str(p))}\n" for p in patches)
            text = substitute(r"^%build[ \t]*\n", lambda match: match.group() + commands, text, spec.name, count=1)
        spec.write_text(rpm_release(text))

        # Fedora's mesa.spec reads a file from SOURCES while it is parsed.
        sudo("dnf", "builddep", "-y", *define, spec)
        rpmbuild = ["rpmbuild", "-bb", *define, "--define", "debug_package %{nil}"]
        rpmbuild += ["--define", f"_smp_build_ncpus {options.jobs}"]
        if options.quick_build:
            # Only without LTO: replacing optflags drops Fedora's hardening
            # specs, whose -fPIE the linker flags rely on.
            rpmbuild += ["--define", "_lto_cflags %{nil}"]
        run(*rpmbuild, spec)

        rpms = {output("rpm", "-qp", "--qf", "%{NAME}", rpm): rpm for rpm in sorted(topdir.glob("RPMS/*/*.rpm"))}
        rpms = {name: rpm for name, rpm in rpms.items() if name in installed}
        if not rpms:
            die(f"none of the packages built from {package} is installed")
        # --allowerasing: installed packages of the source that the rebuild
        # leaves out, e.g. Mesa's OpenCL, need the old version and go.
        sudo("dnf", "install", "-y", "--allowerasing", *rpms.values())
        # A rebuild after weaselway's changes changed keeps the version, and
        # dnf install skips those as installed already.
        same = [rpm for name, rpm in rpms.items() if installed[name] == target]
        if same:
            sudo("dnf", "reinstall", "-y", *same)
        self.record(package, key, list(rpms))
        return list(rpms)

    def hold(self, packages: Sequence[str]) -> None:
        sudo("dnf", "versionlock", "add", *packages)

    def release_holds(self) -> None:
        locks = re.findall(r"^Package name: (\S+)$", output("dnf", "-q", "versionlock", "list"), re.MULTILINE)
        held = set(locks) & self.recorded()
        if held:
            sudo("dnf", "versionlock", "delete", *sorted(held))


class Arch(Distro):
    name = "Arch Linux"
    # Arch's FreeRDP links FFmpeg, so it needs the PCM patch.
    freerdp_uses_ffmpeg = True
    # freerdp is not listed: build_patched installs it, and asking for the
    # repository's here would replace a patched one.
    base_packages = (
        "pipewire", "pipewire-pulse", "wireplumber", "upower", "glib2", "libpng", "libdrm", "libglvnd", "mesa",
        "vulkan-dzn", "vulkan-swrast", "wayland", "wayland-protocols", "vulkan-icd-loader", "mesa-utils", "vulkan-tools", "libva",
        "kbd", "kmod", "base-devel", "git", "curl", "unzip",
        # AMD's Windows driver dlopens OpenSSL 3; without it d3d12 cannot create a device.
        # Arch's openssl is OpenSSL 4.
        "openssl-3",
    )  # fmt: skip
    # Without a display manager: plasma-meta and the gnome group pull one.
    desktop_packages: ClassVar[Mapping[Desktop, Sequence[str]]] = {
        Desktop.GNOME: (
            "gnome-session", "gnome-shell", "gnome-terminal", "nautilus", "gnome-control-center",
            "gnome-text-editor", "gnome-backgrounds", "gnome-keyring", "ibus", "xdg-desktop-portal-gnome",
        ),
        Desktop.KDE: (
            "plasma-desktop", "plasma-workspace", "plasma-integration", "kglobalacceld", "xdg-desktop-portal",
            "xdg-desktop-portal-kde", "konsole", "dolphin", "powerdevil",
        ),
        Desktop.HYPRLAND: ("hyprland", "kitty", "xdg-desktop-portal-hyprland"),
        # The apps niri's default config starts, and xwayland-satellite for X11 apps.
        Desktop.NIRI: (
            "niri", "alacritty", "fuzzel", "waybar", "xwayland-satellite", "xdg-desktop-portal-gnome",
            "xdg-desktop-portal-gtk",
        ),
    }  # fmt: skip
    bluetooth_packages = ("bluez", "bluez-utils")

    def install_packages(self, options: Options) -> None:
        # Arch does not support partial upgrades, and a fresh image has no
        # package databases yet. Naming a rebuilt package would replace it with
        # the repository's, even with --needed, and force a rebuild.
        packages = [p for p in self.packages(options) if p not in self.recorded()]
        sudo("pacman", "-Syu", "--needed", "--noconfirm", "--disable-download-timeout", *packages)

    def makepkg_conf(self, options: Options) -> Path:
        conf = BUILD / "makepkg.conf"
        extra = "\n# weaselway: no debug packages\nOPTIONS+=(!debug)\n"
        if options.quick_build:
            extra += '# weaselway --quick-build\nCFLAGS="-O0 -pipe"\nCXXFLAGS="$CFLAGS"\nOPTIONS+=(!lto)\n'
        conf.write_text(Path("/etc/makepkg.conf").read_text() + extra)
        return conf

    def build_patched(self, package: str, options: Options) -> list[str]:
        work = BUILD / "packages" / package
        shutil.rmtree(work, ignore_errors=True)
        work.parent.mkdir(parents=True, exist_ok=True)
        # The packaging at the version in the repositories; Arch tags it as
        # [epoch-]pkgver-pkgrel. CachyOS rebuilds have other versions: main then.
        info = output("pacman", "-Si", package)
        repo_version = re.search(r"^Version\s*:\s*(\S+)", info, re.MULTILINE)
        tag = repo_version.group(1).replace(":", "-") if repo_version else "main"
        url = f"https://gitlab.archlinux.org/archlinux/packaging/packages/{package}.git"
        clone = ["git", "-c", "advice.detachedHead=false", "clone", "-q", "--depth", "1"]
        if run(*clone, "--branch", tag, url, work, check=False).returncode != 0:
            print(f"warning: no tag {tag} in {url}, building main", file=sys.stderr)
            run(*clone, url, work)

        srcinfo: dict[str, str] = {}
        for line in output("makepkg", "--printsrcinfo", cwd=work).splitlines():
            key, _, value = line.strip().partition(" = ")
            # The first value, from pkgbase.
            srcinfo.setdefault(key, value)
        version = srcinfo["pkgver"]
        patches, digest = weaselway_changes(package, version, options.venus)
        if not patches and package != "mesa":
            print(f"{package} {version} needs no weaselway patch")
            # Replaces an earlier rebuild, and freerdp is not in base_packages.
            sudo("pacman", "-S", "--needed", "--noconfirm", package)
            self.stamp(package).unlink(missing_ok=True)
            return []
        # A sub-release above the repository's, so an upgrade does not replace
        # the patched package until Arch rebuilds or updates it.
        pkgrel = f"{srcinfo['pkgrel']}.1"
        epoch = f"{srcinfo['epoch']}:" if "epoch" in srcinfo else ""
        target = f"{epoch}{version}-{pkgrel}"
        key = f"{target} {digest}"
        installed = run("pacman", "-Q", package, check=False, capture=True).stdout.split()
        current = self.up_to_date(package, key, installed[1:] == [target])
        if current is not None:
            return current

        pkgbuild = work / "PKGBUILD"
        text = pkgbuild.read_text()
        if package == "mesa":
            # The first source is the tarball, as name::url or url.
            source = srcinfo["source"]
            tarball = source.split("::")[0] if "::" in source else source.rsplit("/", 1)[-1]
            mesa_tarball(mesa_rev(version), work / tarball, tarball.removesuffix(".tar.xz"))
            sums = ("b2sums", "sha512sums", "sha384sums", "sha256sums", "sha224sums", "sha1sums", "md5sums", "cksums")
            text = trim_pkgbuild(text, [key for key in sums if key in srcinfo], options.venus)
        pkgbuild.write_text(text + f"\n# weaselway: {change_summary(package, version, patches)}\npkgrel={pkgrel}\n")
        conf = self.makepkg_conf(options)
        env = {**self.build_env(options), "PKGDEST": str(work)}
        # --skippgpcheck: the signatures need the packagers' keys in the user's
        # keyring. The checksums still check the sources.
        makepkg = ["makepkg", "--config", str(conf), "--noconfirm", "--skippgpcheck"]
        # Download, extract and Arch's own prepare(), then our patches, then the
        # build on that tree.
        run(*makepkg, "--nobuild", "--syncdeps", cwd=work, env=env)
        if patches:
            tree = source_tree(work / "src", patches[0])
            for patch in patches:
                run("patch", "-p1", "-i", patch, cwd=tree)
        run(*makepkg, "--noextract", "--nocheck", "--force", cwd=work, env=env)

        wanted = set(output("pacman", "-Qq").split()) | {package}
        if package == "mesa" and options.venus:
            wanted.add("vulkan-virtio")
        built = [p for p in sorted(work.glob("*.pkg.tar.*")) if not p.name.endswith(".sig")]
        files = {output("pacman", "-Qqp", p): p for p in built}
        files = {name: file for name, file in files.items() if name in wanted}
        sudo("pacman", "-U", "--noconfirm", *files.values())
        self.record(package, key, list(files))
        return list(files)

    @staticmethod
    def ignore(packages: Sequence[str]) -> None:
        conf = Path("/etc/pacman.conf")
        text = conf.read_text()
        changed = pacman_conf(text, packages)
        if changed != text:
            write_root(conf, changed)

    def hold(self, packages: Sequence[str]) -> None:
        self.ignore(packages)

    def release_holds(self) -> None:
        self.ignore([])


def detect_distro() -> Distro:
    release: dict[str, str] = {}
    for line in Path("/etc/os-release").read_text().splitlines():
        if "=" in line:
            key, value = line.split("=", 1)
            release[key] = "".join(shlex.split(value))
    ids = {release.get("ID", ""), *release.get("ID_LIKE", "").split()}
    if "ubuntu" in ids:
        return Ubuntu()
    if "fedora" in ids:
        return Fedora()
    if "arch" in ids:
        if ARM64:
            die("Arch Linux and CachyOS are x86_64 only; on Windows on ARM use Ubuntu or Fedora")
        return Arch()
    die(f"{release.get('PRETTY_NAME', 'this distro')} is not supported, only Ubuntu, Fedora and Arch Linux (CachyOS)")


# --- shared steps ---------------------------------------------------------------


def mesa_flags(prefix: str, quick_build: bool) -> list[str]:
    flags = [
        f"--prefix={prefix}",
        "--libdir=lib",
        "--buildtype=plain" if quick_build else "--buildtype=release",
        "-Db_ndebug=true",
        "-Dglvnd=enabled",
        "-Dplatforms=x11,wayland",
        "-Dgallium-d3d12-graphics=enabled",
        "-Dgallium-d3d12-video=enabled",
        "-Dgallium-va=enabled",
        "-Dvideo-codecs=all",
        "-Dgallium-rusticl=false",
        "-Dteflon=false",
        "-Dintel-rt=disabled",
        "-Dtools=",
    ]
    return flags


def fetch_venus_protocol(mesa: Path) -> None:
    """Puts the Venus driver's subproject in place: Debian's build may not download it."""
    wrap = configparser.ConfigParser()
    wrap.read(mesa / "subprojects" / "venus-protocol.wrap")
    git = wrap["wrap-git"]
    target = mesa / "subprojects" / git["directory"]
    # git clean keeps a repository inside another one.
    shutil.rmtree(target, ignore_errors=True)
    run("git", "clone", "-q", "--depth", "1", "--branch", git["revision"], git["url"], target)


def fetch_wayland_protocols(mesa: Path) -> None:
    """Puts Mesa's wayland-protocols in place, for Ubuntu 26.04: its own is too old for Mesa 26.3.

    Meson takes the distro's where that is new enough.
    """
    wrap = configparser.ConfigParser()
    wrap.read(mesa / "subprojects" / "wayland-protocols.wrap")
    file = wrap["wrap-file"]
    url = file["source_url"]
    archive = BUILD / file["source_filename"]
    download(url, archive, f"{url} does not exist")
    if sha256(archive) != file["source_hash"]:
        die(f"{url} does not have the expected sha256 {file['source_hash']}")
    run("tar", "-xf", archive, "-C", mesa / "subprojects")
    # Ubuntu 26.04's wayland-scanner does not know all attributes and would fail.
    headers = mesa / "subprojects" / file["directory"] / "include" / "wayland-protocols" / "meson.build"
    headers.write_text(substitute(r"'--strict',", "", headers.read_text(), "wayland-protocols' meson.build"))


def fetch_mesa(rev: str) -> Path:
    source = BUILD / "mesa"
    if not (source / ".git").exists():
        run("git", "init", "-q", source)
        run("git", "-C", source, "remote", "add", "origin", "https://github.com/weaselway/mesa.git")
    run("git", "-C", source, "fetch", "-q", "--depth", "1", "origin", rev)
    run("git", "-C", source, "checkout", "-q", "--force", "FETCH_HEAD")
    run("git", "-C", source, "clean", "-qdfx")
    return source


def remove_old_mesa() -> None:
    # Earlier versions of this script installed Mesa to /opt/weaselway/mesa,
    # ahead of the distro's.
    conf = Path("/etc/ld.so.conf.d/00-weaselway-mesa.conf")
    if not conf.exists():
        return
    step(f"Removing the Mesa in {PREFIX}/mesa")
    sudo("rm", "-rf", conf, "/etc/vulkan/icd.d/dzn_icd.x86_64.json", PREFIX / "mesa")
    sudo("ldconfig")


def link_libedit() -> None:
    # Intel's Windows driver needs libedit.so.2, which Arch ships as
    # libedit.so.0. Without it d3d12 falls back to llvmpipe on Intel GPUs.
    libraries = output("ldconfig", "-p")
    so0 = re.search(r"libedit\.so\.0 \(libc6,x86-64\) => (\S+)", libraries)
    if "libedit.so.2 " not in libraries and so0:
        sudo("ln", "-sf", "libedit.so.0", Path(so0.group(1)).with_name("libedit.so.2"))
        sudo("ldconfig")


# Runs in the SDK of a runtime branch: Mesa, then libedit for the GL extension.
FLATPAK_BUILD_SCRIPT: Final = r"""
SRC="$1" OUT="$2" GL_PREFIX="$3" JOBS="$4"
shift 4
[ -d "${OUT}/python/yaml" ] || python3 -m pip install -q --target "${OUT}/python" pyyaml
export PYTHONPATH="${OUT}/python"
if [ -f "${OUT}/mesa-build/build.ninja" ]; then
    meson setup --reconfigure "${OUT}/mesa-build" "${SRC}" "$@"
else
    meson setup "${OUT}/mesa-build" "${SRC}" "$@"
fi
# Mesa 26.3 downloads a wayland-protocols newer than the SDK's, which fails the
# SDK's wayland-scanner --strict. compile configures again after this.
find "${SRC}/subprojects" -path '*/include/wayland-protocols/meson.build' -exec sed -i "/'--strict'/d" {} +
meson compile -C "${OUT}/mesa-build" -j "${JOBS}"
DESTDIR="${OUT}/dest" meson install -C "${OUT}/mesa-build" --no-rebuild --quiet

# ldconfig finds libraries by SONAME, and the driver asks for libedit.so.2.
cd "${OUT}/libedit"
./configure -q --prefix="${GL_PREFIX}" --disable-static LDFLAGS="-L${OUT}"
make -s -j"${JOBS}" LT_VERSION=2:0:0
"""


FLATPAK_GL_PREFIX: Final = f"/usr/lib/{MACHINE}-linux-gnu/GL/host"


def fetch_flatpak_mesa(venus: bool) -> Path:
    if not venus:
        return fetch_mesa(MESA_REVS[FLATPAK_MESA_SERIES])
    source = fetch_mesa(mesa_rev(MESA_VENUS_VERSION))
    for patch in weaselway_changes("mesa", MESA_VENUS_VERSION, venus=True)[0]:
        run("patch", "-p1", "-i", patch, cwd=source)
    fetch_venus_protocol(source)
    return source


def install_flatpak_extensions(options: Options) -> None:
    tarballs = download_flatpak_tarballs(options.venus)
    step(f"{'Installing' if tarballs else 'Building'} the Flatpak GL extension for {', '.join(FLATPAK_BRANCHES)}")
    # Flatpak apps bring their own Mesa, without d3d12. This builds ours in the
    # SDK of each runtime branch, against its libraries, and installs it as an
    # unmaintained extension, which Flatpak prefers over the runtime's
    # GL.default. Apps see the one for their runtime's branch. prep-session.sh
    # gives it /dev/dxg and WSL's libraries at boot.
    source = None if tarballs else fetch_flatpak_mesa(options.venus)
    for branch in FLATPAK_BRANCHES:
        if source:
            stage = build_flatpak_extension(source, branch, options.jobs, options.quick_build, options.venus)
        else:
            assert tarballs
            stage = BUILD / f"flatpak-{branch}" / "stage"
            shutil.rmtree(stage, ignore_errors=True)
            stage.mkdir(parents=True)
            with tarfile.open(tarballs / f"flatpak-gl-{branch}.tar.xz") as tar:
                tar.extractall(stage, filter="data")
        # Never rm -rf the extension itself: wsl/ may hold binds of WSL's files.
        extension = f"/var/lib/flatpak/extension/org.freedesktop.Platform.GL.host/{MACHINE}/{branch}"
        sudo("mkdir", "-p", f"{extension}/wsl/lib", f"{extension}/wsl/drivers")
        for directory in ("lib", "share", "glvnd", "vulkan"):
            sudo("rm", "-rf", f"{extension}/{directory}")
            sudo("cp", "-R", stage / directory, f"{extension}/")

    # Flatpak keeps a library cache per app and never renews it for
    # unmaintained extensions (flatpak#5948).
    for cache in (Path.home() / ".var" / "app").glob("*/.ld.so"):
        shutil.rmtree(cache, ignore_errors=True)


def flatpak_commits() -> list[str]:
    """The commits whose CI build of the extension matches this checkout, newest first.

    The extension depends only on this file (the Mesa revision, libedit and
    the build script) and, with --venus, on the Mesa patches, so every commit
    back to their last change qualifies. Empty if they have local changes or
    the checkout is not a git one.
    """
    git = ("git", "-C", REPO)
    sources = ("distro/install.py", "patches/mesa")
    if run(*git, "diff", "--quiet", "HEAD", "--", *sources, check=False, capture=True).returncode:
        return []
    last = output(*git, "rev-list", "-n1", "--first-parent", "HEAD", "--", *sources)
    commits = output(*git, "rev-list", "--first-parent", "HEAD").split()
    return commits[: commits.index(last) + 1]


def download_flatpak_tarballs(venus: bool) -> Path | None:
    """Downloads the extension CI built for this checkout; None if there is none."""
    registry = f"https://ghcr.io/v2/{FLATPAK_GL_IMAGE}"
    accept = {"Accept": "application/vnd.oci.image.manifest.v1+json"}
    try:
        with urllib.request.urlopen(f"https://ghcr.io/token?scope=repository:{FLATPAK_GL_IMAGE}:pull") as response:
            auth = {"Authorization": f"Bearer {json.load(response)['token']}"}
        for commit in flatpak_commits():
            layers = {}
            for branch in FLATPAK_BRANCHES:
                tag = f"{branch}-{ASSET_ARCH}{'-venus' if venus else ''}-{commit}"
                request = urllib.request.Request(f"{registry}/manifests/{tag}", headers=auth | accept)
                try:
                    with urllib.request.urlopen(request) as response:
                        layers[branch] = json.load(response)["layers"][0]["digest"]
                except urllib.error.HTTPError as error:
                    if error.code != 404:
                        raise
                    break
            else:
                step(f"Downloading the Flatpak GL extension built for {commit[:12]}")
                directory = BUILD / "flatpak-gl"
                directory.mkdir(parents=True, exist_ok=True)
                for branch, digest in layers.items():
                    request = urllib.request.Request(f"{registry}/blobs/{digest}", headers=auth)
                    with urllib.request.urlopen(request) as response:
                        data = response.read()
                    if f"sha256:{hashlib.sha256(data).hexdigest()}" != digest:
                        die(f"the Flatpak GL extension for {branch} does not match its digest {digest}")
                    (directory / f"flatpak-gl-{branch}.tar.xz").write_bytes(data)
                return directory
        print("CI has no Flatpak GL extension for this checkout, building it here", flush=True)
    except urllib.error.URLError as error:
        print(f"cannot download the Flatpak GL extension ({error}), building it here", flush=True)
    return None


def build_flatpak_tarball(branch: str, jobs: int, quick_build: bool, venus: bool) -> None:
    """Builds the GL extension for one branch into a tarball, for CI."""
    step(f"Building the Flatpak GL extension for {branch}")
    if not shutil.which("flatpak"):
        die("flatpak is not installed")
    BUILD.mkdir(parents=True, exist_ok=True)
    stage = build_flatpak_extension(fetch_flatpak_mesa(venus), branch, jobs, quick_build, venus)
    tarball = BUILD / f"flatpak-gl-{branch}.tar.xz"
    with tarfile.open(tarball, "w:xz") as tar:
        tar.add(stage, arcname=".")
    print(tarball)


def build_flatpak_extension(source: Path, branch: str, jobs: int, quick_build: bool, venus: bool) -> Path:
    """Builds Mesa in the SDK of a runtime branch; returns the extension's files."""
    sudo("flatpak", "remote-add", "--if-not-exists", "flathub", "https://dl.flathub.org/repo/flathub.flatpakrepo")
    sudo("flatpak", "install", "-y", "--noninteractive", "--or-update", "flathub", f"org.freedesktop.Sdk//{branch}")

    libedit = BUILD / "libedit.tar.gz"
    if not libedit.exists() or sha256(libedit) != LIBEDIT_SHA256:
        download(LIBEDIT_URL, libedit, f"{LIBEDIT_URL} is gone")
        if sha256(libedit) != LIBEDIT_SHA256:
            die(f"{LIBEDIT_URL} does not have the expected sha256 {LIBEDIT_SHA256}")

    # Only the drivers for WSL, and without LLVM,
    # which the SDK only has as an extension: softpipe instead of llvmpipe.
    # For venus d3d12 stays for VA-API's build, but not dzn, which would offer a second device.
    flags = mesa_flags(FLATPAK_GL_PREFIX, quick_build) + [
        f"-Dgallium-drivers=d3d12,softpipe{',zink' if venus else ''}",
        f"-Dvulkan-drivers={'virtio' if venus else 'microsoft-experimental'}",
        "-Dllvm=disabled",
    ]
    out = BUILD / f"flatpak-{branch}"
    for directory in ("libedit", "dest", "stage"):
        shutil.rmtree(out / directory, ignore_errors=True)
    (out / "libedit").mkdir(parents=True)
    run("tar", "-xzf", libedit, "-C", out / "libedit", "--strip-components=1")
    # The SDK has libtinfo but no libncurses.so to link it by.
    (out / "libncurses.so").unlink(missing_ok=True)
    (out / "libncurses.so").symlink_to(f"/usr/lib/{MACHINE}-linux-gnu/libtinfo.so.6")

    # The SDK lacks PyYAML, hence the network.
    run(
        "flatpak", "run", "--share=network", f"--filesystem={BUILD}", "--command=sh",
        f"org.freedesktop.Sdk//{branch}", "-euc", FLATPAK_BUILD_SCRIPT,
        "sh", source, out, FLATPAK_GL_PREFIX, str(jobs), *flags,
    )  # fmt: skip

    # The layout of a GL extension: the vendor and ICD files at the top,
    # where Flatpak merges them with the other extensions'. wsl/ gets its
    # binds at boot.
    stage = out / "stage"
    stage.mkdir()
    dest = out / "dest" / FLATPAK_GL_PREFIX.lstrip("/")
    (dest / "lib").rename(stage / "lib")
    (dest / "share").rename(stage / "share")
    (stage / "share" / "glvnd").rename(stage / "glvnd")
    (stage / "share" / "vulkan").rename(stage / "vulkan")
    shutil.rmtree(stage / "lib" / "pkgconfig", ignore_errors=True)
    for archive in (stage / "lib").glob("*.a"):
        archive.unlink()
    shutil.copy(out / "libedit" / "src" / ".libs" / "libedit.so.2.0.0", stage / "lib" / "libedit.so.2")
    return stage


def install_weaselwayd() -> None:
    step("Building weaselwayd")
    run("make", "-C", REPO / "weaselwayd", f"DXGDRM_INCLUDE={BUILD}", "weaselwayd", "check")
    sudo("make", "-C", REPO / "weaselwayd", "PREFIX=/usr/local", "install")


def install_releases(options: Options) -> None:
    driver = options.driver
    step(f"Installing {driver} and the viewer")
    sudo("rm", "-rf", PREFIX / driver / "lib" / "modules" / options.kernel)
    sudo("mkdir", "-p", PREFIX / driver)
    sudo("tar", "-C", PREFIX / driver, "-xzf", BUILD / f"{driver}.tar.gz")
    sudo("install", "-m644", PREFIX / driver / f"lib/udev/rules.d/99-{driver}.rules", "/etc/udev/rules.d/")
    if options.venus:
        for program in ("wulkand", "wulkan-host.exe"):
            sudo("install", "-D", "-m755", BUILD / program, PREFIX / driver / "bin" / program)

    viewer = BUILD / "viewer.zip"
    url = (
        f"https://github.com/weaselway/freerdp/releases/download/{VIEWER_VERSION}/"
        f"freerdp-{ASSET_ARCH}-{VIEWER_VERSION}.zip"
    )
    download(url, viewer, f"the viewer {VIEWER_VERSION} is gone from {url}")
    sudo("rm", "-rf", PREFIX / "viewer")
    sudo("unzip", "-q", viewer, "-d", PREFIX / "viewer")


def install_configuration(options: Options) -> None:
    step("Installing the scripts and the configuration")
    user = output("id", "-un")
    session = options.desktop.session

    for script in (
        "ww-start-session",
        "ww-start-viewer",
        "ww-install-viewer-link",
        "ww-disable-touchpad-gestures",
    ):
        install_file(REPO / "bin" / f"{script}.sh", f"/usr/local/bin/{script}", 0o755)
    install_file(REPO / "libexec" / "prep-session.sh", PREFIX / "libexec" / "prep-session.sh", 0o755)

    # The systemd user manager's environment: what weaselwayd and the session's
    # services read, and the default session.
    install_file(REPO / "environment.d" / "10-weaselway.conf", "/etc/environment.d/10-weaselway.conf")
    write_root(
        "/etc/environment.d/11-weaselway-distro.conf",
        f"# {MARKER}.\nWEASELWAY_DEFAULT_SESSION={session}\n",
    )
    # From ubuntu/install.sh and arch/install.sh.
    sudo(
        "rm", "-f", "/etc/environment.d/11-weaselway-ubuntu.conf", "/etc/environment.d/11-weaselway-arch.conf",
        "/etc/environment.d/12-weaselway-session.conf",
    )  # fmt: skip
    install_file(
        REPO / "pipewire" / "pipewire.conf.d" / "10-weaselway-rdp-audio.conf",
        "/etc/pipewire/pipewire.conf.d/10-weaselway-rdp-audio.conf",
    )

    # Login shells: WSL points PULSE_SERVER at WSLg's PulseAudio, which would
    # hide PipeWire, and ww-start-viewer needs to know where the viewer is.
    viewer = f"{PREFIX}/viewer/sdl-freerdp.exe"
    env: dict[str, str] = {}
    if options.venus:
        env = dict(VENUS_ENV)
        icd = Path(f"/usr/share/vulkan/icd.d/virtio_icd.{MACHINE}.json")
        if icd.exists():
            env["VK_DRIVER_FILES"] = str(icd)
    exports = "".join(f"export {name}={value}\n" for name, value in env.items())
    write_root(
        "/etc/profile.d/weaselway.sh",
        f"# {MARKER}.\nunset PULSE_SERVER\n{exports}"
        f'export WEASELWAY_VIEWER="${{WEASELWAY_VIEWER:-{viewer}}}"\n'
        f'export WEASELWAY_DEFAULT_SESSION="${{WEASELWAY_DEFAULT_SESSION:-{session}}}"\n',
    )
    # fish, CachyOS's user shell, does not read /etc/profile.d.
    if shutil.which("fish"):
        fish_exports = "".join(f"set -gx {name} {value}\n" for name, value in env.items())
        write_root(
            "/etc/fish/conf.d/weaselway.fish",
            f"# {MARKER}.\nset -e PULSE_SERVER\n"
            f"{fish_exports}"
            f"set -q WEASELWAY_VIEWER; or set -gx WEASELWAY_VIEWER {viewer}\n"
            f"set -q WEASELWAY_DEFAULT_SESSION; or set -gx WEASELWAY_DEFAULT_SESSION {session}\n",
        )

    # After 10-weaselway.conf, whose driver variables it replaces.
    environment = "/etc/environment.d/15-weaselway-wulkan.conf"
    if env:
        write_root(environment, f"# {MARKER}.\n" + "".join(f"{name}={value}\n" for name, value in env.items()))
    else:
        sudo("rm", "-f", environment)

    # weaselwayd creates the viewer's input devices through uinput, as the user.
    write_root(
        "/etc/udev/rules.d/70-weaselway-uinput.rules",
        'KERNEL=="uinput", SUBSYSTEM=="misc", GROUP="input", MODE="0660"\n',
    )
    sudo("usermod", "-aG", "render,video,input", user)
    links = "/etc/udev/rules.d/70-weaselway-wulkan.rules"
    if options.venus:
        write_root(links, f"# {MARKER}.\n{WULKAN_LINKS_RULE}")
    else:
        sudo("rm", "-f", links)

    # Loads dxgdrm or wulkan, evdev, uinput and vhci_hcd, takes /tmp/.X11-unix back from
    # WSLg and mounts WSLg's shared memory, once per boot. It also gives the
    # Flatpak GL extension /dev/dri/dxg and WSL's libraries.
    write_root(
        "/etc/systemd/system/weaselway-prep.service",
        "[Unit]\n"
        "Description=Weaselway host preparation for the session\n"
        "Documentation=https://github.com/weaselway/weaselway\n"
        "After=local-fs.target wslg.service systemd-udevd.service\n\n"
        "[Service]\n"
        "Type=oneshot\n"
        "RemainAfterExit=yes\n"
        f"Environment=DXGDRM_ROOT={PREFIX}/{options.driver}\n"
        f"Environment=WEASELWAY_KMOD={options.driver}\n"
        f"ExecStart={PREFIX}/libexec/prep-session.sh\n\n"
        "[Install]\n"
        "WantedBy=multi-user.target\n",
    )
    # On kernels without DRM core the tarball has it as a module, and logind
    # only opens DRM devices if it is loaded before logind starts.
    write_root(
        "/etc/systemd/system/modprobe@drm.service.d/weaselway.conf",
        f"[Service]\nExecStart=\nExecStart=-modprobe -abq -d {PREFIX}/{options.driver} drm\n",
    )
    # Lets weaselwayd lower its nice value to -11, and KWin make its main and
    # commit threads SCHED_RR at priority 1.
    write_root(
        "/etc/systemd/system/user@.service.d/weaselway.conf",
        "[Service]\nLimitNICE=-11\nLimitRTPRIO=1\n",
    )
    # Windows suspends the machine, not the distro, and acts on a critical
    # battery, which UPower reads from Hyper-V's virtual battery.
    write_root(
        "/etc/systemd/sleep.conf.d/weaselway.conf",
        f"# {MARKER}.\n[Sleep]\nAllowSuspend=no\nAllowHibernation=no\nAllowHybridSleep=no\n"
        "AllowSuspendThenHibernate=no\n",
    )
    write_root(
        "/etc/UPower/UPower.conf.d/weaselway.conf",
        f"# {MARKER}.\n[UPower]\nCriticalPowerAction=Ignore\nAllowRiskyCriticalPowerAction=true\n",
    )
    # Only for this user: a copy in another user's session, e.g. root's after
    # wsl -u root, can't get the vsock port and restarts forever.
    write_root(
        "/etc/systemd/user/weaselwayd.service",
        "[Unit]\n"
        "Description=Weaselway display server for the Windows viewer\n"
        "Documentation=https://github.com/weaselway/weaselway\n"
        f"ConditionUser={user}\n\n"
        "[Service]\n"
        "ExecStart=/usr/local/bin/weaselwayd\n"
        "Restart=on-failure\n"
        "RestartSec=2\n\n"
        "[Install]\n"
        "WantedBy=default.target\n",
    )

    if options.venus:
        for unit, content in wulkan_units().items():
            write_root(f"/etc/systemd/system/{unit}", content)
    if options.desktop in CUSTOM_SESSIONS:
        install_custom_session(options.desktop, options.venus)
    if options.desktop is Desktop.NIRI:
        install_niri_config(options.venus)

    sudo("systemctl", "daemon-reload")
    sudo("udevadm", "control", "--reload")
    sudo("systemctl", "enable", "weaselway-prep.service")
    for unit in wulkan_units():
        if options.venus:
            sudo("systemctl", "enable", unit)
        elif Path(f"/etc/systemd/system/{unit}").exists():
            sudo("systemctl", "disable", unit)
    sudo("systemctl", "--global", "enable", "weaselwayd.service")
    # WSL's unit links pulse/native in the runtime directory to WSLg's
    # PulseAudio, over pipewire-pulse's socket.
    sudo("systemctl", "--global", "mask", "wslg-session.service")
    # WSL has no TPM. The unit triggers until it hits its start limit and
    # leaves the system degraded.
    if unit_exists("tpm-udev.path"):
        sudo("systemctl", "mask", "tpm-udev.path")
    # The packages above bring no display manager, but one installed or
    # enabled before still starts, and its greeter takes seat0: the session
    # renders, but pointer input does not reach it. display-manager.service
    # links to whichever one is enabled.
    display_manager = Path("/etc/systemd/system/display-manager.service")
    if display_manager.is_symlink():
        sudo("systemctl", "disable", "--now", display_manager.resolve().name)
        sudo("rm", "-f", str(display_manager))


def wulkan_units() -> dict[str, str]:
    """The system services for --venus, as in nix/module.nix."""
    programs = PREFIX / "wulkan" / "bin"
    service = "Restart=always\nRestartSec=1\n\n[Install]\nWantedBy=multi-user.target\n"
    return {
        # Has the memory for wulkan-host.exe and the connection to it, and
        # brings up the DRM device for as long as that lasts.
        "wulkand.service": "[Unit]\n"
        "Description=wulkan's connection to Windows\n"
        "After=weaselway-prep.service\n"
        "Requires=weaselway-prep.service\n\n"
        "[Service]\n"
        f"ExecStart={programs}/wulkand {WULKAN_POOL}\n" + service,
        # On Windows, through WSL interop. It ends with the connection.
        "wulkan-host.service": "[Unit]\n"
        "Description=wulkan's Vulkan renderer on Windows\n"
        "After=wulkand.service\n"
        "StartLimitIntervalSec=0\n\n"
        "[Service]\n"
        f"ExecStart=/bin/sh -c 'exec {programs}/wulkan-host.exe \"$$(wslinfo --vm-id -n)\"'\n" + service,
    }


# Links with fixed names to wulkan's device: the number in its by-path names
# can change, and niri's config takes no pattern.
WULKAN_LINKS_RULE: Final = (
    'SUBSYSTEM=="drm", KERNEL=="card*", KERNELS=="wulkan.*", SYMLINK+="dri/weaselway-card"\n'
    'SUBSYSTEM=="drm", KERNEL=="renderD*", KERNELS=="wulkan.*", SYMLINK+="dri/weaselway-render"\n'
)


def drm_device(node: str, venus: bool) -> str:
    """The path of the GPU's card or render node, for a compositor's settings.

    Not card0: from kernel 6.18.54.1 on that is WSL's vgem.

    >>> drm_device("card", False), drm_device("render", True)
    ('/dev/dri/by-path/platform-dxgdrm-card', '/dev/dri/weaselway-render')
    """
    return f"/dev/dri/weaselway-{node}" if venus else f"/dev/dri/by-path/platform-dxgdrm-{node}"


# What custom-weaselway-session runs for the desktops without a session of
# their own in ww-start-session.
CUSTOM_SESSIONS: Final[Mapping[Desktop, str]] = {
    Desktop.HYPRLAND: (
        "export XDG_CURRENT_DESKTOP=Hyprland\n"
        "export AQ_DRM_DEVICES={card}\n"
        'exec Hyprland "$@"\n'
    ),
    # The GPU is in /etc/niri/config.kdl, see install_niri_config.
    Desktop.NIRI: 'export XDG_CURRENT_DESKTOP=niri\nexec niri "$@"\n',
}


def install_custom_session(desktop: Desktop, venus: bool) -> None:
    # ww-start-session custom runs custom-weaselway-session. Keep one the user
    # wrote.
    path = Path("/usr/local/bin/custom-weaselway-session")
    if path.exists() and MARKER not in path.read_text(errors="replace"):
        print(f"warning: keeping your {path}; it has to start {desktop} for `ww-start-session custom`", file=sys.stderr)
        return
    write_root(
        path,
        f"#!/bin/sh\n# {MARKER}: {desktop} for `ww-start-session custom`.\n"
        + CUSTOM_SESSIONS[desktop].format(card=drm_device("card", venus)),
        0o755,
    )


def install_niri_config(venus: bool) -> None:
    # niri reads /etc/niri/config.kdl while ~/.config/niri/config.kdl does not
    # exist: niri's default config, with the GPU's render node instead of card0.
    path = Path("/etc/niri/config.kdl")
    if path.exists() and MARKER not in path.read_text(errors="replace"):
        print(f"warning: keeping your {path}; it needs the render-drm-device of README.md", file=sys.stderr)
        return
    default = Path("/usr/share/doc/niri/default-config.kdl")
    if not default.exists():
        die(f"niri's package has no {default}")
    device = drm_device("render", venus)
    write_root(
        path,
        f"// {MARKER}: niri's default config and the GPU for weaselway.\n"
        f"// Copy it to ~/.config/niri/config.kdl to change it.\n{default.read_text()}\n"
        f'debug {{\n    render-drm-device "{device}"\n}}\n',
    )
    user = Path.home() / ".config" / "niri" / "config.kdl"
    if user.exists() and device not in user.read_text(errors="replace"):
        print(f"warning: niri reads your {user}, not {path}; add the debug block from {path}", file=sys.stderr)


# Defaults that keep the desktop from locking and turning off the screen when
# idle, as weaselway.idle.leaveToWindows does on NixOS. The desktop's settings
# still override them.
IDLE_DEFAULTS: Final[dict[Desktop, dict[str, str]]] = {
    # Compiled into the schemas, also by later package updates. Without GDM
    # GNOME neither locks nor blanks; this keeps it from going idle at all.
    Desktop.GNOME: {
        "/usr/share/glib-2.0/schemas/90_weaselway.gschema.override": "[org.gnome.desktop.session]\nidle-delay=uint32 0\n",
    },
    Desktop.KDE: {
        "/etc/xdg/powerdevilrc": "\n".join(
            f"[{profile}][Display]\nDimDisplayWhenIdle=false\nTurnOffDisplayWhenIdle=false\n"
            for profile in ("AC", "Battery", "LowBattery")
        ),
        "/etc/xdg/kscreenlockerrc": "[Daemon]\nAutolock=false\n",
    },
}


def install_idle_defaults(options: Options) -> None:
    wanted = IDLE_DEFAULTS.get(options.desktop, {}) if options.leave_idle_to_windows else {}
    for files in IDLE_DEFAULTS.values():
        for name, content in files.items():
            path = Path(name)
            if path.exists() and MARKER not in path.read_text(errors="replace"):
                if name in wanted:
                    print(f"warning: keeping your {path}", file=sys.stderr)
            elif name in wanted:
                write_root(path, f"# {MARKER}.\n{content}")
            elif path.exists():
                sudo("rm", "-f", path)
    if shutil.which("glib-compile-schemas"):
        sudo("glib-compile-schemas", "/usr/share/glib-2.0/schemas")


def install_bluetooth(options: Options) -> None:
    unit = "/etc/systemd/system/weaselway-bluetooth.service"
    if not options.bluetooth:
        if Path(unit).exists():
            sudo("systemctl", "disable", "weaselway-bluetooth.service")
        return

    step("Installing the Bluetooth modules")
    sudo("rm", "-rf", PREFIX / "bluetooth")
    if not ARM64:
        sudo("mkdir", "-p", PREFIX / "bluetooth")
        sudo("tar", "-C", PREFIX / "bluetooth", "-xzf", BUILD / "bluetooth.tar.gz")
    install_file(REPO / "distro" / "bluetooth-modules.sh", PREFIX / "libexec" / "bluetooth-modules.sh", 0o755)
    install_file(REPO / "distro" / "load-firmware.sh", PREFIX / "libexec" / "load-firmware.sh", 0o755)
    # Before anything loads the stock bluetooth.ko, which can't be swapped out
    # once in use: before udev sees a usbip-attached adapter and before bluetoothd.
    write_root(
        unit,
        "[Unit]\n"
        "Description=Load Bluetooth modules with rfkill support\n"
        "Documentation=https://github.com/weaselway/weaselway\n"
        "DefaultDependencies=no\n"
        "Before=sysinit.target systemd-udev-trigger.service bluetooth.service\n\n"
        "[Service]\n"
        "Type=oneshot\n"
        "RemainAfterExit=yes\n"
        f"ExecStart={PREFIX}/libexec/bluetooth-modules.sh\n\n"
        "[Install]\n"
        "WantedBy=sysinit.target\n",
    )
    # The kernel asks udev for firmware, see bluetooth-modules.sh.
    write_root(
        "/etc/udev/rules.d/70-weaselway-firmware.rules",
        f'SUBSYSTEM=="firmware", ACTION=="add", RUN+="{PREFIX}/libexec/load-firmware.sh"\n',
    )
    sudo("systemctl", "daemon-reload")
    sudo("systemctl", "enable", "weaselway-bluetooth.service", "bluetooth.service")


USBIP_UNIT: Final = "weaselway-usbipd-auto-attach.service"


def install_usbip(options: Options) -> None:
    devices = options.usbip_devices
    unit = Path("/etc/systemd/system") / USBIP_UNIT
    if devices is None:
        return
    if not devices:
        if unit.exists():
            sudo("systemctl", "disable", USBIP_UNIT)
        return

    step(f"Keeping {', '.join(devices)} attached with usbipd")
    script = PREFIX / "libexec" / "usbipd-auto-attach.py"
    install_file(REPO / "libexec" / "usbipd-auto-attach.py", script)
    # shortcut: expects usbipd.exe under /mnt/c, the script's default; read the
    # automount root from /etc/wsl.conf when a user has changed it.
    write_root(
        unit,
        "[Unit]\n"
        "Description=Attach USB devices from Windows with usbipd\n"
        "Documentation=https://github.com/weaselway/weaselway\n"
        # weaselway-prep loads vhci_hcd.
        "After=weaselway-prep.service\n\n"
        "[Service]\n"
        f"ExecStart=/usr/bin/python3 {script} --hardware-ids {','.join(devices)}\n"
        "Restart=always\n"
        "RestartSec=5\n\n"
        "[Install]\n"
        "WantedBy=multi-user.target\n",
    )
    sudo("systemctl", "daemon-reload")
    sudo("systemctl", "enable", USBIP_UNIT)


def download_releases(options: Options) -> None:
    # First, so that an unsupported kernel fails before anything is installed.
    kernel = options.kernel
    if options.venus:
        step(f"Downloading wulkan {WULKAN_VERSION} for {kernel}")
        base = f"https://github.com/weaselway/wulkand/releases/download/{WULKAN_VERSION}"
        download(
            f"{base}/wulkan-{ASSET_ARCH}-{kernel}.tar.gz",
            BUILD / "wulkan.tar.gz",
            f"wulkan {WULKAN_VERSION} has no module for the kernel {kernel}",
        )
        for program in ("wulkand", "wulkan-host.exe"):
            download(f"{base}/{program}", BUILD / program, f"wulkan {WULKAN_VERSION} has no {program}")
    else:
        step(f"Downloading dxgdrm {DXGDRM_VERSION} for {kernel}")
        download(
            f"https://github.com/weaselway/dxgdrm/releases/download/{DXGDRM_VERSION}/"
            f"dxgdrm-{ASSET_ARCH}-{kernel}.tar.gz",
            BUILD / "dxgdrm.tar.gz",
            f"dxgdrm {DXGDRM_VERSION} has no module for the kernel {kernel}",
        )
    # weaselwayd builds against it for either driver.
    download(
        f"https://raw.githubusercontent.com/weaselway/dxgdrm/{DXGDRM_VERSION}/dxgdrm_drm.h",
        BUILD / "dxgdrm_drm.h",
        f"dxgdrm {DXGDRM_VERSION} has no dxgdrm_drm.h",
    )
    if options.bluetooth and not ARM64:
        download(
            BLUETOOTH_URL.format(kernel=kernel),
            BUILD / "bluetooth.tar.gz",
            f"the latest weaselway release has no Bluetooth modules for the kernel {kernel}",
        )


def check_system(ci: bool) -> None:
    if os.getuid() == 0:
        die("run this as your user, not as root; it uses sudo where needed")
    if not ci and not os.environ.get("WSL_DISTRO_NAME"):
        die("this is not a WSL distro")
    if MACHINE not in ("x86_64", "aarch64"):
        die(f"{MACHINE} is not supported, only x86_64 and aarch64")
    if not Path("/run/systemd/system").is_dir():
        die("systemd is not running; set systemd=true under [boot] in /etc/wsl.conf and run wsl --shutdown")
    if not shutil.which("sudo"):
        die("sudo is not installed")


def install(options: Options, distro: Distro) -> None:
    if options.desktop not in distro.desktop_packages:
        die(f"{distro.name} has no {options.desktop.value} packages")
    if options.venus and ARM64:
        die("--venus works on x86_64 only")
    BUILD.mkdir(parents=True, exist_ok=True)
    download_releases(options)

    # The rebuilds start from the distro's current versions.
    distro.release_holds()
    remove_old_mesa()
    step(f"Installing packages from {distro.name}")
    distro.install_packages(options)
    rebuilt: list[str] = []
    for package in distro.patched_packages(options):
        step(f"Building {package} with weaselway's changes")
        rebuilt += distro.build_patched(package, options)
    step(f"Holding {' '.join(rebuilt)}")
    distro.hold(rebuilt)

    link_libedit()
    if options.flatpak:
        install_flatpak_extensions(options)
    install_weaselwayd()
    install_releases(options)
    install_configuration(options)
    install_idle_defaults(options)
    install_bluetooth(options)
    install_usbip(options)

    print(
        "\nDone. Restart WSL so that the module, the groups and the environment take\n"
        "effect, in PowerShell:\n\n"
        "    wsl --shutdown\n\n"
        "Then start the distro again from the Windows desktop (not over SSH) and run:\n\n"
        f"    ww-start-session          # {options.desktop.session} is the default session\n"
        "    ww-start-viewer"
        + ("           # /sdl-draw-cursor puts cursors in the right place" if options.desktop is Desktop.NIRI else "")
    )


def main(argv: Sequence[str]) -> int:
    parser = make_parser()
    args = parser.parse_args(argv)
    try:
        if args.flatpak_only:
            build_flatpak_tarball(args.flatpak_only, args.jobs, args.quick_build, args.venus)
            return 0
        check_system(ci=bool(args.ci_kernel))
        distro = detect_distro()
        install(complete_options(parser, args), distro)
    except InstallError as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    except subprocess.CalledProcessError as error:
        print(f"error: {shlex.join(error.cmd)} failed with exit status {error.returncode}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        return 130
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
