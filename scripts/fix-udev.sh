#!/usr/bin/env bash
# Reinstall the udev rule (fixed: no plugdev group, ATTR not ATTRS) and
# re-trigger the already-plugged UCX II so the ACL applies without a
# physical replug.
#
# SPDX-License-Identifier: GPL-2.0-or-later
set -euo pipefail

REPO="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"

if [[ $EUID -ne 0 ]]; then
	exec sudo bash "$0" "$@"
fi

install -m 0644 "$REPO/udev/70-rme-ucx2.rules" /etc/udev/rules.d/70-rme-ucx2.rules
udevadm control --reload-rules
udevadm trigger --action=change --subsystem-match=usb --attr-match=idVendor=2a39

DEVNODE="$(lsusb | awk '/2a39:3f82/ {bus=$2; sub(":","",$4); dev=$4; printf "/dev/bus/usb/%s/%s", bus, dev}')"
echo
echo "==> ACL on $DEVNODE:"
getfacl "$DEVNODE"
