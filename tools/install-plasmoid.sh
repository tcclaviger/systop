#!/bin/sh
# Install (or upgrade) the systop KDE Plasma 6 widget for the current user.
# No root needed. Remove with: kpackagetool6 -t Plasma/Applet -r org.kde.plasma.systop
set -eu
here=$(cd "$(dirname "$0")/.." && pwd)
pkg="$here/plasma/org.kde.plasma.systop"
id=org.kde.plasma.systop

command -v kpackagetool6 >/dev/null || { echo "kpackagetool6 not found (Plasma 6 required)" >&2; exit 1; }
command -v python3 >/dev/null || { echo "python3 is required to read the collector socket" >&2; exit 1; }

if kpackagetool6 -t Plasma/Applet -s "$id" >/dev/null 2>&1; then
    kpackagetool6 -t Plasma/Applet -u "$pkg"
else
    kpackagetool6 -t Plasma/Applet -i "$pkg"
fi

sock=/run/systop/systop.sock
if [ ! -S "$sock" ]; then
    echo "note: $sock does not exist; install and start systopd (sudo ./tools/install-local.sh)"
elif ! [ -r "$sock" ] || ! [ -w "$sock" ]; then
    echo "note: no access to $sock; run: sudo usermod -aG adm \"\$USER\" and log in again"
fi
echo "Add it via right-click on the desktop -> Add Widgets... -> systop."
echo "After an upgrade, restart plasmashell to reload it: systemctl --user restart plasma-plasmashell"
