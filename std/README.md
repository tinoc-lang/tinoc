# Tinoc Standard Library (`std`)

This folder holds the Tinoc standard library. It gives you memory allocators, strings, dynamic arrays, hash maps, console I/O, file and OS helpers, math functions, and terminal colors.

This guide has two parts: one for people using `std` in their programs, and one for people contributing to `std`.

---

## For Consumers

### Importing Modules

Import the modules you need at the top of your `.tnc` file:

```tinoc
import std.mem;
import std.string;
import std.io;
import std.fs;
```

You can also import `std` as a group if you want several modules at once:

```tinoc
import std {
    io;
    math;
}
```

When running or building from the repo root, pass `-std=std` if your compiler setup does not point to `std/` by default:

```sh
./out/tinoc run -std=std examples/std_io.tnc
```

### How Memory Works in `std`

Tinoc does not have a garbage collector, so `std` keeps memory ownership simple and clear. Almost every module follows one of three rules:

1. **Zero allocation (borrowed views)** — Helpers like `string.trim`, `string.split_next`, `fs.path_dir`, and `os.args_get` just return a `str` slice pointing into memory that already exists. They do not allocate anything, so you do not free their result, but the slice only stays valid while the original memory is alive.
2. **Arena-owned memory (`&mut mem.Arena`)** — Functions like `fs.read_file`, `os.cwd`, `string.clone`, and `mem.arena_push_str` take an `Arena` and copy their result into it. You do not free each string one by one; you just reset or destroy the whole arena when you are done.
3. **Arena-or-heap containers (`*mut mem.Arena`)** — Containers like `StrBuilder`, `ByteVec`, `I32Vec`, `StrMap`, and `U64Map` take an arena pointer in `*_init`:
   - Pass `&raw mut arena` to allocate inside your arena.
   - Pass `nullptr` to allocate on the C heap (`malloc`/`realloc`/`free`), and pair it with `defer *_free(&mut container);`.

#### `defer`, `errdefer`, and `ArenaTemp`

Use `defer` right after creating an arena, opening a directory, or initializing a heap container so cleanup always runs when the scope ends:

```tinoc
mut arena: mem.Arena = mem.arena_create(mem.kb(64));
defer mem.arena_destroy(&mut arena);

mut list: vec.I32Vec = vec.i32vec_init(nullptr);
defer vec.i32vec_free(&mut list);
```

When you need scratch memory inside a loop or helper function, save a checkpoint with `arena_temp_begin` and rewind it with `defer`:

```tinoc
let tmp: mem.ArenaTemp = mem.arena_temp_begin(&mut arena);
defer mem.arena_temp_end(tmp);
```

Functions like `fs.read_file` and `io.read_line` use `errdefer mem.arena_temp_end(tmp);` inside themselves, so if a read fails halfway through, the arena rolls back automatically.

### Error Handling (`try` and `catch`)

Fallible functions in `std` return typed error unions like `FsErr!str` or `ParseErr!i64`.

- Use `try` to pass an error up to the caller.
- Use `catch` to handle an error right away or supply a default value.

```tinoc
let port: u64 = string.parse_u64("8080") catch 3000;

let text: str = fs.read_file(&mut arena, "config.txt") catch -> err {
    io.eprintln("could not read config.txt");
    return 1;
};
```

Each module defines its own error enum:

- `std.mem`: `MemErr` (`OutOfMemory`, `InvalidAlign`, `Overflow`)
- `std.string`: `ParseErr` (`Empty`, `InvalidDigit`, `Overflow`)
- `std.io`: `IoErr` (`WriteFailed`, `ReadFailed`, `UnexpectedEof`, `TooLarge`)
- `std.fs`: `FsErr` (`InvalidPath`, `NotFound`, `IsDirectory`, `OpenFailed`, `SeekFailed`, `ReadFailed`, `WriteFailed`, `TooLarge`, `OutOfMemory`, `RemoveFailed`, `MkdirFailed`, `RenameFailed`)
- `std.os`: `OsErr` (`NotFound`, `InvalidArg`, `SpawnFailed`, `WaitFailed`, `Failed`)
- `std.math`: `MathErr` (`Overflow`, `DivByZero`)

### Module Guide

#### `std.mod` (`std/mod.tnc`)

Root module that re-exports all nine modules below (`mem`, `string`, `io`, `fs`, `os`, `map`, `vec`, `term`, `math`).

#### `std.mem` (`std/mem.tnc`)

Memory utilities, raw C heap wrappers (`alloc_raw`, `realloc_raw`, `free_raw`), byte operations (`copy`, `move_bytes`, `zero`, `set`, `eql`, `swap_bytes`, `index_of_byte`), size/alignment helpers (`kb`, `mb`, `gb`, `is_power_of_two`, `align_up`, `align_down`), and the `Arena` linear bump allocator.

Arena functions come in both fallible (`arena_try_create`, `arena_try_alloc*`, `arena_try_realloc_aligned`) and panicking (`arena_create`, `arena_alloc*`, `arena_realloc_aligned`) forms. You can also wrap a stack buffer with `arena_init` to avoid heap calls completely.

```tinoc
mut buf: [1024]u8 = [];
mut scratch: mem.Arena = mem.arena_init(buf[..]);
let tag: str = mem.arena_push_str(&mut scratch, "local");
```

#### `std.string` (`std/string.tnc`)

Tools for working with Tinoc `str` views and null-terminated `c_str` values:

- **Conversions**: `cstr_len`, `from_parts`, `from_cstr`, `clone`, `to_cstr`.
- **Inspecting and slicing**: `is_empty`, `eq`, `eq_cstr`, `eq_ignore_ascii_case`, `starts_with`, `ends_with`, `contains`, `count_byte`, `sub`, `slice`, `take`, `drop`, `trim_left`, `trim_right`, `trim`, `trim_prefix`, `trim_suffix`, `find_byte`, `find_last_byte`, `find_str`.
- **Zero-alloc iterators**: `SplitIter` (`split_init`, `split_next`) and `LineIter` (`lines_init`, `lines_next`).
- **Checked number parsing**: `parse_u64`, `parse_i64`, `parse_hex_u64`, `parse_f64`.
- **Hashing**: 64-bit FNV-1a (`hash`, `hash_bytes`).
- **Building strings**: `StrBuilder` (`sb_init`, `sb_push_*`, `sb_as_str`, `sb_as_cstr`, `sb_to_str`, `sb_to_cstr`, `sb_clear`, `sb_free`). Always keeps a trailing `'\0'` so `sb_as_cstr` is O(1).

```tinoc
mut it: string.SplitIter = string.split_init("a,b,c", 44); // ','
mut part: str = "";
while string.split_next(&mut it, &mut part) {
    io.println(part);
}
```

#### `std.vec` (`std/vec.tnc`)

Typed dynamic arrays: `ByteVec` (`u8`), `I32Vec` (`i32`), `U32Vec` (`u32`), `UsizeVec` (`usize`), and `StrVec` (`str`).

Each type supports `*_init`, `*_reserve`, `*_push`, `*_pop`, `*_clear`, `*_free`, and `*_as_slice` (plus `bytevec_extend`, `*_swap_remove`, and `*_ordered_remove` where available). Note that `StrVec` stores `str` views without copying their bytes.

```tinoc
mut ids: vec.U32Vec = vec.u32vec_init(&raw mut arena);
vec.u32vec_push(&mut ids, 1);
vec.u32vec_push(&mut ids, 2);
let view: []u32 = vec.u32vec_as_slice(&ids);
```

#### `std.map` (`std/map.tnc`)

Open-addressing hash maps (`StrMap` and `U64Map`) with a 75% load factor and backward-shift deletion (no tombstones), plus `StrPool` for arena-backed string interning and `u64_hash` (SplitMix64).

`StrMap` also includes `u32` and `*void` helpers (`strmap_put_u32`, `strmap_get_u32`, `strmap_put_ptr`, `strmap_get_ptr`). Like `StrVec`, `StrMap` borrows key slices; use `StrPool` if you want unique arena-owned string keys.

```tinoc
mut pool: map.StrPool = map.strpool_init(&raw mut arena);
let a: str = map.strpool_intern(&mut pool, "hello");
let b: str = map.strpool_intern(&mut pool, "hello");
// a.ptr == b.ptr
```

#### `std.io` (`std/io.tnc`)

Direct POSIX `write`/`read` helpers without C `printf` format strings:

- **Descriptors**: `STDIN_FD` (0), `STDOUT_FD` (1), `STDERR_FD` (2).
- **Stdout / stderr printing**: `print`, `println`, `print_char`, `print_i64`, `println_i64`, `print_u64`, `println_u64`, `print_hex`, `println_hex`, `print_f64`, `print_bool`, plus matching `eprint*` procs for stderr.
- **Fallible fd I/O**: `write_all`, `write_str`, `read_fd`, `read_all_fd`, `read_all_fd_str`, `read_line`.
- **C stdio flushing**: `flush_stdout`, `flush_stderr`.

`println` and `eprintln` write short lines (`<= 1024` bytes) together with `'\n'` in a single OS `write` call so output from concurrent writers does not split mid-line.

#### `std.fs` (`std/fs.tnc`)

Filesystem and path utilities:

- **Checks and size**: `exists`, `dir_exists`, `file_exists`, `is_symlink`, `file_size`.
- **Reading and writing**: `read_bytes`, `read_file`, `read_file_limit`, `write_bytes`, `write_file`, `append_file`, `copy_file`.
- **Directories and mutations**: `mkdir_p`, `remove_file`, `remove_dir`, `rename_path`, `remove_tree`, and `DirIter` (`dir_open`, `dir_next`, `dir_close`).
- **Path helpers**: `path_is_abs`, `path_dir`, `path_base`, `path_ext`, `path_stem`, `path_join`.

`read_bytes` and `read_file_limit` use a streaming read loop (using `fstat` only as an initial capacity hint), so they work cleanly on `/proc/*` files and pipes as well as regular files. `copy_file` checks for self-copy first and deletes partial output if a copy fails halfway through.

#### `std.os` (`std/os.tnc`)

Operating system helpers for CLI tools and compilers:

- **Arguments**: `Args`, `args_init`, `args_get`, `args_get_cstr`.
- **Environment**: `getenv`, `setenv`, `unsetenv`.
- **Processes**: `exit`, `abort`, `getpid`, `run_process`.
- **Working directory and paths**: `cwd`, `chdir`, `realpath_str`.
- **Terminal checks**: `isatty`, `term_has_color`.
- **Monotonic clock and sleep**: `now_ns`, `now_ms`, `sleep_ms`.

#### `std.math` (`std/math.tnc`)

Math constants (`PI`, `TAU`, `E`, `SQRT2`), integer limits (`I32_MAX`, `I32_MIN`, `I64_MAX`, `I64_MIN`, `U64_MAX`), `<math.h>` wrappers (`sqrt`, `pow`, `sin`, `cos`, `tan`, `atan2`, `floor`, `ceil`, `round`, `fabs`, `fmod`, `log`, `exp`), `lerp`, `approx_eq`, integer/bit helpers (`gcd`, `lcm`, `is_pow2`, `next_pow2`, `popcount_u64`, `clz_u64`, `ctz_u64`), and checked 64-bit math (`add_checked_i64`, `sub_checked_i64`, `mul_checked_i64`, `div_checked_i64`, `add_checked_u64`, `sub_checked_u64`, `mul_checked_u64`).

#### `std.term` (`std/term.tnc`)

ANSI escape constants (`RESET`, `BOLD`, `DIM`, `ITALIC`, `UNDERLINE`, standard and bright foreground colors) plus `has_color(fd)` (respects `NO_COLOR`, `FORCE_COLOR`, `isatty`, and `TERM=dumb`) and `code(enabled, seq)`.

---

## For Contributors

### Folder Layout

Each standard library module is one `.tnc` file inside `std/`, and `std/mod.tnc` re-exports all of them:

```text
std/
  README.md   # This guide
  mod.tnc     # Root re-exports
  mem.tnc     # Raw memory helpers and Arena
  string.tnc  # String views, parsing, iterators, hashing, StrBuilder
  vec.tnc     # Typed dynamic arrays
  map.tnc     # StrMap, U64Map, StrPool
  io.tnc      # Console I/O and raw fd read/write
  fs.tnc      # Files, directories, and path helpers
  os.tnc      # CLI args, env, processes, cwd, clock, sleep
  math.tnc    # Float math, bit helpers, checked 64-bit math
  term.tnc    # ANSI colors and TTY checks
```

### Adding a New Module or Function

1. If you are adding a function to an existing module, keep it in the matching section, use `import .mem;` / `import .string;` (relative imports inside `std/`), and add `///` doc comments.
2. If you are adding a new module `std/<name>.tnc`, add a `//!` module doc header at the top and re-export it in `std/mod.tnc` with `pub import .<name>;`.
3. Add tests covering normal cases and edge cases (empty inputs, null pointers, overflow boundaries, error paths).

### Memory and Safety Rules

Follow these rules in every `std/*.tnc` file:

- **Check for `usize` overflow** before computing `len + delta`, `cap * 2`, or `cap * elem_size` in growth and push functions. Never let sizes wrap silently.
- **Preserve `.arena` on `*_free`**: when freeing an arena-or-heap container (`vec_free`, `strmap_free`, `u64map_free`, `sb_free`), reset the buffer pointer, `len`, and `cap`, but do not clear `.arena`. Otherwise, pushing into a freed arena-backed container would silently switch to `malloc` and leak.
- **Use fallible allocation where errors are returned**: inside functions that return an error union (like `FsErr!T`), use `mem.arena_try_alloc_*` and `errdefer mem.arena_temp_end(tmp);` so out-of-memory returns an error and rolls back cleanly instead of aborting.
- **Do not silently clamp broken inputs**: assert preconditions like power-of-two alignments (for non-zero `align`) or return an explicit error variant instead of guessing.
- **Clean up partial state on error**: close file handles with `defer`, roll back arenas with `errdefer`, and delete partial output files when a multi-step write fails.

### Doc-Comment Rules

The Tinoc compiler checks doc-comment placement strictly, so follow these rules or your file will fail to compile:

- Put `//!` module doc comments **only at the very top** of the file, before any `import` or declaration. Blank lines between `//!` lines are allowed, and indented Markdown code blocks work fine.
- Put `///` declaration doc comments **directly above** a declaration (`pub proc`, `pub struct`, `pub enum`, `pub type`, `pub const`, `pub mut`, struct fields, enum variants, `extern` decls) with **no blank line** and **no `//` or `/* */` comment** in between.
- **Never** put `///` on `import` or `pub import` statements, on `proc` parameters, on statements inside a `proc`, right before `}`, or trailing at the end of a code line.
- Use `////` or `//` for regular section banners and internal notes.
- Write docs in plain, direct English: explain what the function does, what errors it can return, and who owns any returned pointer or slice.

### Running the Test Suite

Build the compiler and run the full test suite from the repository root:

```sh
./build.sh && ./test.sh
```

You can also run individual examples or test files directly:

```sh
./out/tinoc run -std=std examples/std_mem.tnc
./out/tinoc run -std=std examples/std_string.tnc
./out/tinoc run -std=std examples/std_io.tnc
./out/tinoc run -std=std examples/std_fs.tnc
./out/tinoc run -std=std examples/std_os.tnc
./out/tinoc run -std=std tests/test_std_edge_cases.tnc
```
