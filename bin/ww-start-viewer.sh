#!/usr/bin/env bash

# Show the session on Windows. weaselwayd binds the vsock port, and this is
# the FreeRDP client on the Windows side that displays what it serves. It can
# be started before ww-start-session.sh: the window stays empty until a
# compositor is up.

set -eu -o pipefail

# The NixOS image ships the client in the store and points this at it.
# distro/install.py puts it in /opt/weaselway/viewer instead; login shells
# get WEASELWAY_VIEWER from /etc/profile.d, other callers (a bare
# `ww-start-viewer` from a script or service) do not, so look there too.
if [ -z "${WEASELWAY_VIEWER:-}" ] && [ -x /opt/weaselway/viewer/sdl-freerdp.exe ]; then
    WEASELWAY_VIEWER=/opt/weaselway/viewer/sdl-freerdp.exe
fi
VIEWER="${WEASELWAY_VIEWER:-/mnt/c/Weaselway/sdl-freerdp.exe}"

# WEASELWAY_VIEWER_COPY_TO=/mnt/c/some/dir runs a copy from a Windows directory
# instead, one subdirectory per viewer build, named after its store hash.
# A copy that is there is never replaced: the hash changes with the build.
if [ -n "${WEASELWAY_VIEWER_COPY_TO:-}" ]; then
    BUILD="${VIEWER#/nix/store/}"
    if [ "${BUILD}" = "${VIEWER}" ]; then
        echo "error: WEASELWAY_VIEWER_COPY_TO needs a viewer in /nix/store, not ${VIEWER}" >&2
        exit 1
    fi
    TARGET="${WEASELWAY_VIEWER_COPY_TO}/${BUILD%%-*}"
    if [ ! -e "${TARGET}" ]; then
        # Copy next to it and rename, so a copy cut short is never used.
        mkdir -p "${WEASELWAY_VIEWER_COPY_TO}"
        TMP="$(mktemp -d "${TARGET}.XXXXXX")"
        cp -r "${VIEWER%/*}"/. "${TMP}"
        # Store files are read-only, which Windows turns into the read-only
        # attribute; old builds should be easy to delete.
        chmod -R u+w "${TMP}"
        # Another start may have won the race; then use its copy.
        mv -T "${TMP}" "${TARGET}" 2> /dev/null || rm -rf "${TMP}"
    fi
    VIEWER="${TARGET}/${VIEWER##*/}"
fi

# The port weaselwayd listens on: environment.d gives it to the user manager,
# which is what weaselwayd's unit inherits.
PORT="$(systemctl --user show-environment | sed -n 's/^WEASELWAY_VSOCK_PORT=//p')"
if [ -z "${PORT}" ]; then
    echo "error: WEASELWAY_VSOCK_PORT is not in the user manager's environment -- is environment.d/10-weaselway.conf installed?" >&2
    exit 1
fi

# The Hyper-V VM the client connects to. wslinfo is WSL's own /init under
# another name; NixOS-WSL does not link it into /bin, so fall back to calling
# /init by that name directly.
if command -v wslinfo > /dev/null; then
    VM_ID="$(wslinfo --vm-id -n)"
else
    VM_ID="$(exec -a wslinfo /init --vm-id -n)"
fi

# The NT object directory behind the "wslg" shared-memory share, which the
# client maps to read the frames weaselwayd writes there. WSL names it after the VM
# (GuestDeviceManager::CreateSectionObjectRoot in microsoft/WSL). Named objects
# are case-sensitive, and the ID's case depends on the WSL release: upper case
# up to 3.0, lower case from 3.1 on. The probe below picks the one that exists.
SHARED_MEMORY_PATH="WSL\\${VM_ID^^}\\wslg"

# That directory exists only in the Windows logon session that started the VM.
# Started from another one (SSH, Remote Desktop, a scheduled task) the client
# cannot map the frames and its window stays white, so say so instead, in a
# message box as well: the shortcut's console is minimized. Opening the
# directory as a section fails with "invalid handle" if it is there and "not
# found" if it is not; the probe prints the first name that is there, and
# exits with status 3 if neither is. Not in session 0, where nobody would see
# the box to close it.
POWERSHELL=/mnt/c/Windows/System32/WindowsPowerShell/v1.0/powershell.exe
MESSAGE="This Windows session cannot see the shared memory of the WSL VM: WSL was started from another Windows session (SSH, Remote Desktop, a scheduled task). Run wsl --shutdown, then start the distro again from this desktop."
if [ -x "${POWERSHELL}" ]; then
    STATUS=0
    FOUND="$(cd /mnt/c && "${POWERSHELL}" -NoProfile -NonInteractive -Command "
        foreach (\$name in 'WSL\\${VM_ID^^}\\wslg', 'WSL\\${VM_ID,,}\\wslg') {
            try { [IO.MemoryMappedFiles.MemoryMappedFile]::OpenExisting(\$name) | Out-Null }
            catch [IO.DirectoryNotFoundException] { continue }
            catch {}
            \$name
            exit 0
        }
        if ([Diagnostics.Process]::GetCurrentProcess().SessionId -ne 0) {
            (New-Object -ComObject WScript.Shell).Popup('${MESSAGE}', 0, 'Weaselway', 16) | Out-Null
        }
        exit 3" < /dev/null 2> /dev/null | tr -d '\r')" || STATUS=$?
    if [ "${STATUS}" = 3 ]; then
        echo "error: ${MESSAGE}" >&2
        exit 1
    fi
    SHARED_MEMORY_PATH="${FOUND:-${SHARED_MEMORY_PATH}}"
fi

COMMAND=(
    "${VIEWER}" /u:dummy /d:dummy /p:dummy
    /v:vsock://"${VM_ID}":"${PORT}"
    /wslgsharedmemorypath:"${SHARED_MEMORY_PATH}"
    /sec:rdp
    /dynamic-resolution
    /w:1280
    /log-level:warn
    /multitouch
    /sdl-touchpad-gestures
    /audio-mode:redirect
    /microphone
    # SDL keeps the monitor on otherwise, even while Windows is locked.
    /sdl-allow-screensaver
    "$@"
)

# DEBUG=1 runs the viewer in the foreground, with its log on the terminal.
# Through a pipe: on a terminal that wsl.exe opened, WSL hands the viewer the
# Windows console, which a GUI program does not write to.
if [ "${DEBUG:-}" = 1 ]; then
    "${COMMAND[@]}" 2>&1 | cat
    exit
fi

# Otherwise it runs on in the background, in a session of its own so that
# closing the terminal does not end it, with its log in a file.
LOG="${XDG_RUNTIME_DIR:-/tmp}/weaselway-viewer.log"
setsid "${COMMAND[@]}" > "${LOG}" 2>&1 < /dev/null &
VIEWER_PID=$!
disown

# A viewer that cannot connect or map the shared memory exits right away.
sleep 2
if ! kill -0 "${VIEWER_PID}" 2> /dev/null; then
    echo "error: the viewer exited; its log ($LOG):" >&2
    cat "${LOG}" >&2
    exit 1
fi

echo "The viewer is running. Its log: ${LOG}"
echo "To see the log on the terminal instead: DEBUG=1 ww-start-viewer"
