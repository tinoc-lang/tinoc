---
name: tinoc
description: Write, build, test, format, link C libraries, and develop tools in the Tinoc programming language (beta-v1.0-p1). Use whenever creating or editing .tnc files, tinoc.tncc manifests, build.tnc scripts, C interop bindings, tinoc pkg dependencies, tinoc lsp/fmt setups, or tree-sitter-tinoc integrations.
---

# Tinoc Programming Language (`beta-v1.0-p1`)

Tinoc is a data-driven procedural systems language compiled to C11 (optional C23) with a built-in `libtcc` JIT backend for fast debug runs. One binary (`tinoc`) provides the compiler, formatter (`tinoc fmt`), test runner (`tinoc test`), language server (`tinoc lsp`), package manager (`tinoc pkg`), and cross-compilation sysroot manager (`tinoc target`).

## Progressive Reference Map

Read the focused reference file before writing complex code in that domain:

- **`references/language.md`** — Complete syntax, 28 keywords, 6 `#` tags, all 45 `@` builtins, types, generics/comptime, error unions, and C interop.
- **`references/stdlib.md`** — Complete standard library module map, allocators, collections, I/O, FS, OS, sync, log, encoding, crypto, JSON, net, HTTP, and verified caveats.
- **`references/tooling.md`** — All 14 CLI subcommands, `tinoc.tncc` schema (12 sections), `build.tnc` JIT build scripts, `tinoc pkg`, cross-compilation, `tinoc lsp`, `tinoc fmt`, `tree-sitter-tinoc`, and editor configs.

---

## Critical Rules (Avoid AI Hallucinations)

These are the exact mistakes coding agents make when writing Tinoc from Rust/Zig/C habits:

1. **No `fn`, `func`, `var`, `let mut`, `alias`, `orelse`, `&&`, `||`, or `<T>` generics.**
   - Functions use `proc`. Immutable locals use `let x: T = ...;`, mutable locals use `mut x: T = ...;` (never `let mut`).
   - Logical operators are `and` and `or` (never `&&` / `||` in expressions).
   - Generics use parentheses `Vec($T)` and `$N: usize` (never `Vec<T>`).
2. **Explicit dereferencing — `.&` vs `.*` (never swapped, never implicit on `&T` methods).**
   - References (`&T`, `&mut T`) are **non-null** and dereference with **`.&`**.
   - Raw pointers (`*T`, `*mut T`, `[*]T`, `[*]mut T`) are **nullable (`nullptr`)** and dereference with **`.*`**.
   - Calling a method on `r: &T` or `r: &mut T` does **not** auto-deref: write **`r.&.method()`**, not `r.method()`.
   - Pointer-receiver methods `(self: *T)` cannot use dot syntax: call via UFCS `Type.method(p, ...)`.
3. **No language-level `?T` optional or `null`/`none` keyword.**
   - Use `std.option.Option($T)` (`Option(T).some(v)` / `Option(T).none()`) for optional values, or `*T` with `nullptr` for nullable pointers.
   - `Option($T)` has `unwrap()`, `unwrap_or()`, `is_some()`, `is_none()`, `map()`, `and_then()`, `or_else()`, `filter()`, `take()`, `replace()`. **There is NO `.expect()` method.**
4. **Error unions require an explicit error enum (`E!T` or `E!void`, never `!T`).**
   - Declare `enum MyErr : error { NotFound, BadInput }` (variants start at 1; 0 is ok).
   - `try expr` only works inside a proc returning the **same** error enum `E`, and is forbidden inside `defer`/`errdefer`.
   - `catch` binds the error with `-> e` (never `|e|`): `expr catch -> e { return e; }` or `expr catch fallback`.
5. **Captures use `->`, never `|...|`.**
   - Loops: `for items -> item { ... }`, `for items -> item, i { ... }`, `for &mut items -> item { ... }`.
   - Errors: `catch -> e { ... }`, `errdefer -> e { ... }`.
   - Comptime: `when for args -> arg, idx { ... }`, `when for @fields_of($T) -> f { ... }`.
6. **Statements vs expressions & casts.**
   - `if`, `switch`, and assignment are **statements**, not expressions. `switch` arms use `=>` and `else =>`.
   - No implicit narrowing or signed/unsigned mixing (even in `@min`, `@max`, `@clamp`, `@assert_eq`). Use `@cast(T, x)` or `@bit_cast(T, x)`.
   - No numeric type suffixes (`10u32`, `1.0f32` are invalid). Type the binding or use `@cast`.
7. **`defer` is block-scoped LIFO** (not function-scoped like Go).
8. **Cleanup method names differ by type.**
   - `Arena` is created with **`mem.Arena.create(cap)`** / `try_create(cap)` / `from_buf(buf)` (NOT `Arena.init()`) and freed with **`arena.destroy()`** (NOT `deinit()`).
   - `Vec`, `String`, `HashMap`, `HashSet`, `Deque`, `BitSet`, `StrPool`, `JsonWriter`, `Headers`, `Request`, `Response`, `Mutex`, `CondVar`, `Once`, `WaitGroup`, `AtomicI64`, `AtomicBool`, `CmdResult` use **`.deinit()`**.
   - `File`, `TcpStream`, `TcpListener`, `UdpSocket` use **`.close()`** (and `File` also has `.try_close(): FsErr!void`).
   - Only `Vec`, `String`, and `JsonWriter` accept a custom `Allocator` via `init_in(alloc)`. `HashMap`, `HashSet`, `Deque`, `BitSet` use the default heap allocator.
9. **`str` vs `c_str` in C interop.**
   - `str` is a non-null-terminated `{ ptr: *u8, len: usize }` view. `c_str` is `const char *`.
   - String literals coerce to `c_str` only when the expected type is `c_str`. In variadic C calls (`printf("%s", x)`), bind `let s: c_str = "hi";` first, or print `str` slices with `%.*s`, `@cast(c_int, s.len)`, `@cast(c_str, s.ptr)`.
10. **Manifest & CLI names that are often guessed wrong.**
    - There is **no `tinoc doc`** subcommand and **no standalone `-l`** CLI flag.
    - In `tinoc.tncc`, include directories use **`build.c_includes`** (NOT `build.include_dirs`), and library search paths go in **`build.c_flags: ["-L..."]`** or **`build.pkg_config`** (there is NO `build.lib_dirs`).
    - Exact pointer-width builtin is **`@target_pointer_width()`** (NOT `@target_ptr_width()`).

---

## Standard Agent Workflow

When building or editing a Tinoc project:

```sh
# 1. Scaffold (or init existing folder)
tinoc new my_tool          # binary project (use --lib for a library)

# 2. Fast check (parse + typecheck, no codegen)
tinoc check

# 3. Run (uses built-in libtcc JIT automatically in debug mode)
tinoc run -- --flag value

# 4. Run tests (#test procs)
tinoc test                 # current entry module
tinoc test --all           # include imported non-std modules
tinoc test --filter parse  # substring filter

# 5. Format before finishing (always run this!)
tinoc fmt
tinoc fmt --check          # CI verification

# 6. Optimized native build
tinoc build --release      # or --fast / --profile <name>
```

---

## Minimal Verified Examples

### Idiomatic CLI Tool with `std` & Tests

```tinoc
import std {
    io;
    fs;
    os;
    mem;
    json;
    testing;
}

enum AppErr : error {
    IoError,
    ParseError,
}

proc read_name(a: &mut mem.Arena, path: str): AppErr!str {
    let raw: str = fs.read_file(a, path) catch {
        return AppErr.IoError;
    };
    let root: json.JsonValue = json.parse(a, raw) catch {
        return AppErr.ParseError;
    };
    let name_opt = root.get_str("name");
    if name_opt.is_none() {
        return AppErr.ParseError;
    }
    return name_opt.unwrap();
}

#test "json field extraction"
proc test_json_extract(): void {
    mut arena: mem.Arena = mem.Arena.create(mem.kb(64));
    defer arena.destroy();

    let v: json.JsonValue = json.parse(&mut arena, "{\"name\":\"tinoc\"}") catch {
        @assert(false);
        return;
    };
    testing.expect_str_eq(v.get_str("name").unwrap(), "tinoc");
}

proc main(argc: c_int, argv: [*]c_str): c_int {
    mut args = os.args(@cast(i32, argc), @cast([*][*]u8, argv));
    defer args.deinit();

    io.printlnf("tinoc tool: {} args", args.len());
    return 0;
}
```

### Linking Native C Libraries

Three ways to link native C code/libraries (combine as needed):

1. **Inline `#link` tag in `.tnc`** (best for self-contained bindings; put `#link` on the `extern` block so dead-code pruning never drops it):
   ```tinoc
   #link "m"
   extern <math.h> {
       proc sin(x: f64): f64;
   }
   ```
2. **Static declaration in `tinoc.tncc`**:
   ```jsonc
   {
       package: { name: "app", version: "0.1.0", kind: "bin", entry: "src/main.tnc" },
       build: {
           c_std: "c11",
           links: ["sqlite3", "pthread"],
           c_sources: ["csrc/helper.c"],
           c_includes: ["csrc/include"],
           c_flags: ["-L/usr/local/lib"],
           pkg_config: ["libcurl"],
       },
   }
   ```
3. **Dynamic build script (`build.tnc`)**: Auto-executed via JIT before `build`/`run`/`test` (skip with `--no-build-script`). Emit `tinoc:link-lib=...`, `tinoc:link-search=...`, `tinoc:c-flag=...`, `tinoc:c-include=...`, `tinoc:c-source=...`, `tinoc:pkg-config=...`, `tinoc:feature=...` to stdout. See `references/tooling.md`.

**Backend note:** `tinoc run` / `tinoc build` uses the built-in `libtcc` JIT automatically for debug binaries with no `c_sources`, no custom profile, no `--target`, and no `--keep-c`. Whenever `c_sources`, `--release`, `--target`, or custom profile flags are active, Tinoc automatically invokes `$TINOC_CC` / `$CC` / `clang`. Force a C compiler explicitly with `--cc clang` or `--cc gcc`.

---

## Built-in LSP, Formatter & Tree-sitter

- **Language Server (`tinoc lsp`)**: Speaks LSP over stdio (`tinoc-lsp`, UTF-16, incremental sync) with diagnostics, hover, completion (triggers `. @ # $`) + resolve, go-to-definition, type definition, references, rename + prepareRename, document/workspace symbols, signature help, inlay hints, code actions (`quickfix`, `source.organizeImports`), formatting + range formatting, folding/selection ranges, code lens, call/type hierarchy, and semantic tokens (full/delta/range).
- **Formatter (`tinoc fmt`)**: Supports `--style=modern` (default, K&R) and `--style=classic` (Allman), `--check`, and `--stdin`. Configured via `fmt: { style: "modern", ignore: ["gen"] }` in `tinoc.tncc` (`ignore` matches exact directory basenames).
- **Tree-sitter (`tinoc-lang/tree-sitter-tinoc`)**: Provides ABI 15 grammars for both `tinoc` (`.tnc`) and `tncc` (`.tncc`, `tinoc.lock`) plus 8 query files (`highlights`, `indents`, `folds`, `injections`, `locals`, `rainbows`, `tags`, `textobjects`).
- **Quick Helix setup**: `install.sh --helix` (Linux/macOS/Termux) or `install.ps1 -Helix` (Windows) wires `tinoc lsp` and `tinoc fmt --stdin` automatically. See `references/tooling.md` for Neovim, VS Code, and Zed configs.
