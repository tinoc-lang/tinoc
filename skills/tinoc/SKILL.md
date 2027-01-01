---
name: tinoc
description: Write, test, format, build, link C libraries, and develop tools in the Tinoc programming language (beta-v1.0-p1). Use whenever creating or editing .tnc files, tinoc.tncc manifests, build.tnc scripts, C interop bindings, tinoc pkg dependencies, tinoc lsp/fmt setups, or tree-sitter-tinoc integrations.
---

# Tinoc (`beta-v1.0-p1`)

Tinoc is a **Procedural Programming (PP)** systems language compiled to C11 (optional C23) with a built-in `libtcc` JIT backend for fast debug runs. One binary (`tinoc`) ships the compiler, formatter (`tinoc fmt`), test runner (`tinoc test`), language server (`tinoc lsp`), package manager (`tinoc pkg`), cross-compilation sysroot manager (`tinoc target`), and offline guide (`tinoc guide`).

- **Inner loop (while editing):** edit -> `tinoc check --json <file>` / `tinoc test --json [path]` (or `tinoc run`, which uses built-in `libtcc` JIT automatically in debug mode). Run `tinoc guide <topic>` or `tinoc guide search <q>` anytime offline.
- **Finish gate (once before stopping):** `tinoc fmt --check` + `tinoc test --all` + `tinoc build --release` (for binaries).
- **Working on the Tinoc compiler repo itself?** Read `AGENTS.md` and `CONTRIBUTING.md`.

> **Status & Honest Boundaries (`beta-v1.0-p1`):**
> - **Paradigm & Roadmap:** `p1` (current C compiler) and `p2` (planned self-hosted compiler) are **Procedural Programming (PP)**. **Data-Driven Procedural Programming (DDPP)** is planned for **`p3`**. Do not describe `p1`/`p2` as DDPP.
> - **Platform scope:** Portable core (`mem`, `option`, `slice`, `string`, `utf8`, `fmt`, `hash`, `math`, `rand`, `collections`, `encoding`, `crypto.{sha1,sha256,hmac}`, `json`, `testing`). OS/I/O modules (`io`, `fs`, `path`, `os`, `time`, `term`, `sync`, `crypto.random`, `net`, `http`) currently target **POSIX**.
> - **Network & Crypto caveats:** `std.http.client` is **HTTP/1.1 only** (`https://` returns `HttpErr.UnsupportedScheme`; no TLS). `std.net` is **IPv4-only**. `std.sync.AtomicI64`/`AtomicBool` are **mutex-backed**, not lock-free. `std.crypto` is **unaudited beta code** — do not use it for production security-critical cryptography.

---

## Write This, Not That

| Write (Tinoc) | Not (Rust / Zig / C / Go habit) |
|---|---|
| `proc add(a: i32, b: i32): i32` | `fn add(a: i32, b: i32) -> i32` / `func` |
| `let x: i32 = 1;` / `mut y: i32 = 2;` | `let mut y = 2;` / `var y = 2;` |
| `a and b`, `a or b`, `!a` | `a && b`, `a \|\| b` |
| `r.&` (deref `&T` / `&mut T`) | `*r` / `r.*` |
| `p.*` (deref `*T` / `*mut T` / `[*]T`) | `*p` / `p.&` |
| `r.&.foo()` (call receiver proc on `&T`) | `r.foo()` (no auto-deref on `&T`) |
| `Type.foo(p, ...)` (for `(self: *T)`) | `p.foo(...)` (dot syntax rejected on `*T`) |
| `Vec($T)`, `Option($T)` | `Vec<T>`, `Option<T>`, `?T` |
| `Option(i32).some(1)` / `.none()` | `Some(1)` / `null` / `none` |
| `opt.unwrap()` / `opt.unwrap_or(0)` | `opt.expect("msg")` (does not exist) |
| `E!T` / `E!void` with `enum E : error` | `!T` (inferred error union does not exist) |
| `expr catch -> e { return e; }` | `expr catch \|e\| { ... }` / `orelse` |
| `for 0..xs.len -> i { ... }` / `for xs -> x { ... }` | `for (items) \|item, i\| { ... }` |
| `switch x { 1 => ..., else => ... }` | `match x { ... }` / `switch` as expression |
| `@cast(u64, x)` / `@bit_cast(u32, f)` | `x as u64` / `10u32` / `1.0f32` |
| `mut buf: [64]u8 = [];` | `mut buf: [64]u8 = .{};` (arrays use `[]`) |
| `let p: Point = .{ .x = 1, .y = 2 };` | `Point { x: 1, y: 2 }` |
| `mut a = mem.Arena.create(mem.kb(64));` | `mem.Arena.init()` (does not exist) |
| `defer a.destroy();` (for `Arena`) | `defer a.deinit();` (`Arena` uses `destroy`) |
| `proc main(argc: c_int, argv: [*]c_str): c_int` | `proc main(argc: c_int, argv: [*][*]u8)` |
| `os.args(argc, argv)` (takes `c_int`, `[*]c_str`) | `os.args(@cast(i32, argc), ...)` (unnecessary cast) |
| `let s: c_str = "hi"; printf("%s\n", s);` | `printf("%s\n", "hi")` (variadic passes `str_t`) |
| `build: { c_includes: ["inc"], c_flags: ["-Llib"] }` | `include_dirs` / `lib_dirs` (don't exist) |
| `@target_pointer_width()` | `@target_ptr_width()` |

---

## Everyday `std` Signatures

```tinoc
// CLI & args
proc main(argc: c_int, argv: [*]c_str): c_int {
    mut args = os.args(argc, argv);
    defer args.deinit();
    io.printlnf("prog={} count={}", args.at(0), args.len());
    return 0;
}

// Memory & Arena (Arena -> destroy(); collections -> deinit())
mut arena = mem.Arena.create(mem.kb(64));   // or try_create(cap), from_buf(buf)
defer arena.destroy();
let mark = arena.temp(); defer mark.end();  // scoped scratch

// Collections (only Vec, String, JsonWriter take custom Allocator via init_in)
mut v = Vec(i32).init();           defer v.deinit();    // v.push(x), v.pop(), v.at(i), v.len(), v.as_slice()
mut s = String.from_str("hello");  defer s.deinit();    // s.push_str("..."), s.as_str(), s.as_cstr()
mut m = HashMap(str, i32).init();  defer m.deinit();    // m.put(k, v), m.get(k): Option(i32), m.get_ptr(k): *mut i32

// Files, JSON & Tests
mut txt = fs.read_to_string("a.txt") catch { return 1; }; defer txt.deinit();
let raw: str = fs.read_file(&mut arena, "a.json") catch { return 1; };
let doc = json.parse(&mut arena, raw) catch { return 1; }; // doc.get_str("k"), doc.get("arr").unwrap().as_array()
let out: String = json.encode(my_struct); defer out.deinit();
```

---

## Already Exists (`std` Anti-Reinvention Index)

Check `std` before hand-rolling utilities (full signatures in `references/stdlib.md`):

- **Memory & Core:** `std.mem` (`Allocator`, `heap_allocator`, `Arena`, `FixedBufferAllocator`, `PoolAllocator`, `TrackingAllocator`), `std.option` (`Option($T)`), `std.slice`, `std.string` (`SplitIter`, `LineIter`, `ParseErr`), `std.utf8`, `std.fmt`, `std.hash`, `std.math`, `std.rand`.
- **Collections:** `std.collections` (`Vec`, `String`, `HashMap`, `HashSet`, `Deque`, `BitSet`, `StrPool`).
- **I/O, OS & CLI:** `std.io` (`print`/`println`/`printlnf`/`eprintlnf`, `BufReader`), `std.fs` (`File`, `read_to_string`, `read_file`, `write_file`, `mkdir`), `std.path` (`join`, `dirname`, `basename`, `extension`, `normalize`), `std.os` (`args`, `env`, `cwd`, `exec_argv`, `exec_argv_capture`, `run_capture`), `std.time` (`Duration`, `Instant`, `Stopwatch`, `sleep_ms`), `std.term` (`Color`, `supports_color`, `term_size`).
- **Concurrency & Logging:** `std.sync` (`Mutex`, `CondVar`, `Once`, `WaitGroup`, `Thread`, `AtomicI64`, `AtomicBool` — add `links: ["pthread"]` where needed), `std.log` (`Level`, `Logger`, global `info`/`warn`/`err` + `*f`).
- **Data, Crypto & Net:** `std.encoding.{base64,hex,url}`, `std.crypto.{sha256,sha1,hmac,random}` (pure Tinoc + `/dev/urandom`), `std.json.{value,parser,writer}` (DOM + streaming `JsonWriter` + reflection `encode`), `std.net.{addr,tcp,udp}` (IPv4), `std.http.{url,headers,message,client}` (HTTP/1.1), `std.testing`.

---

## A Project & Linking Native C Libraries

```sh
tinoc new my_tool && cd my_tool && tinoc test && tinoc run
```

Link native C code/libraries in three ways (combine as needed; details in `references/language.md` and `references/tooling.md`):
1. **Inline `#link` on `extern` blocks** (always place `#link` on the `extern` block so dead-code pruning never drops it):
   ```tinoc
   #link "m"
   extern <math.h> { proc sin(x: f64): f64; }
   ```
2. **Manifest (`tinoc.tncc`)**: `build: { links: ["sqlite3"], c_sources: ["csrc/glue.c"], c_includes: ["csrc/inc"], c_flags: ["-L/usr/local/lib"], pkg_config: ["libcurl"] }` (supports per-target `target: { unix: { ... }, windows: { ... } }`).
3. **JIT Build Script (`build.tnc`)**: Runs automatically before `build`/`run`/`test` (skip with `--no-build-script`). Print `tinoc:link-lib=`, `tinoc:link-search=`, `tinoc:c-flag=`, `tinoc:c-include=`, `tinoc:c-source=`, `tinoc:pkg-config=`, `tinoc:feature=`, `tinoc:warning=`, `tinoc:error=` to stdout.

**Backend rule:** Debug bin builds with no `c_sources`, no `--target`, no custom profile, and no `--keep-c` run on the built-in **`libtcc` JIT**. Everything else automatically uses `$TINOC_CC` / `$CC` / `clang` (override with `--cc clang` or `--cc gcc`).

---

## Ownership & Memory

- Plain structs and `[N]T` arrays have **value semantics**. Slices (`[]T`, `str`) are non-owning `{ ptr, len }` views.
- Returning or storing a reference (`&T`) or slice pointing to a local stack variable is a compile error.
- `defer` is **block-scoped LIFO** (not function-scoped like Go). `errdefer [-> e]` runs only on error return from a fallible proc.
- Verify zero leaks in `#test` blocks using `mem.TrackingAllocator` (`@assert(!tracker.has_leaks())`).

---

## Pitfalls (Full Catalog in `references/traps.md`)

- **No auto-deref on `&T` receiver procs** (`r.&.foo()`), and **no dot syntax on `*T` receivers** (`Type.foo(p)`).
- **`str` is not NUL-terminated**; print slices via `%.*s` with `@cast(c_int, s.len), @cast(c_str, s.ptr)`.
- **`json.parse` zero-copy strings** borrow directly from input `src` — `src` must outlive `JsonValue`, and `arena.destroy()` frees escaped strings/arrays/objects.
- **No `tinoc doc` subcommand** and **no standalone `-l` CLI flag**.
- **Non-existent procs (do not hallucinate):** `Option.expect` (use `unwrap`/`unwrap_or`), `JsonValue.get_array`/`get_object` (use `v.get("k").unwrap().as_array()` / `.as_object()`), and `UdpSocket.connect` (use `send_to`/`recv_from`) do **not** exist in `std/`.

---

## The CLI (All 15 Subcommands)

| Question / Task | Command |
|---|---|
| Create or init project | `tinoc new <name> [--bin\|--lib]` / `tinoc init [--bin\|--lib]` |
| Fast syntax + type check | `tinoc check [file] [--json]` |
| Run `#test` procs | `tinoc test [path] [--json] [--all] [--include-std] [--only-fail] [--filter <s>]` |
| Build or JIT-run | `tinoc run [file] [-- args]` / `tinoc build [--release\|--fast\|--cc clang]` |
| Inspect generated C11/C23 | `tinoc emit [file] [-o out.c]` |
| Format / verify formatting | `tinoc fmt [paths] [--style=modern\|classic]` / `tinoc fmt --check` / `--stdin` |
| Manage dependencies | `tinoc pkg <add\|remove\|update\|sync\|list\|tree\|vendor>` |
| Cross-compile sysroots | `tinoc target <list\|add\|remove\|dir>` + `tinoc build --release --target <triple>` |
| Start Language Server (stdio) | `tinoc lsp [--style=modern\|classic]` (20+ LSP features; `install.sh --helix`) |
| Offline language & stdlib guide | `tinoc guide [topic\|list\|search <q>\|--all] [--json] [--plain]` |
| Clean build artifacts | `tinoc clean [--all]` |

---

## Install

- **Linux / macOS / Termux:** `curl -fsSL https://raw.githubusercontent.com/tinoc-lang/tinoc/main/install.sh | sh` (options: `--rolling`, `--version <tag>`, `--helix`, `--check`, `--uninstall`).
- **Windows (PowerShell):** `irm https://raw.githubusercontent.com/tinoc-lang/tinoc/main/install.ps1 | iex` (options: `$env:TINOC_ROLLING=1`, `$env:TINOC_HELIX=1`).

---

## Where to Read Next

| Need | Read |
|---|---|
| Complete syntax, 28 keywords, 6 `#` tags, all 45 `@` builtins, generics, C interop | `references/language.md` |
| Complete `std.*` module signatures, allocators, JSON, net, HTTP, sync | `references/stdlib.md` |
| `tinoc.tncc` 12-section schema, `build.tnc`, `tinoc pkg`, LSP, fmt, `tree-sitter-tinoc`, editor configs | `references/tooling.md` |
| Verbatim compiler errors -> exact fixes, runtime/ownership/C-interop traps | `references/traps.md` |
| Working, compiler-verified `.tnc` recipes with `#test` blocks | `examples/` (`hello.tnc`, `tour.tnc`, `errors_defer.tnc`, `allocators.tnc`, `cli_json.tnc`, `c_interop.tnc`, `comptime_reflect.tnc`, `net_http.tnc`, `sync_log.tnc`, `build_script_demo/`) |
