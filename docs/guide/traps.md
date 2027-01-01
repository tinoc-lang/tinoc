# Common Traps & Gotchas

Memorize this list to avoid 95% of first-turn compile and runtime errors.

## Syntax & Type System Traps
1. **`if` and `switch` are statements, not expressions**: write `if c { return 1; } return 2;`, never `return if c { 1 } else { 2 };`.
2. **Strict `.&` vs `.*` split**: `.&` dereferences `&T`/`&mut T`; `.*` dereferences `*T`/`*mut T`/`[*]T`. Never mix them, and never expect auto-deref on `&T` (`r.&.field`, `r.&.method()`).
3. **No type suffixes on literals**: write `@cast(u32, 10)`, not `10u32`; `@cast(f32, 1.0)`, not `1.0f32`.
4. **Array vs struct zero-init**: arrays use `mut buf: [64]u8 = [];`; structs use `.{ .x = 1 }` or `{}`.
5. **Error enums require `: error`**: write `enum MyErr : error { Fail }` and `MyErr!T`. There is no inferred `!T` and no `@cast(MyErr, int)`.
6. **`catch` syntax**: `expr catch -> e { return e; }` (arrow `-> e`, not `|e|`). Non-void `catch` blocks must `return`, `break`, or `continue`.
7. **Logical operators are words**: `and`, `or`, `!` — not `&&` or `||`.
8. **`when` goes inside `proc`**: compile-time `when @target_os() == ...` is a statement inside procedures, not a top-level declaration.
9. **Const-pointer provenance**: casting `*T` -> `usize` -> `*mut T` is a compile error even across `mut` reassignment or arithmetic.
10. **Narrow signed const overflow**: `const X: i8 = @cast(i8, -128) / @cast(i8, -1);` and out-of-range const shifts are compile errors.
11. **`@bit_cast` is numeric-only**: equal-size ints/floats only; rejects `bool` and pointers.
12. **Doc comment placement**: `///` cannot follow code on the same line, cannot have a blank line before its declaration, and cannot dangle at EOF.

## Control-Flow & Runtime Traps
13. **`defer` is block-scoped LIFO** (not function-scoped like Go). No `try`, `return`, or escaping `break`/`continue` inside `defer`.
14. **C variadic strings**: `printf("%s\n", "hi")` passes a Tinoc `str` struct unless typed as `c_str` (`let s: c_str = "hi";`).
15. **`@va_arg` C promotions**: read `i32` for `bool`/`char`/`i8`/`u8`/`i16`/`u16` and `f64` for `f32`.
16. **Stdlib naming traps**:
    - `Arena` uses `create()`/`destroy()`, not `init()`/`deinit()`.
    - `Option` has `unwrap()`/`unwrap_or()`, **no** `expect()`.
    - `JsonValue` has `as_array()`/`as_object()`, **no** `get_array()`/`get_object()`.
    - `TcpStream` uses `set_read_timeout_ms` / `shutdown_write` / `shutdown_both`.
    - `UdpSocket` has **no** `connect()`.
    - Dead `Mutex.lock()`/`unlock()` traps via `@assert`; `AtomicI64`/`AtomicBool` are mutex-backed and need `deinit()`.
17. **CLI flag trap**: use `--features a,b` (plural), not `--feature a`.
