#!/usr/bin/env sh
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
cd "$SCRIPT_DIR"

# === theme (synced with src/cli.c + src/term.h) ===

if [ -t 2 ] && [ -z "${NO_COLOR:-}" ] && [ "${TERM:-}" != "dumb" ]; then
    C_BOLD=$(printf '\033[1m')
    C_DIM=$(printf '\033[2m')
    C_RED=$(printf '\033[31m')
    C_GREEN=$(printf '\033[32m')
    C_YELLOW=$(printf '\033[33m')
    C_CYAN=$(printf '\033[36m')
    C_RESET=$(printf '\033[0m')
else
    C_BOLD=""
    C_DIM=""
    C_RED=""
    C_GREEN=""
    C_YELLOW=""
    C_CYAN=""
    C_RESET=""
fi

# === defaults (auto-detect Termux vs standard Unix) ===

if [ -n "${TERMUX_VERSION:-}" ] || [ -d "/data/data/com.termux/files/usr" ]; then
    DEFAULT_PREFIX="${PREFIX:-/data/data/com.termux/files/usr}"
else
    DEFAULT_PREFIX="${PREFIX:-$HOME/.local}"
fi

INSTALL_PREFIX="$DEFAULT_PREFIX"
DO_BUILD=1
DO_UNINSTALL=0

print_help() {
    printf "%s%stinoc%s %sinstaller%s\n" "$C_BOLD" "$C_CYAN" "$C_RESET" "$C_DIM" "$C_RESET" >&2
    printf "  %s╭─[%s %susage%s %s]%s\n" "$C_DIM" "$C_RESET" "$C_BOLD" "$C_RESET" "$C_DIM" "$C_RESET" >&2
    printf "  %s├─%s %s./install.sh%s                  build and install tinoc + std\n" "$C_DIM" "$C_RESET" "$C_BOLD" "$C_RESET" >&2
    printf "  %s├─%s %s./install.sh --prefix <dir>%s  install into custom prefix\n" "$C_DIM" "$C_RESET" "$C_YELLOW" "$C_RESET" >&2
    printf "  %s├─%s %s./install.sh --no-build%s      skip build, install existing ./out/tinoc\n" "$C_DIM" "$C_RESET" "$C_YELLOW" "$C_RESET" >&2
    printf "  %s├─%s %s./install.sh --uninstall%s     remove installed tinoc and std\n" "$C_DIM" "$C_RESET" "$C_YELLOW" "$C_RESET" >&2
    printf "  %s╰─%s %s./install.sh --help%s          show this help\n\n" "$C_DIM" "$C_RESET" "$C_YELLOW" "$C_RESET" >&2
    printf "  %sdefault prefix:%s %s\n" "$C_DIM" "$C_RESET" "$DEFAULT_PREFIX" >&2
}

die() {
    printf "%s%stinoc[INSTALL]%s %serror:%s %s\n" \
        "$C_BOLD" "$C_RED" "$C_RESET" "$C_BOLD" "$C_RESET" "$1" >&2
    exit 1
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --prefix)
            [ "$#" -ge 2 ] || die "expected directory after '--prefix'"
            INSTALL_PREFIX="$2"
            shift 2
            ;;
        --prefix=*)
            INSTALL_PREFIX="${1#--prefix=}"
            shift
            ;;
        --no-build)
            DO_BUILD=0
            shift
            ;;
        --uninstall)
            DO_UNINSTALL=1
            shift
            ;;
        -h|--help)
            print_help
            exit 0
            ;;
        *)
            die "unknown option '$1' (run './install.sh --help')"
            ;;
    esac
done

BIN_DIR="$INSTALL_PREFIX/bin"
STD_DIR="$INSTALL_PREFIX/share/tinoc/std"
BIN_DEST="$BIN_DIR/tinoc"

# === uninstall ===

if [ "$DO_UNINSTALL" -eq 1 ]; then
    rm -f "$BIN_DEST"
    rm -rf "$INSTALL_PREFIX/share/tinoc"
    printf "%s%stinoc[UNINSTALL]%s%s: %s%s\n" \
        "$C_BOLD" "$C_CYAN" "$C_RESET" "$C_BOLD" "$INSTALL_PREFIX" "$C_RESET" >&2
    printf "  %s├─%s bin   %s%s%s\n" "$C_DIM" "$C_RESET" "$C_DIM" "$BIN_DEST" "$C_RESET" >&2
    printf "  %s├─%s std   %s%s%s\n" "$C_DIM" "$C_RESET" "$C_DIM" "$STD_DIR" "$C_RESET" >&2
    printf "  %s╰─%s %s%sok%s    removed\n" "$C_DIM" "$C_RESET" "$C_BOLD" "$C_GREEN" "$C_RESET" >&2
    exit 0
fi

# === build ===

if [ "$DO_BUILD" -eq 1 ]; then
    [ -f "./build.sh" ] || die "build.sh not found in '$SCRIPT_DIR'"
    sh ./build.sh
fi

[ -x "./out/tinoc" ] || die "compiled binary './out/tinoc' not found (run without --no-build)"

# === install binary & std ===

mkdir -p "$BIN_DIR"
cp "./out/tinoc" "$BIN_DEST"
chmod 755 "$BIN_DEST"

if [ -d "./std" ]; then
    rm -rf "$STD_DIR"
    mkdir -p "$STD_DIR"
    cp -R "./std/." "$STD_DIR/"
fi

# === report ===

printf "%s%stinoc[INSTALL]%s%s: %s%s\n" \
    "$C_BOLD" "$C_CYAN" "$C_RESET" "$C_BOLD" "$INSTALL_PREFIX" "$C_RESET" >&2
printf "  %s╭─[%s %sinstalled%s %s]%s\n" \
    "$C_DIM" "$C_RESET" "$C_CYAN" "$C_RESET" "$C_DIM" "$C_RESET" >&2
printf "  %s├─%s bin   %s%s%s\n" "$C_DIM" "$C_RESET" "$C_DIM" "$BIN_DEST" "$C_RESET" >&2
if [ -d "$STD_DIR" ]; then
    printf "  %s├─%s std   %s%s%s\n" "$C_DIM" "$C_RESET" "$C_DIM" "$STD_DIR" "$C_RESET" >&2
fi
printf "  %s╰─%s %s%sok%s    ready\n" "$C_DIM" "$C_RESET" "$C_BOLD" "$C_GREEN" "$C_RESET" >&2

# === environment hints (PATH & TINOC_STD) ===

NEED_PATH=0
case ":${PATH:-}:" in
    *":$BIN_DIR:"*) ;;
    *) NEED_PATH=1 ;;
esac

NEED_STD=0
if [ -d "$STD_DIR" ] && [ "${TINOC_STD:-}" != "$STD_DIR" ]; then
    NEED_STD=1
fi

if [ "$NEED_PATH" -eq 1 ] || [ "$NEED_STD" -eq 1 ]; then
    printf "\n  %s╭─[%s %sshell setup%s %s]%s\n" \
        "$C_DIM" "$C_RESET" "$C_YELLOW" "$C_RESET" "$C_DIM" "$C_RESET" >&2
    if [ "$NEED_PATH" -eq 1 ]; then
        printf "  %s├─%s fish:       %sfish_add_path %s%s\n" \
            "$C_DIM" "$C_RESET" "$C_CYAN" "$BIN_DIR" "$C_RESET" >&2
        printf "  %s├─%s bash/zsh:   %sexport PATH=\"%s:\$PATH\"%s\n" \
            "$C_DIM" "$C_RESET" "$C_CYAN" "$BIN_DIR" "$C_RESET" >&2
    fi
    if [ "$NEED_STD" -eq 1 ]; then
        printf "  %s├─%s fish:       %sset -Ux TINOC_STD %s%s\n" \
            "$C_DIM" "$C_RESET" "$C_CYAN" "$STD_DIR" "$C_RESET" >&2
        printf "  %s╰─%s bash/zsh:   %sexport TINOC_STD=\"%s\"%s\n" \
            "$C_DIM" "$C_RESET" "$C_CYAN" "$STD_DIR" "$C_RESET" >&2
    fi
fi
