#!/usr/bin/env bash

# Turn off Windows' own three- and four-finger touchpad swipes and taps for the
# current Windows user. Undo in Settings > Bluetooth & devices > Touchpad.
#
# Usage: ww-disable-touchpad-gestures.sh

set -eu -o pipefail

POWERSHELL=/mnt/c/Windows/System32/WindowsPowerShell/v1.0/powershell.exe
if [ ! -x "${POWERSHELL}" ]; then
    POWERSHELL="$(command -v powershell.exe || true)"
fi
if [ -z "${POWERSHELL}" ]; then
    echo "error: cannot find powershell.exe" >&2
    exit 1
fi

cat <<'EOF'
This turns off Windows' three- and four-finger touchpad swipes and taps for
your Windows user, the same as setting them to "Nothing" in Settings >
Bluetooth & devices > Touchpad. Windows Explorer restarts to apply it, so the
taskbar and open File Explorer windows close for a moment.
EOF
read -r -p "Continue? [y/N] " answer
case "${answer}" in
    [yY] | [yY][eE][sS]) ;;
    *)
        echo "Nothing changed."
        exit 1
        ;;
esac

# Write-Output, and no progress: other streams reach a non-console caller as XML.
SCRIPT=$(
    cat <<'EOF'
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$key = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\PrecisionTouchPad'
if (-not (Test-Path $key)) { New-Item -Path $key | Out-Null }
foreach ($name in 'ThreeFingerSlideEnabled', 'FourFingerSlideEnabled', 'ThreeFingerTapEnabled', 'FourFingerTapEnabled') {
    $old = (Get-ItemProperty -Path $key -Name $name -ErrorAction SilentlyContinue).$name
    Set-ItemProperty -Path $key -Name $name -Value 0 -Type DWord
    Write-Output "${name}: $old -> 0"
}
# Explorer reads these only at start; Windows starts it again by itself.
Get-Process -Name explorer -ErrorAction SilentlyContinue | Stop-Process -Force
# A missing Explorer (no desktop session) is no error; real errors stopped above.
exit 0
EOF
)

# From a Windows directory: powershell.exe warns about a UNC working directory.
cd /mnt/c
"${POWERSHELL}" -NoProfile -NonInteractive -Command "${SCRIPT}" | tr -d '\r'
