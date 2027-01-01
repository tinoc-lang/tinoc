#!/bin/sh
# Comprehensive P0-P2 Audit Regression Suite for tinoc
# Verifies frontend/sema, codegen/runtime, formatter, CLI, security, and install.sh fixes.

set -u

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT_DIR=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
BIN="${BIN:-$ROOT_DIR/out/tinoc}"

if [ ! -x "$BIN" ]; then
    echo "error: compiler binary not found at $BIN (run ./build.sh first)" >&2
    exit 1
fi

WORK=$(mktemp -d /tmp/tinoc_p0p2_XXXXXX)
trap 'rm -rf "$WORK"' EXIT

PASS=0
FAIL=0

ok() {
    PASS=$((PASS + 1))
    printf '  ✓ %s\n' "$1"
}

bad() {
    FAIL=$((FAIL + 1))
    printf '  ✗ %s\n' "$1"
    if [ -n "${2:-}" ] && [ -f "$2" ]; then
        sed 's/^/      /' "$2" | head -n 20
    fi
}

run_expect_ok() {
    name="$1"
    src="$2"
    f="$WORK/${name}.tnc"
    out="$WORK/${name}.bin"
    log="$WORK/${name}.log"
    printf '%s\n' "$src" > "$f"
    if "$BIN" build "$f" -o "$out" > "$log" 2>&1 && "$out" >> "$log" 2>&1; then
        ok "$name"
    else
        bad "$name" "$log"
    fi
}

run_expect_reject() {
    name="$1"
    src="$2"
    f="$WORK/${name}.tnc"
    log="$WORK/${name}.log"
    printf '%s\n' "$src" > "$f"
    if "$BIN" check "$f" > "$log" 2>&1; then
        bad "$name (expected compile error, but succeeded)" "$log"
    else
        ok "$name"
    fi
}

run_expect_trap() {
    name="$1"
    src="$2"
    f="$WORK/${name}.tnc"
    out="$WORK/${name}.bin"
    log="$WORK/${name}.log"
    printf '%s\n' "$src" > "$f"
    if ! "$BIN" build "$f" -o "$out" > "$log" 2>&1; then
        bad "$name (build failed)" "$log"
        return
    fi
    "$out" >> "$log" 2>&1
    rc=$?
    if [ "$rc" -ne 0 ]; then
        ok "$name (trapped exit $rc)"
    else
        bad "$name (expected runtime trap, got exit 0)" "$log"
    fi
}

echo ""
echo "tinoc ▸ P0-P2 audit regression suite"
# 25. Strict .& required on reference receiver proc calls and field access
cat > "$WORK/ref_strict_ok.tnc" << 'EOF'
struct TestRef {
    name: str;
}
proc (t: &mut TestRef) test(): i32 {
    return @cast(i32, t.&.name.len);
}
proc (t: &TestRef) peek(): i32 {
    return @cast(i32, t.&.name.len);
}
proc main(): c_int {
    mut t1 = TestRef { .name = "heri" };
    let r: &mut TestRef .= t1;
    let a = r.&.test();
    let b = r.&.peek();
    @assert_eq(a, 4);
    @assert_eq(b, 4);
    return 0;
}
EOF
if "$BIN" build "$WORK/ref_strict_ok.tnc" -o "$WORK/ref_strict_ok_bin" > "$WORK/ref_strict_ok.log" 2>&1 && "$WORK/ref_strict_ok_bin" >> "$WORK/ref_strict_ok.log" 2>&1; then
    ok "sema_ref_explicit_deref_ok"
else
    bad "sema_ref_explicit_deref_ok" "$WORK/ref_strict_ok.log"
fi

cat > "$WORK/ref_strict_bad_meth.tnc" << 'EOF'
struct TestRef { name: str; }
proc (t: &mut TestRef) test(): void { let _ = t.&.name; }
proc main(): c_int {
    mut t1 = TestRef { .name = "heri" };
    let r: &mut TestRef .= t1;
    r.test();
    return 0;
}
EOF
if "$BIN" check "$WORK/ref_strict_bad_meth.tnc" > "$WORK/ref_strict_bad_meth.log" 2>&1; then
    bad "sema_ref_proc_without_deref_rejected (expected error)" "$WORK/ref_strict_bad_meth.log"
elif grep -q "dereference explicitly with '.&'" "$WORK/ref_strict_bad_meth.log"; then
    ok "sema_ref_proc_without_deref_rejected"
else
    bad "sema_ref_proc_without_deref_rejected (missing .& help)" "$WORK/ref_strict_bad_meth.log"
fi

cat > "$WORK/ref_strict_bad_field.tnc" << 'EOF'
struct TestRef { name: str; }
proc main(): c_int {
    mut t1 = TestRef { .name = "heri" };
    let r: &TestRef = &t1;
    let _ = r.name;
    return 0;
}
EOF
if "$BIN" check "$WORK/ref_strict_bad_field.tnc" > "$WORK/ref_strict_bad_field.log" 2>&1; then
    bad "sema_ref_field_without_deref_rejected (expected error)" "$WORK/ref_strict_bad_field.log"
elif grep -q "dereference explicitly with '.&'" "$WORK/ref_strict_bad_field.log"; then
    ok "sema_ref_field_without_deref_rejected"
else
    bad "sema_ref_field_without_deref_rejected (missing .& help)" "$WORK/ref_strict_bad_field.log"
fi

# 26. Untyped numeric literal expressions propagate expected/sibling types
cat > "$WORK/untyped_lit_expr_ok.tnc" << 'EOF'
proc take_usize(n: usize): usize {
    return n + (10 + 5);
}
proc main(): c_int {
    let num: usize = 12 + 25;
    let mask64: u64 = 1 << 40;
    let hi64: u64 = 1 << 63;
    let inv8: u8 = ~0;
    let bits: u8 = 0xFF & 0x0F;
    let flt: f32 = 1.0 + 2.0;
    let a: usize = 10;
    let b: usize = (1 + 2) + a;
    @assert_eq(num, 37);
    @assert_eq(mask64, 1099511627776);
    @assert(hi64 > mask64);
    @assert_eq(inv8, 255);
    @assert_eq(bits, 15);
    @assert(flt > 2.5);
    @assert_eq(b, 13);
    @assert(num == 12 + 25);
    @assert_eq(take_usize(1 + 2), 18);
    return 0;
}
EOF
if "$BIN" build "$WORK/untyped_lit_expr_ok.tnc" -o "$WORK/untyped_lit_expr_ok_bin" > "$WORK/untyped_lit_expr_ok.log" 2>&1 && "$WORK/untyped_lit_expr_ok_bin" >> "$WORK/untyped_lit_expr_ok.log" 2>&1; then
    ok "sema_untyped_numeric_literal_exprs_ok"
else
    bad "sema_untyped_numeric_literal_exprs_ok" "$WORK/untyped_lit_expr_ok.log"
fi

cat > "$WORK/untyped_lit_overflow.tnc" << 'EOF'
proc main(): c_int {
    let x: u8 = 200 + 100;
    let _ = x;
    return 0;
}
EOF
if "$BIN" check "$WORK/untyped_lit_overflow.tnc" > "$WORK/untyped_lit_overflow.log" 2>&1; then
    bad "sema_untyped_lit_overflow_rejected (expected error)" "$WORK/untyped_lit_overflow.log"
else
    ok "sema_untyped_lit_overflow_rejected"
fi

cat > "$WORK/untyped_lit_neg_unsigned.tnc" << 'EOF'
proc main(): c_int {
    let x: usize = 5 - 10;
    let _ = x;
    return 0;
}
EOF
if "$BIN" check "$WORK/untyped_lit_neg_unsigned.tnc" > "$WORK/untyped_lit_neg_unsigned.log" 2>&1; then
    bad "sema_untyped_lit_neg_unsigned_rejected (expected error)" "$WORK/untyped_lit_neg_unsigned.log"
else
    ok "sema_untyped_lit_neg_unsigned_rejected"
fi

cat > "$WORK/typed_var_no_implicit_cast.tnc" << 'EOF'
proc main(): c_int {
    let a: i32 = 12;
    let b: usize = a + 25;
    let _ = b;
    return 0;
}
EOF
if "$BIN" check "$WORK/typed_var_no_implicit_cast.tnc" > "$WORK/typed_var_no_implicit_cast.log" 2>&1; then
    bad "sema_typed_var_still_strict (expected error)" "$WORK/typed_var_no_implicit_cast.log"
else
    ok "sema_typed_var_still_strict"
fi


# 25. Bitwise NOT (~) on narrow integers preserves width (no C int promotion)
cat > "$WORK/bitnot_width.tnc" << 'EOF'
proc main(): c_int {
    let a: u8 = 0;
    let b: u8 = ~a;
    @assert_eq(b, 255);
    @assert_eq(~a, 255);
    let c: u16 = 0;
    @assert_eq(~c, 65535);
    return 0;
}
EOF
if "$BIN" run "$WORK/bitnot_width.tnc" > "$WORK/bitnot_width.log" 2>&1; then
    ok "codegen_bitnot_narrow_int_width"
else
    bad "codegen_bitnot_narrow_int_width" "$WORK/bitnot_width.log"
fi

# 26. Raw pointer (*T / *mut T) dot receiver proc call rejected (requires UFCS)
cat > "$WORK/raw_ptr_dot.tnc" << 'EOF'
struct Box { v: i32; }
proc (b: *Box) get(): i32 { return b.*.v; }
proc main(): c_int {
    let b = Box { .v = 7 };
    let p: *Box = &raw b;
    let _ = p.get();
    return 0;
}
EOF
if "$BIN" check "$WORK/raw_ptr_dot.tnc" > "$WORK/raw_ptr_dot.log" 2>&1; then
    bad "sema_raw_ptr_proc_without_ufcs_rejected (expected rejection)" "$WORK/raw_ptr_dot.log"
else
    ok "sema_raw_ptr_proc_without_ufcs_rejected"
fi

# 27. Array literal element inference + index/slice usize propagation
cat > "$WORK/arr_idx_usize.tnc" << 'EOF'
proc main(): c_int {
    let x: usize = 3;
    let a = [1, 2, x];
    @assert_eq(a[0 + 2], 3);
    let sl = a[0 .. 1 + 1];
    @assert_eq(sl.len, 2);
    return 0;
}
EOF
if "$BIN" run "$WORK/arr_idx_usize.tnc" > "$WORK/arr_idx_usize.log" 2>&1; then
    ok "sema_array_lit_infer_and_slice_usize"
else
    bad "sema_array_lit_infer_and_slice_usize" "$WORK/arr_idx_usize.log"
fi

echo "────────────────────────────────────────"

# 1. Forward-referenced struct layout (@size_of / [N]B before B is declared)
run_expect_ok "sema_fwd_struct_layout" '
const B_SZ: usize = @size_of(B);
struct A {
    items: [4]B;
}
struct B {
    x: i64;
    y: i64;
}
proc main(): c_int {
    @assert_eq(B_SZ, 16);
    @assert_eq(@size_of(B), 16);
    @assert_eq(@size_of(A), 64);
    return 0;
}
'

# 2. Stale has_ref on forward-referenced struct in [N]Holder = []
run_expect_reject "sema_fwd_has_ref_zero_init" '
struct Outer {
    arr: [2]Holder;
}
struct Holder {
    r: &i32;
}
proc main(): c_int {
    let arr: [2]Holder = [];
    let _ = arr;
    return 0;
}
'

# 3. Escape analysis: return [&local] rejected
run_expect_reject "sema_escape_array_lit" '
proc bad(): [1]&i32 {
    let x: i32 = 42;
    return [&x];
}
proc main(): c_int { return 0; }
'

# 4. Escape analysis: return id(&local) rejected
run_expect_reject "sema_escape_call_pass_through" '
proc id(r: &i32): &i32 {
    return r;
}
proc bad(): &i32 {
    let x: i32 = 7;
    return id(&x);
}
proc main(): c_int { return 0; }
'

# 5. Escape analysis: loop-carried local ref escape rejected
run_expect_reject "sema_escape_loop_carried" '
proc bad(g: &i32): &i32 {
    mut p: &i32 = g;
    mut i: i32 = 0;
    while i < 2 {
        if i == 1 {
            return p;
        }
        let local: i32 = 99;
        p = &local;
        i += 1;
    }
    return g;
}
proc main(): c_int { return 0; }
'

# 6. Escape analysis: sibling if/else branch does NOT leak local provenance
run_expect_ok "sema_escape_sibling_branch_ok" '
proc pick(cond: bool, g: &i32): &i32 {
    mut p: &i32 = g;
    if cond {
        let local: i32 = 10;
        p = &local;
        @assert_eq(p.&, 10);
        return g;
    } else {
        return p;
    }
}
proc main(): c_int {
    let x: i32 = 55;
    @assert_eq(pick(false, &x).&, 55);
    @assert_eq(pick(true, &x).&, 55);
    return 0;
}
'

# 7. Duplicate error enum discriminants rejected
run_expect_reject "sema_dup_err_enum_disc" '
enum BadErr : error {
    A = 1,
    B = 1,
}
proc main(): c_int { return 0; }
'

# 8. Empty enum rejected
run_expect_reject "sema_empty_enum" '
enum Empty {}
proc main(): c_int { return 0; }
'

# 9. Receiver procs named main allowed
run_expect_ok "sema_proc_named_main" '
struct App {
    code: i32;
}
proc (a: &App) main(x: i32): i32 {
    return a.&.code + x;
}
proc main(): c_int {
    let app = App { .code = 10 };
    @assert_eq(app.main(5), 15);
    return 0;
}
'

# 10. eval_const_int short-circuiting for and/or in where/when guards
run_expect_ok "sema_const_short_circuit" '
proc check_div($N: i32): i32 where $N == 0 or (100 % $N == 0) {
    when $N != 0 and (100 / $N == 25) {
        return 25;
    } else {
        return $N;
    }
}
proc main(): c_int {
    @assert_eq(check_div(0), 0);
    @assert_eq(check_div(4), 25);
    return 0;
}
'

# 11. &raw on @field builtin
run_expect_ok "parser_raw_addr_at_field" '
struct Box {
    pub v: i32;
}
proc main(): c_int {
    let b = Box { .v = 77 };
    let p: *i32 = &raw @field(b, "v");
    @assert_eq(p.*, 77);
    return 0;
}
'

# 12. Outer defer shadowed by inner block local (no identifier hijacking!)
run_expect_ok "codegen_defer_shadow_no_hijack" '
proc test_shadow(out: &mut i32): void {
    mut x: i32 = 10;
    defer out.& = x;
    {
        mut x: i32 = 999;
        x += 1;
        let _ = x;
    }
    x = 42;
}
proc main(): c_int {
    mut res: i32 = 0;
    test_shadow(&mut res);
    @assert_eq(res, 42);
    return 0;
}
'

# 13. Nested bare defer defer stmt;
run_expect_ok "codegen_nested_bare_defer" '
proc run_nested(acc: &mut i32): void {
    defer defer acc.& = acc.& * 10 + 2;
    acc.& = acc.& * 10 + 1;
}
proc main(): c_int {
    mut acc: i32 = 0;
    run_nested(&mut acc);
    @assert_eq(acc, 12);
    return 0;
}
'

# 14. Array rvalue slicing rejected safely by sema; in-bounds lvalue slice works
run_expect_reject "sema_rejects_temp_array_slice" '
proc make_arr(): [4]i32 {
    return [10, 20, 30, 40];
}
proc main(): c_int {
    let s = make_arr()[1..3];
    let _ = s;
    return 0;
}
'

# 15. #align(N) with N < alignof(first_field) compiles as valid C
run_expect_ok "codegen_align_smaller_than_field" '
#align 2
struct UnderAligned {
    x: i64;
    y: u8;
}
proc main(): c_int {
    let u = UnderAligned { .x = 123, .y = 4 };
    @assert_eq(u.x, 123);
    @assert_eq(u.y, 4);
    return 0;
}
'

# 16. C macro/identifier escaping (EOF, free, puts, BUFSIZ)
run_expect_ok "codegen_c_macro_escaping" '
proc main(): c_int {
    let EOF: i32 = 11;
    let free: i32 = 22;
    let puts: i32 = 33;
    let BUFSIZ: i32 = 44;
    @assert_eq(EOF + free + puts + BUFSIZ, 110);
    return 0;
}
'

# 17. Debug-mode OOB slice traps instead of silently clamping
run_expect_trap "codegen_oob_slice_traps_in_debug" '
proc main(): c_int {
    let empty: []u8 = [];
    let bad = empty[5..10];
    let _ = bad;
    return 0;
}
'

# 18. Signed right shift portability & in_const wrapping
run_expect_ok "codegen_signed_shift_and_const_wrap" '
const NEG_SHIFT: i32 = -16 >> 2;
proc main(): c_int {
    @assert_eq(NEG_SHIFT, -4);
    mut v: i32 = -16;
    mut s: i32 = 2;
    @assert_eq(v >> s, -4);
    return 0;
}
'

# 19. #test failure unwinds defer cleanly (no longjmp skip)
cat > "$WORK/test_defer_unwind.tnc" << 'EOF'
mut g_cleaned: i32 = 0;

#test "failing test still runs defer"
proc t_fail(): void {
    defer g_cleaned = 1;
    @assert(false);
}

#test "subsequent test observes defer cleanup"
proc t_check(): void {
    @assert_eq(g_cleaned, 1);
}
EOF
"$BIN" test "$WORK/test_defer_unwind.tnc" > "$WORK/test_defer_unwind.log" 2>&1
if grep -q "1/2 passed, 1 failed" "$WORK/test_defer_unwind.log"; then
    ok "codegen_test_defer_unwinds_on_fail"
else
    bad "codegen_test_defer_unwinds_on_fail" "$WORK/test_defer_unwind.log"
fi

# 20. CLI: tinoc run -o mybin (bare filename without /) runs ./mybin instead of searching PATH
mkdir -p "$WORK/run_bare"
cat > "$WORK/run_bare/hello.tnc" << 'EOF'
proc main(): c_int {
    return 0;
}
EOF
if (
    cd "$WORK/run_bare"
    "$BIN" run hello.tnc -o bare_output_bin > "$WORK/run_bare.log" 2>&1
); then
    ok "cli_run_bare_output_name"
else
    bad "cli_run_bare_output_name" "$WORK/run_bare.log"
fi

# 21. Security: install.sh --prefix "$ROOT_DIR" blocks destructive self-deletion
if sh "$ROOT_DIR/install.sh" --prefix "$ROOT_DIR" > "$WORK/install_guard.log" 2>&1; then
    bad "security_install_self_delete_guard (expected non-zero exit)" "$WORK/install_guard.log"
else
    ok "security_install_self_delete_guard"
fi

# 22. Formatter regressions: []proc, "abc"[0]*2, if x == Point{}
cat > "$WORK/fmt_reg.tnc" << 'EOF'
struct Point {
    x: i32;
}

proc main(): c_int {
    let fns: []proc(i32): i32 = [];
    let _a = fns;
    let c: u8 = "abc"[0] * 2;
    let _b = c;
    let x = Point { .x = 0 };
    if x.x == (Point { .x = 0 }).x {
        return 0;
    }
    return 0;
}
EOF
if "$BIN" fmt --check "$WORK/fmt_reg.tnc" > "$WORK/fmt_reg.log" 2>&1 && "$BIN" check "$WORK/fmt_reg.tnc" >> "$WORK/fmt_reg.log" 2>&1; then
    ok "fmt_regressions_idempotent_and_valid"
else
    bad "fmt_regressions_idempotent_and_valid" "$WORK/fmt_reg.log"
fi

# 23. Relative 3-dot import (import ...root_mod;)
mkdir -p "$WORK/rel3/a/b/c"
cat > "$WORK/rel3/a/root_val.tnc" << 'EOF'
pub const VAL: i32 = 333;
EOF
cat > "$WORK/rel3/a/b/c/main.tnc" << 'EOF'
import ...root_val;
proc main(): c_int {
    @assert_eq(root_val.VAL, 333);
    return 0;
}
EOF
if "$BIN" build "$WORK/rel3/a/b/c/main.tnc" -o "$WORK/rel3_bin" > "$WORK/rel3.log" 2>&1 && "$WORK/rel3_bin" >> "$WORK/rel3.log" 2>&1; then
    ok "parser_relative_3dot_import"
else
    bad "parser_relative_3dot_import" "$WORK/rel3.log"
fi

# 24. Cross-module visibility bypass on @field() rejected
mkdir -p "$WORK/vis_field"
cat > "$WORK/vis_field/secret.tnc" << 'EOF'
pub struct Vault {
    pub open: i32;
    hidden: i32;
}
pub proc make(): Vault {
    return Vault { .open = 1, .hidden = 99 };
}
EOF
cat > "$WORK/vis_field/main.tnc" << 'EOF'
import .secret;
proc main(): c_int {
    let v = secret.make();
    let x = @field(v, "hidden");
    let _ = x;
    return 0;
}
EOF
if "$BIN" check "$WORK/vis_field/main.tnc" > "$WORK/vis_field.log" 2>&1; then
    bad "sema_at_field_visibility_check (expected rejection)" "$WORK/vis_field.log"
else
    ok "sema_at_field_visibility_check"
fi

echo "────────────────────────────────────────"
printf '  %d/%d passed (%d failed)\n' "$PASS" "$((PASS + FAIL))" "$FAIL"
[ "$FAIL" -eq 0 ]
