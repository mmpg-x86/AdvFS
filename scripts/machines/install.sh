#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# install.sh -- Start the test machines as services of the user, also after a boot.
#
#   scripts/machines/install.sh            install all and start them
#   systemctl --user stop 'advfs-*'        stop them. The volumes of the soak stay good
#   cat $CT/STATUS.md                      what they do and have found
# They need "loginctl enable-linger", and sudo without a password for setfacl after a boot.
# advfs-monkey only runs in half of the hours, see monkey.sh.
# With a lower weight than other programs they only take what development does not use.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
U=~/.config/systemd/user
mkdir -p "$U"
for m in xfs: fuzz:volumes fuzz:faults fuzz:tools chaos:cuts chaos:soak monkey: guard:; do
	s=${m%%:*} a=${m#*:}
	n=advfs-$s${a:+-$a}
	cat > "$U/$n.service" <<UNIT
[Unit]
Description=AdvFS test machine: $s $a

[Service]
ExecStart=$HERE/$s.sh $a
Restart=always
RestartSec=60
Nice=10
CPUWeight=20
IOWeight=20
OOMScoreAdjust=500
TimeoutStopSec=20

[Install]
WantedBy=default.target
UNIT
done
systemctl --user daemon-reload
systemctl --user enable --now advfs-xfs advfs-fuzz-{volumes,faults,tools} advfs-chaos-{cuts,soak} advfs-monkey advfs-guard
systemctl --user --no-pager list-units 'advfs-*'
