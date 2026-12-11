#!/usr/bin/env sh
set -eu

CC="${CC:-clang}"
BIN="./build"
SRC="build.c"

if [ "${1:-}" = "distclean" ]; then
    if [ -x "$BIN" ]; then
        "$BIN" clean
    else
        rm -f out/tinoc out/test_core out/.last_mode compile_commands.json
        rmdir out 2> /dev/null || true
    fi
    rm -f "$BIN" "${BIN}.tmp" "${BIN}.tmp."*
    printf "[build.sh] removed %s\n" "$BIN"
    exit 0
fi

if ! command -v "$CC" > /dev/null 2>&1; then
    if command -v gcc > /dev/null 2>&1; then
        CC="gcc"
    else
        printf "[build.sh] error: no C23 compiler found (tried clang and gcc)\n" >&2
        exit 1
    fi
fi
export CC

force_bootstrap=0
if [ "${1:-}" = "bootstrap" ]; then
    force_bootstrap=1
    shift
fi

if [ "$force_bootstrap" -eq 1 ] || [ ! -x "$BIN" ] || [ -n "$(find "$SRC" -newer "$BIN" 2> /dev/null)" ]; then
    printf "[build.sh] compiling %s -> %s\n" "$SRC" "$BIN"
    "$CC" -std=c23 -D_POSIX_C_SOURCE=200809L -O1 -Wall -Wextra "$SRC" -o "$BIN"
fi

if [ "$force_bootstrap" -eq 1 ] && [ "$#" -eq 0 ]; then
    exit 0
fi

exec "$BIN" "$@"
