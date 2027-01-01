// doc.h — Offline API documentation generator (`tinoc doc`) supporting
// terminal, JSON (`--json`), Markdown (`--md`), and self-contained HTML
// (`--html`) output directly from parsed Tinoc AST doc comments.

#pragma once

#include "types.h"

typedef struct
{
    const char *target;          // "std", "std.mem", ".", "src/main.tnc", or nullptr
    const char *symbol;          // Optional `--symbol <name>` filter
    const char *search_query;    // Optional `tinoc doc search <query>`
    const char *std_dir;         // Resolved standard library root (may be nullptr)
    const char *out_path;        // Optional `-o <path>` (used by --html / --md / --json)
    bool        include_private; // `--private` (default: pub only)
    bool        json;            // `--json`
    bool        md;              // `--md`
    bool        html;            // `--html`
    const char *const *excludes; // `--exclude <pattern>` (repeatable)
    usize       exclude_count;
    bool        plain;           // `--plain` (no ANSI color)
    bool        check;           // `--check` (missing-docs lint; exits 1 if undocumented)
    bool        open_browser;    // `--open` (open generated HTML in default browser)
    bool        no_readme;       // `--no-readme` (skip README.md fallback)
} DocOptions;

// Prints themed (or plain) subcommand help for `tinoc doc`.
void doc_print_help(bool plain);

// Executes `tinoc doc` with the given options. Returns 0 on success, 1 on error.
int doc_run(const DocOptions *opts);
