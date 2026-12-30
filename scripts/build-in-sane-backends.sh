#!/bin/bash
# Apply and build the hp200 backend inside a sane-backends source tree.
# Usage: scripts/build-in-sane-backends.sh /path/to/sane-backends
set -euo pipefail

if [ "$#" -ne 1 ]; then
    echo "Usage: $0 /path/to/sane-backends" >&2
    exit 1
fi

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
if [ ! -d "$1" ]; then
    echo "error: source directory not found: $1" >&2
    exit 1
fi
SRC=$(cd "$1" && pwd)

"$ROOT/scripts/apply-to-sane-backends.sh" "$SRC"

cd "$SRC"
echo "==> Running ./autogen.sh"
./autogen.sh

echo "==> Configuring with hp200 as the only backend"
if ! env BACKENDS="hp200" ./configure --prefix="$SRC/_local-install" --disable-nls; then
    echo "error: configure failed. Make sure libusb-1.0 development headers are installed" >&2
    echo "(for example: sudo apt install libusb-1.0-0-dev pkg-config)." >&2
    exit 1
fi

echo "==> Building"
make -j"$(nproc 2>/dev/null || echo 2)"

MODULE=$(find "$SRC/backend/.libs" -maxdepth 1 -type f -name 'libsane-hp200.so.*' 2>/dev/null | sort -V | tail -n 1 || true)
if [ -z "$MODULE" ]; then
    echo "error: the build finished but libsane-hp200 was not produced." >&2
    echo "Check whether configure found libusb-1.0 and listed hp200 in the backends." >&2
    exit 1
fi

echo
echo "Built module: $MODULE"
echo "Install it system-wide with:"
echo "  sudo $ROOT/scripts/install-system.sh \"$SRC\""
