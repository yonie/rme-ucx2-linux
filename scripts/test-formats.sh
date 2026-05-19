#!/usr/bin/env bash
# Play a short test on multiple OUT format/layout combinations so a
# listener (with monitors connected to Analog 1+2) can A/B them.
#
# Each combo plays a brief (5-second) clip from the MP3 with proper
# UC-style init + 30-channel unmute. Listener confirms which sounds
# cleanest by ear.

set -u
cd "$(dirname "$(readlink -f "$0")")/.."

FILE="${1:-/home/ronald/.local/share/nicotine/downloads/2007 In Rainbows Disk 2 EP/02 Down Is the New Up.mp3}"
DB="${2:--15}"

run() {
    local fmt="$1"; local layout="$2"; local fb="$3"
    local label="fmt=$fmt layout=$layout feedback=$fb"
    echo
    echo "=========================="
    echo "  $label"
    echo "=========================="
    sleep 0.5
    timeout 6 ./tools/ff-play/ff-play -i "$FILE" -d "$DB" -r 44100 \
        --fmt "$fmt" -l "$layout" $([ "$fb" = on ] && echo -F) \
        2>&1 | grep -E "init:|init: |IN/OUT|wall|diff="
    sleep 1
}

run 24x12 block    off
run 24x12 standard off
run 24x12 block    on
run 24x12 standard on
run 20x4  block    off
run 20x4  standard off
