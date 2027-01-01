# Tinoc Tooling, Manifest, LSP, Formatter & Tree-sitter Reference

Source-verified against `src/cli.c`, `src/tncc.c`, `src/lsp.c`, `src/fmt.c`, `install.sh`, `install.ps1`, and `tinoc-lang/tree-sitter-tinoc`.

---

## 1. CLI Subcommands (All 18)

There is **no standalone `-l`** CLI flag (use `build.links` in `tinoc.tncc`).

| Command | Purpose & Key Flags |
|---|---|
| `tinoc new <name> [--bin\|--lib]` | Create a new project folder with `tinoc.tncc` and `src/` |
| `tinoc init [--bin\|--lib]` | Initialize `tinoc.tncc` in the current folder |
| `tinoc build [file] [flags]` | Compile to native binary or lib (`--debug`, `--release`, `--fast`, `--profile <p>`, `--bin <name>`, `--example <name>`, `--lib`, `--static`/`--shared`, `--emit-header[=<path>]`, `--c11`/`--c23`, `--cc <cc>`, `--target <triple>`, `--sysroot <dir>`, `--features <a,b>`, `--no-default-features`, `--all-features`, `-j`/`--jobs <N>`, `--timings`, `--no-build-script`, `--keep-c`, `--no-cache`, `--offline`, `--json`, `-o <path>`) |
| `tinoc run [file] [flags] [-- args]` | Build (or JIT via built-in `libtcc`) and execute |
| `tinoc test [path] [flags]` | Run `#test` procs (`--json`, `--all`, `--include-std`, `--only-fail`, `--filter <str>`, `--no-build-script`) |
| `tinoc check [file] [--json]` | Parse + typecheck only (fast, no C compilation; `--json` emits structured diagnostics on `stdout`) |
| `tinoc emit [file] [-o out.c]` | Emit generated C11/C23 source (or `tinoc -e "<code>"` for inline snippets) |
| `tinoc fmt [paths...] [flags]` | Format `.tnc` files (`--style=modern\|classic`, `--modern`, `--classic`, `--check`, `--stdin`, `--json`, `-q`, `-v`) |
| `tinoc lsp [flags]` | Start Tinoc Language Server over stdio (`--style=modern\|classic`, `-std=<path>`) |
| `tinoc pkg <subcmd>` | Dependency management: `list\|ls [--json]`, `add <name> (--path <dir> \| --git <url> [--tag\|--branch\|--rev <r>])`, `remove\|rm <name>`, `update\|up`, `sync`, `tree [--json]`, `vendor` |
| `tinoc target <subcmd>` | Cross-compile sysroots: `list\|ls [--json]`, `add\|install <triple>`, `remove\|rm <triple>`, `dir` |
| `tinoc guide [topic]` | Embedded offline guide (`list\|ls`, `search\|find <q>`, `--all`, `--json`, `--plain`) |
| `tinoc doc [target]` | Offline API docs (`std`, `std.<mod>`, `<file>`, `.`, `search <q>`, `--symbol <name>`, `--private`, `--json`, `--md`, `--html`, `-o <path>`, `--plain`) |
| `tinoc explain [CODE]` | Offline diagnostic code reference (`list`, `<CODE>`, `--json`, `--plain`) |
| `tinoc inspect <target>` | One-shot semantic inspection (`<file> --symbols`, `<file>:<line>:<col>`, `--json`, `--plain`) |
| `tinoc clean [--all]` | Delete `tinoc-out/` (`--all` also deletes `.tinoc/`) |
| `tinoc help` | Print CLI help |
| `tinoc version` / `--version` | Print compiler version (`tinoc beta-v1.0-p1`) |

### Compiler Environment Variables (`src/cli.c`)
- `TINOC_STD`: Override path to `std/` directory.
- `TINOC_CC` / `CC`: Override external C compiler (resolution order: `--cc`/`build.cc` → `TINOC_CC` → built-in `libtcc` when eligible → `CC` → `clang`).
- `TINOC_TCC_DIR`: Override TinyCC runtime lib/include directory.
- `TINOC_SYSROOT_DIR`: Override cross-compilation sysroot directory (default `~/.tinoc/sysroots`).
- `TINOC_FONTS`: Override offline doc font directory (default `~/.tinoc/fonts`, bundled in release archives).
- `PKG_CONFIG`, `AR`, `PREFIX`, `XDG_DATA_HOME`.

---

## 2. `tinoc.tncc` Manifest Schema (All 12 Sections)

JSONC/JSON5-style config (comments, bare keys, trailing commas). Unknown keys are rejected with typo suggestions.

```jsonc
{
    package: {
        name: "my_app",
        version: "0.1.0",
        min_tinoc_version: "beta-v1.0-p1",
        fingerprint: "0x1a2b3c4d5e6f7a8b",
        kind: "bin",              // "bin" | "lib" | "workspace"
        entry: "src/main.tnc",
    },

    lib: { entry: "src/lib.tnc" },
    bins: [ { name: "cli", entry: "src/main.tnc" } ],
    examples: [ { name: "demo", entry: "examples/demo.tnc" } ],

    build: {
        c_std: "c11",             // "c11" (default) | "c23"
        out_dir: "tinoc-out",
        cc: "clang",              // optional
        links: ["sqlite3"],       // -lsqlite3
        c_flags: ["-L/usr/local/lib", "-DUSE_FAST=1"],
        c_sources: ["csrc/glue.c"],
        c_includes: ["csrc/include"],  // NOTE: c_includes, NOT include_dirs; no lib_dirs key
        pkg_config: ["libcurl"],
        std_path: "",             // optional
        script: "build.tnc",      // default build.tnc
    },

    profiles: {
        release: { opt: "3", debug_info: false, lto: "thin", strip: true, c_flags: [] },
        fast: { inherits: "release", opt: "fast" },
    },

    features: {
        default: ["logging"],
        logging: [],
        metrics: ["logging"],
    },

    target: {
        "x86_64-linux-musl": {
            sysroot: "",
            links: [],
            c_flags: ["-static"],
            c_sources: [],
            c_includes: [],
            pkg_config: [],
        },
    },

    fmt: {
        style: "modern",          // "modern" | "classic"
        ignore: ["tinoc-out", ".tinoc", "generated"], // exact directory basenames
    },

    test: { dir: "tests" },

    deps: {
        local_lib: { path: "../local_lib" },
        ws_lib: { workspace: true },
        net_pkg: { git: "https://example.com/pkg.git", tag: "v0.1.0" }, // or branch / rev
    },

    workspace: {
        members: ["crates/core", "crates/cli"],
    },
}
```

---

## 3. `build.tnc` JIT Build Scripts

If `build.tnc` (or `build.script`) exists, Tinoc compiles and executes it automatically on `build`, `run`, and `test` (skip with `--no-build-script`).

- **7 Environment Variables passed to `build.tnc`**: `TINOC_MANIFEST_DIR`, `TINOC_OUT_DIR`, `TINOC_PROFILE`, `TINOC_TARGET_OS`, `TINOC_TARGET_ARCH`, `TINOC_TARGET_TRIPLE`, `TINOC_FEATURES`.
- **9 Stdout Directives parsed by Tinoc**:
  - `tinoc:link-lib=<name>`
  - `tinoc:link-search=<dir>`
  - `tinoc:c-flag=<flag>`
  - `tinoc:c-include=<dir>`
  - `tinoc:c-source=<file>`
  - `tinoc:feature=<name>`
  - `tinoc:pkg-config=<pkg>`
  - `tinoc:warning=<msg>`
  - `tinoc:error=<msg>` (aborts build)

---

## 4. Cross-Compilation (`tinoc target`)

Manages Alpine `musl-dev` and `wasi-libc` sysroots under `~/.tinoc/sysroots`:

```sh
tinoc target list
tinoc target add x86_64-linux-musl      # or aarch64-linux-musl, riscv64-linux-musl,
                                        # arm-linux-musleabihf, wasm32-wasi
tinoc build --release --target x86_64-linux-musl
```

Cross-builds automatically switch from `libtcc` to `--cc` / `clang` with `--target=<triple> --sysroot=<dir>`. On WASI sysroots, `-lpthread`, `-ldl`, and `-lrt` are automatically stripped.

---

## 5. Built-in LSP (`tinoc lsp`) & Formatter (`tinoc fmt`)

### `tinoc lsp`
- **Transport**: JSON-RPC 2.0 over stdin/stdout (`tinoc-lsp` v0.3.5-p1, supervised worker process, UTF-16 positions, incremental `textDocumentSync: 2`, 40 ms debounce).
- **Implemented capabilities**:
  - Push diagnostics (`publishDiagnostics`)
  - Hover, Go to Definition, Go to Type Definition, Document Highlights
  - Completion (triggers `.`, `@`, `#`, `$`) + `completionItem/resolve`
  - References, Rename + `prepareRename`
  - Document Symbols (hierarchical) + Workspace Symbols
  - Signature Help (triggers `(`, `,`), Inlay Hints
  - Code Actions (`quickfix`, `source.organizeImports`)
  - Document Formatting + Range Formatting (honors `tinoc.tncc` `fmt.style`)
  - Folding Ranges, Selection Ranges, Code Lens
  - Call Hierarchy (incoming/outgoing) + Type Hierarchy (supertypes/subtypes)
  - Semantic Tokens (`full`, `full/delta`, `range`)
  - Workspace Folders + `willRenameFiles` (`**/*.tnc`)

### `tinoc fmt`
- Styles: `modern` (default, `{` on same line, `} else {`) vs `classic` (Allman, `{` and `else` on new lines).
- Parses source first (refuses to corrupt invalid syntax).
- Normalizes `///`/`//!` doc spacing, trailing spaces, blank lines (max 1), trailing newline, `#tag` line placement, enum variants per line, operator spacing, and `<header.h>` spacing.
- Always skips `.git`, `.tinoc`, `tinoc-out`, `.cache`, `out`, `node_modules`, plus exact basenames listed in `fmt.ignore`.

---

## 6. Tree-sitter (`tinoc-lang/tree-sitter-tinoc`) & Editor Setup

- **Grammars (ABI 15, v0.4.0)**: `tinoc` (`.tnc`, external `src/scanner.c` for nested `/* */` comments) and `tncc` (`.tncc`, `tinoc.lock`). Bindings for C, Node, Rust, Go, Python, Swift.
- **8 Query Files (`queries/`)**: `highlights.scm`, `indents.scm`, `folds.scm`, `injections.scm`, `locals.scm`, `rainbows.scm`, `tags.scm`, `textobjects.scm` (Helix `maf`/`mif`, `mat`/`mit`, `mac`/`mic`, `maa`/`mia`).
- **Install grammar**: `./install.sh [--no-build] [--no-gen] [--no-config] [--test] [--symlink]` (POSIX) or `.\install.ps1` (Windows).

### Editor Wiring

- **Helix** (automated via `install.sh --helix` or `install.ps1 -Helix`):
  ```toml
  [language-server.tinoc-lsp]
  command = "tinoc"
  args = ["lsp"]

  [[language]]
  name = "tinoc"
  scope = "source.tinoc"
  file-types = ["tnc"]
  roots = ["tinoc.tncc", ".tinoc", ".git"]
  comment-tokens = ["//", "///"]
  block-comment-tokens = { start = "/*", end = "*/" }
  indent = { tab-width = 4, unit = "    " }
  formatter = { command = "tinoc", args = ["fmt", "--stdin"] }
  auto-format = true
  language-servers = ["tinoc-lsp"]
  ```
- **Neovim (Lua)**:
  ```lua
  vim.filetype.add({ extension = { tnc = "tinoc", tncc = "json5" } })
  vim.api.nvim_create_autocmd("FileType", {
    pattern = "tinoc",
    callback = function(args)
      vim.lsp.start({
        name = "tinoc-lsp",
        cmd = { "tinoc", "lsp" },
        root_dir = vim.fs.root(args.buf, { "tinoc.tncc", ".tinoc", ".git" }),
      })
    end,
  })
  ```
- **Zed (`settings.json`)**:
  ```json
  {
    "languages": {
      "Tinoc": {
        "language_servers": ["tinoc-lsp"],
        "formatter": { "external": { "command": "tinoc", "arguments": ["fmt", "--stdin"] } }
      }
    }
  }
  ```
- **VS Code**: Point any generic stdio LSP client at `tinoc lsp` for `*.tnc` (roots `tinoc.tncc`, `.tinoc`, `.git`) and format via LSP `textDocument/formatting` or `tinoc fmt --stdin`.

---

## 7. Installing Tinoc (`install.sh` / `install.ps1`)

- **Linux / macOS / Termux**: `curl -fsSL https://raw.githubusercontent.com/tinoc-lang/tinoc/main/install.sh | sh`
  - Flags: `--rolling`, `--version <tag>`, `--helix`, `--prefix <dir>`, `--check`, `--uninstall`, `--no-build`, `--no-path`, `--force`.
- **Windows (PowerShell)**: `irm https://raw.githubusercontent.com/tinoc-lang/tinoc/main/install.ps1 | iex`
  - Env/switches: `-Rolling` (`$env:TINOC_ROLLING=1`), `-Version` (`$env:TINOC_VERSION`), `-Helix` (`$env:TINOC_HELIX=1`), `-Prefix`, `-Check`, `-Uninstall`, `-Force`.
