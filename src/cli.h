#pragma once

#include "fmt.h"
#include "types.h"

typedef enum
{
    CMD_EMIT = 0, // tinoc emit [file.tnc] [-o out.c] | tinoc <file.tnc> | -e
    CMD_CHECK,    // tinoc check [file.tnc]
    CMD_BUILD,    // tinoc build [file.tnc] [-o out]
    CMD_RUN,      // tinoc run [file.tnc] [-- args...]
    CMD_TEST,     // tinoc test [file_or_dir] [--filter <name>] [--all]
    CMD_FMT,      // tinoc fmt [paths...] [--style=modern|classic] [--check]
                  // [--stdin]
    CMD_LSP,      // tinoc lsp [--style=modern|classic] [-std=<path>]
    CMD_CLEAN,    // tinoc clean
    CMD_HELP,     // tinoc help | --help | -h
    CMD_VERSION,  // tinoc version | --version | -V
} CliCmd;

typedef enum
{
    PROF_DEBUG = 0, // -O0 -g
    PROF_RELEASE,   // -O2 -DNDEBUG
    PROF_FAST,      // -O3 -DNDEBUG
} BuildProfile;

typedef struct
{
    CliCmd       cmd;
    BuildProfile profile;
    const char  *input_path; // Source file path (auto-detected if omitted)
    const char  *eval_code;  // Inline code from `-e <code>`
    const char  *out_path;   // Explicit `-o <path>` (nullptr = default)
    const char *std_path; // Standard library root (`-std=<path>` or $TINOC_STD)
    const char *workspace_root; // Optional LSP workspace root for imports
    const char *cc;        // C23 compiler override (`--cc`, $CC, or "clang")
    bool        keep_c;    // Keep generated `.c` next to output binary
    bool        no_cache;  // Bypass `.tinoc/` incremental cache
    bool        verbose;   // Print exact backend command & stage timings
    bool        quiet;     // Suppress non-error status output
    FmtStyle    fmt_style; // FMT_MODERN (default) or FMT_CLASSIC
    bool        fmt_check; // Exit non-zero if any file needs formatting
    bool        fmt_stdin; // Read from stdin, write formatted source to stdout
    const char *test_filter; // Optional substring filter for `tinoc test`
    bool        test_all;    // Include `#test` procs from imported modules
    const char *fmt_paths[256];
    usize       fmt_path_count;
    int         run_argc; // Arguments after `--` for `tinoc run`
    char      **run_argv;
} BuildPlan;

typedef const char *(*TinocReadOverlayFn)(const char *path, void *userdata);

// Registers an optional in-memory source override for imported modules (LSP).
void tinoc_set_read_overlay(TinocReadOverlayFn fn, void *userdata);

// Enables/disables and manages the persistent module lex & path cache (LSP).
void tinoc_module_cache_enable(bool enabled);
void tinoc_module_cache_invalidate(const char *path);
void tinoc_module_cache_clear(void);

// Resolves the configured standard library root directory, or nullptr if unset.
const char *tinoc_resolve_std_path(Arena *arena, const BuildPlan *plan);

// Runs the full frontend (lex + parse + multi-file sema) on an in-memory
// buffer.
void tinoc_check_buffer(
    Arena      *arena,
    BuildPlan  *plan,
    const char *path,
    const char *source
);

// Entry point for the Tinoc CLI driver and zero-config build system.
int tinoc_cli_main(int argc, char **argv);
