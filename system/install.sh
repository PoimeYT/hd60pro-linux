#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Installs the driver so the card is set up and the driver runs from boot to
# shutdown, and its audio appears in your session when you log in. Run it as
# your normal user from the repository; it asks for sudo for the system parts.
# system/uninstall.sh removes everything.
#
# What it installs (and nothing else: no bootloader, initramfs or udev changes):
#   /usr/local/bin/hd60pro                           the driver
#   /usr/local/libexec/hd60pro-bind                  boot-time vfio-pci binding
#   /etc/systemd/system/hd60pro-bind.service         runs it at boot
#   /etc/systemd/system/hd60pro-sleep.service        releases the card around suspend
#   /etc/modprobe.d/hd60pro-vfio.conf                keeps the card out of D3hot (it locks up there)
#   /etc/modules-load.d/hd60pro.conf                 loads v4l2loopback at boot
#   /etc/modprobe.d/hd60pro.conf                     "HD60 Pro" camera on /dev/video60
#   /etc/systemd/system/hd60pro.service              the driver, from boot to shutdown, as USER
#   /etc/systemd/user/hd60pro-audio.service          its audio as a PipeWire input in USER's session
#   /usr/local/bin/hd60pro-app                       the app (when Qt 6 is installed)
#   /usr/local/share/applications/hd60pro.desktop    its menu entry
#   /usr/local/share/icons/hicolor/scalable/apps/hd60pro.svg
set -euo pipefail

if [ "$(id -u)" = 0 ]; then
	echo "Run this as your normal user, not with sudo: it needs to know whose session gets the card." >&2
	exit 1
fi
here=$(cd "$(dirname "$0")" && pwd)
repo=$(dirname "$here")
user=$(id -un)
uid=$(id -u)

echo "== Building the driver"
make -C "$repo/userspace"

have_app=0
if command -v qmake6 >/dev/null 2>&1; then
	echo "== Building the app"
	(cd "$repo/app" && qmake6 hd60pro-app.pro -o Makefile >/dev/null && make -j"$(nproc)") && have_app=1
	[ "$have_app" = 1 ] || echo "note: the app did not build; installing the driver only."
else
	echo "note: Qt 6 (qmake6) is not installed, so the app is skipped; the driver works without it."
fi

echo "== Installing system files (sudo)"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

cat > "$tmp/hd60pro-bind.service" <<UNIT
[Unit]
Description=Hand the Elgato HD60 Pro to vfio-pci for user $user
After=systemd-modules-load.service
Before=systemd-user-sessions.service

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/usr/local/libexec/hd60pro-bind $user

[Install]
WantedBy=multi-user.target
UNIT

# Suspend puts every device that has a driver into the D3hot power state, and
# this card never comes back from D3hot: the machine locks up. So before sleep
# the driver is stopped and the card released from vfio-pci (a device without a
# driver is left alone by suspend); after resume it is bound and started again.
# If the card cannot be released, the suspend is refused (RequiredBy): no
# suspend is better than a frozen machine.
cat > "$tmp/hd60pro-sleep.service" <<UNIT
[Unit]
Description=Release the Elgato HD60 Pro around suspend and hibernation
Before=sleep.target
StopWhenUnneeded=yes

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=-/usr/bin/systemctl stop hd60pro.service
ExecStart=/usr/local/libexec/hd60pro-bind --release
ExecStop=-/usr/local/libexec/hd60pro-bind $user
ExecStop=-/usr/bin/systemctl start --no-block hd60pro.service
TimeoutStartSec=30

[Install]
RequiredBy=sleep.target
UNIT

cat > "$tmp/vfio.conf" <<'UNIT'
# hd60pro-linux: keep idle vfio-pci devices (the HD60 Pro) in full power. The
# HD60 Pro never comes back from D3hot and the machine locks up waiting for it.
# hd60pro-bind refuses to bind the card unless this is in effect.
options vfio-pci disable_idle_d3=1
UNIT

cat > "$tmp/modules-load.conf" <<'UNIT'
# hd60pro-linux: loopback camera the driver feeds
v4l2loopback
UNIT

cat > "$tmp/modprobe.conf" <<'UNIT'
# hd60pro-linux: one loopback camera called "HD60 Pro" at /dev/video60
options v4l2loopback exclusive_caps=1 card_label="HD60 Pro" video_nr=60
UNIT

# The driver runs from boot to shutdown as $user, in no session: on its last
# close vfio-pci resets the card, which stops the card's firmware until the next
# restart, so the card must not be closed when someone logs out.
cat > "$tmp/hd60pro.service" <<UNIT
[Unit]
Description=Elgato HD60 Pro capture driver
After=hd60pro-bind.service systemd-modules-load.service
Wants=hd60pro-bind.service

[Service]
User=$user
# /dev/video60 belongs to the video group; there is no session to grant access.
SupplementaryGroups=video
# Skip quietly when the system is not ready for the card: IOMMU off, card not
# bound, shared IOMMU group. "hd60pro check" says why.
ExecCondition=/usr/local/bin/hd60pro check
ExecStart=/usr/local/bin/hd60pro service /dev/video60
# Status file and audio FIFO, readable only by $user.
RuntimeDirectory=hd60pro
RuntimeDirectoryMode=0700
# The driver pins about 32 MB of DMA buffers.
LimitMEMLOCK=64M
# No restarts here: the driver restarts its own worker while it keeps the card
# open. Restarting the whole service would close the card.
Restart=no
# The driver stops the card within a second of SIGTERM; never let a stop hang
# shutdown or suspend. A SIGKILL is safe too: the kernel then disables the
# card's bus mastering and resets it before its buffers go away.
TimeoutStopSec=10
# A runaway driver must not be able to starve the desktop.
MemoryMax=256M
TasksMax=32

[Install]
WantedBy=multi-user.target
UNIT

# In $user's session: the driver's audio as the input "HD60 Pro Audio". It never
# touches the card, so logging out (which stops it) changes nothing for the card.
cat > "$tmp/hd60pro-audio.service" <<'UNIT'
[Unit]
Description=Elgato HD60 Pro audio input
After=pipewire-pulse.socket pipewire-pulse.service

[Service]
ExecStart=/usr/local/bin/hd60pro audio-bridge
Restart=on-failure
RestartSec=5

[Install]
WantedBy=default.target
UNIT

if [ -e /etc/modprobe.d/hd60pro.conf ] || ! grep -rqs '^options v4l2loopback' /etc/modprobe.d; then
	loopback_opts=1
else
	loopback_opts=0
	echo "note: /etc/modprobe.d already sets v4l2loopback options; leaving them alone."
	echo "      Make sure they create a device at /dev/video60."
fi

sudo install -D -m 755 "$repo/userspace/hd60pro" /usr/local/bin/hd60pro
sudo install -D -m 755 "$here/hd60pro-bind" /usr/local/libexec/hd60pro-bind
sudo install -D -m 644 "$tmp/hd60pro-bind.service" /etc/systemd/system/hd60pro-bind.service
sudo install -D -m 644 "$tmp/hd60pro-sleep.service" /etc/systemd/system/hd60pro-sleep.service
if grep -rqs '^options vfio-pci\|^options vfio_pci' /etc/modprobe.d --exclude=hd60pro-vfio.conf; then
	echo "note: /etc/modprobe.d already sets vfio-pci options; leaving them alone."
else
	sudo install -D -m 644 "$tmp/vfio.conf" /etc/modprobe.d/hd60pro-vfio.conf
fi
sudo install -D -m 644 "$tmp/modules-load.conf" /etc/modules-load.d/hd60pro.conf
if [ "$loopback_opts" = 1 ]; then
	sudo install -D -m 644 "$tmp/modprobe.conf" /etc/modprobe.d/hd60pro.conf
fi
sudo install -D -m 644 "$tmp/hd60pro.service" /etc/systemd/system/hd60pro.service
sudo install -D -m 644 "$tmp/hd60pro-audio.service" /etc/systemd/user/hd60pro-audio.service
# An older install ran the driver in the login session: remove that.
systemctl --user disable --now hd60pro.service 2>/dev/null || true
sudo rm -f /etc/systemd/user/hd60pro.service "/etc/systemd/system/user@$uid.service.d/hd60pro-memlock.conf"
sudo rmdir "/etc/systemd/system/user@$uid.service.d" 2>/dev/null || true
if [ "$have_app" = 1 ]; then
	sudo install -D -m 755 "$repo/app/hd60pro-app" /usr/local/bin/hd60pro-app
	sudo install -D -m 644 "$repo/app/resources/hd60pro.desktop" /usr/local/share/applications/hd60pro.desktop
	sudo install -D -m 644 "$repo/app/resources/hd60pro.svg" /usr/local/share/icons/hicolor/scalable/apps/hd60pro.svg
	sudo gtk-update-icon-cache -q -t /usr/local/share/icons/hicolor 2>/dev/null || true
	sudo update-desktop-database -q /usr/local/share/applications 2>/dev/null || true
fi
sudo systemctl daemon-reload
sudo systemctl disable hd60pro-sleep.service 2>/dev/null || true	# drops a link from an older install
sudo systemctl enable hd60pro-bind.service hd60pro-sleep.service hd60pro.service

echo "== Setting up now (the same steps run at every boot)"
if ! modinfo v4l2loopback >/dev/null 2>&1; then
	echo "note: the v4l2loopback kernel module is not installed; install it (v4l2loopback-dkms) for video."
elif [ ! -d /sys/module/v4l2loopback ]; then
	sudo modprobe v4l2loopback || echo "note: could not load v4l2loopback now"
elif [ ! -e /dev/video60 ]; then
	echo "note: v4l2loopback is already loaded without /dev/video60; it appears after the next reboot."
fi
sudo systemctl restart hd60pro-bind.service ||
	echo "note: the card could not be bound yet (see the message above or: journalctl -u hd60pro-bind -b)"

systemctl --user daemon-reload
systemctl --user enable --now hd60pro-audio.service

# The driver is not (re)started here: a running one would have to close the
# card, and a card that was closed before only works again after a restart.
echo
if [ ! -e /sys/kernel/iommu_groups/0 ]; then
	echo "Installed. The IOMMU is off in this boot, so the card cannot be used yet."
	echo "After a reboot with intel_iommu=on iommu=pt everything starts by itself."
else
	echo "Installed. Restart the PC: from then on the driver runs from boot to shutdown"
	echo "and its audio appears whenever you log in."
	[ "$have_app" = 1 ] && echo "The app is in your application menu as \"HD60 Pro\" (or run: hd60pro-app)."
fi
echo "Status:  systemctl status hd60pro.service    Logs:  journalctl -u hd60pro -b"
echo "Remove:  $here/uninstall.sh"
