#!/usr/bin/env bash

# Install the optional VAIL service on Windows, which lets the viewer take the
# desktop's frames straight from the GPU, or copy its installer to Windows.
#
# Usage: ww-install-vail.sh [--copy DIR]
#
# Without --copy, it runs weaselway-vail.msi, the installer that comes with the
# viewer; Windows asks for administrator rights. Running it again with the
# same build offers repair and removal. With --copy, it only copies the MSI to
# DIR, a Windows directory as a path in the distro, such as
# /mnt/c/Users/me/Downloads.

set -eu -o pipefail

# The NixOS image points WEASELWAY_VAIL_MSI at the store; the other distros
# keep the MSI next to the viewer.
VIEWER="${WEASELWAY_VIEWER:-/mnt/c/Weaselway/sdl-freerdp.exe}"
MSI="${WEASELWAY_VAIL_MSI:-${VIEWER%/*}/weaselway-vail.msi}"
if [ ! -f "${MSI}" ]; then
    echo "error: ${MSI} does not exist -- the viewer may be too old to have it" >&2
    exit 1
fi

if [ $# = 2 ] && [ "$1" = --copy ]; then
    # install: store files are read-only, and the copy must be replaceable.
    install -m644 "${MSI}" "$2/weaselway-vail.msi"
    echo "Copied to $2/weaselway-vail.msi"
    exit 0
elif [ $# != 0 ]; then
    echo "usage: $0 [--copy DIR]" >&2
    exit 2
fi

if [ -z "${WSL_DISTRO_NAME:-}" ]; then
    echo "error: WSL_DISTRO_NAME is not set -- run this from a shell WSL started" >&2
    exit 1
fi

# Windows Installer cannot open a package over \\wsl.localhost, so it runs a
# copy in the Windows user's temp directory. From a Windows directory, and
# with stdin closed: cmd.exe warns about a UNC working directory, and Windows
# programs read the terminal otherwise.
cd /mnt/c
TEMP_DIR="$(wslpath -u "$(/mnt/c/Windows/System32/cmd.exe /d /c 'echo %TEMP%' < /dev/null | tr -d '\r')")"
install -m644 "${MSI}" "${TEMP_DIR}/weaselway-vail.msi"
/mnt/c/Windows/System32/msiexec.exe /i "$(wslpath -w "${TEMP_DIR}/weaselway-vail.msi")" < /dev/null
