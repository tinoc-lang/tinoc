# Tinoc Language Reference (`beta-v1.0-p1`)

Source-verified against `src/lexer.c`, `src/parser.c`, `src/type.c`, `src/sema.c`, and `src/codegen.c`.

---

## 1. Keywords & Tokens

### 28 Hard Keywords
`proc`, `return`, `true`, `false`, `and`, `or`, `nullptr`, `let`, `mut`, `const`, `if`, `else`, `while`, `loop`, `for`, `switch`, `break`, `continue`, `struct`, `enum`, `type`, `extern`, `defer`, `errdefer`, `try`, `catch`, `when`, `where`.

### Contextual Keywords
`pub`, `pkg`, `union`, `error`, `import`, `as`, `raw`, `self`.

### Entrypoint (`main`)
- Valid signatures: `proc main(): c_int` (or `i32`/`void`) or `proc main(argc: c_int, argv: [*]c_str): c_int`.
- Pass CLI args to `std.os.args` directly: `mut args = os.args(argc, argv); defer args.deinit();`.

### Disallowed / Non-Existent Syntax
- No `fn`/`func`/`def`, `var`, `let mut`, `alias`, `orelse`, `null`/`none`, `?T`, `&&`/`||` (expressions), `|x|` captures, labeled `break`/`continue`, raw/multiline strings, numeric type suffixes (`10u32`, `1.0f32`), or `#packed`/`#inline`.
- `if`, `switch`, and assignment are **statements**, not expressions.

### Comments & Doc Comments
- Line comments: `// ...`
- Nested block comments: `/* outer /* inner */ outer */`
- Declaration docs: `/// ...` — must immediately precede the declaration with **no blank line** and **no `//` or `/* */`** in between; forbidden on `import`, parameters, or statements.
- Module docs: `//! ...` — placed at top of file.

### Operators
- Logical: `and`, `or`, `!`
- Reference/pointer creation: `&x`, `&mut x`, `&raw x`, `&raw mut x`
- Binding (rebinding reference): `.=` (`let r: &T .= val;`)
- Postfix deref: `r.&` (references `&T`, `&mut T`) and `p.*` (raw pointers `*T`, `*mut T`, `[*]T`, `[*]mut T`)
- Comptime string concat: `++`
- Ranges: `a..b` (exclusive), `a..=b` (inclusive)
- Capture arrow: `->` (`for 0..n -> i`, `for xs -> x`, `catch -> e`, `errdefer -> e`, `when for args -> arg, idx`)
- Switch arm: `=>` with `else =>` default
- Struct literals: `Type { .x = 1, .y = 2 }`, inferred `.{ .x = 1, .y = 2 }`, zero-init `.{}`
- Array repeat: `[0; 64]`
- Contextual enum literal: `.Variant`

---

## 2. Types

### Primitive Types
| Tinoc Name(s) | C11/C23 Type | Notes |
|---|---|---|
| `void` | `void` | Unit / no return value |
| `bool` | `bool` | Scalar |
| `char`, `c_char` | `unsigned char` | Unsigned byte |
| `i8` | `int8_t` | Signed 8-bit |
| `i16`, `c_short` | `int16_t` | Signed 16-bit |
| `i32`, `c_int` | `int32_t` | Signed 32-bit |
| `i64` | `int64_t` | Signed 64-bit |
| `isize`, `c_long` | `ptrdiff_t` | Pointer-sized signed (note: aliases `isize`, not C `long` on Win64) |
| `u8` | `uint8_t` | Unsigned 8-bit |
| `u16`, `c_ushort` | `uint16_t` | Unsigned 16-bit |
| `u32`, `c_uint` | `uint32_t` | Unsigned 32-bit |
| `u64` | `uint64_t` | Unsigned 64-bit |
| `usize`, `c_ulong` | `size_t` | Pointer-sized unsigned (aliases `usize`, not C `unsigned long` on Win64) |
| `f32` | `float` | 32-bit IEEE float |
| `f64` | `double` | 64-bit IEEE float |
| `str` | `struct { const uint8_t *ptr; size_t len; }` | Immutable non-NUL-terminated UTF-8 slice |
| `c_str` | `const char *` | NUL-terminated C string |
| `va_list` | `va_list` | `<stdarg.h>` variadic list |

No `c_llong`, `c_ullong`, `c_schar`, `c_uchar`, `c_float`, `c_double`, `c_size`, or `c_ssize` aliases exist.

### Compound Types
- **Non-null references**: `&T`, `&mut T` (cannot be `nullptr`; deref with `.&`).
- **Nullable raw pointers**: `*T`, `*mut T` (can be `nullptr`; deref with `.*`).
- **Multi-pointers**: `[*]T`, `[*]mut T` (indexable `p[i]`; slicing requires explicit end bound `p[0..n]`).
- **Fixed arrays**: `[N]T` (value type; `.len` gives `N`).
- **Slices**: `[]T`, `[]mut T` (`{ ptr, len }`; mutating elements requires `[]mut T`).
- **Error unions**: `E!T`, `E!void` (no inferred `!T`).
- **Function pointers**: `proc(a: i32, b: i32): i32` (non-capturing C function pointer; supports `...` variadics).
- **Structs, Unions, Enums**: nominal equality (`struct Foo { pub x: i32; }`, `union U { a: i32; b: f32; }`, `enum Color : u8 { Red = 0, Green = 1 }`).
- **Type aliases**: `type Callback = proc(i32): void;`

### Pointer/Slice/Escape Rules
- Tinoc has 3 kinds of procs: normal procs (`proc foo(...)`), associated procs (`proc Type.new(...)`), and receiver procs (`proc (self: &Type) foo(...)`).
- No auto-deref when calling receiver procs on `&T` / `&mut T`: write `r.&.foo()`.
- Calling `v.foo()` on an lvalue `v: T` auto-borrows to `&T` (or `&mut T` if `v` is `mut`).
- Pointer-receiver procs `(self: *T)` / `(self: *mut T)` cannot use dot syntax (`p.foo()` errors); call via UFCS `Type.foo(p, ...)`.
- Escaping references or slices to local stack variables are rejected at compile time.
- Slicing a temporary array or slicing a `c_str` is rejected.

---

## 3. Visibility & Modules

- **Visibility**: module-private (default), `pkg` (visible within same package), `pub` (public). Applies to declarations and struct fields.
- **Import roots**: `std`, `pkg`, `.` (current directory), `..` (parent directory), `<dep_name>` (from `tinoc.tncc` `deps`).
- **Import forms**:
  ```tinoc
  import std.io;
  import std.io as io;
  import std.collections : Vec, String;
  import std {
      io;
      fs;
      collections : Vec, HashMap;
  }
  pub import .sub : self, Foo; // re-export
  ```
- Circular imports are rejected.

---

## 4. Error Handling & `defer`

```tinoc
enum ParseErr : error {
    Empty,       // starts at 1 (0 is reserved for ok)
    Overflow,
}

proc parse_u32(s: str): ParseErr!u32 {
    if s.len == 0 {
        return ParseErr.Empty;
    }
    return 42;
}
```
- **Must-use**: Ignoring an `E!T` or `E!void` return value is a compile error.
- **`try expr`**: Unwraps `T` or returns `E` from the enclosing proc. Enclosing proc must return the **exact same error enum `E`**. Disallowed inside `defer`/`errdefer`.
- **`catch` forms**:
  1. `let x = fallible() catch 0;`
  2. `let x = fallible() catch -> e fallback_expr(e);`
  3. `let x = fallible() catch -> e { return OtherErr.Failed; };` (block must diverge when `T != void`)
  4. `let x = fallible() catch { return 1; };`
  5. `fallible_void() catch {};`
- **`defer`**: Block-scoped LIFO cleanup (`defer buf.deinit();`).
- **`errdefer` / `errdefer -> e`**: Runs in LIFO order only when the enclosing fallible proc returns an error.

---

## 5. Generics, Comptime & Reflection

- **Generic params**: `$T` (type), `$N: usize` (const), trailing defaults, and variadic packs `args: ...$Args`.
- **Constraints**: `where @is_int($T), @size_of($T) >= 4` (every clause must evaluate to comptime `bool`; no trait system).
- **Comptime branching**: `when cond { ... } else when cond2 { ... } else { ... }` — untaken branches are not type-checked.
- **Comptime unrolling**:
  - `when for args -> arg, idx { ... }` over `...$Args` (spread with `...args`).
  - `when for @fields_of($T) -> f { ... }` over non-opaque struct fields (`f.name`, `f.index`, `f.is_pub`; access field with `@field(val.&, f.name)`).
- **Limits**: `MAX_MONO_DEPTH = 64`, `MAX_MONO_INSTANCES = 4096`, `MAX_CONST_DEPTH = 64`, `MAX_WHEN_FOR_STMTS = 4096`.

---

## 6. All 6 `#` Directives (Tags)

| Directive | Target | Behavior |
|---|---|---|
| `#link "lib"` | `extern` block / decl | Links `-l<lib>` (alphanumeric/`_.+-`, cannot start with `-`). Put on `extern` blocks so dead-code pruning doesn't drop it. |
| `#cname "sym"` | `extern` proc/var/struct | Maps Tinoc name to exact C symbol name. |
| `#c_struct` | `struct` / `union` | Emits C `struct Name` / `union Name` instead of `typedef struct Name Name`. |
| `#align N` | `struct` / `union` | Emits `_Alignas(N)` alignment. |
| `#export` / `#export "sym"` | `proc` | Exports unmangled C symbol with `TNC_EXPORT` (`dllexport` / `visibility("default")`). |
| `#test` / `#test "label"` | `proc(): void` | Registers test case discovered by `tinoc test`. |

---

## 7. Complete Table of All 45 `@` Builtins

Verified exhaustively against `src/parser.c` and `src/sema.c`.

| Builtin | Signature | Return | Notes |
|---|---|---|---|
| `@cast(T, x)` | `(Type, expr)` | `T` | Explicit cast. Rejects `void` src, `nullptr`→`&T`, int→error enum, immut→mut cast. Allows `[]u8`↔`str` (immut). |
| `@bit_cast(T, x)` | `(Type, expr)` | `T` | Numeric types only; must have equal non-zero `@size_of`. |
| `@size_of(T)` | `(Type)` | `usize` | Rejects opaque types. |
| `@align_of(T)` | `(Type)` | `usize` | Rejects opaque types. |
| `@offset_of(T, "f")` | `(Type, str)` | `usize` | Struct/union; comptime string field name. |
| `@min(a, b)` | `(expr, expr)` | promoted | Both int or both float; no mixed signed/unsigned. |
| `@max(a, b)` | `(expr, expr)` | promoted | Same as `@min`. |
| `@clamp(x, lo, hi)` | `(expr, expr, expr)` | promoted | All int or all float; no mixed signed/unsigned. |
| `@abs(x)` | `(expr)` | `typeof(x)` | Signed int or float only. |
| `@assert(cond)` | `(bool)` | `void` | Runtime assertion. |
| `@assert_eq(a, b)` | `(expr, expr)` | `void` | Rejects `void` and mixed signed/unsigned ints. |
| `@error_name(e)` | `(expr)` | `str` | Requires error enum value. |
| `@enum_name(v)` | `(expr)` | `str` | Requires any enum value. |
| `@va_start(&mut ap)` | `(&mut va_list)` | `void` | Only inside variadic (`...`) proc. |
| `@va_arg(T, &mut ap)` | `(Type, &mut va_list)` | `T` | Rejects opaque `T` and C-promoted types (`bool`/`char`/`i8`/`u8`/`i16`/`u16` → read `i32`; `f32` → read `f64`). |
| `@va_end(&mut ap)` | `(&mut va_list)` | `void` | Ends `va_list`. |
| `@va_copy(&mut dst, &mut src)` | `(&mut va_list, &mut va_list)` | `void` | Copies `va_list`. |
| `@compile_error("msg")` | `(str)` | *(error)* | Emits compile error (comptime string). |
| `@compile_warn("msg")` | `(str)` | `void` | Emits compile warning (comptime string). |
| `@is_int(T)` | `(Type)` | `bool` | Integer excluding `char`. |
| `@is_float(T)` | `(Type)` | `bool` | `f32` or `f64`. |
| `@is_signed(T)` | `(Type)` | `bool` | `i8..i64`, `isize`. |
| `@is_unsigned(T)` | `(Type)` | `bool` | `u8..u64`, `usize` (excludes `char`). |
| `@is_bool(T)` | `(Type)` | `bool` | `bool`. |
| `@is_pointer(T)` | `(Type)` | `bool` | `*T`, `*mut T`, `[*]T`, `[*]mut T`. |
| `@is_ref(T)` | `(Type)` | `bool` | `&T`, `&mut T`. |
| `@is_slice(T)` | `(Type)` | `bool` | `[]T`, `[]mut T`. |
| `@is_array(T)` | `(Type)` | `bool` | `[N]T`. |
| `@is_struct(T)` | `(Type)` | `bool` | Struct type. |
| `@is_union(T)` | `(Type)` | `bool` | Union type. |
| `@is_enum(T)` | `(Type)` | `bool` | Enum type. |
| `@is_fn(T)` | `(Type)` | `bool` | Function pointer type. |
| `@is_void(T)` | `(Type)` | `bool` | `void`. |
| `@has_field(T, "f")` | `(Type, str)` | `bool` | Visible struct/union fields, or `"len"`/`"ptr"` on `str`/`[N]T`/`[]T`. |
| `@has_decl(T, "m")` | `(Type, str)` | `bool` | Visible associated/receiver procs on struct/union/enum. |
| `@type_of(expr)` | `(expr)` | `str` | Returns type name **string** (not a first-class type). |
| `@type_name(T)` | `(Type)` | `str` | Comptime type name string. |
| `@fields_of(T)` | `(Type)` | *(iter)* | Only valid in `when for @fields_of($T) -> f`. |
| `@field(expr, "f")` | `(expr, str)` | field type | Comptime field access on struct/union or `&T` (auto-derefs `&T`). |
| `@has_feature("f")` | `(str)` | `bool` | Checks active build feature from `tinoc.tncc` / `--features` / `build.tnc`. |
| `@target_os()` | `()` | `str` | Comptime target OS (e.g. `"linux"`, `"macos"`, `"windows"`, `"wasi"`). |
| `@target_arch()` | `()` | `str` | Comptime target arch (e.g. `"x86_64"`, `"aarch64"`, `"wasm32"`). |
| `@target_pointer_width()` | `()` | `usize` | Pointer bit width (`32` or `64`). Exact spelling: `pointer_width`. |
| `@target_endian()` | `()` | `str` | `"little"` or `"big"`. |
| `@build_profile()` | `()` | `str` | Active profile name (`"debug"`, `"release"`, `"fast"`, or custom). |

---

## 8. C Interop Patterns

```tinoc
// 1. System header with #link and opaque struct
#link "m"
extern <stdio.h> {
    struct FILE;
    const EOF: c_int;
    proc printf(fmt: c_str, ...): c_int;
}

// 2. Local C header with #cname
extern "my_lib.h" {
    #c_struct
    struct my_ctx {
        flags: c_uint;
    }

    #cname "my_lib_init"
    proc init_ctx(ctx: *mut my_ctx): c_int;
}

// 3. Headerless extern symbol (provided by c_sources or linked lib)
extern proc ext_fast_crc32(data: [*]u8, len: usize): u32;
extern mut ext_global_flags: c_uint;

// 4. Namespace extern import (great for C macros like errno)
extern import c {
    <errno.h>;
    <stdlib.h>;
}

proc demo(word: str): void {
    // Variadic C calls: bind c_str explicitly or use %.*s for str slices
    let label: c_str = "word";
    printf("%s = %.*s\n", label, @cast(c_int, word.len), @cast(c_str, word.ptr));

    let err: c_int = c.errno;
    let mem: *mut void = c.malloc(64);
    c.free(mem);
}
```
