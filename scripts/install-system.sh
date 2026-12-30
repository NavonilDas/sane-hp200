#!/bin/bash
# Install the built hp200 backend into the system SANE installation.
# Usage: sudo scripts/install-system.sh /path/to/sane-backends
set -euo pipefail

if [ "$#" -ne 1 ]; then
    echo "Usage: sudo $0 /path/to/sane-backends" >&2
    exit 1
fi
if [ "$(id -u)" -ne 0 ]; then
    echo "error: run this script as root (sudo or pkexec)." >&2
    exit 1
fi

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
if [ ! -d "$1" ]; then
    echo "error: source directory not found: $1" >&2
    exit 1
fi
SRC=$(cd "$1" && pwd)

MODULE=$(find "$SRC/backend/.libs" -maxdepth 1 -type f -name 'libsane-hp200.so.*' 2>/dev/null | sort -V | tail -n 1 || true)
if [ -z "$MODULE" ]; then
    echo "error: $SRC/backend/.libs does not contain libsane-hp200.so.*." >&2
    echo "Run scripts/build-in-sane-backends.sh \"$SRC\" first." >&2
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

install -d -m 755 "$MODDIR" "$CONFDIR"
install -m 644 "$MODULE" "$MODDIR/$(basename "$MODULE")"
# sane-dll looks for libsane-<backend>.so.<major>.  The libtool patch used by
# sane-backends intentionally gives modules an internal SONAME of libsane.so.1,
# so do not copy the embedded SONAME here.
ln -sfn "$(basename "$MODULE")" "$MODDIR/libsane-hp200.so.1"
ln -sfn "libsane-hp200.so.1" "$MODDIR/libsane-hp200.so"

CONF="$ROOT/backend/hp200.conf.in"
if [ -f "$SRC/backend/hp200.conf" ]; then
    CONF="$SRC/backend/hp200.conf"
fi
install -m 644 "$CONF" "$CONFDIR/hp200.conf"

# Modern sane-dll reads dll.d snippets.  Older trees use dll.conf directly.
if [ -d "$CONFDIR/dll.d" ]; then
    printf 'hp200\n' > "$CONFDIR/dll.d/hp200"
    chmod 644 "$CONFDIR/dll.d/hp200"
else
    if ! grep -qx 'hp200' "$CONFDIR/dll.conf" 2>/dev/null; then
        printf 'hp200\n' >> "$CONFDIR/dll.conf"
    fi
fi

if command -v ldconfig >/dev/null 2>&1; then
    ldconfig
fi

echo "Installed libsane-hp200 into $MODDIR"
echo "Installed config into $CONFDIR"
if [ -x /usr/bin/scanimage ]; then
    /usr/bin/scanimage -L || true
fi
echo
echo "Calibrate as your normal user (NOT with sudo):"
echo "  scanimage --calibrate -n"
echo "Profiles are stored in ~/.config/sane/hp200/shading-<dpi>.bin."
