#!/usr/bin/env sh
set -eu

CC="${CC:-clang}"
TINOC="${TINOC:-./out/tinoc}"
TINOC_STD="${TINOC_STD:-$PWD/std}"
export TINOC_STD
TMP_DIR="./out/test_tmp"
BUILD_MODE=""
SKIP_BUILD=0

for arg in "$@"; do
    case "$arg" in
        --release) BUILD_MODE="release" ;;
        --debug)   BUILD_MODE="" ;;
        --no-build) SKIP_BUILD=1 ;;
        -h|--help)
            printf "usage: ./test.sh [--release | --debug | --no-build]\n"
            exit 0
            ;;
        *)
            printf "error: unknown option '%s' (expected --release, --debug, or --no-build)\n" "$arg" >&2
            exit 1
            ;;
    esac
done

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

if [ "$SKIP_BUILD" -eq 0 ]; then
    printf "%s[test]%s %s▸%s building compiler...\n" "$C_CYAN" "$C_RESET" "$C_YELLOW" "$C_RESET"
    if [ -n "$BUILD_MODE" ]; then
        ./build.sh "$BUILD_MODE"
    else
        ./build.sh
    fi
fi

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
        "$c_out" -lm -o "$bin_out" 2> "$TMP_DIR/${name}.cc.err"; then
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
        "$c_out" -lm -o "$bin_out" 2> "$TMP_DIR/${name}_c11.cc.err"; then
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
run_fmt_test "std_collections_vec_modern" "std/collections/vec.tnc" "modern"
run_fmt_test "std_collections_hash_map_modern" "std/collections/hash_map.tnc" "modern"
run_fmt_test "std_io_modern" "std/io.tnc" "modern"
run_fmt_test "std_fs_modern" "std/fs.tnc" "modern"
run_fmt_test "std_os_modern" "std/os.tnc" "modern"
run_fmt_test "std_mem_modern" "std/mem.tnc" "modern"
run_fmt_test "generics" "syntax/generics.tnc" "modern"
run_fmt_test "generics_3b" "tests/test_generics_3b.tnc" "modern"
run_fmt_test "generics" "syntax/generics.tnc" "classic"
run_fmt_test "generics_3b" "tests/test_generics_3b.tnc" "classic"
run_fmt_test "assoc_recv_modern" "tests/test_associated_receiver_procs.tnc" "modern"
run_fmt_test "assoc_recv_classic" "tests/test_associated_receiver_procs.tnc" "classic"
run_fmt_test "mod_assoc_geo_modern" "tests/mod_assoc/geo.tnc" "modern"
run_fmt_test "mod_assoc_geo_classic" "tests/mod_assoc/geo.tnc" "classic"
run_fmt_test "mod_assoc_main_modern" "tests/mod_assoc/main.tnc" "modern"
run_fmt_test "mod_assoc_main_classic" "tests/mod_assoc/main.tnc" "classic"

# Verify receiver proc keeps space after `proc` while fn-ptr type keeps `proc(`
run_fmt_assoc_spacing_test() {
    tmpf="$TMP_DIR/fmt_assoc_spacing.tnc"
    fmt_out="$TMP_DIR/fmt_assoc_spacing_out.tnc"
    cat > "$tmpf" <<'TNC_EOF'
pub struct V {
    pub x: i32;
}

pub proc V.new(x: i32): V {
    return .{ .x = x };
}

pub proc(v: &mut V) apply(f: proc (a: i32): i32): void {
    v.&.x = f(v.&.x);
}
TNC_EOF
    if "$TINOC" fmt --style=modern --stdin < "$tmpf" > "$fmt_out" 2> "$TMP_DIR/fmt_assoc_spacing.err" &&
        "$TINOC" fmt --style=modern --stdin --check < "$fmt_out" > /dev/null 2>> "$TMP_DIR/fmt_assoc_spacing.err" &&
        grep -q "pub proc (v: &mut V) apply(f: proc(a: i32): i32): void {" "$fmt_out" &&
        grep -q "pub proc V.new(x: i32): V {" "$fmt_out"; then
        printf "  %s✓%s %-34s %s%s%s
" "$C_GREEN" "$C_RESET" "fmt:assoc_spacing" "$C_DIM" "modern ok" "$C_RESET"
        passed=$((passed + 1))
    else
        printf "  %s✗%s %-34s %s%s%s
" "$C_RED" "$C_RESET" "fmt:assoc_spacing" "$C_DIM" "failed" "$C_RESET"
        cat "$TMP_DIR/fmt_assoc_spacing.err" >&2
        failed=$((failed + 1))
    fi
}
run_fmt_assoc_spacing_test


# === Expanded Audit, Codegen, Stdlib, Formatter & Edge-Case Suite ===
printf "\n%stinoc%s %s▸%s audit, codegen, stdlib & formatter edge-case suite\n" "$C_BOLD" "$C_RESET" "$C_CYAN" "$C_RESET"
printf "%s\n" "$RULE"

# New comprehensive .tnc test files: pass (C23), C11 pedantic, build (debug + release), JIT, check, fmt (modern + classic)
run_pass_test "tests/test_codegen_edge_cases.tnc" 0
run_pass_test "tests/test_std_edge_cases.tnc" 0 -std=std
run_pass_test "tests/test_fmt_edge_cases.tnc" 0
run_pass_test "tests/test_audit_fixes2.tnc" 0

run_c11_pedantic_test "tests/test_codegen_edge_cases.tnc"
run_c11_pedantic_test "tests/test_std_edge_cases.tnc" -std=std
run_c11_pedantic_test "tests/test_fmt_edge_cases.tnc"
run_c11_pedantic_test "tests/test_audit_fixes2.tnc"
run_c11_pedantic_test "tests/test_audit_fixes1.tnc"
run_c11_pedantic_test "tests/test_compound_assign.tnc"
run_c11_pedantic_test "tests/test_selfhost_prep.tnc"
run_c11_pedantic_test "tests/test_modules.tnc"
run_c11_pedantic_test "tests/mod_basic/main.tnc"
run_c11_pedantic_test "tests/mod_grouped_reexport/main.tnc"

run_build_test "tests/test_codegen_edge_cases.tnc" 0
run_build_test "tests/test_codegen_edge_cases.tnc" 0 --release
run_build_test "tests/test_std_edge_cases.tnc" 0 -std=std
run_build_test "tests/test_std_edge_cases.tnc" 0 --release -std=std
run_build_test "tests/test_fmt_edge_cases.tnc" 0
run_build_test "tests/test_fmt_edge_cases.tnc" 0 --release
run_build_test "tests/test_audit_fixes2.tnc" 0
run_build_test "tests/test_audit_fixes2.tnc" 0 --release
run_build_test "tests/test_audit_fixes1.tnc" 0
run_build_test "tests/test_generics_3b.tnc" 0
run_build_test "tests/test_generics_3b.tnc" 0 --release

run_cli_expect "jit:codegen_edge_cases" 0 "" run -q tests/test_codegen_edge_cases.tnc
run_cli_expect "jit:std_edge_cases" 0 "" run -q -std=std tests/test_std_edge_cases.tnc
run_cli_expect "jit:fmt_edge_cases" 0 "" run -q tests/test_fmt_edge_cases.tnc
run_cli_expect "jit:audit_fixes2" 0 "" run -q tests/test_audit_fixes2.tnc
run_cli_expect "jit:audit_fixes1" 0 "" run -q tests/test_audit_fixes1.tnc
run_cli_expect "check:codegen_edge_cases" 0 "ok" check tests/test_codegen_edge_cases.tnc
run_cli_expect "check:std_edge_cases" 0 "ok" check -std=std tests/test_std_edge_cases.tnc
run_cli_expect "check:fmt_edge_cases" 0 "ok" check tests/test_fmt_edge_cases.tnc
run_cli_expect "check:audit_fixes2" 0 "ok" check tests/test_audit_fixes2.tnc

# Additional formatter idempotency checks
run_fmt_test "codegen_edge_modern" "tests/test_codegen_edge_cases.tnc" "modern"
run_fmt_test "codegen_edge_classic" "tests/test_codegen_edge_cases.tnc" "classic"
run_fmt_test "std_edge_modern" "tests/test_std_edge_cases.tnc" "modern"
run_fmt_test "std_edge_classic" "tests/test_std_edge_cases.tnc" "classic"
run_fmt_test "fmt_edge_modern" "tests/test_fmt_edge_cases.tnc" "modern"
run_fmt_test "fmt_edge_classic" "tests/test_fmt_edge_cases.tnc" "classic"
run_fmt_test "audit_fixes2_modern" "tests/test_audit_fixes2.tnc" "modern"
run_fmt_test "audit_fixes2_classic" "tests/test_audit_fixes2.tnc" "classic"
run_fmt_test "audit_fixes1_modern" "tests/test_audit_fixes1.tnc" "modern"
run_fmt_test "audit_fixes1_classic" "tests/test_audit_fixes1.tnc" "classic"
run_fmt_test "ctrl_flow_modern" "tests/test_control_flow.tnc" "modern"
run_fmt_test "ptr_refs_modern" "tests/test_pointers_refs.tnc" "modern"
run_fmt_test "structs_enums_modern" "tests/test_structs_enums.tnc" "modern"
run_fmt_test "arrays_slices_modern" "tests/test_arrays_slices.tnc" "modern"
run_fmt_test "preludes_modern" "tests/test_preludes.tnc" "modern"
run_fmt_test "std_math_modern" "std/math.tnc" "modern"
run_fmt_test "std_term_modern" "std/term.tnc" "modern"

# Formatter preservation & non-fusion verification tests
run_fmt_expect() {
    name="$1"
    input="$2"
    must_have="$3"
    must_not_have="$4"
    out_file="$TMP_DIR/fmtexp_${name}.tnc"

    if ! printf '%s\n' "$input" | "$TINOC" fmt --style=modern --stdin > "$out_file" 2> "$TMP_DIR/fmtexp_${name}.err"; then
        printf "  %s✗%s %-34s %s(fmt error)%s\n" "$C_RED" "$C_RESET" "fmtexp:$name" "$C_DIM" "$C_RESET"
        cat "$TMP_DIR/fmtexp_${name}.err" >&2
        failed=$((failed + 1))
        return
    fi

    if [ -n "$must_have" ] && ! grep -Fq -- "$must_have" "$out_file"; then
        printf "  %s✗%s %-34s %smissing '%s'%s\n" "$C_RED" "$C_RESET" "fmtexp:$name" "$C_DIM" "$must_have" "$C_RESET"
        cat "$out_file" >&2
        failed=$((failed + 1))
        return
    fi

    if [ -n "$must_not_have" ] && grep -Fq -- "$must_not_have" "$out_file"; then
        printf "  %s✗%s %-34s %sunexpected '%s'%s\n" "$C_RED" "$C_RESET" "fmtexp:$name" "$C_DIM" "$must_not_have" "$C_RESET"
        cat "$out_file" >&2
        failed=$((failed + 1))
        return
    fi

    printf "  %s✓%s %-34s %spreserved%s\n" "$C_GREEN" "$C_RESET" "fmtexp:$name" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
}

run_fmt_expect "struct_inline_comment" "struct Point { x: i32; } proc main(): c_int { let p = Point{ .x = 1 /* keep */ }; return 0; }" "/* keep */" ""
run_fmt_expect "unary_plus_no_fuse" "proc main(): c_int { let x: i32 = 1; let a = + +x; return a; }" "+ +x" "++x"
run_fmt_expect "unary_amp_no_fuse" "proc main(): c_int { let x: i32 = 1; let r = & &x; return 0; }" "& &x" "&&x"
run_fmt_expect "for3_struct_lit_preserve" "struct Point { x: i32; } proc main(): c_int { for mut p: Point = Point{ .x = 0 }; p.x < 3; p = .{ .x = p.x + 1 } {} return 0; }" "Point { .x = 0 }" ""
run_fmt_expect "index_mul_spacing" "proc main(): c_int { let arr: [2]i32 = [1, 2]; let m = arr[0] * 2; return m; }" "arr[0] * 2" "arr[0]*2"
run_fmt_expect "index_bitand_spacing" "proc main(): c_int { let arr: [2]i32 = [1, 2]; let n = arr[0] & 1; return n; }" "arr[0] & 1" "arr[0]&1"
run_fmt_expect "slice_ptr_type_tight" "proc f(s: []*i32): void {} proc main(): c_int { return 0; }" "[]*i32" "[] *i32"
run_fmt_expect "slice_ref_type_tight" "proc f(s: []&i32): void {} proc main(): c_int { return 0; }" "[]&i32" "[] &i32"

# Lexer & Parser negative / crash-resistance tests
run_fail_test "float_overflow_1e400" "proc main(): c_int { let f: f64 = 1e400; return 0; }"
run_fail_test "float_overflow_neg_1e400" "proc main(): c_int { let f: f64 = -1e400; return 0; }"
run_fail_test "float_trailing_uscore_exp" "proc main(): c_int { let f: f64 = 1_e5; return 0; }"
run_fail_test "float_trailing_uscore_frac" "proc main(): c_int { let f: f64 = 1.5_; return 0; }"
run_fail_test "float_leading_uscore_frac" "proc main(): c_int { let f: f64 = 1._5; return 0; }"
run_fail_test "float_uscore_after_exp" "proc main(): c_int { let f: f64 = 1e_5; return 0; }"
run_fail_test "float_missing_exp_digits" "proc main(): c_int { let f: f64 = 1e+; return 0; }"
run_fail_test "float_double_dot" "proc main(): c_int { let f: f64 = 1.2.3; return 0; }"
run_fail_test "int_hex_empty" "proc main(): c_int { let x = 0x; return 0; }"
run_fail_test "int_bin_bad_digit" "proc main(): c_int { let x = 0b102; return 0; }"
run_fail_test "int_oct_bad_digit" "proc main(): c_int { let x = 0o78; return 0; }"
run_fail_test "int_huge_overflow" "proc main(): c_int { let x: u64 = 99999999999999999999999999; return 0; }"
run_fail_test "char_empty_lit" "proc main(): c_int { let c: char = ''; return 0; }"
run_fail_test "char_multi_lit" "proc main(): c_int { let c: char = 'ab'; return 0; }"
run_fail_test "char_bad_hex_escape" "proc main(): c_int { let c: char = '\xZZ'; return 0; }"
run_fail_test "unclosed_string" "proc main(): c_int { let s = \"hello; return 0; }"
run_fail_test "unclosed_block_comment" "proc main(): c_int { /* oops return 0; }"
run_fail_test "opaque_generic_struct" "struct Foo(\$T); proc main(): c_int { return 0; }"
run_fail_test "if_cond_recovery_struct" "struct P { x: i32; } proc main(): c_int { if 1 + { } let p = P { .x = 1 }; return p.x; }"

# Deep expression nesting (600 levels) and deep block nesting (600 levels) rejected cleanly without crash
deep_open=""
deep_close=""
deep_bopen=""
deep_bclose=""
di=0
while [ "$di" -lt 600 ]; do
    deep_open="${deep_open}("
    deep_close="${deep_close})"
    deep_bopen="${deep_bopen}{"
    deep_bclose="${deep_bclose}}"
    di=$((di + 1))
done
run_fail_test "deep_expr_nesting_600" "proc main(): c_int { let x: i32 = ${deep_open}1${deep_close}; return x; }"
run_fail_test "deep_block_nesting_600" "proc main(): c_int ${deep_bopen} return 0; ${deep_bclose}"

# Cycle & recursion soundness tests
run_fail_test "mono_struct_cycle" "struct Loop(\$T) { x: Loop(\$T); } proc main(): c_int { let l: Loop(i32) = .{}; return 0; }"
run_fail_test "err_union_struct_cycle" "enum E : error { A } struct S { r: E!S; } proc main(): c_int { return 0; }"
run_fail_test "generic_alias_cycle" "type Loop(\$T) = Loop(\$T); proc main(): c_int { let x: Loop(i32) = 0; return 0; }"
run_fail_test "generic_alias_mutual_cycle" "type A(\$T) = B(\$T); type B(\$T) = A(\$T); proc main(): c_int { let x: A(i32) = 0; return 0; }"
run_fail_test "expanding_generic_struct" "struct Inf(\$T) { p: *Inf(*\$T); } proc main(): c_int { let x: Inf(i32) = .{}; return 0; }"
run_fail_test "generic_const_recursion" "const F(\$N: i32): i32 = F(\$N - 1); const X: i32 = F(5); proc main(): c_int { return X; }"
run_fail_test "mutual_struct_value_cycle" "struct A { b: B; } struct B { a: A; } proc main(): c_int { return 0; }"

# Non-null &T zero-init soundness tests
run_fail_test "nonnull_ref_in_arr_zero" "proc main(): c_int { let a: [2]&i32 = []; return 0; }"
run_fail_test "nonnull_ref_in_2d_arr_zero" "proc main(): c_int { let a: [2][2]&i32 = []; return 0; }"
run_fail_test "nonnull_ref_in_struct_arr_zero" "struct S { r: [2]&i32; } proc main(): c_int { let s: S = .{}; return 0; }"
run_fail_test "nonnull_ref_in_err_union_zero" "enum E : error { Fail } struct S { r: E!&i32; } proc main(): c_int { let s: S = .{}; return 0; }"
run_fail_test "nonnull_ref_nested_struct_zero" "struct Inner { r: &i32; } struct Outer { i: Inner; } proc main(): c_int { let o: Outer = .{}; return 0; }"
run_fail_test "nonnull_mut_ref_in_struct_zero" "struct S { r: &mut i32; } proc main(): c_int { let s: S = .{}; return 0; }"
run_fail_test "nonnull_ref_direct_zero" "proc main(): c_int { let r: &i32 = .{}; return 0; }"

# Generic proc as fn value & misc generic negative tests
run_fail_test "generic_proc_as_fn_val" "proc id(x: \$T): \$T { return x; } proc main(): c_int { let f = id; return 0; }"
run_fail_test "non_bool_if_cond" "proc main(): c_int { if \"hi\" { return 1; } return 0; }"
run_fail_test "non_bool_while_cond" "proc main(): c_int { while \"hi\" { break; } return 0; }"
run_fail_test "generic_where_non_bool" "proc f(x: \$T): void where 123 {} proc main(): c_int { f(1); return 0; }"
run_fail_test "generic_compile_err_non_str" "proc f(x: \$T): void { @compile_error(123); } proc main(): c_int { f(1); return 0; }"

# Auto-incremented enum overflow tests
run_fail_test "enum_auto_ovf_u8" "enum E : u8 { A = 255, B } proc main(): c_int { return 0; }"
run_fail_test "enum_auto_ovf_i8" "enum E : i8 { A = 127, B } proc main(): c_int { return 0; }"
run_fail_test "enum_auto_ovf_u16" "enum E : u16 { A = 65535, B } proc main(): c_int { return 0; }"
run_fail_test "enum_auto_ovf_i16" "enum E : i16 { A = 32767, B } proc main(): c_int { return 0; }"
run_fail_test "enum_auto_ovf_i32" "enum E : i32 { A = 2147483647, B } proc main(): c_int { return 0; }"
run_fail_test "enum_auto_ovf_u32" "enum E : u32 { A = 4294967295, B } proc main(): c_int { return 0; }"
run_fail_test "enum_explicit_ovf_i8_min" "enum E : i8 { A = -129 } proc main(): c_int { return 0; }"
run_fail_test "enum_explicit_ovf_i8_max" "enum E : i8 { A = 128 } proc main(): c_int { return 0; }"
run_fail_test "non_int_array_index" "proc main(): c_int { let a: [2]i32 = [1, 2]; return a[\"0\"]; }"

# Signed / unsigned mixing across all binary, comparison, prelude & compound ops
run_fail_test "mix_sign_add" "proc main(): c_int { let a: i32 = 1; let b: u32 = 2; let c = a + b; return 0; }"
run_fail_test "mix_sign_sub" "proc main(): c_int { let a: i32 = 5; let b: u32 = 2; let c = a - b; return 0; }"
run_fail_test "mix_sign_mul" "proc main(): c_int { let a: i32 = 3; let b: u32 = 4; let c = a * b; return 0; }"
run_fail_test "mix_sign_div" "proc main(): c_int { let a: i32 = 8; let b: u32 = 2; let c = a / b; return 0; }"
run_fail_test "mix_sign_mod" "proc main(): c_int { let a: i32 = 9; let b: u32 = 4; let c = a % b; return 0; }"
run_fail_test "mix_sign_bitand" "proc main(): c_int { let a: i32 = 3; let b: u32 = 1; let c = a & b; return 0; }"
run_fail_test "mix_sign_bitxor" "proc main(): c_int { let a: i32 = 3; let b: u32 = 1; let c = a ^ b; return 0; }"
run_fail_test "mix_sign_bitor" "proc main(): c_int { let a: i32 = 3; let b: u32 = 1; let c = a | b; return 0; }"
run_fail_test "mix_sign_le" "proc main(): c_int { let a: i32 = -1; let b: u32 = 1; if a <= b { return 1; } return 0; }"
run_fail_test "mix_sign_gt" "proc main(): c_int { let a: i32 = 5; let b: u32 = 1; if a > b { return 1; } return 0; }"
run_fail_test "mix_sign_ge" "proc main(): c_int { let a: i32 = 5; let b: u32 = 1; if a >= b { return 1; } return 0; }"
run_fail_test "mix_sign_ne" "proc main(): c_int { let a: i32 = 1; let b: u32 = 2; if a != b { return 1; } return 0; }"
run_fail_test "mix_sign_max" "proc main(): c_int { let a: i32 = -1; let b: u32 = 5; let m = @max(a, b); return 0; }"
run_fail_test "mix_sign_clamp" "proc main(): c_int { let a: i32 = 1; let b: u32 = 5; let m = @clamp(a, 0, b); return 0; }"
run_fail_test "mix_sign_add_assign" "proc main(): c_int { mut a: i32 = 1; let b: u32 = 2; a += b; return 0; }"
run_fail_test "mix_sign_sub_assign" "proc main(): c_int { mut a: i32 = 5; let b: u32 = 2; a -= b; return 0; }"
run_fail_test "mix_sign_mul_assign" "proc main(): c_int { mut a: i32 = 2; let b: u32 = 3; a *= b; return 0; }"
run_fail_test "mix_sign_bitand_assign" "proc main(): c_int { mut a: i32 = 3; let b: u32 = 1; a &= b; return 0; }"

# Shift width & const eval soundness tests
run_fail_test "const_shl_i32_32" "const X: i32 = 1 << 32; proc main(): c_int { return X; }"
run_fail_test "const_shr_i32_32" "const X: i32 = 1 >> 32; proc main(): c_int { return X; }"
run_fail_test "const_shl_i32_64" "const X: i32 = 1 << 64; proc main(): c_int { return X; }"
run_fail_test "const_shl_u8_8" "const X: u8 = @cast(u8, 1) << 8; proc main(): c_int { return 0; }"
run_fail_test "const_shl_u16_16" "const X: u16 = @cast(u16, 1) << 16; proc main(): c_int { return 0; }"
run_fail_test "const_shl_u64_64" "const X: u64 = @cast(u64, 1) << 64; proc main(): c_int { return 0; }"
run_fail_test "const_shl_neg" "const X: i32 = 1 << -1; proc main(): c_int { return X; }"
run_fail_test "const_shr_neg" "const X: i32 = 1 >> -1; proc main(): c_int { return X; }"
run_fail_test "const_mod_zero" "const X: i32 = 10 % 0; proc main(): c_int { return X; }"
run_fail_test "const_runtime_init" "proc main(): c_int { mut x: i32 = 1; const Y: i32 = x; return Y; }"
run_fail_test "const_reassign" "const X: i32 = 5; proc main(): c_int { X = 6; return X; }"

# Error handling, defer, control flow, and type checking negative tests
run_fail_test "try_on_non_eu" "enum E : error { A } proc f(): E!i32 { let x = try 5; return x; } proc main(): c_int { return 0; }"
run_fail_test "catch_on_non_eu" "proc main(): c_int { let x = 5 catch 0; return x; }"
run_fail_test "try_mismatched_err_enum" "enum E1 : error { A } enum E2 : error { B } proc f(): E1!i32 { return 1; } proc g(): E2!i32 { return try f(); } proc main(): c_int { return 0; }"
run_fail_test "errdefer_return" "enum E : error { A } proc f(): E!void { errdefer { return; } } proc main(): c_int { return 0; }"
run_fail_test "errdefer_break" "enum E : error { A } proc f(): E!void { loop { errdefer { break; } break; } } proc main(): c_int { return 0; }"
run_fail_test "errdefer_continue" "enum E : error { A } proc f(): E!void { loop { errdefer { continue; } break; } } proc main(): c_int { return 0; }"
run_fail_test "break_outside_loop" "proc main(): c_int { break; return 0; }"
run_fail_test "continue_outside_loop" "proc main(): c_int { continue; return 0; }"
run_fail_test "missing_return_nonvoid" "proc f(b: bool): i32 { if b { return 1; } } proc main(): c_int { return f(true); }"
run_fail_test "return_val_from_void" "proc f(): void { return 1; } proc main(): c_int { f(); return 0; }"
run_fail_test "dup_struct_field" "struct S { x: i32; x: i32; } proc main(): c_int { return 0; }"
run_fail_test "dup_proc_param" "proc f(a: i32, a: i32): i32 { return a; } proc main(): c_int { return f(1, 2); }"
run_fail_test "dup_local_same_scope" "proc main(): c_int { let x: i32 = 1; let x: i32 = 2; return x; }"
run_fail_test "call_non_callable" "proc main(): c_int { let x: i32 = 1; x(); return 0; }"
run_fail_test "call_too_few_args" "proc f(a: i32, b: i32): i32 { return a + b; } proc main(): c_int { return f(1); }"
run_fail_test "call_too_many_args" "proc f(a: i32): i32 { return a; } proc main(): c_int { return f(1, 2); }"
run_fail_test "unknown_field_read" "struct S { x: i32; } proc main(): c_int { let s = S { .x = 1 }; return s.y; }"
run_fail_test "unknown_enum_variant" "enum E { A } proc main(): c_int { let e: E = .Nope; return 0; }"
run_fail_test "switch_dup_else" "proc main(): c_int { switch 1 { else => return 0; else => return 1; } }"
run_fail_test "switch_float_scrutinee" "proc main(): c_int { switch 1.5 { else => return 0; } }"
run_fail_test "switch_struct_scrutinee" "struct S { x: i32; } proc main(): c_int { let s = S { .x = 1 }; switch s { else => return 0; } }"
run_fail_test "let_no_init" "proc main(): c_int { let x: i32; return 0; }"
run_fail_test "const_no_init" "const X: i32; proc main(): c_int { return 0; }"
run_fail_test "immut_ref_field_write" "struct S { x: i32; } proc f(s: &S): void { s.x = 2; } proc main(): c_int { return 0; }"
run_fail_test "cast_struct_to_int" "struct S { x: i32; } proc main(): c_int { let s = S { .x = 1 }; let n = @cast(i32, s); return n; }"
run_fail_test "align_of_void_err" "proc main(): c_int { let n = @align_of(void); return 0; }"
run_fail_test "align_zero_err" "#align 0 struct S { x: i32; } proc main(): c_int { return 0; }"
run_fail_test "align_neg_err" "#align -4 struct S { x: i32; } proc main(): c_int { return 0; }"
run_fail_test "packed_on_proc" "#packed proc f(): void {} proc main(): c_int { return 0; }"
run_fail_test "index_single_ptr" "proc f(p: *i32): i32 { return p[0]; } proc main(): c_int { return 0; }"
run_fail_test "slice_non_indexable" "proc main(): c_int { let x: i32 = 5; let s = x[0..1]; return 0; }"
run_fail_test "neg_to_unsigned_init" "proc main(): c_int { let u: u32 = -1; return 0; }"

# Security: #include / extern header path injection rejected
run_diag_test "extern_hdr_quote_nl_inject" "extern \"stdio.h\\\"\n#define BAD 1\" { proc foo(): void; } proc main(): c_int { return 0; }" "invalid character in extern header path"
run_diag_test "extern_hdr_newline_inject" "extern \"a.h\nb.h\" { proc foo(): void; } proc main(): c_int { return 0; }" "invalid character in extern header path"
run_fail_test "extern_hdr_angle_inject" "extern \"a.h>\n#include <bad.h>\" { proc foo(): void; } proc main(): c_int { return 0; }"
run_fail_test "extern_hdr_cr_inject" "extern \"a.h
b.h\" { proc foo(): void; } proc main(): c_int { return 0; }"

# Module visibility, qualified generic & shadowed qualified global immutability tests
mkdir -p "$TMP_DIR/mod_audit"

# 1) Qualified generic type without args rejected
cat > "$TMP_DIR/mod_audit/genmod.tnc" << 'TNC_EOF'
pub struct Box($T) {
    val: $T;
}
TNC_EOF
cat > "$TMP_DIR/mod_audit/bad_qual_gen.tnc" << 'TNC_EOF'
import genmod;
proc main(): c_int {
    let b: genmod.Box = .{};
    return 0;
}
TNC_EOF
run_fail_file_test "qual_generic_no_args" "$TMP_DIR/mod_audit/bad_qual_gen.tnc"

# 2) `pub import` re-exporting `pkg` symbol blocked
cat > "$TMP_DIR/mod_audit/inner_pkg.tnc" << 'TNC_EOF'
pkg proc secret_helper(): i32 {
    return 42;
}
pub proc public_helper(): i32 {
    return 7;
}
TNC_EOF
cat > "$TMP_DIR/mod_audit/reexport_pkg.tnc" << 'TNC_EOF'
pub import inner_pkg.{ secret_helper };
TNC_EOF
cat > "$TMP_DIR/mod_audit/use_reexport_pkg.tnc" << 'TNC_EOF'
import reexport_pkg;
proc main(): c_int {
    return reexport_pkg.secret_helper();
}
TNC_EOF
run_fail_file_test "pub_import_pkg_blocked" "$TMP_DIR/mod_audit/use_reexport_pkg.tnc"

# 3) Shadowed qualified global immutability preserved
cat > "$TMP_DIR/mod_audit/globmod.tnc" << 'TNC_EOF'
pub let IMMUT_VAL: i32 = 10;
TNC_EOF
cat > "$TMP_DIR/mod_audit/bad_shadow_glob.tnc" << 'TNC_EOF'
import globmod;
proc main(): c_int {
    mut IMMUT_VAL: i32 = 1;
    IMMUT_VAL = 2;
    globmod.IMMUT_VAL = 99;
    return IMMUT_VAL;
}
TNC_EOF
run_fail_file_test "shadowed_qual_global_immut" "$TMP_DIR/mod_audit/bad_shadow_glob.tnc"

# 4) `#test` suite filename with `%s%n` compiles & runs safely (format-string safety)
cat > "$TMP_DIR/suite_%s%n.tnc" << 'TNC_EOF'
#test "fmt_str_safe"
proc test_fmt_str_safe(): void {
    @assert_eq(21 + 21, 42);
}
TNC_EOF
run_cli_expect "test:pct_s_pct_n_filename" 0 "1/1 passed" test "$TMP_DIR/suite_%s%n.tnc"

# ── Doc Comments (`//!` module docs & upgraded `///` declaration docs) ────
run_pass_test "tests/test_doc_comments.tnc" 0
run_fmt_test "doc_comments_modern" "tests/test_doc_comments.tnc" "modern"
run_fmt_test "doc_comments_classic" "tests/test_doc_comments.tnc" "classic"
run_cli_expect "test:doc_comments_unit" 0 "1/1 passed" test tests/test_doc_comments.tnc

mkdir -p "$TMP_DIR/doc_neg"

run_doc_neg_test() {
    name="$1"
    expected_msg="$2"
    src_file="$TMP_DIR/doc_neg/${name}.tnc"
    out_log="$TMP_DIR/doc_neg/${name}.err"
    cat > "$src_file"
    if "$TINOC" "$src_file" > "$out_log" 2>&1; then
        printf "  %s✗%s %-34s %s(unexpectedly compiled)%s\n" "$C_RED" "$C_RESET" "doc_neg:$name" "$C_DIM" "$C_RESET"
        failed=$((failed + 1))
    elif grep -F -q -- "$expected_msg" "$out_log"; then
        printf "  %s✓%s %-34s %srejected%s\n" "$C_GREEN" "$C_RESET" "doc_neg:$name" "$C_DIM" "$C_RESET"
        passed=$((passed + 1))
    else
        printf "  %s✗%s %-34s %s(wrong diagnostic: expected '%s')%s\n" "$C_RED" "$C_RESET" "doc_neg:$name" "$C_DIM" "$expected_msg" "$C_RESET"
        cat "$out_log" >&2
        failed=$((failed + 1))
    fi
}

run_doc_neg_test "mod_doc_after_import" "only allowed at the start of a file" << 'TNC_EOF'
import std.io;
//! Late module doc
proc main(): c_int { return 0; }
TNC_EOF

run_doc_neg_test "mod_doc_after_decl" "only allowed at the start of a file" << 'TNC_EOF'
const X: i32 = 1;
//! Late module doc
proc main(): c_int { return 0; }
TNC_EOF

run_doc_neg_test "mod_doc_inside_proc" "only allowed at the start of a file" << 'TNC_EOF'
proc main(): c_int {
    //! Inside proc
    return 0;
}
TNC_EOF

run_doc_neg_test "mod_doc_after_decl_doc" "must appear before any declarations or '///' comments" << 'TNC_EOF'
/// Decl doc first
//! Module doc after
proc main(): c_int { return 0; }
TNC_EOF

run_doc_neg_test "decl_doc_on_import" "not allowed on 'import' statements" << 'TNC_EOF'
/// Bad import doc
import std.io;
proc main(): c_int { return 0; }
TNC_EOF

run_doc_neg_test "decl_doc_detached_blank" "separated from declaration by a blank line" << 'TNC_EOF'
/// Detached doc

proc main(): c_int { return 0; }
TNC_EOF

run_doc_neg_test "decl_doc_followed_by_line_comment" "cannot be followed by a regular comment" << 'TNC_EOF'
/// Doc comment
// Regular comment breaking doc
proc main(): c_int { return 0; }
TNC_EOF

run_doc_neg_test "decl_doc_followed_by_block_comment" "cannot be followed by a regular comment" << 'TNC_EOF'
/// Doc comment
/* block comment breaking doc */
proc main(): c_int { return 0; }
TNC_EOF

run_doc_neg_test "decl_doc_dangling_eof" "dangling doc comment ('///') at end of file" << 'TNC_EOF'
proc main(): c_int { return 0; }
/// Dangling at EOF
TNC_EOF

run_doc_neg_test "decl_doc_dangling_struct_rbrace" "not attached to any declaration" << 'TNC_EOF'
struct S {
    x: i32;
    /// Dangling before closing brace
}
proc main(): c_int { return 0; }
TNC_EOF

run_doc_neg_test "decl_doc_dangling_enum_rbrace" "not attached to any declaration" << 'TNC_EOF'
enum E {
    A = 0,
    /// Dangling before closing brace
}
proc main(): c_int { return 0; }
TNC_EOF

run_doc_neg_test "decl_doc_dangling_proc_rbrace" "not attached to any declaration" << 'TNC_EOF'
proc main(): c_int {
    let x: i32 = 0;
    return x;
    /// Dangling before closing brace
}
TNC_EOF

run_doc_neg_test "decl_doc_on_stmt" "not allowed on statements" << 'TNC_EOF'
proc main(): c_int {
    /// Not allowed on let
    let x: i32 = 0;
    return x;
}
TNC_EOF

run_doc_neg_test "decl_doc_on_param" "not allowed on parameters" << 'TNC_EOF'
proc foo(
    /// Not allowed on param
    x: i32
): i32 {
    return x;
}
proc main(): c_int { return foo(0); }
TNC_EOF

run_doc_neg_test "decl_doc_dup_around_pub" "duplicate doc comment ('///') on declaration" << 'TNC_EOF'
/// First doc
pub
/// Second doc
proc main(): c_int { return 0; }
TNC_EOF

run_doc_neg_test "trailing_decl_doc" "cannot appear after code on the same line" << 'TNC_EOF'
const X: i32 = 1; /// trailing doc
proc main(): c_int { return 0; }
TNC_EOF

run_doc_neg_test "trailing_mod_doc" "cannot appear after code on the same line" << 'TNC_EOF'
const X: i32 = 1; //! trailing mod doc
proc main(): c_int { return 0; }
TNC_EOF

# Formatter normalization & idempotency for `//!` and `///`
mkdir -p "$TMP_DIR/doc_fmt"
cat > "$TMP_DIR/doc_fmt/norm.tnc" << 'TNC_EOF'
//!Module header
//!   
//!   indented_code();
//!!banner stays verbatim

////section banner stays verbatim

///No space before text
///   
///     markdown_block();
pub proc main(): c_int {
    return 0;
}
TNC_EOF

cat > "$TMP_DIR/doc_fmt/expected.tnc" << 'TNC_EOF'
//! Module header
//!
//!   indented_code();
//!!banner stays verbatim

////section banner stays verbatim

/// No space before text
///
///     markdown_block();
pub proc main(): c_int {
    return 0;
}
TNC_EOF

if "$TINOC" fmt "$TMP_DIR/doc_fmt/norm.tnc" > /dev/null 2>&1 &&
   diff -u "$TMP_DIR/doc_fmt/expected.tnc" "$TMP_DIR/doc_fmt/norm.tnc" > /dev/null 2>&1; then
    cp "$TMP_DIR/doc_fmt/norm.tnc" "$TMP_DIR/doc_fmt/pass1.tnc"
    if "$TINOC" fmt "$TMP_DIR/doc_fmt/norm.tnc" > /dev/null 2>&1 &&
       diff -u "$TMP_DIR/doc_fmt/pass1.tnc" "$TMP_DIR/doc_fmt/norm.tnc" > /dev/null 2>&1; then
        printf "  %s✓%s %-34s %snormalized & idempotent%s\n" "$C_GREEN" "$C_RESET" "fmt:doc_comment_norm" "$C_DIM" "$C_RESET"
        passed=$((passed + 1))
    else
        printf "  %s✗%s %-34s %s(not idempotent)%s\n" "$C_RED" "$C_RESET" "fmt:doc_comment_norm" "$C_DIM" "$C_RESET"
        failed=$((failed + 1))
    fi
else
    printf "  %s✗%s %-34s %s(mismatch)%s\n" "$C_RED" "$C_RESET" "fmt:doc_comment_norm" "$C_DIM" "$C_RESET"
    diff -u "$TMP_DIR/doc_fmt/expected.tnc" "$TMP_DIR/doc_fmt/norm.tnc" >&2 || true
    failed=$((failed + 1))
fi

# ── Wave 1 Fixes, UMMM Safety, Runtime Debug-Traps & Formatter Regression Suite ──
printf "\n%stinoc%s %s▸%s Wave 1 fixes, UMMM safety & runtime debug-trap suite\n" "$C_BOLD" "$C_RESET" "$C_CYAN" "$C_RESET"
printf "%s\n" "$RULE"

# 1. Positive integration, C11 pedantic, build, JIT, check, and formatter idempotency
run_pass_test "tests/test_ummm_and_fixes.tnc" 0 -std=std
run_c11_pedantic_test "tests/test_ummm_and_fixes.tnc" -std=std
run_build_test "tests/test_ummm_and_fixes.tnc" 0 -std=std
run_build_test "tests/test_ummm_and_fixes.tnc" 0 --release -std=std
run_cli_expect "jit:ummm_and_fixes" 0 "" run -q -std=std tests/test_ummm_and_fixes.tnc
run_cli_expect "check:ummm_and_fixes" 0 "ok" check -std=std tests/test_ummm_and_fixes.tnc
run_fmt_test "ummm_and_fixes_modern" "tests/test_ummm_and_fixes.tnc" "modern"
run_fmt_test "ummm_and_fixes_classic" "tests/test_ummm_and_fixes.tnc" "classic"

# 2. Negative compile-time diagnostic tests (Wave 1 + UMMM)
run_fail_test "extern_angle_nl_inject" 'extern <stdio.h
#include "x"> { proc foo(): void; } proc main(): c_int { return 0; }'
run_fail_test "cast_strip_immut_ref" 'proc main(): c_int { let imm: i32 = 1; let p = @cast(*mut i32, &imm); return p.*; }'
run_fail_test "cast_nullptr_to_ref" 'proc main(): c_int { let r = @cast(&i32, nullptr); return r.&; }'
run_fail_test "cast_int_to_err_enum" 'enum ErrEnum : error { Fail } proc main(): c_int { let e = @cast(ErrEnum, 1); return 0; }'
run_fail_test "union_multi_field_init" 'union U { a: i32; b: f32; } proc main(): c_int { let u = U { .a = 1, .b = 2.0 }; return 0; }'
run_fail_test "union_with_ref_field" 'union U { r: &i32; a: i32; } proc main(): c_int { return 0; }'
run_fail_test "aggregate_struct_eq" 'struct S { x: i32; } proc main(): c_int { let a = S { .x = 1 }; let b = S { .x = 1 }; if a == b { return 1; } return 0; }'
run_fail_test "array_of_opaque" 'extern <stdio.h> { struct Opaque; } proc f(a: [4]Opaque): void {} proc main(): c_int { return 0; }'
run_fail_test "err_union_of_opaque" 'extern <stdio.h> { struct Opaque; } enum Err : error { Fail } proc f(): Err!Opaque { return .Fail; } proc main(): c_int { return 0; }'
run_fail_test "array_of_void" 'proc main(): c_int { let a: [4]void = []; return 0; }'
run_fail_test "array_len_overflow" 'proc main(): c_int { let a: [9223372036854775807]i32 = []; return 0; }'
run_fail_test "err_union_same_type" 'enum E : error { Fail } proc f(): E!E { return .Fail; } proc main(): c_int { return 0; }'

# UMMM stack escape rejection
run_fail_test "ummm_return_local_ref" 'proc bad(): &i32 { let x: i32 = 5; return &x; } proc main(): c_int { let _r = bad(); return 0; }'
run_fail_test "ummm_return_local_slice" 'proc bad(): []i32 { let local_arr: [3]i32 = [1, 2, 3]; return local_arr[..]; } proc main(): c_int { let _s = bad(); return 0; }'
run_fail_test "ummm_out_param_local_ref" 'proc bad(out: *mut &i32): void { let local: i32 = 1; out.* = &local; } proc main(): c_int { return 0; }'
run_fail_test "ummm_global_local_ref" 'mut global_p: *i32 = nullptr; proc bad(): void { let local: i32 = 1; global_p = &raw local; } proc main(): c_int { bad(); return 0; }'
run_fail_test "ummm_global_local_ref_direct" 'mut global_p: *i32 = nullptr; proc bad(): void { let local: i32 = 1; global_p = &local; } proc main(): c_int { bad(); return 0; }'

# UMMM comptime bounds & UB rejection
run_fail_test "ummm_oob_const_idx" 'proc main(): c_int { let arr: [4]i32 = [1, 2, 3, 4]; return arr[100]; }'
run_fail_test "ummm_neg_const_idx" 'proc main(): c_int { let arr: [4]i32 = [1, 2, 3, 4]; return arr[-1]; }'
run_fail_test "ummm_inverted_const_slice" 'proc main(): c_int { let arr: [4]i32 = [1, 2, 3, 4]; let s = arr[3..1]; return @cast(c_int, s.len); }'
run_fail_test "ummm_const_div_zero" 'proc main(): c_int { const Z: i32 = 0; let r: i32 = 10 / Z; return r; }'
run_fail_test "ummm_const_shift_oob" 'proc main(): c_int { const S: i32 = 64; let r: i32 = 1 << S; return r; }'
run_fail_test "ummm_deref_nullptr" 'proc main(): c_int { let p: *i32 = nullptr; let _x = nullptr.*; return 0; }'

# UMMM exhaustive switch rejection
run_fail_test "ummm_switch_missing_enum" 'enum Color { Red, Green, Blue } proc f(c: Color): i32 { switch c { .Red => return 1; .Green => return 2; } } proc main(): c_int { return f(.Red); }'
run_fail_test "ummm_switch_missing_bool" 'proc f(b: bool): i32 { switch b { true => return 1; } } proc main(): c_int { return f(true); }'

# 3. Runtime debug-trap tests (compile in debug mode, run, assert non-zero / abort exit)
run_trap_test() {
    name="$1"
    code="$2"
    src_file="$TMP_DIR/trap_${name}.tnc"
    bin_out="$TMP_DIR/trap_${name}"
    err_log="$TMP_DIR/trap_${name}.err"
    printf '%s\n' "$code" > "$src_file"

    if ! "$TINOC" build --no-cache -q "$src_file" -o "$bin_out" 2> "$err_log"; then
        printf "  %s✗%s %-34s %s(failed to build debug trap binary)%s\n" "$C_RED" "$C_RESET" "trap:$name" "$C_DIM" "$C_RESET"
        cat "$err_log" >&2
        failed=$((failed + 1))
        return
    fi

    set +e
    "$bin_out" > /dev/null 2> "$TMP_DIR/trap_${name}.run.err"
    actual_code=$?
    set -e

    if [ "$actual_code" -ne 0 ]; then
        printf "  %s✓%s %-34s %strapped (exit %d)%s\n" "$C_GREEN" "$C_RESET" "trap:$name" "$C_DIM" "$actual_code" "$C_RESET"
        passed=$((passed + 1))
    else
        printf "  %s✗%s %-34s %s(did not trap, exited 0)%s\n" "$C_RED" "$C_RESET" "trap:$name" "$C_DIM" "$C_RESET"
        failed=$((failed + 1))
    fi
}

run_trap_test "runtime_div_zero" 'proc get_zero(): i32 { return 0; } proc main(): c_int { let d = get_zero(); let r = 10 / d; return r; }'
run_trap_test "runtime_int32_min_div_neg1" 'proc get_min(): i32 { return -2147483647 - 1; } proc get_neg1(): i32 { return -1; } proc main(): c_int { let a = get_min(); let b = get_neg1(); let r = a / b; return r; }'
run_trap_test "runtime_neg_shift" 'proc get_neg(): i32 { return -1; } proc main(): c_int { let s = get_neg(); let r = 1 << s; return r; }'
run_trap_test "runtime_oob_array_idx" 'proc get_oob(): usize { return 10; } proc main(): c_int { let a: [4]i32 = [1, 2, 3, 4]; let i = get_oob(); let v = a[i]; return v; }'
run_trap_test "runtime_neg_slice_bound" 'proc get_neg(): i32 { return -1; } proc main(): c_int { let a: [4]i32 = [1, 2, 3, 4]; let neg = get_neg(); let s = a[0..neg]; return @cast(c_int, s.len); }'

# 4. Formatter regression tests (nested block comments, - -x, Box(i32) {}, multiple inline comments)
run_fmt_expect "nested_block_comment" 'proc main(): c_int { /* outer /* inner */ tail */ return 0; }' '/* outer /* inner */ tail */' ''
run_fmt_expect "unary_minus_no_fuse" 'proc main(): c_int { let x: i32 = 1; let a = - -x; return a; }' '- -x' '--x'
run_fmt_expect "generic_empty_struct_oneline" 'struct Box($T) { v: $T; } proc main(): c_int { let b = Box(i32) {}; return 0; }' 'Box(i32) {}' ''
run_fmt_expect "multi_inline_block_comments" 'proc main(): c_int { let x: i32 = /* a */ /* b */ 1; return x; }' '/* a */ /* b */' ''

# 5. Associated Procs & Receiver Procs (Phases 1-3: Parser, Sema, Codegen)
run_pass_test "tests/test_associated_receiver_procs.tnc" 0
run_c11_pedantic_test "tests/test_associated_receiver_procs.tnc"
run_build_test "tests/test_associated_receiver_procs.tnc" 0
run_build_test "tests/test_associated_receiver_procs.tnc" 0 --release
run_cli_expect "jit:associated_receiver_procs" 0 "" run -q tests/test_associated_receiver_procs.tnc
run_cli_expect "check:associated_receiver_procs" 0 "ok" check tests/test_associated_receiver_procs.tnc
run_cli_expect "test:associated_receiver_procs" 0 "2/2 passed" test tests/test_associated_receiver_procs.tnc

run_pass_test "tests/mod_assoc/main.tnc" 0
run_c11_pedantic_test "tests/mod_assoc/main.tnc"
run_build_test "tests/mod_assoc/main.tnc" 0
run_build_test "tests/mod_assoc/main.tnc" 0 --release
run_cli_expect "jit:mod_assoc" 0 "" run -q tests/mod_assoc/main.tnc
run_cli_expect "check:mod_assoc" 0 "ok" check tests/mod_assoc/main.tnc

# Negative tests for Associated & Receiver Procs
run_fail_test "assoc_extern_recv" 'struct V { x: i32; } extern proc (v: V) foo(): void; proc main(): i32 { return 0; }'
run_fail_test "assoc_extern_assoc" 'struct V { x: i32; } extern proc V.foo(): void; proc main(): i32 { return 0; }'
run_fail_test "assoc_test_tag" 'struct V { x: i32; } #test proc V.t(): void {} proc main(): i32 { return 0; }'
run_fail_test "assoc_double_ptr_recv" 'struct V { x: i32; } proc (p: **V) foo(): void {} proc main(): i32 { return 0; }'
run_fail_test "assoc_primitive_recv" 'proc (x: i32) foo(): i32 { return x; } proc main(): i32 { return 0; }'
run_fail_test "assoc_alias_owner" 'struct V { x: i32; } type A = V; proc A.foo(): void {} proc main(): i32 { return 0; }'
run_fail_test "assoc_dup_proc" 'struct V { x: i32; } proc V.foo(): void {} proc (v: V) foo(): void {} proc main(): i32 { return 0; }'
run_fail_test "assoc_call_assoc_via_dot" 'struct V { x: i32; } proc V.new(x: i32): V { return .{ .x = x }; } proc main(): i32 { let v = V.new(1); let _w = v.new(2); return 0; }'
run_fail_test "assoc_let_mut_recv" 'struct V { x: i32; } proc (v: &mut V) inc(): void { v.&.x += 1; } proc main(): i32 { let v = V { .x = 1 }; v.inc(); return 0; }'
run_fail_test "assoc_rvalue_mut_recv" 'struct V { x: i32; } proc V.new(x: i32): V { return .{ .x = x }; } proc (v: &mut V) inc(): void { v.&.x += 1; } proc main(): i32 { V.new(1).inc(); return 0; }'
run_fail_test "assoc_shared_ref_mut_recv" 'struct V { x: i32; } proc (v: &mut V) inc(): void { v.&.x += 1; } proc main(): i32 { mut v = V { .x = 1 }; let r: &V = &v; r.inc(); return 0; }'
run_fail_test "assoc_val_to_ptr_recv" 'struct V { x: i32; } proc (p: *V) rx(): i32 { return p.*.x; } proc main(): i32 { let v = V { .x = 1 }; return v.rx(); }'
run_fail_test "assoc_val_to_mut_ptr_recv" 'struct V { x: i32; } proc (p: *mut V) wx(x: i32): void { p.*.x = x; } proc main(): i32 { mut v = V { .x = 1 }; v.wx(2); return 0; }'
run_fail_test "assoc_const_ptr_mut_ptr_recv" 'struct V { x: i32; } proc (p: *mut V) wx(x: i32): void { p.*.x = x; } proc main(): i32 { mut v = V { .x = 1 }; let p: *V = &raw v; p.wx(2); return 0; }'
run_fail_test "assoc_ptr_to_ref_recv" 'struct V { x: i32; } proc (v: &V) rx(): i32 { return v.&.x; } proc main(): i32 { let v = V { .x = 1 }; let p: *V = &raw v; return p.rx(); }'
run_fail_test "assoc_ref_to_val_recv" 'struct V { x: i32; } proc (v: V) rx(): i32 { return v.x; } proc main(): i32 { let v = V { .x = 1 }; let r: &V = &v; return r.rx(); }'
run_fail_test "assoc_where_fail" 'struct S($T, $N: usize) { data: [$N]$T; } proc S($T, $N: usize).init(): S($T, $N) where $N > 0 { return .{}; } proc main(): i32 { let _s = S(i32, 0).init(); return 0; }'
run_fail_test "assoc_ummm_escape_peek" 'struct S($T, $N: usize) { data: [$N]$T; } proc S($T, $N: usize).init(): S($T, $N) { return .{}; } proc (s: &S($T, $N)) peek(): &$T { return &s.&.data[0]; } proc bad(): &i32 { mut s = S(i32, 4).init(); return s.peek(); } proc main(): i32 { let _r = bad(); return 0; }'
run_fail_test "assoc_generic_fn_ptr_unbound" 'struct O($T) { v: $T; } proc O($T).some(v: $T): O($T) { return .{ .v = v }; } proc main(): i32 { let _f = O.some; return 0; }'

# Cross-module coherence & private type-proc negative tests
mkdir -p "$TMP_DIR/mod_assoc_neg"
cp tests/mod_assoc/geo.tnc "$TMP_DIR/mod_assoc_neg/geo.tnc"

cat > "$TMP_DIR/mod_assoc_neg/coherence.tnc" << 'TNC_EOF'
import .geo : Vec2;
proc (v: &Vec2) extra(): f32 { return v.&.x; }
proc main(): i32 { return 0; }
TNC_EOF
if "$TINOC" check "$TMP_DIR/mod_assoc_neg/coherence.tnc" > /dev/null 2>&1; then
    printf "  %s✗%s %-34s %s(unexpectedly passed)%s\n" "$C_RED" "$C_RESET" "neg:assoc_cross_mod_coherence" "$C_DIM" "$C_RESET"
    failed=$((failed + 1))
else
    printf "  %s✓%s %-34s %srejected%s\n" "$C_GREEN" "$C_RESET" "neg:assoc_cross_mod_coherence" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
fi

cat > "$TMP_DIR/mod_assoc_neg/priv_meth.tnc" << 'TNC_EOF'
import .geo;
proc main(): i32 {
    let v = geo.Vec2.new(1.0, 2.0);
    let _s = v.secret();
    return 0;
}
TNC_EOF
if "$TINOC" check "$TMP_DIR/mod_assoc_neg/priv_meth.tnc" > /dev/null 2>&1; then
    printf "  %s✗%s %-34s %s(unexpectedly passed)%s\n" "$C_RED" "$C_RESET" "neg:assoc_private_proc" "$C_DIM" "$C_RESET"
    failed=$((failed + 1))
else
    printf "  %s✓%s %-34s %srejected%s\n" "$C_GREEN" "$C_RESET" "neg:assoc_private_proc" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
fi

# 5b. Phase 3C: Variadic Generic Packs & Compile-Time Reflection
printf "\n%stinoc%s %s▸%s phase 3C variadic packs & reflection suite\n" "$C_BOLD" "$C_RESET" "$C_CYAN" "$C_RESET"
printf "%s\n" "$RULE"
run_pass_test "tests/test_phase3c.tnc" 0 -std=std
run_c11_pedantic_test "tests/test_phase3c.tnc" -std=std
run_build_test "tests/test_phase3c.tnc" 0 -std=std
run_build_test "tests/test_phase3c.tnc" 0 --release -std=std
run_cli_expect "jit:phase3c" 0 "" run -q -std=std tests/test_phase3c.tnc
run_cli_expect "check:phase3c" 0 "ok" check -std=std tests/test_phase3c.tnc
run_cli_expect "test:phase3c" 0 "8/8 passed" test --cc "$CC" -std=std tests/test_phase3c.tnc
run_cli_expect "fmt:phase3c" 0 "" fmt --check tests/test_phase3c.tnc

# Negative tests for Phase 3C (variadic packs & reflection)
run_fail_test "p3c_pack_not_last" 'proc f(a: ...$A, b: i32): void {} proc main(): i32 { return 0; }'
run_fail_test "p3c_two_packs" 'proc f(a: ...$A, b: ...$B): void {} proc main(): i32 { return 0; }'
run_fail_test "p3c_spread_non_pack" 'proc g(x: i32): void { let _ = x; } proc main(): i32 { let x: i32 = 1; g(...x); return 0; }'
run_fail_test "p3c_fields_of_non_struct" 'proc f($T): void { when for @fields_of($T) -> fld { let _ = fld.name; } } proc main(): i32 { f(i32); return 0; }'
run_fail_test "p3c_field_missing" 'struct S { pub x: i32; } proc main(): i32 { let s: S = .{ .x = 1 }; let _ = @field(s, "nope"); return 0; }'
run_fail_test "p3c_field_non_const" 'struct S { pub x: i32; } proc f(s: S, n: str): i32 { return @field(s, n); } proc main(): i32 { let s: S = .{ .x = 1 }; return f(s, "x"); }'
run_fail_test "p3c_field_mut_immutable" 'struct S { pub x: i32; } proc main(): i32 { let s: S = .{ .x = 1 }; @field(s, "x") = 2; return 0; }'
run_fail_test "p3c_enum_name_non_enum" 'proc main(): i32 { let _ = @enum_name(42); return 0; }'
run_fail_test "p3c_pack_where_fail" 'proc f(args: ...$Args): usize where args.len > 0 { return args.len; } proc main(): i32 { let _ = f(); return 0; }'
run_fail_test "p3c_field_ummm_escape" 'struct S { pub x: i32; } proc bad(): &i32 { let s: S = .{ .x = 1 }; return &@field(s, "x"); } proc main(): i32 { let _ = bad(); return 0; }'

# Cross-module private field write via @field must be rejected (read-only reflection is allowed)
mkdir -p "$TMP_DIR/p3c_priv"
cat > "$TMP_DIR/p3c_priv/box.tnc" << 'TNC_EOF'
pub struct Box {
    pub pub_x: i32;
    priv_y: i32;
}
pub proc make_box(): Box { return .{ .pub_x = 1, .priv_y = 2 }; }
TNC_EOF
cat > "$TMP_DIR/p3c_priv/main.tnc" << 'TNC_EOF'
import .box;
proc main(): i32 {
    mut b = box.make_box();
    @field(b, "priv_y") = 9;
    return 0;
}
TNC_EOF
if "$TINOC" check "$TMP_DIR/p3c_priv/main.tnc" > /dev/null 2>&1; then
    printf "  %s✗%s %-34s %s(unexpectedly passed)%s\n" "$C_RED" "$C_RESET" "neg:p3c_cross_mod_priv_write" "$C_DIM" "$C_RESET"
    failed=$((failed + 1))
else
    printf "  %s✓%s %-34s %srejected%s\n" "$C_GREEN" "$C_RESET" "neg:p3c_cross_mod_priv_write" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
fi

# 5c. P1 Audit Regression Suite (Compiler & Tooling P1-1 .. P1-13)
printf "\n%stinoc%s %s▸%s P1 audit regression suite (compiler & tooling)\n" "$C_BOLD" "$C_RESET" "$C_CYAN" "$C_RESET"
printf "%s\n" "$RULE"

# P1-1: UMMM escape through regular proc returning *T, []T, struct-with-ptr (+ positive clone)
run_fail_test "p1_1_ummm_proc_ptr_escape" 'proc id(p: *i32): *i32 { return p; } proc bad(): *i32 { let x: i32 = 42; return id(&x); } proc main(): c_int { let _ = bad(); return 0; }'
run_fail_test "p1_1_ummm_proc_slice_escape" 'proc id_s(s: []i32): []i32 { return s; } proc bad(): []i32 { let arr: [2]i32 = [1, 2]; return id_s(arr[0..2]); } proc main(): c_int { let _ = bad(); return 0; }'
run_fail_test "p1_1_ummm_proc_holder_escape" 'struct H { p: *i32; } proc wrap(p: *i32): H { return .{ .p = p }; } proc bad(): H { let x: i32 = 5; return wrap(&x); } proc main(): c_int { let _ = bad(); return 0; }'

cat > "$TMP_DIR/p1_1_clone_ok.tnc" << 'TNC_EOF'
import std.mem : Arena;
import std.string as str_util;
proc make_copy(a: &mut Arena): str {
    let local: [2]u8 = [65, 66];
    let view: str = @cast(str, local[0..2]);
    return str_util.clone(a, view);
}
proc main(): c_int {
    mut buf: [64]u8 = [0; 64];
    mut arena: Arena = Arena.from_buf(buf[0..64]);
    let s: str = make_copy(&mut arena);
    if s.len == 2 { return 0; }
    return 1;
}
TNC_EOF
run_pass_test "$TMP_DIR/p1_1_clone_ok.tnc" 0 -std=std

# P1-2: UMMM escape through indirect function pointer (+ positive non-ptr return)
run_fail_test "p1_2_ummm_fnptr_ptr_escape" 'proc id(p: *i32): *i32 { return p; } proc bad(f: proc(*i32): *i32): *i32 { let x: i32 = 1; return f(&x); } proc main(): c_int { let _ = bad(id); return 0; }'
run_fail_test "p1_2_ummm_fnptr_ref_escape" 'proc idr(r: &i32): &i32 { return r; } proc bad(f: proc(&i32): &i32): &i32 { let x: i32 = 1; return f(&x); } proc main(): c_int { let _ = bad(idr); return 0; }'
cat > "$TMP_DIR/p1_2_fnptr_val_ok.tnc" << 'TNC_EOF'
proc read_val(p: *i32): i32 { return p.*; }
proc ok(f: proc(*i32): i32): i32 {
    let x: i32 = 7;
    return f(@cast(*i32, &x));
}
proc main(): c_int {
    if ok(read_val) == 7 { return 0; }
    return 1;
}
TNC_EOF
run_pass_test "$TMP_DIR/p1_2_fnptr_val_ok.tnc" 0

# P1-3: UMMM escape via integer/pointer arithmetic
run_fail_test "p1_3_ummm_ptr_arith_add" 'proc bad(): *i32 { let x: i32 = 1; return @cast(*i32, @cast(usize, &x) + 0); } proc main(): c_int { let _ = bad(); return 0; }'
run_fail_test "p1_3_ummm_ptr_arith_sub" 'proc bad(): *i32 { let x: i32 = 1; return @cast(*i32, @cast(usize, &x) - 0); } proc main(): c_int { let _ = bad(); return 0; }'
run_fail_test "p1_3_ummm_ptr_arith_bitor" 'proc bad(): *i32 { let x: i32 = 1; return @cast(*i32, @cast(usize, &x) | 0); } proc main(): c_int { let _ = bad(); return 0; }'

# P1-4: Nested pointer mutability @cast soundness
run_fail_test "p1_4_cast_nested_ptr_mut" 'proc bad(p: **i32): **mut i32 { return @cast(**mut i32, p); } proc main(): c_int { return 0; }'
run_fail_test "p1_4_cast_ptr_to_mut_slice" 'proc bad(p: *[]i32): *[]mut i32 { return @cast(*[]mut i32, p); } proc main(): c_int { return 0; }'
cat > "$TMP_DIR/p1_4_cast_const_ok.tnc" << 'TNC_EOF'
proc ok(p: **mut i32): **i32 { return @cast(**i32, p); }
proc main(): c_int {
    mut x: i32 = 9;
    mut px: *mut i32 = @cast(*mut i32, &mut x);
    let ppx: **i32 = ok(@cast(**mut i32, &px));
    if ppx.*.* == 9 { return 0; }
    return 1;
}
TNC_EOF
run_pass_test "$TMP_DIR/p1_4_cast_const_ok.tnc" 0

# P1-5: Wildcard pub import re-export ambiguity (+ explicit shadow allowed)
mkdir -p "$TMP_DIR/p1_5_glob"
cat > "$TMP_DIR/p1_5_glob/a.tnc" << 'TNC_EOF'
pub proc dup(): i32 { return 1; }
TNC_EOF
cat > "$TMP_DIR/p1_5_glob/b.tnc" << 'TNC_EOF'
pub proc dup(): i32 { return 2; }
TNC_EOF
cat > "$TMP_DIR/p1_5_glob/hub_bad.tnc" << 'TNC_EOF'
pub import .a.*;
pub import .b.*;
TNC_EOF
cat > "$TMP_DIR/p1_5_glob/use_bad.tnc" << 'TNC_EOF'
import .hub_bad;
proc main(): c_int { return hub_bad.dup(); }
TNC_EOF
run_fail_file_test "p1_5_glob_reexport_conflict" "$TMP_DIR/p1_5_glob/use_bad.tnc"

cat > "$TMP_DIR/p1_5_glob/hub_shadow.tnc" << 'TNC_EOF'
pub import .a.*;
pub import .b : dup;
TNC_EOF
cat > "$TMP_DIR/p1_5_glob/use_shadow.tnc" << 'TNC_EOF'
import .hub_shadow;
proc main(): c_int {
    if hub_shadow.dup() == 2 { return 0; }
    return 1;
}
TNC_EOF
run_pass_test "$TMP_DIR/p1_5_glob/use_shadow.tnc" 0

# P1-6: TY_CHAR maps to C `char` (pedantic -Wpointer-sign clean + high-byte char literal)
cat > "$TMP_DIR/p1_6_char_c11.tnc" << 'TNC_EOF'
extern <string.h> {
    #cname "strlen"
    proc c_strlen(s: [*]char): usize;
}
proc main(): c_int {
    let hi: char = '\xff';
    if hi != '\xff' { return 1; }
    let buf: [4]char = ['a', 'b', 'c', '\0'];
    if c_strlen(@cast([*]char, &buf[0])) != 3 { return 2; }
    return 0;
}
TNC_EOF
run_c11_pedantic_test "$TMP_DIR/p1_6_char_c11.tnc"
run_pass_test "$TMP_DIR/p1_6_char_c11.tnc" 0

# P1-7: Zero-param variadic extern / #export compiles under strict C11 -pedantic
cat > "$TMP_DIR/p1_7_va0_c11.tnc" << 'TNC_EOF'
extern proc ext_va0(...): i32;
#export
proc my_va0(...): i32 {
    return 0;
}
proc main(): c_int {
    return my_va0();
}
TNC_EOF
run_c11_pedantic_test "$TMP_DIR/p1_7_va0_c11.tnc"
run_pass_test "$TMP_DIR/p1_7_va0_c11.tnc" 0

# P1-8: --lib --emit-header omits main and compiles with C host defining int main
mkdir -p "$TMP_DIR/p1_8_lib"
cat > "$TMP_DIR/p1_8_lib/mylib.tnc" << 'TNC_EOF'
#export
pub proc add_two(a: i32, b: i32): i32 { return a + b; }
proc main(): c_int { return 0; }
TNC_EOF
if "$TINOC" build --lib --emit-header -o "$TMP_DIR/p1_8_lib/libmylib.a" "$TMP_DIR/p1_8_lib/mylib.tnc" > /dev/null 2>&1 \
   && [ -f "$TMP_DIR/p1_8_lib/mylib.h" ] \
   && ! grep -q "int main(" "$TMP_DIR/p1_8_lib/mylib.h"; then
    printf "  %s✓%s %-34s %sno main in header%s\n" "$C_GREEN" "$C_RESET" "p1_8_emit_header_no_main" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
else
    printf "  %s✗%s %-34s %s(header missing or contains main)%s\n" "$C_RED" "$C_RESET" "p1_8_emit_header_no_main" "$C_DIM" "$C_RESET"
    failed=$((failed + 1))
fi

cat > "$TMP_DIR/p1_8_lib/host.c" << 'C_EOF'
#include "mylib.h"
int main(int argc, char **argv) {
    (void)argc; (void)argv;
    return add_two(20, 22) == 42 ? 0 : 1;
}
C_EOF
if "$CC" -std=c11 -Wall -Wextra -Werror -I"$TMP_DIR/p1_8_lib" "$TMP_DIR/p1_8_lib/host.c" "$TMP_DIR/p1_8_lib/libmylib.a" -o "$TMP_DIR/p1_8_lib/host" > /dev/null 2>&1 \
   && "$TMP_DIR/p1_8_lib/host"; then
    printf "  %s✓%s %-34s %sC host compiled & ran%s\n" "$C_GREEN" "$C_RESET" "p1_8_emit_header_c_host" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
else
    printf "  %s✗%s %-34s %s(C host link/run failed)%s\n" "$C_RED" "$C_RESET" "p1_8_emit_header_c_host" "$C_DIM" "$C_RESET"
    failed=$((failed + 1))
fi

# P1-9: JIT test crash isolation via fork() continues running remaining suites
mkdir -p "$TMP_DIR/p1_9_jit"
cat > "$TMP_DIR/p1_9_jit/01_crash.tnc" << 'TNC_EOF'
extern <stdlib.h> {
    #cname "abort"
    proc c_abort(): void;
}
#test "crashing suite"
proc test_crash(): void {
    c_abort();
}
TNC_EOF
cat > "$TMP_DIR/p1_9_jit/02_pass.tnc" << 'TNC_EOF'
#test "surviving suite"
proc test_ok(): void {
    @assert_eq(2 + 2, 4);
}
TNC_EOF
p1_9_out="$TMP_DIR/p1_9_jit/out.txt"
p1_9_rc=0
"$TINOC" test --cc builtin "$TMP_DIR/p1_9_jit" > "$p1_9_out" 2>&1 || p1_9_rc=$?
if [ "$p1_9_rc" -ne 0 ] && grep -q "crashed (signal" "$p1_9_out" && grep -q "surviving suite" "$p1_9_out"; then
    printf "  %s✓%s %-34s %sisolated crash + ran next%s\n" "$C_GREEN" "$C_RESET" "p1_9_jit_crash_isolation" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
else
    printf "  %s✗%s %-34s %s(rc=%d, isolation failed)%s\n" "$C_RED" "$C_RESET" "p1_9_jit_crash_isolation" "$C_DIM" "$p1_9_rc" "$C_RESET"
    cat "$p1_9_out" >&2
    failed=$((failed + 1))
fi
run_cli_expect "p1_9_jit_normal_pass" 0 "1/1 passed" test --cc builtin "$TMP_DIR/p1_9_jit/02_pass.tnc"

# P1-10: Build cache invalidates when header in profile -I / -iquote changes
mkdir -p "$TMP_DIR/p1_10_proj/src" "$TMP_DIR/p1_10_proj/inc"
cat > "$TMP_DIR/p1_10_proj/tinoc.tncc" << 'TNCC_EOF'
{
    package: {
        name: "p1_10_app",
        version: "0.1.0",
        kind: "bin",
        entry: "src/main.tnc",
    },
    profiles: {
        debug: {
            c_flags: ["-Iinc"],
        },
    },
}
TNCC_EOF
cat > "$TMP_DIR/p1_10_proj/inc/val.h" << 'H_EOF'
static inline int get_magic(void) { return 11; }
H_EOF
cat > "$TMP_DIR/p1_10_proj/src/main.tnc" << 'TNC_EOF'
extern "val.h" {
    proc get_magic(): i32;
}
proc main(): c_int {
    return get_magic();
}
TNC_EOF
(TINOC_ABS="$(pwd)/$TINOC"; cd "$TMP_DIR/p1_10_proj" && "$TINOC_ABS" build --cc "$CC" > /dev/null 2>&1)
rc1=0; "$TMP_DIR/p1_10_proj/tinoc-out/debug/p1_10_app" || rc1=$?
sleep 1
cat > "$TMP_DIR/p1_10_proj/inc/val.h" << 'H_EOF'
static inline int get_magic(void) { return 22; }
H_EOF
(TINOC_ABS="$(pwd)/$TINOC"; cd "$TMP_DIR/p1_10_proj" && "$TINOC_ABS" build --cc "$CC" > /dev/null 2>&1)
rc2=0; "$TMP_DIR/p1_10_proj/tinoc-out/debug/p1_10_app" || rc2=$?
if [ "$rc1" -eq 11 ] && [ "$rc2" -eq 22 ]; then
    printf "  %s✓%s %-34s %scache invalidated (11->22)%s\n" "$C_GREEN" "$C_RESET" "p1_10_cache_profile_I" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
else
    printf "  %s✗%s %-34s %s(rc1=%d rc2=%d)%s\n" "$C_RED" "$C_RESET" "p1_10_cache_profile_I" "$C_DIM" "$rc1" "$rc2" "$C_RESET"
    failed=$((failed + 1))
fi

cat > "$TMP_DIR/p1_10_proj/tinoc.tncc" << 'TNCC_EOF'
{
    package: {
        name: "p1_10_app",
        version: "0.1.0",
        kind: "bin",
        entry: "src/main.tnc",
    },
    profiles: {
        debug: {
            c_flags: ["-iquote", "inc"],
        },
    },
}
TNCC_EOF
cat > "$TMP_DIR/p1_10_proj/inc/val.h" << 'H_EOF'
static inline int get_magic(void) { return 33; }
H_EOF
(TINOC_ABS="$(pwd)/$TINOC"; cd "$TMP_DIR/p1_10_proj" && "$TINOC_ABS" build --cc "$CC" > /dev/null 2>&1)
rc3=0; "$TMP_DIR/p1_10_proj/tinoc-out/debug/p1_10_app" || rc3=$?
sleep 1
cat > "$TMP_DIR/p1_10_proj/inc/val.h" << 'H_EOF'
static inline int get_magic(void) { return 44; }
H_EOF
(TINOC_ABS="$(pwd)/$TINOC"; cd "$TMP_DIR/p1_10_proj" && "$TINOC_ABS" build --cc "$CC" > /dev/null 2>&1)
rc4=0; "$TMP_DIR/p1_10_proj/tinoc-out/debug/p1_10_app" || rc4=$?
if [ "$rc3" -eq 33 ] && [ "$rc4" -eq 44 ]; then
    printf "  %s✓%s %-34s %scache invalidated (33->44)%s\n" "$C_GREEN" "$C_RESET" "p1_10_cache_profile_iquote" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
else
    printf "  %s✗%s %-34s %s(rc3=%d rc4=%d)%s\n" "$C_RED" "$C_RESET" "p1_10_cache_profile_iquote" "$C_DIM" "$rc3" "$rc4" "$C_RESET"
    failed=$((failed + 1))
fi

# P1-11: build.c compiles cleanly with -Wall -Wextra -Werror and carries Win32 shims
if "$CC" -std=c23 -D_XOPEN_SOURCE=700 -fsyntax-only -Wall -Wextra -Werror build.c > /dev/null 2>&1 \
   && grep -q "_WIN32" build.c && grep -q "tinoc_mkstemp" build.c; then
    printf "  %s✓%s %-34s %sclean + Win32 shims%s\n" "$C_GREEN" "$C_RESET" "p1_11_build_c_portability" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
else
    printf "  %s✗%s %-34s %s(build.c check failed)%s\n" "$C_RED" "$C_RESET" "p1_11_build_c_portability" "$C_DIM" "$C_RESET"
    failed=$((failed + 1))
fi

# P1-12 & P1-13: Formatter spacing for `a * -1`, `**T`, and `extern import <h>;` + comparisons
cat > "$TMP_DIR/p1_12_fmt.tnc" << 'TNC_EOF'
proc calc(a: i32, b: i32, p: **i32, s: []*i32): i32 {
    let x: i32 = a * -1;
    let y: i32 = a * +b;
    let arr: [1]i32 = [-1];
    let _ = p;
    let _ = s;
    return x + y + arr[0];
}
proc main(): c_int { return 0; }
TNC_EOF
"$TINOC" fmt --stdin < "$TMP_DIR/p1_12_fmt.tnc" > "$TMP_DIR/p1_12_out1.tnc" 2>/dev/null
"$TINOC" fmt --stdin < "$TMP_DIR/p1_12_out1.tnc" > "$TMP_DIR/p1_12_out2.tnc" 2>/dev/null
if grep -q 'a \* -1' "$TMP_DIR/p1_12_out1.tnc" \
   && grep -q 'a \* +b' "$TMP_DIR/p1_12_out1.tnc" \
   && grep -q '\*\*i32' "$TMP_DIR/p1_12_out1.tnc" \
   && diff -q "$TMP_DIR/p1_12_out1.tnc" "$TMP_DIR/p1_12_out2.tnc" > /dev/null; then
    printf "  %s✓%s %-34s %spreserved + idempotent%s\n" "$C_GREEN" "$C_RESET" "p1_12_fmt_mul_unary_spacing" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
else
    printf "  %s✗%s %-34s %s(fmt spacing mismatch)%s\n" "$C_RED" "$C_RESET" "p1_12_fmt_mul_unary_spacing" "$C_DIM" "$C_RESET"
    cat "$TMP_DIR/p1_12_out1.tnc" >&2
    failed=$((failed + 1))
fi

cat > "$TMP_DIR/p1_13_fmt.tnc" << 'TNC_EOF'
extern import c {
    <stdio.h>;
}

proc cmp(a: i32, b: i32): bool {
    return a < b and b > 0;
}
proc main(): c_int { return 0; }
TNC_EOF
"$TINOC" fmt --stdin < "$TMP_DIR/p1_13_fmt.tnc" > "$TMP_DIR/p1_13_out1.tnc" 2>/dev/null
"$TINOC" fmt --stdin < "$TMP_DIR/p1_13_out1.tnc" > "$TMP_DIR/p1_13_out2.tnc" 2>/dev/null
if grep -q '<stdio.h>' "$TMP_DIR/p1_13_out1.tnc" \
   && grep -q 'a < b and b > 0' "$TMP_DIR/p1_13_out1.tnc" \
   && diff -q "$TMP_DIR/p1_13_out1.tnc" "$TMP_DIR/p1_13_out2.tnc" > /dev/null; then
    printf "  %s✓%s %-34s %sextern import + cmp ok%s\n" "$C_GREEN" "$C_RESET" "p1_13_fmt_extern_import" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
else
    printf "  %s✗%s %-34s %s(extern import fmt mismatch)%s\n" "$C_RED" "$C_RESET" "p1_13_fmt_extern_import" "$C_DIM" "$C_RESET"
    cat "$TMP_DIR/p1_13_out1.tnc" >&2
    failed=$((failed + 1))
fi

# Reviewer adversarial edge-case regressions (R1-1..R1-7, R2-1)
run_fail_test "p1_r1_ummm_local_alias" 'proc alias(p: *i32): *i32 { let q = p; return q; } proc bad(): *i32 { let x: i32 = 1; return alias(@cast(*i32, &x)); } proc main(): c_int { let _ = bad(); return 0; }'
run_fail_test "p1_r1_ummm_transitive_call" 'proc inner(p: *i32): *i32 { return p; } proc outer(p: *i32): *i32 { return inner(p); } proc bad(): *i32 { let x: i32 = 1; return outer(@cast(*i32, &x)); } proc main(): c_int { let _ = bad(); return 0; }'
run_fail_test "p1_r1_ummm_shift_arith" 'proc bad(): *i32 { let x: i32 = 1; let a: usize = @cast(usize, &x); let b: usize = (a << 1) >> 1; return @cast(*i32, b); } proc main(): c_int { let _ = bad(); return 0; }'
run_fail_test "p1_r1_ummm_fnptr_struct" 'struct W { p: *i32; } proc mk(p: *i32): W { return .{ .p = p }; } proc bad(f: proc(*i32): W): W { let x: i32 = 1; return f(@cast(*i32, &x)); } proc main(): c_int { let _ = bad(mk); return 0; }'

cat > "$TMP_DIR/p1_5_glob/hub_shadow_first.tnc" << 'TNC_EOF'
pub import .a.*;
pub import .b.*;
pub import .a : dup;
TNC_EOF
cat > "$TMP_DIR/p1_5_glob/use_shadow_first.tnc" << 'TNC_EOF'
import .hub_shadow_first;
proc main(): c_int {
    if hub_shadow_first.dup() == 1 { return 0; }
    return 1;
}
TNC_EOF
run_pass_test "$TMP_DIR/p1_5_glob/use_shadow_first.tnc" 0

cat > "$TMP_DIR/p1_r2_fmt_bin_unary.tnc" << 'TNC_EOF'
proc f(a: i32, b: i32, p: *i32): i32 {
    let x: i32 = a * p.*;
    let y: i32 = a * -b;
    return x + y;
}
proc main(): c_int { return 0; }
TNC_EOF
"$TINOC" fmt --stdin < "$TMP_DIR/p1_r2_fmt_bin_unary.tnc" > "$TMP_DIR/p1_r2_out1.tnc" 2>/dev/null
"$TINOC" fmt --stdin < "$TMP_DIR/p1_r2_out1.tnc" > "$TMP_DIR/p1_r2_out2.tnc" 2>/dev/null
if grep -q 'a \* -b' "$TMP_DIR/p1_r2_out1.tnc" \
   && diff -q "$TMP_DIR/p1_r2_out1.tnc" "$TMP_DIR/p1_r2_out2.tnc" > /dev/null; then
    printf "  %s✓%s %-34s %sreviewer fmt edge ok%s\n" "$C_GREEN" "$C_RESET" "p1_r2_fmt_bin_unary" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
else
    printf "  %s✗%s %-34s %s(fmt mismatch)%s\n" "$C_RED" "$C_RESET" "p1_r2_fmt_bin_unary" "$C_DIM" "$C_RESET"
    failed=$((failed + 1))
fi

# 5d. P2 Audit Regression Tests (P2-1 through P2-19 + P2-27)
printf "\n%stinoc%s %s▸%s P2 audit regression tests\n" "$C_BOLD" "$C_RESET" "$C_CYAN" "$C_RESET"
printf "%s\n" "$RULE"

# P2-1: Builtin typo suggestions built from BUILTINS[]
cat > "$TMP_DIR/p2_1_isfn.tnc" << 'TNC_EOF'
proc main(): c_int {
    let b: bool = @is_fnn(i32);
    if b { return 1; }
    return 0;
}
TNC_EOF
run_cli_expect "p2_1_suggest_is_fn" 1 "is_fn" check "$TMP_DIR/p2_1_isfn.tnc"

cat > "$TMP_DIR/p2_1_offsetof.tnc" << 'TNC_EOF'
struct S { a: i32; b: i32; }
proc main(): c_int {
    let o: usize = @offset_oof(S, b);
    return @cast(c_int, o);
}
TNC_EOF
run_cli_expect "p2_1_suggest_offset_of" 1 "offset_of" check "$TMP_DIR/p2_1_offsetof.tnc"

# P2-2: Reject casting immutable pointer via usize to *mut T, allow *mut void
run_fail_test "p2_2_const_ptr_usize_mut_direct" 'proc main(): c_int { let x: i32 = 1; let p: *mut i32 = @cast(*mut i32, @cast(usize, &raw x)); p.* = 2; return x; }'
run_fail_test "p2_2_const_ptr_usize_mut_var" 'proc main(): c_int { let x: i32 = 1; let a: usize = @cast(usize, &raw x); let p: *mut i32 = @cast(*mut i32, a); p.* = 2; return x; }'
cat > "$TMP_DIR/p2_2_opaque_void.tnc" << 'TNC_EOF'
proc main(): c_int {
    let x: i32 = 42;
    let vp: *mut void = @cast(*mut void, @cast(usize, &raw x));
    if vp != nullptr { return 0; }
    return 1;
}
TNC_EOF
run_pass_test "$TMP_DIR/p2_2_opaque_void.tnc" 0

# P2-3: Constant signed integer overflow detection
run_fail_test "p2_3_const_i8_add_overflow" 'const BAD: i8 = 100 + 50; proc main(): c_int { return @cast(c_int, BAD); }'
run_fail_test "p2_3_const_i8_neg_min_overflow" 'const MIN8: i8 = -128; const BAD: i8 = -MIN8; proc main(): c_int { return @cast(c_int, BAD); }'
cat > "$TMP_DIR/p2_3_const_valid_bounds.tnc" << 'TNC_EOF'
const MIN8: i8 = -128;
const MAX8: i8 = 127;
const BIG: i32 = 1000 * 1000;
proc main(): c_int {
    if @cast(i32, MIN8) == -128 and MAX8 == 127 and BIG == 1000000 { return 0; }
    return 1;
}
TNC_EOF
run_pass_test "$TMP_DIR/p2_3_const_valid_bounds.tnc" 0

# P2-4: when for invalid field access deferred in dead when branch, error in live branch
cat > "$TMP_DIR/p2_4_dead_when.tnc" << 'TNC_EOF'
struct P { x: i32; }
proc check_fields(v: $T): i32 {
    let _ = v;
    mut n: i32 = 0;
    when for @fields_of($T) -> f {
        when false {
            let _ = f.bogus_field;
        }
        n += 1;
    }
    return n;
}
proc main(): c_int {
    let p: P = .{ .x = 1 };
    if check_fields(p) == 1 { return 0; }
    return 1;
}
TNC_EOF
run_pass_test "$TMP_DIR/p2_4_dead_when.tnc" 0
run_fail_test "p2_4_live_when_bogus" 'struct P { x: i32; } proc check_fields(v: $T): i32 { let _ = v; when for @fields_of($T) -> f { when true { let _ = f.bogus_field; } } return 0; } proc main(): c_int { let p: P = .{ .x = 1 }; return check_fields(p); }'

# P2-5: Cyclic generic enum detection
run_fail_test "p2_5_cyclic_generic_enum" 'enum Loop($T) : Loop($T) { A } proc main(): c_int { let _ = Loop(i32).A; return 0; }'
cat > "$TMP_DIR/p2_5_valid_generic_enum.tnc" << 'TNC_EOF'
enum Val($T) : $T {
    Zero = 0,
    One = 1,
}
proc main(): c_int {
    let a: Val(i32) = Val(i32).Zero;
    let b: Val(i32) = Val(i32).One;
    if @cast(i32, a) == 0 and @cast(i32, b) == 1 { return 0; }
    return 1;
}
TNC_EOF
run_pass_test "$TMP_DIR/p2_5_valid_generic_enum.tnc" 0

# P2-6: Parameterized enum member lookup (e.g., Tag(-1).Next)
cat > "$TMP_DIR/p2_6_param_enum_member.tnc" << 'TNC_EOF'
enum Tag($N: i32) {
    Base = $N,
    Next,
}
proc main(): c_int {
    let a: Tag(-1) = Tag(-1).Base;
    let b: Tag(-1) = Tag(-1).Next;
    if @cast(i32, a) == -1 and @cast(i32, b) == 0 { return 0; }
    return 1;
}
TNC_EOF
run_pass_test "$TMP_DIR/p2_6_param_enum_member.tnc" 0

# P2-7: Left-to-right evaluation order with RHS try/catch hoisting
cat > "$TMP_DIR/p2_7_eval_order_try.tnc" << 'TNC_EOF'
enum E : error { Fail }
mut g_log: i32 = 0;
proc first(): i32 {
    g_log = g_log * 10 + 1;
    return 10;
}
proc second(): E!i32 {
    g_log = g_log * 10 + 2;
    return 20;
}
proc add_pair(a: i32, b: i32): i32 {
    return a + b;
}
proc run_binop(): E!i32 {
    return first() + try second();
}
proc run_call(): E!i32 {
    return add_pair(first(), try second());
}
proc main(): c_int {
    g_log = 0;
    let r1: i32 = run_binop() catch { return 1; };
    if r1 != 30 or g_log != 12 { return 2; }
    g_log = 0;
    let r2: i32 = run_call() catch { return 3; };
    if r2 != 30 or g_log != 12 { return 4; }
    return 0;
}
TNC_EOF
run_pass_test "$TMP_DIR/p2_7_eval_order_try.tnc" 0

# P2-8: Compound assignment evaluates LHS address before RHS
cat > "$TMP_DIR/p2_8_compound_assign_order.tnc" << 'TNC_EOF'
mut g_idx: usize = 0;
proc next_idx(): usize {
    let cur: usize = g_idx;
    g_idx += 1;
    return cur;
}
proc rhs_val(): i32 {
    g_idx += 10;
    return 5;
}
proc main(): c_int {
    mut arr: [4]i32 = [1, 2, 3, 4];
    arr[next_idx()] += rhs_val();
    // LHS index must have been evaluated as 0 before rhs_val() incremented g_idx
    if arr[0] == 6 and arr[1] == 2 and g_idx == 11 { return 0; }
    return 1;
}
TNC_EOF
run_pass_test "$TMP_DIR/p2_8_compound_assign_order.tnc" 0

# P2-9: Non-test tinoc_assert carries TNC_UNUSED
cat > "$TMP_DIR/p2_9_unused_assert.tnc" << 'TNC_EOF'
proc main(): c_int { @assert(true); return 0; }
TNC_EOF
"$TINOC" emit "$TMP_DIR/p2_9_unused_assert.tnc" -o "$TMP_DIR/p2_9_unused_assert.c" >/dev/null 2>&1 || true
if grep -q 'TNC_UNUSED.*tinoc_assert' "$TMP_DIR/p2_9_unused_assert.c"; then
    printf "  %s✓%s %-34s %sTNC_UNUSED on tinoc_assert%s\n" "$C_GREEN" "$C_RESET" "p2_9_emit_c_unused_assert" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
else
    printf "  %s✗%s %-34s %s(missing TNC_UNUSED)%s\n" "$C_RED" "$C_RESET" "p2_9_emit_c_unused_assert" "$C_DIM" "$C_RESET"
    failed=$((failed + 1))
fi

# P2-10: libtcc rejects --lib and --shared cleanly
cat > "$TMP_DIR/p2_10_lib.tnc" << 'TNC_EOF'
pub proc add(a: i32, b: i32): i32 { return a + b; }
TNC_EOF
run_cli_expect "p2_10_tcc_reject_lib" 1 "libtcc" build --cc builtin --lib "$TMP_DIR/p2_10_lib.tnc" -o "$TMP_DIR/p2_10_lib.a"
run_cli_expect "p2_10_tcc_reject_shared" 1 "libtcc" build --cc builtin --shared "$TMP_DIR/p2_10_lib.tnc" -o "$TMP_DIR/p2_10_lib.so"

# P2-11: libtcc compiles c_sources from tinoc.tncc
mkdir -p "$TMP_DIR/p2_11_proj/src"
cat > "$TMP_DIR/p2_11_proj/tinoc.tncc" << 'TNC_EOF'
{
    package: { name: "p2_11_proj", kind: "bin", entry: "src/main.tnc" },
    build: { c_sources: ["src/helper.c"] }
}
TNC_EOF
cat > "$TMP_DIR/p2_11_proj/src/helper.c" << 'C_EOF'
int p2_11_c_add(int a, int b) { return a + b; }
C_EOF
cat > "$TMP_DIR/p2_11_proj/src/main.tnc" << 'TNC_EOF'
extern proc p2_11_c_add(a: c_int, b: c_int): c_int;
proc main(): c_int {
    if p2_11_c_add(19, 23) == 42 { return 0; }
    return 1;
}
TNC_EOF
TINOC_ABS="$(cd "$(dirname "$TINOC")" && pwd)/$(basename "$TINOC")"
if (cd "$TMP_DIR/p2_11_proj" && "$TINOC_ABS" run --cc builtin >/dev/null 2>&1); then
    printf "  %s✓%s %-34s %slibtcc compiles c_sources%s\n" "$C_GREEN" "$C_RESET" "p2_11_tcc_c_sources_run" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
else
    printf "  %s✗%s %-34s %s(libtcc c_sources failed)%s\n" "$C_RED" "$C_RESET" "p2_11_tcc_c_sources_run" "$C_DIM" "$C_RESET"
    failed=$((failed + 1))
fi

# P2-12: tinoc test --all checks files without literal #test
mkdir -p "$TMP_DIR/p2_12_dir"
cat > "$TMP_DIR/p2_12_dir/broken_helper.tnc" << 'TNC_EOF'
proc bad_helper(): i32 {
    return "not an int";
}
TNC_EOF
if (cd "$TMP_DIR/p2_12_dir" && "$TINOC_ABS" test --all --cc "$CC" >/dev/null 2>&1); then
    printf "  %s✗%s %-34s %s(expected failure on broken file with --all)%s\n" "$C_RED" "$C_RESET" "p2_12_test_all_checks_non_test" "$C_DIM" "$C_RESET"
    failed=$((failed + 1))
else
    printf "  %s✓%s %-34s %s--all compiles non-#test files%s\n" "$C_GREEN" "$C_RESET" "p2_12_test_all_checks_non_test" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
fi

# P2-13: tncc lockfile allows dotted package names
mkdir -p "$TMP_DIR/p2_13_pkg/src" "$TMP_DIR/p2_13_pkg/deps/foo.v2/src"
cat > "$TMP_DIR/p2_13_pkg/deps/foo.v2/tinoc.tncc" << 'TNC_EOF'
{
    package: { name: "foo.v2", kind: "lib", entry: "src/lib.tnc" }
}
TNC_EOF
cat > "$TMP_DIR/p2_13_pkg/deps/foo.v2/src/lib.tnc" << 'TNC_EOF'
pub proc val(): i32 { return 7; }
TNC_EOF
cat > "$TMP_DIR/p2_13_pkg/tinoc.tncc" << 'TNC_EOF'
{
    package: { name: "app", kind: "bin", entry: "src/main.tnc" }
}
TNC_EOF
cat > "$TMP_DIR/p2_13_pkg/tinoc.lock" << 'TNC_EOF'
{
    version: 1,
    packages: {
        "foo.v2": { git: "https://example.com/foo.git", rev: "0123456789abcdef0123456789abcdef01234567" }
    }
}
TNC_EOF
cat > "$TMP_DIR/p2_13_pkg/src/main.tnc" << 'TNC_EOF'
proc main(): c_int { return 0; }
TNC_EOF
if (cd "$TMP_DIR/p2_13_pkg" && "$TINOC_ABS" pkg list >/dev/null 2>&1 && "$TINOC_ABS" check >/dev/null 2>&1); then
    printf "  %s✓%s %-34s %slockfile dotted pkg name ok%s\n" "$C_GREEN" "$C_RESET" "p2_13_lockfile_dotted_name" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
else
    printf "  %s✗%s %-34s %s(lockfile dotted name rejected)%s\n" "$C_RED" "$C_RESET" "p2_13_lockfile_dotted_name" "$C_DIM" "$C_RESET"
    failed=$((failed + 1))
fi

# P2-14..P2-18: Formatter fixes
cat > "$TMP_DIR/p2_fmt_suite.tnc" << 'TNC_EOF'
import .{ a; b; };

enum Color {
    Red,
    Blue,
}

proc get_buf(): []u8 {
    mut arr: [2]u8 = [1, 2];
    return arr[0..2];
}

proc test_when_for(): i32 {
    mut sum: i32 = 0;
    when for [1, 2, 3] -> x {
        sum += x;
    }
    return sum;
}
TNC_EOF
"$TINOC" fmt --stdin < "$TMP_DIR/p2_fmt_suite.tnc" > "$TMP_DIR/p2_fmt_out1.tnc" 2>/dev/null || true
"$TINOC" fmt --stdin < "$TMP_DIR/p2_fmt_out1.tnc" > "$TMP_DIR/p2_fmt_out2.tnc" 2>/dev/null || true
if [ -s "$TMP_DIR/p2_fmt_out1.tnc" ] \
   && grep -q 'import \.{' "$TMP_DIR/p2_fmt_out1.tnc" \
   && grep -q 'proc get_buf(): \[\]u8' "$TMP_DIR/p2_fmt_out1.tnc" \
   && diff -q "$TMP_DIR/p2_fmt_out1.tnc" "$TMP_DIR/p2_fmt_out2.tnc" > /dev/null; then
    printf "  %s✓%s %-34s %sfmt P2-14..18 preserved + idempotent%s\n" "$C_GREEN" "$C_RESET" "p2_14_18_fmt_suite" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
else
    printf "  %s✗%s %-34s %s(fmt P2-14..18 mismatch)%s\n" "$C_RED" "$C_RESET" "p2_14_18_fmt_suite" "$C_DIM" "$C_RESET"
    cat "$TMP_DIR/p2_fmt_out1.tnc" >&2
    failed=$((failed + 1))
fi

# P2-15: fmt refuses to format broken syntax (non-zero exit + empty stdout)
printf 'proc broken( { ???\n' > "$TMP_DIR/p2_15_bad.tnc"
p2_15_rc=0
"$TINOC" fmt --stdin < "$TMP_DIR/p2_15_bad.tnc" > "$TMP_DIR/p2_15_out.tnc" 2>/dev/null || p2_15_rc=$?
if [ "$p2_15_rc" -ne 0 ] && [ ! -s "$TMP_DIR/p2_15_out.tnc" ]; then
    printf "  %s✓%s %-34s %sfmt rejects syntax errors%s\n" "$C_GREEN" "$C_RESET" "p2_15_fmt_reject_syntax_err" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
else
    printf "  %s✗%s %-34s %s(rc=%d, out_size=%s)%s\n" "$C_RED" "$C_RESET" "p2_15_fmt_reject_syntax_err" "$C_DIM" "$p2_15_rc" "$(wc -c < "$TMP_DIR/p2_15_out.tnc")" "$C_RESET"
    failed=$((failed + 1))
fi

# P2-19: LSP immediate hover after didChange (no stale debounce)
if python3 - "$TINOC" "$TMP_DIR" << 'PY_EOF'
import json, os, subprocess, sys

tinoc_bin, tmp_dir = sys.argv[1], sys.argv[2]
doc_path = os.path.join(tmp_dir, "p2_19_hover.tnc")
uri = "file://" + os.path.abspath(doc_path)
v1 = "proc main(): c_int {\n    let val: i32 = 1;\n    return val;\n}\n"
v2 = "proc main(): c_int {\n    let val: i64 = 1;\n    return @cast(c_int, val);\n}\n"
with open(doc_path, "w") as f:
    f.write(v1)

p = subprocess.Popen([tinoc_bin, "lsp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
def send(msg):
    body = json.dumps(msg).encode("utf-8")
    p.stdin.write(f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body)
    p.stdin.flush()

def recv_id(target_id):
    while True:
        headers = {}
        while True:
            line = p.stdout.readline()
            if not line or line == b"\r\n":
                break
            k, v = line.decode("ascii").split(":", 1)
            headers[k.strip().lower()] = v.strip()
        n = int(headers["content-length"])
        msg = json.loads(p.stdout.read(n).decode("utf-8"))
        if msg.get("id") == target_id:
            return msg

send({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"processId":None,"rootUri":"file://"+os.path.abspath(tmp_dir),"capabilities":{}}})
recv_id(1)
send({"jsonrpc":"2.0","method":"initialized","params":{}})
send({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":uri,"languageId":"tinoc","version":1,"text":v1}}})
# Immediately change i32 -> i64 and send hover with zero sleep (inside 40ms debounce window)
send({"jsonrpc":"2.0","method":"textDocument/didChange","params":{"textDocument":{"uri":uri,"version":2},"contentChanges":[{"text":v2}]}})
send({"jsonrpc":"2.0","id":2,"method":"textDocument/hover","params":{"textDocument":{"uri":uri},"position":{"line":1,"character":9}}})
resp = recv_id(2)
send({"jsonrpc":"2.0","id":3,"method":"shutdown","params":None})
recv_id(3)
send({"jsonrpc":"2.0","method":"exit","params":None})
p.wait(timeout=5)
text = json.dumps(resp.get("result") or {})
assert "i64" in text, f"Expected i64 in immediate post-didChange hover, got: {text}"
PY_EOF
then
    printf "  %s✓%s %-34s %simmediate post-didChange hover ok%s\n" "$C_GREEN" "$C_RESET" "p2_19_lsp_immediate_hover" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
else
    printf "  %s✗%s %-34s %s(stale hover after didChange)%s\n" "$C_RED" "$C_RESET" "p2_19_lsp_immediate_hover" "$C_DIM" "$C_RESET"
    failed=$((failed + 1))
fi

# P2-27: Mutex.lock() on deinitialized mutex traps instead of running unlocked
cat > "$TMP_DIR/p2_27_dead_mutex.tnc" << 'TNC_EOF'
import std.sync;
proc main(): c_int {
    mut m: sync.Mutex = sync.Mutex.init() catch { return 0; };
    m.deinit();
    m.lock();
    return 0;
}
TNC_EOF
if "$TINOC" build --cc "$CC" -std=std "$TMP_DIR/p2_27_dead_mutex.tnc" -o "$TMP_DIR/p2_27_dead_mutex" >/dev/null 2>&1; then
    p2_27_rc=0
    "$TMP_DIR/p2_27_dead_mutex" >/dev/null 2>&1 || p2_27_rc=$?
    if [ "$p2_27_rc" -ne 0 ]; then
        printf "  %s✓%s %-34s %sdead Mutex.lock traps (rc=%d)%s\n" "$C_GREEN" "$C_RESET" "p2_27_dead_mutex_traps" "$C_DIM" "$p2_27_rc" "$C_RESET"
        passed=$((passed + 1))
    else
        printf "  %s✗%s %-34s %s(dead Mutex.lock silently succeeded)%s\n" "$C_RED" "$C_RESET" "p2_27_dead_mutex_traps" "$C_DIM" "$C_RESET"
        failed=$((failed + 1))
    fi
else
    printf "  %s✗%s %-34s %s(failed to build dead mutex test)%s\n" "$C_RED" "$C_RESET" "p2_27_dead_mutex_traps" "$C_DIM" "$C_RESET"
    failed=$((failed + 1))
fi

# R1: const-pointer provenance propagates across mut reassignment and @bit_cast
cat > "$TMP_DIR/p2_r1_const_ptr_reassign.tnc" << 'TNC_EOF'
proc main(): c_int {
    let x: i32 = 42;
    let cp: *i32 = &raw x;
    mut addr: usize = 0;
    addr = @cast(usize, cp);
    let mp: *mut i32 = @cast(*mut i32, addr);
    mp.* = 99;
    return 0;
}
TNC_EOF
run_cli_expect "p2_r1_const_ptr_mut_reassign" 1 "const" check "$TMP_DIR/p2_r1_const_ptr_reassign.tnc"

# R2: narrow signed const division overflow (-128 / -1 as i8) rejected
cat > "$TMP_DIR/p2_r2_const_i8_div.tnc" << 'TNC_EOF'
const BAD: i8 = @cast(i8, -128) / @cast(i8, -1);
proc main(): c_int { return @cast(c_int, BAD); }
TNC_EOF
run_cli_expect "p2_r2_const_i8_div_overflow" 1 "overflow" check "$TMP_DIR/p2_r2_const_i8_div.tnc"

# R4: mutable read in LHS/arg evaluated before RHS try/catch mutates it
cat > "$TMP_DIR/p2_r4_read_before_try.tnc" << 'TNC_EOF'
enum E : error { Boom }
proc mutate_and_ok(p: &mut i32): E!i32 {
    p.& = 100;
    return 5;
}
proc helper(): E!i32 {
    mut x: i32 = 10;
    return x + (try mutate_and_ok(&mut x));
}
proc main(): c_int {
    let v: i32 = helper() catch { return 1; };
    if v == 15 { return 0; }
    return 2;
}
TNC_EOF
run_cli_expect "p2_r4_read_before_try" 0 "" run --cc "$CC" "$TMP_DIR/p2_r4_read_before_try.tnc"

# R6: lockfile rejects leading-dot and double-dot dependency names
mkdir -p "$TMP_DIR/p2_r6_pkg/src"
cat > "$TMP_DIR/p2_r6_pkg/tinoc.toml" << 'TOML_EOF'
[package]
name = "r6pkg"
version = "0.1.0"
edition = "2026"
TOML_EOF
cat > "$TMP_DIR/p2_r6_pkg/tinoc.lock" << 'LOCK_EOF'
version = 1

[[package]]
name = ".hidden"
version = "1.0.0"
source = "registry"
checksum = "sha256:0000"
LOCK_EOF
cat > "$TMP_DIR/p2_r6_pkg/src/main.tnc" << 'TNC_EOF'
proc main(): c_int { return 0; }
TNC_EOF
p2_r6_out=$( (cd "$TMP_DIR/p2_r6_pkg" && "$TINOC_ABS" build --locked 2>&1) ) || p2_r6_rc=$?
p2_r6_rc=${p2_r6_rc:-0}
if [ "$p2_r6_rc" -ne 0 ]; then
    printf "  %s✓%s %-34s %srejected leading-dot lockfile name%s
" "$C_GREEN" "$C_RESET" "p2_r6_lockfile_reject_leading_dot" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
else
    printf "  %s✗%s %-34s %s(accepted leading-dot lockfile name: %s)%s
" "$C_RED" "$C_RESET" "p2_r6_lockfile_reject_leading_dot" "$C_DIM" "$p2_r6_out" "$C_RESET"
    failed=$((failed + 1))
fi

# 5e. Offline Guide (`tinoc guide`) tests (Step 1)
printf "\n%stinoc%s %s▸%s offline guide (tinoc guide)\n" "$C_BOLD" "$C_RESET" "$C_CYAN" "$C_RESET"
printf "%s\n" "$RULE"

run_guide_json_check() {
    g_name="$1"
    g_want_rc="$2"
    g_py_expr="$3"
    shift 3
    g_rc=0
    g_out=$("$TINOC" "$@" 2>/dev/null) || g_rc=$?
    if [ "$g_rc" -ne "$g_want_rc" ]; then
        printf "  %s✗%s %-34s %sexpected rc=%d, got rc=%d%s\n" "$C_RED" "$C_RESET" "$g_name" "$C_DIM" "$g_want_rc" "$g_rc" "$C_RESET"
        failed=$((failed + 1))
        return
    fi
    if command -v python3 >/dev/null 2>&1; then
        if printf '%s' "$g_out" | python3 -c "import sys, json; d = json.load(sys.stdin); assert ($g_py_expr)" >/dev/null 2>&1; then
            printf "  %s✓%s %-34s %sexit %d (json ok)%s\n" "$C_GREEN" "$C_RESET" "$g_name" "$C_DIM" "$g_rc" "$C_RESET"
            passed=$((passed + 1))
        else
            printf "  %s✗%s %-34s %sjson check failed (%s)%s\n" "$C_RED" "$C_RESET" "$g_name" "$C_DIM" "$g_py_expr" "$C_RESET"
            failed=$((failed + 1))
        fi
    else
        printf "  %s✓%s %-34s %sexit %d (no python3)%s\n" "$C_GREEN" "$C_RESET" "$g_name" "$C_DIM" "$g_rc" "$C_RESET"
        passed=$((passed + 1))
    fi
}

run_cli_expect "guide_default_start"        0 "Tinoc Quickstart"        guide
run_cli_expect "guide_default_plain"        0 "Topics"                  guide --plain
run_guide_json_check "guide_default_json"   0 "d['id'] == 'start' and len(d['body']) > 100" guide --json
run_cli_expect "guide_list_text"            0 "13 offline cards"        guide list
run_cli_expect "guide_list_alias_ls"        0 "13 offline cards"        guide ls
run_guide_json_check "guide_list_json"      0 "d['count'] == 13 and len(d['topics']) == 13" guide list --json
run_cli_expect "guide_topic_agent"          0 "Write This, Not That"    guide agent
run_cli_expect "guide_topic_syntax"         0 "Keywords (28)"           guide syntax
run_cli_expect "guide_topic_memory"         0 "TrackingAllocator"       guide memory
run_cli_expect "guide_topic_errors"         0 "enum ParseErr : error"   guide errors
run_cli_expect "guide_topic_std"            0 "49 Files"                guide std
run_cli_expect "guide_topic_io"             0 "exec_argv_capture"       guide io
run_cli_expect "guide_topic_net"            0 "UnsupportedScheme"       guide net
run_cli_expect "guide_topic_concurrency"    0 "CLOCK_MONOTONIC"         guide concurrency
run_cli_expect "guide_topic_ffi"            0 "tinoc:link-lib="         guide ffi
run_cli_expect "guide_topic_testing"        0 "TrackingAllocator"       guide testing
run_cli_expect "guide_topic_projects"       0 "tinoc.tncc"              guide projects
run_cli_expect "guide_topic_traps"          0 "Const-pointer provenance" guide traps
run_cli_expect "guide_alias_ai"             0 "Tinoc AI Agent Bootstrap" guide ai
run_cli_expect "guide_alias_c"              0 "C Interop (FFI)"         guide c
run_cli_expect "guide_alias_gotchas"        0 "Common Traps & Gotchas"  guide gotchas
run_cli_expect "guide_case_insensitive"     0 "Memory, Ownership"       guide MEMORY
run_guide_json_check "guide_topic_json"     0 "d['id'] == 'traps' and 'gotchas' in d['aliases'] and len(d['body']) > 100" guide traps --json
run_cli_expect "guide_all_text"             0 "Common Traps & Gotchas"  guide --all
run_guide_json_check "guide_all_json"       0 "d['count'] == 13 and all(len(t['body']) > 50 for t in d['topics'])" guide --all --json
run_cli_expect "guide_search_basic"         0 "Arena.create"            guide search Arena
run_cli_expect "guide_search_multiword"     0 "block-scoped LIFO"       guide search block-scoped LIFO
run_guide_json_check "guide_search_json"    0 "d['total_matches'] > 0 and len(d['hits']) > 0" guide search TrackingAllocator --json
run_guide_json_check "guide_search_nomatch" 0 "d['total_matches'] == 0 and d['hits'] == []" guide search zzz_no_such_symbol_999 --json
run_cli_expect "guide_search_empty_err"     1 "expected search query"   guide search
run_cli_expect "guide_unknown_suggest"      1 "did you mean 'tinoc guide memory'" guide memry
run_guide_json_check "guide_unknown_json"   1 "d['suggestion'] == 'memory' and d['topic'] == 'memry'" guide memry --json
run_cli_expect "guide_extra_arg_err"        1 "unexpected extra argument" guide memory extra
run_cli_expect "guide_list_extra_err"       1 "unexpected extra argument" guide list extra
run_cli_expect "guide_all_extra_err"        1 "unexpected extra argument" guide --all memory
run_cli_expect "guide_search_dashdash"      0 "tinoc build --release"     guide search -- --release
run_cli_expect "guide_search_whitespace"    1 "expected search query"     guide search "   "
run_cli_expect "guide_find_alias"           0 "Arena.create"              guide find Arena
run_guide_json_check "guide_search_meta"    0 "d['total_matches'] > 0 and any(h['id'] == 'traps' for h in d['hits'])" guide search pitfalls --json
run_guide_json_check "guide_unknown_nosugg" 1 "'suggestion' not in d and d['error'] == 'unknown guide topic'" guide zzzzzzzzz --json
# Verify --plain emits zero ANSI escapes
if "$TINOC" guide --plain | grep -q "$(printf '\033')"; then
    printf "  %s✗%s %-34s %s(--plain emitted ANSI escape)%s\n" "$C_RED" "$C_RESET" "guide_plain_no_ansi" "$C_DIM" "$C_RESET"
    failed=$((failed + 1))
else
    printf "  %s✓%s %-34s %szero ANSI escapes%s\n" "$C_GREEN" "$C_RESET" "guide_plain_no_ansi" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
fi

# Verify guide works outside any project directory (no tinoc.tncc)
mkdir -p "$TMP_DIR/guide_outside_proj"
g_out_rc=0
g_out_txt=$( (cd "$TMP_DIR/guide_outside_proj" && "$TINOC_ABS" guide agent 2>&1) ) || g_out_rc=$?
if [ "$g_out_rc" -eq 0 ] && printf '%s' "$g_out_txt" | grep -q "Write This, Not That"; then
    printf "  %s✓%s %-34s %sworks outside any project%s\n" "$C_GREEN" "$C_RESET" "guide_outside_project" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
else
    printf "  %s✗%s %-34s %s(rc=%d)%s\n" "$C_RED" "$C_RESET" "guide_outside_project" "$C_DIM" "$g_out_rc" "$C_RESET"
    failed=$((failed + 1))
fi

# Verify scripts/gen_guide.py --check (zero drift between docs/guide/ and src/guide_data.h)
g_chk_rc=0
python3 scripts/gen_guide.py --check >/dev/null 2>&1 || g_chk_rc=$?
if [ "$g_chk_rc" -eq 0 ]; then
    printf "  %s✓%s %-34s %sdocs/guide synced with guide_data.h%s\n" "$C_GREEN" "$C_RESET" "guide_gen_check" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
else
    printf "  %s✗%s %-34s %s(guide_data.h out of sync)%s\n" "$C_RED" "$C_RESET" "guide_gen_check" "$C_DIM" "$C_RESET"
    failed=$((failed + 1))
fi

# 5f. Structured --json Diagnostics & Test Runner tests (Step 2)
printf "\n%stinoc%s %s▸%s structured --json diagnostics & test runner\n" "$C_BOLD" "$C_RESET" "$C_CYAN" "$C_RESET"
printf "%s\n" "$RULE"

run_json_check() {
    jc_name="$1"
    jc_want_rc="$2"
    jc_py_expr="$3"
    shift 3
    if ! command -v python3 >/dev/null 2>&1; then
        printf "  %s✓%s %-34s %s(skipped: no python3)%s\n" "$C_GREEN" "$C_RESET" "$jc_name" "$C_DIM" "$C_RESET"
        passed=$((passed + 1))
        return
    fi
    jc_out="$TMP_DIR/${jc_name}.stdout.json"
    jc_err="$TMP_DIR/${jc_name}.stderr.txt"
    jc_rc=0
    "$TINOC" "$@" >"$jc_out" 2>"$jc_err" || jc_rc=$?
    if [ "$jc_rc" -ne "$jc_want_rc" ]; then
        printf "  %s✗%s %-34s %s(exit=%d, want %d)%s\n" "$C_RED" "$C_RESET" "$jc_name" "$C_DIM" "$jc_rc" "$jc_want_rc" "$C_RESET"
        failed=$((failed + 1))
        return
    fi
    if python3 - "$jc_out" "$jc_err" "$jc_py_expr" <<'PYEOF'
import json, sys
raw = open(sys.argv[1], "rb").read().decode("utf-8")
err = open(sys.argv[2], "rb").read().decode("utf-8", errors="replace")
d = json.loads(raw)
ok = eval(sys.argv[3], {"d": d, "err": err, "raw": raw})
sys.exit(0 if ok else 1)
PYEOF
    then
        printf "  %s✓%s %-34s %sjson ok (rc=%d)%s\n" "$C_GREEN" "$C_RESET" "$jc_name" "$C_DIM" "$jc_rc" "$C_RESET"
        passed=$((passed + 1))
    else
        printf "  %s✗%s %-34s %s(json assertion failed)%s\n" "$C_RED" "$C_RESET" "$jc_name" "$C_DIM" "$C_RESET"
        failed=$((failed + 1))
    fi
}

JDIR="$TMP_DIR/step2_json"
rm -rf "$JDIR"
mkdir -p "$JDIR/empty_dir" "$JDIR/dir_ok" "$JDIR/dir_mix" "$JDIR/dir_err" "$JDIR/dir_empty"

cat >"$JDIR/ok.tnc" <<'EOF'
proc add(a: i32, b: i32): i32 {
    return a + b;
}
proc main(): i32 {
    return add(1, 2) - 3;
}
EOF

cat >"$JDIR/lex_err.tnc" <<'EOF'
proc main(): i32 {
    const s = "unterminated
    return 0;
}
EOF

cat >"$JDIR/parse_err.tnc" <<'EOF'
proc main(): i32 {
    const x = ;
    return 0;
}
EOF

cat >"$JDIR/type_err.tnc" <<'EOF'
proc main(): i32 {
    const x: i32 = "hello";
    return x;
}
EOF

cat >"$JDIR/sema_err.tnc" <<'EOF'
proc main(): i32 {
    return missing_var_xyz;
}
EOF

cat >"$JDIR/multi_err.tnc" <<'EOF'
proc main(): i32 {
    const a: i32 = "one";
    const b: i32 = "two";
    return a + b;
}
EOF

cat >"$JDIR/test_ok.tnc" <<'EOF'
#test "adds two"
proc t_add() {
    @assert(2 + 2 == 4);
}
#test "subs two"
proc t_sub() {
    @assert(5 - 2 == 3);
}
EOF

cat >"$JDIR/test_fail.tnc" <<'EOF'
#test "pass one"
proc t_pass() {
    @assert(true);
}
#test "fail one"
proc t_fail() {
    @assert(1 == 2);
}
EOF

cat >"$JDIR/test_errunion.tnc" <<'EOF'
enum Boom : error { Exploded }
proc might_fail(): Boom!void {
    return Boom.Exploded;
}
#test "returns error union"
proc t_eu(): Boom!void {
    try might_fail();
}
EOF

cat >"$JDIR/test_noisy.tnc" <<'EOF'
import std.io;
#test "prints to stdout"
proc t_noisy() {
    io.println("NOISY_STDOUT_LINE");
    @assert(10 == 10);
}
EOF

cat >"$JDIR/test_quotes.tnc" <<'EOF'
#test "handles \"quotes\" and \\slash"
proc t_q() {
    @assert(true);
}
EOF

cat >"$JDIR/test_bad_compile.tnc" <<'EOF'
#test "broken"
proc t_bad() {
    const x: i32 = "nope";
}
EOF

cat >"$JDIR/dir_ok/helper.tnc" <<'EOF'
pub proc twice(x: i32): i32 { return x * 2; }
EOF
cat >"$JDIR/dir_ok/a_test.tnc" <<'EOF'
#test "a1"
proc t_a1() { @assert(1 == 1); }
EOF
cat >"$JDIR/dir_ok/b_test.tnc" <<'EOF'
#test "b1"
proc t_b1() { @assert(2 == 2); }
EOF

cp "$JDIR/dir_ok/a_test.tnc" "$JDIR/dir_mix/a_test.tnc"
cp "$JDIR/test_fail.tnc" "$JDIR/dir_mix/b_test.tnc"

cp "$JDIR/dir_ok/a_test.tnc" "$JDIR/dir_err/a_test.tnc"
cp "$JDIR/test_bad_compile.tnc" "$JDIR/dir_err/b_bad.tnc"

run_cli_expect "json_flag_in_help" 0 "check/test/guide/doc: emit structured JSON" --help
run_json_check "check_json_ok"          0 "d['command'] == 'check' and d['ok'] is True and d['error_count'] == 0 and d['warning_count'] == 0 and d['diagnostics'] == [] and err == ''" check --json "$JDIR/ok.tnc"
run_json_check "check_json_eval_ok"     0 "d['ok'] is True and d['file'] == '<eval>' and d['error_count'] == 0 and err == ''" check --json -e "proc main(): i32 { return 0; }"
run_json_check "check_json_version"     0 "d['version'] == 'beta-v1.0-p1' and d['truncated'] is False" check --json "$JDIR/ok.tnc"
run_json_check "check_json_lex_err"     1 "d['ok'] is False and d['error_count'] >= 1 and d['diagnostics'][0]['stage'] == 'LEX' and d['diagnostics'][0]['line'] == 2 and err == ''" check --json "$JDIR/lex_err.tnc"
run_json_check "check_json_parse_err"   1 "d['ok'] is False and d['error_count'] >= 1 and d['diagnostics'][0]['stage'] == 'PARSE' and d['diagnostics'][0]['line'] == 2 and err == ''" check --json "$JDIR/parse_err.tnc"
run_json_check "check_json_type_err"    1 "d['ok'] is False and d['error_count'] >= 1 and d['diagnostics'][0]['stage'] == 'TYPE' and d['diagnostics'][0]['severity'] == 'error' and d['diagnostics'][0]['line'] == 2 and d['diagnostics'][0]['col'] >= 1 and 'str' in d['diagnostics'][0]['found'] and 'i32' in d['diagnostics'][0]['expected'] and err == ''" check --json "$JDIR/type_err.tnc"
run_json_check "check_json_sema_err"    1 "d['ok'] is False and d['error_count'] >= 1 and d['diagnostics'][0]['stage'] == 'SEMA' and 'missing_var_xyz' in d['diagnostics'][0]['title'] and err == ''" check --json "$JDIR/sema_err.tnc"
run_json_check "check_json_multi_err"   1 "d['ok'] is False and d['error_count'] >= 2 and {x['line'] for x in d['diagnostics']} >= {2, 3} and err == ''" check --json "$JDIR/multi_err.tnc"
run_json_check "check_json_missing"     1 "d['ok'] is False and d['error_count'] == 1 and d['diagnostics'][0]['stage'] == 'BUILD' and d['diagnostics'][0]['line'] == 0 and err == ''" check --json "$JDIR/no_such_file.tnc"
run_json_check "check_json_eval_err"    1 "d['ok'] is False and d['file'] == '<eval>' and d['error_count'] >= 1 and err == ''" check --json -e 'proc main(): i32 { return "bad"; }'

# check --json in empty dir (no file, no tinoc.tncc)
if command -v python3 >/dev/null 2>&1; then
    je_rc=0
    je_out="$TMP_DIR/check_json_empty_dir.json"
    (cd "$JDIR/empty_dir" && "$TINOC_ABS" check --json) >"$je_out" 2>/dev/null || je_rc=$?
    if [ "$je_rc" -eq 1 ] && python3 -c "import json,sys; d=json.load(open(sys.argv[1])); sys.exit(0 if d['ok'] is False and d['command']=='check' and d['error_count']>=1 else 1)" "$je_out"; then
        printf "  %s✓%s %-34s %sjson ok (rc=1)%s\n" "$C_GREEN" "$C_RESET" "check_json_empty_dir" "$C_DIM" "$C_RESET"
        passed=$((passed + 1))
    else
        printf "  %s✗%s %-34s %s(rc=%d)%s\n" "$C_RED" "$C_RESET" "check_json_empty_dir" "$C_DIM" "$je_rc" "$C_RESET"
        failed=$((failed + 1))
    fi
fi

# test --json (single file)
run_json_check "test_json_ok"           0 "d['command'] == 'test' and d['ok'] is True and d['passed'] == 2 and d['failed'] == 0 and d['total'] == 2 and len(d['cases']) == 2 and d['duration_ms'] >= 0 and err == ''" test --json "$JDIR/test_ok.tnc"
run_json_check "test_json_fail"         1 "d['ok'] is False and d['passed'] == 1 and d['failed'] == 1 and d['total'] == 2 and d['cases'][0]['ok'] is True and d['cases'][1]['ok'] is False and 'assertion failed' in d['cases'][1]['error']" test --json "$JDIR/test_fail.tnc"
run_json_check "test_json_errunion"     1 "d['ok'] is False and d['failed'] == 1 and 'returned error:' in d['cases'][0]['error'] and 'Exploded' in d['cases'][0]['error']" test --json "$JDIR/test_errunion.tnc"
run_json_check "test_json_noisy_stdout" 0 "d['ok'] is True and d['passed'] == 1 and 'NOISY_STDOUT_LINE' in err" test --json -std=std "$JDIR/test_noisy.tnc"
run_json_check "test_json_quotes"       0 "d['ok'] is True and d['passed'] == 1 and '\"quotes\"' in d['cases'][0]['name'] and '\\slash' in d['cases'][0]['name'] and err == ''" test --json "$JDIR/test_quotes.tnc"
run_json_check "test_json_filter_hit"   0 "d['ok'] is True and d['passed'] == 1 and d['failed'] == 0 and d['total'] == 1 and d['cases'][0]['name'] == 'pass one'" test --json --filter "pass" "$JDIR/test_fail.tnc"
run_json_check "test_json_filter_miss"  0 "d['ok'] is True and d['passed'] == 0 and d['failed'] == 0 and d['total'] == 0 and d['cases'] == []" test --json --filter "no_match_zzz" "$JDIR/test_ok.tnc"
run_json_check "test_json_only_fail"    1 "d['ok'] is False and d['passed'] == 1 and d['failed'] == 1 and d['total'] == 2 and len(d['cases']) == 1 and d['cases'][0]['ok'] is False" test --json --only-fail "$JDIR/test_fail.tnc"
run_json_check "test_json_compile_err"  1 "d['ok'] is False and d['total'] == 0 and len(d.get('diagnostics', [])) >= 1 and d['diagnostics'][0]['stage'] == 'TYPE'" test --json "$JDIR/test_bad_compile.tnc"
run_json_check "test_json_parse_err"    1 "d['ok'] is False and d['total'] == 0 and len(d.get('diagnostics', [])) >= 1 and d['diagnostics'][0]['stage'] == 'PARSE'" test --json "$JDIR/parse_err.tnc"
run_json_check "test_json_missing"      1 "d['ok'] is False and len(d.get('diagnostics', [])) >= 1" test --json "$JDIR/does_not_exist_test.tnc"

# test --json in empty dir (no target)
if command -v python3 >/dev/null 2>&1; then
    te_rc=0
    te_out="$TMP_DIR/test_json_empty_cwd.json"
    (cd "$JDIR/empty_dir" && "$TINOC_ABS" test --json) >"$te_out" 2>/dev/null || te_rc=$?
    if [ "$te_rc" -eq 1 ] && python3 -c "import json,sys; d=json.load(open(sys.argv[1])); sys.exit(0 if d['ok'] is False and d['command']=='test' and 'error' in d else 1)" "$te_out"; then
        printf "  %s✓%s %-34s %sjson ok (rc=1)%s\n" "$C_GREEN" "$C_RESET" "test_json_empty_cwd" "$C_DIM" "$C_RESET"
        passed=$((passed + 1))
    else
        printf "  %s✗%s %-34s %s(rc=%d)%s\n" "$C_RED" "$C_RESET" "test_json_empty_cwd" "$C_DIM" "$te_rc" "$C_RESET"
        failed=$((failed + 1))
    fi
fi

# test --json (directory mode)
run_json_check "test_json_dir_ok"       0 "d['command'] == 'test' and d['ok'] is True and d['suites_run'] == 2 and d['suites_failed'] == 0 and len(d['suites']) == 2 and all(s['ok'] for s in d['suites'])" test --json "$JDIR/dir_ok"
run_json_check "test_json_dir_mix"      1 "d['ok'] is False and d['suites_run'] == 2 and d['suites_failed'] == 1 and len(d['suites']) == 2" test --json "$JDIR/dir_mix"
run_json_check "test_json_dir_err"      1 "d['ok'] is False and d['suites_run'] == 2 and d['suites_failed'] == 1 and len(d['suites']) == 2 and any(s['ok'] for s in d['suites']) and any('diagnostics' in s for s in d['suites'])" test --json "$JDIR/dir_err"
run_json_check "test_json_dir_empty"    0 "d['ok'] is True and d['suites_run'] == 0 and d['suites_failed'] == 0 and d['suites'] == []" test --json "$JDIR/dir_empty"

# test --json with native C compiler backend (--cc $CC)
run_json_check "test_json_cc_ok"        0 "d['ok'] is True and d['passed'] == 2 and d['failed'] == 0" test --json --cc "$CC" "$JDIR/test_ok.tnc"
run_json_check "test_json_cc_fail"      1 "d['ok'] is False and d['passed'] == 1 and d['failed'] == 1" test --json --cc "$CC" "$JDIR/test_fail.tnc"
run_json_check "test_json_cc_dir"       0 "d['ok'] is True and d['suites_run'] == 2 and d['suites_failed'] == 0" test --json --cc "$CC" "$JDIR/dir_ok"
run_json_check "test_json_cc_noisy"     0 "d['ok'] is True and d['passed'] == 1 and 'NOISY_STDOUT_LINE' in err" test --json --cc "$CC" -std=std "$JDIR/test_noisy.tnc"
run_json_check "test_json_cc_errunion"  1 "d['ok'] is False and d['failed'] == 1 and 'returned error:' in d['cases'][0]['error'] and 'Exploded' in d['cases'][0]['error'] and err == ''" test --json --cc "$CC" "$JDIR/test_errunion.tnc"

# Additional Step 2 edge-case tests (invalid tinoc.tncc, non-void errunion, crash signal, unsupported --json)
mkdir -p "$JDIR/bad_cfg"
cat >"$JDIR/bad_cfg/tinoc.tncc" <<'EOF'
package: { name: "bad", build: { out_dir: "../escape" } }
EOF
cat >"$JDIR/bad_cfg/main.tnc" <<'EOF'
proc main(): i32 { return 0; }
EOF

cat >"$JDIR/test_eu_val.tnc" <<'EOF'
enum ValErr : error { BadVal }
proc give_err(): ValErr!i32 { return ValErr.BadVal; }
#test "non-void err union"
proc t_val(): ValErr!i32 {
    const v = try give_err();
    return v;
}
EOF

cat >"$JDIR/test_crash.tnc" <<'EOF'
extern "stdlib.h" {
    proc abort();
}
#test "aborts process"
proc t_abort() {
    abort();
}
EOF

run_cli_expect "json_unsupported_cmd" 1 "only supported for" emit --json "$JDIR/ok.tnc"
run_json_check "test_json_eu_nonvoid" 1 "d['ok'] is False and d['total'] == 0 and len(d.get('diagnostics', [])) >= 1 and d['diagnostics'][0]['stage'] == 'TYPE' and 'E!void' in d['diagnostics'][0]['title'] and err == ''" test --json "$JDIR/test_eu_val.tnc"
run_json_check "test_json_crash_jit"  134 "d['ok'] is False and 'crashed (signal' in d.get('error', '')" test --json "$JDIR/test_crash.tnc"
run_json_check "test_json_crash_cc"   134 "d['ok'] is False and 'crashed (signal' in d.get('error', '')" test --json --cc "$CC" "$JDIR/test_crash.tnc"

if command -v python3 >/dev/null 2>&1; then
    bc_rc=0
    bc_out="$TMP_DIR/check_json_bad_cfg.json"
    (cd "$JDIR/bad_cfg" && "$TINOC_ABS" check --json main.tnc) >"$bc_out" 2>/dev/null || bc_rc=$?
    if [ "$bc_rc" -eq 1 ] && python3 -c "import json,sys; d=json.load(open(sys.argv[1])); sys.exit(0 if d['ok'] is False and d['command']=='check' and d['error_count']>=1 else 1)" "$bc_out"; then
        printf "  %s✓%s %-34s %sjson ok (rc=1)%s
" "$C_GREEN" "$C_RESET" "check_json_bad_cfg" "$C_DIM" "$C_RESET"
        passed=$((passed + 1))
    else
        printf "  %s✗%s %-34s %s(rc=%d)%s
" "$C_RED" "$C_RESET" "check_json_bad_cfg" "$C_DIM" "$bc_rc" "$C_RESET"
        failed=$((failed + 1))
    fi
    bt_rc=0
    bt_out="$TMP_DIR/test_json_bad_cfg.json"
    (cd "$JDIR/bad_cfg" && "$TINOC_ABS" test --json main.tnc) >"$bt_out" 2>/dev/null || bt_rc=$?
    if [ "$bt_rc" -eq 1 ] && python3 -c "import json,sys; d=json.load(open(sys.argv[1])); sys.exit(0 if d['ok'] is False and d['command']=='test' and len(d.get('diagnostics',[]))>=1 else 1)" "$bt_out"; then
        printf "  %s✓%s %-34s %sjson ok (rc=1)%s
" "$C_GREEN" "$C_RESET" "test_json_bad_cfg" "$C_DIM" "$C_RESET"
        passed=$((passed + 1))
    else
        printf "  %s✗%s %-34s %s(rc=%d)%s
" "$C_RED" "$C_RESET" "test_json_bad_cfg" "$C_DIM" "$bt_rc" "$C_RESET"
        failed=$((failed + 1))
    fi
fi

# 5g. Docs, Skills, llms.txt & Runnable Skill Examples tests (Step 3)
printf "\n%stinoc%s %s▸%s docs, skills, llms.txt & skill examples\n" "$C_BOLD" "$C_RESET" "$C_CYAN" "$C_RESET"
printf "%s\n" "$RULE"

for ex_file in skills/tinoc/examples/*.tnc; do
    ex_base=$(basename "$ex_file")
    run_cli_expect "skill_ex_test:$ex_base" 0 "passed" test --cc "$CC" -std=std "$ex_file"
    run_cli_expect "skill_ex_fmt:$ex_base"  0 "0 unformatted" fmt --check "$ex_file"
done

# build_script_demo project (copied into TMP_DIR so source tree stays clean)
BSD_TMP="$TMP_DIR/build_script_demo"
rm -rf "$BSD_TMP"
cp -R skills/tinoc/examples/build_script_demo "$BSD_TMP"
STD_ABS="$(pwd)/std"
bsd_rc=0
bsd_out=$( (cd "$BSD_TMP" && "$TINOC_ABS" test --cc "$CC" -std="$STD_ABS" 2>&1) ) || bsd_rc=$?
if [ "$bsd_rc" -eq 0 ] && printf '%s' "$bsd_out" | grep -Fq "1/1 passed"; then
    printf "  %s✓%s %-34s %sbuild_script_demo test passed%s\n" "$C_GREEN" "$C_RESET" "skill_ex:build_script_demo_test" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
else
    printf "  %s✗%s %-34s %s(rc=%d)%s\n" "$C_RED" "$C_RESET" "skill_ex:build_script_demo_test" "$C_DIM" "$bsd_rc" "$C_RESET"
    printf "%s\n" "$bsd_out" >&2
    failed=$((failed + 1))
fi
bsd_skip_rc=0
bsd_skip_out=$( (cd "$BSD_TMP" && "$TINOC_ABS" run --no-build-script --cc "$CC" -std="$STD_ABS" 2>&1) ) || bsd_skip_rc=$?
if [ "$bsd_skip_rc" -eq 0 ] && printf '%s' "$bsd_skip_out" | grep -Fq "build.tnc skipped"; then
    printf "  %s✓%s %-34s %s--no-build-script skips feature%s\n" "$C_GREEN" "$C_RESET" "skill_ex:build_script_demo_skip" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
else
    printf "  %s✗%s %-34s %s(rc=%d)%s\n" "$C_RED" "$C_RESET" "skill_ex:build_script_demo_skip" "$C_DIM" "$bsd_skip_rc" "$C_RESET"
    printf "%s\n" "$bsd_skip_out" >&2
    failed=$((failed + 1))
fi
run_cli_expect "skill_ex_run:comptime_reflect" 0 "type=User fields=3" run --cc "$CC" -std=std skills/tinoc/examples/comptime_reflect.tnc
run_cli_expect "skill_ex_run:net_http"         0 "loopback=127.0.0.1" run --cc "$CC" -std=std skills/tinoc/examples/net_http.tnc
run_cli_expect "skill_ex_run:sync_log"         0 "sync_log ok"        run --cc "$CC" -std=std skills/tinoc/examples/sync_log.tnc
run_cli_expect "skill_ex_run:cli_json"         0 "cli_json:"          run --cc "$CC" -std=std skills/tinoc/examples/cli_json.tnc
run_cli_expect "skill_ex:build_script_demo_fmt" 0 "0 unformatted" fmt --check skills/tinoc/examples/build_script_demo/src/main.tnc skills/tinoc/examples/build_script_demo/build.tnc

run_doc_check() {
    dc_name="$1"
    dc_py="$2"
    if ! command -v python3 >/dev/null 2>&1; then
        printf "  %s✓%s %-34s %s(skipped: no python3)%s\n" "$C_GREEN" "$C_RESET" "$dc_name" "$C_DIM" "$C_RESET"
        passed=$((passed + 1))
        return
    fi
    if python3 -c "$dc_py"; then
        printf "  %s✓%s %-34s %sdoc invariant ok%s\n" "$C_GREEN" "$C_RESET" "$dc_name" "$C_DIM" "$C_RESET"
        passed=$((passed + 1))
    else
        printf "  %s✗%s %-34s %s(doc check failed)%s\n" "$C_RED" "$C_RESET" "$dc_name" "$C_DIM" "$C_RESET"
        failed=$((failed + 1))
    fi
}

run_doc_check "doc_llms_txt_valid" "from pathlib import Path; s=Path('llms.txt').read_text(); assert len(s.splitlines()) <= 40 and 'tinoc guide agent' in s and 'skills/tinoc/SKILL.md' in s and 'tinoc check --json' in s and 'tinoc test --json' in s"
run_doc_check "doc_llms_txt_links" "import re; from pathlib import Path; s=Path('llms.txt').read_text(); links=re.findall(r'\]\(([^)]+)\)', s); assert len(links) >= 8 and all(Path(l).exists() for l in links)"
run_doc_check "doc_claude_md_pointer" "from pathlib import Path; assert Path('CLAUDE.md').read_text().strip() == '@AGENTS.md'"
run_doc_check "doc_agents_md_synced" "from pathlib import Path; b=Path('AGENTS.md').read_bytes(); s=b.decode(); assert len(b) <= 8192 and 'tinoc guide' in s and 'test_p0_p2_regression.sh' in s and 'gen_guide.py --check' in s"
run_doc_check "doc_readme_synced" "from pathlib import Path; s=Path('README.md').read_text(); assert all(k in s for k in ('tinoc guide', 'tinoc target', '--json', 'llms.txt', 'test_p0_p2_regression.sh', 'test_lsp_all.py'))"
run_doc_check "doc_contributing_synced" "from pathlib import Path; s=Path('CONTRIBUTING.md').read_text(); assert 'macOS (x86_64' not in s and 'test_p0_p2_regression.sh' in s and 'test_lsp_all.py' in s"
run_doc_check "doc_std_readme_no_ghosts" 'import re; from pathlib import Path; s=Path("std/README.md").read_text(); assert not re.search(r"`expect`|`get_array`|`get_object`|`set_read_timeout`|`set_write_timeout`|`shutdown`|UdpSocket.*`connect`", s)'
run_doc_check "doc_skill_md_synced" 'from pathlib import Path; s=Path("skills/tinoc/SKILL.md").read_text(encoding="utf-8"); assert all(k in s for k in ("tinoc guide", "--json", "mut args = os.args(argc, argv);", "comptime_reflect.tnc", "net_http.tnc", "sync_log.tnc", "cli_json.tnc", "build_script_demo/"))'
run_doc_check "doc_ref_tooling_synced" 'from pathlib import Path; s=Path("skills/tinoc/references/tooling.md").read_text(); assert "--features <a,b>" in s and "tinoc guide" in s and "--feature <f>" not in s'
run_doc_check "doc_ref_lang_synced" 'from pathlib import Path; s=Path("skills/tinoc/references/language.md").read_text(); assert "os.args(@cast(" not in s and "`--feature`" not in s and "`--features`" in s' 

# 5h. CLI Theme, Subcommand Help & Flag Parity tests
printf "\n%stinoc%s %s▸%s CLI theme, subcommand help & flag parity\n" "$C_BOLD" "$C_RESET" "$C_CYAN" "$C_RESET"
printf "%s\n" "$RULE"

run_cli_expect "cli_guide_help_subcmd"      0 "tinoc[GUIDE]:"           guide help
run_cli_expect "cli_guide_help_flag_h"      0 "tinoc[GUIDE]:"           guide -h
run_cli_expect "cli_guide_help_flag_long"   0 "tinoc[GUIDE]:"           guide --help
run_cli_expect "cli_help_guide_routing"     0 "tinoc[GUIDE]:"           help guide
run_cli_expect "cli_guide_list_themed"      0 "tinoc[GUIDE]:"           guide list
run_cli_expect "cli_guide_search_themed"    0 "tinoc[GUIDE]:"           guide search zzz_no_such_sym_404
run_cli_expect "cli_guide_err_themed"       1 "error[GUIDE]:"           guide nope
# Ensure unrelated 4-char word 'nope' does NOT trigger a bogus topic suggestion
nope_out=$("$TINOC" guide nope 2>&1 || true)
if printf '%s' "$nope_out" | grep -Fq "did you mean"; then
    printf "  %s✗%s %-34s %s(false suggestion for 'nope')%s\n" "$C_RED" "$C_RESET" "cli_guide_no_false_suggest" "$C_DIM" "$C_RESET"
    failed=$((failed + 1))
else
    printf "  %s✓%s %-34s %sno false suggestion%s\n" "$C_GREEN" "$C_RESET" "cli_guide_no_false_suggest" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
fi

run_cli_expect "cli_pkg_help_subcmd"        0 "tinoc[PKG]:"             pkg help
run_cli_expect "cli_pkg_help_flag"          0 "tinoc[PKG]:"             pkg --help
run_cli_expect "cli_help_pkg_routing"       0 "tinoc[PKG]:"             help pkg
run_cli_expect "cli_target_help_subcmd"     0 "tinoc[TARGET]:"          target help
run_cli_expect "cli_target_help_flag"       0 "tinoc[TARGET]:"          target -h
run_cli_expect "cli_help_target_routing"    0 "tinoc[TARGET]:"          help target
run_cli_expect "cli_target_list_themed"     0 "tinoc[TARGET]:"          target list
# Verify piped `tinoc target list` emits zero ANSI escapes on stdout
if "$TINOC" target list | grep -q "$(printf '\033')"; then
    printf "  %s✗%s %-34s %s(piped target list emitted ANSI)%s\n" "$C_RED" "$C_RESET" "cli_target_list_no_ansi_pipe" "$C_DIM" "$C_RESET"
    failed=$((failed + 1))
else
    printf "  %s✓%s %-34s %szero ANSI when piped%s\n" "$C_GREEN" "$C_RESET" "cli_target_list_no_ansi_pipe" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
fi

run_cli_expect "cli_build_help_flag"        0 "tinoc[BUILD]:"           build --help
run_cli_expect "cli_run_help_flag"          0 "tinoc[RUN]:"             run --help
run_cli_expect "cli_test_help_flag"         0 "tinoc[TEST]:"            test --help
run_cli_expect "cli_check_help_flag"        0 "tinoc[CHECK]:"           check --help
run_cli_expect "cli_emit_help_flag"         0 "tinoc[EMIT]:"            emit --help
run_cli_expect "cli_fmt_help_flag"          0 "tinoc[FMT]:"             fmt --help
run_cli_expect "cli_lsp_help_flag"          0 "tinoc[LSP]:"             lsp --help
run_cli_expect "cli_new_help_flag"          0 "tinoc[NEW]:"             new --help
run_cli_expect "cli_init_help_flag"         0 "tinoc[INIT]:"            init --help
run_cli_expect "cli_clean_help_flag"        0 "tinoc[CLEAN]:"           clean --help
run_cli_expect "cli_version_help_flag"      0 "tinoc[VERSION]:"         version -h
run_cli_expect "cli_version_help_subcmd"    0 "tinoc[VERSION]:"         version help
run_cli_expect "cli_global_help_synced"     0 "no-build-script"         help
run_cli_expect "cli_global_help_tip"        0 "tinoc help <command>"    help
run_cli_expect "cli_plain_rejected_build"   1 "only supported for 'guide'" build --plain

# 5b. Offline API Documentation (tinoc doc)
printf "\n%stinoc%s %s▸%s tinoc doc (CLI, --json, --md, --html)\n" "$C_BOLD" "$C_RESET" "$C_CYAN" "$C_RESET"
printf "%s\n" "$RULE"
run_cli_expect "doc_help_subcmd"           0 "tinoc[DOC]:"              doc help
run_cli_expect "doc_help_flag_h"           0 "tinoc[DOC]:"              doc -h
run_cli_expect "doc_help_flag_long"        0 "tinoc[DOC]:"              doc --help
run_cli_expect "doc_help_routing"          0 "tinoc[DOC]:"              help doc
run_cli_expect "doc_std_list"              0 "std.mem"                  doc std --plain
run_cli_expect "doc_std_mem"               0 "Arena"                    doc std.mem --plain
run_cli_expect "doc_std_vec"               0 'Vec($T)'                  doc std.collections.vec --plain
run_cli_expect "doc_symbol_arena"          0 "Receiver Procs ("         doc std.mem --symbol Arena --plain
run_cli_expect "doc_symbol_ci"             0 "struct std.mem.Arena"     doc std.mem --symbol arena --plain
run_cli_expect "doc_search_hashmap"        0 "std.collections.hash_map" doc search HashMap --plain
run_cli_expect "doc_md_module"             0 "# Module \`std.mem\`"     doc std.mem --md
run_cli_expect "doc_md_symbol"             0 "## Receiver Procs"        doc std.mem --symbol Arena --md
run_cli_expect "doc_missing_mod_err"       1 "error[DOC]:"              doc std.no_such_module_404
run_cli_expect "doc_missing_sym_err"       1 "error[DOC]:"              doc std.mem --symbol NoSuchSym404

cat > "$TMP_DIR/doc_sample.tnc" << 'EOF'
//! Sample module for tinoc doc tests.

/// A public counter struct.
pub struct Counter {
    pub value: i32;
}

/// Increments the counter.
pub proc (c: &mut Counter) inc(): void {
    c.value += 1;
}

/// Private helper proc.
proc secret_helper(): i32 {
    return 42;
}
EOF
run_cli_expect "doc_single_file_pub"       0 "Counter"                  doc "$TMP_DIR/doc_sample.tnc" --plain
run_cli_expect "doc_single_file_private"   0 "secret_helper"            doc "$TMP_DIR/doc_sample.tnc" --private --plain

doc_json_ok=0
"$TINOC" doc std --json | python3 -c "import json,sys; d=json.load(sys.stdin); assert d['schema_version']==1 and d['command']=='doc' and d['ok'] and d['mode']=='list' and d['count']>=40" || doc_json_ok=1
"$TINOC" doc std.mem --json | python3 -c "import json,sys; d=json.load(sys.stdin); assert d['ok'] and d['mode']=='module' and d['module']['id']=='std.mem' and len(d['module']['symbols'])>=10" || doc_json_ok=1
"$TINOC" doc std.mem --symbol Arena --json | python3 -c "import json,sys; d=json.load(sys.stdin); assert d['ok'] and d['mode']=='symbol' and d['symbol']['name']=='Arena' and len(d['symbol']['procs'])>=10" || doc_json_ok=1
"$TINOC" doc search HashMap --json | python3 -c "import json,sys; d=json.load(sys.stdin); assert d['ok'] and d['mode']=='search' and d['count']>=5" || doc_json_ok=1
"$TINOC" doc std.no_such_mod_404 --json | python3 -c "import json,sys; d=json.load(sys.stdin); assert d['schema_version']==1 and d['command']=='doc' and d['ok'] is False and 'error' in d" || doc_json_ok=1
if [ "$doc_json_ok" -eq 0 ]; then
    printf "  %s✓%s %-34s %slist/module/symbol/search/error JSON valid%s\n" "$C_GREEN" "$C_RESET" "doc_json_schemas" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
else
    printf "  %s✗%s %-34s %s(doc --json schema validation failed)%s\n" "$C_RED" "$C_RESET" "doc_json_schemas" "$C_DIM" "$C_RESET"
    failed=$((failed + 1))
fi

doc_html_out="$TMP_DIR/tinoc_doc_test.html"
doc_html_ok=0
"$TINOC" doc std --html -o "$doc_html_out" >/dev/null 2>&1 || doc_html_ok=1
python3 -c 'import sys; from pathlib import Path; s=Path(sys.argv[1]).read_text(encoding="utf-8"); assert "<!DOCTYPE html>" in s and "const DOC_DATA =" in s and "std.mem" in s and "ayu" in s and "cppref-grid" in s and "Merriweather" in s and "Cascadia Code" in s and "renderDoc(" in s' "$doc_html_out" || doc_html_ok=1
if [ "$doc_html_ok" -eq 0 ]; then
    printf "  %s✓%s %-34s %soffline HTML generated (Rustdoc+cppref)%s\n" "$C_GREEN" "$C_RESET" "doc_html_offline" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
else
    printf "  %s✗%s %-34s %s(doc --html generation failed)%s\n" "$C_RED" "$C_RESET" "doc_html_offline" "$C_DIM" "$C_RESET"
    failed=$((failed + 1))
fi

doc_default_ok=0
mkdir -p "$TMP_DIR/doc_def_proj/src" "$TMP_DIR/doc_fonts"
cp "$TMP_DIR/doc_sample.tnc" "$TMP_DIR/doc_def_proj/src/main.tnc"
printf 'wOF2testfontdata' > "$TMP_DIR/doc_fonts/Inter-Regular.woff2"
(cd "$TMP_DIR/doc_def_proj" && TINOC_FONTS="../doc_fonts" "$TINOC_ABS" doc . --html >/dev/null 2>&1) || doc_default_ok=1
python3 -c 'import sys; from pathlib import Path; s=Path(sys.argv[1]).read_text(encoding="utf-8"); assert "@font-face{font-family:\"Inter\"" in s and "data:font/woff2;base64," in s and "Counter" in s' "$TMP_DIR/doc_def_proj/tinoc-out/doc.html" || doc_default_ok=1
if [ "$doc_default_ok" -eq 0 ]; then
    printf "  %s✓%s %-34s %stinoc-out/doc.html + ~/.tinoc/fonts embed%s\n" "$C_GREEN" "$C_RESET" "doc_html_default_and_fonts" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
else
    printf "  %s✗%s %-34s %s(default tinoc-out/doc.html or font embed failed)%s\n" "$C_RED" "$C_RESET" "doc_html_default_and_fonts" "$C_DIM" "$C_RESET"
    failed=$((failed + 1))
fi

doc_tncc_ok=0
rm -rf "$TMP_DIR/doc_tncc_proj"
mkdir -p "$TMP_DIR/doc_tncc_proj/src" "$TMP_DIR/doc_tncc_proj/examples"
cat > "$TMP_DIR/doc_tncc_proj/tinoc.tncc" << 'DOC_TNCC_EOF'
{
    package: {
        name: "tinocord",
        version: "0.4.2",
        kind: "lib",
        entry: "src/mod.tnc",
        description: "Discord API v10 library for Tinoc.",
        license: "MIT",
    },
    features: {
        gateway: [],
    },
}
DOC_TNCC_EOF
cat > "$TMP_DIR/doc_tncc_proj/src/mod.tnc" << 'DOC_TNCC_EOF'
//! Root docs for tinocord.

pub import .cdn : avatar_url;

/// API version.
pub const API_VERSION: i32 = 10;

/// Discord API error codes.
pub enum ApiError : error {
    RateLimited,
    Unauthorized,
}

/// Gateway client handle.
#align 8
pub struct Client {
    pub id: u64;
}

/// Creates a new client.
pub proc Client.new(id: u64): Client {
    return Client { .id = id };
}

/// Pings the gateway.
pub proc (c: &Client) ping(): bool {
    return c.id > 0;
}

/// Clamps small values.
pub proc small_id(x: $T): $T where Numeric($T) {
    return x;
}
DOC_TNCC_EOF
cat > "$TMP_DIR/doc_tncc_proj/src/cdn.tnc" << 'DOC_TNCC_EOF'
//! CDN asset URL helpers.

/// Returns avatar path.
pub proc avatar_url(hash: str): str {
    return hash;
}
DOC_TNCC_EOF
cat > "$TMP_DIR/doc_tncc_proj/examples/demo.tnc" << 'DOC_TNCC_EOF'
//! Ignored example.
pub proc demo(): void {}
DOC_TNCC_EOF
(cd "$TMP_DIR/doc_tncc_proj" && "$TINOC_ABS" doc . --json > "../doc_tncc.json" 2>/dev/null) || doc_tncc_ok=1
(cd "$TMP_DIR/doc_tncc_proj" && "$TINOC_ABS" doc . --html >/dev/null 2>&1) || doc_tncc_ok=1
(cd "$TMP_DIR/doc_tncc_proj" && "$TINOC_ABS" doc src/mod.tnc --md > "../doc_tncc.md" 2>/dev/null) || doc_tncc_ok=1
python3 -c '
import json, re, sys
from pathlib import Path
j = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))
assert j["ok"] and j["target"] == "tinocord"
assert j["package"]["name"] == "tinocord" and j["package"]["version"] == "0.4.2"
assert [m["id"] for m in j["modules"]] == ["tinocord", "tinocord.cdn"]
h = Path(sys.argv[2]).read_text(encoding="utf-8")
m = re.search(r"const DOC_DATA = (\{.*?\});\n", h, re.S)
assert m
d = json.loads(m.group(1))
assert d["title"] == "tinocord" and d["version"] == "0.4.2" and d["kind"] == "Library"
assert d["root_mod_id"] == "tinocord" and d["license"] == "MIT"
assert [x["id"] for x in d["modules"]] == ["tinocord", "tinocord.cdn"]
root_m = d["modules"][0]
assert len(root_m.get("reexports", [])) == 1
assert "pub import .cdn : avatar_url;" in root_m["reexports"][0]["decl"]
assert root_m["reexports"][0]["target"] == "tinocord.cdn"
syms = {s["name"]: s for s in root_m["symbols"]}
assert syms["ApiError"].get("is_error") is True
assert "#align 8" in syms["Client"]["decl"]
assert "where Numeric($T)" in syms["small_id"]["signature"]
assert "API_VERSION" in syms["API_VERSION"].get("source", "")
meths = {mt["name"]: mt for mt in syms["Client"]["procs"]}
assert meths["new"]["is_static"] is True and "Client.new" in meths["new"].get("source", "")
assert meths["ping"]["is_static"] is False and "ping" in meths["ping"].get("source", "")
assert "@media(hover:none){.copy-btn{opacity:0.85;}.anchor{opacity:0.55;}}" in h
for feat in ["resolveTypeLink", "resolveIntraLink", "renderAll", "helpModal", "kindFilter", "retFilter", "doc-table", "Copy path", "Associated Procs", "Receiver Procs", "Re-exports", "symBadges", "renderProcCards"]:
    assert feat in h, feat
md = Path(sys.argv[3]).read_text(encoding="utf-8")
assert "## Re-exports" in md and "pub import .cdn : avatar_url;" in md
' "$TMP_DIR/doc_tncc.json" "$TMP_DIR/doc_tncc_proj/tinoc-out/doc.html" "$TMP_DIR/doc_tncc.md" || doc_tncc_ok=1
if [ "$doc_tncc_ok" -eq 0 ]; then
    printf "  %s✓%s %-34s %stinoc.tncc metadata + clean module IDs%s\n" "$C_GREEN" "$C_RESET" "doc_project_tncc_meta" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
else
    printf "  %s✗%s %-34s %s(tinoc.tncc doc metadata or module IDs failed)%s\n" "$C_RED" "$C_RESET" "doc_project_tncc_meta" "$C_DIM" "$C_RESET"
    failed=$((failed + 1))
fi

doc_p4_ok=0
rm -rf "$TMP_DIR/doc_p4_ws"
mkdir -p "$TMP_DIR/doc_p4_ws/crates/core/src" "$TMP_DIR/doc_p4_ws/crates/net/src"
cat > "$TMP_DIR/doc_p4_ws/tinoc.tncc" << 'DOC_P4_EOF'
{
    package: {
        name: "acme_ws",
        version: "1.2.0",
        kind: "workspace",
        description: "Multi-package workspace.",
        license: "Apache-2.0",
        repository: "https://example.com/acme/ws",
        homepage: "https://example.com/acme",
        authors: ["Alice", "Bob"],
    },
    workspace: {
        members: ["crates/core", "crates/net"],
    },
}
DOC_P4_EOF
cat > "$TMP_DIR/doc_p4_ws/README.md" << 'DOC_P4_EOF'
# Workspace Readme
Welcome to acme_ws.
DOC_P4_EOF
cat > "$TMP_DIR/doc_p4_ws/crates/core/tinoc.tncc" << 'DOC_P4_EOF'
{
    package: {
        name: "core",
        version: "1.2.0",
        kind: "lib",
        entry: "src/mod.tnc",
    },
}
DOC_P4_EOF
cat > "$TMP_DIR/doc_p4_ws/crates/core/src/mod.tnc" << 'DOC_P4_EOF'
//! Core utilities.

/// Returns one.
pub proc one(): i32 {
    return 1;
}
DOC_P4_EOF
cat > "$TMP_DIR/doc_p4_ws/crates/core/src/internal_gen.tnc" << 'DOC_P4_EOF'
//! Generated file to exclude.

pub proc undocumented_gen(): void {}
DOC_P4_EOF
cat > "$TMP_DIR/doc_p4_ws/crates/net/tinoc.tncc" << 'DOC_P4_EOF'
{
    package: {
        name: "net",
        version: "1.2.0",
        kind: "lib",
        entry: "src/mod.tnc",
    },
}
DOC_P4_EOF
cat > "$TMP_DIR/doc_p4_ws/crates/net/src/mod.tnc" << 'DOC_P4_EOF'
//! Network layer.

/// Connects to host.
pub proc connect(): bool {
    return true;
}
DOC_P4_EOF
(cd "$TMP_DIR/doc_p4_ws" && "$TINOC_ABS" doc . --exclude "*_gen.tnc" --json > "../doc_p4.json" 2>/dev/null) || doc_p4_ok=1
(cd "$TMP_DIR/doc_p4_ws" && "$TINOC_ABS" doc . --exclude "*_gen.tnc" --no-readme --html -o "../doc_p4_noreadme.html" >/dev/null 2>&1) || doc_p4_ok=1
(cd "$TMP_DIR/doc_p4_ws" && "$TINOC_ABS" doc . --exclude "*_gen.tnc" --check --json > "../doc_p4_check_ok.json" 2>/dev/null) || doc_p4_ok=1
if (cd "$TMP_DIR/doc_p4_ws" && "$TINOC_ABS" doc . --check --json > "../doc_p4_check_fail.json" 2>/dev/null); then
    doc_p4_ok=1
fi
python3 -c '
import json, re, sys
from pathlib import Path
j = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))
assert j["ok"] and j["package"]["kind"] == "Workspace"
assert j["package"]["repository"] == "https://example.com/acme/ws"
assert j["package"]["homepage"] == "https://example.com/acme"
assert j["package"]["authors"] == ["Alice", "Bob"]
assert [m["id"] for m in j["modules"]] == ["core", "net"]
h = Path(sys.argv[2]).read_text(encoding="utf-8")
m = re.search(r"const DOC_DATA = (\{.*?\});\n", h, re.S)
assert m
d = json.loads(m.group(1))
assert "readme" not in d
assert d["repository"] == "https://example.com/acme/ws"
assert d["homepage"] == "https://example.com/acme"
assert d["authors"] == ["Alice", "Bob"]
cok = json.loads(Path(sys.argv[3]).read_text(encoding="utf-8"))
assert cok["ok"] is True and cok["mode"] == "check" and cok["missing_count"] == 0
cfail = json.loads(Path(sys.argv[4]).read_text(encoding="utf-8"))
assert cfail["ok"] is False and cfail["missing_count"] == 1
assert cfail["missing"][0]["name"] == "undocumented_gen"
' "$TMP_DIR/doc_p4.json" "$TMP_DIR/doc_p4_noreadme.html" "$TMP_DIR/doc_p4_check_ok.json" "$TMP_DIR/doc_p4_check_fail.json" || doc_p4_ok=1
if [ "$doc_p4_ok" -eq 0 ]; then
    printf "  %s✓%s %-34s %sworkspaces + --check + --exclude + --no-readme + pkg links%s\n" "$C_GREEN" "$C_RESET" "doc_phase4_workspace_and_cli" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
else
    printf "  %s✗%s %-34s %s(Phase 4 workspace/check/exclude/meta failed)%s\n" "$C_RED" "$C_RESET" "doc_phase4_workspace_and_cli" "$C_DIM" "$C_RESET"
    failed=$((failed + 1))
fi

# 5g. Phase 2 M1/M3/M4 (--json parity, error codes + explain, inspect)
printf "\n%stinoc%s %s▸%s Phase 2 CLI (--json parity, explain, inspect)\n" "$C_BOLD" "$C_RESET" "$C_CYAN" "$C_RESET"
printf "%s\n" "$RULE"

run_json_check "m1_target_list_json" 0 "d['schema_version']==1 and d['command']=='target list' and d['ok'] is True and len(d['targets'])>=4" target list --json
run_json_check "m1_build_json_ok"    0 "d['schema_version']==1 and d['command']=='build' and d['ok'] is True and d['artifact_kind']=='bin'" build --json "$JDIR/ok.tnc" -o "$TMP_DIR/m1_ok_bin"
run_json_check "m1_build_json_err"   1 "d['schema_version']==1 and d['command']=='build' and d['ok'] is False and len(d['diagnostics'])>=1" build --json "$JDIR/type_err.tnc" -o "$TMP_DIR/m1_bad_bin"

cat >"$TMP_DIR/m1_ugly.tnc" <<'EOF'
proc main():c_int{return 0;}
EOF
run_json_check "m1_fmt_check_dirty"  1 "d['schema_version']==1 and d['command']=='fmt' and d['ok'] is False and d['unformatted_count']==1" fmt --check --json "$TMP_DIR/m1_ugly.tnc"
run_json_check "m1_fmt_apply_json"   0 "d['schema_version']==1 and d['command']=='fmt' and d['ok'] is True and d['checked']==1" fmt --json "$TMP_DIR/m1_ugly.tnc"
run_json_check "m1_fmt_check_clean"  0 "d['schema_version']==1 and d['command']=='fmt' and d['ok'] is True and d['unformatted_count']==0" fmt --check --json "$TMP_DIR/m1_ugly.tnc"

m1_pkg_ok=0
rm -rf "$TMP_DIR/m1_pkg"
mkdir -p "$TMP_DIR/m1_pkg"
(cd "$TMP_DIR/m1_pkg" && "$TINOC_ABS" new dep --lib >/dev/null 2>&1 && "$TINOC_ABS" new app >/dev/null 2>&1 && cd app && "$TINOC_ABS" pkg add dep --path ../dep >/dev/null 2>&1) || m1_pkg_ok=1
(cd "$TMP_DIR/m1_pkg/app" && "$TINOC_ABS" pkg list --json) | python3 -c "import json,sys; d=json.load(sys.stdin); assert d['schema_version']==1 and d['command']=='pkg list' and d['ok'] and len(d['dependencies'])==1 and d['dependencies'][0]['name']=='dep'" || m1_pkg_ok=1
(cd "$TMP_DIR/m1_pkg/app" && "$TINOC_ABS" pkg tree --json) | python3 -c "import json,sys; d=json.load(sys.stdin); assert d['schema_version']==1 and d['command']=='pkg tree' and d['ok'] and len(d['nodes'])==1 and d['nodes'][0]['name']=='dep'" || m1_pkg_ok=1
if [ "$m1_pkg_ok" -eq 0 ]; then
    printf "  %s✓%s %-34s %spkg list/tree --json valid%s\n" "$C_GREEN" "$C_RESET" "m1_pkg_list_tree_json" "$C_DIM" "$C_RESET"
    passed=$((passed + 1))
else
    printf "  %s✗%s %-34s %s(pkg --json failed)%s\n" "$C_RED" "$C_RESET" "m1_pkg_list_tree_json" "$C_DIM" "$C_RESET"
    failed=$((failed + 1))
fi

run_cli_expect "m3_explain_help"     0 "EXPLAIN" explain --help
run_cli_expect "m3_explain_text"     0 "E0102"   explain E0102 --plain
run_json_check "m3_explain_list"     0 "d['schema_version']==1 and d['command']=='explain' and d['ok'] is True and len(d['codes'])>=15" explain list --json
run_json_check "m3_explain_code"     0 "d['schema_version']==1 and d['ok'] is True and d['entry']['code']=='E0102'" explain E0102 --json
run_json_check "m3_explain_alias"    0 "d['schema_version']==1 and d['ok'] is True and d['entry']['code']=='W0001'" explain W001 --json
run_json_check "m3_explain_unknown"  1 "d['schema_version']==1 and d['ok'] is False" explain E9999 --json

cat >"$TMP_DIR/m3_fn_trap.tnc" <<'EOF'
fn main(): c_int { return 0; }
EOF
cat >"$TMP_DIR/m3_bad_main.tnc" <<'EOF'
proc main(): str { return "hi"; }
EOF
run_json_check "m3_diag_code_e0001"  1 "d['schema_version']==1 and d['diagnostics'][0].get('code')=='E0001'" check --json "$TMP_DIR/m3_fn_trap.tnc"
run_json_check "m3_diag_edits"       1 "d['schema_version']==1 and len(d['diagnostics'][0].get('edits', []))==1 and d['diagnostics'][0]['edits'][0]['new_text']=='proc main(): c_int'" check --json "$TMP_DIR/m3_bad_main.tnc"

cat >"$TMP_DIR/m4_inspect.tnc" <<'EOF'
/// Adds two numbers.
pub proc add(a: i32, b: i32): i32
{
    return a + b;
}
proc main(): c_int
{
    let sum = add(3, 4);
    return @cast(c_int, sum);
}
EOF
run_cli_expect "m4_inspect_help"     0 "INSPECT" inspect --help
run_json_check "m4_inspect_symbols"  0 "d['schema_version']==1 and d['command']=='inspect' and d['ok'] is True and any(s['name']=='sum' and s['type']=='i32' for s in d['symbols'])" inspect "$TMP_DIR/m4_inspect.tnc" --symbols --json
run_json_check "m4_inspect_cursor"   0 "d['schema_version']==1 and d['ok'] is True and d['symbol']['name']=='add' and d['symbol']['def_line']==2 and 'Adds two numbers' in d['symbol']['doc']" inspect "$TMP_DIR/m4_inspect.tnc:8:15" --json

# 6. Standard Library built-in #test suites (all std/*.tnc and submodule directories)
printf "\n%stinoc%s %s▸%s stdlib built-in #test suites\n" "$C_BOLD" "$C_RESET" "$C_CYAN" "$C_RESET"
printf "%s\n" "$RULE"
for std_file in std/*.tnc std/collections/*.tnc std/encoding/*.tnc std/crypto/*.tnc std/json/*.tnc std/net/*.tnc std/http/*.tnc; do
    run_cli_expect "std:$std_file" 0 "passed" test --cc "$CC" -std=std "$std_file"
done

total=$((passed + failed))
printf "%s\n" "$RULE"
if [ "$failed" -eq 0 ]; then
    printf "  %s%d/%d passed%s\n\n" "$C_GREEN" "$passed" "$total" "$C_RESET"
else
    printf "  %s%d passed, %d failed%s\n\n" "$C_RED" "$passed" "$failed" "$C_RESET"
    exit 1
fi
