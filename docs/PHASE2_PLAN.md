# Tinoc Phase 2 Plan — Complete AI-Ready & Developer Toolchain

> **Target release:** `v1.0-p1` (final `p1` C23 compiler milestone before freezing `p1` and starting `p2` self-hosting)
> **Prerequisite:** Phase 1 shipped (`tinoc guide`, `tinoc check --json`, `tinoc test --json`, `llms.txt`, `AGENTS.md`, `CLAUDE.md`, `skills/tinoc/`), CLI theme polish complete, and all 5 cross-platform CI jobs green.

---

## 1. Goal & Design Principles

Phase 1 made Tinoc discoverable and machine-checkable. **Phase 2** makes every core workflow—building, formatting, inspecting packages/targets, reading stdlib & project APIs, and fixing compiler errors—100% offline, deterministic, and scriptable for both humans and AI coding agents.

### Non-Negotiable Constraints
- **Zero external dependencies:** Pure C23 in `src/`, unity-built via `src/unity.c`, zero `clang-21` warnings under `-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion -Wundef -Wdouble-promotion -Wformat=2`.
- **Consistent CLI theme & UX:** Every new command supports `help`, `-h`, `--help`, `tinoc help <cmd>`, `--plain` (no ANSI), and `--json` (machine-readable stdout with zero stray banner text).
- **Stable JSON envelope (`schema_version: 1`):** Every `--json` command emits a single valid JSON object on `stdout` with `schema_version`, `command`, `ok`, and command-specific payload, and returns exit code `0` on success / `1` on failure.
- **Cross-platform & Termux-safe:** Linux x86_64/aarch64 (Clang & GCC), macOS aarch64/x86_64 (Apple Clang), Windows (GCC/MinGW), and Android Termux. All shell tests strictly POSIX `sh`.

---

## 2. Milestones

Phase 2 is split into **4 independently shippable milestones** so each can be built, tested, and pushed cleanly without giant risky diffs.

### Milestone 1 — `--json` Parity Across Core CLI Commands
Right now `--json` exists on `check`, `test`, and `guide`. M1 brings the rest of the everyday CLI to parity.

| Command | JSON Output Fields | Exit Codes |
|---|---|---|
| `tinoc build [file] --json` | `schema_version`, `command`, `ok`, `input`, `output`, `artifact_kind`, `profile`, `target`, `cc`, `c_std`, `cached`, `duration_ms`, `diagnostics[]` | `0` built, `1` error |
| `tinoc fmt --check [paths...] --json` | `schema_version`, `command`, `ok`, `style`, `checked`, `unformatted_count`, `unformatted[]`, `diagnostics[]` | `0` clean, `1` unformatted/error |
| `tinoc pkg list --json` | `schema_version`, `command`, `ok`, `package`, `version`, `dependencies[]` (`name`, `source`, `version`, `rev`, `path`) | `0` ok, `1` error |
| `tinoc pkg tree --json` | `schema_version`, `command`, `ok`, `root`, `nodes[]` (recursive dependency graph) | `0` ok, `1` error |
| `tinoc target list --json` | `schema_version`, `command`, `ok`, `host`, `sysroot_dir`, `targets[]` (`triple`, `installed`, `builtin`) | `0` ok, `1` error |

**Files touched:** `src/diag.h`, `src/diag.c` (reuse `diag_write_json_str` & `diag_print_json_items`), `src/cli.h`, `src/cli.c`, `test.sh`.

---

### Milestone 2 — Offline API Documentation (`tinoc doc`)
The parser (`src/parser.h`) **already captures** `//!` module doc comments and `///` doc comments on `proc`, `struct`, `FieldDecl`, `enum`, `VariantDecl`, `type` aliases, and top-level globals. M2 exposes them directly from the compiler binary—zero external doc generator needed.

#### CLI Surface
```sh
tinoc doc std                    # list all stdlib modules with 1-line summaries
tinoc doc std.mem                # render module overview + public API signatures
tinoc doc std.mem --symbol Arena # focused card for Arena + its procs & fields
tinoc doc src/main.tnc           # document a single file
tinoc doc .                      # document all modules in current project
tinoc doc search "HashMap"       # search symbol names & doc text across std + project
```

#### Flags
- `--symbol <name>` — drill into a single struct, enum, or proc
- `--private` — include non-`pub` declarations (default: `pub` only)
- `--json` — machine-readable module/symbol tree (`modules[]`, `symbols[]` with `kind`, `name`, `signature`, `doc`, `path`, `line`, `fields[]`, `variants[]`, `procs[]`)
- `--md` — clean Markdown output (ready to pipe into files or `docs/`)
- `--plain` — plain terminal text with zero ANSI escapes
- `help` / `-h` / `--help` — themed subcommand help matching `tinoc guide`

**Files touched:** `src/doc.h` (new), `src/doc.c` (new), `src/unity.c`, `src/cli.h`, `src/cli.c`, `test.sh`.

---

### Milestone 3 — Stable Diagnostic Codes, Structured Edits & `tinoc explain`
`Diag` and `DiagCapture` in `src/diag.h` already have `code`, `fix_line`, and `fix_text` fields, and `diag_print_json_items()` already emits them. M3 turns them into a complete, reliable error-code system.

#### Scope
1. **Assign stable codes** to the highest-frequency compiler diagnostics:
   - `E0001`–`E0015`: Syntax & common habit traps (`fn` vs `proc`, `&&` vs `and`, `mut x: T` param, `:` vs `=` in struct literal, etc.)
   - `E0101`–`E0120`: Type & cast errors (mixed-sign arithmetic, invalid `@cast`, missing deref `.&` / `.*`, const-to-mut pointer strip)
   - `E0201`–`E0215`: UMMM memory-safety & borrow errors (returning local ref/slice, escaping pointer, mutating `let` binding)
   - `E0301`–`E0310`: Error-union & `defer`/`errdefer` errors (unhandled error union, `try` in non-error proc, `return` inside `defer`)
   - `W0001`–`W0005`: Warnings (unused import/variable, unreachable branch)
2. **Offline `tinoc explain <CODE>`** (with `--json` and `--plain`):
   - Prints a concise card: title, why it happens, minimal failing snippet, minimal fixed snippet, and related `tinoc guide` topic.
3. **Machine-applicable `edits[]` in `--json` diagnostics:**
   - When a diagnostic has `fix_text`, also emit `edits: [{ path, start_line, start_col, end_line, end_col, new_text }]` so agents and editors can apply fixes programmatically without parsing human prose.

**Files touched:** `src/diag.h`, `src/diag.c`, `src/parser.c`, `src/sema.c`, `src/cli.h`, `src/cli.c`, `test.sh`.

---

### Milestone 4 — One-Shot Introspection (`tinoc inspect --json`) & Docs Sync
1. **`tinoc inspect`:** Fast single-shot CLI queries without starting a JSON-RPC LSP session:
   - `tinoc inspect <file> --symbols --json` — resolved symbol list with exact inferred types, visibility, and spans.
   - `tinoc inspect <file>:<line>:<col> --json` — resolved type, symbol kind, definition path/line, and doc comment at cursor.
2. **Docs & Agent Assets Sync:**
   - Update `docs/guide/` (and regenerate `src/guide_data.h`), `llms.txt`, `AGENTS.md`, `CLAUDE.md`, `README.md`, and `skills/tinoc/` so every new Phase 2 command (`doc`, `explain`, `inspect`, new `--json` flags) is documented and verified by `test.sh`.
3. **Release Readiness Gate for `v1.0-p1`:**
   - All 7 test suites green + new Phase 2 tests in `test.sh`.
   - Zero `clang-21` warnings, clean `tinoc fmt --check` across `std/` and `skills/tinoc/examples/`.
   - All GitHub Actions CI & Release workflows passing across Linux, macOS, Windows, riscv64, and Android Termux.

---

## 3. Recommended Execution Order

1. **M2 (`tinoc doc`)** — Highest immediate value for both human users and AI agents; builds directly on `src/parser.h`'s existing `//!` / `///` AST fields.
2. **M1 (`--json` parity for `build`, `fmt`, `pkg`, `target`)** — Fast, low-risk, completes the structured CLI contract.
3. **M3 (Error codes + `tinoc explain` + `edits[]`)** — Makes compiler errors self-documenting and auto-fixable.
4. **M4 (`tinoc inspect` + docs sync + `v1.0-p1` freeze)** — Wraps up `p1` cleanly.

---

## 4. Bridge to `p2` (Self-Hosting)

Once Phase 2 lands and `v1.0-p1` is tagged:
- Every stdlib module (`std.mem`, `std.fs`, `std.collections.*`, `std.string`, etc.) is queryable offline via `tinoc doc --json`.
- Every build/check/test/fmt loop is 100% machine-readable via `--json`.
- That gives you (and any AI coding agent) a rock-solid foundation to start **`p2`**—writing the self-hosted Tinoc compiler in Tinoc itself (`stage0` compiled by `p1` → `stage1` compiled by `p2`).
