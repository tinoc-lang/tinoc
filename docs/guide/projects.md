# Projects, Packages, Formatter & LSP

## Project Manifest (`tinoc.tncc`)
JSON with comments, bare keys, and trailing commas. Top-level keys:
`package`, `lib`, `bins`, `examples`, `build`, `profiles`, `features`, `target`, `fmt`, `test`, `deps`, `workspace`.
```jsonc
{
    package: { name: "app", version: "0.1.0", kind: "bin", entry: "src/main.tnc" },
    build:   { c_std: "c11", out_dir: "tinoc-out", links: [], c_flags: [] },
    features: { default: [], extra: [] },
    fmt:     { style: "modern", ignore: ["tinoc-out", ".tinoc"] },
    deps:    { util: { path: "../util" } },
}
```

## Key CLI Commands
- `tinoc new <name> [--bin|--lib]` / `tinoc init [--bin|--lib] [--force]`
- `tinoc build [--debug|--release|--fast|--profile <p>] [--features a,b] [--c11|--c23] [--static|--shared] [--emit-header] [-j N] [--timings]`
- `tinoc run [file] [-- args...]` / `tinoc check [file] [--json]` / `tinoc emit [file] [-o out.c]` / `tinoc -e "<code>"`
- `tinoc test [path] [--all] [--include-std] [--only-fail] [--filter s] [--json]`
- `tinoc clean [--all]` (removes `tinoc-out/`, and `.tinoc/` with `--all`)
- `tinoc guide [topic|list|search <q>|--all] [--json] [--plain]`

## Packages (`tinoc pkg`) & Workspaces
```sh
tinoc pkg add util --path ../util
tinoc pkg add json --git https://example.com/repo.git --tag v0.1.0
tinoc pkg list        # list dependencies
tinoc pkg update      # refresh git pins in tinoc.lock
tinoc pkg sync        # fetch pinned commits (--offline uses cache)
tinoc pkg tree        # print dependency tree
tinoc pkg vendor      # vendor deps locally
tinoc pkg remove util
```
- Workspaces use `package: { kind: "workspace" }` + `workspace: { members: ["a", "b"] }` and `-p <member>`.

## Formatter (`tinoc fmt`) & Language Server (`tinoc lsp`)
- `tinoc fmt [paths] [--check] [--stdin] [--style modern|classic]` — aborts if syntax errors exist.
- `tinoc lsp` — full incremental LSP (hover, goto def/typeDef, refs, rename, completion, signature help, inlay hints, code actions, semantic tokens, folding, call/type hierarchy, formatting).
