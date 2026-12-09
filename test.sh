#!/usr/bin/env sh
set -eu

CC="${CC:-clang}"
TINOC="${TINOC:-./out/tinoc}"
TMP_DIR="./out/test_tmp"

passed=0
failed=0

# Match build.c color handling (respects NO_COLOR and TTY)
if [ -t 1 ] && [ -z "${NO_COLOR:-}" ]; then
    C_RESET="$(printf '\033[0m')"
    C_BOLD="$(printf '\033[1m')"
    C_DIM="$(printf '\033[2m')"
    C_CYAN="$(printf '\033[36m')"
    C_GREEN="$(printf '\033[32m')"
    C_RED="$(printf '\033[1;31m')"
    C_YELLOW="$(printf '\033[33m')"
else
    C_RESET=""
    C_BOLD=""
    C_DIM=""
    C_CYAN=""
    C_GREEN=""
    C_RED=""
    C_YELLOW=""
fi

RULE="${C_DIM}────────────────────────────────────────${C_RESET}"

cleanup() {
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT

mkdir -p "$TMP_DIR"

printf "%s[test]%s %s▸%s building compiler...\n" "$C_CYAN" "$C_RESET" "$C_YELLOW" "$C_RESET"
./build.sh

printf "%s[test]%s %s▸%s running core C unit tests...\n" "$C_CYAN" "$C_RESET" "$C_YELLOW" "$C_RESET"
./build.sh test

compile_tnc() {
    src_file="$1"
    out_file="$2"
    shift 2
    "$TINOC" "$@" "$src_file" > "$out_file"
}

run_pass_test() {
    src="$1"
    expected_code="$2"
    shift 2
    name="$(printf '%s' "$src" | tr '/.' '__')"
    c_out="$TMP_DIR/${name}.c"
    bin_out="$TMP_DIR/${name}"

    if ! compile_tnc "$src" "$c_out" "$@" 2> "$TMP_DIR/${name}.err"; then
        printf "  %s✗%s %-34s %s(tinoc compile error)%s\n" "$C_RED" "$C_RESET" "$src" "$C_DIM" "$C_RESET"
        cat "$TMP_DIR/${name}.err" >&2
        failed=$((failed + 1))
        return
    fi

    if ! "$CC" -std=c23 -Wall -Wextra -Werror \
        -Wno-unused-variable -Wno-unused-const-variable -Wno-unused-but-set-variable -Wno-pointer-sign \
        "$c_out" -o "$bin_out" 2> "$TMP_DIR/${name}.cc.err"; then
        printf "  %s✗%s %-34s %s(C23 backend error)%s\n" "$C_RED" "$C_RESET" "$src" "$C_DIM" "$C_RESET"
        cat "$TMP_DIR/${name}.cc.err" >&2
        failed=$((failed + 1))
        return
    fi

    set +e
    "$bin_out"
    actual_code=$?
    set -e

    if [ "$actual_code" -eq "$expected_code" ]; then
        printf "  %s✓%s %-34s %sexit %d%s\n" "$C_GREEN" "$C_RESET" "$src" "$C_DIM" "$actual_code" "$C_RESET"
        passed=$((passed + 1))
    else
        printf "  %s✗%s %-34s %sexpected %d, got %d%s\n" "$C_RED" "$C_RESET" "$src" "$C_DIM" "$expected_code" "$actual_code" "$C_RESET"
        failed=$((failed + 1))
    fi
}

run_fail_test() {
    name="$1"
    code="$2"

    if "$TINOC" -e "$code" > /dev/null 2>&1; then
        printf "  %s✗%s %-34s %s(unexpectedly compiled)%s\n" "$C_RED" "$C_RESET" "neg:$name" "$C_DIM" "$C_RESET"
        failed=$((failed + 1))
    else
        printf "  %s✓%s %-34s %srejected%s\n" "$C_GREEN" "$C_RESET" "neg:$name" "$C_DIM" "$C_RESET"
        passed=$((passed + 1))
    fi
}

printf "\n%stinoc%s %s▸%s integration test suite\n" "$C_BOLD" "$C_RESET" "$C_CYAN" "$C_RESET"
printf "%s\n" "$RULE"
run_pass_test "tests/test1.tnc" 12
run_pass_test "tests/test_compound_assign.tnc" 0
run_pass_test "tests/test_preludes.tnc" 0
run_pass_test "tests/test_audit_fixes1.tnc" 0
run_pass_test "syntax/main_proc.tnc" 0
run_pass_test "syntax/primitives.tnc" 0
run_pass_test "syntax/variables.tnc" 133
run_pass_test "tests/test_control_flow.tnc" 0
run_pass_test "tests/test_pointers_refs.tnc" 0
run_pass_test "syntax/structs_enums.tnc" 0
run_pass_test "tests/test_structs_enums.tnc" 0
run_pass_test "syntax/arrays_slices.tnc" 0
run_pass_test "tests/test_arrays_slices.tnc" 0
run_pass_test "tests/test_tags.tnc" 0
run_pass_test "tests/test_modules.tnc" 0
run_pass_test "tests/mod_basic/main.tnc" 0
run_pass_test "tests/mod_grouped_reexport/main.tnc" 0
run_pass_test "tests/mod_std/main.tnc" 0 -std=tests/fake_std
run_pass_test "tests/test_selfhost_prep.tnc" 0

run_build_test() {
    src="$1"
    expected_code="$2"
    shift 2
    name="$(printf '%s' "$src" | tr '/.' '__')"
    bin_out="$TMP_DIR/${name}"

    if ! "$TINOC" build --no-cache -q "$@" "$src" -o "$bin_out" 2> "$TMP_DIR/${name}.err"; then
        printf "  %s✗%s %-34s %s(tinoc build error)%s\n" "$C_RED" "$C_RESET" "$src" "$C_DIM" "$C_RESET"
        cat "$TMP_DIR/${name}.err" >&2
        failed=$((failed + 1))
        return
    fi

    set +e
    "$bin_out"
    actual_code=$?
    set -e

    if [ "$actual_code" -eq "$expected_code" ]; then
        printf "  %s✓%s %-34s %sexit %d%s\n" "$C_GREEN" "$C_RESET" "$src" "$C_DIM" "$actual_code" "$C_RESET"
        passed=$((passed + 1))
    else
        printf "  %s✗%s %-34s %sexpected %d, got %d%s\n" "$C_RED" "$C_RESET" "$src" "$C_DIM" "$expected_code" "$actual_code" "$C_RESET"
        failed=$((failed + 1))
    fi
}

run_build_test "tests/c_interop/main.tnc" 0
run_build_test "examples/std_fs.tnc" 0 -std=std
run_build_test "examples/std_mem.tnc" 0 -std=std
run_build_test "examples/std_string.tnc" 0 -std=std
run_build_test "examples/std_io.tnc" 0 -std=std
run_build_test "examples/std_os.tnc" 0 -std=std
run_pass_test "tests/test_new_features.tnc" 0 -std=std
run_build_test "tests/test_new_features.tnc" 0 --release -std=std
run_build_test "tests/unit_suite.tnc" 77
run_pass_test "syntax/generics.tnc" 0 -std=std
run_build_test "syntax/generics.tnc" 0 --release -std=std

# Strict ISO C11 compliance checks (`-std=c11 -pedantic -Wall -Wextra -Werror`)
run_c11_pedantic_test() {
    src="$1"
    shift
    name="$(printf '%s' "$src" | tr '/.' '__')"
    c_out="$TMP_DIR/${name}_c11.c"
    bin_out="$TMP_DIR/${name}_c11"

    if ! compile_tnc "$src" "$c_out" "$@" 2> "$TMP_DIR/${name}_c11.err"; then
        printf "  %s✗%s %-34s %s(tinoc compile error)%s\n" "$C_RED" "$C_RESET" "c11:$src" "$C_DIM" "$C_RESET"
        cat "$TMP_DIR/${name}_c11.err" >&2
        failed=$((failed + 1))
        return
    fi

    if ! "$CC" -std=c11 -pedantic -Wall -Wextra -Werror \
        -Wno-unused-variable -Wno-unused-const-variable -Wno-unused-but-set-variable -Wno-pointer-sign \
        "$c_out" -o "$bin_out" 2> "$TMP_DIR/${name}_c11.cc.err"; then
        printf "  %s✗%s %-34s %s(C11 pedantic error)%s\n" "$C_RED" "$C_RESET" "c11:$src" "$C_DIM" "$C_RESET"
        cat "$TMP_DIR/${name}_c11.cc.err" >&2
        failed=$((failed + 1))
        return
    fi

    set +e
    "$bin_out" > /dev/null
    actual_code=$?
    set -e

    if [ "$actual_code" -eq 0 ]; then
        printf "  %s✓%s %-34s %sC11 pedantic ok%s\n" "$C_GREEN" "$C_RESET" "c11:$src" "$C_DIM" "$C_RESET"
        passed=$((passed + 1))
    else
        printf "  %s✗%s %-34s %sexit %d%s\n" "$C_RED" "$C_RESET" "c11:$src" "$C_DIM" "$actual_code" "$C_RESET"
        failed=$((failed + 1))
    fi
}

printf "\n%stinoc%s %s▸%s C11 strict compliance & JIT / #test runner suite\n" "$C_BOLD" "$C_RESET" "$C_CYAN" "$C_RESET"
printf "%s\n" "$RULE"
run_c11_pedantic_test "tests/test_new_features.tnc" -std=std
run_c11_pedantic_test "tests/test_structs_enums.tnc"
run_c11_pedantic_test "tests/test_arrays_slices.tnc"
run_c11_pedantic_test "tests/test_control_flow.tnc"
run_c11_pedantic_test "tests/test_pointers_refs.tnc"
run_c11_pedantic_test "tests/test_preludes.tnc"
run_c11_pedantic_test "tests/test_tags.tnc"
run_c11_pedantic_test "tests/defer_test.tnc"
run_c11_pedantic_test "tests/error_enum_test.tnc"
run_c11_pedantic_test "tests/error_handling_test.tnc"
run_c11_pedantic_test "syntax/generics.tnc" -std=std

run_cli_expect() {
    label="$1"
    expected_code="$2"
    needle="$3"
    shift 3
    out_log="$TMP_DIR/cli_$(printf '%s' "$label" | tr ' /:' '___').log"

    set +e
    "$TINOC" "$@" > "$out_log" 2>&1
    actual_code=$?
    set -e

    if [ "$actual_code" -ne "$expected_code" ]; then
        printf "  %s✗%s %-34s %sexpected exit %d, got %d%s\n" "$C_RED" "$C_RESET" "$label" "$C_DIM" "$expected_code" "$actual_code" "$C_RESET"
        cat "$out_log" >&2
        failed=$((failed + 1))
        return
    fi

    if [ -n "$needle" ] && ! grep -Fq "$needle" "$out_log"; then
        printf "  %s✗%s %-34s %smissing '%s'%s\n" "$C_RED" "$C_RESET" "$label" "$C_DIM" "$needle" "$C_RESET"
        cat "$out_log" >&2
        failed=$((failed + 1))
        return
    fi

    printf "  %s✓%s %-34s %sexit %d%s\n" "$C_GREEN" "$C_RESET" "$label" "$C_DIM" "$actual_code" "$C_RESET"
    passed=$((passed + 1))
}

run_cli_expect "jit:test1" 12 "" run -q tests/test1.tnc
run_cli_expect "jit:variables" 133 "" run -q syntax/variables.tnc
run_cli_expect "jit:new_features" 0 "" run -q -std=std tests/test_new_features.tnc
run_cli_expect "jit:std_string" 0 "" run -q -std=std examples/std_string.tnc
run_cli_expect "jit:generics" 0 "" run -q -std=std syntax/generics.tnc
run_cli_expect "check:new_features" 0 "ok" check -std=std tests/test_new_features.tnc
run_cli_expect "check:unit_suite" 0 "ok" check tests/unit_suite.tnc
run_cli_expect "test:unit_suite_jit" 0 "5/5 passed" test tests/unit_suite.tnc
run_cli_expect "test:unit_suite_filter" 0 "1/1 passed" test tests/unit_suite.tnc --filter concat
run_cli_expect "test:unit_suite_clang" 0 "5/5 passed" test --no-cache --cc "$CC" tests/unit_suite.tnc
run_cli_expect "test:unit_fail_continues" 1 "1/4 passed, 3 failed" test tests/unit_fail_suite.tnc

printf "\n%stinoc%s %s▸%s negative diagnostic suite\n" "$C_BOLD" "$C_RESET" "$C_CYAN" "$C_RESET"
printf "%s\n" "$RULE"
run_fail_test "immutable_compound" "proc main(): c_int { let x: i32 = 1; x += 2; return x; }"
run_fail_test "non_lvalue_assign" "proc main(): c_int { 1 += 2; return 0; }"
run_fail_test "float_mod_assign" "proc main(): c_int { mut f: f32 = 1.5; f %= 0.5; return 0; }"
run_fail_test "float_bit_assign" "proc main(): c_int { mut f: f64 = 1.0; f |= 1.0; return 0; }"
run_fail_test "char_unary_neg" "proc main(): c_int { let c: char = 'A'; let n = -c; return 0; }"
run_fail_test "unknown_prelude" "proc main(): c_int { let x = @nope(1); return 0; }"
run_fail_test "bitcast_size_err" "proc main(): c_int { let f: f32 = 1.0; let x = @bit_cast(u64, f); return 0; }"
run_fail_test "abs_unsigned_err" "proc main(): c_int { let u: u32 = 5; let x = @abs(u); return 0; }"
run_fail_test "cast_void_err" "proc main(): c_int { let x = @cast(void, 1); return 0; }"
run_fail_test "size_of_void_err" "proc main(): c_int { let x = @size_of(void); return 0; }"
run_fail_test "local_const_cstr" "proc main(): c_int { const c: c_str = \"a\"; const b: bool = c == nullptr; return 0; }"
run_fail_test "shadow_proc_local" "proc foo(): i32 { return 1; } proc main(): c_int { let foo: i32 = 2; return foo; }"
run_fail_test "shadow_proc_param" "proc foo(): i32 { return 1; } proc bar(foo: i32): i32 { return foo; } proc main(): c_int { return bar(1); }"
run_fail_test "unary_pos_str" "proc main(): c_int { let s = +\"hi\"; return 0; }"
run_fail_test "unary_pos_lvalue" "proc main(): c_int { mut x: i32 = 1; +x = 2; return x; }"
run_fail_test "div_by_zero_const" "const X: i32 = 1 / 0; proc main(): c_int { return X; }"
run_fail_test "mod_by_zero_lit" "proc main(): c_int { let x: i32 = 5 % 0; return x; }"
run_fail_test "shift_widens_rhs" "proc main(): c_int { let b: u8 = 1; let s: u64 = 2; let y: u64 = b << s; return 0; }"
run_fail_test "range_capture_immut" "proc main(): c_int { for 0..5 -> i { i = 1; } return 0; }"
run_fail_test "range_type_mismatch" "proc main(): c_int { let a: u8 = 0; let b: i32 = 5; for a..b -> i { } return 0; }"
run_fail_test "switch_dup_case" "proc main(): c_int { const A: i32 = 2; switch 1 { 2 => return 1; A => return 2; else => return 0; } }"
run_fail_test "switch_else_not_last" "proc main(): c_int { switch 1 { else => return 0; 1 => return 1; } }"
run_fail_test "switch_break_no_loop" "proc main(): c_int { switch 1 { 1 => break; else => {} } return 0; }"
run_fail_test "switch_non_const_case" "proc main(): c_int { let k: i32 = 1; switch 1 { k => return 1; else => return 0; } }"
run_fail_test "switch_str_scrutinee" "proc main(): c_int { switch \"hi\" { else => return 0; } }"
run_fail_test "loop_with_break_no_ret" "proc f(): i32 { loop { break; } } proc main(): c_int { return f(); }"
run_fail_test "mixed_sign_lt" "proc main(): c_int { let a: i32 = -1; let b: u32 = 1; if a < b { return 1; } return 0; }"
run_fail_test "mixed_sign_eq" "proc main(): c_int { let a: i32 = 1; let b: u32 = 1; if a == b { return 1; } return 0; }"
run_fail_test "mixed_sign_min" "proc main(): c_int { let a: i32 = -1; let b: u32 = 5; let m = @min(a, b); return 0; }"
run_fail_test "shift_neg_lit" "proc main(): c_int { let x: i32 = 1 << -1; return x; }"
run_fail_test "shift_overflow_lit" "proc main(): c_int { mut b: u8 = 1; b <<= 8; return 0; }"
run_fail_test "div_assign_zero" "proc main(): c_int { mut x: i32 = 5; x /= 0; return x; }"
run_fail_test "mod_assign_zero" "proc main(): c_int { mut x: i32 = 5; x %= 0; return x; }"
run_fail_test "bitcast_bool_err" "proc main(): c_int { let x: u8 = 2; let b = @bit_cast(bool, x); return 0; }"
run_fail_test "ref_nullptr_init" "proc main(): c_int { let r: &i32 = nullptr; return 0; }"
run_fail_test "ref_nullptr_cmp" "proc main(): c_int { let x: i32 = 1; let r = &x; if r == nullptr { return 1; } return 0; }"
run_fail_test "mut_ref_to_let" "proc main(): c_int { let x: i32 = 1; let r = &mut x; return 0; }"
run_fail_test "mut_ptr_to_let" "proc main(): c_int { let x: i32 = 1; let p = &raw mut x; return 0; }"
run_fail_test "deref_ptr_on_ref" "proc main(): c_int { let x: i32 = 1; let r = &x; return r.*; }"
run_fail_test "deref_ref_on_ptr" "proc main(): c_int { let x: i32 = 1; let p = &raw x; return p.&; }"
run_fail_test "assign_immut_ref_deref" "proc main(): c_int { let x: i32 = 1; let r: &i32 .= x; r.& = 2; return 0; }"
run_fail_test "assign_immut_ptr_deref" "proc main(): c_int { let x: i32 = 1; let p: *i32 .= x; p.* = 2; return 0; }"
run_fail_test "addr_sugar_no_type" "proc main(): c_int { let x: i32 = 1; let r .= x; return 0; }"
run_fail_test "addr_sugar_non_ptr" "proc main(): c_int { let x: i32 = 1; let y: i32 .= x; return 0; }"
run_fail_test "addr_sugar_mut_on_let" "proc main(): c_int { let x: i32 = 1; let r: &mut i32 .= x; return 0; }"
run_fail_test "addr_sugar_temp" "proc main(): c_int { let r: &i32 .= 1 + 2; return 0; }"

run_fail_test "addr_of_temp" "proc main(): c_int { let r = &(1 + 2); return 0; }"
run_fail_test "deref_void_ptr" "proc main(): c_int { let x: i32 = 1; let p: *void = @cast(*void, &raw x); let v = p.*; return 0; }"
run_fail_test "ref_to_void" "proc f(r: &void): void {} proc main(): c_int { return 0; }"
run_fail_test "struct_unknown_field" "struct S { x: i32; } proc main(): c_int { let s = S { .y = 1 }; return 0; }"
run_fail_test "struct_dup_field_init" "struct S { x: i32; } proc main(): c_int { let s = S { .x = 1, .x = 2 }; return 0; }"
run_fail_test "struct_immut_field_assign" "struct S { x: i32; } proc main(): c_int { let s = S { .x = 1 }; s.x = 2; return 0; }"
run_fail_test "struct_ref_zero_init" "struct R { p: &i32; } proc main(): c_int { let r: R = .{}; return 0; }"
run_fail_test "struct_self_by_value" "struct Bad { next: Bad; } proc main(): c_int { return 0; }"
run_fail_test "struct_anon_no_context" "proc main(): c_int { let x = .{ .a = 1 }; return 0; }"
run_fail_test "enum_dup_variant" "enum E { A, A } proc main(): c_int { return 0; }"
run_fail_test "enum_int_mix" "enum E { A, B } proc main(): c_int { let e = E.A; if e == 0 { return 1; } return 0; }"
run_fail_test "enum_dot_no_context" "enum E { A } proc main(): c_int { let x = .A; return 0; }"
run_fail_test "type_alias_cycle" "type A = B; type B = A; proc main(): c_int { return 0; }"
run_fail_test "array_len_mismatch" "proc main(): c_int { let a: [3]i32 = [1, 2]; return 0; }"
run_fail_test "array_non_const_len" "proc main(): c_int { let n: usize = 3; let a: [n]i32 = .{}; return 0; }"
run_fail_test "array_immut_index_assign" "proc main(): c_int { let a: [2]i32 = [1, 2]; a[0] = 3; return 0; }"
run_fail_test "slice_mut_from_immut" "proc main(): c_int { let a: [2]i32 = [1, 2]; let s: []mut i32 = a[..]; return 0; }"
run_fail_test "slice_immut_write" "proc f(s: []i32): void { s[0] = 1; } proc main(): c_int { return 0; }"
run_fail_test "str_index_write" "proc main(): c_int { mut s: str = \"hi\"; s[0] = 65; return 0; }"
run_fail_test "for_slice_capture_immut" "proc main(): c_int { let a: [2]i32 = [1, 2]; for a -> x { x = 5; } return 0; }"
run_fail_test "align_non_pow2" "#align 3 struct S { x: i32; } proc main(): c_int { return 0; }"
run_fail_test "align_on_proc" "#align 16 proc f(): void {} proc main(): c_int { return 0; }"
run_fail_test "cname_empty" "#cname \"\" proc f(): void {} proc main(): c_int { return 0; }"
run_fail_test "temp_array_ptr" "proc main(): c_int { let p = [1, 2].ptr; return 0; }"
run_fail_test "opaque_by_val" "extern <stdio.h> { struct FILE; } proc f(x: FILE): void {} proc main(): c_int { return 0; }"
run_fail_test "opaque_size_of" "extern <stdio.h> { struct FILE; } proc main(): c_int { let n = @size_of(FILE); return 0; }"
run_fail_test "opaque_deref" "extern <stdio.h> { struct FILE; } proc f(p: *FILE): void { let x = p.*; } proc main(): c_int { return 0; }"
run_fail_test "mptr_open_slice" "proc f(p: [*]i32): []i32 { return p[0..]; } proc main(): c_int { return 0; }"
run_fail_test "mptr_immut_write" "proc f(p: [*]i32): void { p[0] = 1; } proc main(): c_int { return 0; }"
run_fail_test "c_import_no_type" "extern import c { <errno.h>; } proc main(): c_int { let e = c.errno; return 0; }"
# run_fail_test "variadic_non_extern" "proc f(a: i32, ...): void {} proc main(): c_int { return 0; }"
run_fail_test "main_bad_params" "proc main(x: i32): c_int { return x; }"
run_fail_test "str_to_mut_slice" "proc main(): c_int { let s: str = \"hi\"; let b = @cast([]mut u8, s); return 0; }"
run_fail_test "cstr_index_write" "proc main(): c_int { let cs: c_str = \"hi\"; cs[0] = 'x'; return 0; }"

run_fail_file_test() {
    name="$1"
    src="$2"
    shift 2

    if "$TINOC" "$@" "$src" > /dev/null 2>&1; then
        printf "  %s✗%s %-34s %s(unexpectedly compiled)%s\n" "$C_RED" "$C_RESET" "neg:$name" "$C_DIM" "$C_RESET"
        failed=$((failed + 1))
    else
        printf "  %s✓%s %-34s %srejected%s\n" "$C_GREEN" "$C_RESET" "neg:$name" "$C_DIM" "$C_RESET"
        passed=$((passed + 1))
    fi
}

run_fail_file_test "mod_priv_fn" "tests/mod_neg/bad_priv_fn.tnc"
run_fail_file_test "mod_priv_field_read" "tests/mod_neg/bad_priv_field_read.tnc"
run_fail_file_test "mod_priv_field_init" "tests/mod_neg/bad_priv_field_init.tnc"
run_fail_file_test "mod_std_pkg_leak" "tests/mod_neg/bad_std_pkg_leak.tnc" -std=tests/fake_std
run_fail_file_test "mod_std_no_flag" "tests/mod_neg/bad_std_no_flag.tnc"
run_fail_file_test "mod_import_cycle" "tests/mod_neg/bad_cycle.tnc"

run_diag_test() {
    name="$1"
    code="$2"
    needle="$3"
    err_out="$TMP_DIR/diag_${name}.err"

    if "$TINOC" -e "$code" > /dev/null 2> "$err_out"; then
        printf "  %s✗%s %-34s %s(unexpectedly compiled)%s\n" "$C_RED" "$C_RESET" "diag:$name" "$C_DIM" "$C_RESET"
        failed=$((failed + 1))
        return
    fi

    if grep -Fq "$needle" "$err_out"; then
        printf "  %s✓%s %-34s %smatched hint%s\n" "$C_GREEN" "$C_RESET" "diag:$name" "$C_DIM" "$C_RESET"
        passed=$((passed + 1))
    else
        printf "  %s✗%s %-34s %smissing '%s'%s\n" "$C_RED" "$C_RESET" "diag:$name" "$C_DIM" "$needle" "$C_RESET"
        cat "$err_out" >&2
        failed=$((failed + 1))
    fi
}

run_diag_test "typo_var" "proc main(): c_int { let counter: i32 = 1; return countr; }" "did you mean 'counter'?"
run_diag_test "typo_proc" "proc helper(): i32 { return 1; } proc main(): c_int { return helpr(); }" "did you mean 'helper()'?"
run_diag_test "typo_prelude" "proc main(): c_int { let n = @sizeof(i32); return 0; }" "did you mean '@size_of'?"
run_diag_test "alias_int" "proc main(): c_int { let x: int = 1; return 0; }" "use 'i32'"
run_diag_test "habit_and" "proc main(): c_int { if true && false { return 1; } return 0; }" "use 'and' instead of '&&'"
run_diag_test "habit_fn" "fn main(): c_int { return 0; }" "use 'proc' instead of 'fn'"
run_diag_test "mut_param" "proc f(a: i32): i32 { a = 2; return a; } proc main(): c_int { return f(1); }" "parameters are immutable"
run_diag_test "cast_help" "proc main(): c_int { let n: usize = 5; let x: i32 = n; return x; }" "@cast(i32, ...)"

# === defer tests ===
run_pass_test "tests/defer_test.tnc" 0
run_diag_test "defer_return" "proc main(): i32 { defer { return 1; } return 0; }" "'return' is not allowed inside 'defer'"
run_diag_test "defer_break" "proc main(): i32 { loop { defer { break; } break; } return 0; }" "'break' outside of loop"
run_diag_test "defer_continue" "proc main(): i32 { loop { defer { continue; } break; } return 0; }" "cannot 'continue' out of a 'defer' block"

# === error enum & E!T tests (Phase 2A) ===
run_pass_test "tests/error_enum_test.tnc" 0
run_diag_test "err_non_error_enum" "enum Color { Red } proc f(): Color!i32 { return 1; } proc main(): i32 { return 0; }" "left side of '!' must be an error enum"
run_diag_test "err_zero_variant" "enum E : error { Bad = 0 } proc main(): i32 { return 0; }" "error enum variant cannot have value 0"
run_diag_test "err_name_non_error" "enum Color { Red } proc main(): i32 { let c: Color = .Red; let _s: str = @error_name(c); return 0; }" "@error_name expects an error enum value"

# === error handling tests (Phase 2B: try, catch, errdefer) ===
run_pass_test "tests/error_handling_test.tnc" 0
run_diag_test "err_unhandled" "enum E : error { Fail } proc f(): E!i32 { return 1; } proc main(): i32 { f(); return 0; }" "error union value must be handled"
run_diag_test "err_try_non_eu_proc" "enum E : error { Fail } proc f(): E!i32 { return 1; } proc main(): i32 { let _x: i32 = try f(); return 0; }" "'try' can only be used inside a procedure returning an error union"
run_diag_test "err_try_in_defer" "enum E : error { Fail } proc f(): E!void { return; } proc g(): E!void { defer { try f(); } } proc main(): i32 { return 0; }" "'try' is not allowed inside 'defer' or 'errdefer'"
run_diag_test "err_catch_no_diverge" "enum E : error { Fail } proc f(): E!i32 { return 1; } proc main(): i32 { let _x: i32 = f() catch { let _y: i32 = 1; }; return 0; }" "catch block for non-void error union must return, break, or continue"
run_diag_test "errdefer_non_eu_proc" "proc main(): i32 { errdefer { let _x: i32 = 1; } return 0; }" "'errdefer' can only be used inside a procedure returning an error union"

# === Phase 3A generics negative & diagnostic tests ===
run_fail_test "gen_missing_type_args" "struct Box(\$T) { v: \$T; } proc main(): c_int { let b: Box = .{}; return 0; }"
run_fail_test "gen_wrong_arg_count" "struct Pair(\$T, \$U) { a: \$T; b: \$U; } proc main(): c_int { let p: Pair(i32) = .{}; return 0; }"
run_fail_test "gen_non_generic_args" "struct S { x: i32; } proc main(): c_int { let s: S(i32) = .{}; return 0; }"
run_fail_test "gen_conflicting_T" "proc same(a: \$T, b: \$T): \$T { return a; } proc main(): c_int { let _x = same(1, \"hi\"); return 0; }"
run_fail_test "gen_unbound_ret_T" "proc bad(): \$T { return 0; } proc main(): c_int { let _x: i32 = bad(); return 0; }"
run_fail_test "gen_const_as_type" "struct Bad(\$N: usize) { x: \$N; } proc main(): c_int { let b: Bad(4) = .{}; return 0; }"
run_fail_test "gen_type_as_val" "proc bad(\$T): i32 { return \$T; } proc main(): c_int { return bad(i32); }"
run_fail_test "gen_non_const_N" "struct Buf(\$T, \$N: usize) { d: [\$N]\$T; } proc main(): c_int { mut n: usize = 4; let b: Buf(u8, n) = .{}; return 0; }"
run_diag_test "gen_conflict_hint" "proc same(a: \$T, b: \$T): void {} proc main(): c_int { let a: i32 = 1; let b: u32 = 2; same(a, b); return 0; }" "generic type argument mismatch"

run_diag_test "gen_missing_args_hint" "struct Box(\$T) { v: \$T; } proc main(): c_int { let b: Box = .{}; return 0; }" "requires type arguments"
run_diag_test "gen_unbound_hint" "proc bad(x: i32): \$U { return x; } proc main(): c_int { let _y: i32 = bad(1); return 0; }" "unbound generic type parameter"

run_pass_test "tests/test_generics_3b.tnc" 0
run_c11_pedantic_test "tests/test_generics_3b.tnc"
run_cli_expect "test:generics_3b_jit" 0 "2/2 passed" test tests/test_generics_3b.tnc
run_diag_test "gen_where_fail" "const Num(\$T): bool = @is_int(\$T); proc f(x: \$T): \$T where Num(\$T) { return x; } proc main(): c_int { let _s = f(\"no\"); return 0; }" "constraint 'Num(\$T)' not satisfied"
run_diag_test "gen_compile_err" "proc f(x: \$T): void { when @is_int(\$T) {} else { @compile_error(\"bad type\"); } } proc main(): c_int { f(\"no\"); return 0; }" "compile error: bad type"
run_diag_test "gen_has_field_fail" "struct S { a: i32; } proc f(x: \$T): void where @has_field(\$T, \"id\") {} proc main(): c_int { let s = S { .a = 1 }; f(s); return 0; }" "constraint '@has_field(\$T, \"id\")' not satisfied"

# === formatter idempotency tests ===
run_fmt_test() {
    name="$1"
    src="$2"
    style="$3"
    fmt_out="$TMP_DIR/fmt_${name}_${style}.tnc"

    if "$TINOC" fmt --style="$style" --stdin < "$src" > "$fmt_out" 2> "$TMP_DIR/fmt_${name}.err" &&
        "$TINOC" fmt --style="$style" --stdin --check < "$fmt_out" > /dev/null 2>> "$TMP_DIR/fmt_${name}.err"; then
        printf "  %s✓%s %-34s %s%s ok%s\n" "$C_GREEN" "$C_RESET" "fmt:$name" "$C_DIM" "$style" "$C_RESET"
        passed=$((passed + 1))
    else
        printf "  %s✗%s %-34s %s%s failed%s\n" "$C_RED" "$C_RESET" "fmt:$name" "$C_DIM" "$style" "$C_RESET"
        cat "$TMP_DIR/fmt_${name}.err" >&2
        failed=$((failed + 1))
    fi
}

# === string concat (++), [], [val; N], #test, & @assert_eq negative tests ===
run_fail_test "concat_non_str_lhs" "proc main(): c_int { let s = 1 ++ \"a\"; return 0; }"
run_fail_test "concat_non_str_rhs" "proc main(): c_int { let s = \"a\" ++ 2; return 0; }"
run_fail_test "concat_runtime_let" "proc f(a: str): str { return a ++ \"!\"; } proc main(): c_int { return 0; }"
run_fail_test "concat_runtime_mut" "proc main(): c_int { mut a: str = \"hi\"; let b = a ++ \"!\"; return 0; }"
run_fail_test "concat_compound_op" "proc main(): c_int { mut a: str = \"hi\"; a ++= \"!\"; return 0; }"
run_fail_test "str_plus_str_err" "proc main(): c_int { let s = \"a\" + \"b\"; return 0; }"
run_fail_test "empty_arr_no_context" "proc main(): c_int { let x = []; return 0; }"
run_fail_test "empty_arr_ref_elem" "proc main(): c_int { let x: [2]&i32 = []; return 0; }"
run_fail_test "empty_arr_on_struct" "struct S { x: i32; } proc main(): c_int { let s: S = []; return 0; }"
run_fail_test "brace_zero_on_array" "proc main(): c_int { let a: [2]i32 = .{}; return 0; }"
run_fail_test "empty_slice_let_reassign" "proc main(): c_int { let s: []mut i32 = []; s = []; return 0; }"
run_fail_test "repeat_non_const_len" "proc main(): c_int { mut n: usize = 3; let a = [1; n]; return 0; }"
run_fail_test "repeat_zero_len" "proc main(): c_int { let a = [1; 0]; return 0; }"
run_fail_test "repeat_neg_len" "proc main(): c_int { let a = [1; -2]; return 0; }"
run_fail_test "repeat_float_len" "proc main(): c_int { let a = [1; 2.5]; return 0; }"
run_fail_test "repeat_bool_len" "proc main(): c_int { let a = [1; true]; return 0; }"
run_fail_test "repeat_elem_mismatch" "proc main(): c_int { let a: [3]u8 = [300; 3]; return 0; }"
run_fail_test "repeat_len_mismatch" "proc main(): c_int { let a: [4]i32 = [1; 3]; return 0; }"
run_fail_test "repeat_multi_semi" "proc main(): c_int { let a = [1; 2; 3]; return 0; }"
run_fail_test "repeat_missing_len" "proc main(): c_int { let a = [1; ]; return 0; }"
run_fail_test "test_tag_on_struct" "#test struct S { x: i32; } proc main(): c_int { return 0; }"
run_fail_test "test_tag_on_global" "#test const G: i32 = 1; proc main(): c_int { return 0; }"
run_fail_test "test_tag_on_main" "#test proc main(): c_int { return 0; }"
run_fail_test "test_tag_on_extern" "#test extern proc foo(): void; proc main(): c_int { return 0; }"
run_fail_test "test_tag_num_arg" "#test 123 proc t(): void {} proc main(): c_int { return 0; }"
run_fail_test "test_proc_with_params" "#test proc t(x: i32): void {} proc main(): c_int { return 0; }"
run_fail_test "test_proc_variadic" "#test proc t(...): void {} proc main(): c_int { return 0; }"
run_fail_test "test_proc_ret_i32" "#test proc t(): i32 { return 0; } proc main(): c_int { return 0; }"
run_fail_test "test_proc_ret_eu_i32" "enum E : error { A } #test proc t(): E!i32 { return 1; } proc main(): c_int { return 0; }"
run_fail_test "assert_eq_one_arg" "proc main(): c_int { @assert_eq(1); return 0; }"
run_fail_test "assert_eq_three_args" "proc main(): c_int { @assert_eq(1, 1, 1); return 0; }"
run_fail_test "assert_eq_type_mismatch" "proc main(): c_int { @assert_eq(1, \"1\"); return 0; }"
run_fail_test "assert_eq_mixed_sign" "proc main(): c_int { let a: i32 = 1; let b: u32 = 1; @assert_eq(a, b); return 0; }"
run_fail_test "assert_eq_void" "proc v(): void {} proc main(): c_int { @assert_eq(v(), v()); return 0; }"
run_fail_test "va_start_non_variadic" "proc f(): void { mut ap: va_list = .{}; @va_start(&mut ap); } proc main(): c_int { return 0; }"
run_fail_test "va_arg_promoted_u8" "proc f(n: i32, ...): void { mut ap: va_list = .{}; @va_start(&mut ap); let _x = @va_arg(u8, &mut ap); @va_end(&mut ap); } proc main(): c_int { return 0; }"
run_fail_test "va_arg_promoted_f32" "proc f(n: i32, ...): void { mut ap: va_list = .{}; @va_start(&mut ap); let _x = @va_arg(f32, &mut ap); @va_end(&mut ap); } proc main(): c_int { return 0; }"
run_fail_test "va_start_immut_ref" "proc f(n: i32, ...): void { let ap: va_list = .{}; @va_start(&ap); } proc main(): c_int { return 0; }"
run_fail_test "va_copy_immut_dst" "proc f(n: i32, ...): void { let dst: va_list = .{}; mut src: va_list = .{}; @va_copy(&dst, &mut src); } proc main(): c_int { return 0; }"
run_fail_test "enum_overflow_u8" "enum E : u8 { Big = 300 } proc main(): c_int { return 0; }"
run_fail_test "enum_neg_unsigned" "enum E : u32 { Neg = -1 } proc main(): c_int { return 0; }"
run_fail_test "const_str_in_switch" "const S: str = \"a\" ++ \"b\"; proc main(): c_int { switch S { else => return 0; } }"
run_fail_test "slice_empty_infer_call" "proc f(s: []u8): void {} proc g(): void { let x = []; f(x); } proc main(): c_int { return 0; }"
run_fail_test "repeat_struct_ref_zero" "struct R { r: &i32; } proc main(): c_int { let a: [2]R = []; return 0; }"
run_fail_test "assert_non_bool" "proc main(): c_int { @assert(\"hi\"); return 0; }"
run_fail_test "str_ptr_write" "proc main(): c_int { \"abc\".ptr[0] = 65; return 0; }"
run_fail_test "str_len_write" "proc main(): c_int { \"abc\".len = 10; return 0; }"
run_fail_test "test_tag_on_import" "#test import std.io; proc main(): c_int { return 0; }"

# === new feature diagnostic hint tests ===
run_diag_test "concat_non_const_hint" "proc f(s: str): str { return s ++ \"!\"; } proc main(): c_int { return 0; }" "'++' requires compile-time constant strings"
run_diag_test "concat_type_hint" "proc main(): c_int { let s = \"a\" ++ 1; return 0; }" "'++' requires 'str' operands"
run_diag_test "array_brace_hint" "proc main(): c_int { let a: [2]i32 = .{}; return 0; }" "use '[]' instead of '.{}' to zero-initialize an array"
run_diag_test "empty_arr_infer_hint" "proc main(): c_int { let a = []; return 0; }" "cannot infer array or slice type for '[]'"
run_diag_test "repeat_zero_hint" "proc main(): c_int { let a = [1; 0]; return 0; }" "array repeat count must be greater than zero"
run_diag_test "repeat_non_const_hint" "proc main(): c_int { mut n: usize = 2; let a = [1; n]; return 0; }" "array repeat count must be a compile-time integer constant"
run_diag_test "test_params_hint" "#test proc t(a: i32): void {} proc main(): c_int { return 0; }" "'#test' procedure cannot take parameters"
run_diag_test "test_ret_hint" "#test proc t(): i32 { return 0; } proc main(): c_int { return 0; }" "'#test' procedure must return 'void' or 'E!void'"
run_diag_test "test_main_hint" "#test proc main(): c_int { return 0; }" "cannot apply '#test' to 'main'"
run_diag_test "test_struct_hint" "#test struct S { x: i32; } proc main(): c_int { return 0; }" "'#test' is only valid on procedure declarations"
run_diag_test "assert_eq_sign_hint" "proc main(): c_int { let a: i32 = 1; let b: u32 = 1; @assert_eq(a, b); return 0; }" "@assert_eq cannot mix signed and unsigned integers"
run_diag_test "assert_eq_type_hint" "proc main(): c_int { @assert_eq(1, true); return 0; }" "@assert_eq operands must have compatible types"
run_diag_test "typo_assert_eq" "proc main(): c_int { @asserteq(1, 1); return 0; }" "did you mean '@assert_eq'?"

# === formatter idempotency tests ===
run_fmt_test "defer_modern" "tests/defer_test.tnc" "modern"
run_fmt_test "defer_classic" "tests/defer_test.tnc" "classic"
run_fmt_test "err_modern" "tests/error_handling_test.tnc" "modern"
run_fmt_test "err_classic" "tests/error_handling_test.tnc" "classic"
run_fmt_test "new_feat_modern" "tests/test_new_features.tnc" "modern"
run_fmt_test "new_feat_classic" "tests/test_new_features.tnc" "classic"
run_fmt_test "unit_suite_modern" "tests/unit_suite.tnc" "modern"
run_fmt_test "unit_suite_classic" "tests/unit_suite.tnc" "classic"
run_fmt_test "std_string_modern" "std/string.tnc" "modern"
run_fmt_test "std_vec_modern" "std/vec.tnc" "modern"
run_fmt_test "std_map_modern" "std/map.tnc" "modern"
run_fmt_test "std_io_modern" "std/io.tnc" "modern"
run_fmt_test "std_fs_modern" "std/fs.tnc" "modern"
run_fmt_test "std_os_modern" "std/os.tnc" "modern"
run_fmt_test "std_mem_modern" "std/mem.tnc" "modern"
run_fmt_test "generics" "syntax/generics.tnc" "modern"
run_fmt_test "generics_3b" "tests/test_generics_3b.tnc" "modern"
run_fmt_test "generics" "syntax/generics.tnc" "classic"
run_fmt_test "generics_3b" "tests/test_generics_3b.tnc" "classic"

total=$((passed + failed))
printf "%s\n" "$RULE"
if [ "$failed" -eq 0 ]; then
    printf "  %s%d/%d passed%s\n\n" "$C_GREEN" "$passed" "$total" "$C_RESET"
else
    printf "  %s%d passed, %d failed%s\n\n" "$C_RED" "$passed" "$failed" "$C_RESET"
    exit 1
fi
