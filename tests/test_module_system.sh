#!/usr/bin/env sh
# Comprehensive Tinoc Module System Test Suite (~200 tests across 11 categories)
# Usage: CC=clang sh tests/test_module_system.sh
set -u

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)

CC="${CC:-clang}"
TINOC_RAW="${TINOC:-./out/tinoc}"
case "$TINOC_RAW" in
    /*) TINOC="$TINOC_RAW" ;;
    *)  TINOC="$REPO_ROOT/$TINOC_RAW" ;;
esac
TINOC_STD="${TINOC_STD:-$REPO_ROOT/std}"

export CC
export TINOC
export TINOC_STD
export NO_COLOR=1

if [ ! -x "$TINOC" ]; then
    printf "error: tinoc binary not found or not executable at '%s'\n" "$TINOC" >&2
    exit 1
fi
if ! command -v "$CC" > /dev/null 2>&1; then
    printf "error: C compiler '%s' not found in PATH\n" "$CC" >&2
    exit 1
fi

WORK_DIR=$(mktemp -d "${TMPDIR:-/tmp}/tinoc_mod_suite_XXXXXX")
trap 'rm -rf "$WORK_DIR"' EXIT INT TERM

TOTAL_PASS=0
TOTAL_FAIL=0
CAT_IDX=0
CAT_NAME=""
CAT_PASS=0
CAT_FAIL=0
CASE_SEQ=0
D=""
SUMMARY_FILE="$WORK_DIR/category_summary.txt"
: > "$SUMMARY_FILE"

flush_cat() {
    if [ -n "$CAT_NAME" ]; then
        printf "%-48s  pass=%-3d  fail=%-3d  total=%-3d\n" \
            "$CAT_NAME" "$CAT_PASS" "$CAT_FAIL" "$((CAT_PASS + CAT_FAIL))" >> "$SUMMARY_FILE"
    fi
}

begin_cat() {
    flush_cat
    CAT_IDX=$((CAT_IDX + 1))
    CAT_NAME="$1"
    CAT_PASS=0
    CAT_FAIL=0
    printf "\n[%d] %s\n" "$CAT_IDX" "$CAT_NAME"
}

pass_case() {
    TOTAL_PASS=$((TOTAL_PASS + 1))
    CAT_PASS=$((CAT_PASS + 1))
}

fail_case() {
    TOTAL_FAIL=$((TOTAL_FAIL + 1))
    CAT_FAIL=$((CAT_FAIL + 1))
    printf "  [FAIL] %s: %s\n" "$1" "$2" >&2
    if [ -n "${3:-}" ] && [ -f "$3" ]; then
        head -n 25 "$3" | sed 's/^/         /' >&2
    fi
}

mk_dir() {
    CASE_SEQ=$((CASE_SEQ + 1))
    D="$WORK_DIR/case_${CASE_SEQ}"
    mkdir -p "$D"
}

# Build & run a standalone .tnc file with Clang and check stdout contains $3
run_tnc_ok() {
    tname="$1"
    src="$2"
    want="$3"
    out_bin="${src%.tnc}.bin"
    log="${src%.tnc}.log"
    if ! "$TINOC" build --no-cache --cc "$CC" -o "$out_bin" "$src" > "$log" 2>&1; then
        fail_case "$tname" "build failed" "$log"
        return
    fi
    if ! "$out_bin" > "${log}.run" 2>&1; then
        fail_case "$tname" "runtime non-zero exit" "${log}.run"
        return
    fi
    if [ -z "$want" ] || grep -Fq -- "$want" "${log}.run"; then
        pass_case "$tname"
    else
        fail_case "$tname" "expected stdout containing '$want'" "${log}.run"
    fi
}

# Build & run a project directory (with tinoc.tncc) and check stdout contains $3
run_proj_ok() {
    tname="$1"
    pdir="$2"
    want="$3"
    log="$pdir/_run.log"
    if (cd "$pdir" && "$TINOC" run --no-cache --cc "$CC" > "$log" 2>&1); then
        if [ -z "$want" ] || grep -Fq -- "$want" "$log"; then
            pass_case "$tname"
        else
            fail_case "$tname" "expected stdout containing '$want'" "$log"
        fi
    else
        fail_case "$tname" "project run failed" "$log"
    fi
}

# Expect `tinoc check` on a standalone file to fail with diagnostic containing $3 (and optional $4)
check_tnc_fail() {
    tname="$1"
    src="$2"
    want1="$3"
    want2="${4:-}"
    log="${src%.tnc}.chk"
    if "$TINOC" check "$src" > "$log" 2>&1; then
        fail_case "$tname" "expected compile failure, but check succeeded" "$log"
        return
    fi
    if ! grep -Fq -- "$want1" "$log"; then
        fail_case "$tname" "missing expected diagnostic '$want1'" "$log"
        return
    fi
    if [ -n "$want2" ] && ! grep -Fq -- "$want2" "$log"; then
        fail_case "$tname" "missing expected diagnostic '$want2'" "$log"
        return
    fi
    pass_case "$tname"
}

# Expect `tinoc check` inside a project directory to fail with diagnostic containing $3
check_proj_fail() {
    tname="$1"
    pdir="$2"
    want1="$3"
    want2="${4:-}"
    log="$pdir/_chk.log"
    if (cd "$pdir" && "$TINOC" check > "$log" 2>&1); then
        fail_case "$tname" "expected project check failure, but succeeded" "$log"
        return
    fi
    if ! grep -Fq -- "$want1" "$log"; then
        fail_case "$tname" "missing expected diagnostic '$want1'" "$log"
        return
    fi
    if [ -n "$want2" ] && ! grep -Fq -- "$want2" "$log"; then
        fail_case "$tname" "missing expected diagnostic '$want2'" "$log"
        return
    fi
    pass_case "$tname"
}

# Emit C11 and verify strict ISO C11 -pedantic -Wall -Wextra -Werror cleanliness
check_c11_clean() {
    tname="$1"
    src="$2"
    cfile="${src%.tnc}.c"
    log="${src%.tnc}.c11.log"
    if ! "$TINOC" emit "$src" -o "$cfile" > "$log" 2>&1; then
        fail_case "$tname" "tinoc emit failed" "$log"
        return
    fi
    if ! "$CC" -std=c11 -pedantic -Wall -Wextra -Werror \
        -Wno-unused-variable -Wno-unused-const-variable -Wno-unused-but-set-variable -Wno-pointer-sign \
        -fsyntax-only "$cfile" > "${log}.cc" 2>&1; then
        fail_case "$tname" "C11 -pedantic -Wall -Wextra -Werror failed" "${log}.cc"
        return
    fi
    pass_case "$tname"
}

# Emit C11 from inside a project directory (so tinoc.tncc deps resolve)
check_proj_c11_clean() {
    tname="$1"
    pdir="$2"
    cfile="$pdir/_emit.c"
    log="$pdir/_c11.log"
    if ! (cd "$pdir" && "$TINOC" emit -o "$cfile" > "$log" 2>&1); then
        fail_case "$tname" "project tinoc emit failed" "$log"
        return
    fi
    if ! "$CC" -std=c11 -pedantic -Wall -Wextra -Werror \
        -Wno-unused-variable -Wno-unused-const-variable -Wno-unused-but-set-variable -Wno-pointer-sign \
        -fsyntax-only "$cfile" > "${log}.cc" 2>&1; then
        fail_case "$tname" "C11 -pedantic -Wall -Wextra -Werror failed" "${log}.cc"
        return
    fi
    pass_case "$tname"
}

printf "=== Tinoc Module System Comprehensive Test Suite ===\n"
printf "TINOC=%s\nCC=%s\nTINOC_STD=%s\n" "$TINOC" "$CC" "$TINOC_STD"

# ===========================================================================
# CATEGORY 1: Full `std` Facade (std/mod.tnc, std/collections/mod.tnc)
# ===========================================================================
begin_cat "1. Full std Facade"

# 1.1 std.STD_VERSION
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std;
proc main(): i32 {
    std.io.println(std.STD_VERSION);
    return 0;
}
EOF
run_tnc_ok "std.STD_VERSION via import std" "$D/main.tnc" "beta-v1.0-p1"

# 1.2 std.io.println + STDOUT_FD + STDERR_FD
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std;
proc main(): i32 {
    if std.io.STDOUT_FD == 1 and std.io.STDERR_FD == 2 {
        std.io.println("io_ok");
    }
    return 0;
}
EOF
run_tnc_ok "std.io.println & FD constants" "$D/main.tnc" "io_ok"

# 1.3 std.collections.vec.Vec
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std;
proc main(): i32 {
    mut v: std.collections.vec.Vec(i32) = std.collections.vec.Vec(i32).init();
    defer v.deinit();
    v.push(11);
    v.push(22);
    if v.len() == 2 and v.at(1) == 22 {
        std.io.println("vec_deep_ok");
    }
    return 0;
}
EOF
run_tnc_ok "std.collections.vec.Vec 3-level chain" "$D/main.tnc" "vec_deep_ok"

# 1.4 std.collections.Vec (2-level facade)
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std;
proc main(): i32 {
    mut v: std.collections.Vec(i32) = std.collections.Vec(i32).init();
    defer v.deinit();
    v.push(7);
    if v.at(0) == 7 {
        std.io.println("vec_mid_ok");
    }
    return 0;
}
EOF
run_tnc_ok "std.collections.Vec 2-level facade" "$D/main.tnc" "vec_mid_ok"

# 1.5 std.Vec (1-level facade)
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std;
proc main(): i32 {
    mut v: std.Vec(i32) = std.Vec(i32).init();
    defer v.deinit();
    v.push(99);
    if v.at(0) == 99 {
        std.io.println("vec_top_ok");
    }
    return 0;
}
EOF
run_tnc_ok "std.Vec top-level facade" "$D/main.tnc" "vec_top_ok"

# 1.6 std.collections.string.String & std.String
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std;
proc main(): i32 {
    mut s1: std.collections.string.String = std.collections.string.String.from_str("hi");
    defer s1.deinit();
    mut s2: std.String = std.String.from_str("_std");
    defer s2.deinit();
    s1.push_str(s2.as_str());
    std.io.println(s1.as_str());
    return 0;
}
EOF
run_tnc_ok "std.collections.string.String & std.String" "$D/main.tnc" "hi_std"

# 1.7 std.collections.hash_map.HashMap & std.HashMap
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std;
proc main(): i32 {
    mut m: std.collections.hash_map.HashMap(str, i32) = std.collections.hash_map.HashMap(str, i32).init();
    defer m.deinit();
    m.put("a", 5);
    mut m2: std.HashMap(str, i32) = std.HashMap(str, i32).init();
    defer m2.deinit();
    m2.put("b", 7);
    if m.get("a").unwrap() + m2.get("b").unwrap() == 12 {
        std.io.println("hashmap_ok");
    }
    return 0;
}
EOF
run_tnc_ok "std.collections.hash_map.HashMap & std.HashMap" "$D/main.tnc" "hashmap_ok"

# 1.8 std.collections.hash_set.HashSet & std.HashSet
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std;
proc main(): i32 {
    mut s: std.collections.hash_set.HashSet(i32) = std.collections.hash_set.HashSet(i32).init();
    defer s.deinit();
    s.insert(42);
    mut s2: std.HashSet(i32) = std.HashSet(i32).init();
    defer s2.deinit();
    s2.insert(42);
    if s.contains(42) and s2.contains(42) {
        std.io.println("hashset_ok");
    }
    return 0;
}
EOF
run_tnc_ok "std.collections.hash_set.HashSet & std.HashSet" "$D/main.tnc" "hashset_ok"

# 1.9 std.collections.deque.Deque & std.Deque
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std;
proc main(): i32 {
    mut dq: std.collections.deque.Deque(i32) = std.collections.deque.Deque(i32).init();
    defer dq.deinit();
    dq.push_back(3);
    mut dq2: std.Deque(i32) = std.Deque(i32).init();
    defer dq2.deinit();
    dq2.push_front(4);
    if dq.pop_front().unwrap() + dq2.pop_back().unwrap() == 7 {
        std.io.println("deque_ok");
    }
    return 0;
}
EOF
run_tnc_ok "std.collections.deque.Deque & std.Deque" "$D/main.tnc" "deque_ok"

# 1.10 std.collections.bitset.BitSet & std.BitSet
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std;
proc main(): i32 {
    mut b1: std.collections.bitset.BitSet = std.collections.bitset.BitSet.init();
    defer b1.deinit();
    b1.set(5);
    mut b2: std.BitSet = std.BitSet.init();
    defer b2.deinit();
    b2.set(10);
    if b1.test(5) and b2.test(10) {
        std.io.println("bitset_ok");
    }
    return 0;
}
EOF
run_tnc_ok "std.collections.bitset.BitSet & std.BitSet" "$D/main.tnc" "bitset_ok"

# 1.11 std.collections.str_pool.StrPool & std.StrPool
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std;
proc main(): i32 {
    mut p1: std.collections.str_pool.StrPool = std.collections.str_pool.StrPool.init();
    defer p1.deinit();
    let id1: u32 = p1.intern("sym");
    mut p2: std.StrPool = std.StrPool.init();
    defer p2.deinit();
    let id2: u32 = p2.intern("sym");
    if p1.intern("sym") == id1 and p2.intern("sym") == id2 {
        std.io.println("strpool_ok");
    }
    return 0;
}
EOF
run_tnc_ok "std.collections.str_pool.StrPool & std.StrPool" "$D/main.tnc" "strpool_ok"

# 1.12 std.Option & std.option.Option
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std;
proc main(): i32 {
    let a: std.Option(i32) = std.Option(i32).some(10);
    let b: std.option.Option(i32) = std.option.Option(i32).some(20);
    if a.unwrap() + b.unwrap() == 30 {
        std.io.println("option_ok");
    }
    return 0;
}
EOF
run_tnc_ok "std.Option & std.option.Option" "$D/main.tnc" "option_ok"

# 1.13 std.Arena & std.mem.Arena
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std;
proc main(): i32 {
    mut a1: std.Arena = std.Arena.create(1024);
    defer a1.destroy();
    mut a2: std.mem.Arena = std.mem.Arena.create(1024);
    defer a2.destroy();
    let s1: str = std.string.clone(&mut a1, "ok1");
    let s2: str = std.string.clone(&mut a2, "ok2");
    if std.string.eq(s1, "ok1") and std.string.eq(s2, "ok2") {
        std.io.println("arena_ok");
    }
    return 0;
}
EOF
run_tnc_ok "std.Arena & std.mem.Arena" "$D/main.tnc" "arena_ok"

# 1.14 std.math.sqrt & std.math.clamp
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std;
proc main(): i32 {
    let r: f64 = std.math.sqrt(25.0);
    let c: i32 = std.math.clamp(50, 0, 10);
    if r > 4.99 and r < 5.01 and c == 10 {
        std.io.println("math_ok");
    }
    return 0;
}
EOF
run_tnc_ok "std.math.sqrt & std.math.clamp" "$D/main.tnc" "math_ok"

# 1.15 std.fs.exists + write_file + read_to_string + remove
mk_dir
cat > "$D/main.tnc" << EOF
import std;
proc main(): i32 {
    let p: str = "$D/fs_probe.txt";
    std.fs.write_file(p, "hello_fs") catch { return 1; };
    defer { std.fs.remove(p) catch {}; }
    if std.fs.exists(p) {
        mut s: std.String = std.fs.read_to_string(p) catch std.String.init();
        defer s.deinit();
        std.io.println(s.as_str());
    }
    return 0;
}
EOF
run_tnc_ok "std.fs.exists/write_file/read_to_string/remove" "$D/main.tnc" "hello_fs"

# 1.16 std.os.temp_dir
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std;
proc main(): i32 {
    let td: str = std.os.temp_dir();
    if td.len > 0 {
        std.io.println("os_ok");
    }
    return 0;
}
EOF
run_tnc_ok "std.os.temp_dir via import std" "$D/main.tnc" "os_ok"

# 1.17 std.path.normalize & join
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std;
proc main(): i32 {
    mut a: std.Arena = std.Arena.create(2048);
    defer a.destroy();
    let p: str = std.path.normalize(&mut a, "a/./b/../c.tnc");
    std.io.println(p);
    return 0;
}
EOF
run_tnc_ok "std.path.normalize via import std" "$D/main.tnc" "a/c.tnc"

# 1.18 std.string.trim & parse_i64
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std;
proc main(): i32 {
    let t: str = std.string.trim("  -42 \n");
    let v: i64 = std.string.parse_i64(t) catch 0;
    if v == -42 {
        std.io.println("string_ok");
    }
    return 0;
}
EOF
run_tnc_ok "std.string.trim & parse_i64" "$D/main.tnc" "string_ok"

# 1.19 std.fmt.format
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std;
proc main(): i32 {
    mut s: std.String = std.fmt.format("x={} ok={}", 7, true);
    defer s.deinit();
    std.io.println(s.as_str());
    return 0;
}
EOF
run_tnc_ok "std.fmt.format via import std" "$D/main.tnc" "x=7 ok=true"

# 1.20 std.slice.sort & binary_search
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std;
proc main(): i32 {
    mut a: [4]i32 = [40, 10, 30, 20];
    let ms: []mut i32 = a[0..4];
    std.slice.sort(ms);
    let idx: usize = std.slice.binary_search(a[0..4], 30).unwrap();
    if idx == 2 {
        std.io.println("slice_ok");
    }
    return 0;
}
EOF
run_tnc_ok "std.slice.sort & binary_search" "$D/main.tnc" "slice_ok"

# 1.21 std.hash.fnv1a_str
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std;
proc main(): i32 {
    let h1: u64 = std.hash.fnv1a_str("tinoc");
    let h2: u64 = std.hash.hash_value("tinoc");
    if h1 == h2 and h1 != 0 {
        std.io.println("hash_ok");
    }
    return 0;
}
EOF
run_tnc_ok "std.hash.fnv1a_str via import std" "$D/main.tnc" "hash_ok"

# 1.22 std.utf8.is_valid & codepoint_count
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std;
proc main(): i32 {
    let n: usize = std.utf8.codepoint_count("abc") catch 0;
    if std.utf8.is_valid("abc") and n == 3 {
        std.io.println("utf8_ok");
    }
    return 0;
}
EOF
run_tnc_ok "std.utf8.is_valid & codepoint_count" "$D/main.tnc" "utf8_ok"

# 1.23 std.rand.Rng
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std;
proc main(): i32 {
    mut rng: std.rand.Rng = std.rand.Rng.seed(123);
    let v: u64 = rng.range_u64(1, 5);
    if v >= 1 and v <= 5 {
        std.io.println("rand_ok");
    }
    return 0;
}
EOF
run_tnc_ok "std.rand.Rng via import std" "$D/main.tnc" "rand_ok"

# 1.24 std.time.Duration & std.term.RED
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std;
proc main(): i32 {
    let d: std.time.Duration = std.time.Duration.from_ms(2);
    if d.as_us() == 2000 and std.term.RED.len > 0 {
        std.io.println("time_term_ok");
    }
    return 0;
}
EOF
run_tnc_ok "std.time.Duration & std.term.RED" "$D/main.tnc" "time_term_ok"

# 1.25 Aliased `import std as s;`
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std as s;
proc main(): i32 {
    mut v: s.collections.vec.Vec(i32) = s.collections.vec.Vec(i32).init();
    defer v.deinit();
    v.push(s.math.min(8, 12));
    if v.at(0) == 8 {
        s.io.println("alias_std_ok");
    }
    return 0;
}
EOF
run_tnc_ok "import std as s aliased facade" "$D/main.tnc" "alias_std_ok"

# 1.26 Selective `import std : io, math, Vec, String;`
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std : io, math, Vec, String;
proc main(): i32 {
    mut v: Vec(i32) = Vec(i32).init();
    defer v.deinit();
    v.push(math.clamp(20, 0, 5));
    mut s: String = String.from_str("sel_std_ok");
    defer s.deinit();
    if v.at(0) == 5 {
        io.println(s.as_str());
    }
    return 0;
}
EOF
run_tnc_ok "selective import from std facade" "$D/main.tnc" "sel_std_ok"

# ===========================================================================
# CATEGORY 2: Reachability / Dead-Proc & `#link` Pruning (`mark_live_program`)
# ===========================================================================
begin_cat "2. Reachability, Dead-Proc & #link Pruning"

# 2.1 `import std;` without std.math does NOT link -lm
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std;
proc main(): i32 {
    std.io.println("no_math");
    return 0;
}
EOF
if "$TINOC" build -v --no-cache --cc "$CC" -o "$D/main.bin" "$D/main.tnc" > "$D/build.log" 2>&1; then
    if grep -Eq '(^|[[:space:]])-lm([[:space:]]|$)' "$D/build.log"; then
        fail_case "import std without math omits -lm" "unexpected -lm in link command" "$D/build.log"
    else
        pass_case "import std without math omits -lm"
    fi
else
    fail_case "import std without math omits -lm" "build failed" "$D/build.log"
fi

# 2.2 `import std;` without std.math prunes unused std.math procs from emitted C
if "$TINOC" emit "$D/main.tnc" -o "$D/main.c" > "$D/emit.log" 2>&1; then
    if grep -Fq "std__math__sqrt" "$D/main.c"; then
        fail_case "import std without math prunes std.math.sqrt from C" "found dead std__math__sqrt in C" "$D/emit.log"
    else
        pass_case "import std without math prunes std.math.sqrt from C"
    fi
else
    fail_case "import std without math prunes std.math.sqrt from C" "emit failed" "$D/emit.log"
fi

# 2.3 C11 -pedantic -Wall -Wextra -Werror clean on pruned `import std;`
check_c11_clean "pruned import std C11 -Wall -Wextra clean" "$D/main.tnc"

# 2.4 `import std;` calling std.math.sqrt DOES link -lm and runs
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std;
proc main(): i32 {
    let r: f64 = std.math.sqrt(16.0);
    if r > 3.99 and r < 4.01 {
        std.io.println("sqrt_ok");
    }
    return 0;
}
EOF
if "$TINOC" build -v --no-cache --cc "$CC" -o "$D/main.bin" "$D/main.tnc" > "$D/build.log" 2>&1; then
    if grep -Eq '(^|[[:space:]])-lm([[:space:]]|$)' "$D/build.log" && "$D/main.bin" | grep -Fq "sqrt_ok"; then
        pass_case "import std calling std.math.sqrt links -lm and runs"
    else
        fail_case "import std calling std.math.sqrt links -lm and runs" "missing -lm or bad output" "$D/build.log"
    fi
else
    fail_case "import std calling std.math.sqrt links -lm and runs" "build failed" "$D/build.log"
fi

# 2.5 `import std;` calling std.math.sin DOES link -lm and runs
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std;
proc main(): i32 {
    let s: f64 = std.math.sin(0.0);
    if s > -0.01 and s < 0.01 {
        std.io.println("sin_ok");
    }
    return 0;
}
EOF
if "$TINOC" build -v --no-cache --cc "$CC" -o "$D/main.bin" "$D/main.tnc" > "$D/build.log" 2>&1; then
    if grep -Eq '(^|[[:space:]])-lm([[:space:]]|$)' "$D/build.log" && "$D/main.bin" | grep -Fq "sin_ok"; then
        pass_case "import std calling std.math.sin links -lm and runs"
    else
        fail_case "import std calling std.math.sin links -lm and runs" "missing -lm or bad output" "$D/build.log"
    fi
else
    fail_case "import std calling std.math.sin links -lm and runs" "build failed" "$D/build.log"
fi

# 2.6 `import std;` calling pure Tinoc std.math.clamp does NOT link -lm
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std;
proc main(): i32 {
    let v: i32 = std.math.clamp(99, 0, 10);
    if v == 10 {
        std.io.println("clamp_ok");
    }
    return 0;
}
EOF
if "$TINOC" build -v --no-cache --cc "$CC" -o "$D/main.bin" "$D/main.tnc" > "$D/build.log" 2>&1; then
    if grep -Eq '(^|[[:space:]])-lm([[:space:]]|$)' "$D/build.log"; then
        fail_case "pure std.math.clamp omits -lm" "unexpected -lm in link command" "$D/build.log"
    elif "$D/main.bin" | grep -Fq "clamp_ok"; then
        pass_case "pure std.math.clamp omits -lm"
    else
        fail_case "pure std.math.clamp omits -lm" "unexpected runtime output"
    fi
else
    fail_case "pure std.math.clamp omits -lm" "build failed" "$D/build.log"
fi

# 2.7 `import std.math;` unused does NOT link -lm
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std.math;
import std.io;
proc main(): i32 {
    io.println("unused_math");
    return 0;
}
EOF
if "$TINOC" build -v --no-cache --cc "$CC" -o "$D/main.bin" "$D/main.tnc" > "$D/build.log" 2>&1; then
    if grep -Eq '(^|[[:space:]])-lm([[:space:]]|$)' "$D/build.log"; then
        fail_case "unused import std.math omits -lm" "unexpected -lm in link command" "$D/build.log"
    else
        pass_case "unused import std.math omits -lm"
    fi
else
    fail_case "unused import std.math omits -lm" "build failed" "$D/build.log"
fi

# 2.8 Unreachable `#link "nonexistent_tinoc_lib_xyz"` is pruned so build succeeds
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std.io;
#link "nonexistent_tinoc_lib_xyz"
proc dead_linked(): i32 {
    return 1;
}
proc main(): i32 {
    io.println("pruned_link_ok");
    return 0;
}
EOF
run_tnc_ok "unreachable #link proc pruned without linker error" "$D/main.tnc" "pruned_link_ok"

# 2.9 Reachable `#link "m"` is preserved in link command
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std.io;
#link "m"
proc live_linked(): i32 {
    return 7;
}
proc main(): i32 {
    if live_linked() == 7 {
        io.println("live_link_ok");
    }
    return 0;
}
EOF
if "$TINOC" build -v --no-cache --cc "$CC" -o "$D/main.bin" "$D/main.tnc" > "$D/build.log" 2>&1; then
    if grep -Eq '(^|[[:space:]])-lm([[:space:]]|$)' "$D/build.log" && "$D/main.bin" | grep -Fq "live_link_ok"; then
        pass_case "reachable #link 'm' preserved in link command"
    else
        fail_case "reachable #link 'm' preserved in link command" "missing -lm or bad output" "$D/build.log"
    fi
else
    fail_case "reachable #link 'm' preserved in link command" "build failed" "$D/build.log"
fi

# 2.10 Transitive reachability preserves #link
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std.io;
#link "m"
proc step_b(): i32 { return 5; }
proc step_a(): i32 { return step_b() + 1; }
proc main(): i32 {
    if step_a() == 6 {
        io.println("trans_live_ok");
    }
    return 0;
}
EOF
if "$TINOC" build -v --no-cache --cc "$CC" -o "$D/main.bin" "$D/main.tnc" > "$D/build.log" 2>&1; then
    if grep -Eq '(^|[[:space:]])-lm([[:space:]]|$)' "$D/build.log"; then
        pass_case "transitive reachability keeps #link 'm'"
    else
        fail_case "transitive reachability keeps #link 'm'" "missing -lm" "$D/build.log"
    fi
else
    fail_case "transitive reachability keeps #link 'm'" "build failed" "$D/build.log"
fi

# 2.11 Transitive unreachability prunes #link
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std.io;
#link "nonexistent_trans_lib_999"
proc dead_b(): i32 { return 1; }
proc dead_a(): i32 { return dead_b(); }
proc main(): i32 {
    io.println("trans_dead_ok");
    return 0;
}
EOF
run_tnc_ok "transitive dead #link pruned" "$D/main.tnc" "trans_dead_ok"

# 2.12 & 2.13 Dead local proc omitted, live local proc kept in emitted C
mk_dir
cat > "$D/main.tnc" << 'EOF'
proc totally_unused_proc_xyz(): i32 { return 123; }
proc live_helper_abc(): i32 { return 456; }
proc main(): i32 {
    return live_helper_abc() - 456;
}
EOF
if "$TINOC" emit "$D/main.tnc" -o "$D/main.c" > "$D/emit.log" 2>&1; then
    if grep -Fq "totally_unused_proc_xyz" "$D/main.c"; then
        fail_case "dead local proc omitted from emitted C" "found dead proc in C"
    else
        pass_case "dead local proc omitted from emitted C"
    fi
    if grep -Fq "live_helper_abc" "$D/main.c"; then
        pass_case "live local proc kept in emitted C"
    else
        fail_case "live local proc kept in emitted C" "live proc missing from C"
    fi
else
    fail_case "dead local proc omitted from emitted C" "emit failed" "$D/emit.log"
    fail_case "live local proc kept in emitted C" "emit failed" "$D/emit.log"
fi

# 2.14 Dead imported proc omitted from emitted C
mk_dir
cat > "$D/lib.tnc" << 'EOF'
pub proc used_fn_111(): i32 { return 10; }
pub proc dead_fn_222(): i32 { return 20; }
EOF
cat > "$D/main.tnc" << 'EOF'
import .lib;
proc main(): i32 {
    return lib.used_fn_111() - 10;
}
EOF
if "$TINOC" emit "$D/main.tnc" -o "$D/main.c" > "$D/emit.log" 2>&1; then
    if grep -Fq "dead_fn_222" "$D/main.c"; then
        fail_case "dead imported proc omitted from emitted C" "found dead_fn_222 in C"
    else
        pass_case "dead imported proc omitted from emitted C"
    fi
else
    fail_case "dead imported proc omitted from emitted C" "emit failed" "$D/emit.log"
fi

# 2.15 Function pointer keeps target proc live
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std.io;
proc target_cb(x: i32): i32 { return x * 3; }
proc apply(f: proc(i32): i32, v: i32): i32 { return f(v); }
proc main(): i32 {
    let fp: proc(i32): i32 = target_cb;
    if apply(fp, 7) == 21 {
        io.println("fnptr_live_ok");
    }
    return 0;
}
EOF
run_tnc_ok "function pointer keeps target proc live" "$D/main.tnc" "fnptr_live_ok"

# 2.16 Defer statement keeps referenced cleanup proc live
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std.io;
proc on_exit_cleanup(): void {
    io.println("defer_live_ok");
}
proc main(): i32 {
    defer on_exit_cleanup();
    return 0;
}
EOF
run_tnc_ok "defer keeps referenced cleanup proc live" "$D/main.tnc" "defer_live_ok"

# ===========================================================================
# CATEGORY 3: True Per-Package `PackageId` + `pkg_root` Isolation
# ===========================================================================
begin_cat "3. Per-Package PackageId & pkg_root Isolation"

# Shared multi-package fixture: dep_a, dep_b, user_app
mk_dir
MP="$D"
mkdir -p "$MP/dep_a/src/sub" "$MP/dep_b/src" "$MP/user_app/src/nested"

cat > "$MP/dep_a/tinoc.tncc" << 'EOF'
{
    package: { name: "dep_a", version: "0.1.0", kind: "lib" },
}
EOF
cat > "$MP/dep_a/src/secret.tnc" << 'EOF'
pkg const SECRET_A: i32 = 101;
pkg struct SecretBoxA { pub val: i32; }
pkg proc secret_a(): i32 { return SECRET_A; }
EOF
cat > "$MP/dep_a/src/sub/child.tnc" << 'EOF'
import ..secret;
pkg proc via_child(): i32 { return secret.secret_a() + 1; }
EOF
cat > "$MP/dep_a/src/mod.tnc" << 'EOF'
import .secret;
import .sub.child;
pkg import .secret as pkg_secret;

pub struct PublicBoxA {
    pub x: i32;
}
pkg proc (self: PublicBoxA) pkg_method(): i32 {
    return self.x + 10;
}
pub proc (self: PublicBoxA) pub_method(): i32 {
    return self.pkg_method();
}

pkg const PKG_VAL_A: i32 = 55;
pkg struct PkgStructA { pub n: i32; }
pkg proc pkg_only_a(): i32 { return 77; }

pub proc call_internal_a(): i32 {
    let b: secret.SecretBoxA = secret.SecretBoxA { .val = child.via_child() };
    return b.val;
}
EOF

cat > "$MP/dep_b/tinoc.tncc" << 'EOF'
{
    package: { name: "dep_b", version: "0.1.0", kind: "lib" },
}
EOF
cat > "$MP/dep_b/src/secret.tnc" << 'EOF'
pkg proc secret_b(): i32 { return 202; }
EOF
cat > "$MP/dep_b/src/mod.tnc" << 'EOF'
import .secret;
pkg proc pkg_only_b(): i32 { return 88; }
pub proc call_internal_b(): i32 { return secret.secret_b(); }
EOF

cat > "$MP/user_app/tinoc.tncc" << 'EOF'
{
    package: { name: "user_app", version: "0.1.0", kind: "bin" },
    deps: {
        dep_a: { path: "../dep_a" },
        dep_b: { path: "../dep_b" },
    },
}
EOF
cat > "$MP/user_app/src/internal.tnc" << 'EOF'
pkg const USER_PKG_CONST: i32 = 33;
pkg struct UserPkgStruct { pub v: i32; }
pkg proc user_pkg_fn(): i32 { return USER_PKG_CONST; }

pub struct UserBox { pub n: i32; }
pkg proc (self: UserBox) pkg_bump(): i32 { return self.n + 5; }
EOF
cat > "$MP/user_app/src/reexp.tnc" << 'EOF'
pkg import .internal;
EOF
cat > "$MP/user_app/src/nested/leaf.tnc" << 'EOF'
import ..internal;
pub proc read_parent_pkg(): i32 {
    let s: internal.UserPkgStruct = internal.UserPkgStruct { .v = internal.user_pkg_fn() };
    return s.v;
}
EOF

# 3.1 Same-package `pkg proc` accessible from sibling
cat > "$MP/user_app/src/main.tnc" << 'EOF'
import std.io;
import .internal;
proc main(): i32 {
    if internal.user_pkg_fn() == 33 { io.println("same_pkg_proc_ok"); }
    return 0;
}
EOF
run_proj_ok "same-package pkg proc from sibling" "$MP/user_app" "same_pkg_proc_ok"

# 3.2 Same-package `pkg proc` & `pkg struct` from nested submodule
cat > "$MP/user_app/src/main.tnc" << 'EOF'
import std.io;
import .nested.leaf;
proc main(): i32 {
    if leaf.read_parent_pkg() == 33 { io.println("same_pkg_nested_ok"); }
    return 0;
}
EOF
run_proj_ok "same-package pkg proc/struct from nested submodule" "$MP/user_app" "same_pkg_nested_ok"

# 3.3 Same-package `pkg const` & `pkg struct`
cat > "$MP/user_app/src/main.tnc" << 'EOF'
import std.io;
import .internal;
proc main(): i32 {
    let s: internal.UserPkgStruct = internal.UserPkgStruct { .v = internal.USER_PKG_CONST };
    if s.v == 33 { io.println("same_pkg_const_struct_ok"); }
    return 0;
}
EOF
run_proj_ok "same-package pkg const and pkg struct" "$MP/user_app" "same_pkg_const_struct_ok"

# 3.4 Same-package `pkg` method on `pub struct`
cat > "$MP/user_app/src/main.tnc" << 'EOF'
import std.io;
import .internal;
proc main(): i32 {
    let b: internal.UserBox = internal.UserBox { .n = 10 };
    if b.pkg_bump() == 15 { io.println("same_pkg_method_ok"); }
    return 0;
}
EOF
run_proj_ok "same-package pkg method on pub struct" "$MP/user_app" "same_pkg_method_ok"

# 3.5 Same-package `pkg import` re-export accessible
cat > "$MP/user_app/src/main.tnc" << 'EOF'
import std.io;
import .reexp;
proc main(): i32 {
    if reexp.internal.user_pkg_fn() == 33 { io.println("same_pkg_reexp_ok"); }
    return 0;
}
EOF
run_proj_ok "same-package pkg import re-export accessible" "$MP/user_app" "same_pkg_reexp_ok"

# 3.6 Dep A pub proc calling its own pkg proc/submodule works from user
cat > "$MP/user_app/src/main.tnc" << 'EOF'
import std.io;
import dep_a;
proc main(): i32 {
    let b: dep_a.PublicBoxA = dep_a.PublicBoxA { .x = 5 };
    if dep_a.call_internal_a() == 102 and b.pub_method() == 15 {
        io.println("dep_a_internal_ok");
    }
    return 0;
}
EOF
run_proj_ok "dep_a pub proc accesses own pkg items" "$MP/user_app" "dep_a_internal_ok"

# 3.7 Dep A and Dep B both having `src/secret.tnc` coexist cleanly
cat > "$MP/user_app/src/main.tnc" << 'EOF'
import std.io;
import dep_a;
import dep_b;
proc main(): i32 {
    if dep_a.call_internal_a() == 102 and dep_b.call_internal_b() == 202 {
        io.println("dep_ab_coexist_ok");
    }
    return 0;
}
EOF
run_proj_ok "dep_a and dep_b own pkg modules coexist cleanly" "$MP/user_app" "dep_ab_coexist_ok"

# 3.8 User CANNOT call `pkg proc` from dep_a
cat > "$MP/user_app/src/main.tnc" << 'EOF'
import dep_a;
proc main(): i32 {
    return dep_a.pkg_only_a();
}
EOF
check_proj_fail "user cannot call dep_a pkg proc" "$MP/user_app" "package-private"

# 3.9 User CANNOT access `pkg const` from dep_a
cat > "$MP/user_app/src/main.tnc" << 'EOF'
import dep_a;
proc main(): i32 {
    return dep_a.PKG_VAL_A;
}
EOF
check_proj_fail "user cannot access dep_a pkg const" "$MP/user_app" "package-private"

# 3.10 User CANNOT access `pkg struct` from dep_a
cat > "$MP/user_app/src/main.tnc" << 'EOF'
import dep_a;
proc main(): i32 {
    let s: dep_a.PkgStructA = dep_a.PkgStructA { .n = 1 };
    return s.n;
}
EOF
check_proj_fail "user cannot access dep_a pkg struct" "$MP/user_app" "package-private"

# 3.11 User CANNOT call `pkg` method on `pub struct` from dep_a
cat > "$MP/user_app/src/main.tnc" << 'EOF'
import dep_a;
proc main(): i32 {
    let b: dep_a.PublicBoxA = dep_a.PublicBoxA { .x = 1 };
    return b.pkg_method();
}
EOF
check_proj_fail "user cannot call dep_a pkg method" "$MP/user_app" "package-private"

# 3.12 User CANNOT access `pkg import` re-export from dep_a
cat > "$MP/user_app/src/main.tnc" << 'EOF'
import dep_a;
proc main(): i32 {
    return dep_a.pkg_secret.secret_a();
}
EOF
check_proj_fail "user cannot access dep_a pkg import re-export" "$MP/user_app" "private"

# 3.13 User CANNOT selectively import `pkg proc` from dep_a
cat > "$MP/user_app/src/main.tnc" << 'EOF'
import dep_a : pkg_only_a;
proc main(): i32 {
    return pkg_only_a();
}
EOF
check_proj_fail "user cannot selectively import dep_a pkg proc" "$MP/user_app" "package-private"

# 3.14 Dep A CANNOT call Dep B's `pkg proc` (distinct PackageIds across deps!)
mk_dir
MP2="$D"
mkdir -p "$MP2/dep_b/src" "$MP2/dep_a/src" "$MP2/app/src"
cat > "$MP2/dep_b/tinoc.tncc" << 'EOF'
{ package: { name: "dep_b", version: "0.1.0", kind: "lib" } }
EOF
cat > "$MP2/dep_b/src/mod.tnc" << 'EOF'
pkg proc b_pkg_secret(): i32 { return 7; }
pub proc b_pub(): i32 { return b_pkg_secret(); }
EOF
cat > "$MP2/dep_a/tinoc.tncc" << 'EOF'
{
    package: { name: "dep_a", version: "0.1.0", kind: "lib" },
    deps: { dep_b: { path: "../dep_b" } },
}
EOF
cat > "$MP2/dep_a/src/mod.tnc" << 'EOF'
import dep_b;
pub proc try_steal_b(): i32 { return dep_b.b_pkg_secret(); }
EOF
cat > "$MP2/app/tinoc.tncc" << 'EOF'
{
    package: { name: "app", version: "0.1.0", kind: "bin" },
    deps: {
        dep_a: { path: "../dep_a" },
        dep_b: { path: "../dep_b" },
    },
}
EOF
cat > "$MP2/app/src/main.tnc" << 'EOF'
import dep_a;
proc main(): i32 { return dep_a.try_steal_b(); }
EOF
check_proj_fail "dep_a cannot call dep_b pkg proc (distinct PackageId)" "$MP2/app" "package-private"

# 3.15 Dep A CAN call Dep B's `pub proc`
cat > "$MP2/dep_a/src/mod.tnc" << 'EOF'
import dep_b;
pub proc call_b_pub(): i32 { return dep_b.b_pub() + 1; }
EOF
cat > "$MP2/app/src/main.tnc" << 'EOF'
import std.io;
import dep_a;
proc main(): i32 {
    if dep_a.call_b_pub() == 8 { io.println("dep_a_calls_b_pub_ok"); }
    return 0;
}
EOF
run_proj_ok "dep_a calls dep_b pub proc cleanly" "$MP2/app" "dep_a_calls_b_pub_ok"

# 3.16 Workspace members have distinct PackageIds: app cannot call core's `pkg proc`
mk_dir
WS="$D"
mkdir -p "$WS/crates/core/src" "$WS/crates/app/src"
cat > "$WS/tinoc.tncc" << 'EOF'
{
    package: { name: "ws_iso", kind: "workspace" },
    workspace: { members: ["crates/core", "crates/app"] },
}
EOF
cat > "$WS/crates/core/tinoc.tncc" << 'EOF'
{ package: { name: "core", version: "0.1.0", kind: "lib" } }
EOF
cat > "$WS/crates/core/src/mod.tnc" << 'EOF'
pkg proc core_internal(): i32 { return 9; }
pub proc core_pub(): i32 { return core_internal(); }
EOF
cat > "$WS/crates/app/tinoc.tncc" << 'EOF'
{
    package: { name: "app", version: "0.1.0", kind: "bin" },
    deps: { core: { workspace: true } },
}
EOF
cat > "$WS/crates/app/src/main.tnc" << 'EOF'
import core;
proc main(): i32 { return core.core_internal(); }
EOF
check_proj_fail "workspace app cannot call core pkg proc" "$WS/crates/app" "package-private"

# 3.17 Workspace app CAN call core's `pub proc`
cat > "$WS/crates/app/src/main.tnc" << 'EOF'
import std.io;
import core;
proc main(): i32 {
    if core.core_pub() == 9 { io.println("ws_pub_ok"); }
    return 0;
}
EOF
run_proj_ok "workspace app calls core pub proc" "$WS/crates/app" "ws_pub_ok"

# 3.18 User cannot access private symbol in `std`
mk_dir
cat > "$D/main.tnc" << 'EOF'
import std.math;
proc main(): i32 {
    let x: f64 = math.c_sqrt(4.0);
    return @cast(i32, x);
}
EOF
check_tnc_fail "user cannot access private symbol in std.math" "$D/main.tnc" "private"

# ===========================================================================
# CATEGORY 4: `import pkg;` / `import pkg.foo.bar;` Relative to Own `pkg_root`
# ===========================================================================
begin_cat "4. import pkg & import pkg.foo.bar (pkg_root)"

mk_dir
PK="$D"
mkdir -p "$PK/src/a/b/c"
cat > "$PK/tinoc.tncc" << 'EOF'
{ package: { name: "pk_demo", version: "0.1.0", kind: "bin" } }
EOF
cat > "$PK/src/mod.tnc" << 'EOF'
pub const ROOT_TAG: i32 = 900;
pub proc root_fn(): i32 { return ROOT_TAG; }
EOF
cat > "$PK/src/util.tnc" << 'EOF'
pub const UTIL_K: i32 = 12;
pub proc util_double(x: i32): i32 { return x * 2; }
proc util_priv(): i32 { return 99; }
EOF
cat > "$PK/src/a/b/leaf.tnc" << 'EOF'
pub const LEAF_V: i32 = 40;
pub proc leaf_add(x: i32, y: i32): i32 { return x + y; }
EOF
cat > "$PK/src/a/b/c/deep.tnc" << 'EOF'
import pkg.util;
import pkg;
pub proc deep_calc(): i32 {
    return util.util_double(util.UTIL_K) + pkg.root_fn();
}
EOF
cat > "$PK/src/reexp_pkg.tnc" << 'EOF'
pub import pkg.util : util_double;
EOF

# 4.1 `import pkg.util;` from src/main.tnc
cat > "$PK/src/main.tnc" << 'EOF'
import std.io;
import pkg.util;
proc main(): i32 {
    if util.util_double(5) == 10 { io.println("pkg_util_ok"); }
    return 0;
}
EOF
run_proj_ok "import pkg.util from src/main.tnc" "$PK" "pkg_util_ok"

# 4.2 `import pkg.util;` and `import pkg;` from deep nested src/a/b/c/deep.tnc
cat > "$PK/src/main.tnc" << 'EOF'
import std.io;
import pkg.a.b.c.deep;
proc main(): i32 {
    if deep.deep_calc() == 924 { io.println("pkg_deep_ok"); }
    return 0;
}
EOF
run_proj_ok "import pkg & pkg.util from deep nested module" "$PK" "pkg_deep_ok"

# 4.3 `import pkg.a.b.leaf;` from src/main.tnc
cat > "$PK/src/main.tnc" << 'EOF'
import std.io;
import pkg.a.b.leaf;
proc main(): i32 {
    if leaf.leaf_add(leaf.LEAF_V, 2) == 42 { io.println("pkg_leaf_ok"); }
    return 0;
}
EOF
run_proj_ok "import pkg.a.b.leaf from root" "$PK" "pkg_leaf_ok"

# 4.4 `import pkg.a.b.leaf as lf;` aliased
cat > "$PK/src/main.tnc" << 'EOF'
import std.io;
import pkg.a.b.leaf as lf;
proc main(): i32 {
    if lf.LEAF_V == 40 { io.println("pkg_alias_ok"); }
    return 0;
}
EOF
run_proj_ok "import pkg.a.b.leaf as lf" "$PK" "pkg_alias_ok"

# 4.5 `import pkg.a.b.leaf : LEAF_V, leaf_add;` selective
cat > "$PK/src/main.tnc" << 'EOF'
import std.io;
import pkg.a.b.leaf : LEAF_V, leaf_add;
proc main(): i32 {
    if leaf_add(LEAF_V, 5) == 45 { io.println("pkg_sel_ok"); }
    return 0;
}
EOF
run_proj_ok "selective import pkg.a.b.leaf : ..." "$PK" "pkg_sel_ok"

# 4.6 `import pkg.a.b.leaf.*;` glob
cat > "$PK/src/main.tnc" << 'EOF'
import std.io;
import pkg.a.b.leaf.*;
proc main(): i32 {
    if leaf_add(LEAF_V, 1) == 41 { io.println("pkg_glob_ok"); }
    return 0;
}
EOF
run_proj_ok "glob import pkg.a.b.leaf.*" "$PK" "pkg_glob_ok"

# 4.7 `import pkg.a.b.leaf : self, LEAF_V;` with : self
cat > "$PK/src/main.tnc" << 'EOF'
import std.io;
import pkg.a.b.leaf : self, LEAF_V;
proc main(): i32 {
    if leaf.leaf_add(LEAF_V, 3) == 43 { io.println("pkg_self_ok"); }
    return 0;
}
EOF
run_proj_ok "import pkg.a.b.leaf : self, LEAF_V" "$PK" "pkg_self_ok"

# 4.8 `import pkg;` directly from src/main.tnc
cat > "$PK/src/main.tnc" << 'EOF'
import std.io;
import pkg;
proc main(): i32 {
    if pkg.root_fn() == 900 { io.println("pkg_root_ok"); }
    return 0;
}
EOF
run_proj_ok "import pkg directly accessing src/mod.tnc" "$PK" "pkg_root_ok"

# 4.9 Grouped `import pkg { util; a.b.leaf; };`
cat > "$PK/src/main.tnc" << 'EOF'
import std.io;
import pkg {
    util;
    a.b.leaf;
};
proc main(): i32 {
    if util.UTIL_K + leaf.LEAF_V == 52 { io.println("pkg_group_ok"); }
    return 0;
}
EOF
run_proj_ok "grouped import pkg { util; a.b.leaf; }" "$PK" "pkg_group_ok"

# 4.10 Re-export via `pub import pkg.util : util_double;`
cat > "$PK/src/main.tnc" << 'EOF'
import std.io;
import pkg.reexp_pkg;
proc main(): i32 {
    if reexp_pkg.util_double(9) == 18 { io.println("pkg_reexp_ok"); }
    return 0;
}
EOF
run_proj_ok "pub import pkg.util re-export" "$PK" "pkg_reexp_ok"

# 4.11-4.14 Multi-package `import pkg.internal;` isolation (User + Dep A + Dep B)
mk_dir
MPI="$D"
mkdir -p "$MPI/dep_a/src/sub" "$MPI/dep_b/src" "$MPI/app/src"
cat > "$MPI/dep_a/tinoc.tncc" << 'EOF'
{ package: { name: "dep_a", version: "0.1.0", kind: "lib" } }
EOF
cat > "$MPI/dep_a/src/internal.tnc" << 'EOF'
pkg proc id(): i32 { return 100; }
EOF
cat > "$MPI/dep_a/src/sub/nested.tnc" << 'EOF'
import pkg.internal;
pkg proc nested_id(): i32 { return internal.id() + 1; }
EOF
cat > "$MPI/dep_a/src/mod.tnc" << 'EOF'
import pkg.internal;
import pkg.sub.nested;
pub proc get_a(): i32 { return internal.id(); }
pub proc get_a_nested(): i32 { return nested.nested_id(); }
EOF

cat > "$MPI/dep_b/tinoc.tncc" << 'EOF'
{ package: { name: "dep_b", version: "0.1.0", kind: "lib" } }
EOF
cat > "$MPI/dep_b/src/internal.tnc" << 'EOF'
pkg proc id(): i32 { return 200; }
EOF
cat > "$MPI/dep_b/src/mod.tnc" << 'EOF'
import pkg.internal;
pub proc get_b(): i32 { return internal.id(); }
EOF

cat > "$MPI/app/tinoc.tncc" << 'EOF'
{
    package: { name: "app", version: "0.1.0", kind: "bin" },
    deps: {
        dep_a: { path: "../dep_a" },
        dep_b: { path: "../dep_b" },
    },
}
EOF
cat > "$MPI/app/src/internal.tnc" << 'EOF'
pkg proc id(): i32 { return 300; }
EOF
cat > "$MPI/app/src/main.tnc" << 'EOF'
import std.io;
import pkg.internal;
import dep_a;
import dep_b;
proc main(): i32 {
    if dep_a.get_a() == 100 { io.println("dep_a_pkgroot_ok"); }
    if dep_b.get_b() == 200 { io.println("dep_b_pkgroot_ok"); }
    if internal.id() == 300 and dep_a.get_a() + dep_b.get_b() + internal.id() == 600 {
        io.println("all_three_pkgroot_ok");
    }
    if dep_a.get_a_nested() == 101 { io.println("dep_a_nested_pkgroot_ok"); }
    return 0;
}
EOF
if (cd "$MPI/app" && "$TINOC" run --no-cache --cc "$CC" > "$MPI/app/_run.log" 2>&1); then
    for tok in dep_a_pkgroot_ok dep_b_pkgroot_ok all_three_pkgroot_ok dep_a_nested_pkgroot_ok; do
        if grep -Fq "$tok" "$MPI/app/_run.log"; then
            pass_case "multi-package pkg_root ($tok)"
        else
            fail_case "multi-package pkg_root ($tok)" "missing '$tok'" "$MPI/app/_run.log"
        fi
    done
else
    for tok in dep_a_pkgroot_ok dep_b_pkgroot_ok all_three_pkgroot_ok dep_a_nested_pkgroot_ok; do
        fail_case "multi-package pkg_root ($tok)" "run failed" "$MPI/app/_run.log"
    done
fi

# 4.15 Backwards-compatible fallback: literal local `pkg/` directory
mk_dir
mkdir -p "$D/pkg"
cat > "$D/pkg/foo.tnc" << 'EOF'
pub proc lit_pkg_fn(): i32 { return 777; }
EOF
cat > "$D/main.tnc" << 'EOF'
import std.io;
import pkg.foo;
proc main(): i32 {
    if foo.lit_pkg_fn() == 777 { io.println("lit_pkg_dir_ok"); }
    return 0;
}
EOF
run_tnc_ok "literal local pkg/ folder fallback" "$D/main.tnc" "lit_pkg_dir_ok"

# 4.16 Negative: `import pkg.nonexistent;`
cat > "$PK/src/main.tnc" << 'EOF'
import pkg.nonexistent;
proc main(): i32 { return 0; }
EOF
check_proj_fail "import pkg.nonexistent fails" "$PK" "nonexistent"

# 4.17 Negative: `import pkg.util;` accessing private proc
cat > "$PK/src/main.tnc" << 'EOF'
import pkg.util;
proc main(): i32 { return util.util_priv(); }
EOF
check_proj_fail "import pkg.util private proc rejected" "$PK" "private"

# 4.18 C11 -Wall -Wextra clean on multi-package pkg_root build
check_proj_c11_clean "multi-package pkg_root C11 -Wall -Wextra clean" "$MPI/app"

# ===========================================================================
# CATEGORY 5: Relative Grouped Imports (`import . { ... }` and `import .. { ... }`)
# ===========================================================================
begin_cat "5. Relative Grouped Imports (. { } & .. { })"

mk_dir
RG="$D"
mkdir -p "$RG/sub/deep" "$RG/sibling"
cat > "$RG/a.tnc" << 'EOF'
pub const A_VAL: i32 = 10;
pub proc a_fn(): i32 { return 1; }
EOF
cat > "$RG/b.tnc" << 'EOF'
pub const B_VAL: i32 = 20;
pub proc b_fn(): i32 { return 2; }
EOF
cat > "$RG/c.tnc" << 'EOF'
pub const C_SYM: i32 = 30;
pub proc c_fn(): i32 { return 3; }
EOF
cat > "$RG/d.tnc" << 'EOF'
pub const D_GLOB: i32 = 40;
pub proc d_fn(): i32 { return 4; }
EOF
cat > "$RG/sub/x.tnc" << 'EOF'
pub proc x_fn(): i32 { return 50; }
EOF
cat > "$RG/sub/y.tnc" << 'EOF'
pub proc y_fn(): i32 { return 60; }
EOF
cat > "$RG/sibling/s1.tnc" << 'EOF'
pub proc s1_fn(): i32 { return 70; }
EOF
cat > "$RG/sibling/s2.tnc" << 'EOF'
pub proc s2_fn(): i32 { return 80; }
EOF

# 5.1 Basic `import . { a; b; };`
cat > "$RG/t1.tnc" << 'EOF'
import std.io;
import . { a; b; };
proc main(): i32 {
    if a.A_VAL + b.B_VAL == 30 { io.println("rg_basic_ok"); }
    return 0;
}
EOF
run_tnc_ok "import . { a; b; } basic" "$RG/t1.tnc" "rg_basic_ok"

# 5.2 Aliased `import . { a as aa; b as bb; };`
cat > "$RG/t2.tnc" << 'EOF'
import std.io;
import . { a as aa; b as bb; };
proc main(): i32 {
    if aa.a_fn() + bb.b_fn() == 3 { io.println("rg_alias_ok"); }
    return 0;
}
EOF
run_tnc_ok "import . { a as aa; b as bb; }" "$RG/t2.tnc" "rg_alias_ok"

# 5.3 Selective with aliases inside `import . { ... }`
cat > "$RG/t3.tnc" << 'EOF'
import std.io;
import . {
    a : A_VAL, a_fn;
    b : B_VAL as BV;
};
proc main(): i32 {
    if A_VAL + a_fn() + BV == 31 { io.println("rg_sel_ok"); }
    return 0;
}
EOF
run_tnc_ok "import . { a : ...; b : ... as ...; }" "$RG/t3.tnc" "rg_sel_ok"

# 5.4 Globs inside `import . { a.*; b.*; };`
cat > "$RG/t4.tnc" << 'EOF'
import std.io;
import . { a.*; b.*; };
proc main(): i32 {
    if A_VAL + B_VAL == 30 { io.println("rg_glob_ok"); }
    return 0;
}
EOF
run_tnc_ok "import . { a.*; b.*; }" "$RG/t4.tnc" "rg_glob_ok"

# 5.5 `: self` inside `import . { a : self, A_VAL; };`
cat > "$RG/t5.tnc" << 'EOF'
import std.io;
import . { a : self, A_VAL; };
proc main(): i32 {
    if a.a_fn() + A_VAL == 11 { io.println("rg_self_ok"); }
    return 0;
}
EOF
run_tnc_ok "import . { a : self, A_VAL; }" "$RG/t5.tnc" "rg_self_ok"

# 5.6 `: self as alias` inside `import . { a : self as a_ns, A_VAL; };`
cat > "$RG/t6.tnc" << 'EOF'
import std.io;
import . { a : self as a_ns, A_VAL; };
proc main(): i32 {
    if a_ns.a_fn() + A_VAL == 11 { io.println("rg_self_alias_ok"); }
    return 0;
}
EOF
run_tnc_ok "import . { a : self as a_ns, A_VAL; }" "$RG/t6.tnc" "rg_self_alias_ok"

# 5.7 Mixed forms in one block: `import . { a; b as bb; c : C_SYM; d.*; };`
cat > "$RG/t7.tnc" << 'EOF'
import std.io;
import . {
    a;
    b as bb;
    c : C_SYM;
    d.*;
};
proc main(): i32 {
    if a.A_VAL + bb.B_VAL + C_SYM + D_GLOB == 100 { io.println("rg_mixed_ok"); }
    return 0;
}
EOF
run_tnc_ok "import . { a; b as bb; c : C_SYM; d.*; }" "$RG/t7.tnc" "rg_mixed_ok"

# 5.8 Nested dotted paths inside `import . { sub.x; sub.y as sy; };`
cat > "$RG/t8.tnc" << 'EOF'
import std.io;
import . {
    sub.x;
    sub.y as sy;
};
proc main(): i32 {
    if x.x_fn() + sy.y_fn() == 110 { io.println("rg_dotted_ok"); }
    return 0;
}
EOF
run_tnc_ok "import . { sub.x; sub.y as sy; }" "$RG/t8.tnc" "rg_dotted_ok"

# 5.9 Without trailing semicolon after `}`
cat > "$RG/t9.tnc" << 'EOF'
import std.io;
import . { a; b; }
proc main(): i32 {
    if a.A_VAL + b.B_VAL == 30 { io.println("rg_nosemi_ok"); }
    return 0;
}
EOF
run_tnc_ok "import . { a; b; } without trailing semicolon" "$RG/t9.tnc" "rg_nosemi_ok"

# 5.10 Parent `import .. { a; b; };` from child subdir
cat > "$RG/sub/t10.tnc" << 'EOF'
import std.io;
import .. { a; b; };
proc main(): i32 {
    if a.A_VAL + b.B_VAL == 30 { io.println("rg_parent_basic_ok"); }
    return 0;
}
EOF
run_tnc_ok "import .. { a; b; } from child dir" "$RG/sub/t10.tnc" "rg_parent_basic_ok"

# 5.11 Mixed `import .. { a as pa; b : B_VAL; c.*; };` from child subdir
cat > "$RG/sub/t11.tnc" << 'EOF'
import std.io;
import .. {
    a as pa;
    b : B_VAL;
    c.*;
};
proc main(): i32 {
    if pa.A_VAL + B_VAL + C_SYM == 60 { io.println("rg_parent_mixed_ok"); }
    return 0;
}
EOF
run_tnc_ok "import .. { a as pa; b : B_VAL; c.*; }" "$RG/sub/t11.tnc" "rg_parent_mixed_ok"

# 5.12 Grandparent `import .. . { a; b; };` (rel_depth 3) from grandchild dir
cat > "$RG/sub/deep/t12.tnc" << 'EOF'
import std.io;
import .. . { a; b; };
proc main(): i32 {
    if a.A_VAL + b.B_VAL == 30 { io.println("rg_grandparent_ok"); }
    return 0;
}
EOF
run_tnc_ok "import .. . { a; b; } from grandchild dir" "$RG/sub/deep/t12.tnc" "rg_grandparent_ok"

# 5.13 `pub import . { a; b : B_VAL; };` re-export
cat > "$RG/reexp_grp.tnc" << 'EOF'
pub import . {
    a;
    b : B_VAL;
};
EOF
cat > "$RG/t13.tnc" << 'EOF'
import std.io;
import .reexp_grp;
proc main(): i32 {
    if reexp_grp.a.A_VAL + reexp_grp.B_VAL == 30 { io.println("rg_pub_reexp_ok"); }
    return 0;
}
EOF
run_tnc_ok "pub import . { a; b : B_VAL; } re-export" "$RG/t13.tnc" "rg_pub_reexp_ok"

# 5.14 `pkg import . { a; b; };` same-package re-export
cat > "$RG/pkg_reexp_grp.tnc" << 'EOF'
pkg import . { a; b; };
EOF
cat > "$RG/t14.tnc" << 'EOF'
import std.io;
import .pkg_reexp_grp;
proc main(): i32 {
    if pkg_reexp_grp.a.A_VAL + pkg_reexp_grp.b.B_VAL == 30 { io.println("rg_pkg_reexp_ok"); }
    return 0;
}
EOF
run_tnc_ok "pkg import . { a; b; } same-package re-export" "$RG/t14.tnc" "rg_pkg_reexp_ok"

# 5.15 Relative prefix + grouped block `import .sub { x; y as yy; };`
cat > "$RG/t15.tnc" << 'EOF'
import std.io;
import .sub { x; y as yy; };
proc main(): i32 {
    if x.x_fn() + yy.y_fn() == 110 { io.println("rg_sub_prefix_ok"); }
    return 0;
}
EOF
run_tnc_ok "import .sub { x; y as yy; }" "$RG/t15.tnc" "rg_sub_prefix_ok"

# 5.16 Parent-relative prefix + grouped block `import ..sibling { s1; s2 : s2_fn; };`
cat > "$RG/sub/t16.tnc" << 'EOF'
import std.io;
import ..sibling { s1; s2 : s2_fn; };
proc main(): i32 {
    if s1.s1_fn() + s2_fn() == 150 { io.println("rg_parent_prefix_ok"); }
    return 0;
}
EOF
run_tnc_ok "import ..sibling { s1; s2 : s2_fn; }" "$RG/sub/t16.tnc" "rg_parent_prefix_ok"

# 5.17 Negative: unclosed `import . { a; b;` -> parse error
cat > "$RG/t17_bad.tnc" << 'EOF'
import . { a; b;
EOF
check_tnc_fail "unclosed import . { fails parse" "$RG/t17_bad.tnc" "expected '}'"

# 5.18 Negative: missing module in `import . { no_such_mod; };`
cat > "$RG/t18_bad.tnc" << 'EOF'
import . { no_such_mod; };
proc main(): i32 { return 0; }
EOF
check_tnc_fail "missing module in import . { } fails" "$RG/t18_bad.tnc" "no_such_mod"

# ===========================================================================
# CATEGORY 6: `: self` and `: self as alias` in Selective Imports
# ===========================================================================
begin_cat "6. : self & : self as alias in Selective Imports"

mk_dir
SF="$D"
mkdir -p "$SF/a/b"
cat > "$SF/sub.tnc" << 'EOF'
pub const BAR: i32 = 15;
pub struct Foo { pub v: i32; }
pub proc helper(): i32 { return 25; }
EOF
cat > "$SF/other.tnc" << 'EOF'
pub proc other_fn(): i32 { return 99; }
EOF
cat > "$SF/a/b/c.tnc" << 'EOF'
pub const VAL: i32 = 88;
pub proc get(): i32 { return VAL; }
EOF

# 6.1 `import std.io : self, STDOUT_FD;`
cat > "$SF/t1.tnc" << 'EOF'
import std.io : self, STDOUT_FD;
proc main(): i32 {
    if io.STDOUT_FD == 1 and STDOUT_FD == 1 {
        io.println("self_std_ok");
    }
    return 0;
}
EOF
run_tnc_ok "import std.io : self, STDOUT_FD" "$SF/t1.tnc" "self_std_ok"

# 6.2 `import std.io : self as myio, STDOUT_FD;`
cat > "$SF/t2.tnc" << 'EOF'
import std.io : self as myio, STDOUT_FD;
proc main(): i32 {
    if myio.STDOUT_FD == 1 and STDOUT_FD == 1 {
        myio.println("self_std_alias_ok");
    }
    return 0;
}
EOF
run_tnc_ok "import std.io : self as myio, STDOUT_FD" "$SF/t2.tnc" "self_std_alias_ok"

# 6.3 `import .sub : self, helper;`
cat > "$SF/t3.tnc" << 'EOF'
import std.io;
import .sub : self, helper;
proc main(): i32 {
    if sub.helper() + helper() == 50 { io.println("self_local_ok"); }
    return 0;
}
EOF
run_tnc_ok "import .sub : self, helper" "$SF/t3.tnc" "self_local_ok"

# 6.4 `import .sub : self as s, helper as h;`
cat > "$SF/t4.tnc" << 'EOF'
import std.io;
import .sub : self as s, helper as h;
proc main(): i32 {
    if s.helper() + h() == 50 { io.println("self_both_alias_ok"); }
    return 0;
}
EOF
run_tnc_ok "import .sub : self as s, helper as h" "$SF/t4.tnc" "self_both_alias_ok"

# 6.5 Sole `import .sub : self;`
cat > "$SF/t5.tnc" << 'EOF'
import std.io;
import .sub : self;
proc main(): i32 {
    if sub.BAR == 15 { io.println("self_sole_ok"); }
    return 0;
}
EOF
run_tnc_ok "sole import .sub : self" "$SF/t5.tnc" "self_sole_ok"

# 6.6 Sole `import .sub : self as s;`
cat > "$SF/t6.tnc" << 'EOF'
import std.io;
import .sub : self as s;
proc main(): i32 {
    if s.BAR == 15 { io.println("self_sole_alias_ok"); }
    return 0;
}
EOF
run_tnc_ok "sole import .sub : self as s" "$SF/t6.tnc" "self_sole_alias_ok"

# 6.7 `self` not first in list: `import .sub : helper, self, BAR;`
cat > "$SF/t7.tnc" << 'EOF'
import std.io;
import .sub : helper, self, BAR;
proc main(): i32 {
    if sub.BAR + BAR + helper() == 55 { io.println("self_mid_ok"); }
    return 0;
}
EOF
run_tnc_ok "import .sub : helper, self, BAR" "$SF/t7.tnc" "self_mid_ok"

# 6.8 `self` with struct type, const, and proc
cat > "$SF/t8.tnc" << 'EOF'
import std.io;
import .sub : self, Foo, BAR;
proc main(): i32 {
    let f1: Foo = Foo { .v = BAR };
    let f2: sub.Foo = sub.Foo { .v = sub.helper() };
    if f1.v + f2.v == 40 { io.println("self_struct_ok"); }
    return 0;
}
EOF
run_tnc_ok "import .sub : self, Foo, BAR (struct+const+proc)" "$SF/t8.tnc" "self_struct_ok"

# 6.9 `pub import .sub : self, Foo;` re-exports both namespace and symbol
cat > "$SF/mid_pub.tnc" << 'EOF'
pub import .sub : self, Foo;
EOF
cat > "$SF/t9.tnc" << 'EOF'
import std.io;
import .mid_pub;
proc main(): i32 {
    let f1: mid_pub.Foo = mid_pub.Foo { .v = 1 };
    let f2: mid_pub.sub.Foo = mid_pub.sub.Foo { .v = mid_pub.sub.helper() };
    if f1.v + f2.v == 26 { io.println("self_pub_reexp_ok"); }
    return 0;
}
EOF
run_tnc_ok "pub import .sub : self, Foo re-exports both" "$SF/t9.tnc" "self_pub_reexp_ok"

# 6.10 `pub import .sub : self as sub_alias, Foo;`
cat > "$SF/mid_pub_alias.tnc" << 'EOF'
pub import .sub : self as sub_alias, Foo;
EOF
cat > "$SF/t10.tnc" << 'EOF'
import std.io;
import .mid_pub_alias;
proc main(): i32 {
    let f: mid_pub_alias.Foo = mid_pub_alias.Foo { .v = mid_pub_alias.sub_alias.BAR };
    if f.v == 15 { io.println("self_pub_alias_ok"); }
    return 0;
}
EOF
run_tnc_ok "pub import .sub : self as sub_alias, Foo" "$SF/t10.tnc" "self_pub_alias_ok"

# 6.11 Deep dotted path `import .a.b.c : self, VAL;` uses last segment `c`
cat > "$SF/t11.tnc" << 'EOF'
import std.io;
import .a.b.c : self, VAL;
proc main(): i32 {
    if c.get() == VAL and VAL == 88 { io.println("self_deep_ok"); }
    return 0;
}
EOF
run_tnc_ok "import .a.b.c : self, VAL binds namespace c" "$SF/t11.tnc" "self_deep_ok"

# 6.12 Deep dotted path `import .a.b.c : self as deep_c, VAL;`
cat > "$SF/t12.tnc" << 'EOF'
import std.io;
import .a.b.c : self as deep_c, VAL;
proc main(): i32 {
    if deep_c.get() == VAL { io.println("self_deep_alias_ok"); }
    return 0;
}
EOF
run_tnc_ok "import .a.b.c : self as deep_c, VAL" "$SF/t12.tnc" "self_deep_alias_ok"

# 6.13 Idempotent `import .sub : self, self;`
cat > "$SF/t13.tnc" << 'EOF'
import std.io;
import .sub : self, self;
proc main(): i32 {
    if sub.BAR == 15 { io.println("self_idemp_ok"); }
    return 0;
}
EOF
run_tnc_ok "idempotent import .sub : self, self" "$SF/t13.tnc" "self_idemp_ok"

# 6.14 Negative: two `: self as ns` to different modules collide
cat > "$SF/t14_bad.tnc" << 'EOF'
import .sub : self as ns;
import .other : self as ns;
proc main(): i32 { return 0; }
EOF
check_tnc_fail "two : self as ns to different modules collide" "$SF/t14_bad.tnc" "conflicting import for module namespace 'ns'"

# 6.15 Negative: `: self as dup` collides with `import .other as dup;`
cat > "$SF/t15_bad.tnc" << 'EOF'
import .sub : self as dup;
import .other as dup;
proc main(): i32 { return 0; }
EOF
check_tnc_fail ": self as dup collides with import .other as dup" "$SF/t15_bad.tnc" "conflicting import for module namespace 'dup'"

# 6.16 Negative: `: self, nonexistent` fails on missing symbol
cat > "$SF/t16_bad.tnc" << 'EOF'
import .sub : self, nonexistent;
proc main(): i32 { return 0; }
EOF
check_tnc_fail "import .sub : self, nonexistent fails" "$SF/t16_bad.tnc" "nonexistent"

# ===========================================================================
# CATEGORY 7: Multi-Level Chained Re-Exports & Private Submodule Diagnostics
# ===========================================================================
begin_cat "7. Chained Re-Exports & Private Submodule Diags"

mk_dir
CH="$D"
cat > "$CH/m4.tnc" << 'EOF'
pub const MAGIC: i32 = 444;
pub struct Point {
    pub x: i32;
    pub y: i32;
}
pub proc (self: Point) sum(): i32 { return self.x + self.y; }
pub enum Color { Red, Green, Blue }
pub struct Box($T) { pub item: $T; }
pub proc val(): i32 { return 42; }
EOF
cat > "$CH/m3.tnc" << 'EOF'
pub import .m4;
pub import .m4 : val as m4_val;
EOF
cat > "$CH/m2.tnc" << 'EOF'
pub import .m3;
pub import .m3 : m4_val;
EOF
cat > "$CH/m1.tnc" << 'EOF'
pub import .m2;
pub import .m2 : m4_val;
EOF

# 7.1 2-level chained namespace re-export
cat > "$CH/t1.tnc" << 'EOF'
import std.io;
import .m3;
proc main(): i32 {
    if m3.m4.val() == 42 { io.println("chain_2_ok"); }
    return 0;
}
EOF
run_tnc_ok "2-level chained namespace re-export" "$CH/t1.tnc" "chain_2_ok"

# 7.2 3-level chained namespace re-export
cat > "$CH/t2.tnc" << 'EOF'
import std.io;
import .m2;
proc main(): i32 {
    if m2.m3.m4.val() == 42 { io.println("chain_3_ok"); }
    return 0;
}
EOF
run_tnc_ok "3-level chained namespace re-export" "$CH/t2.tnc" "chain_3_ok"

# 7.3 4-level chained namespace re-export
cat > "$CH/t3.tnc" << 'EOF'
import std.io;
import .m1;
proc main(): i32 {
    if m1.m2.m3.m4.val() == 42 { io.println("chain_4_ok"); }
    return 0;
}
EOF
run_tnc_ok "4-level chained namespace re-export" "$CH/t3.tnc" "chain_4_ok"

# 7.4 4-level chained selective re-export
cat > "$CH/t4.tnc" << 'EOF'
import std.io;
import .m1;
proc main(): i32 {
    if m1.m4_val() == 42 { io.println("chain_sel_4_ok"); }
    return 0;
}
EOF
run_tnc_ok "4-level chained selective re-export" "$CH/t4.tnc" "chain_sel_4_ok"

# 7.5 3-level chained glob re-export
cat > "$CH/g3.tnc" << 'EOF'
pub import .m4.*;
EOF
cat > "$CH/g2.tnc" << 'EOF'
pub import .g3.*;
EOF
cat > "$CH/g1.tnc" << 'EOF'
pub import .g2.*;
EOF
cat > "$CH/t5.tnc" << 'EOF'
import std.io;
import .g1;
proc main(): i32 {
    if g1.val() == 42 and g1.MAGIC == 444 { io.println("chain_glob_ok"); }
    return 0;
}
EOF
run_tnc_ok "3-level chained glob re-export" "$CH/t5.tnc" "chain_glob_ok"

# 7.6 3-level chained aliased namespace re-export
cat > "$CH/a3.tnc" << 'EOF'
pub import .m4 as four;
EOF
cat > "$CH/a2.tnc" << 'EOF'
pub import .a3 as three;
EOF
cat > "$CH/a1.tnc" << 'EOF'
pub import .a2 as two;
EOF
cat > "$CH/t6.tnc" << 'EOF'
import std.io;
import .a1;
proc main(): i32 {
    if a1.two.three.four.val() == 42 { io.println("chain_alias_ok"); }
    return 0;
}
EOF
run_tnc_ok "3-level chained aliased namespace re-export" "$CH/t6.tnc" "chain_alias_ok"

# 7.7 4-level chained struct type & method access
cat > "$CH/t7.tnc" << 'EOF'
import std.io;
import .m1;
proc main(): i32 {
    let p: m1.m2.m3.m4.Point = m1.m2.m3.m4.Point { .x = 10, .y = 32 };
    if p.sum() == 42 { io.println("chain_struct_ok"); }
    return 0;
}
EOF
run_tnc_ok "4-level chained struct type & method" "$CH/t7.tnc" "chain_struct_ok"

# 7.8 4-level chained enum & variant access
cat > "$CH/t8.tnc" << 'EOF'
import std.io;
import .m1;
proc main(): i32 {
    let c: m1.m2.m3.m4.Color = m1.m2.m3.m4.Color.Green;
    if c == m1.m2.m3.m4.Color.Green { io.println("chain_enum_ok"); }
    return 0;
}
EOF
run_tnc_ok "4-level chained enum & variant" "$CH/t8.tnc" "chain_enum_ok"

# 7.9 4-level chained const access
cat > "$CH/t9.tnc" << 'EOF'
import std.io;
import .m1;
proc main(): i32 {
    if m1.m2.m3.m4.MAGIC == 444 { io.println("chain_const_ok"); }
    return 0;
}
EOF
run_tnc_ok "4-level chained const access" "$CH/t9.tnc" "chain_const_ok"

# 7.10 4-level chained generic type access
cat > "$CH/t10.tnc" << 'EOF'
import std.io;
import .m1;
proc main(): i32 {
    let b: m1.m2.m3.m4.Box(i32) = m1.m2.m3.m4.Box(i32) { .item = 77 };
    if b.item == 77 { io.println("chain_gen_ok"); }
    return 0;
}
EOF
run_tnc_ok "4-level chained generic struct access" "$CH/t10.tnc" "chain_gen_ok"

# Private submodule chains
cat > "$CH/p1.tnc" << 'EOF'
import .m4;
pub proc ok(): i32 { return m4.val(); }
EOF
cat > "$CH/p2_mid.tnc" << 'EOF'
import .m4;
EOF
cat > "$CH/p2_top.tnc" << 'EOF'
pub import .p2_mid;
EOF
cat > "$CH/p3_low.tnc" << 'EOF'
import .m4;
EOF
cat > "$CH/p3_mid.tnc" << 'EOF'
pub import .p3_low;
EOF
cat > "$CH/p3_top.tnc" << 'EOF'
pub import .p3_mid;
EOF
cat > "$CH/p_self.tnc" << 'EOF'
import .m4 : self, val;
EOF
cat > "$CH/p_sel.tnc" << 'EOF'
import .m4 : val;
EOF
cat > "$CH/p_glob.tnc" << 'EOF'
import .m4.*;
EOF

# 7.11 Private submodule at level 1 -> exact diagnostic
cat > "$CH/t11_bad.tnc" << 'EOF'
import .p1;
proc main(): i32 { return p1.m4.val(); }
EOF
check_tnc_fail "private submodule level 1 diagnostic" "$CH/t11_bad.tnc" "submodule 'm4' in module" "is private"

# 7.12 Private submodule at level 2 -> exact diagnostic
cat > "$CH/t12_bad.tnc" << 'EOF'
import .p2_top;
proc main(): i32 { return p2_top.p2_mid.m4.val(); }
EOF
check_tnc_fail "private submodule level 2 diagnostic" "$CH/t12_bad.tnc" "submodule 'm4' in module" "is private"

# 7.13 Private submodule at level 3 -> exact diagnostic
cat > "$CH/t13_bad.tnc" << 'EOF'
import .p3_top;
proc main(): i32 { return p3_top.p3_mid.p3_low.m4.val(); }
EOF
check_tnc_fail "private submodule level 3 diagnostic" "$CH/t13_bad.tnc" "submodule 'm4' in module" "is private"

# 7.14 Private submodule via non-pub `: self` -> exact diagnostic
cat > "$CH/t14_bad.tnc" << 'EOF'
import .p_self;
proc main(): i32 { return p_self.m4.val(); }
EOF
check_tnc_fail "private submodule via non-pub : self diagnostic" "$CH/t14_bad.tnc" "submodule 'm4' in module" "is private"

# 7.15 Private selective import not re-exported
cat > "$CH/t15_bad.tnc" << 'EOF'
import .p_sel;
proc main(): i32 { return p_sel.val(); }
EOF
check_tnc_fail "private selective import not re-exported" "$CH/t15_bad.tnc" "val"

# 7.16 Private glob import not re-exported
cat > "$CH/t16_bad.tnc" << 'EOF'
import .p_glob;
proc main(): i32 { return p_glob.val(); }
EOF
check_tnc_fail "private glob import not re-exported" "$CH/t16_bad.tnc" "val"

# 7.17 Private submodule type access -> exact diagnostic
cat > "$CH/t17_bad.tnc" << 'EOF'
import .p1;
proc main(): i32 {
    let x: p1.m4.Point = p1.m4.Point { .x = 1, .y = 2 };
    return x.x;
}
EOF
check_tnc_fail "private submodule type access diagnostic" "$CH/t17_bad.tnc" "submodule 'm4' in module" "is private"

# 7.18 C11 -Wall -Wextra clean on 4-level chained re-export
check_c11_clean "4-level chained re-export C11 -Wall -Wextra clean" "$CH/t7.tnc"

# ===========================================================================
# CATEGORY 8: Hard Collision Diagnostics & Idempotency
# ===========================================================================
begin_cat "8. Hard Collision Diagnostics & Idempotency"

mk_dir
COL="$D"
mkdir -p "$COL/d1" "$COL/d2"
cat > "$COL/a.tnc" << 'EOF'
pub const C: i32 = 1;
pub struct T { pub x: i32; }
pub proc f(): i32 { return 10; }
pub proc f1(): i32 { return 11; }
EOF
cat > "$COL/b.tnc" << 'EOF'
pub const C: i32 = 2;
pub struct T { pub y: i32; }
pub proc f(): i32 { return 20; }
pub proc f2(): i32 { return 22; }
EOF
cat > "$COL/d1/sub.tnc" << 'EOF'
pub proc v(): i32 { return 1; }
EOF
cat > "$COL/d2/sub.tnc" << 'EOF'
pub proc v(): i32 { return 2; }
EOF
cat > "$COL/leaf.tnc" << 'EOF'
pub proc shared_fn(): i32 { return 55; }
EOF
cat > "$COL/m1.tnc" << 'EOF'
pub import .leaf : shared_fn;
EOF
cat > "$COL/m2.tnc" << 'EOF'
pub import .leaf : shared_fn;
EOF

# 8.1 Duplicate namespace alias to different modules
cat > "$COL/t1_bad.tnc" << 'EOF'
import .a as x;
import .b as x;
proc main(): i32 { return 0; }
EOF
check_tnc_fail "duplicate namespace alias to different modules" "$COL/t1_bad.tnc" "conflicting import for module namespace 'x'"

# 8.2 Implicit namespace collision (.d1.sub vs .d2.sub)
cat > "$COL/t2_bad.tnc" << 'EOF'
import .d1.sub;
import .d2.sub;
proc main(): i32 { return 0; }
EOF
check_tnc_fail "implicit namespace collision (.d1.sub vs .d2.sub)" "$COL/t2_bad.tnc" "conflicting import for module namespace 'sub'"

# 8.3 Conflicting selective proc imports
cat > "$COL/t3_bad.tnc" << 'EOF'
import .a : f;
import .b : f;
proc main(): i32 { return f(); }
EOF
check_tnc_fail "conflicting selective proc imports" "$COL/t3_bad.tnc" "conflicting import for procedure 'f'"

# 8.4 Conflicting selective type imports
cat > "$COL/t4_bad.tnc" << 'EOF'
import .a : T;
import .b : T;
proc main(): i32 { return 0; }
EOF
check_tnc_fail "conflicting selective type imports" "$COL/t4_bad.tnc" "conflicting import for type 'T'"

# 8.5 Conflicting selective const/global imports
cat > "$COL/t5_bad.tnc" << 'EOF'
import .a : C;
import .b : C;
proc main(): i32 { return C; }
EOF
check_tnc_fail "conflicting selective const imports" "$COL/t5_bad.tnc" "conflicting import for symbol 'C'"

# 8.6 Conflicting selective alias
cat > "$COL/t6_bad.tnc" << 'EOF'
import .a : f1 as dup_fn;
import .b : f2 as dup_fn;
proc main(): i32 { return dup_fn(); }
EOF
check_tnc_fail "conflicting selective aliases" "$COL/t6_bad.tnc" "conflicting import for procedure 'dup_fn'"

# 8.7 Local proc vs selective import collision
cat > "$COL/t7_bad.tnc" << 'EOF'
import .a : f;
proc f(): i32 { return 99; }
proc main(): i32 { return f(); }
EOF
check_tnc_fail "local proc vs selective import collision" "$COL/t7_bad.tnc" "f"

# 8.8 Local struct vs selective import collision
cat > "$COL/t8_bad.tnc" << 'EOF'
import .a : T;
struct T { z: i32; }
proc main(): i32 { return 0; }
EOF
check_tnc_fail "local struct vs selective import collision" "$COL/t8_bad.tnc" "T"

# 8.9 Local const vs selective import collision
cat > "$COL/t9_bad.tnc" << 'EOF'
import .a : C;
const C: i32 = 99;
proc main(): i32 { return C; }
EOF
check_tnc_fail "local const vs selective import collision" "$COL/t9_bad.tnc" "C"

# 8.10 Re-export namespace collision
cat > "$COL/t10_bad.tnc" << 'EOF'
pub import .a as x;
pub import .b as x;
proc main(): i32 { return 0; }
EOF
check_tnc_fail "re-export namespace collision" "$COL/t10_bad.tnc" "conflicting import for"

# 8.11 Re-export selective collision
cat > "$COL/t11_bad.tnc" << 'EOF'
pub import .a : f;
pub import .b : f;
proc main(): i32 { return 0; }
EOF
check_tnc_fail "re-export selective collision" "$COL/t11_bad.tnc" "conflicting import for"

# 8.12 Idempotent identical namespace re-import
cat > "$COL/t12.tnc" << 'EOF'
import std.io;
import .a;
import .a;
proc main(): i32 {
    if a.f() == 10 { io.println("idemp_ns_ok"); }
    return 0;
}
EOF
run_tnc_ok "idempotent identical namespace re-import" "$COL/t12.tnc" "idemp_ns_ok"

# 8.13 Idempotent identical aliased namespace re-import
cat > "$COL/t13.tnc" << 'EOF'
import std.io;
import .a as x;
import .a as x;
proc main(): i32 {
    if x.f() == 10 { io.println("idemp_alias_ok"); }
    return 0;
}
EOF
run_tnc_ok "idempotent identical aliased namespace re-import" "$COL/t13.tnc" "idemp_alias_ok"

# 8.14 Idempotent identical selective proc re-import
cat > "$COL/t14.tnc" << 'EOF'
import std.io;
import .a : f;
import .a : f;
proc main(): i32 {
    if f() == 10 { io.println("idemp_proc_ok"); }
    return 0;
}
EOF
run_tnc_ok "idempotent identical selective proc re-import" "$COL/t14.tnc" "idemp_proc_ok"

# 8.15 Idempotent identical selective type re-import
cat > "$COL/t15.tnc" << 'EOF'
import std.io;
import .a : T;
import .a : T;
proc main(): i32 {
    let t: T = T { .x = 5 };
    if t.x == 5 { io.println("idemp_type_ok"); }
    return 0;
}
EOF
run_tnc_ok "idempotent identical selective type re-import" "$COL/t15.tnc" "idemp_type_ok"

# 8.16 Idempotent identical selective const re-import
cat > "$COL/t16.tnc" << 'EOF'
import std.io;
import .a : C;
import .a : C;
proc main(): i32 {
    if C == 1 { io.println("idemp_const_ok"); }
    return 0;
}
EOF
run_tnc_ok "idempotent identical selective const re-import" "$COL/t16.tnc" "idemp_const_ok"

# 8.17 Idempotent identical glob re-import
cat > "$COL/t17.tnc" << 'EOF'
import std.io;
import .a.*;
import .a.*;
proc main(): i32 {
    if f() == 10 and C == 1 { io.println("idemp_glob_ok"); }
    return 0;
}
EOF
run_tnc_ok "idempotent identical glob re-import" "$COL/t17.tnc" "idemp_glob_ok"

# 8.18 Diamond selective import of same underlying re-exported symbol
cat > "$COL/t18.tnc" << 'EOF'
import std.io;
import .m1 : shared_fn;
import .m2 : shared_fn;
proc main(): i32 {
    if shared_fn() == 55 { io.println("idemp_diamond_sel_ok"); }
    return 0;
}
EOF
run_tnc_ok "diamond selective import of same symbol is idempotent" "$COL/t18.tnc" "idemp_diamond_sel_ok"

# ===========================================================================
# CATEGORY 9: Rust-Style Glob Ambiguity & Shadowing
# ===========================================================================
begin_cat "9. Rust-Style Glob Ambiguity & Shadowing"

mk_dir
GL="$D"
cat > "$GL/ga.tnc" << 'EOF'
pub const K: i32 = 100;
pub struct S { pub v: i32; }
pub proc f(): i32 { return 1; }
pub proc only_a(): i32 { return 11; }
EOF
cat > "$GL/gb.tnc" << 'EOF'
pub const K: i32 = 200;
pub struct S { pub v: i32; }
pub proc f(): i32 { return 2; }
pub proc only_b(): i32 { return 22; }
EOF
cat > "$GL/leaf.tnc" << 'EOF'
pub const LEAF_K: i32 = 77;
pub proc leaf_fn(): i32 { return 77; }
EOF
cat > "$GL/dm1.tnc" << 'EOF'
pub import .leaf.*;
EOF
cat > "$GL/dm2.tnc" << 'EOF'
pub import .leaf.*;
EOF

# 9.1 Two globs exporting `f`, `f` never referenced -> lazy, succeeds
cat > "$GL/t1.tnc" << 'EOF'
import std.io;
import .ga.*;
import .gb.*;
proc main(): i32 {
    if only_a() + only_b() == 33 { io.println("glob_lazy_ok"); }
    return 0;
}
EOF
run_tnc_ok "two globs with unused colliding symbols succeed lazily" "$GL/t1.tnc" "glob_lazy_ok"

# 9.2 Two globs exporting `f`, `f` IS called -> ambiguous error
cat > "$GL/t2_bad.tnc" << 'EOF'
import .ga.*;
import .gb.*;
proc main(): i32 { return f(); }
EOF
check_tnc_fail "ambiguous glob proc call errors on reference" "$GL/t2_bad.tnc" "ambiguous glob-imported symbol 'f'"

# 9.3 Two globs exporting `S`, `S` used as type -> ambiguous error
cat > "$GL/t3_bad.tnc" << 'EOF'
import .ga.*;
import .gb.*;
proc take(x: S): i32 { return x.v; }
proc main(): i32 { return 0; }
EOF
check_tnc_fail "ambiguous glob type errors on reference" "$GL/t3_bad.tnc" "ambiguous glob-imported symbol 'S'"

# 9.4 Two globs exporting `K`, `K` referenced -> ambiguous error
cat > "$GL/t4_bad.tnc" << 'EOF'
import .ga.*;
import .gb.*;
proc main(): i32 { return K; }
EOF
check_tnc_fail "ambiguous glob const errors on reference" "$GL/t4_bad.tnc" "ambiguous glob-imported symbol 'K'"

# 9.5 Two globs exporting `S`, `S` used in struct literal -> ambiguous error
cat > "$GL/t5_bad.tnc" << 'EOF'
import .ga.*;
import .gb.*;
proc main(): i32 {
    let x = S { .v = 1 };
    return x.v;
}
EOF
check_tnc_fail "ambiguous glob struct literal errors" "$GL/t5_bad.tnc" "ambiguous glob-imported symbol 'S'"

# 9.6 Non-colliding symbols from both globs still usable
cat > "$GL/t6.tnc" << 'EOF'
import std.io;
import .ga.*;
import .gb.*;
proc main(): i32 {
    if only_a() == 11 and only_b() == 22 { io.println("glob_disjoint_ok"); }
    return 0;
}
EOF
run_tnc_ok "disjoint symbols from two colliding globs work" "$GL/t6.tnc" "glob_disjoint_ok"

# 9.7 Local proc shadows single glob proc
cat > "$GL/t7.tnc" << 'EOF'
import std.io;
import .ga.*;
proc f(): i32 { return 999; }
proc main(): i32 {
    if f() == 999 { io.println("local_shadow_1_ok"); }
    return 0;
}
EOF
run_tnc_ok "local proc shadows single glob proc" "$GL/t7.tnc" "local_shadow_1_ok"

# 9.8 Local proc shadows TWO ambiguous glob procs
cat > "$GL/t8.tnc" << 'EOF'
import std.io;
import .ga.*;
import .gb.*;
proc f(): i32 { return 888; }
proc main(): i32 {
    if f() == 888 { io.println("local_shadow_2_ok"); }
    return 0;
}
EOF
run_tnc_ok "local proc shadows two ambiguous glob procs" "$GL/t8.tnc" "local_shadow_2_ok"

# 9.9 Local struct shadows glob struct
cat > "$GL/t9.tnc" << 'EOF'
import std.io;
import .ga.*;
import .gb.*;
struct S { w: i32; }
proc main(): i32 {
    let s: S = S { .w = 42 };
    if s.w == 42 { io.println("local_shadow_type_ok"); }
    return 0;
}
EOF
run_tnc_ok "local struct shadows ambiguous glob structs" "$GL/t9.tnc" "local_shadow_type_ok"

# 9.10 Local const shadows glob const
cat > "$GL/t10.tnc" << 'EOF'
import std.io;
import .ga.*;
import .gb.*;
const K: i32 = 300;
proc main(): i32 {
    if K == 300 { io.println("local_shadow_const_ok"); }
    return 0;
}
EOF
run_tnc_ok "local const shadows ambiguous glob consts" "$GL/t10.tnc" "local_shadow_const_ok"

# 9.11 Explicit selective AFTER glob shadows glob proc
cat > "$GL/t11.tnc" << 'EOF'
import std.io;
import .gb.*;
import .ga : f;
proc main(): i32 {
    if f() == 1 { io.println("sel_after_glob_ok"); }
    return 0;
}
EOF
run_tnc_ok "selective import after glob shadows glob proc" "$GL/t11.tnc" "sel_after_glob_ok"

# 9.12 Explicit selective BEFORE glob shadows glob proc
cat > "$GL/t12.tnc" << 'EOF'
import std.io;
import .ga : f;
import .gb.*;
proc main(): i32 {
    if f() == 1 { io.println("sel_before_glob_ok"); }
    return 0;
}
EOF
run_tnc_ok "selective import before glob shadows glob proc" "$GL/t12.tnc" "sel_before_glob_ok"

# 9.13 Explicit selective resolves ambiguity between two globs (proc)
cat > "$GL/t13.tnc" << 'EOF'
import std.io;
import .ga.*;
import .gb.*;
import .gb : f;
proc main(): i32 {
    if f() == 2 { io.println("sel_resolves_glob_proc_ok"); }
    return 0;
}
EOF
run_tnc_ok "selective import resolves two-glob proc ambiguity" "$GL/t13.tnc" "sel_resolves_glob_proc_ok"

# 9.14 Explicit selective resolves ambiguity between two globs (const & type)
cat > "$GL/t14.tnc" << 'EOF'
import std.io;
import .ga.*;
import .gb.*;
import .gb : K, S;
proc main(): i32 {
    let s: S = S { .v = K };
    if s.v == 200 { io.println("sel_resolves_glob_kt_ok"); }
    return 0;
}
EOF
run_tnc_ok "selective import resolves two-glob const & type ambiguity" "$GL/t14.tnc" "sel_resolves_glob_kt_ok"

# 9.15 Diamond globs to same underlying symbol are UNAMBIGUOUS
cat > "$GL/t15.tnc" << 'EOF'
import std.io;
import .dm1.*;
import .dm2.*;
proc main(): i32 {
    if leaf_fn() == 77 and LEAF_K == 77 { io.println("diamond_glob_ok"); }
    return 0;
}
EOF
run_tnc_ok "diamond globs to same underlying symbol are unambiguous" "$GL/t15.tnc" "diamond_glob_ok"

# 9.16 Explicit namespace import shadows glob-re-exported namespace
cat > "$GL/ns_wrap.tnc" << 'EOF'
pub import .ga as target;
EOF
cat > "$GL/t16.tnc" << 'EOF'
import std.io;
import .ns_wrap.*;
import .gb as target;
proc main(): i32 {
    if target.f() == 2 { io.println("ns_shadows_glob_ok"); }
    return 0;
}
EOF
run_tnc_ok "explicit namespace import shadows glob namespace" "$GL/t16.tnc" "ns_shadows_glob_ok"

# ===========================================================================
# CATEGORY 10: Full Cycle-Chain Diagnostics & Diamond DAGs
# ===========================================================================
begin_cat "10. Cycle-Chain Diagnostics & Diamond DAGs"

# 10.1 Self-cycle (a -> a)
mk_dir
cat > "$D/self_cyc.tnc" << 'EOF'
import .self_cyc;
proc main(): i32 { return 0; }
EOF
check_tnc_fail "self-cycle diagnostic" "$D/self_cyc.tnc" "cyclic module import:" "->"

# 10.2 2-node cycle (a -> b -> a)
mk_dir
cat > "$D/a.tnc" << 'EOF'
import .b;
pub proc fa(): i32 { return 1; }
proc main(): i32 { return b.fb(); }
EOF
cat > "$D/b.tnc" << 'EOF'
import .a;
pub proc fb(): i32 { return 2; }
EOF
check_tnc_fail "2-node cycle (a -> b -> a)" "$D/a.tnc" "cyclic module import:" "b.tnc"

# 10.3 3-node cycle (a -> b -> c -> a)
mk_dir
cat > "$D/a.tnc" << 'EOF'
import .b;
pub proc fa(): i32 { return 1; }
proc main(): i32 { return b.fb(); }
EOF
cat > "$D/b.tnc" << 'EOF'
import .c;
pub proc fb(): i32 { return c.fc(); }
EOF
cat > "$D/c.tnc" << 'EOF'
import .a;
pub proc fc(): i32 { return a.fa(); }
EOF
check_tnc_fail "3-node cycle (a -> b -> c -> a)" "$D/a.tnc" "cyclic module import:" "c.tnc"

# 10.4 4-node cycle (a -> b -> c -> d -> a)
mk_dir
cat > "$D/a.tnc" << 'EOF'
import .b;
pub proc fa(): i32 { return 1; }
proc main(): i32 { return b.fb(); }
EOF
cat > "$D/b.tnc" << 'EOF'
import .c;
pub proc fb(): i32 { return c.fc(); }
EOF
cat > "$D/c.tnc" << 'EOF'
import .d;
pub proc fc(): i32 { return d.fd(); }
EOF
cat > "$D/d.tnc" << 'EOF'
import .a;
pub proc fd(): i32 { return a.fa(); }
EOF
check_tnc_fail "4-node cycle (a -> b -> c -> d -> a)" "$D/a.tnc" "cyclic module import:" "d.tnc"

# 10.5 Cycle via selective import
mk_dir
cat > "$D/a.tnc" << 'EOF'
import .b : fb;
pub proc fa(): i32 { return 1; }
proc main(): i32 { return fb(); }
EOF
cat > "$D/b.tnc" << 'EOF'
import .a : fa;
pub proc fb(): i32 { return fa(); }
EOF
check_tnc_fail "cycle via selective import" "$D/a.tnc" "cyclic module import:"

# 10.6 Cycle via glob import
mk_dir
cat > "$D/a.tnc" << 'EOF'
import .b.*;
pub proc fa(): i32 { return 1; }
proc main(): i32 { return fb(); }
EOF
cat > "$D/b.tnc" << 'EOF'
import .a.*;
pub proc fb(): i32 { return fa(); }
EOF
check_tnc_fail "cycle via glob import" "$D/a.tnc" "cyclic module import:"

# 10.7 Cycle via relative grouped import
mk_dir
cat > "$D/a.tnc" << 'EOF'
import . { b; };
pub proc fa(): i32 { return 1; }
proc main(): i32 { return b.fb(); }
EOF
cat > "$D/b.tnc" << 'EOF'
import . { a; };
pub proc fb(): i32 { return a.fa(); }
EOF
check_tnc_fail "cycle via relative grouped import" "$D/a.tnc" "cyclic module import:"

# 10.8 Cycle via `pkg.` import
mk_dir
mkdir -p "$D/src"
cat > "$D/tinoc.tncc" << 'EOF'
{ package: { name: "pkg_cyc", version: "0.1.0", kind: "bin" } }
EOF
cat > "$D/src/a.tnc" << 'EOF'
import pkg.b;
pub proc fa(): i32 { return b.fb(); }
EOF
cat > "$D/src/b.tnc" << 'EOF'
import pkg.a;
pub proc fb(): i32 { return a.fa(); }
EOF
cat > "$D/src/main.tnc" << 'EOF'
import pkg.a;
proc main(): i32 { return a.fa(); }
EOF
check_proj_fail "cycle via pkg. import" "$D" "cyclic module import:"

# 10.9 Cycle via subdirectory parent import (a -> sub/b -> ..a)
mk_dir
mkdir -p "$D/sub"
cat > "$D/a.tnc" << 'EOF'
import .sub.b;
pub proc fa(): i32 { return 1; }
proc main(): i32 { return b.fb(); }
EOF
cat > "$D/sub/b.tnc" << 'EOF'
import ..a;
pub proc fb(): i32 { return a.fa(); }
EOF
check_tnc_fail "cycle via subdirectory parent import" "$D/a.tnc" "cyclic module import:"

# 10.10 Indirect cycle not starting at main (main -> x -> y -> z -> x)
mk_dir
cat > "$D/main.tnc" << 'EOF'
import .x;
proc main(): i32 { return x.fx(); }
EOF
cat > "$D/x.tnc" << 'EOF'
import .y;
pub proc fx(): i32 { return y.fy(); }
EOF
cat > "$D/y.tnc" << 'EOF'
import .z;
pub proc fy(): i32 { return z.fz(); }
EOF
cat > "$D/z.tnc" << 'EOF'
import .x;
pub proc fz(): i32 { return x.fx(); }
EOF
check_tnc_fail "indirect 3-node cycle (x -> y -> z -> x)" "$D/main.tnc" "cyclic module import:" "z.tnc"

# 10.11 Diamond DAG (4 nodes) succeeds
mk_dir
cat > "$D/base.tnc" << 'EOF'
pub proc base_val(): i32 { return 10; }
EOF
cat > "$D/left.tnc" << 'EOF'
import .base;
pub proc lval(): i32 { return base.base_val() + 1; }
EOF
cat > "$D/right.tnc" << 'EOF'
import .base;
pub proc rval(): i32 { return base.base_val() + 2; }
EOF
cat > "$D/main.tnc" << 'EOF'
import std.io;
import .left;
import .right;
proc main(): i32 {
    if left.lval() + right.rval() == 23 { io.println("diamond_4_ok"); }
    return 0;
}
EOF
run_tnc_ok "4-node diamond DAG succeeds" "$D/main.tnc" "diamond_4_ok"

# 10.12 Deep double-diamond DAG (6 nodes) succeeds
mk_dir
cat > "$D/leaf.tnc" << 'EOF'
pub proc v(): i32 { return 5; }
EOF
cat > "$D/b1.tnc" << 'EOF'
import .leaf;
pub proc v(): i32 { return leaf.v() + 1; }
EOF
cat > "$D/b2.tnc" << 'EOF'
import .leaf;
pub proc v(): i32 { return leaf.v() + 2; }
EOF
cat > "$D/mid.tnc" << 'EOF'
import .b1;
import .b2;
pub proc v(): i32 { return b1.v() + b2.v(); }
EOF
cat > "$D/a1.tnc" << 'EOF'
import .mid;
pub proc v(): i32 { return mid.v() + 10; }
EOF
cat > "$D/a2.tnc" << 'EOF'
import .mid;
pub proc v(): i32 { return mid.v() + 20; }
EOF
cat > "$D/main.tnc" << 'EOF'
import std.io;
import .a1;
import .a2;
proc main(): i32 {
    if a1.v() + a2.v() == 56 { io.println("diamond_6_ok"); }
    return 0;
}
EOF
run_tnc_ok "6-node double-diamond DAG succeeds" "$D/main.tnc" "diamond_6_ok"

# 10.13 Wide 8-module DAG with cross edges succeeds
mk_dir
cat > "$D/n0.tnc" << 'EOF'
pub proc v(): i32 { return 1; }
EOF
cat > "$D/n1.tnc" << 'EOF'
import .n0;
pub proc v(): i32 { return n0.v() + 1; }
EOF
cat > "$D/n2.tnc" << 'EOF'
import .n0;
import .n1;
pub proc v(): i32 { return n0.v() + n1.v(); }
EOF
cat > "$D/n3.tnc" << 'EOF'
import .n1;
import .n2;
pub proc v(): i32 { return n1.v() + n2.v(); }
EOF
cat > "$D/n4.tnc" << 'EOF'
import .n0;
import .n2;
import .n3;
pub proc v(): i32 { return n0.v() + n2.v() + n3.v(); }
EOF
cat > "$D/n5.tnc" << 'EOF'
import .n3;
import .n4;
pub proc v(): i32 { return n3.v() + n4.v(); }
EOF
cat > "$D/n6.tnc" << 'EOF'
import .n4;
import .n5;
pub proc v(): i32 { return n4.v() + n5.v(); }
EOF
cat > "$D/main.tnc" << 'EOF'
import std.io;
import .n5;
import .n6;
proc main(): i32 {
    if n5.v() == 14 and n6.v() == 23 { io.println("wide_dag_ok"); }
    return 0;
}
EOF
run_tnc_ok "wide 8-module DAG succeeds" "$D/main.tnc" "wide_dag_ok"

# 10.14 Diamond DAG with shared struct type identity across branches
mk_dir
cat > "$D/types.tnc" << 'EOF'
pub struct Pair {
    pub a: i32;
    pub b: i32;
}
EOF
cat > "$D/maker.tnc" << 'EOF'
import .types;
pub proc make(x: i32, y: i32): types.Pair { return types.Pair { .a = x, .b = y }; }
EOF
cat > "$D/consumer.tnc" << 'EOF'
import .types;
pub proc add(p: types.Pair): i32 { return p.a + p.b; }
EOF
cat > "$D/main.tnc" << 'EOF'
import std.io;
import .maker;
import .consumer;
proc main(): i32 {
    let p = maker.make(17, 25);
    if consumer.add(p) == 42 { io.println("diamond_type_ok"); }
    return 0;
}
EOF
run_tnc_ok "diamond DAG shared struct type identity" "$D/main.tnc" "diamond_type_ok"

# 10.15 Diamond DAG via `pkg.` imports
mk_dir
mkdir -p "$D/src"
cat > "$D/tinoc.tncc" << 'EOF'
{ package: { name: "pkg_dag", version: "0.1.0", kind: "bin" } }
EOF
cat > "$D/src/base.tnc" << 'EOF'
pub proc v(): i32 { return 7; }
EOF
cat > "$D/src/l.tnc" << 'EOF'
import pkg.base;
pub proc v(): i32 { return base.v() + 1; }
EOF
cat > "$D/src/r.tnc" << 'EOF'
import pkg.base;
pub proc v(): i32 { return base.v() + 2; }
EOF
cat > "$D/src/main.tnc" << 'EOF'
import std.io;
import pkg.l;
import pkg.r;
proc main(): i32 {
    if l.v() + r.v() == 17 { io.println("pkg_dag_ok"); }
    return 0;
}
EOF
run_proj_ok "diamond DAG via pkg. imports" "$D" "pkg_dag_ok"

# 10.16 Diamond DAG C11 -Wall -Wextra clean
check_proj_c11_clean "diamond DAG C11 -Wall -Wextra clean" "$D"

# ===========================================================================
# CATEGORY 11: Formatter Idempotency & LSP Module Features
# ===========================================================================
begin_cat "11. Formatter Idempotency & LSP Module Features"

fmt_idemp_test() {
    tname="$1"
    f="$2"
    if ! "$TINOC" fmt "$f" > "${f}.log1" 2>&1; then
        fail_case "$tname" "first fmt failed" "${f}.log1"
        return
    fi
    cp "$f" "${f}.pass1"
    if ! "$TINOC" fmt "$f" > "${f}.log2" 2>&1; then
        fail_case "$tname" "second fmt failed" "${f}.log2"
        return
    fi
    if diff -u "${f}.pass1" "$f" > "${f}.diff" 2>&1; then
        pass_case "$tname"
    else
        fail_case "$tname" "formatter not idempotent" "${f}.diff"
    fi
}

# 11.1 Formatter idempotency: relative grouped `import . { ... }`
mk_dir
cat > "$D/f1.tnc" << 'EOF'
import . { a; b as bb; c : sym, other as oth; d.*; };

proc main(): i32 {
    return 0;
}
EOF
fmt_idemp_test "fmt idempotent: import . { a; b as bb; c : sym; d.*; }" "$D/f1.tnc"

# 11.2 Formatter idempotency: parent grouped `import .. { ... }`
cat > "$D/f2.tnc" << 'EOF'
import .. {
    alpha;
    beta as b;
    gamma : foo, bar as baz;
    delta.*;
};

proc main(): i32 {
    return 0;
}
EOF
fmt_idemp_test "fmt idempotent: import .. { ... }" "$D/f2.tnc"

# 11.3 Formatter idempotency: `pub import . { a : self, Foo; b.*; };`
cat > "$D/f3.tnc" << 'EOF'
pub import . {
    a : self, Foo;
    b : self as bb, Bar;
    c.*;
};
EOF
fmt_idemp_test "fmt idempotent: pub import . { : self; }" "$D/f3.tnc"

# 11.4 Formatter idempotency: `import std.io : self, STDOUT_FD;`
cat > "$D/f4.tnc" << 'EOF'
import std.io : self, STDOUT_FD;

proc main(): i32 {
    return STDOUT_FD - 1;
}
EOF
fmt_idemp_test "fmt idempotent: import std.io : self, STDOUT_FD" "$D/f4.tnc"

# 11.5 Formatter idempotency: `import std.io : self as io_ns, STDOUT_FD as OUT;`
cat > "$D/f5.tnc" << 'EOF'
import std.io : self as io_ns, STDOUT_FD as OUT;

proc main(): i32 {
    return OUT - 1;
}
EOF
fmt_idemp_test "fmt idempotent: : self as alias" "$D/f5.tnc"

# 11.6 Formatter idempotency: `import pkg;` and `import pkg.a.b.c;`
cat > "$D/f6.tnc" << 'EOF'
import pkg;
import pkg.a.b.c;
import pkg.util as u;

proc main(): i32 {
    return 0;
}
EOF
fmt_idemp_test "fmt idempotent: import pkg & pkg.a.b.c" "$D/f6.tnc"

# 11.7 Formatter idempotency: `pkg import .sub : self, Helper;`
cat > "$D/f7.tnc" << 'EOF'
pkg import .sub : self, Helper;
EOF
fmt_idemp_test "fmt idempotent: pkg import .sub : self, Helper" "$D/f7.tnc"

# 11.8 `fmt --check` exits 0 on already-formatted file with all new import forms
if "$TINOC" fmt --check "$D/f1.tnc" > "$D/f1.chk" 2>&1; then
    pass_case "fmt --check passes on formatted grouped import"
else
    fail_case "fmt --check passes on formatted grouped import" "expected exit 0" "$D/f1.chk"
fi

# 11.9 `fmt --check` exits non-zero on unformatted file with new import forms
cat > "$D/f9_ugly.tnc" << 'EOF'
import   std.io  :  self,STDOUT_FD;
proc main():i32{return 0;}
EOF
if "$TINOC" fmt --check "$D/f9_ugly.tnc" > "$D/f9.chk" 2>&1; then
    fail_case "fmt --check rejects unformatted import" "expected non-zero exit" "$D/f9.chk"
else
    pass_case "fmt --check rejects unformatted import"
fi

# 11.10 `fmt --stdin` roundtrip with new import forms
if "$TINOC" fmt --stdin < "$D/f4.tnc" > "$D/f4.stdin1" 2> "$D/f4.stdin.err" && \
   "$TINOC" fmt --stdin < "$D/f4.stdin1" > "$D/f4.stdin2" 2>> "$D/f4.stdin.err" && \
   diff -u "$D/f4.stdin1" "$D/f4.stdin2" > "$D/f4.stdin.diff" 2>&1; then
    pass_case "fmt --stdin roundtrip idempotent"
else
    fail_case "fmt --stdin roundtrip idempotent" "stdin fmt mismatch" "$D/f4.stdin.err"
fi

# 11.11 - 11.24 LSP JSON-RPC Module System Tests (via python3)
mk_dir
LSP_DIR="$D"
LSP_RESULTS="$LSP_DIR/lsp_results.txt"

python3 - "$TINOC" "$TINOC_STD" "$LSP_DIR" "$LSP_RESULTS" << 'PYEOF'
import json
import os
import select
import subprocess
import sys
import time
from pathlib import Path
from urllib.parse import quote

tinoc_bin = sys.argv[1]
tinoc_std = sys.argv[2]
base_dir = Path(sys.argv[3])
results_path = Path(sys.argv[4])


def uri(p: Path) -> str:
    return "file://" + quote(str(p.resolve()), safe="/:")


class LspClient:
    def __init__(self, bin_path: str, std_path: str, cwd: Path):
        env = os.environ.copy()
        env["TINOC_STD"] = std_path
        env["NO_COLOR"] = "1"
        self.proc = subprocess.Popen(
            [bin_path, "lsp"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            cwd=str(cwd),
            env=env,
            bufsize=0,
        )
        self._buf = bytearray()
        self._next_id = 1
        self.diags = {}

    def close(self):
        try:
            if self.proc.poll() is None:
                self.proc.terminate()
                self.proc.wait(timeout=2.0)
        except Exception:
            self.proc.kill()
            self.proc.wait()

    def send(self, obj: dict):
        body = json.dumps(obj, separators=(",", ":")).encode("utf-8")
        frame = f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body
        self.proc.stdin.write(frame)
        self.proc.stdin.flush()

    def notify(self, method: str, params: dict):
        self.send({"jsonrpc": "2.0", "method": method, "params": params})

    def _read_msg(self, timeout: float = 5.0):
        fd = self.proc.stdout.fileno()
        deadline = time.monotonic() + timeout
        while True:
            sep = self._buf.find(b"\r\n\r\n")
            if sep != -1:
                header = self._buf[:sep].decode("ascii", errors="replace")
                clen = None
                for line in header.split("\r\n"):
                    if line.lower().startswith("content-length:"):
                        clen = int(line.split(":", 1)[1].strip())
                        break
                if clen is None:
                    raise RuntimeError(f"Bad header: {header!r}")
                total = sep + 4 + clen
                if len(self._buf) >= total:
                    raw = bytes(self._buf[sep + 4 : total])
                    del self._buf[:total]
                    return json.loads(raw.decode("utf-8"))
            rem = deadline - time.monotonic()
            if rem <= 0:
                raise TimeoutError("LSP timeout")
            rlist, _, _ = select.select([fd], [], [], rem)
            if not rlist:
                raise TimeoutError("LSP select timeout")
            chunk = os.read(fd, 65536)
            if not chunk:
                raise EOFError(f"LSP exited rc={self.proc.poll()}")
            self._buf.extend(chunk)

    def request(self, method: str, params: dict, timeout: float = 5.0):
        rid = self._next_id
        self._next_id += 1
        self.send({"jsonrpc": "2.0", "id": rid, "method": method, "params": params})
        deadline = time.monotonic() + timeout
        while True:
            rem = max(0.05, deadline - time.monotonic())
            msg = self._read_msg(timeout=rem)
            if msg.get("method") == "textDocument/publishDiagnostics":
                p = msg.get("params", {})
                self.diags[p.get("uri", "")] = p.get("diagnostics", [])
                continue
            if msg.get("id") == rid:
                return msg

    def drain_diags(self, duration: float = 0.5):
        deadline = time.monotonic() + duration
        while time.monotonic() < deadline:
            try:
                msg = self._read_msg(timeout=min(0.15, max(0.02, deadline - time.monotonic())))
                if msg.get("method") == "textDocument/publishDiagnostics":
                    p = msg.get("params", {})
                    self.diags[p.get("uri", "")] = p.get("diagnostics", [])
            except TimeoutError:
                break

    def open_doc(self, p: Path, text: str, version: int = 1):
        u = uri(p)
        self.diags.pop(u, None)
        self.notify("textDocument/didOpen", {
            "textDocument": {
                "uri": u,
                "languageId": "tinoc",
                "version": version,
                "text": text,
            }
        })
        return u

    def complete_labels(self, doc_uri: str, line: int, character: int):
        resp = self.request("textDocument/completion", {
            "textDocument": {"uri": doc_uri},
            "position": {"line": line, "character": character},
        })
        res = resp.get("result")
        if res is None:
            return []
        items = res.get("items", []) if isinstance(res, dict) else res
        return [it.get("label", "") for it in items if isinstance(it, dict)]


results = []


def rec(name: str, ok: bool, detail: str = ""):
    results.append((name, ok, detail))


# Set up LSP workspace project
proj = base_dir / "lsp_proj"
(proj / "src" / "sub").mkdir(parents=True, exist_ok=True)
(proj / "tinoc.tncc").write_text(
    '{ package: { name: "lsp_proj", version: "0.1.0", kind: "bin" } }\n'
)
(proj / "root_mod.tnc").write_text(
    "pub proc root_mod_fn(): i32 { return 7; }\n"
)
(proj / "src" / "secret.tnc").write_text(
    "pub proc secret_fn(): i32 { return 1; }\n"
)
(proj / "src" / "pubsub.tnc").write_text(
    "pub proc pubsub_fn(): i32 { return 2; }\n"
)
(proj / "src" / "mid.tnc").write_text(
    "import .secret;\npub import .pubsub;\npub proc mid_fn(): i32 { return 3; }\n"
)
(proj / "src" / "util.tnc").write_text(
    "pub proc util_hello(): i32 { return 4; }\n"
)
(proj / "src" / "sub" / "helper.tnc").write_text(
    "pub proc helper_run(): i32 { return 5; }\n"
)
(proj / "src" / "cyc_a.tnc").write_text(
    "import .cyc_b;\npub proc ca(): i32 { return 1; }\n"
)
(proj / "src" / "cyc_b.tnc").write_text(
    "import .cyc_a;\npub proc cb(): i32 { return 2; }\n"
)

client = LspClient(tinoc_bin, tinoc_std, proj)
try:
    init_resp = client.request("initialize", {
        "processId": os.getpid(),
        "rootUri": uri(proj),
        "capabilities": {},
    })
    assert "result" in init_resp, f"init failed: {init_resp}"
    client.notify("initialized", {})

    # 11.11 `std.` completion
    f_std = proj / "src" / "t_std.tnc"
    txt = "import std;\nproc main(): i32 {\n    std.\n    return 0;\n}\n"
    f_std.write_text(txt)
    u = client.open_doc(f_std, txt)
    labels = client.complete_labels(u, 2, 8)
    ok = all(k in labels for k in ("io", "collections", "math", "fs", "STD_VERSION", "Option", "Arena"))
    rec("LSP: std. completion lists submodules & re-exports", ok, f"got={labels}")

    # 11.12 `std.io.` chained completion
    f_io = proj / "src" / "t_stdio.tnc"
    txt = "import std;\nproc main(): i32 {\n    std.io.\n    return 0;\n}\n"
    f_io.write_text(txt)
    u = client.open_doc(f_io, txt)
    labels = client.complete_labels(u, 2, 11)
    ok = all(k in labels for k in ("println", "STDOUT_FD", "STDERR_FD"))
    rec("LSP: std.io. chained completion", ok, f"got={labels[:20]}")

    # 11.13 `std.collections.` chained completion
    f_col = proj / "src" / "t_stdcol.tnc"
    txt = "import std;\nproc main(): i32 {\n    std.collections.\n    return 0;\n}\n"
    f_col.write_text(txt)
    u = client.open_doc(f_col, txt)
    labels = client.complete_labels(u, 2, 20)
    ok = all(k in labels for k in ("vec", "Vec", "HashMap", "String"))
    rec("LSP: std.collections. chained completion", ok, f"got={labels[:20]}")

    # 11.14 `std.collections.vec.` 3-level chained completion
    f_vec = proj / "src" / "t_stdvec.tnc"
    txt = "import std;\nproc main(): i32 {\n    std.collections.vec.\n    return 0;\n}\n"
    f_vec.write_text(txt)
    u = client.open_doc(f_vec, txt)
    labels = client.complete_labels(u, 2, 24)
    ok = "Vec" in labels
    rec("LSP: std.collections.vec. 3-level chained completion", ok, f"got={labels[:20]}")

    # 11.15 `std.math.` chained completion
    f_math = proj / "src" / "t_stdmath.tnc"
    txt = "import std;\nproc main(): i32 {\n    std.math.\n    return 0;\n}\n"
    f_math.write_text(txt)
    u = client.open_doc(f_math, txt)
    labels = client.complete_labels(u, 2, 13)
    ok = all(k in labels for k in ("sqrt", "clamp"))
    rec("LSP: std.math. chained completion", ok, f"got={labels[:20]}")

    # 11.16 Aliased `import std as s;` -> `s.io.` chained completion
    f_alias = proj / "src" / "t_stdalias.tnc"
    txt = "import std as s;\nproc main(): i32 {\n    s.io.\n    return 0;\n}\n"
    f_alias.write_text(txt)
    u = client.open_doc(f_alias, txt)
    labels = client.complete_labels(u, 2, 9)
    ok = "println" in labels and "STDOUT_FD" in labels
    rec("LSP: aliased s.io. chained completion", ok, f"got={labels[:20]}")

    # 11.17 Private submodule non-leakage on `mid.`
    f_priv1 = proj / "src" / "t_priv1.tnc"
    txt = "import .mid;\nproc main(): i32 {\n    mid.\n    return 0;\n}\n"
    f_priv1.write_text(txt)
    u = client.open_doc(f_priv1, txt)
    labels = client.complete_labels(u, 2, 8)
    ok = ("mid_fn" in labels) and ("pubsub" in labels) and ("secret" not in labels)
    rec("LSP: private submodule non-leakage on mid.", ok, f"got={labels}")

    # 11.18 Private submodule non-leakage on `mid.secret.`
    f_priv2 = proj / "src" / "t_priv2.tnc"
    txt = "import .mid;\nproc main(): i32 {\n    mid.secret.\n    return 0;\n}\n"
    f_priv2.write_text(txt)
    u = client.open_doc(f_priv2, txt)
    labels = client.complete_labels(u, 2, 15)
    ok = "secret_fn" not in labels
    rec("LSP: private submodule non-leakage on mid.secret.", ok, f"got={labels}")

    # 11.19 Public submodule chained completion on `mid.pubsub.`
    f_pub = proj / "src" / "t_pub.tnc"
    txt = "import .mid;\nproc main(): i32 {\n    mid.pubsub.\n    return 0;\n}\n"
    f_pub.write_text(txt)
    u = client.open_doc(f_pub, txt)
    labels = client.complete_labels(u, 2, 15)
    ok = "pubsub_fn" in labels
    rec("LSP: public submodule chained completion mid.pubsub.", ok, f"got={labels}")

    # 11.20 `pkg.` import path completion (`import pkg.`)
    f_pkgimp = proj / "src" / "sub" / "t_pkgimp.tnc"
    txt = "import pkg.\nproc main(): i32 { return 0; }\n"
    f_pkgimp.write_text(txt)
    u = client.open_doc(f_pkgimp, txt)
    labels = client.complete_labels(u, 0, 11)
    ok = ("root_mod" in labels) and ("src" in labels)
    rec("LSP: import pkg. path completion lists pkg_root entries", ok, f"got={labels}")

    # 11.21 `import pkg.util;` member completion (`util.`)
    f_pkgmem = proj / "src" / "sub" / "t_pkgmem.tnc"
    txt = "import pkg.util;\nproc main(): i32 {\n    util.\n    return 0;\n}\n"
    f_pkgmem.write_text(txt)
    u = client.open_doc(f_pkgmem, txt)
    labels = client.complete_labels(u, 2, 9)
    ok = "util_hello" in labels
    rec("LSP: import pkg.util member completion", ok, f"got={labels}")

    # 11.22 `: self` completion (`import .sub.helper : self, helper_run;`)
    f_self = proj / "src" / "t_self.tnc"
    txt = "import .sub.helper : self, helper_run;\nproc main(): i32 {\n    helper.\n    return 0;\n}\n"
    f_self.write_text(txt)
    u = client.open_doc(f_self, txt)
    labels = client.complete_labels(u, 2, 11)
    ok = "helper_run" in labels
    rec("LSP: : self namespace completion", ok, f"got={labels}")

    # 11.23 `: self as alias` completion (`import .sub.helper : self as hmod;`)
    f_selfa = proj / "src" / "t_selfa.tnc"
    txt = "import .sub.helper : self as hmod;\nproc main(): i32 {\n    hmod.\n    return 0;\n}\n"
    f_selfa.write_text(txt)
    u = client.open_doc(f_selfa, txt)
    labels = client.complete_labels(u, 2, 9)
    ok = "helper_run" in labels
    rec("LSP: : self as alias namespace completion", ok, f"got={labels}")

    # 11.24 Cycle-safe LSP diagnostics + server stays alive afterward
    f_cyc_a = proj / "src" / "cyc_a.tnc"
    f_cyc_b = proj / "src" / "cyc_b.tnc"
    client.diags.clear()
    client.open_doc(f_cyc_a, f_cyc_a.read_text())
    client.drain_diags(0.6)
    all_msgs = [
        d.get("message", "")
        for dl in client.diags.values()
        for d in dl
    ]
    has_cyc = any("cyclic module import" in m for m in all_msgs)
    # Verify server still alive and answers a follow-up completion
    labels_after = client.complete_labels(uri(f_pub), 2, 15)
    alive_ok = (client.proc.poll() is None) and ("pubsub_fn" in labels_after)
    rec(
        "LSP: cycle-safe diagnostics without crash & post-cycle liveness",
        has_cyc and alive_ok,
        f"diags={all_msgs}, alive={alive_ok}",
    )

    try:
        client.request("shutdown", {}, timeout=2.0)
        client.notify("exit", {})
    except Exception:
        pass
finally:
    client.close()

with results_path.open("w", encoding="utf-8") as fh:
    for name, ok, detail in results:
        status = "PASS" if ok else "FAIL"
        clean_detail = detail.replace("\n", " ")
        fh.write(f"{status}\t{name}\t{clean_detail}\n")
PYEOF

if [ -f "$LSP_RESULTS" ]; then
    while IFS='	' read -r st nm det; do
        if [ "$st" = "PASS" ]; then
            pass_case "$nm"
        else
            fail_case "$nm" "$det"
        fi
    done < "$LSP_RESULTS"
else
    fail_case "LSP python3 test runner" "did not produce results file"
fi

# ===========================================================================
# Final Summary
# ===========================================================================
flush_cat

printf "\n=====================================================================\n"
printf "Tinoc Module System Test Suite Breakdown\n"
printf "=====================================================================\n"
cat "$SUMMARY_FILE"
printf "=====================================================================\n"
printf "TOTAL: %d passed, %d failed (out of %d tests)\n" \
    "$TOTAL_PASS" "$TOTAL_FAIL" "$((TOTAL_PASS + TOTAL_FAIL))"
printf "=====================================================================\n"

if [ "$TOTAL_FAIL" -ne 0 ]; then
    exit 1
fi
exit 0
