# Tinoc AI Agent Bootstrap

Read this card once before writing any `.tnc` code.

## Inner Loop & Finish Gate
- Edit loop: `tinoc check` (syntax+types) -> `tinoc test` (runs `#test` via JIT).
- Finish gate: `tinoc fmt --check` && `tinoc test --all` && `tinoc build --release`.
- Machine-readable output: `tinoc check --json`, `tinoc build --json`, `tinoc test --json`, `tinoc fmt --check --json`, `tinoc pkg list|tree --json`, `tinoc target list --json`, `tinoc doc <t> --json`, `tinoc explain <CODE> --json`, `tinoc inspect <file[:line:col]> --json`, `tinoc guide <t> --json`.

## Write This, Not That
| Write (Tinoc) | Not (Rust / Zig / C / Go habit) |
|---|---|
| `proc f(a: i32): i32` | `fn f(a: i32) -> i32` / `func` |
| `let x: i32 = 1;` / `mut y: i32 = 2;` | `let mut y = 2;` / `var y = 2;` |
| `a and b`, `a or b`, `!a` | `a && b`, `a || b` |
| `r.&` (deref `&T` / `&mut T`) | `*r` / `r.*` |
| `p.*` (deref `*T` / `*mut T` / `[*]T`) | `*p` / `p.&` |
| `r.&.foo()` (explicit deref on `&T` receiver proc) | `r.foo()` (no auto-deref on `&T`) |
| `Vec($T)`, `Option($T)` | `Vec<T>`, `Option<T>`, `?T` |
| `Option(i32).some(1)` / `.none()` | `Some(1)` / `null` |
| `opt.unwrap()` / `opt.unwrap_or(0)` | `opt.expect("msg")` (does not exist) |
| `enum E : error { Bad }` + `E!T` | `error E { ... }` / `!T` |
| `expr catch -> e { return e; }` | `expr catch |e| { ... }` |
| `if c { return 1; } return 2;` | `return if c { 1 } else { 2 };` (`if` is stmt) |
| `for 0..xs.len -> i { ... }` | `for (xs) |x, i| { ... }` |
| `switch x { 1 => ..., else => ... }` | `match x { ... }` (`switch` is stmt) |
| `@cast(u64, x)` / `@bit_cast(u32, f)` | `x as u64` / `10u32` |
| `mut buf: [64]u8 = [];` | `mut buf: [64]u8 = .{};` |
| `let p: Point = .{ .x = 1, .y = 2 };` | `Point { x: 1, y: 2 }` |
| `Arena.create(mem.kb(64))` + `destroy()` | `Arena.init()` / `deinit()` |
| `os.args(argc, argv)` (`c_int`, `[*]c_str`) | `os.args(@cast(i32, argc), ...)` |
| `let s: c_str = "hi"; printf("%s\n", s);` | `printf("%s\n", "hi")` (passes `str_t`) |
| `--features a,b` | `--feature a` (invalid flag) |

## Everyday `std` Signatures (Check `tinoc guide std` Before Hand-Rolling)
```tinoc
// Memory & Arena
mut arena = mem.Arena.create(mem.kb(64)); defer arena.destroy();
let mark = arena.temp(); defer mark.end();

// Collections (only Vec, String, JsonWriter support init_in(alloc))
mut v = Vec(i32).init();          defer v.deinit(); // push, pop, at, len, as_slice
mut s = String.from_str("hi");    defer s.deinit(); // push_str, as_str, as_cstr
mut m = HashMap(str, i32).init(); defer m.deinit(); // put, get -> Option, get_ptr

// Files, OS & JSON
mut txt = fs.read_to_string("a.txt") catch { return 1; }; defer txt.deinit();
let argv: [2]str = ["echo", "ok"];
mut cap = os.exec_argv_capture(argv[0..2]) catch { return 1; }; defer cap.deinit();
let doc = json.parse(&mut arena, raw) catch { return 1; };
let arr = doc.get("items").unwrap().as_array();     // as_array / as_object
mut out: String = json.encode(my_struct); defer out.deinit();
```

## Honest Boundaries
- `p1` (current C compiler) and `p2` are Procedural Programming (PP); Data-Driven PP is planned for `p3`.
- OS/I/O modules (`io`, `fs`, `path`, `os`, `time`, `term`, `sync`, `log`, `crypto.random`, `net`, `http`) target **POSIX**.
- `std.net` is **IPv4-only**; `std.http.client` is **HTTP/1.1-only** (no TLS; `https://` returns `UnsupportedScheme`).
- `std.sync.AtomicI64`/`AtomicBool` are **mutex-backed** (require `deinit()`, link `pthread`).
- `std.crypto` is pure-Tinoc **unaudited beta** code (not for production security-critical crypto).
