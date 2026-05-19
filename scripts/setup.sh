#!/usr/bin/env bash
# One-time setup for the rme project.
# Installs build dependencies, the udev rule, and enables usbmon for the
# current user. After this runs successfully, all subsequent iteration
# (build, run ff-* tools, read URB traces) is sudoless.
#
# SPDX-License-Identifier: GPL-2.0-or-later
set -euo pipefail

REPO="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
USER_NAME="${SUDO_USER:-${USER:-$(id -un)}}"

DEPS=(
	libusb1-devel
	alsa-lib-devel
	pipewire-devel
	gcc
	make
	pkgconf-pkg-config
	git
	usbutils
	p7zip
	p7zip-plugins
)

main() {
	if [[ $EUID -ne 0 ]]; then
		echo "Re-running with sudo (will prompt for fingerprint/password once)..."
		exec sudo --preserve-env=USER bash "$0" "$@"
	fi

	echo "==> installing packages: ${DEPS[*]}"
	dnf install -y "${DEPS[@]}"

	echo "==> installing udev rule"
	install -m 0644 "$REPO/udev/70-rme-ucx2.rules" /etc/udev/rules.d/70-rme-ucx2.rules
	udevadm control --reload-rules
	# Re-process the currently-plugged device so the new rule's MODE/uaccess
	# tag apply without requiring a physical replug.
	udevadm trigger --action=change --subsystem-match=usb --attr-match=idVendor=2a39

	echo "==> enabling usbmon and granting $USER_NAME read access"
	modprobe usbmon
	# usbmon is in debugfs; needs the debugfs mount, normally present on Fedora.
	if [[ -d /sys/kernel/debug/usb/usbmon ]]; then
		setfacl -m "u:$USER_NAME:r" /sys/kernel/debug/usb/usbmon/* || {
			echo "warning: setfacl failed; you may need to mount debugfs:"
			echo "  mount -t debugfs none /sys/kernel/debug"
		}
		# Make this survive reboots — add a one-shot systemd unit that
		# reapplies the ACL after debugfs is mounted.
		cat > /etc/systemd/system/usbmon-acl.service <<UNIT
[Unit]
Description=Grant $USER_NAME read access to usbmon
After=sys-kernel-debug.mount
Requires=sys-kernel-debug.mount

[Service]
Type=oneshot
ExecStart=/sbin/modprobe usbmon
ExecStart=/usr/bin/setfacl -m u:$USER_NAME:r /sys/kernel/debug/usb/usbmon/0u /sys/kernel/debug/usb/usbmon/1u /sys/kernel/debug/usb/usbmon/2u /sys/kernel/debug/usb/usbmon/3u /sys/kernel/debug/usb/usbmon/4u
RemainAfterExit=yes

[Install]
WantedBy=multi-user.target
UNIT
		systemctl daemon-reload
		systemctl enable --now usbmon-acl.service || true
	else
		echo "warning: /sys/kernel/debug/usb/usbmon not found — debugfs not mounted?"
	fi

	echo
	echo "==> done. Test as your normal user:"
	echo "    cd $REPO && make && ./tools/ff-info/ff-info"
}

main "$@"
