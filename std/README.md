# Tinoc Standard Library (`std`) — beta-v1.0-p1

This folder holds the standard library for Tinoc. It gives you the tools you need to write everyday CLI apps and even a self-hosted Tinoc compiler, without pulling in extra dependencies.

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
- `std.mod` (`import std;`): Re-exports `STD_VERSION`, `Option`, `Arena`, `ArenaTemp`, `MemErr`, and all `std.collections` types.
- `std.option`: Generic `Option($T)` with `some`, `none`, `is_some`, `is_none`, `unwrap`, `unwrap_or`, `expect`, `map`, and `or_else`.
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
All collections are published directly by `std/collections/mod.tnc`, so `import std.collections : Vec, String, HashMap;` works right away.
- `std.collections.vec`: `Vec($T)` dynamic growable array.
- `std.collections.string`: `String` owned, growable, NUL-terminated UTF-8 string builder.
- `std.collections.hash_map`: `HashMap($K, $V)` open-addressing hash map with linear probing, tombstones, `get_ptr`, and `iter()`.
- `std.collections.hash_set`: `HashSet($T)` unique-value set with `union_with`, `intersect`, `difference`, and `is_subset`.
- `std.collections.deque`: `Deque($T)` ring-buffer double-ended queue.
- `std.collections.bitset`: `BitSet` dynamic 64-bit-word bitset for flags and compiler dataflow sets.
- `std.collections.str_pool`: `StrPool` arena-backed string interner mapping strings to compact `u32` IDs.

### Formatting, I/O, terminal, time, and OS
- `std.fmt`: Recursive `format_into` (primitives, enums via `@enum_name`, slices/arrays, `Option`, and structs via `@fields_of`), `to_string`, `to_str`, radix/padding helpers (`format_hex`, `format_bin`, `format_oct`, `format_f64_prec`, `format_pad_left`), and variadic `{}` templates (`format`, `formatf_into`, `format_many_into`, `format_joined_into`, `format_arena`).
- `std.io`: Unified variadic `print`, `println`, `eprint`, `eprintln`, `fprint`, `fprintln`, variadic template printers (`printf`, `printlnf`, `eprintf`, `eprintlnf`, `fprintf`, `fprintlnf`), plus `write_all`, `read_some`, `read_all`, and `read_line`.
- `std.fs`: `File` handle plus whole-file helpers (`read_to_string`, `read_file`, `read_bytes`, `write_file`, `write_bytes`, `append_file`, `copy_file`) and directory/metadata ops (`exists`, `is_file`, `is_dir`, `file_size`, `mkdir`, `rmdir`, `remove`, `rename`).
- `std.os`: Environment variables (`env`, `env_or`, `set_env`, `unset_env`), `cwd`, `chdir`, `temp_dir`, `pid`, `args`, `run`, and `run_capture`.
- `std.term`: ANSI style/color constants, `Color` enum, `is_tty`, `supports_color`, `term_size`, and styled writes.
- `std.time`: `Duration`, monotonic `Instant`, `Stopwatch`, wall-clock `unix_secs`/`unix_ms`/`unix_ns`, and `sleep`/`sleep_ms`/`sleep_us`.

## Running tests

Every file in `std/` contains between 30 and 100 built-in `#test` procedures. You can run tests for any single module with `tinoc test`:

```sh
tinoc test -std=std std/collections/hash_map.tnc
tinoc test -std=std std/io.tnc
```

To run the whole standard library test suite:

```sh
for f in std/*.tnc std/collections/*.tnc; do
    tinoc test -std=std "$f" || exit 1
done
```

## Contributing to `std`

If you want to add or edit a module in `std/`, follow these rules so the library stays clean and easy to maintain:

1. **Respect the dependency layers**:
   - Layer 0 (`option`, `mem`, `math`, `hash`, `utf8`, `rand`, `term`, `time`, `testing`) should only depend on other Layer 0 modules or C headers.
   - Layer 1 (`slice`, `string`, `path`) builds on Layer 0.
   - Layer 2 (`collections/*`) builds on Layers 0–1.
   - Layer 3 (`fmt`, `io`, `fs`, `os`, `mod`) builds on Layers 0–2.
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
   - Every module must have at least 30 `#test` procedures covering normal usage, empty inputs, boundary values, and error paths.
   - Keep tests self-contained and clean up any temporary files in `/tmp` using `defer`.
