#!/bin/bash
# Apply the hp200 backend to an existing sane-backends source tree.
# Usage: scripts/apply-to-sane-backends.sh /path/to/sane-backends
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

if [ ! -f "$SRC/configure.ac" ] || [ ! -f "$SRC/backend/Makefile.am" ]; then
    echo "error: $SRC does not look like a sane-backends source tree" >&2
    exit 1
fi

PATCH="$ROOT/patches/sane-backends-hp200.patch"
cd "$SRC"

if patch -p1 --dry-run --forward < "$PATCH" >/dev/null 2>&1; then
    patch -p1 --forward < "$PATCH"
elif patch -p1 --dry-run --reverse < "$PATCH" >/dev/null 2>&1; then
    echo "Build-system patch is already applied; skipping."
else
    echo "error: the sane-backends build-system patch does not apply cleanly." >&2
    echo "This package was tested against sane-backends commit 0d3b516." >&2
    echo "Use that revision or merge patches/sane-backends-hp200.patch manually." >&2
    exit 1
fi

mkdir -p "$SRC/backend/hp200_data" "$SRC/doc/hp200" "$SRC/doc/descriptions" "$SRC/m4"
install -m 644 "$ROOT/backend/hp200.c" "$SRC/backend/hp200.c"
install -m 644 "$ROOT/backend/hp200.conf.in" "$SRC/backend/hp200.conf.in"
install -m 644 "$ROOT/backend/hp200_data.h" "$SRC/backend/hp200_data.h"
install -m 644 "$ROOT/backend/hp200_gen_data.py" "$SRC/backend/hp200_gen_data.py"
cp -a "$ROOT/backend/hp200_data/." "$SRC/backend/hp200_data/"
install -m 644 "$ROOT/docs/sane-hp200.man" "$SRC/doc/sane-hp200.man"
install -m 644 "$ROOT/docs/hp200.desc" "$SRC/doc/descriptions/hp200.desc"
install -m 644 "$ROOT/docs/hp200/README.md" "$SRC/doc/hp200/README.md"

# Bundled autoconf-archive macros keep ./autogen.sh working when the
# autoconf-archive package is not installed.  Never overwrite a macro that
# the target tree already carries.
for f in "$ROOT"/compat-m4/*.m4; do
    name=$(basename "$f")
    if [ ! -f "$SRC/m4/$name" ]; then
        install -m 644 "$f" "$SRC/m4/$name"
    fi
done

echo "hp200 backend applied to $SRC"
echo "Next: $ROOT/scripts/build-in-sane-backends.sh \"$SRC\""
