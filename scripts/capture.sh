#!/usr/bin/env bash
# Capture USB traffic to/from the RME UCX II via usbmon for a short
# window and save the result to captures/<name>.log.
#
# Usage:  scripts/capture.sh <name> [seconds]
#
# SPDX-License-Identifier: GPL-2.0-or-later
set -euo pipefail

NAME="${1:?usage: $0 <name> [seconds]}"
SECS="${2:-2}"
REPO="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"

# Find the bus number where the UCX II lives right now.
LINE="$(lsusb | awk '/2a39:3f82/ {print; exit}')"
[[ -n "$LINE" ]] || { echo "UCX II not found via lsusb"; exit 1; }
BUS_DEC="$(awk '{print $2}' <<<"$LINE")"     # e.g. "003"
BUS="$((10#$BUS_DEC))"

OUT="$REPO/captures/${NAME}.log"
MON="/sys/kernel/debug/usb/usbmon/${BUS}u"
[[ -r "$MON" ]] || { echo "cannot read $MON (run scripts/setup.sh first)"; exit 1; }

echo "==> capturing $SECS s from $MON to $OUT"
timeout "${SECS}s" cat "$MON" > "$OUT" || true
echo "==> $(wc -l < "$OUT") lines written"
