# tinoc

A PP(Procedural Programming) language for fast, lightweight and maintainable software.

This is the `p1` compiler for **Tinoc** written in C.

Tinoc targets C for machine codegen.

## Key-Philosophy

Meaningful. Accurate. Small. Perfomance.

## Current features (p1)

- Procedures (`proc name(): type { ... }`)
- Variable declarations with optional type annotations:
  - `let x = 10;` (inferred, immutable)
  - `let x: i32 = 10;` (explicit)
  - `mut y: i32 = 0;` (mutable)
  - `const Z: str = "Hello";` (constant)
- Assignment (`y = 42;`) — only to `mut` variables
- Full expression support (arithmetic, bitwise, comparisons, `and`/`or`, unary)
- Basic type checking and inference
- Supported types: `i32`, `i64`, `u32`, `u64`, `bool`, `char`, `str`, `c_int` (alias of i32), `void`

Tinoc is Licensed under [MIT](LICENSE).

