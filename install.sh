#!/usr/bin/env sh
set -eu

if [ -f "$0" ]; then
    SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
    cd "$SCRIPT_DIR"
else
    SCRIPT_DIR=$(pwd)
fi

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

DEFAULT_HOME="$HOME/.tinoc"
TINOC_HOME="${TINOC_HOME:-$DEFAULT_HOME}"
DO_BUILD=1
DO_PATH=1
DO_HELIX=0
DO_UNINSTALL=0
DO_FORCE=0
DO_CHECK=0
DO_ROLLING=0
REQ_VERSION=""
TINOC_REPO="${TINOC_REPO:-tinoc-lang/tinoc}"

print_help() {
    printf "%s%stinoc%s %sinstaller%s\n" "$C_BOLD" "$C_CYAN" "$C_RESET" "$C_DIM" "$C_RESET" >&2
    printf "  %s╭─[%s %susage%s %s]%s\n" "$C_DIM" "$C_RESET" "$C_BOLD" "$C_RESET" "$C_DIM" "$C_RESET" >&2
    printf "  %s├─%s %s./install.sh%s                  build and install into ~/.tinoc\n" "$C_DIM" "$C_RESET" "$C_BOLD" "$C_RESET" >&2
    printf "  %s├─%s %s./install.sh --prefix <dir>%s  install into custom directory\n" "$C_DIM" "$C_RESET" "$C_YELLOW" "$C_RESET" >&2
    printf "  %s├─%s %s./install.sh --no-build%s      skip build, install existing ./out/tinoc\n" "$C_DIM" "$C_RESET" "$C_YELLOW" "$C_RESET" >&2
    printf "  %s├─%s %s./install.sh --no-path%s       do not modify shell PATH config\n" "$C_DIM" "$C_RESET" "$C_YELLOW" "$C_RESET" >&2
    printf "  %s├─%s %s./install.sh --helix%s         configure Helix for tinoc lsp, fmt & .tncc\n" "$C_DIM" "$C_RESET" "$C_YELLOW" "$C_RESET" >&2
    printf "  %s├─%s %s./install.sh --version <tag>%s download & install a specific GitHub release\n" "$C_DIM" "$C_RESET" "$C_YELLOW" "$C_RESET" >&2
    printf "  %s├─%s %s./install.sh --rolling%s       download & install the latest rolling build\n" "$C_DIM" "$C_RESET" "$C_YELLOW" "$C_RESET" >&2
    printf "  %s├─%s %s./install.sh --force%s         reinstall even if version is already current\n" "$C_DIM" "$C_RESET" "$C_YELLOW" "$C_RESET" >&2
    printf "  %s├─%s %s./install.sh --check%s         check installed version against GitHub releases\n" "$C_DIM" "$C_RESET" "$C_YELLOW" "$C_RESET" >&2
    printf "  %s├─%s %s./install.sh --uninstall%s     remove installed tinoc, std, syntax, and PATH\n" "$C_DIM" "$C_RESET" "$C_YELLOW" "$C_RESET" >&2
    printf "  %s╰─%s %s./install.sh --help%s          show this help\n\n" "$C_DIM" "$C_RESET" "$C_YELLOW" "$C_RESET" >&2
    printf "  %sdefault dir:%s %s\n" "$C_DIM" "$C_RESET" "$DEFAULT_HOME" >&2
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
            TINOC_HOME="$2"
            shift 2
            ;;
        --prefix=*)
            TINOC_HOME="${1#--prefix=}"
            shift
            ;;
        --no-build)
            DO_BUILD=0
            shift
            ;;
        --no-path)
            DO_PATH=0
            shift
            ;;
        --helix)
            DO_HELIX=1
            shift
            ;;
        --force)
            DO_FORCE=1
            shift
            ;;
        --version)
            [ "$#" -ge 2 ] || die "expected release tag after '--version'"
            REQ_VERSION="$2"
            shift 2
            ;;
        --version=*)
            REQ_VERSION="${1#--version=}"
            shift
            ;;
        --rolling)
            DO_ROLLING=1
            shift
            ;;
        --check)
            DO_CHECK=1
            shift
            ;;
        --uninstall)
            DO_UNINSTALL=1
            shift
            ;;
        -h | --help)
            print_help
            exit 0
            ;;
        *)
            die "unknown option '$1' (run './install.sh --help')"
            ;;
    esac
done

# Validate TINOC_HOME before any destructive operations
if [ -z "$TINOC_HOME" ]; then
    die "install prefix cannot be empty"
fi
NL='
'
CR=$(printf '\r')
case "$TINOC_HOME" in
    *"$NL"* | *"$CR"*)
        die "install prefix cannot contain newline characters"
        ;;
esac
while [ "$TINOC_HOME" != "/" ] && [ "${TINOC_HOME%/}" != "$TINOC_HOME" ]; do
    TINOC_HOME="${TINOC_HOME%/}"
done
resolve_path() {
    p="$1"
    if command -v realpath > /dev/null 2>&1; then
        res=$(realpath -m "$p" 2> /dev/null || realpath "$p" 2> /dev/null || true)
        if [ -n "$res" ]; then
            printf '%s\n' "$res"
            return 0
        fi
    fi
    if [ -d "$p" ]; then
        (CDPATH= cd -- "$p" && pwd -P)
    else
        parent=$(dirname -- "$p")
        base=$(basename -- "$p")
        if [ -d "$parent" ]; then
            printf '%s/%s\n' "$(CDPATH= cd -- "$parent" && pwd -P)" "$base"
        else
            printf '%s\n' "$p"
        fi
    fi
}

HOME_REAL=$(resolve_path "$TINOC_HOME")
case "$HOME_REAL" in
    "" | "/" | "." | ".." | "/bin" | "/sbin" | "/usr" | "/usr/local" | \
    "/lib" | "/lib64" | "/etc" | "/var" | "/tmp" | "/var/tmp" | "/opt" | \
    "/home" | "/root" | "/dev" | "/proc" | "/sys" | "/boot" | "/run" | "$HOME")
        die "refusing to use unsafe install prefix '$TINOC_HOME' (resolves to '$HOME_REAL')"
        ;;
esac

SCRIPT_REAL=$(resolve_path "$SCRIPT_DIR")
if [ "$HOME_REAL" = "$SCRIPT_REAL" ]; then
    die "refusing to use repository directory '$SCRIPT_REAL' as install prefix"
fi

BIN_DIR="$TINOC_HOME/bin"
LIB_DIR="$TINOC_HOME/lib"
TCC_DIR="$LIB_DIR/tcc"
STD_DIR="$TINOC_HOME/std"
SYNTAX_DIR="$TINOC_HOME/syntax"
FONTS_DIR="$TINOC_HOME/fonts"
BIN_DEST="$BIN_DIR/tinoc"
VERSION_FILE="$TINOC_HOME/VERSION"

# === shell config helpers ===

sh_single_quote() {
    printf "'%s'" "$(printf '%s' "$1" | sed "s/'/'\\\\''/g")"
}

replace_file_preserving_symlink() {
    src_tmp="$1"
    dst_file="$2"
    if [ -L "$dst_file" ]; then
        cat "$src_tmp" > "$dst_file"
        rm -f "$src_tmp"
    else
        mv -f "$src_tmp" "$dst_file"
    fi
}

make_tmp_file() {
    base="$1"
    if command -v mktemp > /dev/null 2>&1; then
        mktemp "${base}.tmp.XXXXXX"
    else
        rand=$(od -An -N4 -tx1 /dev/urandom 2> /dev/null | tr -d ' \n' || printf '%s' "$$")
        tmp_path="${base}.tmp.$$.${rand}"
        (umask 077 && set -C && : > "$tmp_path")
        printf '%s\n' "$tmp_path"
    fi
}

strip_rc_block() {
    rc_file="$1"
    [ -f "$rc_file" ] || return 0
    grep -q "^# >>> tinoc >>>$" "$rc_file" 2> /dev/null || return 0
    grep -q "^# <<< tinoc <<<$" "$rc_file" 2> /dev/null || return 0
    tmp_rc=$(make_tmp_file "${rc_file}.tinoc")
    if ! awk '
        /^# >>> tinoc >>>$/ { skip = 1; next }
        /^# <<< tinoc <<<$/ { skip = 0; next }
        !skip { print }
    ' "$rc_file" > "$tmp_rc"; then
        rm -f "$tmp_rc"
        return 1
    fi
    replace_file_preserving_symlink "$tmp_rc" "$rc_file"
}

write_rc_block() {
    rc_file="$1"
    strip_rc_block "$rc_file"
    q_bin_dir=$(sh_single_quote "$BIN_DIR")
    q_std_dir=$(sh_single_quote "$STD_DIR")
    q_fonts_dir=$(sh_single_quote "$FONTS_DIR")
    {
        printf '\n# >>> tinoc >>>\n'
        printf 'export PATH=%s:"$PATH"\n' "$q_bin_dir"
        if [ "$TINOC_HOME" != "$DEFAULT_HOME" ] && [ -d "$STD_DIR" ]; then
            printf 'export TINOC_STD=%s\n' "$q_std_dir"
        fi
        if [ "$TINOC_HOME" != "$DEFAULT_HOME" ] && [ -d "$FONTS_DIR" ]; then
            printf 'export TINOC_FONTS=%s\n' "$q_fonts_dir"
        fi
        printf '# <<< tinoc <<<\n'
    } >> "$rc_file"
}

configure_shell_env() {
    UPDATED_SHELLS=""

    if command -v fish > /dev/null 2>&1; then
        fish -c 'fish_add_path "$argv[1]"' "$BIN_DIR" 2> /dev/null || true
        if [ "$TINOC_HOME" != "$DEFAULT_HOME" ] && [ -d "$STD_DIR" ]; then
            fish -c 'set -Ux TINOC_STD "$argv[1]"' "$STD_DIR" 2> /dev/null || true
        fi
        if [ "$TINOC_HOME" != "$DEFAULT_HOME" ] && [ -d "$FONTS_DIR" ]; then
            fish -c 'set -Ux TINOC_FONTS "$argv[1]"' "$FONTS_DIR" 2> /dev/null || true
        fi
        UPDATED_SHELLS="fish"
    fi

    shell_name=$(basename "${SHELL:-sh}")
    rc_target=""
    case "$shell_name" in
        zsh) rc_target="$HOME/.zshrc" ;;
        bash) rc_target="$HOME/.bashrc" ;;
        fish) rc_target="" ;;
        *) rc_target="$HOME/.profile" ;;
    esac

    if [ -n "$rc_target" ]; then
        write_rc_block "$rc_target"
        if [ -n "$UPDATED_SHELLS" ]; then
            UPDATED_SHELLS="$UPDATED_SHELLS, $(basename "$rc_target")"
        else
            UPDATED_SHELLS="$(basename "$rc_target")"
        fi
    fi
}

cleanup_shell_env() {
    if command -v fish > /dev/null 2>&1; then
        fish -c 'if set -l idx (contains -i -- "$argv[1]" $fish_user_paths); set -e fish_user_paths[$idx]; end' "$BIN_DIR" 2> /dev/null || true
        fish -c 'if test "$TINOC_STD" = "$argv[1]"; set -eU TINOC_STD; end' "$STD_DIR" 2> /dev/null || true
        fish -c 'if test "$TINOC_FONTS" = "$argv[1]"; set -eU TINOC_FONTS; end' "$FONTS_DIR" 2> /dev/null || true
    fi
    strip_rc_block "$HOME/.bashrc"
    strip_rc_block "$HOME/.zshrc"
    strip_rc_block "$HOME/.profile"
}

strip_helix_block() {
    hx_file="$1"
    tag="$2"
    [ -f "$hx_file" ] || return 0
    grep -Fxq "# >>> ${tag} >>>" "$hx_file" 2> /dev/null || return 0
    grep -Fxq "# <<< ${tag} <<<" "$hx_file" 2> /dev/null || return 0
    tmp_hx=$(make_tmp_file "${hx_file}.tinoc")
    if ! awk -v s="# >>> ${tag} >>>" -v e="# <<< ${tag} <<<" '
        $0 == s { skip = 1; next }
        $0 == e { skip = 0; next }
        !skip { print }
    ' "$hx_file" > "$tmp_hx"; then
        rm -f "$tmp_hx"
        return 1
    fi
    replace_file_preserving_symlink "$tmp_hx" "$hx_file"
}

write_helix_tncc_queries() {
    hx_qdir="$1/runtime/queries/tncc"
    mkdir -p "$hx_qdir"
    for qf in highlights.scm indents.scm textobjects.scm; do
        if [ ! -f "$hx_qdir/$qf" ]; then
            printf '; inherits: json5\n' > "$hx_qdir/$qf"
        fi
    done
}

write_helix_tncc_block() {
    hx_file="$1"
    {
        printf '\n# >>> tinoc-tncc >>>\n'
        printf '[[language]]\n'
        printf 'name = "tncc"\n'
        printf 'scope = "source.tncc"\n'
        printf 'file-types = ["tncc"]\n'
        printf 'grammar = "json5"\n'
        printf 'comment-token = "//"\n'
        printf 'block-comment-tokens = { start = "/*", end = "*/" }\n'
        printf 'indent = { tab-width = 4, unit = "    " }\n'
        printf '# <<< tinoc-tncc <<<\n'
    } >> "$hx_file"
}

configure_helix() {
    hx_dir="${XDG_CONFIG_HOME:-$HOME/.config}/helix"
    hx_cfg="$hx_dir/languages.toml"
    mkdir -p "$hx_dir"
    write_helix_tncc_queries "$hx_dir"

    # Refresh previously installer-managed block in place
    if [ -f "$hx_cfg" ] && grep -q '# >>> tinoc-lsp >>>' "$hx_cfg" 2> /dev/null; then
        strip_helix_block "$hx_cfg" "tinoc-lsp"
        strip_helix_block "$hx_cfg" "tinoc-tncc"
    fi

    # Respect manual user-configured tinoc-lsp block, only add .tncc if missing
    if [ -f "$hx_cfg" ] && grep -q '\[language-server\.tinoc-lsp\]' "$hx_cfg" 2> /dev/null; then
        if ! grep -q 'name[[:space:]]*=[[:space:]]*"tncc"' "$hx_cfg" 2> /dev/null; then
            write_helix_tncc_block "$hx_cfg"
            HELIX_STATUS="added .tncc language ($hx_cfg)"
        else
            HELIX_STATUS="already configured ($hx_cfg)"
        fi
        return 0
    fi

    if [ -f "$hx_cfg" ] && grep -q 'name[[:space:]]*=[[:space:]]*"tinoc"' "$hx_cfg" 2> /dev/null; then
        {
            printf '\n# >>> tinoc-lsp >>>\n'
            printf '[language-server.tinoc-lsp]\n'
            printf 'command = "tinoc"\n'
            printf 'args = ["lsp"]\n'
            printf '# <<< tinoc-lsp <<<\n'
        } >> "$hx_cfg"
        if ! grep -q 'name[[:space:]]*=[[:space:]]*"tncc"' "$hx_cfg" 2> /dev/null; then
            write_helix_tncc_block "$hx_cfg"
        fi
        HELIX_STATUS="added server & .tncc block ($hx_cfg)"
        return 0
    fi

    {
        printf '\n# >>> tinoc-lsp >>>\n'
        printf '[language-server.tinoc-lsp]\n'
        printf 'command = "tinoc"\n'
        printf 'args = ["lsp"]\n\n'
        printf '[[language]]\n'
        printf 'name = "tinoc"\n'
        printf 'scope = "source.tinoc"\n'
        printf 'file-types = ["tnc"]\n'
        printf 'roots = ["tinoc.tncc", ".tinoc", ".git"]\n'
        printf 'comment-tokens = ["//", "///"]\n'
        printf 'block-comment-tokens = { start = "/*", end = "*/" }\n'
        printf 'indent = { tab-width = 4, unit = "    " }\n'
        printf 'formatter = { command = "tinoc", args = ["fmt", "--stdin"] }\n'
        printf 'auto-format = true\n'
        printf 'language-servers = ["tinoc-lsp"]\n\n'
        printf '[[language]]\n'
        printf 'name = "tncc"\n'
        printf 'scope = "source.tncc"\n'
        printf 'file-types = ["tncc"]\n'
        printf 'grammar = "json5"\n'
        printf 'comment-token = "//"\n'
        printf 'block-comment-tokens = { start = "/*", end = "*/" }\n'
        printf 'indent = { tab-width = 4, unit = "    " }\n'
        printf '# <<< tinoc-lsp <<<\n'
    } >> "$hx_cfg"
    HELIX_STATUS="configured tinoc + .tncc ($hx_cfg)"
}

# === uninstall ===

if [ "$DO_UNINSTALL" -eq 1 ]; then
    rm -f "$BIN_DEST"
    rm -rf "$TCC_DIR" "$STD_DIR" "$SYNTAX_DIR" "$FONTS_DIR" "$VERSION_FILE"
    rmdir "$LIB_DIR" 2> /dev/null || true
    rmdir "$BIN_DIR" 2> /dev/null || true
    rmdir "$TINOC_HOME" 2> /dev/null || true
    cleanup_shell_env

    printf "%s%stinoc[UNINSTALL]%s%s: %s%s\n" \
        "$C_BOLD" "$C_CYAN" "$C_RESET" "$C_BOLD" "$TINOC_HOME" "$C_RESET" >&2
    printf "  %s├─%s bin    %s%s%s\n" "$C_DIM" "$C_RESET" "$C_DIM" "$BIN_DEST" "$C_RESET" >&2
    printf "  %s├─%s std    %s%s%s\n" "$C_DIM" "$C_RESET" "$C_DIM" "$STD_DIR" "$C_RESET" >&2
    printf "  %s├─%s syntax %s%s%s\n" "$C_DIM" "$C_RESET" "$C_DIM" "$SYNTAX_DIR" "$C_RESET" >&2
    printf "  %s├─%s fonts  %s%s%s\n" "$C_DIM" "$C_RESET" "$C_DIM" "$FONTS_DIR" "$C_RESET" >&2
    printf "  %s╰─%s %s%sok%s     removed\n" "$C_DIM" "$C_RESET" "$C_BOLD" "$C_GREEN" "$C_RESET" >&2
    exit 0
fi

# === build ===

# === version check mode (--check) ===

if [ "$DO_CHECK" -eq 1 ]; then
    CUR_VER="not installed"
    if [ -x "$BIN_DEST" ]; then
        CUR_VER=$("$BIN_DEST" --version 2> /dev/null | head -n 1 || printf "tinoc")
    fi
    CUR_STAMP=""
    if [ -f "$VERSION_FILE" ]; then
        CUR_STAMP=$(tr '\n' ' ' < "$VERSION_FILE" | sed 's/  */ /g; s/ $//')
    fi
    LATEST_TAG=""
    if command -v curl > /dev/null 2>&1; then
        LATEST_TAG=$(curl -fsSL --max-time 5 "https://api.github.com/repos/${TINOC_REPO}/releases/latest" 2> /dev/null | sed -n 's/.*"tag_name"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' | head -n 1 || true)
    elif command -v wget > /dev/null 2>&1; then
        LATEST_TAG=$(wget -qO- --timeout=5 "https://api.github.com/repos/${TINOC_REPO}/releases/latest" 2> /dev/null | sed -n 's/.*"tag_name"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' | head -n 1 || true)
    fi
    printf "%s%stinoc[CHECK]%s\n" "$C_BOLD" "$C_CYAN" "$C_RESET" >&2
    printf "  %s├─%s installed  %s%s%s\n" "$C_DIM" "$C_RESET" "$C_CYAN" "$CUR_VER" "$C_RESET" >&2
    if [ -n "$CUR_STAMP" ]; then
        printf "  %s├─%s stamp      %s%s%s\n" "$C_DIM" "$C_RESET" "$C_DIM" "$CUR_STAMP" "$C_RESET" >&2
    fi
    if [ -n "$LATEST_TAG" ]; then
        printf "  %s╰─%s latest     %s%s%s (https://github.com/%s/releases)\n" "$C_DIM" "$C_RESET" "$C_GREEN" "$LATEST_TAG" "$C_RESET" "$TINOC_REPO" >&2
    else
        printf "  %s╰─%s latest     %srolling (no stable release or GitHub API unreachable)%s\n" "$C_DIM" "$C_RESET" "$C_YELLOW" "$C_RESET" >&2
    fi
    exit 0
fi

# === remote download mode (curl | sh, --rolling, or --version) ===

REMOTE_TMP=""
cleanup_remote_tmp() {
    if [ -n "$REMOTE_TMP" ] && [ -d "$REMOTE_TMP" ]; then
        rm -rf "$REMOTE_TMP"
    fi
}

http_get_text() {
    url="$1"
    if command -v curl > /dev/null 2>&1; then
        curl -fsSL --max-time 15 "$url"
    elif command -v wget > /dev/null 2>&1; then
        wget -qO- --timeout=15 "$url"
    else
        die "either 'curl' or 'wget' is required for remote installation"
    fi
}

http_download_file() {
    url="$1"
    dst="$2"
    if command -v curl > /dev/null 2>&1; then
        curl -fsSL "$url" -o "$dst"
    elif command -v wget > /dev/null 2>&1; then
        wget -qO "$dst" "$url"
    else
        die "either 'curl' or 'wget' is required for remote installation"
    fi
}

detect_release_target() {
    os_name=$(uname -s 2> /dev/null || printf "unknown")
    arch_name=$(uname -m 2> /dev/null || printf "unknown")
    case "$os_name" in
        Linux)
            is_android=0
            if [ -n "${TERMUX_VERSION:-}" ] || [ "$(uname -o 2> /dev/null || true)" = "Android" ]; then
                is_android=1
            fi
            case "$arch_name" in
                x86_64 | amd64)
                    printf "linux-x86_64\n"
                    ;;
                aarch64 | arm64)
                    if [ "$is_android" -eq 1 ]; then
                        printf "android-aarch64\n"
                    else
                        printf "linux-aarch64\n"
                    fi
                    ;;
                riscv64)
                    printf "linux-riscv64\n"
                    ;;
                *)
                    die "unsupported Linux architecture '$arch_name' for pre-built release"
                    ;;
            esac
            ;;
        Darwin)
            case "$arch_name" in
                arm64 | aarch64)
                    printf "macos-aarch64\n"
                    ;;
                x86_64)
                    printf "macos-x86_64\n"
                    ;;
                *)
                    die "unsupported macOS architecture '$arch_name' for pre-built release"
                    ;;
            esac
            ;;
        *)
            die "no pre-built archive for OS '$os_name' — clone https://github.com/${TINOC_REPO} and run ./install.sh to build from source"
            ;;
    esac
}

NEED_REMOTE=0
if [ -n "$REQ_VERSION" ] || [ "$DO_ROLLING" -eq 1 ]; then
    NEED_REMOTE=1
elif [ ! -f "./build.sh" ] && [ ! -x "./out/tinoc" ]; then
    NEED_REMOTE=1
fi

if [ "$NEED_REMOTE" -eq 1 ]; then
    command -v tar > /dev/null 2>&1 || die "'tar' is required to extract release archives"
    TARGET=$(detect_release_target)
    if [ -n "$REQ_VERSION" ]; then
        TAG="$REQ_VERSION"
    elif [ "$DO_ROLLING" -eq 1 ]; then
        TAG="rolling"
    else
        TAG=$(http_get_text "https://api.github.com/repos/${TINOC_REPO}/releases/latest" 2> /dev/null | sed -n 's/.*"tag_name"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' | head -n 1 || true)
        if [ -z "$TAG" ]; then
            TAG="rolling"
        fi
    fi

    PKG="tinoc-${TAG}-${TARGET}"
    TARBALL="${PKG}.tar.gz"
    BASE_URL="https://github.com/${TINOC_REPO}/releases/download/${TAG}"
    REMOTE_TMP=$(mktemp -d 2> /dev/null || mktemp -d -t tinoc_install)
    trap cleanup_remote_tmp EXIT INT TERM

    printf "%s%stinoc[FETCH]%s %s%s%s (%s)\n"         "$C_BOLD" "$C_CYAN" "$C_RESET" "$C_BOLD" "$TAG" "$C_RESET" "$TARGET" >&2
    http_download_file "${BASE_URL}/${TARBALL}" "${REMOTE_TMP}/${TARBALL}"         || die "failed to download ${BASE_URL}/${TARBALL}"

    # Verify SHA-256 checksum when SHA256SUMS.txt and a sha256 tool are available
    if http_download_file "${BASE_URL}/SHA256SUMS.txt" "${REMOTE_TMP}/SHA256SUMS.txt" 2> /dev/null; then
        EXPECTED_SHA=$(awk -v f="$TARBALL" '$2 == f || $2 == "*" f { print $1; exit }' "${REMOTE_TMP}/SHA256SUMS.txt")
        if [ -n "$EXPECTED_SHA" ]; then
            ACTUAL_SHA=""
            if command -v sha256sum > /dev/null 2>&1; then
                ACTUAL_SHA=$(sha256sum "${REMOTE_TMP}/${TARBALL}" | awk '{ print $1 }')
            elif command -v shasum > /dev/null 2>&1; then
                ACTUAL_SHA=$(shasum -a 256 "${REMOTE_TMP}/${TARBALL}" | awk '{ print $1 }')
            fi
            if [ -n "$ACTUAL_SHA" ] && [ "$ACTUAL_SHA" != "$EXPECTED_SHA" ]; then
                die "SHA-256 checksum mismatch for ${TARBALL} (expected ${EXPECTED_SHA}, got ${ACTUAL_SHA})"
            fi
        fi
    else
        printf "%s%stinoc[FETCH]%s %swarning:%s SHA256SUMS.txt unavailable; skipping checksum verification\n" "$C_BOLD" "$C_YELLOW" "$C_RESET" "$C_BOLD" "$C_RESET" >&2
    fi

    tar -xzf "${REMOTE_TMP}/${TARBALL}" -C "$REMOTE_TMP"
    [ -d "${REMOTE_TMP}/${PKG}" ] || die "unexpected archive layout (missing '${PKG}')"
    cd "${REMOTE_TMP}/${PKG}"
    DO_BUILD=0
fi

# === auto-detect pre-built release archive ===

if [ "$DO_BUILD" -eq 1 ] && [ ! -f "./build.sh" ] && [ -x "./out/tinoc" ]; then
    DO_BUILD=0
fi

# === skip reinstall when archive VERSION already matches installed VERSION ===

if [ "$DO_FORCE" -eq 0 ] && [ -f "./VERSION" ] && [ -f "$VERSION_FILE" ] && [ -x "$BIN_DEST" ]; then
    if cmp -s "./VERSION" "$VERSION_FILE"; then
        INSTALLED_VER=$("$BIN_DEST" --version 2> /dev/null | head -n 1 || printf "tinoc")
        printf "%s%stinoc[INSTALL]%s%s: %s%s\n" "$C_BOLD" "$C_CYAN" "$C_RESET" "$C_BOLD" "$TINOC_HOME" "$C_RESET" >&2
        printf "  %s╰─%s %s%sok%s     already up to date (%s — pass --force to reinstall)\n"             "$C_DIM" "$C_RESET" "$C_BOLD" "$C_GREEN" "$C_RESET" "$INSTALLED_VER" >&2
        exit 0
    fi
fi

if [ "$DO_BUILD" -eq 1 ]; then
    [ -f "./build.sh" ] || die "build.sh not found in '$SCRIPT_DIR' (and no pre-built ./out/tinoc found)"
    sh ./build.sh release
fi

[ -x "./out/tinoc" ] || die "compiled binary './out/tinoc' not found (run without --no-build)"

# === install binary, std & syntax (atomic binary swap) ===

mkdir -p "$BIN_DIR"
BIN_TMP=$(make_tmp_file "$BIN_DEST")
cp "./out/tinoc" "$BIN_TMP"
chmod 755 "$BIN_TMP"
mv -f "$BIN_TMP" "$BIN_DEST"

if [ -d "./lib/tcc" ]; then
    SRC_TCC_REAL=$(resolve_path "./lib/tcc")
    DST_TCC_REAL=$(resolve_path "$TCC_DIR")
    if [ "$SRC_TCC_REAL" != "$DST_TCC_REAL" ]; then
        rm -rf "$TCC_DIR"
        mkdir -p "$TCC_DIR"
        cp -R "./lib/tcc/." "$TCC_DIR/"
    fi
fi

if [ -d "./std" ]; then
    SRC_STD_REAL=$(resolve_path "./std")
    DST_STD_REAL=$(resolve_path "$STD_DIR")
    if [ "$SRC_STD_REAL" = "$DST_STD_REAL" ]; then
        die "refusing to overwrite source directory '$SRC_STD_REAL'"
    fi
    rm -rf "$STD_DIR"
    mkdir -p "$STD_DIR"
    cp -R "./std/." "$STD_DIR/"
fi

if [ -d "./syntax" ]; then
    SRC_SYNTAX_REAL=$(resolve_path "./syntax")
    DST_SYNTAX_REAL=$(resolve_path "$SYNTAX_DIR")
    if [ "$SRC_SYNTAX_REAL" = "$DST_SYNTAX_REAL" ]; then
        die "refusing to overwrite source directory '$SRC_SYNTAX_REAL'"
    fi
    rm -rf "$SYNTAX_DIR"
    mkdir -p "$SYNTAX_DIR"
    cp -R "./syntax/." "$SYNTAX_DIR/"
fi

if [ -d "./fonts" ]; then
    SRC_FONTS_REAL=$(resolve_path "./fonts")
    DST_FONTS_REAL=$(resolve_path "$FONTS_DIR")
    if [ "$SRC_FONTS_REAL" = "$DST_FONTS_REAL" ]; then
        die "refusing to overwrite source directory '$SRC_FONTS_REAL'"
    fi
    rm -rf "$FONTS_DIR"
    mkdir -p "$FONTS_DIR"
    cp -R "./fonts/." "$FONTS_DIR/"
fi

# === verify installed binary ===

INSTALLED_VER=$("$BIN_DEST" --version 2> /dev/null | head -n 1 || true)
[ -n "$INSTALLED_VER" ] || INSTALLED_VER="tinoc"

if [ -f "./VERSION" ]; then
    cp "./VERSION" "$VERSION_FILE"
else
    GIT_SHA=$(git rev-parse --short HEAD 2> /dev/null || printf "local")
    printf 'version=%s\ncommit=%s\n' "$INSTALLED_VER" "$GIT_SHA" > "$VERSION_FILE"
fi

# === configure shell PATH & optional Helix LSP ===

UPDATED_SHELLS=""
if [ "$DO_PATH" -eq 1 ]; then
    configure_shell_env
fi

HELIX_STATUS=""
if [ "$DO_HELIX" -eq 1 ]; then
    configure_helix
fi

# === report ===

printf "%s%stinoc[INSTALL]%s%s: %s%s\n" \
    "$C_BOLD" "$C_CYAN" "$C_RESET" "$C_BOLD" "$TINOC_HOME" "$C_RESET" >&2
printf "  %s╭─[%s %s%s%s %s]%s\n" \
    "$C_DIM" "$C_RESET" "$C_CYAN" "$INSTALLED_VER" "$C_RESET" "$C_DIM" "$C_RESET" >&2
printf "  %s├─%s bin    %s%s%s\n" "$C_DIM" "$C_RESET" "$C_DIM" "$BIN_DEST" "$C_RESET" >&2
if [ -d "$STD_DIR" ]; then
    printf "  %s├─%s std    %s%s%s\n" "$C_DIM" "$C_RESET" "$C_DIM" "$STD_DIR" "$C_RESET" >&2
fi
if [ -d "$SYNTAX_DIR" ]; then
    printf "  %s├─%s syntax %s%s%s\n" "$C_DIM" "$C_RESET" "$C_DIM" "$SYNTAX_DIR" "$C_RESET" >&2
fi
if [ -d "$FONTS_DIR" ]; then
    printf "  %s├─%s fonts  %s%s%s\n" "$C_DIM" "$C_RESET" "$C_DIM" "$FONTS_DIR" "$C_RESET" >&2
fi
printf "  %s├─%s lsp    %s%s lsp%s\n" "$C_DIM" "$C_RESET" "$C_DIM" "$BIN_DEST" "$C_RESET" >&2
if [ -n "$UPDATED_SHELLS" ]; then
    printf "  %s├─%s env    %sPATH updated (%s)%s\n" "$C_DIM" "$C_RESET" "$C_DIM" "$UPDATED_SHELLS" "$C_RESET" >&2
fi
if [ -n "$HELIX_STATUS" ]; then
    printf "  %s├─%s helix  %s%s%s\n" "$C_DIM" "$C_RESET" "$C_DIM" "$HELIX_STATUS" "$C_RESET" >&2
fi
printf "  %s╰─%s %s%sok%s     ready\n" "$C_DIM" "$C_RESET" "$C_BOLD" "$C_GREEN" "$C_RESET" >&2

# === manual environment hints (only when --no-path was used) ===

if [ "$DO_PATH" -eq 0 ]; then
    NEED_PATH=0
    case ":${PATH:-}:" in
        *":$BIN_DIR:"*) ;;
        *) NEED_PATH=1 ;;
    esac

    NEED_STD=0
    if [ "$TINOC_HOME" != "$DEFAULT_HOME" ] && [ -d "$STD_DIR" ] && [ "${TINOC_STD:-}" != "$STD_DIR" ]; then
        NEED_STD=1
    fi

    if [ "$NEED_PATH" -eq 1 ] || [ "$NEED_STD" -eq 1 ]; then
        printf "\n  %s╭─[%s %sshell setup%s %s]%s\n" \
            "$C_DIM" "$C_RESET" "$C_YELLOW" "$C_RESET" "$C_DIM" "$C_RESET" >&2
        if [ "$NEED_PATH" -eq 1 ]; then
            printf "  %s├─%s fish:       %sfish_add_path %s%s\n" \
                "$C_DIM" "$C_RESET" "$C_CYAN" "$BIN_DIR" "$C_RESET" >&2
            if [ "$NEED_STD" -eq 1 ]; then
                printf "  %s├─%s bash/zsh:   %sexport PATH=\"%s:\$PATH\"%s\n" \
                    "$C_DIM" "$C_RESET" "$C_CYAN" "$BIN_DIR" "$C_RESET" >&2
            else
                printf "  %s╰─%s bash/zsh:   %sexport PATH=\"%s:\$PATH\"%s\n" \
                    "$C_DIM" "$C_RESET" "$C_CYAN" "$BIN_DIR" "$C_RESET" >&2
            fi
        fi
        if [ "$NEED_STD" -eq 1 ]; then
            printf "  %s├─%s fish:       %sset -Ux TINOC_STD %s%s\n" \
                "$C_DIM" "$C_RESET" "$C_CYAN" "$STD_DIR" "$C_RESET" >&2
            printf "  %s╰─%s bash/zsh:   %sexport TINOC_STD=\"%s\"%s\n" \
                "$C_DIM" "$C_RESET" "$C_CYAN" "$STD_DIR" "$C_RESET" >&2
        fi
    fi
fi
