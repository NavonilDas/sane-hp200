#!/bin/bash
# Remove the system-wide hp200 backend installation.
# Usage: sudo scripts/uninstall-system.sh
set -euo pipefail

if [ "$(id -u)" -ne 0 ]; then
    echo "error: run this script as root (sudo or pkexec)." >&2
    exit 1
fi

if [ -n "${SANE_MODDIR:-}" ]; then
    MODDIR=$SANE_MODDIR
elif [ -d /usr/lib/x86_64-linux-gnu/sane ]; then
    MODDIR=/usr/lib/x86_64-linux-gnu/sane
elif [ -d /usr/lib/aarch64-linux-gnu/sane ]; then
    MODDIR=/usr/lib/aarch64-linux-gnu/sane
elif [ -d /usr/lib64/sane ]; then
    MODDIR=/usr/lib64/sane
elif [ -d /usr/lib/sane ]; then
    MODDIR=/usr/lib/sane
else
    MODDIR=/usr/local/lib/sane
fi

if [ -n "${SANE_CONFDIR:-}" ]; then
    CONFDIR=$SANE_CONFDIR
elif [ -d /etc/sane.d ]; then
    CONFDIR=/etc/sane.d
else
    CONFDIR=/usr/local/etc/sane.d
fi

rm -f "$MODDIR"/libsane-hp200.so "$MODDIR"/libsane-hp200.so.1 "$MODDIR"/libsane-hp200.so.*
rm -f "$CONFDIR/hp200.conf" "$CONFDIR/dll.d/hp200"
if [ -f "$CONFDIR/dll.conf" ]; then
    sed -i '/^hp200$/d' "$CONFDIR/dll.conf" || true
fi
if command -v ldconfig >/dev/null 2>&1; then
    ldconfig
fi
echo "Removed the system hp200 backend. Shading profiles in ~/.config/sane/hp200 were kept."
