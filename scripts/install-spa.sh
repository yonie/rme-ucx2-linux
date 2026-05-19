#!/usr/bin/env bash
# Install the RME UCX II SPA plugin into PipeWire — user-local, no sudo.
#
# Drops files entirely under $HOME:
#   ~/.local/lib/spa-0.2/rme-ucx2/libspa-rme-ucx2.so   (the plugin)
#   ~/.config/pipewire/pipewire.conf.d/99-rme-ucx2.conf (the config)
#   ~/.config/systemd/user/pipewire.service.d/spa-plugin-dir.conf
#                                                       (env var so
#                                                        PipeWire searches
#                                                        ~/.local/lib/spa-0.2/)
#
# Uninstall (also no sudo):
#   rm -rf ~/.local/lib/spa-0.2/rme-ucx2 \
#          ~/.config/pipewire/pipewire.conf.d/99-rme-ucx2.conf \
#          ~/.config/systemd/user/pipewire.service.d/spa-plugin-dir.conf
#   systemctl --user daemon-reload && systemctl --user restart pipewire wireplumber
#
# SPDX-License-Identifier: MIT
set -euo pipefail

REPO="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
SO="$REPO/spa/rme-ucx2/libspa-rme-ucx2.so"
CONF="$REPO/spa/rme-ucx2/config/99-rme-ucx2.conf"

[[ -f "$SO"   ]] || { echo "build first: make spa"; exit 1; }
[[ -f "$CONF" ]] || { echo "missing $CONF"; exit 1; }

PLUGIN_DIR="$HOME/.local/lib/spa-0.2/rme-ucx2"
PW_CONF_DIR="$HOME/.config/pipewire/pipewire.conf.d"
SD_DROPIN="$HOME/.config/systemd/user/pipewire.service.d"

mkdir -p "$PLUGIN_DIR" "$PW_CONF_DIR" "$SD_DROPIN"

echo "==> install plugin     -> $PLUGIN_DIR/"
cp -f "$SO"   "$PLUGIN_DIR/"

echo "==> install PW config  -> $PW_CONF_DIR/"
cp -f "$CONF" "$PW_CONF_DIR/"

echo "==> install systemd drop-in -> $SD_DROPIN/spa-plugin-dir.conf"
# Detect system SPA dir to keep in the search path (so all the usual
# built-in plugins still load).
if   [[ -d /usr/lib64/spa-0.2 ]]; then SYS=/usr/lib64/spa-0.2
elif [[ -d /usr/lib/spa-0.2   ]]; then SYS=/usr/lib/spa-0.2
else echo "warning: can't find system spa-0.2 dir"; SYS=""
fi
cat > "$SD_DROPIN/spa-plugin-dir.conf" <<EOF
[Service]
Environment=SPA_PLUGIN_DIR=$HOME/.local/lib/spa-0.2${SYS:+:$SYS}
EOF

echo "==> reload systemd + restart pipewire"
systemctl --user daemon-reload
systemctl --user restart pipewire wireplumber
sleep 1
echo "==> done"
