#!/usr/bin/env sh
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
BIN="${TINOC_BIN:-$REPO_ROOT/out/tinoc}"

if [ ! -x "$BIN" ]; then
    printf "error: compiler binary not found at '%s' (run ./build.sh first)\n" "$BIN" >&2
    exit 1
fi

export NO_COLOR=1
BASE_TMP="${TMPDIR:-/tmp}"
BASE_TMP="${BASE_TMP%/}"
WORK_DIR="$BASE_TMP/tinoc_suite_pkg_$$"
rm -rf "$WORK_DIR"
mkdir -p "$WORK_DIR"
trap 'rm -rf "$WORK_DIR"' EXIT INT TERM

PASS=0
FAIL=0

sed_inplace() {
    sed "$1" "$2" > "$2.tmp" && mv "$2.tmp" "$2"
}

pass() {
    PASS=$((PASS + 1))
}

fail() {
    FAIL=$((FAIL + 1))
    printf "  [FAIL] %s\n" "$1" >&2
    if [ -n "${2:-}" ] && [ -f "$2" ]; then
        sed 's/^/         /' "$2" >&2
    fi
}

assert_file_exists() {
    if [ -f "$1" ]; then
        pass
    else
        fail "$2 (missing file: $1)"
    fi
}

assert_file_missing() {
    if [ ! -e "$1" ]; then
        pass
    else
        fail "$2 (unexpected path exists: $1)"
    fi
}

assert_dir_exists() {
    if [ -d "$1" ]; then
        pass
    else
        fail "$2 (missing dir: $1)"
    fi
}

assert_contains() {
    if grep -Fq -- "$2" "$1" 2> /dev/null; then
        pass
    else
        fail "$3 (expected '$2' in $1)" "$1"
    fi
}

assert_not_contains() {
    if ! grep -Fq -- "$2" "$1" 2> /dev/null; then
        pass
    else
        fail "$3 (unexpected '$2' in $1)" "$1"
    fi
}

printf "=== tinoc project, .tncc & pkg suite ===\n"

# --- 1. CLI help & C11 defaults ---
"$BIN" --help > "$WORK_DIR/help.txt" 2>&1
assert_contains "$WORK_DIR/help.txt" "Tinoc compiler & toolchain" "help banner"
assert_contains "$WORK_DIR/help.txt" "pkg <subcmd>" "help lists pkg subcommand"
assert_contains "$WORK_DIR/help.txt" "--c11 / --c23" "help lists --c11 / --c23"
assert_contains "$WORK_DIR/help.txt" "--offline" "help lists --offline"

# --- 2. `tinoc new` (binary project) lifecycle ---
"$BIN" new "$WORK_DIR/app_bin" > "$WORK_DIR/new_bin.log" 2>&1
assert_file_exists "$WORK_DIR/app_bin/tinoc.tncc" "new creates tinoc.tncc"
assert_file_exists "$WORK_DIR/app_bin/.gitignore" "new creates .gitignore"
assert_file_exists "$WORK_DIR/app_bin/src/main.tnc" "new creates src/main.tnc"
assert_contains "$WORK_DIR/app_bin/tinoc.tncc" 'c_std: "c11"' "default c_std is c11"

(
    cd "$WORK_DIR/app_bin"
    "$BIN" build > "$WORK_DIR/build.log" 2>&1
)
assert_file_exists "$WORK_DIR/app_bin/tinoc-out/debug/app_bin" "build emits debug binary"

(
    cd "$WORK_DIR/app_bin"
    "$BIN" run > "$WORK_DIR/run.log" 2>&1
)
assert_contains "$WORK_DIR/run.log" "Hello from app_bin! res = (12, 8)" "run executes starter app"

(
    cd "$WORK_DIR/app_bin"
    "$BIN" test > "$WORK_DIR/test.log" 2>&1
)
assert_contains "$WORK_DIR/test.log" "1/1 passed" "starter #test passes"

(
    cd "$WORK_DIR/app_bin"
    "$BIN" fmt --check > "$WORK_DIR/fmt.log" 2>&1
)
assert_contains "$WORK_DIR/fmt.log" "0 unformatted" "starter template passes fmt --check"

(
    cd "$WORK_DIR/app_bin"
    "$BIN" clean > "$WORK_DIR/clean.log" 2>&1
)
assert_file_missing "$WORK_DIR/app_bin/tinoc-out" "clean removes tinoc-out"
assert_dir_exists "$WORK_DIR/app_bin/.tinoc" "clean preserves .tinoc cache"

(
    cd "$WORK_DIR/app_bin"
    "$BIN" clean --all > "$WORK_DIR/clean_all.log" 2>&1
)
assert_file_missing "$WORK_DIR/app_bin/.tinoc" "clean --all removes .tinoc"

# --- 3. `tinoc init --lib`, `--force`, config discovery & CLI overrides ---
mkdir -p "$WORK_DIR/lib_init"
(
    cd "$WORK_DIR/lib_init"
    "$BIN" init --lib --name custom_math > "$WORK_DIR/init_lib.log" 2>&1
)
assert_file_exists "$WORK_DIR/lib_init/src/mod.tnc" "init --lib creates src/mod.tnc"
assert_contains "$WORK_DIR/lib_init/tinoc.tncc" 'name: "custom_math"' "init --name sets package name"
assert_contains "$WORK_DIR/lib_init/tinoc.tncc" 'kind: "lib"' "init --lib sets kind lib"

if (
    cd "$WORK_DIR/lib_init"
    "$BIN" init --lib > "$WORK_DIR/init_dup.log" 2>&1
); then
    fail "init without --force should fail when tinoc.tncc exists"
else
    pass
fi

(
    cd "$WORK_DIR/lib_init"
    "$BIN" init --lib --force > "$WORK_DIR/init_force.log" 2>&1
    "$BIN" check > "$WORK_DIR/lib_check.log" 2>&1
    "$BIN" test > "$WORK_DIR/lib_test.log" 2>&1
)
assert_contains "$WORK_DIR/lib_test.log" "1/1 passed" "library template #test passes"

# Upward config discovery from src/ + CLI -o override
(
    cd "$WORK_DIR/app_bin/src"
    "$BIN" build -o "$WORK_DIR/app_bin/override_bin" > "$WORK_DIR/override.log" 2>&1
)
assert_file_exists "$WORK_DIR/app_bin/override_bin" "CLI -o overrides tinoc.tncc out_dir"

# --- 4. `.tncc` schema validation & diagnostics ---
mkdir -p "$WORK_DIR/bad_cfg"
printf '{ package: { name: "bad", entyr: "src/main.tnc" } }\n' > "$WORK_DIR/bad_cfg/tinoc.tncc"
printf 'proc main(): c_int { return 0; }\n' > "$WORK_DIR/bad_cfg/main.tnc"
if (
    cd "$WORK_DIR/bad_cfg"
    "$BIN" check > "$WORK_DIR/bad_key.log" 2>&1
); then
    fail "unknown key in tinoc.tncc should fail"
else
    assert_contains "$WORK_DIR/bad_key.log" "unknown key 'entyr'" "reports unknown key"
    assert_contains "$WORK_DIR/bad_key.log" "did you mean 'entry'?" "suggests closest key"
fi

printf '{ package: { name: "a", name: "b" } }\n' > "$WORK_DIR/bad_cfg/tinoc.tncc"
if (
    cd "$WORK_DIR/bad_cfg"
    "$BIN" check > "$WORK_DIR/dup_key.log" 2>&1
); then
    fail "duplicate key in tinoc.tncc should fail"
else
    assert_contains "$WORK_DIR/dup_key.log" "duplicate" "reports duplicate key"
fi

# --- 5. Phase 2A: `tinoc pkg` local path & workspace dependencies ---
"$BIN" new "$WORK_DIR/pkg_local/vec_lib" --lib > /dev/null 2>&1
"$BIN" new "$WORK_DIR/pkg_local/consumer" > /dev/null 2>&1

(
    cd "$WORK_DIR/pkg_local/consumer"
    "$BIN" pkg list > "$WORK_DIR/pkg_empty.log" 2>&1
)
assert_contains "$WORK_DIR/pkg_empty.log" "(no dependencies)" "pkg list on empty deps"

(
    cd "$WORK_DIR/pkg_local/consumer"
    "$BIN" pkg add vec_lib --path ../vec_lib > "$WORK_DIR/pkg_add_path.log" 2>&1
    "$BIN" pkg list > "$WORK_DIR/pkg_list_path.log" 2>&1
)
assert_contains "$WORK_DIR/pkg_add_path.log" "added 'vec_lib'" "pkg add reports added"
assert_contains "$WORK_DIR/pkg_local/consumer/tinoc.tncc" "// Project metadata" "pkg add preserves comments"
assert_contains "$WORK_DIR/pkg_list_path.log" "vec_lib  path: ../vec_lib" "pkg list shows path dep"

printf '%s\n' \
    'import vec_lib;' \
    'extern <stdio.h> { proc printf(fmt: c_str, ...): c_int; }' \
    'proc main(): c_int {' \
    '    mut c: vec_lib.Counter = vec_lib.counter_new(4, 6);' \
    '    printf("path_dep=%d\n", vec_lib.counter_next(&mut c));' \
    '    return 0;' \
    '}' > "$WORK_DIR/pkg_local/consumer/src/main.tnc"

(
    cd "$WORK_DIR/pkg_local/consumer"
    "$BIN" run > "$WORK_DIR/pkg_run_path.log" 2>&1
)
assert_contains "$WORK_DIR/pkg_run_path.log" "path_dep=10" "resolves and runs local path dependency"

# Re-adding updates in place without duplicating key
(
    cd "$WORK_DIR/pkg_local/consumer"
    "$BIN" pkg add vec_lib --path ../vec_lib > "$WORK_DIR/pkg_readd.log" 2>&1
)
assert_contains "$WORK_DIR/pkg_readd.log" "updated 'vec_lib'" "re-adding dep reports updated"

(
    cd "$WORK_DIR/pkg_local/consumer"
    "$BIN" pkg remove vec_lib > "$WORK_DIR/pkg_rm.log" 2>&1
    "$BIN" pkg list > "$WORK_DIR/pkg_after_rm.log" 2>&1
)
assert_contains "$WORK_DIR/pkg_rm.log" "removed 'vec_lib'" "pkg remove reports removed"
assert_contains "$WORK_DIR/pkg_after_rm.log" "(no dependencies)" "deps empty after remove"

# Workspace dependency resolution
mkdir -p "$WORK_DIR/ws/crates"
printf '%s\n' \
    '{' \
    '    package: { name: "ws_root", kind: "workspace" },' \
    '    workspace: { members: ["crates/core", "crates/app"] },' \
    '}' > "$WORK_DIR/ws/tinoc.tncc"
"$BIN" new "$WORK_DIR/ws/crates/core" --lib > /dev/null 2>&1
"$BIN" new "$WORK_DIR/ws/crates/app" > /dev/null 2>&1
(
    cd "$WORK_DIR/ws/crates/app"
    "$BIN" pkg add core --workspace > "$WORK_DIR/ws_add.log" 2>&1
)
printf '%s\n' \
    'import core;' \
    'extern <stdio.h> { proc printf(fmt: c_str, ...): c_int; }' \
    'proc main(): c_int {' \
    '    mut c: core.Counter = core.counter_new(1, 2);' \
    '    printf("ws_dep=%d\n", core.counter_next(&mut c));' \
    '    return 0;' \
    '}' > "$WORK_DIR/ws/crates/app/src/main.tnc"
(
    cd "$WORK_DIR/ws/crates/app"
    "$BIN" run > "$WORK_DIR/ws_run.log" 2>&1
)
assert_contains "$WORK_DIR/ws_run.log" "ws_dep=3" "resolves workspace member dependency"

# --- 6. Phase 2B: Git deps, `tinoc.lock`, tag/branch updates, `sync` & `--offline` ---
if command -v git > /dev/null 2>&1; then
    "$BIN" new "$WORK_DIR/git_remote" --lib > /dev/null 2>&1
    (
        cd "$WORK_DIR/git_remote"
        git init -q
        git config user.email "test@tinoc.local"
        git config user.name "Tinoc Test"
        git add .
        git commit -q -m "v0.1.0"
        git tag v0.1.0
        printf '\npub proc magic(): i32 { return 42; }\n' >> src/mod.tnc
        git add .
        git commit -q -m "v0.2.0"
        git tag v0.2.0
    )
    REV_V1=$(git -C "$WORK_DIR/git_remote" rev-parse v0.1.0)
    REV_V2=$(git -C "$WORK_DIR/git_remote" rev-parse v0.2.0)

    "$BIN" new "$WORK_DIR/git_app" > /dev/null 2>&1
    (
        cd "$WORK_DIR/git_app"
        "$BIN" pkg add git_remote --git "$WORK_DIR/git_remote" --tag v0.1.0 > "$WORK_DIR/git_add1.log" 2>&1
    )
    assert_file_exists "$WORK_DIR/git_app/tinoc.lock" "git add generates tinoc.lock"
    assert_contains "$WORK_DIR/git_app/tinoc.lock" "$REV_V1" "tinoc.lock pins v0.1.0 commit"

    # Upgrade to v0.2.0
    (
        cd "$WORK_DIR/git_app"
        "$BIN" pkg add git_remote --git "$WORK_DIR/git_remote" --tag v0.2.0 > "$WORK_DIR/git_add2.log" 2>&1
        "$BIN" pkg list > "$WORK_DIR/git_list.log" 2>&1
    )
    assert_contains "$WORK_DIR/git_app/tinoc.lock" "$REV_V2" "tinoc.lock updates to v0.2.0 commit"
    assert_contains "$WORK_DIR/git_list.log" "git:" "pkg list displays git source"

    printf '%s\n' \
        'import git_remote;' \
        'extern <stdio.h> { proc printf(fmt: c_str, ...): c_int; }' \
        'proc main(): c_int {' \
        '    printf("git_magic=%d\n", git_remote.magic());' \
        '    return 0;' \
        '}' > "$WORK_DIR/git_app/src/main.tnc"

    # Delete .tinoc cache: --offline should fail, then `pkg sync` restores from lockfile
    rm -rf "$WORK_DIR/git_app/.tinoc"
    if (
        cd "$WORK_DIR/git_app"
        "$BIN" check --offline > "$WORK_DIR/git_offline_fail.log" 2>&1
    ); then
        fail "check --offline should fail when git package cache is missing"
    else
        pass
    fi

    (
        cd "$WORK_DIR/git_app"
        "$BIN" pkg sync > "$WORK_DIR/git_sync.log" 2>&1
        "$BIN" run --offline > "$WORK_DIR/git_run_offline.log" 2>&1
    )
    assert_contains "$WORK_DIR/git_sync.log" "tinoc.lock up to date" "pkg sync restores cached checkout"
    assert_contains "$WORK_DIR/git_run_offline.log" "git_magic=42" "run --offline works after sync"

    # Removing git dep cleans up checkout & tinoc.lock
    (
        cd "$WORK_DIR/git_app"
        "$BIN" pkg remove git_remote > "$WORK_DIR/git_rm.log" 2>&1
    )
    assert_file_missing "$WORK_DIR/git_app/tinoc.lock" "removing last git dep deletes tinoc.lock"
    assert_not_contains "$WORK_DIR/git_app/tinoc.tncc" "git_remote" "tinoc.tncc cleaned of removed dep"
fi


# --- 7. Security hardening: path traversal, dep name, git arg injection, format-string ---

# 7a. build.out_dir path traversal rejection in `tinoc clean` (external dirs preserved)
mkdir -p "$WORK_DIR/outside_rel" "$WORK_DIR/outside_abs" "$WORK_DIR/clean_trav/src"
printf 'keep_rel\n' > "$WORK_DIR/outside_rel/keep.txt"
printf 'keep_abs\n' > "$WORK_DIR/outside_abs/keep.txt"
printf 'proc main(): c_int { return 0; }\n' > "$WORK_DIR/clean_trav/src/main.tnc"

printf '{ package: { name: "clean_trav" }, build: { out_dir: "../outside_rel" } }\n' \
    > "$WORK_DIR/clean_trav/tinoc.tncc"
if (
    cd "$WORK_DIR/clean_trav"
    "$BIN" clean > "$WORK_DIR/clean_trav_rel.log" 2>&1
); then
    fail "clean should reject relative traversal build.out_dir"
else
    assert_contains "$WORK_DIR/clean_trav_rel.log" "invalid build.out_dir" "clean rejects ../outside out_dir"
fi
assert_file_exists "$WORK_DIR/outside_rel/keep.txt" "clean did not delete ../outside directory"

printf '{ package: { name: "clean_trav" }, build: { out_dir: "%s/outside_abs" } }\n' "$WORK_DIR" \
    > "$WORK_DIR/clean_trav/tinoc.tncc"
if (
    cd "$WORK_DIR/clean_trav"
    "$BIN" clean > "$WORK_DIR/clean_trav_abs.log" 2>&1
); then
    fail "clean should reject absolute build.out_dir"
else
    assert_contains "$WORK_DIR/clean_trav_abs.log" "invalid build.out_dir" "clean rejects absolute out_dir"
fi
assert_file_exists "$WORK_DIR/outside_abs/keep.txt" "clean did not delete absolute outside directory"

# 7b. Malicious dependency name rejection in `tinoc pkg add` / `tinoc pkg remove`
"$BIN" new "$WORK_DIR/sec_pkg" > /dev/null 2>&1
for bad_dep in "../evil" "a/b"; do
    if (
        cd "$WORK_DIR/sec_pkg"
        "$BIN" pkg add "$bad_dep" --path ../pkg_local/vec_lib > "$WORK_DIR/bad_dep_add.log" 2>&1
    ); then
        fail "pkg add should reject malicious dep name '$bad_dep'"
    else
        pass
    fi
    if (
        cd "$WORK_DIR/sec_pkg"
        "$BIN" pkg remove "$bad_dep" > "$WORK_DIR/bad_dep_rm.log" 2>&1
    ); then
        fail "pkg remove should reject malicious dep name '$bad_dep'"
    else
        pass
    fi
done

# 7c. Git argument injection rejection in `tinoc pkg add --git`
PWN_FILE="$WORK_DIR/git_pwn_sentinel"
rm -f "$PWN_FILE"
if (
    cd "$WORK_DIR/sec_pkg"
    "$BIN" pkg add evil_opt --git "--upload-pack=touch $PWN_FILE" > "$WORK_DIR/git_inj1.log" 2>&1
); then
    fail "pkg add --git should reject leading-dash --upload-pack injection"
else
    pass
fi
assert_file_missing "$PWN_FILE" "git --upload-pack injection did not execute"

if (
    cd "$WORK_DIR/sec_pkg"
    "$BIN" pkg add evil_ext --git "ext::sh -c touch% $PWN_FILE" > "$WORK_DIR/git_inj2.log" 2>&1
); then
    fail "pkg add --git should reject ext:: protocol injection"
else
    pass
fi
assert_file_missing "$PWN_FILE" "git ext:: injection did not execute"

# 7d. `tinoc test` on filename containing `%s%n` (format-string safety)
mkdir -p "$WORK_DIR/fmt_str_test"
printf '%s\n' \
    '#test' \
    'proc t_fmt_safe(): void {' \
    '    let x: i32 = 1 + 1;' \
    '    let _ = x;' \
    '}' > "$WORK_DIR/fmt_str_test/evil_%s%n.tnc"
(
    cd "$WORK_DIR/fmt_str_test"
    "$BIN" test "$WORK_DIR/fmt_str_test/evil_%s%n.tnc" > "$WORK_DIR/fmt_str_test.log" 2>&1
)
assert_contains "$WORK_DIR/fmt_str_test.log" "1/1 passed" "tinoc test handles %s%n filename safely"

# --- 8. CLI & .tncc edge cases: trailing slash, fmt override, offline, sub-clean, escapes ---

# 8a. `tinoc new trailing_app/` strips trailing slash for project name
"$BIN" new "$WORK_DIR/trailing_app/" > "$WORK_DIR/new_trailing.log" 2>&1
assert_file_exists "$WORK_DIR/trailing_app/tinoc.tncc" "new with trailing slash creates tinoc.tncc"
assert_contains "$WORK_DIR/trailing_app/tinoc.tncc" 'name: "trailing_app"' "new trailing slash yields valid name"

# 8b. `tinoc fmt --style classic` overrides tinoc.tncc `fmt.style: "modern"`
"$BIN" new "$WORK_DIR/fmt_override" > /dev/null 2>&1
printf '%s\n' \
    '{' \
    '    package: { name: "fmt_override", kind: "bin", entry: "src/main.tnc" },' \
    '    fmt: { style: "modern" },' \
    '}' > "$WORK_DIR/fmt_override/tinoc.tncc"
printf 'proc main(): c_int { return 0; }\n' > "$WORK_DIR/fmt_override/src/main.tnc"
(
    cd "$WORK_DIR/fmt_override"
    "$BIN" fmt --style classic src/main.tnc > "$WORK_DIR/fmt_override.log" 2>&1
)
assert_contains "$WORK_DIR/fmt_override/src/main.tnc" "proc main(): c_int" "fmt --style classic keeps signature"
if grep -Fq "proc main(): c_int {" "$WORK_DIR/fmt_override/src/main.tnc"; then
    fail "fmt --style classic should override modern brace style in tinoc.tncc" "$WORK_DIR/fmt_override/src/main.tnc"
else
    pass
fi

# 8c. `tinoc pkg sync --offline` and `tinoc pkg update --offline` reject network fetch
if (
    cd "$WORK_DIR/sec_pkg"
    "$BIN" pkg sync --offline > "$WORK_DIR/pkg_sync_off.log" 2>&1
); then
    fail "pkg sync --offline should fail"
else
    assert_contains "$WORK_DIR/pkg_sync_off.log" "--offline" "pkg sync --offline reports offline rejection"
fi

if (
    cd "$WORK_DIR/sec_pkg"
    "$BIN" pkg update --offline > "$WORK_DIR/pkg_upd_off.log" 2>&1
); then
    fail "pkg update --offline should fail"
else
    assert_contains "$WORK_DIR/pkg_upd_off.log" "--offline" "pkg update --offline reports offline rejection"
fi

# 8d. `tinoc clean --all` run from subdirectory (`src/`) cleans `<project_root>/.tinoc`
"$BIN" new "$WORK_DIR/sub_clean" > /dev/null 2>&1
(
    cd "$WORK_DIR/sub_clean"
    "$BIN" build > "$WORK_DIR/sub_clean_build.log" 2>&1
)
assert_dir_exists "$WORK_DIR/sub_clean/.tinoc" "build creates .tinoc before sub-clean"
(
    cd "$WORK_DIR/sub_clean/src"
    "$BIN" clean --all > "$WORK_DIR/sub_clean.log" 2>&1
)
assert_file_missing "$WORK_DIR/sub_clean/.tinoc" "clean --all from src/ removes project_root/.tinoc"
assert_file_missing "$WORK_DIR/sub_clean/tinoc-out" "clean --all from src/ removes project_root/tinoc-out"

# 8e. `tinoc.tncc` malformed config rejection & valid \u0041 escape decoding
mkdir -p "$WORK_DIR/tncc_edge/src"
printf 'proc main(): c_int { return 0; }\n' > "$WORK_DIR/tncc_edge/src/main.tnc"

# Malformed float `1e`
printf '{ package: { name: "x" }, build: { opt: 1e } }\n' > "$WORK_DIR/tncc_edge/tinoc.tncc"
if (
    cd "$WORK_DIR/tncc_edge"
    "$BIN" check > "$WORK_DIR/tncc_1e.log" 2>&1
); then
    fail "tinoc.tncc should reject malformed float 1e"
else
    pass
fi

# Malformed float `1e2e3`
printf '{ package: { name: "x" }, build: { opt: 1e2e3 } }\n' > "$WORK_DIR/tncc_edge/tinoc.tncc"
if (
    cd "$WORK_DIR/tncc_edge"
    "$BIN" check > "$WORK_DIR/tncc_1e2e3.log" 2>&1
); then
    fail "tinoc.tncc should reject malformed float 1e2e3"
else
    pass
fi

# Embedded `\0` escape
printf '{ package: { name: "bad\\0name" } }\n' > "$WORK_DIR/tncc_edge/tinoc.tncc"
if (
    cd "$WORK_DIR/tncc_edge"
    "$BIN" check > "$WORK_DIR/tncc_nul.log" 2>&1
); then
    fail "tinoc.tncc should reject embedded \\0 escape"
else
    assert_contains "$WORK_DIR/tncc_nul.log" "NUL" "tinoc.tncc reports embedded NUL escape"
fi

# Unknown escape `\z`
printf '{ package: { name: "bad\\zname" } }\n' > "$WORK_DIR/tncc_edge/tinoc.tncc"
if (
    cd "$WORK_DIR/tncc_edge"
    "$BIN" check > "$WORK_DIR/tncc_unk.log" 2>&1
); then
    fail "tinoc.tncc should reject unknown escape \\z"
else
    assert_contains "$WORK_DIR/tncc_unk.log" "unknown escape" "tinoc.tncc reports unknown escape"
fi

# Valid `\u0041` escape decodes to "A"
printf '{ package: { name: "\\u0041pp", kind: "bin", entry: "src/main.tnc" } }\n' \
    > "$WORK_DIR/tncc_edge/tinoc.tncc"
(
    cd "$WORK_DIR/tncc_edge"
    "$BIN" build > "$WORK_DIR/tncc_u0041.log" 2>&1
)
assert_file_exists "$WORK_DIR/tncc_edge/tinoc-out/debug/App" "tinoc.tncc decodes \\u0041 to 'A'"

# Directory passed where file expected
mkdir -p "$WORK_DIR/dir_as_file"
if "$BIN" check "$WORK_DIR/dir_as_file" > "$WORK_DIR/dir_as_file.log" 2>&1; then
    fail "check should reject directory passed where file expected"
else
    assert_contains "$WORK_DIR/dir_as_file.log" "is a directory" "reports directory passed where file expected"
fi

# --- 9. Wave 1 regressions: UTF-16 surrogates, corrupt lockfile, deps: insert, — fd:: git protocol rejection, git URL change & git->path lock cleanup ---

# 9a. UTF-16 surrogate pair in tinoc.tncc accepted; lone surrogate rejected
mkdir -p "$WORK_DIR/tncc_utf16/src"
printf 'proc main(): c_int { return 0; }\n' > "$WORK_DIR/tncc_utf16/src/main.tnc"
printf '{ package: { name: "utf16_ok", description: "\\uD83D\\uDE00", kind: "bin", entry: "src/main.tnc" } }\n' \
    > "$WORK_DIR/tncc_utf16/tinoc.tncc"
if (
    cd "$WORK_DIR/tncc_utf16"
    "$BIN" check > "$WORK_DIR/tncc_surr_ok.log" 2>&1
); then
    pass
else
    fail "tinoc.tncc should accept valid UTF-16 surrogate pair" "$WORK_DIR/tncc_surr_ok.log"
fi

printf '{ package: { name: "utf16_bad", description: "\\uD83D", kind: "bin", entry: "src/main.tnc" } }\n' \
    > "$WORK_DIR/tncc_utf16/tinoc.tncc"
if (
    cd "$WORK_DIR/tncc_utf16"
    "$BIN" check > "$WORK_DIR/tncc_surr_bad.log" 2>&1
); then
    fail "tinoc.tncc should reject lone UTF-16 high surrogate"
else
    pass
fi

printf '{ package: { name: "utf16_bad2", description: "\\uDE00", kind: "bin", entry: "src/main.tnc" } }\n' \
    > "$WORK_DIR/tncc_utf16/tinoc.tncc"
if (
    cd "$WORK_DIR/tncc_utf16"
    "$BIN" check > "$WORK_DIR/tncc_surr_bad2.log" 2>&1
); then
    fail "tinoc.tncc should reject lone UTF-16 low surrogate"
else
    pass
fi

# 9b. Corrupt tinoc.lock fails hard instead of silently falling back to unpinned HEAD
"$BIN" new "$WORK_DIR/corrupt_lock" > /dev/null 2>&1
printf '{{{{ not valid tncc lockfile @@@\n' > "$WORK_DIR/corrupt_lock/tinoc.lock"
if (
    cd "$WORK_DIR/corrupt_lock"
    "$BIN" pkg sync > "$WORK_DIR/corrupt_lock.log" 2>&1
); then
    fail "corrupt tinoc.lock should fail hard instead of falling back to unpinned HEAD" "$WORK_DIR/corrupt_lock.log"
else
    assert_contains "$WORK_DIR/corrupt_lock.log" "malformed lockfile" "corrupt tinoc.lock rejected with malformed lockfile error"
fi

# 9c. pkg add when deps: is absent and last field has no trailing comma produces valid tinoc.tncc
mkdir -p "$WORK_DIR/no_deps_comma/src"
printf 'proc main(): c_int { return 0; }\n' > "$WORK_DIR/no_deps_comma/src/main.tnc"
printf '{\n    package: { name: "no_deps_comma", kind: "bin", entry: "src/main.tnc" }\n}\n' \
    > "$WORK_DIR/no_deps_comma/tinoc.tncc"
(
    cd "$WORK_DIR/no_deps_comma"
    "$BIN" pkg add vec_lib --path ../pkg_local/vec_lib > "$WORK_DIR/no_deps_add.log" 2>&1
    "$BIN" check > "$WORK_DIR/no_deps_check.log" 2>&1
)
assert_contains "$WORK_DIR/no_deps_comma/tinoc.tncc" "vec_lib" "pkg add inserts deps block when absent without trailing comma"
assert_contains "$WORK_DIR/no_deps_check.log" "ok" "tinoc.tncc remains valid after deps insertion"

# 9d. pkg add --git fd::evil rejected
if (
    cd "$WORK_DIR/sec_pkg"
    "$BIN" pkg add evil_fd --git "fd::evil" > "$WORK_DIR/git_inj_fd.log" 2>&1
); then
    fail "pkg add --git should reject fd:: protocol"
else
    pass
fi

# 9e. Git dep URL change re-clones cleanly & git->--path switch cleans up tinoc.lock
if command -v git > /dev/null 2>&1; then
    "$BIN" new "$WORK_DIR/git_remote_b" --lib > /dev/null 2>&1
    (
        cd "$WORK_DIR/git_remote_b"
        printf '\npub proc magic(): i32 { return 99; }\n' >> src/mod.tnc
        git init -q
        git config user.email "test@tinoc.local"
        git config user.name "Tinoc Test"
        git add .
        git commit -q -m "remote-b"
    )
    REV_B=$(git -C "$WORK_DIR/git_remote_b" rev-parse HEAD)

    "$BIN" new "$WORK_DIR/git_switch" > /dev/null 2>&1
    (
        cd "$WORK_DIR/git_switch"
        "$BIN" pkg add dep_a --git "$WORK_DIR/git_remote" > "$WORK_DIR/git_sw1.log" 2>&1
    )
    assert_file_exists "$WORK_DIR/git_switch/tinoc.lock" "initial git add creates tinoc.lock"

    # Change git dep URL to git_remote_b: must re-clone cleanly and update lockfile
    (
        cd "$WORK_DIR/git_switch"
        "$BIN" pkg add dep_a --git "$WORK_DIR/git_remote_b" > "$WORK_DIR/git_sw2.log" 2>&1
    )
    assert_contains "$WORK_DIR/git_switch/tinoc.lock" "$REV_B" "git URL change re-clones and updates tinoc.lock"
    printf '%s\n' \
        'import dep_a;' \
        'extern <stdio.h> { proc printf(fmt: c_str, ...): c_int; }' \
        'proc main(): c_int {' \
        '    printf("sw_magic=%d\n", dep_a.magic());' \
        '    return 0;' \
        '}' > "$WORK_DIR/git_switch/src/main.tnc"
    (
        cd "$WORK_DIR/git_switch"
        "$BIN" run > "$WORK_DIR/git_sw_run.log" 2>&1
    )
    assert_contains "$WORK_DIR/git_sw_run.log" "sw_magic=99" "re-cloned git URL provides new repo code"

    # Switch same dep from --git to --path: must clean up tinoc.lock
    (
        cd "$WORK_DIR/git_switch"
        "$BIN" pkg add dep_a --path ../pkg_local/vec_lib > "$WORK_DIR/git_sw_path.log" 2>&1
    )
    assert_file_missing "$WORK_DIR/git_switch/tinoc.lock" "switching last git dep to --path removes tinoc.lock"
fi


# --- 10. package.min_tinoc_version check ---
"$BIN" new "$WORK_DIR/minver_proj" > /dev/null 2>&1
assert_contains "$WORK_DIR/minver_proj/tinoc.tncc" "min_tinoc_version" "tinoc new includes min_tinoc_version"

# Older required version passes
printf '{ package: { name: "mv_ok", min_tinoc_version: "0.3.5-p1", kind: "bin", entry: "src/main.tnc" } }\n' \
    > "$WORK_DIR/minver_proj/tinoc.tncc"
if (
    cd "$WORK_DIR/minver_proj"
    "$BIN" check > "$WORK_DIR/mv_old.log" 2>&1
); then
    pass
else
    fail "min_tinoc_version 0.3.5-p1 should pass on current compiler" "$WORK_DIR/mv_old.log"
fi

# Exact current beta version passes
printf '{ package: { name: "mv_eq", min_tinoc_version: "beta-v1.0-p1", kind: "bin", entry: "src/main.tnc" } }\n' \
    > "$WORK_DIR/minver_proj/tinoc.tncc"
if (
    cd "$WORK_DIR/minver_proj"
    "$BIN" check > "$WORK_DIR/mv_eq.log" 2>&1
); then
    pass
else
    fail "min_tinoc_version beta-v1.0-p1 should pass on beta-v1.0-p1" "$WORK_DIR/mv_eq.log"
fi

# Stable 1.0.0 > beta-v1.0-p1 must fail
printf '{ package: { name: "mv_stable", min_tinoc_version: "1.0.0", kind: "bin", entry: "src/main.tnc" } }\n' \
    > "$WORK_DIR/minver_proj/tinoc.tncc"
if (
    cd "$WORK_DIR/minver_proj"
    "$BIN" check > "$WORK_DIR/mv_stable.log" 2>&1
); then
    fail "min_tinoc_version 1.0.0 should fail on beta-v1.0-p1"
else
    assert_contains "$WORK_DIR/minver_proj/tinoc.tncc" "1.0.0" "min_tinoc_version file written"
    assert_contains "$WORK_DIR/mv_stable.log" "too old" "stable 1.0.0 rejected on beta compiler"
fi

# Future major version 2.0.0 must fail
printf '{ package: { name: "mv_future", min_tinoc_version: "2.0.0", kind: "bin", entry: "src/main.tnc" } }\n' \
    > "$WORK_DIR/minver_proj/tinoc.tncc"
if (
    cd "$WORK_DIR/minver_proj"
    "$BIN" check > "$WORK_DIR/mv_future.log" 2>&1
); then
    fail "min_tinoc_version 2.0.0 should fail"
else
    assert_contains "$WORK_DIR/mv_future.log" "requires tinoc >= 2.0.0" "reports required vs current compiler version"
fi

# Malformed version string must fail
printf '{ package: { name: "mv_bad", min_tinoc_version: "not-a-version", kind: "bin", entry: "src/main.tnc" } }\n' \
    > "$WORK_DIR/minver_proj/tinoc.tncc"
if (
    cd "$WORK_DIR/minver_proj"
    "$BIN" check > "$WORK_DIR/mv_bad.log" 2>&1
); then
    fail "malformed min_tinoc_version should fail"
else
    assert_contains "$WORK_DIR/mv_bad.log" "invalid 'package.min_tinoc_version'" "reports invalid min_tinoc_version syntax"
fi


# --- 11. package.fingerprint generation, validation, and tinoc.lock recording ---
"$BIN" new "$WORK_DIR/fp_proj" > /dev/null 2>&1
assert_contains "$WORK_DIR/fp_proj/tinoc.tncc" "fingerprint: \"0x" "tinoc new generates hex fingerprint"

if (
    cd "$WORK_DIR/fp_proj"
    "$BIN" check > "$WORK_DIR/fp_gen.log" 2>&1
); then
    pass
else
    fail "generated fingerprint should pass tinoc check" "$WORK_DIR/fp_gen.log"
fi

# Valid explicit fingerprint passes
printf '{ package: { name: "fp_ok", fingerprint: "0x1a2b3c4d5e6f7a8b", kind: "bin", entry: "src/main.tnc" } }\n' \
    > "$WORK_DIR/fp_proj/tinoc.tncc"
if (
    cd "$WORK_DIR/fp_proj"
    "$BIN" check > "$WORK_DIR/fp_ok.log" 2>&1
); then
    pass
else
    fail "valid 64-bit hex fingerprint should pass" "$WORK_DIR/fp_ok.log"
fi

# Malformed fingerprint fails
printf '{ package: { name: "fp_bad", fingerprint: "not-hex", kind: "bin", entry: "src/main.tnc" } }\n' \
    > "$WORK_DIR/fp_proj/tinoc.tncc"
if (
    cd "$WORK_DIR/fp_proj"
    "$BIN" check > "$WORK_DIR/fp_bad.log" 2>&1
); then
    fail "malformed fingerprint should fail"
else
    assert_contains "$WORK_DIR/fp_bad.log" "invalid 'package.fingerprint'" "reports invalid fingerprint format"
fi

# Zero fingerprint fails
printf '{ package: { name: "fp_zero", fingerprint: "0x0000000000000000", kind: "bin", entry: "src/main.tnc" } }\n' \
    > "$WORK_DIR/fp_proj/tinoc.tncc"
if (
    cd "$WORK_DIR/fp_proj"
    "$BIN" check > "$WORK_DIR/fp_zero.log" 2>&1
); then
    fail "all-zero fingerprint should fail"
else
    assert_contains "$WORK_DIR/fp_zero.log" "invalid 'package.fingerprint'" "rejects zero fingerprint"
fi

# Git dependency with fingerprint records it in tinoc.lock
if command -v git > /dev/null 2>&1; then
    mkdir -p "$WORK_DIR/fp_dep/src"
    printf '{ package: { name: "fp_dep", version: "0.1.0", fingerprint: "0xdeadbeefcafebabe", kind: "lib", entry: "src/mod.tnc" } }\n' \
        > "$WORK_DIR/fp_dep/tinoc.tncc"
    printf 'pub proc id(): i32 { return 7; }\n' > "$WORK_DIR/fp_dep/src/mod.tnc"
    (
        cd "$WORK_DIR/fp_dep"
        git init -q
        git config user.email "test@tinoc.dev"
        git config user.name "Tinoc Test"
        git add .
        git commit -q -m "init"
    )
    "$BIN" new "$WORK_DIR/fp_consumer" > /dev/null 2>&1
    (
        cd "$WORK_DIR/fp_consumer"
        "$BIN" pkg add fp_dep --git "$WORK_DIR/fp_dep" > "$WORK_DIR/fp_add.log" 2>&1
    )
    assert_contains "$WORK_DIR/fp_consumer/tinoc.lock" "0xdeadbeefcafebabe" "tinoc.lock records dependency fingerprint"
fi

# ---------------------------------------------------------------------------
# tinoc test --all excludes std by default; --include-std opts in
# ---------------------------------------------------------------------------
assert_contains "$WORK_DIR/help.txt" "--include-std" "help lists --include-std"

mkdir -p "$WORK_DIR/test_std_filter/src"
printf '{ package: { name: "test_std_filter", version: "0.1.0", kind: "lib", entry: "src/mod.tnc" } }\n' \
    > "$WORK_DIR/test_std_filter/tinoc.tncc"
cat > "$WORK_DIR/test_std_filter/src/helper.tnc" << 'TNC_EOF'
pub proc add1(x: i32): i32 {
    return x + 1;
}

#test "helper_ok"
proc test_helper_ok(): void {
    @assert(add1(41) == 42);
}
TNC_EOF
cat > "$WORK_DIR/test_std_filter/src/mod.tnc" << 'TNC_EOF'
import .helper;
import std.hash;

pub proc sample(): u64 {
    return hash.fnv1a_str("ok");
}

#test "entry_ok"
proc test_entry_ok(): void {
    @assert(helper.add1(1) == 2);
    @assert(sample() != 0);
}
TNC_EOF

(
    cd "$WORK_DIR/test_std_filter"
    "$BIN" test -std="$REPO_ROOT/std" > "$WORK_DIR/test_entry_only.log" 2>&1
    "$BIN" test --all -std="$REPO_ROOT/std" > "$WORK_DIR/test_all_no_std.log" 2>&1
    "$BIN" test --all --include-std -std="$REPO_ROOT/std" > "$WORK_DIR/test_all_with_std.log" 2>&1
)
assert_contains "$WORK_DIR/test_entry_only.log" "1/1 passed" "tinoc test runs entry module only"
assert_contains "$WORK_DIR/test_all_no_std.log" "2/2 passed" "tinoc test --all runs entry + local modules and excludes std"
assert_not_contains "$WORK_DIR/test_all_no_std.log" "hash:" "tinoc test --all excludes std.hash tests by default"
assert_contains "$WORK_DIR/test_all_with_std.log" "entry_ok" "tinoc test --all --include-std runs entry tests"
assert_contains "$WORK_DIR/test_all_with_std.log" "helper_ok" "tinoc test --all --include-std runs local module tests"
assert_contains "$WORK_DIR/test_all_with_std.log" "hash:" "tinoc test --all --include-std includes std.hash tests"

# --only-fail hides passing cases and shows failing cases
assert_contains "$WORK_DIR/help.txt" "--only-fail" "help lists --only-fail"
(
    cd "$WORK_DIR/test_std_filter"
    "$BIN" test --all --only-fail -std="$REPO_ROOT/std" > "$WORK_DIR/test_only_fail_pass.log" 2>&1
)
assert_contains "$WORK_DIR/test_only_fail_pass.log" "2/2 passed" "tinoc test --only-fail still prints summary on pass"
assert_not_contains "$WORK_DIR/test_only_fail_pass.log" "entry_ok" "tinoc test --only-fail hides passing entry test"
assert_not_contains "$WORK_DIR/test_only_fail_pass.log" "helper_ok" "tinoc test --only-fail hides passing helper test"
if "$BIN" test --only-fail "$REPO_ROOT/tests/unit_fail_suite.tnc" > "$WORK_DIR/test_only_fail_err.log" 2>&1; then
    fail "unit_fail_suite.tnc with --only-fail should exit non-zero"
else
    assert_contains "$WORK_DIR/test_only_fail_err.log" "1/4 passed, 3 failed" "tinoc test --only-fail reports fail summary"
    assert_not_contains "$WORK_DIR/test_only_fail_err.log" "✓" "tinoc test --only-fail suppresses passing checkmarks"
    assert_contains "$WORK_DIR/test_only_fail_err.log" "✗" "tinoc test --only-fail prints failing cases"
fi

# --lib packages reject tinoc run cleanly, while tinoc build produces .a / .so + .h
if (cd "$WORK_DIR/test_std_filter" && "$BIN" run -std="$REPO_ROOT/std") > "$WORK_DIR/lib_run_err.log" 2>&1; then
    fail "tinoc run on kind=lib package should fail"
else
    assert_contains "$WORK_DIR/lib_run_err.log" "cannot run a library package" "tinoc run on kind=lib emits clean BUILD error"
fi
if "$BIN" run "$WORK_DIR/test_std_filter/src/helper.tnc" > "$WORK_DIR/no_main_run_err.log" 2>&1; then
    fail "tinoc run on file without proc main should fail"
else
    assert_contains "$WORK_DIR/no_main_run_err.log" "missing 'main' procedure" "tinoc run without main emits clean BUILD error"
fi

# ---------------------------------------------------------------------------
# Phase 1: Static (.a), Shared (.so/.dylib), C11 Header Export, & Multi-Target
# ---------------------------------------------------------------------------
mkdir -p "$WORK_DIR/p1_lib/src" "$WORK_DIR/p1_lib/examples"
cat > "$WORK_DIR/p1_lib/tinoc.tncc" << 'TNCC_EOF'
{
    package: {
        name: "p1math",
        version: "0.1.0",
        kind: "lib",
        entry: "src/mod.tnc",
    },
    lib: {
        name: "p1math",
        entry: "src/mod.tnc",
        kind: "static",
        emit_header: true,
    },
    bins: [
        { name: "tool_a", entry: "src/tool_a.tnc" },
        { name: "tool_b", entry: "src/tool_b.tnc" },
    ],
    examples: [
        { name: "demo", entry: "examples/demo.tnc" },
    ],
}
TNCC_EOF
cat > "$WORK_DIR/p1_lib/src/mod.tnc" << 'TNC_EOF'
pub struct Pair {
    pub a: i32;
    pub b: i32;
}

pub enum Op : i32 {
    Add = 1,
    Mul = 2,
}

#export
pub proc p1math_eval(p: Pair, op: Op): i32 {
    if op == Op.Mul {
        return p.a * p.b;
    }
    return p.a + p.b;
}

#export "p1math_double"
pub proc double_val(x: i32): i32 {
    return x * 2;
}
TNC_EOF
cat > "$WORK_DIR/p1_lib/src/tool_a.tnc" << 'TNC_EOF'
import std;
proc main(): c_int {
    std.io.println("TOOL_A_OK");
    return 0;
}
TNC_EOF
cat > "$WORK_DIR/p1_lib/src/tool_b.tnc" << 'TNC_EOF'
import std;
proc main(): c_int {
    std.io.println("TOOL_B_OK");
    return 0;
}
TNC_EOF
cat > "$WORK_DIR/p1_lib/examples/demo.tnc" << 'TNC_EOF'
import std;
proc main(): c_int {
    std.io.println("EXAMPLE_DEMO_OK");
    return 0;
}
TNC_EOF
cat > "$WORK_DIR/p1_lib/examples/quick.tnc" << 'TNC_EOF'
import std;
proc main(): c_int {
    std.io.println("EXAMPLE_QUICK_OK");
    return 0;
}
TNC_EOF

# 1. Static library (.a) + auto-emitted C11 header (.h)
if (cd "$WORK_DIR/p1_lib" && "$BIN" build --release -std="$REPO_ROOT/std") > "$WORK_DIR/p1_static.log" 2>&1; then
    pass "tinoc build on kind=lib produces static archive"
else
    fail "tinoc build on kind=lib failed: $(cat "$WORK_DIR/p1_static.log")"
fi
assert_file_exists "$WORK_DIR/p1_lib/tinoc-out/release/libp1math.a" "static archive libp1math.a created"
assert_file_exists "$WORK_DIR/p1_lib/tinoc-out/release/p1math.h" "C11 header p1math.h emitted"
assert_contains "$WORK_DIR/p1_lib/tinoc-out/release/p1math.h" "p1math_eval" "header declares p1math_eval"
assert_contains "$WORK_DIR/p1_lib/tinoc-out/release/p1math.h" "p1math_double" "header declares custom #export name p1math_double"

# Compile and run a real C11 consumer linked against libp1math.a + p1math.h
cat > "$WORK_DIR/p1_c_consumer.c" << 'C_EOF'
#include "p1math.h"
#include <stdio.h>
int main(void) {
    Pair p = { .a = 6, .b = 7 };
    int32_t s = p1math_eval(p, Op_Add);
    int32_t m = p1math_eval(p, Op_Mul);
    int32_t d = p1math_double(21);
    if (s != 13 || m != 42 || d != 42) {
        fprintf(stderr, "unexpected: %d %d %d\n", s, m, d);
        return 1;
    }
    printf("C_LINK_OK:%d:%d:%d\n", s, m, d);
    return 0;
}
C_EOF
CC_BIN="${CC:-clang}"
if "$CC_BIN" -std=c11 -Wall -Wextra -I"$WORK_DIR/p1_lib/tinoc-out/release" \
    "$WORK_DIR/p1_c_consumer.c" "$WORK_DIR/p1_lib/tinoc-out/release/libp1math.a" \
    -o "$WORK_DIR/p1_c_static_bin" > "$WORK_DIR/p1_c_static.log" 2>&1 && \
    "$WORK_DIR/p1_c_static_bin" > "$WORK_DIR/p1_c_static_out.log" 2>&1; then
    assert_contains "$WORK_DIR/p1_c_static_out.log" "C_LINK_OK:13:42:42" "C11 consumer links and runs against static libp1math.a"
else
    fail "C11 consumer failed to link/run against libp1math.a: $(cat "$WORK_DIR/p1_c_static.log")"
fi

# 2. Shared library (.so / .dylib) + explicit --emit-header=<path>
if (cd "$WORK_DIR/p1_lib" && "$BIN" build --shared --emit-header="$WORK_DIR/p1_custom.h" -std="$REPO_ROOT/std") > "$WORK_DIR/p1_shared.log" 2>&1; then
    pass "tinoc build --shared produces shared library"
else
    fail "tinoc build --shared failed: $(cat "$WORK_DIR/p1_shared.log")"
fi
assert_file_exists "$WORK_DIR/p1_custom.h" "--emit-header=<path> writes custom header"
SHARED_LIB="$WORK_DIR/p1_lib/tinoc-out/debug/libp1math.so"
if [ "$(uname -s)" = "Darwin" ]; then
    SHARED_LIB="$WORK_DIR/p1_lib/tinoc-out/debug/libp1math.dylib"
fi
assert_file_exists "$SHARED_LIB" "shared library artifact created"
if "$CC_BIN" -std=c11 -I"$WORK_DIR/p1_lib/tinoc-out/release" \
    "$WORK_DIR/p1_c_consumer.c" "$SHARED_LIB" -Wl,-rpath,"$WORK_DIR/p1_lib/tinoc-out/debug" \
    -o "$WORK_DIR/p1_c_shared_bin" > "$WORK_DIR/p1_c_shared.log" 2>&1 && \
    "$WORK_DIR/p1_c_shared_bin" > "$WORK_DIR/p1_c_shared_out.log" 2>&1; then
    assert_contains "$WORK_DIR/p1_c_shared_out.log" "C_LINK_OK:13:42:42" "C11 consumer dynamically links and runs against shared library"
else
    fail "C11 consumer failed to link/run against shared library: $(cat "$WORK_DIR/p1_c_shared.log")"
fi

# 3. Multi-target --bin <name> and --example <name> (manifest + auto-discovered)
(
    cd "$WORK_DIR/p1_lib"
    "$BIN" run --bin tool_a -std="$REPO_ROOT/std" > "$WORK_DIR/p1_tool_a.log" 2>&1
    "$BIN" run --bin tool_b -std="$REPO_ROOT/std" > "$WORK_DIR/p1_tool_b.log" 2>&1
    "$BIN" build --bin tool_a -std="$REPO_ROOT/std" > "$WORK_DIR/p1_build_a.log" 2>&1
    "$BIN" run --example demo -std="$REPO_ROOT/std" > "$WORK_DIR/p1_ex_demo.log" 2>&1
    "$BIN" run --example quick -std="$REPO_ROOT/std" > "$WORK_DIR/p1_ex_quick.log" 2>&1
)
assert_contains "$WORK_DIR/p1_tool_a.log" "TOOL_A_OK" "tinoc run --bin tool_a executes tool_a"
assert_contains "$WORK_DIR/p1_tool_b.log" "TOOL_B_OK" "tinoc run --bin tool_b executes tool_b"
assert_file_exists "$WORK_DIR/p1_lib/tinoc-out/debug/tool_a" "tinoc build --bin tool_a writes tinoc-out/debug/tool_a"
assert_contains "$WORK_DIR/p1_ex_demo.log" "EXAMPLE_DEMO_OK" "tinoc run --example demo executes declared example"
assert_contains "$WORK_DIR/p1_ex_quick.log" "EXAMPLE_QUICK_OK" "tinoc run --example quick auto-discovers examples/quick.tnc"

# ---------------------------------------------------------------------------
# Phase 2: Modular per-module C emission, parallel -j/--jobs, v2 cache, --timings
# ---------------------------------------------------------------------------
mkdir -p "$WORK_DIR/p2_mod/src"
cat > "$WORK_DIR/p2_mod/tinoc.tncc" << 'TNCC_EOF'
{
    package: {
        name: "p2mod",
        version: "0.1.0",
        kind: "bin",
        entry: "src/main.tnc",
    },
}
TNCC_EOF

cat > "$WORK_DIR/p2_mod/src/math.tnc" << 'TNC_EOF'
pub proc add_mul(a: i32, b: i32): i32 {
    return a * 10 + b;
}
TNC_EOF

cat > "$WORK_DIR/p2_mod/src/util.tnc" << 'TNC_EOF'
pub proc offset(x: i32): i32 {
    return x + 7;
}
TNC_EOF

cat > "$WORK_DIR/p2_mod/src/extra.tnc" << 'TNC_EOF'
pub proc scale(x: i32): i32 {
    return x * 2;
}
TNC_EOF

cat > "$WORK_DIR/p2_mod/src/main.tnc" << 'TNC_EOF'
import std.io;
import math;
import util;
import extra;

proc compute(): i32 {
    let v: i32 = math.add_mul(3, 4);
    let u: i32 = util.offset(v);
    return extra.scale(u);
}

proc main(): i32 {
    let res: i32 = compute();
    io.println("P2_V1:", res);
    return 0;
}
TNC_EOF

# 1. Cold parallel modular build with --cc clang --release -j 4 --timings
if (cd "$WORK_DIR/p2_mod" && "$BIN" build --cc "$CC_BIN" --release -j 4 --timings -std="$REPO_ROOT/std") > "$WORK_DIR/p2_cold.log" 2>&1; then
    pass "Phase 2 cold modular parallel build succeeds"
else
    fail "Phase 2 cold modular build failed: $(cat "$WORK_DIR/p2_cold.log")"
fi
assert_contains "$WORK_DIR/p2_cold.log" "compiled, 0 cached" "cold modular build compiles all units with 0 cached"
assert_contains "$WORK_DIR/p2_cold.log" "link" "modular build prints link stage timing"
assert_contains "$WORK_DIR/p2_cold.log" "jobs)" "modular build prints parallel job count"
assert_contains "$WORK_DIR/p2_cold.log" "lex " "--timings prints detailed frontend breakdown"
if "$WORK_DIR/p2_mod/tinoc-out/release/p2mod" > "$WORK_DIR/p2_run1.log" 2>&1; then
    assert_contains "$WORK_DIR/p2_run1.log" "P2_V1:82" "modular binary runs with correct output (82)"
else
    fail "modular binary failed to run"
fi

OBJ_COUNT=$(ls -1 "$WORK_DIR/p2_mod/.tinoc/cache/v2/obj/"*.o 2>/dev/null | wc -l | tr -d ' ')
if [ "$OBJ_COUNT" -ge 4 ]; then
    pass "cache/v2/obj stores per-module .o files ($OBJ_COUNT objects)"
else
    fail "expected >= 4 cached .o files in .tinoc/cache/v2/obj, got $OBJ_COUNT"
fi

# 2. Body-only edit in src/main.tnc -> incremental rebuild compiles ONLY 1 unit and reuses cached .o for unchanged modules!
cat > "$WORK_DIR/p2_mod/src/main.tnc" << 'TNC_EOF'
import std.io;
import math;
import util;
import extra;

proc compute(): i32 {
    let v: i32 = math.add_mul(4, 5);
    let u: i32 = util.offset(v);
    return extra.scale(u);
}

proc main(): i32 {
    let res: i32 = compute();
    io.println("P2_V2:", res);
    return 0;
}
TNC_EOF

if (cd "$WORK_DIR/p2_mod" && "$BIN" build --cc "$CC_BIN" --release --jobs=4 --timings -std="$REPO_ROOT/std") > "$WORK_DIR/p2_incr.log" 2>&1; then
    pass "Phase 2 incremental body-only edit rebuild succeeds"
else
    fail "Phase 2 incremental rebuild failed: $(cat "$WORK_DIR/p2_incr.log")"
fi
assert_contains "$WORK_DIR/p2_incr.log" "(1/" "incremental body-only edit recompiles exactly 1 unit"
if grep -qE "[3-9] cached" "$WORK_DIR/p2_incr.log"; then
    pass "incremental rebuild reuses cached .o files for unchanged modules"
else
    fail "expected >= 3 cached units in incremental rebuild: $(cat "$WORK_DIR/p2_incr.log")"
fi
if "$WORK_DIR/p2_mod/tinoc-out/release/p2mod" > "$WORK_DIR/p2_run2.log" 2>&1; then
    assert_contains "$WORK_DIR/p2_run2.log" "P2_V2:104" "rebuilt incremental binary produces updated output (104)"
else
    fail "rebuilt incremental binary failed to run"
fi

# 3. Zero-edit rebuild -> full cache hit
if (cd "$WORK_DIR/p2_mod" && "$BIN" build --cc "$CC_BIN" --release -j2 --timings -std="$REPO_ROOT/std") > "$WORK_DIR/p2_hit.log" 2>&1; then
    pass "Phase 2 zero-edit rebuild succeeds"
else
    fail "Phase 2 zero-edit rebuild failed: $(cat "$WORK_DIR/p2_hit.log")"
fi
assert_contains "$WORK_DIR/p2_hit.log" "up to date" "zero-edit rebuild hits link cache (up to date)"
assert_contains "$WORK_DIR/p2_hit.log" "cached)" "zero-edit --timings reports cached unit count"

# 4. Multi-module static & shared library builds with modular parallel compilation
mkdir -p "$WORK_DIR/p2_lib/src"
cat > "$WORK_DIR/p2_lib/tinoc.tncc" << 'TNCC_EOF'
{
    package: {
        name: "p2lib",
        version: "0.1.0",
        kind: "lib",
    },
    lib: {
        entry: "src/mod.tnc",
        kind: "static",
        emit_header: true,
    },
}
TNCC_EOF

cat > "$WORK_DIR/p2_lib/src/helper.tnc" << 'TNC_EOF'
pub proc triple(x: i32): i32 {
    return x * 3;
}
TNC_EOF

cat > "$WORK_DIR/p2_lib/src/mod.tnc" << 'TNC_EOF'
import helper;

#export
pub proc p2_calc(x: i32): i32 {
    return helper.triple(x) + 1;
}
TNC_EOF

if (cd "$WORK_DIR/p2_lib" && "$BIN" build --cc "$CC_BIN" -j 2 --timings -std="$REPO_ROOT/std") > "$WORK_DIR/p2_lib_static.log" 2>&1; then
    pass "Phase 2 modular multi-module static library build succeeds"
else
    fail "Phase 2 modular static library build failed: $(cat "$WORK_DIR/p2_lib_static.log")"
fi
assert_contains "$WORK_DIR/p2_lib_static.log" "compiled" "modular static lib uses parallel unit compilation"
assert_file_exists "$WORK_DIR/p2_lib/tinoc-out/debug/libp2lib.a" "modular static archive libp2lib.a created"

if (cd "$WORK_DIR/p2_lib" && "$BIN" build --cc "$CC_BIN" --shared -j 2 --timings -std="$REPO_ROOT/std") > "$WORK_DIR/p2_lib_shared.log" 2>&1; then
    pass "Phase 2 modular multi-module shared library build succeeds"
else
    fail "Phase 2 modular shared library build failed: $(cat "$WORK_DIR/p2_lib_shared.log")"
fi
P2_SHARED="$WORK_DIR/p2_lib/tinoc-out/debug/libp2lib.so"
if [ "$(uname -s)" = "Darwin" ]; then
    P2_SHARED="$WORK_DIR/p2_lib/tinoc-out/debug/libp2lib.dylib"
fi
assert_file_exists "$P2_SHARED" "modular shared library artifact created"

cat > "$WORK_DIR/p2_c_consumer.c" << 'C_EOF'
#include "p2lib.h"
#include <stdio.h>
int main(void) {
    printf("P2_LIB_OK:%d\n", p2_calc(10));
    return 0;
}
C_EOF
if "$CC_BIN" -std=c11 -I"$WORK_DIR/p2_lib/tinoc-out/debug" \
    "$WORK_DIR/p2_c_consumer.c" "$WORK_DIR/p2_lib/tinoc-out/debug/libp2lib.a" \
    -o "$WORK_DIR/p2_c_bin" > "$WORK_DIR/p2_c_link.log" 2>&1 && \
    "$WORK_DIR/p2_c_bin" > "$WORK_DIR/p2_c_out.log" 2>&1; then
    assert_contains "$WORK_DIR/p2_c_out.log" "P2_LIB_OK:31" "C11 consumer links modular multi-module libp2lib.a"
else
    fail "C11 consumer failed to link modular libp2lib.a: $(cat "$WORK_DIR/p2_c_link.log")"
fi

# 5. Invalid -j 0 rejected cleanly
if (cd "$WORK_DIR/p2_mod" && "$BIN" build -j 0) > "$WORK_DIR/p2_badj.log" 2>&1; then
    fail "expected -j 0 to fail"
else
    assert_contains "$WORK_DIR/p2_badj.log" "invalid job count" "-j 0 fails with clear diagnostic"
fi

# ---------------------------------------------------------------------------
# Phase 3: Custom profiles, features, and @has_feature / @target_* / @build_profile
# ---------------------------------------------------------------------------
mkdir -p "$WORK_DIR/p3_proj/src"
cat > "$WORK_DIR/p3_proj/tinoc.tncc" << 'TNCC_EOF'
{
    package: {
        name: "p3app",
        version: "0.1.0",
        kind: "bin",
        entry: "src/main.tnc",
    },
    profiles: {
        release: {
            opt: "s",
            strip: true,
        },
        bench: {
            inherits: "release",
            opt: 3,
            debug_info: true,
            strip: false,
            c_flags: ["-DTINOC_BENCH_MARK=1"],
        },
    },
    features: {
        default: ["simd"],
        simd: [],
        logging: [],
        full: ["simd", "logging"],
    },
}
TNCC_EOF

cat > "$WORK_DIR/p3_proj/src/info.tnc" << 'TNC_EOF'
pub const HAS_SIMD: bool = @has_feature("simd");
pub const HAS_LOG: bool = @has_feature("logging");
pub const HAS_FULL: bool = @has_feature("full");
pub const PTR_BITS: usize = @target_pointer_width();
pub const OS_NAME: str = @target_os();
pub const ARCH_NAME: str = @target_arch();
pub const ENDIAN_NAME: str = @target_endian();
pub const PROF_NAME: str = @build_profile();

pub proc feature_mask(): i32 {
    mut mask: i32 = 0;
    when @has_feature("simd") {
        mask += 1;
    }
    when @has_feature("logging") {
        mask += 2;
    }
    when @has_feature("full") {
        mask += 4;
    }
    return mask;
}

pub proc profile_code(): i32 {
    when @build_profile() == "bench" {
        return 99;
    } else when @build_profile() == "release" {
        return 2;
    } else {
        return 1;
    }
}
TNC_EOF

cat > "$WORK_DIR/p3_proj/src/main.tnc" << 'TNC_EOF'
import std.io;
import info;

proc main(): i32 {
    let mask: i32 = info.feature_mask();
    let pcode: i32 = info.profile_code();
    when @target_pointer_width() == 64 {
        io.println("BITS:64");
    } else {
        io.println("BITS:32");
    }
    when @target_endian() == "little" {
        io.println("END:little");
    } else {
        io.println("END:big");
    }
    io.println("OS:", info.OS_NAME);
    io.println("ARCH:", info.ARCH_NAME);
    io.println("PROF:", info.PROF_NAME);
    io.println("PCODE:", pcode);
    io.println("MASK:", mask);
    return 0;
}
TNC_EOF

# 1. Default features (simd=1 -> mask=1) + debug profile (pcode=1)
if (cd "$WORK_DIR/p3_proj" && "$BIN" run -std="$REPO_ROOT/std") > "$WORK_DIR/p3_def.log" 2>&1; then
    pass "Phase 3 default profile + default features run succeeds"
else
    fail "Phase 3 default run failed: $(cat "$WORK_DIR/p3_def.log")"
fi
assert_contains "$WORK_DIR/p3_def.log" "PROF:debug" "@build_profile() returns 'debug' by default"
assert_contains "$WORK_DIR/p3_def.log" "PCODE:1" "when @build_profile() selects debug branch"
assert_contains "$WORK_DIR/p3_def.log" "MASK:1" "default feature 'simd' is enabled (mask=1)"
assert_contains "$WORK_DIR/p3_def.log" "BITS:64" "@target_pointer_width() evaluates to 64 in when"
assert_contains "$WORK_DIR/p3_def.log" "END:little" "@target_endian() evaluates to 'little' in when"

# 2. --no-default-features -> mask=0 (must NOT hit stale cache from mask=1!)
if (cd "$WORK_DIR/p3_proj" && "$BIN" run --no-default-features -std="$REPO_ROOT/std") > "$WORK_DIR/p3_nodef.log" 2>&1; then
    pass "Phase 3 --no-default-features run succeeds"
else
    fail "Phase 3 --no-default-features failed: $(cat "$WORK_DIR/p3_nodef.log")"
fi
assert_contains "$WORK_DIR/p3_nodef.log" "MASK:0" "--no-default-features disables default 'simd' (mask=0)"

# 3. --no-default-features --features full -> transitive expansion enables simd+logging+full (mask=7)
if (cd "$WORK_DIR/p3_proj" && "$BIN" run --no-default-features --features full -std="$REPO_ROOT/std") > "$WORK_DIR/p3_full.log" 2>&1; then
    pass "Phase 3 transitive --features full run succeeds"
else
    fail "Phase 3 --features full failed: $(cat "$WORK_DIR/p3_full.log")"
fi
assert_contains "$WORK_DIR/p3_full.log" "MASK:7" "transitive feature 'full' implies simd + logging (mask=7)"

# 4. --all-features -> mask=7
if (cd "$WORK_DIR/p3_proj" && "$BIN" run --all-features -std="$REPO_ROOT/std") > "$WORK_DIR/p3_all.log" 2>&1; then
    pass "Phase 3 --all-features run succeeds"
else
    fail "Phase 3 --all-features failed: $(cat "$WORK_DIR/p3_all.log")"
fi
assert_contains "$WORK_DIR/p3_all.log" "MASK:7" "--all-features enables all declared features (mask=7)"

# 5. Custom --profile bench (inherits release, opt=3, debug_info=true, c_flags)
if (cd "$WORK_DIR/p3_proj" && "$BIN" build --profile bench --features logging -v -std="$REPO_ROOT/std") > "$WORK_DIR/p3_bench.log" 2>&1; then
    pass "Phase 3 custom --profile bench build succeeds"
else
    fail "Phase 3 --profile bench build failed: $(cat "$WORK_DIR/p3_bench.log")"
fi
assert_file_exists "$WORK_DIR/p3_proj/tinoc-out/bench/p3app" "custom profile writes to tinoc-out/bench/p3app"
assert_contains "$WORK_DIR/p3_bench.log" "-O3" "custom profile bench passes -O3"
assert_contains "$WORK_DIR/p3_bench.log" "-DTINOC_BENCH_MARK=1" "custom profile bench passes profile c_flags"
if "$WORK_DIR/p3_proj/tinoc-out/bench/p3app" > "$WORK_DIR/p3_bench_run.log" 2>&1; then
    assert_contains "$WORK_DIR/p3_bench_run.log" "PROF:bench" "@build_profile() returns 'bench'"
    assert_contains "$WORK_DIR/p3_bench_run.log" "PCODE:99" "when @build_profile() == 'bench' selects bench branch"
    assert_contains "$WORK_DIR/p3_bench_run.log" "MASK:3" "default simd + --features logging gives mask=3"
else
    fail "custom profile bench binary failed to run"
fi

# 6. Overridden --release profile (opt="s", strip=true)
if (cd "$WORK_DIR/p3_proj" && "$BIN" build --release -v -std="$REPO_ROOT/std") > "$WORK_DIR/p3_rel.log" 2>&1; then
    pass "Phase 3 overridden --release profile (opt='s', strip=true) succeeds"
else
    fail "Phase 3 overridden --release build failed: $(cat "$WORK_DIR/p3_rel.log")"
fi
assert_contains "$WORK_DIR/p3_rel.log" "-Os" "overridden release profile uses -Os"
if "$WORK_DIR/p3_proj/tinoc-out/release/p3app" > "$WORK_DIR/p3_rel_run.log" 2>&1; then
    assert_contains "$WORK_DIR/p3_rel_run.log" "PCODE:2" "overridden release binary runs with PCODE:2"
else
    fail "overridden release binary failed to run"
fi

# 7. Error checks: unknown --profile and unknown --features
if (cd "$WORK_DIR/p3_proj" && "$BIN" build --profile nope -std="$REPO_ROOT/std") > "$WORK_DIR/p3_badprof.log" 2>&1; then
    fail "expected unknown --profile nope to fail"
else
    assert_contains "$WORK_DIR/p3_badprof.log" "unknown build profile" "unknown --profile rejected cleanly"
fi
if (cd "$WORK_DIR/p3_proj" && "$BIN" build --features bogus -std="$REPO_ROOT/std") > "$WORK_DIR/p3_badfeat.log" 2>&1; then
    fail "expected unknown --features bogus to fail"
else
    assert_contains "$WORK_DIR/p3_badfeat.log" "unknown feature" "unknown --features rejected cleanly"
fi


# ==============================================================================
# Phase 4: Native c_sources, c_includes, pkg_config, and per-OS target sections
# ==============================================================================
echo "  [Phase 4] c_sources, c_includes, pkg_config, and target overrides..."
mkdir -p "$WORK_DIR/p4_proj/src" "$WORK_DIR/p4_proj/csrc/include" "$WORK_DIR/p4_proj/csrc/unix_inc"

cat > "$WORK_DIR/p4_proj/csrc/include/math_ext.h" << 'H_EOF'
#ifndef MATH_EXT_H
#define MATH_EXT_H
#define MATH_BIAS 10
int c_add_mul(int a, int b);
#endif
H_EOF

cat > "$WORK_DIR/p4_proj/csrc/math_ext.c" << 'C_EOF'
#include "math_ext.h"
int c_add_mul(int a, int b) {
    return (a + b) * 2 + MATH_BIAS;
}
C_EOF

cat > "$WORK_DIR/p4_proj/csrc/unix_inc/plat_defs.h" << 'H_EOF'
#ifndef PLAT_DEFS_H
#define PLAT_DEFS_H
#ifndef TARGET_BONUS
#define TARGET_BONUS 0
#endif
int c_plat_bonus(void);
#endif
H_EOF

cat > "$WORK_DIR/p4_proj/csrc/plat_unix.c" << 'C_EOF'
#include "plat_defs.h"
int c_plat_bonus(void) {
    return TARGET_BONUS + 5;
}
C_EOF

# Create a real static library + header to test pkg_config end-to-end
mkdir -p "$WORK_DIR/p4_pkglib/inc" "$WORK_DIR/p4_pkglib/lib"
cat > "$WORK_DIR/p4_pkglib/inc/fakepkg.h" << 'H_EOF'
int fakepkg_val(void);
H_EOF
cat > "$WORK_DIR/p4_pkglib/fakepkg.c" << 'C_EOF'
#include "fakepkg.h"
int fakepkg_val(void) { return 42; }
C_EOF
clang -std=c11 -fPIC -I"$WORK_DIR/p4_pkglib/inc" -c "$WORK_DIR/p4_pkglib/fakepkg.c" -o "$WORK_DIR/p4_pkglib/fakepkg.o"
ar rcs "$WORK_DIR/p4_pkglib/lib/libfakepkg.a" "$WORK_DIR/p4_pkglib/fakepkg.o"

cat > "$WORK_DIR/p4_mock_pkg_config.sh" << PKG_EOF
#!/bin/sh
for arg in "\$@"; do
    pkg="\$arg"
done
if [ "\$pkg" = "fakepkg" ]; then
    echo "-I$WORK_DIR/p4_pkglib/inc -DPKG_CFG_ACTIVE=1 -L$WORK_DIR/p4_pkglib/lib -lfakepkg"
    exit 0
fi
echo "Package \$pkg was not found in the pkg-config search path." >&2
exit 1
PKG_EOF
chmod +x "$WORK_DIR/p4_mock_pkg_config.sh"

cat > "$WORK_DIR/p4_proj/tinoc.tncc" << 'TNCC_EOF'
{
    package: {
        name: "p4app",
        version: "0.1.0",
        kind: "bin",
        entry: "src/main.tnc",
    },
    lib: {
        name: "p4lib",
        entry: "src/lib.tnc",
        kind: "static",
    },
    build: {
        c_sources: ["csrc/math_ext.c"],
        c_includes: ["csrc/include"],
        pkg_config: ["fakepkg"],
    },
    target: {
        unix: {
            c_sources: ["csrc/plat_unix.c"],
            c_includes: ["csrc/unix_inc"],
            c_flags: ["-DTARGET_BONUS=70"],
        },
        windows: {
            c_sources: ["csrc/does_not_exist_windows.c"],
            c_flags: ["-DTARGET_BONUS=999"],
        },
    },
}
TNCC_EOF

cat > "$WORK_DIR/p4_proj/src/lib.tnc" << 'TNC_EOF'
extern "math_ext.h" {
    proc c_add_mul(a: c_int, b: c_int): c_int;
}

#export
proc tinoc_wrap_add_mul(a: c_int, b: c_int): c_int {
    return c_add_mul(a, b) + 1;
}
TNC_EOF

cat > "$WORK_DIR/p4_proj/src/main.tnc" << 'TNC_EOF'
import std.io;

extern "math_ext.h" {
    proc c_add_mul(a: c_int, b: c_int): c_int;
}
extern "plat_defs.h" {
    proc c_plat_bonus(): c_int;
}
extern "fakepkg.h" {
    proc fakepkg_val(): c_int;
}

#test
proc test_native_c_interop() {
    @assert(c_add_mul(3, 4) == 24);
    @assert(c_plat_bonus() == 75);
    @assert(fakepkg_val() == 42);
}

proc main(): i32 {
    io.println("ADDMUL:", c_add_mul(3, 4));
    io.println("BONUS:", c_plat_bonus());
    io.println("PKG:", fakepkg_val());
    return 0;
}
TNC_EOF

# 1. Build & run with c_sources + c_includes + target.unix + pkg_config
if (cd "$WORK_DIR/p4_proj" && PKG_CONFIG="$WORK_DIR/p4_mock_pkg_config.sh" "$BIN" build --timings -std="$REPO_ROOT/std") > "$WORK_DIR/p4_build1.log" 2>&1; then
    pass "Phase 4 build with c_sources + c_includes + target + pkg_config succeeds"
else
    fail "Phase 4 build failed: $(cat "$WORK_DIR/p4_build1.log")"
fi
if "$WORK_DIR/p4_proj/tinoc-out/debug/p4app" > "$WORK_DIR/p4_run1.log" 2>&1; then
    assert_contains "$WORK_DIR/p4_run1.log" "ADDMUL:24" "c_sources + c_includes computed (3+4)*2+10 = 24"
    assert_contains "$WORK_DIR/p4_run1.log" "BONUS:75" "target.unix merged c_sources + c_includes + c_flags (70+5 = 75)"
    assert_contains "$WORK_DIR/p4_run1.log" "PKG:42" "pkg_config resolved and linked libfakepkg.a (42)"
else
    fail "Phase 4 binary failed to run"
fi

# 2. Edit ONLY src/main.tnc -> native c_sources (.o) stay cached in v2!
sed_inplace 's/c_add_mul(3, 4)/c_add_mul(5, 6)/g' "$WORK_DIR/p4_proj/src/main.tnc"
if (cd "$WORK_DIR/p4_proj" && PKG_CONFIG="$WORK_DIR/p4_mock_pkg_config.sh" "$BIN" build --timings -std="$REPO_ROOT/std") > "$WORK_DIR/p4_build2.log" 2>&1; then
    pass "Phase 4 incremental rebuild after .tnc edit succeeds"
else
    fail "Phase 4 incremental rebuild failed: $(cat "$WORK_DIR/p4_build2.log")"
fi
assert_contains "$WORK_DIR/p4_build2.log" "1/7 compiled, 6 cached" "only edited .tnc unit recompiled; both native c_sources stayed cached"
if "$WORK_DIR/p4_proj/tinoc-out/debug/p4app" > "$WORK_DIR/p4_run2.log" 2>&1; then
    assert_contains "$WORK_DIR/p4_run2.log" "ADDMUL:32" "updated .tnc call computes (5+6)*2+10 = 32"
else
    fail "Phase 4 rebuilt binary failed to run"
fi

# 3. Edit ONLY csrc/include/math_ext.h -> header change invalidates c_sources cache!
sed_inplace 's/MATH_BIAS 10/MATH_BIAS 100/' "$WORK_DIR/p4_proj/csrc/include/math_ext.h"
if (cd "$WORK_DIR/p4_proj" && PKG_CONFIG="$WORK_DIR/p4_mock_pkg_config.sh" "$BIN" run -std="$REPO_ROOT/std") > "$WORK_DIR/p4_run3.log" 2>&1; then
    pass "Phase 4 rebuild after c_includes header edit succeeds"
else
    fail "Phase 4 header edit rebuild failed: $(cat "$WORK_DIR/p4_run3.log")"
fi
assert_contains "$WORK_DIR/p4_run3.log" "ADDMUL:122" "c_includes header change invalidated cache ((5+6)*2+100 = 122)"

# 4. Restore header + main.tnc for tinoc test (exercises v1 build_native_binary path!)
sed_inplace 's/MATH_BIAS 100/MATH_BIAS 10/' "$WORK_DIR/p4_proj/csrc/include/math_ext.h"
sed_inplace 's/c_add_mul(5, 6)/c_add_mul(3, 4)/g' "$WORK_DIR/p4_proj/src/main.tnc"
if (cd "$WORK_DIR/p4_proj" && PKG_CONFIG="$WORK_DIR/p4_mock_pkg_config.sh" "$BIN" test src/main.tnc -std="$REPO_ROOT/std") > "$WORK_DIR/p4_test.log" 2>&1; then
    pass "Phase 4 tinoc test with c_sources + target + pkg_config passes"
else
    fail "Phase 4 tinoc test failed: $(cat "$WORK_DIR/p4_test.log")"
fi

# 5. Static library (.a) bundles native c_sources .o files cleanly
if (cd "$WORK_DIR/p4_proj" && PKG_CONFIG="$WORK_DIR/p4_mock_pkg_config.sh" "$BIN" build --lib --static -std="$REPO_ROOT/std") > "$WORK_DIR/p4_static.log" 2>&1; then
    pass "Phase 4 static library build with c_sources succeeds"
else
    fail "Phase 4 static library build failed: $(cat "$WORK_DIR/p4_static.log")"
fi
assert_file_exists "$WORK_DIR/p4_proj/tinoc-out/debug/libp4lib.a" "static archive libp4lib.a created"
cat > "$WORK_DIR/p4_driver.c" << 'C_EOF'
#include <stdio.h>
int tinoc_wrap_add_mul(int a, int b);
int main(void) {
    printf("WRAP:%d\n", tinoc_wrap_add_mul(3, 4));
    return 0;
}
C_EOF
if clang -std=c11 "$WORK_DIR/p4_driver.c" "$WORK_DIR/p4_proj/tinoc-out/debug/libp4lib.a" -o "$WORK_DIR/p4_driver" > "$WORK_DIR/p4_drv_cc.log" 2>&1 && "$WORK_DIR/p4_driver" > "$WORK_DIR/p4_drv_run.log" 2>&1; then
    assert_contains "$WORK_DIR/p4_drv_run.log" "WRAP:25" "static archive bundles both Tinoc and native C symbols (24+1=25)"
else
    fail "linking C driver against libp4lib.a failed: $(cat "$WORK_DIR/p4_drv_cc.log")"
fi

# 6. Shared library (.so) with native c_sources
if (cd "$WORK_DIR/p4_proj" && PKG_CONFIG="$WORK_DIR/p4_mock_pkg_config.sh" "$BIN" build --lib --shared -std="$REPO_ROOT/std") > "$WORK_DIR/p4_shared.log" 2>&1; then
    pass "Phase 4 shared library build with c_sources succeeds"
else
    fail "Phase 4 shared library build failed: $(cat "$WORK_DIR/p4_shared.log")"
fi

# 7. Error checks: missing c_sources file & unknown pkg_config package
mkdir -p "$WORK_DIR/p4_err/src"
cat > "$WORK_DIR/p4_err/src/main.tnc" << 'TNC_EOF'
proc main(): i32 { return 0; }
TNC_EOF
cat > "$WORK_DIR/p4_err/tinoc.tncc" << 'TNCC_EOF'
{
    package: { name: "p4err", kind: "bin" },
    build: { c_sources: ["csrc/missing.c"] },
}
TNCC_EOF
if (cd "$WORK_DIR/p4_err" && "$BIN" build -std="$REPO_ROOT/std") > "$WORK_DIR/p4_err_csrc.log" 2>&1; then
    fail "expected missing c_sources file to fail"
else
    assert_contains "$WORK_DIR/p4_err_csrc.log" "C source file not found" "missing c_sources file rejected cleanly"
fi

cat > "$WORK_DIR/p4_err/tinoc.tncc" << 'TNCC_EOF'
{
    package: { name: "p4err", kind: "bin" },
    build: { pkg_config: ["missingpkg"] },
}
TNCC_EOF
if (cd "$WORK_DIR/p4_err" && PKG_CONFIG="$WORK_DIR/p4_mock_pkg_config.sh" "$BIN" build -std="$REPO_ROOT/std") > "$WORK_DIR/p4_err_pkg.log" 2>&1; then
    fail "expected unknown pkg_config package to fail"
else
    assert_contains "$WORK_DIR/p4_err_pkg.log" "pkg-config failed to resolve package" "unknown pkg_config package rejected cleanly"
fi


# ==============================================================================
# Phase 5: Workspace build/test/check/fmt, -p <member>, pkg tree/vendor, SHA-256
# ==============================================================================
echo "  [Phase 5] Workspace commands, -p <member>, pkg tree/vendor, SHA-256 lockfile..."

# Create a local git repo for dependency `utilgit`
mkdir -p "$WORK_DIR/p5_utilgit/src"
cat > "$WORK_DIR/p5_utilgit/tinoc.tncc" << 'TNCC_EOF'
{
    package: {
        name: "utilgit",
        version: "0.2.0",
        kind: "lib",
        entry: "src/mod.tnc",
    },
}
TNCC_EOF
cat > "$WORK_DIR/p5_utilgit/src/mod.tnc" << 'TNC_EOF'
pub proc magic(): i32 {
    return 100;
}
TNC_EOF
(
    cd "$WORK_DIR/p5_utilgit"
    git init -q
    git config user.email "test@tinoc.dev"
    git config user.name "Tinoc Test"
    git add .
    git commit -q -m "init utilgit"
)

# Create multi-member workspace: crates/corelib + crates/app
mkdir -p "$WORK_DIR/p5_ws/crates/corelib/src" "$WORK_DIR/p5_ws/crates/app/src"
cat > "$WORK_DIR/p5_ws/tinoc.tncc" << 'TNCC_EOF'
{
    package: {
        kind: "workspace",
    },
    workspace: {
        members: [
            "crates/corelib",
            "crates/app",
        ],
    },
}
TNCC_EOF

cat > "$WORK_DIR/p5_ws/crates/corelib/tinoc.tncc" << TNCC_EOF
{
    package: {
        name: "corelib",
        version: "0.1.0",
        kind: "lib",
        entry: "src/mod.tnc",
    },
    deps: {
        utilgit: { git: "$WORK_DIR/p5_utilgit" },
    },
}
TNCC_EOF

cat > "$WORK_DIR/p5_ws/crates/corelib/src/mod.tnc" << 'TNC_EOF'
import utilgit;

pub proc compute(x: i32): i32 {
    return utilgit.magic() + x;
}

#test
proc test_corelib_compute() {
    @assert(compute(23) == 123);
}
TNC_EOF

cat > "$WORK_DIR/p5_ws/crates/app/tinoc.tncc" << 'TNCC_EOF'
{
    package: {
        name: "app",
        version: "0.1.0",
        kind: "bin",
        entry: "src/main.tnc",
    },
    deps: {
        corelib: { workspace: true },
    },
}
TNCC_EOF

cat > "$WORK_DIR/p5_ws/crates/app/src/main.tnc" << 'TNC_EOF'
import std.io;
import corelib;

#test
proc test_app_uses_corelib() {
    @assert(corelib.compute(5) == 105);
}

proc main(): i32 {
    io.println("WS_VAL:", corelib.compute(42));
    return 0;
}
TNC_EOF

# 1. Workspace-wide build (builds both corelib and app, syncs utilgit with SHA-256)
if (cd "$WORK_DIR/p5_ws" && "$BIN" build -std="$REPO_ROOT/std") > "$WORK_DIR/p5_ws_build.log" 2>&1; then
    pass "Phase 5 workspace-wide build succeeds"
else
    fail "Phase 5 workspace-wide build failed: $(cat "$WORK_DIR/p5_ws_build.log")"
fi
assert_contains "$WORK_DIR/p5_ws_build.log" "2/2 members succeeded" "workspace build reports 2/2 members succeeded"
assert_file_exists "$WORK_DIR/p5_ws/crates/corelib/tinoc-out/debug/libcorelib.a" "workspace build created corelib static archive"
assert_file_exists "$WORK_DIR/p5_ws/crates/app/tinoc-out/debug/app" "workspace build created app executable"

# 2. Workspace-wide check, test, fmt --check
if (cd "$WORK_DIR/p5_ws" && "$BIN" check -std="$REPO_ROOT/std") > "$WORK_DIR/p5_ws_check.log" 2>&1; then
    pass "Phase 5 workspace-wide check succeeds"
else
    fail "Phase 5 workspace-wide check failed: $(cat "$WORK_DIR/p5_ws_check.log")"
fi
if (cd "$WORK_DIR/p5_ws" && "$BIN" test -std="$REPO_ROOT/std") > "$WORK_DIR/p5_ws_test.log" 2>&1; then
    pass "Phase 5 workspace-wide test succeeds"
else
    fail "Phase 5 workspace-wide test failed: $(cat "$WORK_DIR/p5_ws_test.log")"
fi
assert_contains "$WORK_DIR/p5_ws_test.log" "2/2 members succeeded" "workspace test ran both members"
if (cd "$WORK_DIR/p5_ws" && "$BIN" fmt && "$BIN" fmt --check) > "$WORK_DIR/p5_ws_fmt.log" 2>&1; then
    pass "Phase 5 workspace-wide fmt and fmt --check succeed"
else
    fail "Phase 5 workspace-wide fmt failed: $(cat "$WORK_DIR/p5_ws_fmt.log")"
fi

# 3. Single-member selection with -p <member> (from root AND from sibling member)
if (cd "$WORK_DIR/p5_ws" && "$BIN" run -p app -std="$REPO_ROOT/std") > "$WORK_DIR/p5_run_app.log" 2>&1; then
    pass "Phase 5 workspace 'tinoc run -p app' succeeds"
else
    fail "Phase 5 'tinoc run -p app' failed: $(cat "$WORK_DIR/p5_run_app.log")"
fi
assert_contains "$WORK_DIR/p5_run_app.log" "WS_VAL:142" "workspace app computes 100+42 = 142"

if (cd "$WORK_DIR/p5_ws/crates/app" && "$BIN" check -p corelib -std="$REPO_ROOT/std") > "$WORK_DIR/p5_sib_p.log" 2>&1; then
    pass "Phase 5 '-p corelib' from sibling member resolves parent workspace"
else
    fail "Phase 5 '-p corelib' from sibling failed: $(cat "$WORK_DIR/p5_sib_p.log")"
fi

if (cd "$WORK_DIR/p5_ws" && "$BIN" build -p ghost -std="$REPO_ROOT/std") > "$WORK_DIR/p5_bad_p.log" 2>&1; then
    fail "expected unknown -p ghost to fail"
else
    assert_contains "$WORK_DIR/p5_bad_p.log" "workspace member 'ghost' not found" "unknown -p member rejected cleanly"
fi

# 4. SHA-256 lockfile generation and tamper detection
assert_file_exists "$WORK_DIR/p5_ws/crates/corelib/tinoc.lock" "tinoc.lock created for git dep utilgit"
assert_contains "$WORK_DIR/p5_ws/crates/corelib/tinoc.lock" "sha256:" "tinoc.lock records SHA-256 integrity digest"

# Tamper with cached git dep file -> pkg sync must reject with SHA-256 mismatch!
echo "// tampered" >> "$WORK_DIR/p5_ws/crates/corelib/.tinoc/pkgs/utilgit/src/mod.tnc"
if (cd "$WORK_DIR/p5_ws/crates/corelib" && "$BIN" pkg sync) > "$WORK_DIR/p5_tamper.log" 2>&1; then
    fail "expected tampered dependency to fail SHA-256 lockfile check"
else
    assert_contains "$WORK_DIR/p5_tamper.log" "SHA-256 integrity mismatch" "tampered dependency rejected by SHA-256 lockfile verification"
fi
# Restore clean checkout inside .tinoc/pkgs/utilgit
(cd "$WORK_DIR/p5_ws/crates/corelib/.tinoc/pkgs/utilgit" && git checkout -q -- src/mod.tnc)
if (cd "$WORK_DIR/p5_ws/crates/corelib" && "$BIN" pkg sync) > "$WORK_DIR/p5_sync_ok.log" 2>&1; then
    pass "Phase 5 pkg sync passes after restoring unmodified dependency"
else
    fail "Phase 5 pkg sync failed after restore: $(cat "$WORK_DIR/p5_sync_ok.log")"
fi

# 5. tinoc pkg tree (workspace root and member)
if (cd "$WORK_DIR/p5_ws" && "$BIN" pkg tree) > "$WORK_DIR/p5_tree.log" 2>&1; then
    pass "Phase 5 workspace 'tinoc pkg tree' succeeds"
else
    fail "Phase 5 'tinoc pkg tree' failed: $(cat "$WORK_DIR/p5_tree.log")"
fi
assert_contains "$WORK_DIR/p5_tree.log" "corelib" "pkg tree lists corelib"
assert_contains "$WORK_DIR/p5_tree.log" "utilgit" "pkg tree shows transitive git dep utilgit"
assert_contains "$WORK_DIR/p5_tree.log" "sha256:" "pkg tree displays sha256 digest prefix"

# 6. tinoc pkg vendor + true offline build after deleting .tinoc/pkgs
if (cd "$WORK_DIR/p5_ws" && "$BIN" pkg vendor) > "$WORK_DIR/p5_vendor.log" 2>&1; then
    pass "Phase 5 workspace 'tinoc pkg vendor' succeeds"
else
    fail "Phase 5 'tinoc pkg vendor' failed: $(cat "$WORK_DIR/p5_vendor.log")"
fi
assert_file_exists "$WORK_DIR/p5_ws/vendor/utilgit/src/mod.tnc" "vendored dependency copied to vendor/utilgit"
if [ ! -e "$WORK_DIR/p5_ws/vendor/utilgit/.git" ]; then
    pass "vendored dependency strips .git metadata"
else
    fail "vendored dependency should not include .git"
fi
rm -rf "$WORK_DIR/p5_ws/crates/corelib/.tinoc/pkgs"
if (cd "$WORK_DIR/p5_ws" && "$BIN" run -p app --offline -std="$REPO_ROOT/std") > "$WORK_DIR/p5_offline.log" 2>&1; then
    pass "Phase 5 offline build/run succeeds using vendored dependency"
else
    fail "Phase 5 offline run with vendor/ failed: $(cat "$WORK_DIR/p5_offline.log")"
fi
assert_contains "$WORK_DIR/p5_offline.log" "WS_VAL:142" "offline vendored build produces WS_VAL:142"

# 7. Workspace-wide clean
if (cd "$WORK_DIR/p5_ws" && "$BIN" clean) > "$WORK_DIR/p5_clean.log" 2>&1; then
    pass "Phase 5 workspace-wide clean succeeds"
else
    fail "Phase 5 workspace-wide clean failed: $(cat "$WORK_DIR/p5_clean.log")"
fi



# ==============================================================================
# Phase 6: Cross-Compilation (--target) & JIT build.tnc Build Scripts
# ==============================================================================
echo "  [Phase 6] Cross-compilation (--target) & JIT build.tnc scripts..."

# 1. Cross-target compile-time intrinsics (@target_os/@target_arch/@target_pointer_width/@target_endian) & when
mkdir -p "$WORK_DIR/p6_cross/src"
cat > "$WORK_DIR/p6_cross/tinoc.tncc" << 'TNCC_EOF'
{
    package: {
        name: "p6cross",
        version: "0.1.0",
        kind: "bin",
        entry: "src/main.tnc",
    },
    target: {
        linux: {
            c_flags: ["-DP6_TARGET_LINUX=1"],
        },
        "linux-x86_64": {
            c_flags: ["-DP6_TARGET_LINUX_X64=1"],
        },
        "linux-aarch64": {
            c_flags: ["-DP6_TARGET_LINUX_ARM64=1"],
        },
        windows: {
            c_flags: ["-DP6_TARGET_WINDOWS=1"],
        },
        macos: {
            c_flags: ["-DP6_TARGET_MACOS=1"],
        },
        "macos-aarch64": {
            c_flags: ["-DP6_TARGET_MACOS_ARM64=1"],
        },
        "macos-x86_64": {
            c_flags: ["-DP6_TARGET_MACOS_X64=1"],
        },
    },
}
TNCC_EOF

cat > "$WORK_DIR/p6_cross/src/main.tnc" << 'TNC_EOF'
extern <stdio.h> {
    proc puts(s: c_str): c_int;
}

extern <stdio.h> {
    proc printf(fmt: c_str, ...): c_int;
}

proc main(): i32 {
    printf("OS:%s\n", @cast(c_str, @target_os().ptr));
    printf("ARCH:%s\n", @cast(c_str, @target_arch().ptr));
    printf("PTR:%lld\n", @cast(i64, @target_pointer_width()));
    printf("END:%s\n", @cast(c_str, @target_endian().ptr));
    when @target_os() == "windows" {
        puts("BRANCH:WIN");
    } else when @target_os() == "macos" {
        puts("BRANCH:MAC");
    } else when @target_os() == "wasi" {
        puts("BRANCH:WASI");
    } else {
        puts("BRANCH:OTHER");
    }
    return 0;
}
TNC_EOF

# 1a. Emit C for Windows x86_64 target -> folds @target_os()=="windows", ptr=64, little
if (cd "$WORK_DIR/p6_cross" && "$BIN" emit --target x86_64-windows-gnu -std="$REPO_ROOT/std" -o "$WORK_DIR/p6_win.c") > "$WORK_DIR/p6_win_emit.log" 2>&1; then
    pass "Phase 6 emit --target x86_64-windows-gnu succeeds"
else
    fail "Phase 6 emit --target x86_64-windows-gnu failed: $(cat "$WORK_DIR/p6_win_emit.log")"
fi
assert_contains "$WORK_DIR/p6_win.c" "BRANCH:WIN" "x86_64-windows-gnu folded when @target_os() == windows"

# 1b. Emit C for macOS aarch64 shorthand target -> folds @target_os()=="macos"
if (cd "$WORK_DIR/p6_cross" && "$BIN" emit --target=macos-aarch64 -std="$REPO_ROOT/std" -o "$WORK_DIR/p6_mac.c") > "$WORK_DIR/p6_mac_emit.log" 2>&1; then
    pass "Phase 6 emit --target=macos-aarch64 shorthand succeeds"
else
    fail "Phase 6 emit --target=macos-aarch64 failed: $(cat "$WORK_DIR/p6_mac_emit.log")"
fi
assert_contains "$WORK_DIR/p6_mac.c" "BRANCH:MAC" "macos-aarch64 folded when @target_os() == macos"

# 1c. Emit & verify wasm32-wasi (32-bit), s390x-linux-gnu (big endian), aarch64-linux-android
cat > "$WORK_DIR/p6_cross/src/check_meta.tnc" << 'TNC_EOF'
import std.io;

proc main(): i32 {
    when @target_os() == "wasi" and @target_arch() == "wasm32" and @target_pointer_width() == 32 and @target_endian() == "little" {
        io.println("META:WASI32");
    }
    when @target_arch() == "s390x" and @target_pointer_width() == 64 and @target_endian() == "big" {
        io.println("META:S390X_BIG");
    }
    when @target_os() == "android" and @target_arch() == "aarch64" and @target_pointer_width() == 64 {
        io.println("META:ANDROID_ARM64");
    }
    return 0;
}
TNC_EOF

if (cd "$WORK_DIR/p6_cross" && "$BIN" emit --target wasm32-wasi src/check_meta.tnc -std="$REPO_ROOT/std" -o "$WORK_DIR/p6_wasi.c") > "$WORK_DIR/p6_wasi.log" 2>&1; then
    assert_contains "$WORK_DIR/p6_wasi.c" "META:WASI32" "wasm32-wasi folded 32-bit wasm32 little-endian when branch"
else
    fail "Phase 6 emit --target wasm32-wasi failed: $(cat "$WORK_DIR/p6_wasi.log")"
fi

if (cd "$WORK_DIR/p6_cross" && "$BIN" emit --target s390x-linux-gnu src/check_meta.tnc -std="$REPO_ROOT/std" -o "$WORK_DIR/p6_s390x.c") > "$WORK_DIR/p6_s390x.log" 2>&1; then
    assert_contains "$WORK_DIR/p6_s390x.c" "META:S390X_BIG" "s390x-linux-gnu folded 64-bit s390x big-endian when branch"
else
    fail "Phase 6 emit --target s390x-linux-gnu failed: $(cat "$WORK_DIR/p6_s390x.log")"
fi

if (cd "$WORK_DIR/p6_cross" && "$BIN" emit --target aarch64-linux-android src/check_meta.tnc -std="$REPO_ROOT/std" -o "$WORK_DIR/p6_android.c") > "$WORK_DIR/p6_android.log" 2>&1; then
    assert_contains "$WORK_DIR/p6_android.c" "META:ANDROID_ARM64" "aarch64-linux-android folded 64-bit android aarch64 when branch"
else
    fail "Phase 6 emit --target aarch64-linux-android failed: $(cat "$WORK_DIR/p6_android.log")"
fi

# 1d. Native host triple via --target: verifies output path tinoc-out/<triple>/debug/<app>, --target= flag passed to cc, and binary runs
HOST_UNAME_S="$(uname -s)"
HOST_UNAME_M="$(uname -m)"
case "$HOST_UNAME_M" in
    aarch64|arm64) HOST_ARCH="aarch64" ;;
    *)             HOST_ARCH="x86_64" ;;
esac
case "$HOST_UNAME_S" in
    Darwin)
        HOST_OS="macos"
        HOST_TRIPLE="${HOST_ARCH}-apple-darwin"
        if [ "$HOST_ARCH" = "aarch64" ]; then
            HOST_CFLAG="-DP6_TARGET_MACOS_ARM64=1"
        else
            HOST_CFLAG="-DP6_TARGET_MACOS_X64=1"
        fi
        ;;
    *)
        HOST_OS="linux"
        HOST_TRIPLE="${HOST_ARCH}-linux-gnu"
        if [ "$HOST_ARCH" = "aarch64" ]; then
            HOST_CFLAG="-DP6_TARGET_LINUX_ARM64=1"
        else
            HOST_CFLAG="-DP6_TARGET_LINUX_X64=1"
        fi
        ;;
esac

if (cd "$WORK_DIR/p6_cross" && "$BIN" build --target "$HOST_TRIPLE" -v -std="$REPO_ROOT/std") > "$WORK_DIR/p6_host_build.log" 2>&1; then
    pass "Phase 6 build --target $HOST_TRIPLE succeeds"
else
    fail "Phase 6 build --target $HOST_TRIPLE failed: $(cat "$WORK_DIR/p6_host_build.log")"
fi
assert_file_exists "$WORK_DIR/p6_cross/tinoc-out/$HOST_TRIPLE/debug/p6cross" "cross build output placed under tinoc-out/<triple>/debug/"
assert_contains "$WORK_DIR/p6_host_build.log" "--target=$HOST_TRIPLE" "cc invoked with --target=$HOST_TRIPLE"
assert_contains "$WORK_DIR/p6_host_build.log" "$HOST_CFLAG" "target.${HOST_OS}-${HOST_ARCH} c_flags applied for cross target"
if "$WORK_DIR/p6_cross/tinoc-out/$HOST_TRIPLE/debug/p6cross" > "$WORK_DIR/p6_host_run.log" 2>&1; then
    assert_contains "$WORK_DIR/p6_host_run.log" "OS:$HOST_OS" "built binary reports OS:$HOST_OS"
    assert_contains "$WORK_DIR/p6_host_run.log" "ARCH:$HOST_ARCH" "built binary reports ARCH:$HOST_ARCH"
    assert_contains "$WORK_DIR/p6_host_run.log" "PTR:64" "built binary reports PTR:64"
else
    fail "Phase 6 --target $HOST_TRIPLE binary failed to run"
fi

# 1e. Invalid --target triple rejected cleanly
if (cd "$WORK_DIR/p6_cross" && "$BIN" check --target bogus-triple -std="$REPO_ROOT/std") > "$WORK_DIR/p6_bad_tgt.log" 2>&1; then
    fail "expected invalid --target triple to fail"
else
    assert_contains "$WORK_DIR/p6_bad_tgt.log" "unrecognized target triple" "invalid --target triple rejected cleanly"
fi

# 2. JIT-powered build.tnc build script (auto-discovered at project root)
mkdir -p "$WORK_DIR/p6_bscript/src"
cat > "$WORK_DIR/p6_bscript/tinoc.tncc" << 'TNCC_EOF'
{
    package: {
        name: "p6bs",
        version: "0.1.0",
        kind: "bin",
        entry: "src/main.tnc",
    },
    features: {
        default: [],
        from_script: [],
    },
}
TNCC_EOF

cat > "$WORK_DIR/p6_bscript/build.tnc" << 'TNC_EOF'
import std.io;
import std.os;
import std.fs;
import std.path;
import std.mem;

proc main(): i32 {
    let out_dir: str = os.env_or("TINOC_OUT_DIR", ".");
    let profile: str = os.env_or("TINOC_PROFILE", "unknown");
    let target_os: str = os.env_or("TINOC_TARGET_OS", "unknown");

    mut a: mem.Arena = mem.Arena.create(4096);
    defer a.destroy();

    let hdr_path: str = path.join(&mut a, out_dir, "gen_build.h");
    let src_path: str = path.join(&mut a, out_dir, "gen_build.c");

    fs.write_file(hdr_path, "int bs_generated_val(void);\n") catch {
        io.println("tinoc:error=failed to write gen_build.h");
        return 1;
    };
    fs.write_file(src_path, "#include \"gen_build.h\"\n#ifndef BS_BONUS\n#define BS_BONUS 0\n#endif\nint bs_generated_val(void) { return 300 + BS_BONUS; }\n") catch {
        io.println("tinoc:error=failed to write gen_build.c");
        return 1;
    };

    io.println("tinoc:c-include=", out_dir);
    io.println("tinoc:c-source=", src_path);
    io.println("tinoc:c-flag=-DBS_BONUS=42");
    io.println("tinoc:feature=from_script");
    io.println("tinoc:warning=build.tnc ran for ", profile, "/", target_os);
    return 0;
}
TNC_EOF

cat > "$WORK_DIR/p6_bscript/src/main.tnc" << 'TNC_EOF'
import std.io;

extern "gen_build.h" {
    proc bs_generated_val(): c_int;
}

proc main(): i32 {
    io.println("GENVAL:", bs_generated_val());
    when @has_feature("from_script") {
        io.println("SCRIPT_FEAT:YES");
    } else {
        io.println("SCRIPT_FEAT:NO");
    }
    return 0;
}
TNC_EOF

# 2a. Run build with auto-discovered build.tnc (runs via libtcc JIT!)
if (cd "$WORK_DIR/p6_bscript" && "$BIN" build -v -std="$REPO_ROOT/std") > "$WORK_DIR/p6_bs_build.log" 2>&1; then
    pass "Phase 6 build with JIT build.tnc succeeds"
else
    fail "Phase 6 build with JIT build.tnc failed: $(cat "$WORK_DIR/p6_bs_build.log")"
fi
assert_contains "$WORK_DIR/p6_bs_build.log" "libtcc JIT" "build.tnc executed via libtcc JIT"
assert_contains "$WORK_DIR/p6_bs_build.log" "build.tnc ran for debug/" "build.tnc warning directive printed with TINOC_PROFILE/TINOC_TARGET_OS"
if "$WORK_DIR/p6_bscript/tinoc-out/debug/p6bs" > "$WORK_DIR/p6_bs_run.log" 2>&1; then
    assert_contains "$WORK_DIR/p6_bs_run.log" "GENVAL:342" "main linked generated C file + c-flag (300+42=342)"
    assert_contains "$WORK_DIR/p6_bs_run.log" "SCRIPT_FEAT:YES" "tinoc:feature=from_script activated @has_feature"
else
    fail "Phase 6 build.tnc binary failed to run"
fi

# 2b. --no-build-script skips build.tnc cleanly
mkdir -p "$WORK_DIR/p6_nobs/src"
cat > "$WORK_DIR/p6_nobs/tinoc.tncc" << 'TNCC_EOF'
{
    package: { name: "p6nobs", kind: "bin", entry: "src/main.tnc" },
    features: { from_script: [] },
}
TNCC_EOF
cat > "$WORK_DIR/p6_nobs/build.tnc" << 'TNC_EOF'
import std.io;
proc main(): i32 {
    io.println("tinoc:error=should not have executed");
    return 1;
}
TNC_EOF
cat > "$WORK_DIR/p6_nobs/src/main.tnc" << 'TNC_EOF'
import std.io;
proc main(): i32 {
    io.println("NOBS_OK");
    return 0;
}
TNC_EOF
if (cd "$WORK_DIR/p6_nobs" && "$BIN" run --no-build-script -std="$REPO_ROOT/std") > "$WORK_DIR/p6_nobs.log" 2>&1; then
    pass "Phase 6 --no-build-script skips build.tnc cleanly"
else
    fail "Phase 6 --no-build-script failed: $(cat "$WORK_DIR/p6_nobs.log")"
fi
assert_contains "$WORK_DIR/p6_nobs.log" "NOBS_OK" "--no-build-script built and ran project without invoking build.tnc"

# 2c. tinoc:error= from build.tnc fails the build cleanly
if (cd "$WORK_DIR/p6_nobs" && "$BIN" build -std="$REPO_ROOT/std") > "$WORK_DIR/p6_bserr.log" 2>&1; then
    fail "expected build.tnc tinoc:error to fail build"
else
    assert_contains "$WORK_DIR/p6_bserr.log" "should not have executed" "build.tnc tinoc:error directive failed build cleanly"
fi


# ==============================================================================
# Global Sysroots & `tinoc target` (Zig-free cross-compilation)
# ==============================================================================
SR_DIR="$WORK_DIR/test_sysroots"
mkdir -p "$SR_DIR"

# 1. tinoc target dir & list
if TINOC_SYSROOT_DIR="$SR_DIR" "$BIN" target dir > "$WORK_DIR/sr_dir.log" 2>&1; then
    assert_contains "$WORK_DIR/sr_dir.log" "$SR_DIR" "tinoc target dir respects TINOC_SYSROOT_DIR"
else
    fail "tinoc target dir failed"
fi

if TINOC_SYSROOT_DIR="$SR_DIR" "$BIN" target list > "$WORK_DIR/sr_list.log" 2>&1; then
    assert_contains "$WORK_DIR/sr_list.log" "wasm32-wasi" "tinoc target list includes wasm32-wasi"
    assert_contains "$WORK_DIR/sr_list.log" "aarch64-linux-musl" "tinoc target list includes aarch64-linux-musl"
    assert_contains "$WORK_DIR/sr_list.log" "x86_64-linux-musl" "tinoc target list includes x86_64-linux-musl"
    assert_contains "$WORK_DIR/sr_list.log" "riscv64-linux-musl" "tinoc target list includes riscv64-linux-musl"
    assert_contains "$WORK_DIR/sr_list.log" "arm-linux-musleabihf" "tinoc target list includes arm-linux-musleabihf"
else
    fail "tinoc target list failed"
fi

# 2. Pre-flight missing sysroot checks on build vs check
mkdir -p "$WORK_DIR/sr_proj/src"
cat > "$WORK_DIR/sr_proj/tinoc.tncc" << 'TNCC_EOF'
{
    package: { name: "sr_proj", kind: "bin", entry: "src/main.tnc" },
    target: {
        "wasm32-wasi": {
            sysroot: "",
        },
    },
}
TNCC_EOF
cat > "$WORK_DIR/sr_proj/src/main.tnc" << 'TNC_EOF'
proc main(): i32 {
    when @target_os() == "android" {
        return 24;
    } else {
        return 0;
    }
}
TNC_EOF

if (cd "$WORK_DIR/sr_proj" && TINOC_SYSROOT_DIR="$SR_DIR" "$BIN" build --target wasm32-wasi -std="$REPO_ROOT/std") > "$WORK_DIR/sr_miss_wasi.log" 2>&1; then
    fail "expected missing wasm32-wasi sysroot to fail build"
else
    assert_contains "$WORK_DIR/sr_miss_wasi.log" "missing sysroot for target 'wasm32-wasi'" "missing wasm32-wasi sysroot emits pre-flight diagnostic"
    assert_contains "$WORK_DIR/sr_miss_wasi.log" "tinoc target add wasm32-wasi" "missing wasm32-wasi diagnostic suggests tinoc target add"
fi

if [ "$HOST_ARCH" = "aarch64" ]; then
    CROSS_GNU_TRIPLE="x86_64-linux-gnu"
    CROSS_MUSL_HINT="x86_64-linux-musl"
else
    CROSS_GNU_TRIPLE="aarch64-linux-gnu"
    CROSS_MUSL_HINT="aarch64-linux-musl"
fi
if (cd "$WORK_DIR/sr_proj" && TINOC_SYSROOT_DIR="$SR_DIR" "$BIN" build --target "$CROSS_GNU_TRIPLE" -std="$REPO_ROOT/std") > "$WORK_DIR/sr_miss_gnu.log" 2>&1; then
    fail "expected missing $CROSS_GNU_TRIPLE sysroot to fail build"
else
    assert_contains "$WORK_DIR/sr_miss_gnu.log" "$CROSS_MUSL_HINT" "missing linux-gnu sysroot suggests static musl target"
fi

if (cd "$WORK_DIR/sr_proj" && TINOC_SYSROOT_DIR="$SR_DIR" "$BIN" check --target wasm32-wasi -std="$REPO_ROOT/std") > "$WORK_DIR/sr_chk_wasi.log" 2>&1; then
    pass "tinoc check --target wasm32-wasi succeeds without installed sysroot"
else
    fail "tinoc check --target wasm32-wasi failed: $(cat "$WORK_DIR/sr_chk_wasi.log")"
fi

if (cd "$WORK_DIR/sr_proj" && TINOC_SYSROOT_DIR="$SR_DIR" "$BIN" check --target aarch64-linux-android24 -std="$REPO_ROOT/std") > "$WORK_DIR/sr_chk_and24.log" 2>&1; then
    pass "tinoc check --target aarch64-linux-android24 recognizes versioned android triple"
else
    fail "tinoc check --target aarch64-linux-android24 failed: $(cat "$WORK_DIR/sr_chk_and24.log")"
fi

# 3. --offline and --sysroot validation
if TINOC_SYSROOT_DIR="$SR_DIR" "$BIN" target add wasm32-wasi --offline > "$WORK_DIR/sr_off.log" 2>&1; then
    fail "expected tinoc target add --offline to fail"
else
    assert_contains "$WORK_DIR/sr_off.log" "--offline" "tinoc target add --offline fails cleanly"
fi

if (cd "$WORK_DIR/sr_proj" && "$BIN" build --target wasm32-wasi --sysroot "$WORK_DIR/no_such_sysroot" -std="$REPO_ROOT/std") > "$WORK_DIR/sr_bad.log" 2>&1; then
    fail "expected nonexistent --sysroot to fail"
else
    assert_contains "$WORK_DIR/sr_bad.log" "sysroot directory not found" "nonexistent --sysroot reports clear error"
fi

# 4. tinoc target list [installed] + remove + path traversal rejection
mkdir -p "$SR_DIR/wasm32-wasi"
if TINOC_SYSROOT_DIR="$SR_DIR" "$BIN" target list > "$WORK_DIR/sr_list2.log" 2>&1; then
    assert_contains "$WORK_DIR/sr_list2.log" "[installed]" "tinoc target list detects installed sysroot"
else
    fail "tinoc target list (installed) failed"
fi

if TINOC_SYSROOT_DIR="$SR_DIR" "$BIN" target remove ../escape > "$WORK_DIR/sr_trav.log" 2>&1; then
    fail "expected path traversal in target remove to fail"
else
    assert_contains "$WORK_DIR/sr_trav.log" "invalid target name" "tinoc target remove rejects path traversal"
fi

if TINOC_SYSROOT_DIR="$SR_DIR" "$BIN" target remove wasm32-wasi > "$WORK_DIR/sr_rm.log" 2>&1; then
    if [ ! -d "$SR_DIR/wasm32-wasi" ]; then
        pass "tinoc target remove deletes installed sysroot cleanly"
    else
        fail "tinoc target remove did not delete directory"
    fi
else
    fail "tinoc target remove failed: $(cat "$WORK_DIR/sr_rm.log")"
fi

printf "  passed: %d  failed: %d\n" "$PASS" "$FAIL"
if [ "$FAIL" -ne 0 ]; then
    exit 1
fi
