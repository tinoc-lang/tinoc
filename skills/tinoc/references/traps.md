# Tinoc Compiler Diagnostics & Traps Reference (`beta-v1.0-p1`)

Source-verified against `src/parser.c`, `src/sema.c`, `src/cli.c`, `src/codegen.c`, and `std/*.tnc`.

---

## 1. Verbatim Compiler Errors -> Exact Fixes

| Tinoc Compiler Error | Exact Fix |
|---|---|
| `'var' is not a Tinoc keyword` | Use `mut` for mutable locals or `let` for immutable bindings. |
| `invalid logical operator '&&'` / `'||'` | Use keyword `and` / `or`. |
| `'.=' requires an explicit pointer or reference type annotation` | Annotate the type before `.=`, e.g. `let r: &i32 .= val;` (`: &T`, `: &mut T`, `: *T`, `: *mut T`). |
| `invalid 'main' parameters` | Use `proc main(): c_int` (or `i32`/`void`) or `proc main(argc: c_int, argv: [*]c_str): c_int`. |
| `receiver list must contain exactly one parameter` | Put extra parameters after the method name: `proc (self: &mut Foo) add(x: i32): void`. |
| `cannot reassign immutable binding` | Declare with `mut` instead of `let`. |
| `inaccessible struct field` | Mark the field `pub` (or `pkg` for same-package access). |
| `use '[]' instead of '.{}' to zero-initialize an array` | Write `mut buf: [128]u8 = [];` (`.{}` is for structs, `[]` is for arrays). |
| `cannot access field directly on a reference` | Dereference explicitly with `.&`: `r.&.field`. |
| `cannot access field directly on a raw pointer` | Check for `nullptr`, then dereference with `.*`: `p.*.field`. |
| `cannot use '.*' on a reference` | References (`&T`, `&mut T`) use `.&`. |
| `cannot use '.&' on a raw pointer` | Raw pointers (`*T`, `*mut T`, `[*]T`, `[*]mut T`) use `.*`. |
| `error union value must be handled` | Handle with `try`, `catch`, or bind to a variable. |
| `non-exhaustive switch on 'bool': missing ...` | Cover all cases or add an `else =>` arm. |
| `non-null reference '&T' is not allowed inside a union` | Use a nullable pointer `*T` or `*mut T` inside `union`. |
| `name already bound in this module` | Rename one import with `as <alias>`. |
| `assignment to undeclared identifier '_'` | Tinoc has no `_ = expr;` discard assignment; unused locals are not fatal errors. |
| `no associated procedure or method 'init' on type 'Arena'` | Use `mem.Arena.create(cap)` (or `try_create(cap)` / `from_buf(buf)`), and free with `arena.destroy()`. |

---

## 2. Method Dispatch & Pointer Traps

1. **No auto-deref on `&T` / `&mut T` method calls:** If `r: &Foo` or `r: &mut Foo`, calling `r.bar()` is a compile error even when `bar` takes `(self: &Foo)`. Always write **`r.&.bar()`**.
2. **No dot syntax on `*T` / `*mut T` receivers:** Calling `p.bar()` on a pointer-receiver method `(self: *Foo)` fails; call via UFCS **`Foo.bar(p, ...)`**.
3. **No implicit integer narrowing or signed/unsigned mixing:** Even `@min`, `@max`, `@clamp`, and `@assert_eq` reject mixed signed/unsigned operands. Cast explicitly with `@cast(T, x)`.
4. **No language-level `?T` optional:** `&T` is always non-null (`nullptr` -> `&T` is rejected). Use `std.option.Option($T)` or nullable `*T`.
5. **Escaping stack references/slices:** Returning or storing `&local` or `local_arr[..]` is rejected at compile time. Allocate into a caller `&mut Arena` or return an owned `Vec`/`String`.
6. **Multi-pointer slicing requires an explicit end bound:** `mptr[0..n]` works; `mptr[0..]` fails. Slicing `c_str` or a temporary array literal also fails.

---

## 3. Ownership, Allocator & Cleanup Traps

| Type | Constructor | Cleanup | Custom `Allocator`? | Ownership Caveat |
|---|---|---|---|---|
| `mem.Arena` | `Arena.create(cap)` / `try_create` / `from_buf` | **`destroy()`** | Backing buffer via `from_buf` | Not `init()`, not `deinit()` |
| `Vec($T)`, `String` | `init()` / `init_in(alloc)` | `deinit()` | Yes (`init_in`, `with_capacity_in`) | `String.as_str()` borrows from `String` |
| `HashMap`, `HashSet`, `Deque`, `BitSet`, `StrPool` | `init()` | `deinit()` | **No** (default heap only) | Always `defer x.deinit();` |
| `json.JsonValue` | `json.parse(&mut arena, src)` | `arena.destroy()` | Via `&mut Arena` | Unescaped strings borrow directly from `src` (`src` must outlive `JsonValue`) |
| `json.JsonWriter` | `init()` / `init_in(alloc)` | `deinit()` | Yes (`init_in`) | `as_str()` borrows from writer |
| `fs.File`, `TcpStream`, `TcpListener`, `UdpSocket` | `open_*` / `connect` / `bind` | **`close()`** | N/A | `File` also has `try_close(): FsErr!void` to catch flush errors |
| `os.env(name)` | `os.env("KEY")` | none (borrowed) | `os.env_alloc(name, alloc)` | `env()` borrows libc `getenv` buffer (may be invalidated by `set_env`/`unset_env`) |
| `os.args(...)` | `os.args(@cast(i32, argc), @cast([*][*]u8, argv))` | `args.deinit()` | No | `Vec` is heap-owned; elements borrow C `argv` |
| `http.Url.parse(raw)` | `Url.parse(raw)` | none (borrowed) | N/A | All fields borrow from `raw` |
| `http.{Headers,Request,Response,MultipartBuilder}` | `init(...)` | `deinit()` | No | Heap-owned internal buffers |

---

## 4. C Interop & `libtcc` Traps

1. **Variadic C string coercion:** String literals coerce zero-cost to `c_str` only when expected type is `c_str`. Variadic `...` parameters have no expected type — passing `"Tinoc"` directly to `printf("%s\n", "Tinoc")` passes a `str_t` struct! Bind `let s: c_str = "Tinoc";` first, or use `%.*s` with `@cast(c_int, s.len), @cast(c_str, s.ptr)` for `str`.
2. **Dead-code pruning drops `#link` on unreferenced procs:** Always attach `#link "foo"` to the `extern <header>` block (always collected) or declare `links: ["foo"]` in `tinoc.tncc`.
3. **`c_long` / `c_ulong` alias `isize` / `usize` (`ptrdiff_t` / `size_t`):** On LLP64 Windows (64-bit), C `long` is 32-bit while `isize` is 64-bit. Use `i32`/`u32` if a Windows C ABI explicitly expects 32-bit `long`.
4. **`@va_arg` C default promotions:** `@va_arg` rejects `bool`, `char`, `i8`, `u8`, `i16`, `u16` (read `i32` then `@cast`) and `f32` (read `f64` then `@cast`).
5. **`libtcc` JIT fallback rules:** Built-in `libtcc` is only selected for debug binaries with no `c_sources`, no `--target`, no custom profile, and no `--keep-c`. If `libtcc` fails to compile or link a native library, it does **not** silently retry with `clang` — pass `--cc clang` or `--cc gcc`.
6. **C macros:** Access C macros like `errno` via `extern import c { <errno.h>; }` with an explicit target type (`let e: c_int = c.errno;`).

---

## 5. Known Doc-vs-Code Discrepancies (Verified Against Source)

- **`std/README.md` mentions `Option.expect`** — does **not** exist in `std/option.tnc`. Use `unwrap()` or `unwrap_or()`.
- **`std/README.md` mentions `JsonValue.get_array` / `get_object`** — do **not** exist in `std/json/value.tnc`. Use `v.get("k").unwrap().as_array()` / `.as_object()`.
- **`std/README.md` mentions `UdpSocket.connect`** — does **not** exist in `std/net/udp.tnc`. Use `send_to` / `recv_from`.
- **`tinoc.tncc` keys:** It is `build.c_includes` (not `include_dirs`), and there is no `lib_dirs` key (use `build.c_flags: ["-L..."]` or `build.pkg_config`).
- **Builtin spelling:** `@target_pointer_width()` (not `@target_ptr_width()`), and `@type_of(expr)` evaluates to a `str`, not a first-class type.
- **`std.sync` linking:** `std/sync.tnc` has no `#link` pragma; add `links: ["pthread"]` in `tinoc.tncc` on targets where pthreads are separate from libc.
- **`std.http.client`:** Rejects `https://` with `HttpErr.UnsupportedScheme` (HTTP/1.1 only, no TLS).
