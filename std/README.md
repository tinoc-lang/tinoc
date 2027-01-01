# Tinoc Standard Library (`std`) — beta-v1.0-p1

This folder holds the standard library for Tinoc. It gives you the tools you need to write CLI apps, network clients, API libraries, and even a self-hosted Tinoc compiler, without pulling in extra dependencies.

Every module uses modern Tinoc features like generics (`$T`), variadic packs (`...$Args`), compile-time `when` and reflection (`@fields_of`, `@field`, `@enum_name`), `Option($T)`, typed error unions, `defer`/`errdefer`, and built-in `#test` blocks.

## Quick start (for consumers)

You can import any module directly from `std`, or pull common types straight from `std` and `std.collections`.

```tinoc
import std.io;
import std.collections : Vec, String, HashMap;

proc main(): void {
    // Variadic print and printlnf work on primitives, enums, slices, Option, and structs
    io.println("Hello from Tinoc ", "beta-v1.0-p1!");
    io.println(42);
    io.printlnf("x={}, ok={}", 10, true);

    // Growable heap collections follow init() + defer deinit()
    mut nums: Vec(i32) = Vec(i32).init();
    defer nums.deinit();
    nums.push(10);
    nums.push(20);

    mut scores: HashMap(str, i32) = HashMap(str, i32).init();
    defer scores.deinit();
    scores.put("ada", 98);
    io.printlnf("ada={}", scores.get_or("ada", 0));
}
```

## Module map

### Core and memory
- `std.mod` (`import std;`): Re-exports `STD_VERSION`, `Option`, `Arena`, `ArenaTemp`, `MemErr`, all `std.collections` types, and all top-level modules.
- `std.option`: Generic `Option($T)` with `some`, `none`, `is_some`, `is_none`, `unwrap`, `unwrap_or`, `map`, and `or_else`.
- `std.mem`: Explicit `Allocator` interface (`heap_allocator`, `Arena`, `FixedBufferAllocator`, `PoolAllocator`, `TrackingAllocator`), alignment helpers, byte ops (`copy`, `move_bytes`, `set`, `zero`, `eql`), and generic `swap`.
- `std.slice`: Zero-allocation generic slice algorithms (`sort`, `sort_by`, `binary_search`, `reverse`, `rotate_left`, `dedup`, `copy`, `fill`, `eq`, `min_val`, `max_val`, `sum`).
- `std.testing`: Assertion helpers for `#test` blocks (`expect_eq`, `expect_ne`, `expect_approx`, `expect_str_*`, `expect_slice_eq`, `expect_some`, `expect_none`).

### Numbers, text, and paths
- `std.math`: Wraps `<math.h>` (`sqrt`, `pow`, `sin`, `cos`, `log`, `exp`, `floor`, `ceil`), generic `min`/`max`/`clamp`/`abs`, bit helpers (`popcount_u64`, `clz_u64`, `ctz_u64`, `rotl_u64`), and overflow-checked integer math.
- `std.hash`: FNV-1a hashing, SplitMix64 mixing, streaming `Hasher`, and generic `hash_value($T)` / `key_eq($T)` used by `HashMap` and `HashSet`.
- `std.rand`: Fast deterministic `Rng` (xoshiro256** seeded via SplitMix64) with bounded integer ranges, floats, `fill_bytes`, and `shuffle`.
- `std.utf8`: ASCII character classifiers plus UTF-8 encoding, decoding, validation, codepoint counting, and `CodepointIter`.
- `std.string`: Borrowed `str` helpers (`eq`, `cmp`, `trim`, `starts_with`, `ends_with`, `index_of`, `split`, `split_byte`, `lines`), typed number parsers (`parse_i64`, `parse_u64`, `parse_i64_radix`, `parse_f64`, `parse_bool`), and `Arena`-backed builders (`clone`, `concat`, `join`, `repeat`, `replace`, `to_cstr`).
- `std.path`: POSIX path inspection (`dirname`, `basename`, `stem`, `extension`, `has_ext`, `split_ext`) and `Arena`-backed builders (`join`, `join_many`, `with_ext`, `normalize`).

### Collections (`std.collections`)
All collections are published directly by `std/collections/mod.tnc`, so `import std.collections : Vec, String, HashMap;` works right away. (`Vec`, `String`, and `JsonWriter` also support custom allocators via `init_in`.)
- `std.collections.vec`: `Vec($T)` dynamic growable array.
- `std.collections.string`: `String` owned, growable, NUL-terminated UTF-8 string builder.
- `std.collections.hash_map`: `HashMap($K, $V)` open-addressing hash map with linear probing, tombstones, `get_ptr`, and `iter()`.
- `std.collections.hash_set`: `HashSet($T)` unique-value set with `union_with`, `intersect`, `difference`, and `is_subset`.
- `std.collections.deque`: `Deque($T)` ring-buffer double-ended queue.
- `std.collections.bitset`: `BitSet` dynamic 64-bit-word bitset for flags and compiler dataflow sets.
- `std.collections.str_pool`: `StrPool` arena-backed string interner mapping strings to compact `u32` IDs.

### Formatting, I/O, terminal, time, and OS
- `std.fmt`: Recursive `format_into` (primitives, enums via `@enum_name`, slices/arrays, `Option`, and structs via `@fields_of`), `to_string`, `to_str`, radix/padding helpers (`format_hex`, `format_bin`, `format_oct`, `format_f64_prec`, `format_pad_left`), and variadic `{}` templates (`format`, `formatf_into`, `format_many_into`, `format_joined_into`, `format_arena`).
- `std.io`: Unified variadic `print`, `println`, `eprint`, `eprintln`, `fprint`, `fprintln`, variadic template printers (`printf`, `printlnf`, `eprintf`, `eprintlnf`, `fprintf`, `fprintlnf`), plus `BufReader`, `write_all`, `read_some`, `read_all`, and `read_line`.
- `std.fs`: `File` handle plus whole-file helpers (`read_to_string`, `read_file`, `read_bytes`, `write_file`, `write_bytes`, `append_file`, `copy_file`) and directory/metadata ops (`exists`, `is_file`, `is_dir`, `file_size`, `mkdir`, `rmdir`, `remove`, `rename`).
- `std.os`: Environment variables (`env`, `env_or`, `set_env`, `unset_env`), `cwd`, `chdir`, `temp_dir`, `pid`, `args(argc, argv)`, shell-free `exec_argv` / `exec_argv_capture`, and shell `run` / `run_capture`.
- `std.term`: ANSI style/color constants, `Color` enum, `is_tty`, `supports_color`, `term_size`, and styled writes.
- `std.time`: `Duration`, monotonic `Instant`, `Stopwatch`, wall-clock `unix_secs`/`unix_ms`/`unix_ns`, and `sleep`/`sleep_ms`/`sleep_us`.

### Encoding, crypto, and JSON
- `std.encoding` (`std/encoding/`):
  - `std.encoding.hex`: Hex encoding and decoding (`encode`, `encode_upper`, `encode_to_string`, `encode_arena`, `decode`, `decode_to_vec`, `is_valid`).
  - `std.encoding.base64`: RFC 4648 standard and URL-safe Base64 (padded and unpadded) with strict validation.
  - `std.encoding.url`: RFC 3986 percent-encoding (`encode_component`, `encode_query`, `decode`, `decode_query`).
- `std.crypto` (`std/crypto/`):
  - `std.crypto.sha256`: Pure-Tinoc SHA-256 (`Sha256` streaming hasher with idempotent `final()`, `hash`, `hash_str`, `hash_hex`). Unaudited beta code.
  - `std.crypto.sha1`: Pure-Tinoc SHA-1 (`Sha1` streaming hasher with idempotent `final()`, `hash`, `hash_str`, `hash_hex`) for legacy protocols like WebSocket handshakes.
  - `std.crypto.hmac`: HMAC-SHA256 (`HmacSha256`, `sha256`, `sha256_str`, `sha256_hex`, constant-time `verify_sha256`).
  - `std.crypto.random`: OS randomness via `/dev/urandom` (`fill_bytes`, `random_u64`, `random_u32`, `random_hex`) and constant-time equality (`ct_eq`, `ct_eq_32`, `ct_eq_str`).
- `std.json` (`std/json/`):
  - `std.json.value`: Arena-backed `JsonValue` DOM with `JsonKind`, `JsonErr`, `JsonEntry`, object getters (`get`, `get_str`, `get_i64`, `get_f64`, `get_bool`), and typed accessors (`as_array`, `as_object`, `as_str`, `as_i64`, `as_f64`, `as_bool`).
  - `std.json.parser`: RFC 8259 parser (`parse`, `parse_with_depth`, `HARD_MAX_DEPTH = 512`) with zero-copy unescaped strings, UTF-16 surrogate pair decoding, and depth limits.
  - `std.json.writer`: Compact and pretty serializers (`stringify`, `stringify_pretty`, `write_value`, `write_escaped_str`, `MAX_WRITE_DEPTH = 512`), streaming `JsonWriter` (`init` / `init_in`), and reflection-based `encode` / `encode_into` for Tinoc structs.

### Networking, HTTP, concurrency, and logging
- `std.net` (`std/net/`):
  - `std.net.addr`: `NetErr`, `Ipv4Addr`, `SocketAddrV4`, byte-order helpers (`htons`, `ntohs`, `htonl`, `ntohl`), and DNS lookup (`resolve_ipv4`, rejects embedded NUL bytes).
  - `std.net.tcp`: POSIX `TcpStream` (`connect`, `read`, `read_exact`, `write`, `write_all`, `set_read_timeout_ms`, `set_write_timeout_ms`, `shutdown_write`, `shutdown_both`, `close`) and `TcpListener` (`bind`, `local_port`, `accept`, `close`).
  - `std.net.udp`: POSIX `UdpSocket` (`bind`, `bind_addr`, `send_to`, `send_str_to`, `recv_from`, `set_read_timeout_ms`, `close`).
- `std.http` (`std/http/`):
  - `std.http.url`: `HttpErr` and zero-copy `Url` parser (`parse` with bracketed IPv6 host validation, `effective_port`, `request_target`, `to_string`).
  - `std.http.headers`: Case-insensitive ASCII `Headers` map with safe CR/LF validation.
  - `std.http.message`: `Method`, HTTP status constants, `reason_phrase`, `Request`, `Response`, `parse_request`, `parse_response`, `decode_chunked`, and `MultipartBuilder` for file uploads.
  - `std.http.client`: Pure-Tinoc HTTP/1.1 `Client` over `std.net.TcpStream` (`send`, `get`, `post_json`, `post_bytes`, ~64 MiB response body cap). Plain `http://` works directly; `https://` returns `HttpErr.UnsupportedScheme` until TLS is added.
- `std.sync`: POSIX concurrency primitives — `Mutex`, `CondVar`, `Once`, `WaitGroup`, `Thread`, and mutex-backed `AtomicI64` / `AtomicBool` (call `deinit()` on atomics; never lock a `deinit()`-ed `Mutex`).
- `std.log`: Thread-safe lightweight structured logger with `Level` (`Trace`, `Debug`, `Info`, `Warn`, `Error`, `Off`), `Logger` (fd sink, optional ANSI colors, timestamps, prefix, and variadic `{}` formatting), and global logger helpers.

## Running tests

Every file in `std/` contains built-in `#test` procedures. You can run tests for any single module with `tinoc test`:

```sh
tinoc test -std=std std/collections/hash_map.tnc
tinoc test -std=std std/json/mod.tnc
tinoc test -std=std std/http/mod.tnc
```

To run the whole standard library test suite:

```sh
for f in std/*.tnc std/collections/*.tnc std/encoding/*.tnc std/crypto/*.tnc std/json/*.tnc std/net/*.tnc std/http/*.tnc; do
    tinoc test -std=std "$f" || exit 1
done
```

## Contributing to `std`

If you want to add or edit a module in `std/`, follow these rules so the library stays clean and easy to maintain:

1. **Respect the dependency layers**:
   - Layer 0 (`option`, `mem`, `math`, `hash`, `utf8`, `rand`, `term`, `time`, `testing`) should only depend on other Layer 0 modules or C headers.
   - Layer 1 (`slice`, `string`, `path`) builds on Layer 0.
   - Layer 2 (`collections/*`) builds on Layers 0–1.
   - Layer 3 (`fmt`, `io`, `fs`, `os`, `encoding/*`, `crypto/*`, `json/*`, `sync`, `log`) builds on Layers 0–2.
   - Layer 4 (`net/*`, `http/*`, `mod`) builds on Layers 0–3.
   Never create circular imports between layers.
2. **Use consistent lifecycle names**:
   - Heap-owning types use `Type.init()`, `Type.with_capacity(...)`, and `(self: &mut Type) deinit()`. Make `deinit()` safe to call twice.
   - Arena-backed helpers take `a: &mut Arena` as their first argument.
3. **Return typed errors instead of crashing**:
   - Fallible operations should define a small `pub enum ...Err : error` and return `Err!T`.
   - Use `errdefer` to clean up partial allocations if a step fails halfway through.
4. **Keep C interop warning-free**:
   - Use `extern <header.h>` for standard C11 functions, and standalone `#cname "..." extern proc ...;` for POSIX functions like `clock_gettime`, `setenv`, or `popen` so C11 builds stay clean with zero warnings.
5. **Document every public item clearly**:
   - Start each file with a `//!` module doc comment and a short runnable example.
   - Write plain, direct `///` comments on every `pub` type, constant, and procedure.
   - Use single-line section comments (`// --- Section ---`) instead of multi-line banner boxes.
6. **Add thorough built-in tests**:
   - Every module must have thorough `#test` procedures covering normal usage, empty inputs, boundary values, and error paths.
   - Keep tests self-contained and clean up any temporary files (prefer `os.temp_dir()` for Termux/Android portability) using `defer`.
