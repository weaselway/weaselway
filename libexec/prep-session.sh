#!/usr/bin/env bash

# Root-side preparation for the session, run once per boot out of
# weaselway-prep.service.

set -xeuo pipefail

# dxgdrm provides the render node d3d12 clients need and the KMS node the
# compositor drives; nothing loads it at boot. It lives in the Nix store, not in
# WSL's /lib/modules overlay, so modprobe gets that as its root. On kernels
# built without DRM core the package brings it along as modules, and its
# modules.dep loads them first. The path carries the kernel release, so after
# a WSL kernel update the module is simply missing. Not fatal here:
# ww-start-session.sh refuses to start without the KMS node.
#
# /proc/modules rather than `lsmod | grep`, which trips pipefail.
: "${DXGDRM_ROOT:?set by weaselway-prep.service}"

if ! grep -q '^dxgdrm ' /proc/modules; then
    if [ -e "${DXGDRM_ROOT}/lib/modules/$(uname -r)/extra/dxgdrm.ko" ]; then
        modprobe -d "${DXGDRM_ROOT}" dxgdrm
        udevadm trigger --subsystem-match=drm
        udevadm settle
    else
        echo "error: no dxgdrm.ko for $(uname -r) in ${DXGDRM_ROOT} -- the dxgdrm flake has no module for this WSL kernel yet" >&2
    fi
fi

# The Flatpak GL extension distro/install.py builds runs Mesa in sandboxes that
# have neither /dev/dxg nor /usr/lib/wsl. The dri device permission brings
# /dev/dri, so a copy of the dxg node goes there, and WSL's libraries and
# driver store are bound into the extension's wsl/ directory, where Mesa looks
# for them. Here, in systemd's mount namespace: binds made from a wsl.exe
# shell are not seen by the user manager that starts the apps.
# Not fatal: only Flatpak apps lose the GPU.
for WSL_DIR in /var/lib/flatpak/extension/org.freedesktop.Platform.GL.host/*/*/wsl; do
    [ -d "${WSL_DIR}" ] || continue
    if [ ! -e /dev/dri/dxg ]; then
        mkdir -p /dev/dri
        # shellcheck disable=SC2046 # the major and the minor number
        mknod -m 0666 /dev/dri/dxg c $(tr : ' ' < /sys/class/misc/dxg/dev) ||
            echo "warning: creating /dev/dri/dxg failed" >&2
    fi
    for DIR in lib drivers; do
        mountpoint -q "${WSL_DIR}/${DIR}" ||
            mount --bind -o ro "/usr/lib/wsl/${DIR}" "${WSL_DIR}/${DIR}" ||
            echo "warning: binding /usr/lib/wsl/${DIR} into ${WSL_DIR} failed" >&2
    done
done

# weaselwayd creates the input devices through uinput and the compositor reads
# them as evdev. vhci_hcd is the USB/IP client usbipd-win attaches devices
# through; usbipd runs modprobe itself, but NixOS has none on root's PATH.
# All are modules in WSL's /lib/modules that nothing else loads, except evdev
# on arm64: those kernels lack it, and the dxgdrm package brings it.
# Not fatal: without evdev and uinput the session just has no input.
for MODULE in evdev uinput vhci_hcd; do
    modprobe "${MODULE}" || modprobe -d "${DXGDRM_ROOT}" "${MODULE}" ||
        echo "warning: loading ${MODULE} failed" >&2
done

# WSL's kernel boots with voluntary preemption. Full preemption lets the
# frame and audio threads interrupt long kernel paths. Not fatal: the knob is
# in debugfs, which a kernel may lack.
PREEMPT=/sys/kernel/debug/sched/preempt
if [ -w "${PREEMPT}" ]; then
    echo full > "${PREEMPT}" || echo "warning: setting preemption to full failed" >&2
else
    echo "warning: no ${PREEMPT} -- preemption stays at the kernel default" >&2
fi

# Take /tmp/.X11-unix back from WSL, so the compositor can create its X socket
# there. WSL's wslg.service bind-mounts /mnt/wslg/.X11-unix over it read-only,
# and X-mount.mkdir creates the mountpoint as root, mode 0755 -- so umount
# alone leaves a directory the user cannot write to. Hence rm -rf and a fresh
# 1777 directory. The unit is ordered After=wslg.service, so WSL has had its
# turn by now.
if [ -L /tmp/.X11-unix ]; then
    rm -f /tmp/.X11-unix
fi

# Mounts can be stacked, and each umount pops one. Bounded so a mount that
# will not go away fails the check below instead of spinning.
for _ in 1 2 3 4 5; do
    mountpoint -q /tmp/.X11-unix || break
    umount /tmp/.X11-unix || break
done

rm -rf /tmp/.X11-unix
mkdir -m 1777 /tmp/.X11-unix

# Verify the takeover, because the failure is otherwise silent until X11
# applications do not start. Not a `touch` probe: root can write into a
# root-owned 0755 directory. Not `mountpoint`: tmp.mount covers /tmp after
# wslg.service mounted onto the old one, and the shadowed bind is still listed
# in mountinfo. Same device as /tmp means nothing is mounted over it.
if [ "$(stat -c %d /tmp/.X11-unix)" != "$(stat -c %d /tmp)" ]; then
    echo "error: something is still mounted over /tmp/.X11-unix" >&2
    exit 1
fi

MODE="$(stat -c %a /tmp/.X11-unix)"
if [ "${MODE}" != "1777" ]; then
    echo "error: /tmp/.X11-unix has mode ${MODE}, expected 1777" >&2
    exit 1
fi

# The share gfxredir allocates its buffers on. WSL exposes it as the virtiofs
# tag "wslg" only when GUI apps are on, which they are unless .wslconfig says
# guiApplications=false. Fatal: without it weaselwayd has nowhere to put the
# frames.
#
# The first wsl.exe of the other elevation (a desktop shortcut after an admin
# terminal, or the reverse) makes WSL unmount every virtiofs mount it finds and
# ask the host to remount it as a drive; for this share that times out after
# 30 seconds and leaves it unmounted. WSL leaves mounts below its own
# virtiofs-mounts directory alone (2.9 and later), and a private mount does not
# lose its copy in systemd's namespace when WSL unmounts it in a new one
# (earlier versions). weaselwayd's default (--shm) is a link to it.
SHARED_MEMORY_MOUNT_POINT=/run/wsl/virtiofs-mounts/weaselway-wslg
SHARED_MEMORY_LINK=/mnt/wslg-shared-memory

if ! mountpoint -q "${SHARED_MEMORY_MOUNT_POINT}"; then
    mkdir -p "${SHARED_MEMORY_MOUNT_POINT}"
    if ! mount -t virtiofs -o dax wslg "${SHARED_MEMORY_MOUNT_POINT}"; then
        echo "error: cannot mount the WSLg shared-memory share -- is guiApplications=false set in .wslconfig? Remove it and run wsl --shutdown." >&2
        exit 1
    fi
    mount --make-private "${SHARED_MEMORY_MOUNT_POINT}"
    chmod 0777 "${SHARED_MEMORY_MOUNT_POINT}"
fi

# Where earlier versions mounted it: an empty directory now.
if [ -d "${SHARED_MEMORY_LINK}" ] && [ ! -L "${SHARED_MEMORY_LINK}" ]; then
    umount "${SHARED_MEMORY_LINK}" 2>/dev/null || true
    rmdir "${SHARED_MEMORY_LINK}"
fi
ln -sfnT "${SHARED_MEMORY_MOUNT_POINT}" "${SHARED_MEMORY_LINK}"

# Trigger DRM uevents again now that preparation is done. The trigger after
# modprobe above can come before udevd has settled on the new nodes (the
# first boot after installing left them with kernel-default permissions,
# and weaselwayd then cannot open the render node). Unconditional, so it
# also covers the module having been loaded (and the trigger skipped)
# before this script ran.
udevadm trigger --action=change --subsystem-match=drm ||
    echo "warning: triggering DRM uevents failed" >&2
udevadm settle || echo "warning: waiting for udev failed" >&2
