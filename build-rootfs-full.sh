#!/usr/bin/env bash
# Build a minimal Ubuntu root filesystem with debootstrap, for the
# automated test suite (as opposed to rootfs/, the busybox-static
# rootfs used for manual smoke testing).
#
# Usage:
#   sudo ./build-rootfs-full.sh [--force] [SUITE]
#
#   --force   remove and rebuild an existing rootfs-full/
#   SUITE     Ubuntu codename to bootstrap (default: this host's own
#             codename, e.g. jammy, noble)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TARGET_DIR="$SCRIPT_DIR/rootfs-full"
ARCH="amd64"

FORCE=0
if [[ "${1:-}" == "--force" ]]; then
	FORCE=1
	shift
fi

SUITE="${1:-$(. /etc/os-release 2>/dev/null && echo "$VERSION_CODENAME")}"
if [[ -z "$SUITE" ]]; then
	SUITE="jammy"
fi

if [[ $EUID -ne 0 ]]; then
	echo "error: must be run as root (debootstrap needs to create device nodes)." >&2
	echo "       try: sudo $0 ${*:-}" >&2
	exit 1
fi

if ! command -v debootstrap >/dev/null 2>&1; then
	echo "error: debootstrap not found. Install it with: sudo apt install debootstrap" >&2
	exit 1
fi

if [[ -d "$TARGET_DIR" && -n "$(ls -A "$TARGET_DIR" 2>/dev/null)" ]]; then
	if [[ "$FORCE" -eq 1 ]]; then
		echo "=> removing existing $TARGET_DIR..."
		rm -rf "$TARGET_DIR"
	else
		echo "error: $TARGET_DIR already exists and is non-empty." >&2
		echo "       re-run with --force to wipe and rebuild it." >&2
		exit 1
	fi
fi

mkdir -p "$TARGET_DIR"

echo "=> debootstrap --variant=minbase --arch=$ARCH $SUITE $TARGET_DIR"
debootstrap --variant=minbase --arch="$ARCH" "$SUITE" "$TARGET_DIR"

echo "=> done. Rootfs is at $TARGET_DIR"
echo "=> try: sudo $SCRIPT_DIR/contained -m $TARGET_DIR -u 0 -c /bin/bash"
