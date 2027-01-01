# Standard Library Index (49 Files)

Check `std` before hand-rolling utilities. Import via `import std.foo;` or
selective `import std.collections : Vec, String, HashMap;`.

## Portable Core
- `std.option` — `Option($T)`: `some`, `none`, `is_some`, `unwrap`, `unwrap_or`, `map`, `take`
- `std.mem` — `Allocator`, `heap_allocator` (POSIX `posix_memalign`), `Arena` (`create`/`destroy`), `FixedBufferAllocator`, `PoolAllocator`, `TrackingAllocator`, `kb`/`mb`/`gb`, `copy`, `zero`, `eql`
- `std.slice` — `eq`, `fill`, `copy`, `reverse`, `sort`, `sort_by`, `binary_search`, `index_of`, `dedup`
- `std.string` — `eq`, `cmp`, `trim`, `starts_with`, `ends_with`, `index_of`, `last_index_of`, `split`, `lines`, `parse_i64`/`parse_u64`/`parse_f64`/`parse_bool`, Arena `concat`/`join`/`replace`
- `std.utf8` — `is_valid`, `decode_first`, `encode`, `codepoint_count`, `CodepointIter`, ASCII classifiers
- `std.fmt` — `format("x={}", x)`, `format_arena`, `format_into`, `to_string`, `format_hex`/`bin`/`oct`
- `std.hash` — `Hasher` (FNV-1a), `fnv1a_str`, `fnv1a_bytes`, `splitmix64`, `hash_value($T)`
- `std.math` — `min`/`max`/`clamp`/`abs`, `<math.h>` wrappers (`sqrt`, `sin`, `cos`, `pow`, `log`), checked ints
- `std.rand` — `Rng.seed(s)`: `next_u64`, `range_u64`, `range_i64`, `next_f64`, `fill_bytes`, `shuffle`
- `std.testing` — `expect`, `expect_eq`, `expect_ne`, `expect_approx`, `expect_str_eq`, `expect_some`/`none`

## Collections (`std.collections`)
- `Vec($T)` — `init` / `init_in(alloc)` / `with_capacity` / `deinit`, `push`, `pop`, `at`, `get`, `as_slice`
- `String` — `init` / `init_in` / `from_str` / `from_str_in` / `deinit`, `push_str`, `as_str`, `as_cstr(): [*]u8`
- `HashMap($K, $V)` — `init` / `with_capacity` / `deinit`, `put`, `get` (`Option`), `get_ptr`, `remove`, `iter`
- `HashSet($T)` — `init` / `deinit`, `insert`, `contains`, `remove`, `union_with`, `intersect`, `difference`
- `Deque($T)` — `init` / `deinit`, `push_front`/`back`, `pop_front`/`back`, `front`, `back`
- `BitSet` — `init` / `with_bits` / `deinit`, `set`, `clear`, `test`, `count_ones`, `next_set`
- `StrPool` — `init` / `with_arena_bytes` / `deinit`, `intern(s): u32`, `lookup`, `get`

## Data, Encoding & Crypto
- `std.encoding.{hex,base64,url}` — hex, standard/URL base64, percent-encoding
- `std.json.{value,parser,writer}` — `parse(&mut arena, s)`, `JsonValue`, `JsonWriter` (`init_in`), `encode($T)`
- `std.crypto.{sha256,sha1,hmac,random}` — pure Tinoc (`Sha256`, `Sha1`, `HmacSha256`, `ct_eq`, `fill_bytes`)

## POSIX System, Concurrency & Networking
- `std.io`, `std.fs`, `std.path`, `std.os`, `std.time`, `std.term`, `std.log` — see `tinoc guide io`
- `std.sync` — `Mutex`, `CondVar`, `Once`, `WaitGroup`, `Thread`, `AtomicI64`, `AtomicBool` — see `tinoc guide concurrency`
- `std.net.{addr,tcp,udp}` & `std.http.{url,headers,message,client}` — see `tinoc guide net`

## Lifecycle Rule
- `Arena` uses `create(...)` / `try_create(...)` and **`destroy()`**.
- Collections & OS/Sync structs use `init()` / `from_str()` and **`deinit()`**.
- Only **`Vec`**, **`String`**, and **`JsonWriter`** accept a custom `Allocator` via `init_in(alloc)`.
