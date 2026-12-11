#!/usr/bin/env sh
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
cd "$SCRIPT_DIR"

MODE="full"
STD_DIR="${TINOC_STD:-std}"
STAGE0="./out/tinoc"
STAGE1="./out/tinoc1"
STAGE2="./out/tinoc2"
STAGE3="./out/tinoc3"

while [ $# -gt 0 ]; do
    case "$1" in
        stage1 | full)
            MODE="$1"
            ;;
        -std=* | --std=*)
            STD_DIR="${1#*=}"
            ;;
        -std | --std)
            shift
            if [ $# -eq 0 ]; then
                echo "[bootstrap] error: expected path after -std" >&2
                exit 1
            fi
            STD_DIR="$1"
            ;;
        -h | --help)
            echo "usage: ./bootstrap.sh [stage1|full] [-std=<path>]"
            exit 0
            ;;
        *)
            echo "[bootstrap] error: unknown argument '$1'" >&2
            exit 1
            ;;
    esac
    shift
done

echo "[bootstrap] building Stage 0 (C23)..."
./build.sh

echo "[bootstrap] Stage 0 -> Stage 1 ($STAGE1) [-std=$STD_DIR]..."
"$STAGE0" build src_tnc/main.tnc "-std=$STD_DIR" -o "$STAGE1"

if [ "$MODE" = "stage1" ]; then
    echo "[bootstrap] Stage 1 ready: $STAGE1"
    exit 0
fi

echo "[bootstrap] Stage 1 -> Stage 2 ($STAGE2) [-std=$STD_DIR]..."
"$STAGE1" build src_tnc/main.tnc "-std=$STD_DIR" --keep-c -o "$STAGE2"

echo "[bootstrap] Stage 2 -> Stage 3 ($STAGE3) [-std=$STD_DIR]..."
"$STAGE2" build src_tnc/main.tnc "-std=$STD_DIR" --keep-c -o "$STAGE3"

echo "[bootstrap] verifying fixed-point (tinoc2.c == tinoc3.c)..."
if diff -u "${STAGE2}.c" "${STAGE3}.c"; then
    echo "[bootstrap] FIXED-POINT REACHED (byte-for-byte identical)"
else
    echo "[bootstrap] ERROR: Stage 2 and Stage 3 C23 output diverged"
    exit 1
fi
