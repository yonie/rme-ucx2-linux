#!/usr/bin/env bash
# Install the RME UCX II SPA plugin into PipeWire.
# Reads sudo password once via fingerprint/pam, installs the .so and the
# config snippet, then restarts pipewire (user session). Run from project
# root.
#
# Uninstall:
#   sudo rm -rf /usr/lib64/spa-0.2/rme-ucx2 /etc/pipewire/pipewire.conf.d/99-rme-ucx2.conf
#   systemctl --user restart pipewire
#
# SPDX-License-Identifier: MIT
set -euo pipefail

REPO="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"

[[ -f "$REPO/spa/rme-ucx2/libspa-rme-ucx2.so" ]] \
    || { echo "build the plugin first: make spa"; exit 1; }

# Detect lib dir
if [[ -d /usr/lib64/spa-0.2 ]]; then LIBDIR=/usr/lib64/spa-0.2
elif [[ -d /usr/lib/spa-0.2 ]];  then LIBDIR=/usr/lib/spa-0.2
else echo "can't find /usr/lib*/spa-0.2 — is PipeWire installed?"; exit 1
fi

main() {
    if [[ $EUID -ne 0 ]]; then
        echo "installing requires sudo; will prompt once"
        exec sudo --preserve-env=USER --preserve-env=HOME bash "$0" "$@"
    fi

    echo "==> install plugin"
    install -d "$LIBDIR/rme-ucx2"
    install -m 0644 "$REPO/spa/rme-ucx2/libspa-rme-ucx2.so" "$LIBDIR/rme-ucx2/"

    echo "==> install PipeWire config snippet"
    install -d /etc/pipewire/pipewire.conf.d
    install -m 0644 "$REPO/spa/rme-ucx2/config/99-rme-ucx2.conf" \
        /etc/pipewire/pipewire.conf.d/

    echo "==> done. restart pipewire as your user:"
    echo "    systemctl --user restart pipewire wireplumber"
}

main "$@"
