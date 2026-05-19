#!/usr/bin/env bash
# Disable all output-side DSP (EQ / dynamics / autolevel) on Analog 1+2,
# plus global reverb and echo, then play the given file.
#
# Output channel param register layout (per oscmix device_ffucxii.c):
#   reg = ((20 + out_idx) << 6) | param_offset
# For Analog 1: idx=20 → base reg = 0x500
# For Analog 2: idx=21 → base reg = 0x540
# Param offsets: 0x0C lowcut, 0x0F EQ, 0x1B dynamics, 0x23 autolevel.
#
# SPDX-License-Identifier: GPL-2.0-or-later
set -e
cd "$(dirname "$(readlink -f "$0")")/.."

write() {
    ./tools/ff-ctl/ff-ctl write "$1" "$2" 2>&1 | tail -1
}

echo "==> disabling DSP on outputs 0+1 and global FX..."
write 0x3000 0    # global REVERB enable
write 0x3014 0    # global ECHO enable
# Output 0 (Analog 1)
write 0x050C 0    # LOWCUT
write 0x050F 0    # EQ enable
write 0x051B 0    # DYNAMICS enable
write 0x0523 0    # AUTOLEVEL enable
# Output 1 (Analog 2)
write 0x054C 0    # LOWCUT
write 0x054F 0    # EQ enable
write 0x055B 0    # DYNAMICS enable
write 0x0563 0    # AUTOLEVEL enable

echo
echo "==> playing $1 ..."
./tools/ff-play/ff-play -i "$1" -d -10
