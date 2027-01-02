<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/png/tinoc-logo-dark.png">
    <source media="(prefers-color-scheme: light)" srcset="assets/png/tinoc-logo.png">
    <img alt="Tinoc — Procedural Systems Language" src="assets/png/tinoc-logo.png" width="360">
  </picture>
</p>

# tinoc · beta-v1.0-p1

Tinoc is a procedural programming language for fast, small, and easy-to-maintain software.

This is the `p1` compiler for Tinoc, written in C with zero external dependencies. It outputs clean C11 code (with optional C23 support), so it works with `clang`, `gcc`, and `tcc`. It also includes `libtcc` for fast JIT runs when you are testing code.

## Key Ideas

Meaningful. Accurate. Small. Performance.

- **Explicit code**: Nothing happens behind your back. Mutable borrows use `&mut`, reference dereferencing uses `.&`, and raw pointer dereferencing uses `.*`.
- **Procedural**: `struct` holds plain data, and standalone `proc` functions work on that data (`p1` and `p2` are Procedural Programming; Data-Driven Procedural Programming arrives in `p3`).
- **Direct C interop**: You can call C functions directly using `extern <header>` blocks.
- **One binary**: The compiler, formatter (`tinoc fmt`), test runner (`tinoc test`), language server (`tinoc lsp`), package manager (`tinoc pkg`), sysroot manager (`tinoc target`), and offline guide (`tinoc guide`) are all in one tool.

## Install

### Quick Install (No Git Clone)

Download and install the latest pre-built release directly into `~/.tinoc` (auto-detects OS/arch, verifies SHA-256, and adds `tinoc` to your `PATH`).

**Linux, macOS, or Termux:**

```sh
curl -fsSL https://raw.githubusercontent.com/tinoc-lang/tinoc/main/install.sh | sh
```

With options (rolling build, specific version, Helix setup, or update check):

```sh
# Install the latest rolling build from main
curl -fsSL https://raw.githubusercontent.com/tinoc-lang/tinoc/main/install.sh | sh -s -- --rolling

# Install a specific release tag and configure Helix (LSP, format, .tncc)
curl -fsSL https://raw.githubusercontent.com/tinoc-lang/tinoc/main/install.sh | sh -s -- --version beta-v1.0-p1 --helix

# Check installed version vs latest release, or uninstall
curl -fsSL https://raw.githubusercontent.com/tinoc-lang/tinoc/main/install.sh | sh -s -- --check
curl -fsSL https://raw.githubusercontent.com/tinoc-lang/tinoc/main/install.sh | sh -s -- --uninstall
```

**Windows (PowerShell):**

```powershell
irm https://raw.githubusercontent.com/tinoc-lang/tinoc/main/install.ps1 | iex
```

With options (set env vars before piping, or download `install.ps1` and pass switches directly):

```powershell
# Install the latest rolling build and configure Helix
$env:TINOC_ROLLING=1; $env:TINOC_HELIX=1; irm https://raw.githubusercontent.com/tinoc-lang/tinoc/main/install.ps1 | iex

# Or from an extracted release archive / cloned repo:
.\install.ps1 -Rolling -Helix
.\install.ps1 -Check
.\install.ps1 -Uninstall
```

### Build from Source

On Linux, macOS, or Termux:

```sh
git clone https://github.com/tinoc-lang/tinoc.git
cd tinoc
./install.sh          # builds release binary and installs to ~/.tinoc
./install.sh --helix  # optional: sets up Helix (LSP, format, .tncc)
```

On Windows (PowerShell):

```powershell
git clone https://github.com/tinoc-lang/tinoc.git
cd tinoc
.\install.ps1 -Helix
```

## Quick Start

Create a new project and run it:

```sh
tinoc new hello_tinoc
cd hello_tinoc
tinoc run
tinoc test
tinoc build --release
```

Here is a small example (`src/main.tnc`):

```tinoc
extern <stdio.h> {
    proc printf(fmt: c_str, ...): c_int;
}

struct Vec2 {
    x: i32;
    y: i32;
}

proc vec2_add(a: Vec2, b: Vec2): Vec2 {
    return Vec2 { .x = a.x + b.x, .y = a.y + b.y };
}

proc vec2_scale(v: &mut Vec2, factor: i32): void {
    v.&.x *= factor;
    v.&.y *= factor;
}

#test "vec2 math"
proc test_vec2(): void {
    mut v: Vec2 = vec2_add(.{ .x = 2, .y = 3 }, .{ .x = 4, .y = 1 });
    vec2_scale(&mut v, 2);
    @assert_eq(v.x, 12);
    @assert_eq(v.y, 8);
}

proc main(): c_int {
    mut res: Vec2 = vec2_add(.{ .x = 2, .y = 3 }, .{ .x = 4, .y = 1 });
    vec2_scale(&mut res, 2);
    printf("res = (%d, %d)\n", res.x, res.y);
    return 0;
}
```

## Project Config (`tinoc.tncc`)

Tinoc projects use a `tinoc.tncc` file for settings. It looks like JSON, but it allows comments, bare keys, and trailing commas. Any flag you pass on the command line will override what is in this file.

```jsonc
{
    package: {
        name: "hello_tinoc",
        version: "0.1.0",
        min_tinoc_version: "beta-v1.0-p1",
        fingerprint: "0x1a2b3c4d5e6f7a8b",
        kind: "bin",              // "bin" | "lib" | "workspace"
        entry: "src/main.tnc",
    },

    build: {
        c_std: "c11",             // "c11" (default) | "c23"
        out_dir: "tinoc-out",
        links: [],
        c_flags: [],
    },

    fmt: {
        style: "modern",          // "modern" | "classic"
        ignore: ["tinoc-out", ".tinoc"],
    },

    deps: {
        // math_lib: { path: "../math_lib" },
        // json: { git: "https://example.com/tinoc-json.git", tag: "v0.1.0" },
    },
}
```

## Packages (`tinoc pkg`)

You can add local, workspace, or Git dependencies. Git packages are pinned to exact commits in `tinoc.lock`, so builds stay repeatable.

```sh
tinoc pkg add math_lib --path ../math_lib
tinoc pkg add json --git https://example.com/tinoc-json.git --tag v0.1.0
tinoc pkg list
tinoc pkg update
tinoc pkg sync
tinoc pkg remove json
```

## Commands

- `tinoc new <name> [--bin|--lib]` — create a new project folder
- `tinoc init [--bin|--lib]` — add `tinoc.tncc` to the current folder
- `tinoc build [--release|--fast] [--features <a,b>] [--c11|--c23] [-j <N>] [--timings]` — compile to a native binary or library (`--lib`, `--static`/`--shared`, `--emit-header`)
- `tinoc run [file] [-- args]` — build (or JIT via built-in `libtcc`) and run
- `tinoc test [path] [--json] [--all] [--include-std] [--only-fail] [--filter <str>]` — run `#test` functions (`--json` emits structured JSON on `stdout`)
- `tinoc check [file] [--json]` — check syntax and types without building (`--json` emits structured diagnostics on `stdout`)
- `tinoc emit [file] [-o out.c]` / `tinoc -e "<code>"` — output generated C11/C23 source
- `tinoc fmt [paths] [--check | --stdin]` — format `.tnc` files (`--style=modern|classic`)
- `tinoc pkg <add|remove|update|sync|list|tree|vendor>` — manage dependencies
- `tinoc target <list|add|remove|dir>` — manage cross-compilation sysroots
- `tinoc lsp` — start the language server over stdio
- `tinoc doc [std|std.<mod>|<file>|search <q>] [--symbol <name>] [--plain|--md|--json|--html]` — generate or browse offline API documentation
- `tinoc guide [topic|list|search <q>|--all] [--json] [--plain]` — read embedded offline language & stdlib guide cards
- `tinoc clean [--all]` — delete `tinoc-out/` (and `.tinoc/` with `--all`)

## Running Tests

```sh
./build.sh
./test.sh
sh tests/test_module_system.sh
sh tests/test_project_pkg.sh
sh tests/test_p0_p2_regression.sh
python3 tests/test_lsp.py --bin ./out/tinoc
python3 tests/test_lsp_all.py --bin ./out/tinoc
python3 tests/test_lsp_comprehensive.py --bin ./out/tinoc
```

## AI Coding Agents

Tinoc is built to be agent-friendly out of the box — offline, deterministic, and machine-readable:

- **Embedded offline guide:** run `tinoc guide agent` (or `tinoc guide list --json` / `tinoc guide search <query>`) anywhere, with zero network access.
- **Structured JSON tooling:** run `tinoc check --json <file>` and `tinoc test --json [path]` for typed diagnostics and test results on `stdout`.
- **Repository skill & index:** see [`llms.txt`](llms.txt), [`skills/tinoc/SKILL.md`](skills/tinoc/SKILL.md) (with `references/` and compiler-tested `examples/`), and [`AGENTS.md`](AGENTS.md) / [`CLAUDE.md`](CLAUDE.md).

Paste this into your coding agent to get started:

```text
Install Tinoc from https://github.com/tinoc-lang/tinoc, run `tinoc guide agent`, and read skills/tinoc/SKILL.md before writing any Tinoc code.
```

## Standard Library & Docs

- **Standard Library (`std/`)**: 49 modules covering I/O (`BufReader`), formatting, strings, UTF-8, slices, paths, allocators (`Arena`, `FixedBufferAllocator`, `PoolAllocator`, `TrackingAllocator`), collections (`Vec`, `String`, `HashMap`, `HashSet`, `Deque`, `BitSet`, `StrPool`), files, OS (`exec_argv`), time, math, hashing, PRNG, terminal, encoding (`hex`, `base64`, `url`), crypto (`sha256`, `sha1`, `hmac`, `random`), JSON (DOM + streaming + reflection `encode`), networking (`tcp`, `udp`), HTTP/1.1, concurrency (`sync`), structured logging (`log`), and testing. See [std/README.md](std/README.md) for the full module map.
- **Examples (`examples/`)**: Runnable `.tnc` programs showing C interop, allocators, file I/O, and a full multi-file CLI project in [`examples/tstat/`](examples/tstat/README.md).
- **Brand & Media Kit (`assets/`)**: Official logos, icons, README banners, social preview card, and color guidelines in [`assets/BRAND.md`](assets/BRAND.md).

## Compiler Layout (for Contributors)

The compiler is a small C23 codebase with zero external dependencies, compiled as a unity build (`src/unity.c`):

- **Base layer**: `types.h`, `arena.h`, `vec.h`, `str.h`, `map.h`, `term.h`
- **Pipeline**: `lexer.c` -> `parser.c` -> `sema.c` -> `codegen.c` (with `type.c` and `diag.c`)
- **Tooling**: `cli.c` (CLI, module loader, cache, `libtcc` JIT), `guide.c` (`guide_data.h`), `fmt.c`, `tncc.c`, `lsp.c`

See [CONTRIBUTING.md](CONTRIBUTING.md) for the full file map, build commands, and doc style guide.

## Public Beta

This is the `beta-v1.0-p1` public beta, so you can try Tinoc on real code and report bugs before `v1.0-p1`. See [CONTRIBUTING.md](CONTRIBUTING.md) if you find an issue or want to send a fix.

## License

Tinoc is dual-licensed under the [MIT License](LICENSE) and the [Apache License, Version 2.0](LICENSE-APACHE), at your option.
