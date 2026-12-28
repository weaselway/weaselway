#!/usr/bin/env bash

# copy-to-windows.sh <program> <directory>: copies the directory of a Windows
# program in /nix/store to a Windows directory (/mnt/c/some/dir), and prints
# the path of the program there. Each build gets a subdirectory, named after
# its store hash, so a copy that is there is never replaced.

set -eu -o pipefail

PROGRAM="$1"
BUILD="${PROGRAM#/nix/store/}"
if [ "${BUILD}" = "${PROGRAM}" ]; then
    echo "error: can only copy a program in /nix/store to $2, not ${PROGRAM}" >&2
    exit 1
fi

TARGET="$2/${BUILD%%-*}"
if [ ! -e "${TARGET}" ]; then
    # Copy next to it and rename, so a copy cut short is never used.
    mkdir -p "$2"
    TMP="$(mktemp -d "${TARGET}.XXXXXX")"
    trap 'rm -rf "${TMP}"' EXIT
    cp -r "${PROGRAM%/*}"/. "${TMP}"
    # Store files are read-only, which Windows turns into the read-only
    # attribute; old builds should be easy to delete.
    chmod -R u+w "${TMP}"
    # Another start may have won the race; then use its copy.
    mv -T "${TMP}" "${TARGET}" || [ -e "${TARGET}" ]
fi
echo "${TARGET}/${PROGRAM##*/}"
