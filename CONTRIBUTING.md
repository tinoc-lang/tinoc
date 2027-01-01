# Contributing to Tinoc

Thanks for testing the `beta-v1.0-p1` public beta. Bug reports, edge cases, and small fixes are all very welcome because real code on real machines is the fastest way to make `v1.0-p1` stable.

## Compiler Architecture & File Map

Tinoc compiles as a single unity build (`src/unity.c`) using `build.c`. Every file in `src/` has a short header comment explaining its job:

- **Base layer (`src/`)**:
  - `types.h` — C23 primitive type aliases (`u8..u64`, `i8..i64`, `f32`, `f64`, `Str`), limits, and `TINOC_VERSION`.
  - `arena.h` — Bump-pointer arena allocator for AST, types, and strings.
  - `vec.h`, `str.h`, `map.h` — Arena-backed dynamic arrays, string builders/interning, and hash maps.
  - `term.h` — ANSI terminal color helpers and `NO_COLOR` checks.
- **Compiler pipeline (`src/`)**:
  - `lexer.h` / `lexer.c` — Turns `.tnc` source text into tokens and attaches `///` and `//!` doc comments.
  - `parser.h` / `parser.c` — Recursive-descent parser building the AST (`Node`, `Proc`, `Module`, `Program`).
  - `type.h` / `type.c` — Type representation, primitive singletons, and C ABI size/alignment layout.
  - `sema.h` / `sema.c` — Name/module resolution, type checking, generics, comptime `when`/`where`, and LSP symbol indexing.
  - `codegen.h` / `codegen.c` — Dead-code liveness marking and C11/C23 code emission (`defer`, `errdefer`, error unions, `#test` runner).
  - `diag.h` / `diag.c` — Structured error/warning rendering with source spans, notes, and typo suggestions.
- **Tooling & CLI (`src/`)**:
  - `cli.h` / `cli.c` — All `tinoc` subcommands, module loading, incremental caching, and C backend / builtin `libtcc` JIT execution.
  - `tncc.h` / `tncc.c` — `tinoc.tncc` manifest and `tinoc.lock` parsing and schema validation.
  - `fmt.h` / `fmt.c` — Source formatter (`modern` and `classic` styles).
  - `lsp.h` / `lsp.c` — Language Server Protocol (LSP) server over stdio.
  - `guide.h` / `guide.c` / `guide_data.h` — Offline `tinoc guide` CLI (generated from `docs/guide/` via `scripts/gen_guide.py`).
  - `main.c`, `unity.c` — Entry point and unity build file.
- **Standard library (`std/`)**: Written in Tinoc with built-in `#test` suites. See [std/README.md](std/README.md) for layer rules and guidelines.

## Comment & Documentation Style

- Keep comments short, direct, and in plain English.
- Use single-line section headers: `// === Section ===` for major sections and `// --- Section ---` for subsections (avoid multi-line ASCII banner boxes).
- Put a short file header comment at the top of every C/header file, and use `//!` (module doc) and `///` (public declaration doc) in `.tnc` files.

## Reporting a Bug

If you hit a compiler crash, a wrong error message, or bad C output, please open an issue with:

- Your OS and architecture (for example, Linux x86_64, macOS arm64, Termux aarch64, or Windows x86_64).
- The output of `tinoc --version` and your C compiler version (`clang --version` or `gcc --version`).
- A small `.tnc` file that reproduces the problem.
- The exact command you ran and the full error output.

## Building and Testing Locally

Tinoc compiles with a C23 compiler (`clang` 19+ or `gcc` 14+) and has no external dependencies.

```sh
./build.sh
./test.sh
sh tests/test_module_system.sh
sh tests/test_project_pkg.sh
sh tests/test_p0_p2_regression.sh
python3 tests/test_lsp.py --bin ./out/tinoc
python3 tests/test_lsp_all.py --bin ./out/tinoc
python3 tests/test_lsp_comprehensive.py --bin ./out/tinoc
python3 scripts/gen_guide.py --check
```

## Before Sending a Pull Request

- Format C code with `./build.sh fmt`.
- Format any `.tnc` files you changed with `./out/tinoc fmt`.
- Make sure `./build.sh` and `./build.sh release` compile with zero warnings.
- Add a test case for every bug fix or new feature so it stays fixed.
- Keep pull requests small and focused on one change, because smaller diffs are much easier to review and merge.

## CI and Releases

We use three GitHub Actions workflows in `.github/workflows/`:

- `ci.yml` (`CI - Main Platforms`) — runs on pushes and pull requests to `main`. It builds and tests Tinoc on Linux (x86_64 and aarch64), macOS (aarch64), and Windows (x86_64 MSYS2).
- `ci-extended.yml` (`CI - Extra Platforms`) — runs on `main`, release tags, and every Monday. It checks FreeBSD, OpenBSD, Linux riscv64 (with QEMU), and Android Termux aarch64.
- `release.yml` (`Release`) — runs on pushes to `main` (updates the `rolling` prerelease) and on `v*` / `beta-v*` tags (creates a full release with archives and `SHA256SUMS.txt`).
