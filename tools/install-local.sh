#!/bin/bash
# systop — install a locally built systop/systopd over an existing install.
#
# Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
# SPDX-License-Identifier: GPL-2.0-or-later
#
# For verifying a build before it is packaged. Everything it replaces is backed
# up first, and tools/uninstall-local.sh restores the previous state.
#
# Run as root:  sudo ./tools/install-local.sh

set -euo pipefail

# Repository location, in order of preference: first argument, SYSTOP_REPO, or
# the directory above this script.
#
# The fallback only works when the script is run from within the checkout. A
# copy staged elsewhere -- /tmp, say -- would otherwise resolve to the wrong
# place and fail the binary check below, so callers staging it should pass the
# path explicitly.
if [ -n "${1:-}" ]; then
    REPO="$1"
elif [ -n "${SYSTOP_REPO:-}" ]; then
    REPO="$SYSTOP_REPO"
else
    REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
fi

BUILD="$REPO/build"
BACKUP="/var/backups/systop-$(date +%Y%m%d-%H%M%S)"

if [ "$(id -u)" -ne 0 ]; then
    echo "error: must run as root (use sudo)" >&2
    exit 1
fi

if [ ! -x "$BUILD/systopd" ] || [ ! -x "$BUILD/systop" ]; then
    echo "error: no binaries in $BUILD" >&2
    echo >&2
    echo "Either build them first:" >&2
    echo "    cmake -S <repo> -B <repo>/build -DCMAKE_BUILD_TYPE=Release" >&2
    echo "    cmake --build <repo>/build -j\$(nproc)" >&2
    echo >&2
    echo "or point this script at the checkout:" >&2
    echo "    sudo $0 /path/to/systop" >&2
    exit 1
fi

say() { printf '\n== %s\n' "$*"; }

say "Backing up current state to $BACKUP"
mkdir -p "$BACKUP"
for f in /usr/local/bin/systop /usr/local/bin/systopd \
         /usr/bin/systop /usr/bin/systopd \
         /etc/systemd/system/systopd.service \
         /usr/lib/systemd/system/systopd.service; do
    if [ -e "$f" ]; then
        install -D -m 0644 "$f" "$BACKUP$f"
        echo "  saved $f"
    fi
done
systemctl is-enabled systopd >"$BACKUP/was-enabled" 2>&1 || true
systemctl is-active  systopd >"$BACKUP/was-active"  2>&1 || true

say "Stopping systopd"
systemctl stop systopd 2>/dev/null || echo "  (was not running)"

# The dedicated account must exist before the udev rule chgrps to it and before
# the unit tries to run as it.
say "Creating the systop system account"
if getent group systop >/dev/null; then
    echo "  group exists"
else
    groupadd --system systop
    echo "  group created"
fi
if getent passwd systop >/dev/null; then
    echo "  user exists"
else
    useradd --system --gid systop --no-create-home \
            --home-dir /nonexistent --shell /usr/sbin/nologin \
            --comment "systop metrics collector" systop
    echo "  user created"
fi

say "Installing files"
cmake --install "$BUILD" --prefix /usr | while read -r line; do echo "  $line"; done

# The old install put binaries in /usr/local/bin, which precedes /usr/bin on a
# default PATH and would otherwise keep shadowing the new ones.
say "Removing superseded copies from /usr/local/bin"
for f in /usr/local/bin/systop /usr/local/bin/systopd; do
    if [ -e "$f" ]; then
        rm -f "$f"
        echo "  removed $f (backed up)"
    fi
done

# The previous unit lived in /etc, which overrides the packaged one in /usr.
# Leaving it in place would silently keep the old root-running configuration.
say "Clearing the superseded unit override in /etc"
if [ -e /etc/systemd/system/systopd.service ]; then
    rm -f /etc/systemd/system/systopd.service
    echo "  removed /etc/systemd/system/systopd.service (backed up)"
fi

say "Applying the RAPL udev rule"
udevadm control --reload
udevadm trigger --subsystem-match=powercap
sleep 1
for f in /sys/class/powercap/intel-rapl:*/energy_uj; do
    [ -e "$f" ] || continue
    printf '  %s -> %s\n' "$f" "$(stat -c '%U:%G %a' "$f")"
done

say "Creating runtime and log directories"
systemd-tmpfiles --create /usr/lib/tmpfiles.d/systop.conf 2>/dev/null || true
install -d -o systop -g systop -m 0755 /run/systop
install -d -o systop -g adm    -m 0750 /var/log/systop
echo "  /run/systop and /var/log/systop ready"

say "Reloading systemd and starting systopd"
systemctl daemon-reload
systemctl enable systopd >/dev/null 2>&1 || true
systemctl restart systopd
sleep 2

say "Result"
systemctl --no-pager --lines=0 status systopd | head -8 || true
echo
echo "  binary:  $(command -v systopd)  ($(systopd --version | head -1))"
echo "  socket:  $(ls -la /run/systop/systop.sock 2>/dev/null || echo 'not created')"
echo "  runs as: $(ps -o user= -p "$(systemctl show -p MainPID --value systopd)" 2>/dev/null || echo unknown)"
echo "  nice:    $(ps -o ni= -p "$(systemctl show -p MainPID --value systopd)" 2>/dev/null || echo unknown)"
echo
echo "Backup kept at $BACKUP"
echo "Revert with: sudo $REPO/tools/uninstall-local.sh $BACKUP"
