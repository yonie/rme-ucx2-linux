#!/usr/bin/env bash
# A/B test format options for playback quality.
# Each pass plays the first ~6 seconds of an MP3 with different settings.
# Listen and tell which sounds cleanest.

set -u
cd "$(dirname "$(readlink -f "$0")")/.."

FILE="${1:-/home/ronald/.local/share/nicotine/downloads/2007 In Rainbows Disk 2 EP/02 Down Is the New Up.mp3}"
DB="${2:--15}"
SECS=6

run() {
    local label="$1"; shift
    echo
    echo "=========================="
    echo "  $label"
    echo "=========================="
    sleep 0.3
    timeout $SECS ./tools/ff-play/ff-play -i "$FILE" -d "$DB" -r 44100 "$@" 2>&1 | grep -E "^(init:|tone:|music:|loaded)" | head -3
    sleep 1
}

run "1: block + leading hdr (current default)"   -l block    --fmt 24x12
run "2: block + trailing hdr"                    -l block    --fmt 24x12 --trailing-hdr
run "3: standard + leading hdr"                  -l standard --fmt 24x12
run "4: standard + trailing hdr"                 -l standard --fmt 24x12 --trailing-hdr

echo
echo "Done. Which sounded cleanest? 1, 2, 3, or 4?"
