# Tinoc Standard Library Reference (`beta-v1.0-p1`)

Source-verified against `std/*.tnc` and `std/*/*.tnc` (`std.STD_VERSION == "beta-v1.0-p1"`).

> **Platform note:** Core modules (`mem`, `option`, `slice`, `string`, `utf8`, `fmt`, `hash`, `math`, `rand`, `collections`, `encoding`, `crypto.{sha1,sha256,hmac}`, `json`, `testing`) are portable. OS/I/O modules (`io`, `fs`, `path`, `os`, `time`, `term`, `sync`, `crypto.random`, `net`, `http`) currently target POSIX.

---

## 1. Memory & Allocators (`std.mem`)

- **`Allocator`**: Vtable interface (`alloc`, `realloc`, `free`, `alloc_zeroed`, `dupe`, etc.).
- **`heap_allocator(): Allocator`**: Global libc `malloc`/`realloc`/`free` allocator.
- **`Arena`**: Bump arena allocator.
  - `Arena.create(cap)` (or `Arena.try_create(cap): MemErr!Arena`), `Arena.from_buf(buf: []mut u8)` (helpers: `mem.kb(n)`, `mem.mb(n)`)
  - `allocator(): Allocator`, `alloc(size)`, `alloc_one($T)`, `alloc_slice($T, len)`, `dupe($T, src)`, `reset()`
  - Scoped scratch: `let tmp = arena.temp(); defer tmp.end();`
  - **Cleanup: `arena.destroy()`** (NOT `deinit()`).
- **`FixedBufferAllocator`**: Stack/buffer-backed allocator (`FixedBufferAllocator.init(buf: []mut u8)`, `allocator()`, `reset()`).
- **`PoolAllocator`**: Fixed-size block pool (`PoolAllocator.init(...)`, `allocator()`, `reset()`).
- **`TrackingAllocator`**: Leak-detecting wrapper (`TrackingAllocator.init(backing)`, `allocator()`, `has_leaks(): bool`, `leaked_bytes(): usize`).

---

## 2. Option & Collections (`std.option`, `std.collections`)

### `std.option.Option($T)`
- Constructors: `Option($T).some(val)`, `Option($T).none()`, `Option($T).from_ptr(ptr: *$T)`
- Receiver procs: `is_some()`, `is_none()`, `unwrap()`, `unwrap_or(default)`, `or_else(f)`, `and_then(f)`, `map(f)`, `filter(pred)`, `replace(val)`, `take()`, `clear()`, `eq(other)`.
- **Caveat:** There is **NO `.expect()` receiver proc** on `Option($T)`.

### `std.collections`
Re-exports `Vec`, `String`, `HashMap`, `HashSet`, `Deque`, `BitSet`, `StrPool`. All require **`defer x.deinit();`**.

| Type | Custom `Allocator`? | Key Operations |
|---|---|---|
| `Vec($T)` | Yes: `init_in(alloc)`, `with_capacity_in(alloc, cap)` | `init()`, `with_capacity(n)`, `push`, `pop(): Option($T)`, `get(i)`, `set(i, v)`, `len()`, `is_empty()`, `as_slice(): []$T`, `as_mut_slice(): []mut $T`, `clear()`, `deinit()` |
| `String` | Yes: `init_in(alloc)`, `with_capacity_in(alloc, cap)` | `init()`, `from_str(s)`, `push_byte`, `push_str`, `as_str(): str`, `as_cstr(): [*]u8`, `len()`, `is_empty()`, `clear()`, `deinit()` |
| `HashMap($K, $V)` | No (default heap) | `init()`, `put(k, v)`, `get(k): Option($V)`, `get_ptr(k): *mut $V`, `contains(k)`, `remove(k)`, `len()`, `clear()`, `deinit()` |
| `HashSet($T)` | No (default heap) | `init()`, `insert(v)`, `contains(v)`, `remove(v)`, `union_with(&HashSet($T))`, `intersect(&HashSet($T))`, `difference(&HashSet($T))`, `len()`, `deinit()` |
| `Deque($T)` | No (default heap) | `init()`, `push_front`, `push_back`, `pop_front`, `pop_back`, `len()`, `deinit()` |
| `BitSet` | No (default heap) | `init()`, `set(i)`, `clear(idx: usize)`, `test(i)`, `count_ones(): usize`, `deinit()` |
| `StrPool` | No (default heap) | String interning pool; `init()`, `intern(s: str): u32`, `deinit()` |

---

## 3. Core Utilities

- **`std.slice`**: Zero-alloc generic slice helpers (`eq`, `index_of`, `contains`, `starts_with`, `ends_with`, `reverse`, `sort`, `binary_search`, etc.). Mutating helpers require `[]mut $T`.
- **`std.string`**: String inspection (`starts_with`, `ends_with`, `contains`, `trim`, `index_of`, `split` → `SplitIter`, `lines` → `LineIter`), integer/float parsing (`ParseErr`), and `Arena`-backed builders (`concat`, `join`, `replace`).
- **`std.utf8`**: UTF-8 validation/decoding; `CodepointIter.next(out: &mut u32): bool`.
- **`std.fmt`**:
  - `format(tmpl: str, args: ...$Args): String` and `to_string(val: $T): String` (owned `String` — caller must call `deinit()`).
  - `format_arena(a: &mut Arena, tmpl: str, args: ...$Args): str`.
  - `formatf_into(dst: &mut String, tmpl: str, args: ...$Args): void`.
- **`std.hash`**, **`std.math`**, **`std.rand`** (`Rng.seed(s: u64)`).
- **`std.testing`**: `expect(cond)`, `expect_eq(a, b)`, `expect_ne(a, b)`, `expect_str_eq(a, b)`, `expect_slice_eq(a, b)`, `expect_some(opt)`, `expect_none(opt)`, etc.

---

## 4. I/O, Filesystem, Path, OS, Time & Terminal

### `std.io`
- Constants: `STDIN_FD = 0`, `STDOUT_FD = 1`, `STDERR_FD = 2`.
- Error: `IoErr { ReadFailed, WriteFailed, InvalidFd }`.
- Variadic infallible printers: `print`, `println`, `newline`, `eprint`, `eprintln`, `fprint`, `fprintln`, `printf`, `printlnf`, `eprintf`, `eprintlnf`, `fprintf`, `fprintlnf`.
- Fallible printers: `try_fprint`, `try_fprintln`, `try_fprintf`, `try_fprintlnf`.
- FD I/O: `write_all`, `write_str`, `read_some`, `read_all(fd: i32): IoErr!String`, `read_line(): IoErr!Option(String)`, `read_line_fd(fd)`, `flush()`.
- Buffered: `BufReader.init(fd)` + `r.read_line(): IoErr!Option(String)` (4 KiB buffer).

### `std.fs`
- Error: `FsErr { OpenFailed, ReadFailed, WriteFailed, SeekFailed, RemoveFailed, RenameFailed, MkdirFailed, RmdirFailed, StatFailed, Closed }`.
- `File`: `File.open_read(p)`, `File.create(p)`, `File.open_append(p)`; receiver procs `is_open()`, `read(buf)`, `write(data)`, `write_str(s)`, `flush()`, `size()`, `try_close(): FsErr!void`, `close()`.
- Whole-file & dir helpers: `read_to_string(p): FsErr!String`, `read_file(a: &mut Arena, p): FsErr!str`, `read_bytes(p): FsErr!Vec(u8)`, `write_file(p, s)`, `write_bytes(p, data)`, `append_file(p, s)`, `exists(p)`, `is_dir(p)`, `is_file(p)`, `file_size(p)`, `remove(p)`, `rename(old, new)`, `copy_file(src, dst)`, `mkdir(p)`, `rmdir(p)`.

### `std.path`
- Zero-alloc inspection (POSIX `'/'`): `is_abs`, `is_rel`, `dirname`, `basename`, `extension(): Option(str)`, `stem`, `has_ext`, `split_ext(): PathExtSplit`.
- `Arena` builders: `join(a, l, r)`, `join_many(a, parts)`, `with_ext(a, p, ext)`, `normalize(a, p)`.

### `std.os`
- Error: `OsErr { EnvFailed, GetCwdFailed, ChdirFailed, SpawnFailed }`.
- Env: `env(name): Option(str)` (borrowed from `getenv`), `env_alloc(name, alloc): Option(String)`, `env_or(name, fallback)`, `has_env`, `set_env`, `unset_env`.
- Process: `args(argc: c_int, argv: [*]c_str): Vec(str)` (call directly from `main(argc: c_int, argv: [*]c_str)` as `os.args(argc, argv)`, `defer args.deinit()`), `cwd(): OsErr!String`, `chdir(p)`, `temp_dir()`, `pid()`, `exit(code)`, `abort()`.
- Exec: `run(cmd): i32` (`/bin/sh -c`), `exec_argv_capture(argv: []str): OsErr!ExecCaptureResult`, `exec_argv(argv: []str): OsErr!i32` / `spawn(argv)` (no shell), `run_capture(cmd): OsErr!CmdResult` (stdout only; `defer res.deinit()`, `res.ok()`).

### `std.time`
- `Duration`: `zero`, `from_ns/us/ms/secs`, `as_ns/us/ms/secs/secs_f64`, `add`, `sub`, `mul`, `eq`, `lt`.
- `Instant`: `Instant.now()`, `duration_since(earlier)`, `elapsed()`.
- `Stopwatch`: `start_new()`, `stopped()`, `pause()`, `resume()`, `reset()`, `elapsed()`.
- Wall clock & sleep: `unix_secs()`, `unix_ms()`, `unix_ns()`, `sleep(d)`, `sleep_ms(ms)`, `sleep_us(us)`.

### `std.term`
- ANSI constants (`RESET`, `BOLD`, `RED`..`WHITE`, `BG_*`, `CLEAR_SCREEN`, etc.) and `Color` enum (`fg_code()`, `bg_code()`).
- `is_tty(fd)`, `stdin_is_tty()`, `stdout_is_tty()`, `stderr_is_tty()`, `supports_color()` (honors `NO_COLOR`), `term_size(): TermSize` (reads `COLUMNS`/`LINES`, defaults `80x24`), `write_styled`, `write_colored`.

---

## 5. Concurrency & Logging (`std.sync`, `std.log`)

### `std.sync`
- **Linking caveat:** `std/sync.tnc` has no `#link` pragma. Add `links: ["pthread"]` in `tinoc.tncc` on targets where pthreads aren't built into libc.
- Error: `SyncErr { InitFailed, LockFailed, Busy, Timeout, SpawnFailed, JoinFailed, OutOfMemory }`.
- Types (all require `deinit()` except `Thread` which uses `join()` or `detach()`):
  - `Mutex`: `init()`, `lock()`, `try_lock()`, `unlock()`, `deinit()`.
  - `CondVar`: `init()`, `wait(&mut m)`, `wait_timeout_ms(&mut m, ms): bool`, `signal()`, `broadcast()`, `deinit()`.
  - `Once`: `init()`, `call(proc(): void)`, `is_done()`, `deinit()`.
  - `WaitGroup`: `init()`, `add(delta)`, `done()`, `wait()`, `deinit()`.
  - `Thread`: `Thread.spawn(entry: proc(*mut void): *mut void, arg: *mut void)`, `join(): SyncErr!*mut void`, `detach()`, `Thread.sleep_ms(ms)`.
  - `AtomicI64` / `AtomicBool` (**mutex-backed**, not lock-free): `init(v)`, `load()`, `store(v)`, `fetch_add`/`fetch_sub` (I64), `swap` (Bool), `compare_exchange(exp, des)`, `deinit()`.

### `std.log`
- `Level`: `Trace`, `Debug`, `Info`, `Warn`, `Error`, `Off` (`to_str()`, `short_str()`, `Level.from_str(s)`).
- `Logger`: `stderr_logger()`, `stdout_logger()`, `fd_logger(fd)`; builders `with_level`, `with_color`, `with_time`, `with_prefix`; receiver procs `trace/debug/info/warn/err` and `tracef/debugf/infof/warnf/errf`.
- Global logger (thread-safe via `pthread_once` + mutex): `set_level`, `set_color`, `set_time`, `set_prefix`, `set_fd`, plus `trace..err` and `tracef..errf`.

---

## 6. Encoding, Crypto & JSON

- **`std.encoding`** (re-exports `hex`, `base64`, `url`):
  - `base64`: `encode`/`decode`, `encode_url`/`decode_url`, `encode_to_string`, `decode_to_vec` (`Base64Err`).
  - `hex`: `encode`/`encode_upper`/`decode`, `encode_to_string`, `encode_arena`, `decode_to_vec` (`HexErr`).
  - `url`: `encode_component`, `encode_query`, `decode`, `decode_query` (`UrlEncErr`).
- **`std.crypto`** (re-exports `sha256`, `sha1`, `hmac`, `random`, `ct_eq`, `fill_bytes`):
  - `sha256` / `sha1`: streaming `init`/`update`/`update_str`/`final`, one-shot `hash`, `hash_str`, `hash_hex`, `hash_str_hex`.
  - `hmac`: `HmacSha256`, `sha256`, `sha256_str`, `sha256_hex`, `verify_sha256` (constant-time).
  - `random`: `/dev/urandom` CSPRNG — `fill_bytes`, `random_u64`, `random_u32`, `random_hex` (`CryptoErr`), plus constant-time `ct_eq`, `ct_eq_32`, `ct_eq_str`.
- **`std.json`** (re-exports `value`, `parser`, `writer`):
  - Parse: `json.parse(&mut arena, src): JsonErr!JsonValue`, `parse_with_depth(&mut arena, src, max_depth)`.
    - **Ownership caveat:** Unescaped strings are zero-copy slices into `src` (`src` must outlive `JsonValue`); escaped strings, arrays, and objects live in `arena` (`defer arena.destroy()`).
  - Inspect `JsonValue`: `is_null/bool/int/float/number/str/array/object`, `as_bool/i64/f64/str/array/object`, `len()`, `at(i)`, `get(key)`, `has(key)`, `get_str/get_i64/get_f64/get_bool`.
    - **Caveat:** `get_array` and `get_object` do **not** exist on `JsonValue`. Use `v.get("k").unwrap().as_array()` / `.as_object()`.
  - Write / Serialize: `stringify(v): String`, `stringify_pretty(v, indent): String`, streaming `JsonWriter` (`init()` / `init_in(alloc)` / `deinit()`), and reflection encoder `json.encode(val: $T): String` / `encode_into(&mut dst, val)`.

---

## 7. Networking & HTTP (`std.net`, `std.http`)

### `std.net` (IPv4-only, POSIX)
- Error: `NetErr { InvalidAddr, SocketFailed, BindFailed, ListenFailed, AcceptFailed, ConnectFailed, ReadFailed, WriteFailed, Closed, Timeout, ResolveFailed, SetOptFailed }`.
- `Ipv4Addr`, `SocketAddrV4`, `resolve_ipv4(host, port): NetErr!SocketAddrV4`.
- `TcpStream`: `connect(host, port)`, `connect_addr`, `read`, `read_exact`, `read_all`, `read_all_limit(max)`, `write`, `write_all`, `write_str`, `set_read_timeout_ms`, `set_write_timeout_ms`, `set_nodelay`, `shutdown_write`, `shutdown_both`, `close()`.
- `TcpListener`: `bind(host, port)`, `bind_addr`, `local_addr`, `local_port`, `accept(): NetErr!TcpStream`, `accept_with_addr(): NetErr!TcpAccept`, `close()`.
- `UdpSocket`: `bind(host, port)`, `bind_addr`, `send_to`, `send_str_to`, `recv_from`, `set_read_timeout_ms`, `close()`. (**No `UdpSocket.connect` receiver proc.**)

### `std.http` (HTTP/1.1 only — no TLS/HTTPS)
- Error: `HttpErr { InvalidUrl, InvalidMethod, InvalidStatus, InvalidHeader, InvalidRequest, InvalidResponse, InvalidChunk, UnsupportedScheme, BodyTooLarge, ConnectionFailed, IoFailed }`.
- **HTTPS caveat:** `Url.parse` parses `http`/`https`/`ws`/`wss`, but `Client.send` rejects non-`http` schemes with `HttpErr.UnsupportedScheme`.
- `Url`: `Url.parse(raw)` (borrows from `raw`), `effective_port()`, `request_target(): String`.
- `Headers`, `Request`, `Response`, `MultipartBuilder`: heap-owned — always `defer x.deinit();`.
- `Client`: `Client.init().with_timeout_ms(5000)`, `send(url, &req)`, `get(url)`, `post_json(url, json_body)`, `post_bytes(url, content_type, bytes)`.
- Top-level helpers: `http.get(url): HttpErr!Response`, `http.post_json(url, json_body): HttpErr!Response`.
