#!/bin/bash
# systop — restore the state saved by install-local.sh.
#
# Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Run as root:  sudo ./tools/uninstall-local.sh /var/backups/systop-<timestamp>

set -euo pipefail

BACKUP="${1:-}"

if [ "$(id -u)" -ne 0 ]; then
    echo "error: must run as root (use sudo)" >&2
    exit 1
fi
if [ -z "$BACKUP" ] || [ ! -d "$BACKUP" ]; then
    echo "usage: $0 /var/backups/systop-<timestamp>" >&2
    echo >&2
    echo "available backups:" >&2
    ls -1d /var/backups/systop-* 2>/dev/null >&2 || echo "  none" >&2
    exit 1
fi

say() { printf '\n== %s\n' "$*"; }

say "Stopping systopd"
systemctl stop systopd 2>/dev/null || true

say "Removing files installed from the build"
for f in /usr/bin/systop /usr/bin/systopd \
         /usr/lib/systemd/system/systopd.service \
         /usr/lib/udev/rules.d/60-systop-rapl.rules \
         /usr/lib/sysusers.d/systop.conf \
         /usr/lib/tmpfiles.d/systop.conf \
         /usr/share/man/man1/systop.1 \
         /usr/share/man/man5/systop.conf.5 \
         /usr/share/man/man8/systopd.8; do
    [ -e "$f" ] && rm -f "$f" && echo "  removed $f"
done

# Configuration and collected data are deliberately left in place: removing a
# config the user may have edited, or logs they may still want, is not
# something an uninstall should do silently.
echo "  left /etc/systop/ and /var/log/systop/ alone (edit or remove by hand)"

say "Restoring the previous install"
for f in usr/local/bin/systop usr/local/bin/systopd; do
    if [ -e "$BACKUP/$f" ]; then
        install -D -m 0755 "$BACKUP/$f" "/$f"
        echo "  restored /$f"
    fi
done
if [ -e "$BACKUP/etc/systemd/system/systopd.service" ]; then
    install -D -m 0644 "$BACKUP/etc/systemd/system/systopd.service" \
            /etc/systemd/system/systopd.service
    echo "  restored /etc/systemd/system/systopd.service"
fi

say "Reverting the RAPL permission change"
rm -f /usr/lib/udev/rules.d/60-systop-rapl.rules
udevadm control --reload
udevadm trigger --subsystem-match=powercap
sleep 1
for f in /sys/class/powercap/intel-rapl:*/energy_uj; do
    [ -e "$f" ] || continue
    printf '  %s -> %s\n' "$f" "$(stat -c '%U:%G %a' "$f")"
done

say "Reloading systemd"
systemctl daemon-reload
if grep -q enabled "$BACKUP/was-enabled" 2>/dev/null; then
    systemctl enable systopd >/dev/null 2>&1 || true
fi
if grep -q '^active' "$BACKUP/was-active" 2>/dev/null; then
    systemctl start systopd || true
    echo "  restarted (was active before)"
fi

say "Done"
echo "  The systop user and group were left in place; remove with:"
echo "    sudo userdel systop && sudo groupdel systop"
