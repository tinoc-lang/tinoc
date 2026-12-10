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
WORK_DIR="$BASE_TMP/tinoc_suite_pkg_$$"
rm -rf "$WORK_DIR"
mkdir -p "$WORK_DIR"
trap 'rm -rf "$WORK_DIR"' EXIT INT TERM

PASS=0
FAIL=0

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

# ---------------------------------------------------------------------------
# 1. CLI help & C11 defaults
# ---------------------------------------------------------------------------
"$BIN" --help > "$WORK_DIR/help.txt" 2>&1
assert_contains "$WORK_DIR/help.txt" "Tinoc compiler & toolchain" "help banner"
assert_contains "$WORK_DIR/help.txt" "pkg <subcmd>" "help lists pkg subcommand"
assert_contains "$WORK_DIR/help.txt" "--c11 / --c23" "help lists --c11 / --c23"
assert_contains "$WORK_DIR/help.txt" "--offline" "help lists --offline"

# ---------------------------------------------------------------------------
# 2. `tinoc new` (binary project) lifecycle
# ---------------------------------------------------------------------------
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

# ---------------------------------------------------------------------------
# 3. `tinoc init --lib`, `--force`, config discovery & CLI overrides
# ---------------------------------------------------------------------------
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

# ---------------------------------------------------------------------------
# 4. `.tncc` schema validation & diagnostics
# ---------------------------------------------------------------------------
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

# ---------------------------------------------------------------------------
# 5. Phase 2A: `tinoc pkg` local path & workspace dependencies
# ---------------------------------------------------------------------------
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

# ---------------------------------------------------------------------------
# 6. Phase 2B: Git deps, `tinoc.lock`, tag/branch updates, `sync` & `--offline`
# ---------------------------------------------------------------------------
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

printf "  passed: %d  failed: %d\n" "$PASS" "$FAIL"
if [ "$FAIL" -ne 0 ]; then
    exit 1
fi
