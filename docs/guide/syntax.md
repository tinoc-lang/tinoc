# Language & Syntax

## Keywords (28)
`proc`, `return`, `true`, `false`, `and`, `or`, `nullptr`, `let`, `mut`, `const`,
`if`, `else`, `while`, `loop`, `for`, `switch`, `break`, `continue`, `struct`,
`enum`, `type`, `extern`, `defer`, `errdefer`, `try`, `catch`, `when`, `where`.

## Primitives & Literals
- Integers: `i8`, `i16`, `i32`, `i64`, `isize`, `u8`, `u16`, `u32`, `u64`, `usize`, `c_int`.
- Floats & others: `f32`, `f64`, `bool`, `char`, `void`, `str` (`{ptr, len}`), `c_str` (NUL-terminated).
- Number literals allow `_` separators (`1_000_000`, `0xFF_00`, `0b1010`), no type suffixes (use `@cast`).
- Comments: `//` line, `/* /* nested */ */` block, `///` decl doc, `//!` module doc.

## Structs, Enums, Procs & Generics
```tinoc
pub struct Point {
    pub x: i32;
    pub y: i32;
}

pub proc (p: &mut Point) shift(dx: i32, dy: i32): void {
    p.&.x += dx;
    p.&.y += dy;
}

pub proc Point.origin(): Point {
    return .{ .x = 0, .y = 0 };
}

pub proc max_val(a: $T, b: $T): $T where @is_int($T) {
    if a > b { return a; }
    return b;
}
```

## Control Flow (Statement-Only `if`, `switch`, `when`)
- `if cond { ... } else if cond2 { ... } else { ... }`
- `while cond { ... }` and `loop { ... break; }`
- `for 0..n -> i { ... }`, `for 0..=n -> i { ... }`, `for slice -> item { ... }`
- `switch x { 1, 2 => { ... } else => { ... } }`
- `when @target_os() == "macos" { ... } else { ... }` (compile-time, inside `proc`)
- `when for @fields_of($T) -> f { ... @field(val.&, f.name) ... }`

## Tags (`#`, 6 Total)
`#link "lib"`, `#cname "sym"`, `#c_struct`, `#align N`, `#export ["sym"]`, `#test ["name"]`.

## Builtins (`@`, 45 Total)
- Casts/Layout: `@cast(T, x)`, `@bit_cast(T, x)`, `@size_of(T)`, `@align_of(T)`, `@offset_of(T, "f")`
- Reflection: `@type_of(x)`, `@type_name(T)`, `@fields_of(T)`, `@field(x, name)`, `@enum_name(e)`, `@error_name(e)`, `@has_field(T, "f")`, `@has_decl(T, "n")`
- Type preds: `@is_int`, `@is_float`, `@is_signed`, `@is_unsigned`, `@is_bool`, `@is_pointer`, `@is_ref`, `@is_slice`, `@is_array`, `@is_struct`, `@is_union`, `@is_enum`, `@is_fn`, `@is_void`
- Math/Checks: `@min`, `@max`, `@clamp`, `@abs`, `@assert`, `@assert_eq`, `@compile_error`, `@compile_warn`
- Varargs: `@va_start`, `@va_arg`, `@va_end`, `@va_copy`
- Build/Target: `@has_feature("f")`, `@target_os()`, `@target_arch()`, `@target_pointer_width()`, `@target_endian()`, `@build_profile()`
