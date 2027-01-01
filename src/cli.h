// cli.h — CLI command enum (`CliCmd`), `BuildPlan` configuration,
// LSP overlay/cache hooks, and `tinoc_cli_main` entry point.

#pragma once

#include "fmt.h"
#include "tncc.h"
#include "types.h"
#include "vec.h"

typedef enum
{
    CMD_EMIT = 0, // tinoc emit [file.tnc] [-o out.c] | tinoc <file.tnc> | -e
    CMD_CHECK,    // tinoc check [file.tnc]
    CMD_BUILD,    // tinoc build [file.tnc] [-o out]
    CMD_RUN,      // tinoc run [file.tnc] [-- args...]
    CMD_TEST,     // tinoc test [file_or_dir] [--filter <name>] [--all]
                  // [--include-std] [--only-fail] [--json]
    CMD_FMT,      // tinoc fmt [paths...] [--style=modern|classic] [--check]
                  // [--stdin]
    CMD_LSP,      // tinoc lsp [--style=modern|classic] [-std=<path>]
    CMD_INIT,     // tinoc init [--bin|--lib] [--name <name>] [--force]
    CMD_NEW,      // tinoc new <name> [--bin|--lib] [--name <name>] [--force]
    CMD_PKG,      // tinoc pkg <add|remove|update|sync|list|tree|vendor> ...
    CMD_TARGET,   // tinoc target <list|add|remove|dir> [triple]
    CMD_CLEAN,    // tinoc clean [--all]
    CMD_GUIDE,    // tinoc guide [topic|list|search <q>|help|--all] [--json]
                  // [--plain]
    CMD_DOC,      // tinoc doc [std|std.<mod>|<file>|.|search <q>]
                  // [--symbol|--private|--json|--md|--html|--plain]
    CMD_EXPLAIN,  // tinoc explain [CODE|list] [--json] [--plain]
    CMD_INSPECT,  // tinoc inspect <file[:line:col]> [--symbols] [--json]
                  // [--plain]
    CMD_HELP,     // tinoc help | --help | -h
    CMD_VERSION,  // tinoc version | --version | -V
} CliCmd;

typedef enum
{
    PROF_DEBUG = 0, // -O0 -g
    PROF_RELEASE,   // -O2 -DNDEBUG
    PROF_FAST,      // -O3 -DNDEBUG
} BuildProfile;

typedef enum
{
    ARTIFACT_BIN = 0,    // standalone executable
    ARTIFACT_STATIC_LIB, // static archive (lib<name>.a)
    ARTIFACT_SHARED_LIB, // shared library (lib<name>.so / .dylib)
} BuildArtifactKind;

typedef enum
{
    PKG_CMD_NONE = 0,
    PKG_CMD_LIST,
    PKG_CMD_ADD,
    PKG_CMD_REMOVE,
    PKG_CMD_UPDATE,
    PKG_CMD_SYNC,
    PKG_CMD_TREE,
    PKG_CMD_VENDOR,
} PkgSubcmd;

typedef enum
{
    TARGET_CMD_NONE = 0,
    TARGET_CMD_LIST,
    TARGET_CMD_ADD,
    TARGET_CMD_REMOVE,
    TARGET_CMD_DIR,
} TargetSubcmd;

typedef struct
{
    const char        *custom_profile_name; // --profile <name>
    usize              cli_feature_spec_count;
    const TnccProfile *config_profiles;
    const TnccFeature *config_features;
    const char        *eff_profile_name;
    const char *input_path; // Source file path (auto-detected if omitted)
    const char *eval_code;  // Inline code from `-e <code>`
    const char *out_path;   // Explicit `-o <path>` (nullptr = default)
    const char *std_path; // Standard library root (`-std=<path>` or $TINOC_STD)
    const char *workspace_root; // Optional LSP workspace root for imports
    const char *cc;             // C compiler override (`--cc`, $CC, or "clang")
    const char *test_filter;    // Optional substring filter for `tinoc test`
    const char *init_name;      // `tinoc init --name <name>`
    const char *c_std;          // "c23" | "c11" (nullptr = default c11)
    const char *header_out_path;      // optional --emit-header=<path>
    const char *target_triple;        // --target <triple>
    const char *target_cc_triple;     // normalized clang --target=
    const char *target_sysroot;       // --sysroot / ~/.tinoc/sysroots/<t>
    const char *target_arg;           // `tinoc target add/remove <triple>`
    const char *target_os;            // resolved target OS
    const char *target_arch;          // resolved target arch
    const char *target_endian;        // "little" or "big"
    const char *config_build_script;  // resolved build.tnc path
    const char *target_package;       // -p / --package <member>
    const char *target_bin;           // --bin <name>
    const char *target_example;       // --example <name>
    const char *selected_target_name; // resolved target name
    const char *config_lib_name;
    const char *config_lib_entry;
    const TnccTarget *config_bins;
    const TnccTarget *config_examples;
    const char       *project_name;
    const char       *project_entry;
    const char       *project_root;
    const char       *project_config_path;
    const char       *project_out_dir;
    const char       *project_test_dir;
    const TnccDep    *config_deps;
    const char       *pkg_name;
    const char       *pkg_path;
    const char       *pkg_git;
    const char       *pkg_tag;
    const char       *pkg_branch;
    const char       *pkg_rev;
    usize             fmt_path_count;
    usize             guide_arg_count;
    usize             doc_arg_count;
    const char       *doc_symbol;
    const char       *doc_excludes[16];
    usize             doc_exclude_count;
    const char       *explain_code;
    const char       *inspect_target;
    char            **run_argv;
    StrVec            eff_profile_c_flags;
    StrVec            active_features;
    StrVec            config_workspace_members;
    StrVec            config_links;
    StrVec            config_c_flags;
    StrVec            config_c_sources;
    StrVec            config_c_includes;
    StrVec            config_pkg_config;
    StrVec            config_fmt_ignore;
    const char       *cli_feature_specs[64];
    const char       *fmt_paths[256];
    const char       *guide_args[16];
    const char       *doc_args[16];
    CliCmd            cmd;
    CliCmd            help_target;
    BuildProfile      profile;
    TnccOptLevel      eff_opt;
    TnccLtoMode       eff_lto;
    u32               jobs;      // Max parallel C compiler workers (0 = auto)
    FmtStyle          fmt_style; // FMT_MODERN (default) or FMT_CLASSIC
    BuildArtifactKind artifact_kind;
    TargetSubcmd      target_subcmd;    // `tinoc target <subcmd>`
    u32               target_ptr_width; // 32 or 64 (0 = host)
    TnccKind          config_kind;
    TnccLibKind       config_lib_kind;
    PkgSubcmd         pkg_subcmd;
    int               run_argc; // Arguments after `--` for `tinoc run`
    bool              no_default_features; // --no-default-features
    bool              all_features;        // --all-features
    bool              config_has_features;
    bool              eff_debug_info;
    bool              eff_strip;
    bool              eff_is_release;
    bool              eff_profile_resolved;
    bool              keep_c;   // Keep generated `.c` next to output binary
    bool              no_cache; // Bypass `.tinoc/` incremental cache
    bool              verbose;  // Print exact backend command & stage timings
    bool              timings; // Print detailed per-stage & cache hit telemetry
    bool              quiet;   // Suppress non-error status output
    bool              fmt_style_set; // true if style was explicitly passed
    bool              fmt_check;     // Exit non-zero if any file needs fmt
    bool              fmt_stdin;     // Read stdin, write formatted to stdout
    bool              test_all;      // Include `#test` procs from non-std mods
    bool              test_include_std; // Include `#test` procs from std mods
    bool              test_only_fail;   // Only print failing `#test` cases
    bool              init_lib;         // `tinoc init/new --lib`
    bool              init_force;       // `tinoc init --force`
    bool              target_lib;       // --lib on build/check/emit
    bool              force_static;     // --static
    bool              force_shared;     // --shared
    bool              emit_header;      // --emit-header or lib.emit_header
    bool              no_build_script;  // --no-build-script
    bool              has_config;       // true if loaded from `tinoc.tncc`
    bool              config_has_lib;
    bool              config_lib_emit_header;
    bool              pkg_workspace;
    bool              offline;
    bool              json;        // --json (structured JSON output)
    bool              plain;       // --plain (disable ANSI color in guide/doc)
    bool              doc_private; // --private (include non-pub decls in doc)
    bool              doc_md;      // --md (Markdown output in doc)
    bool              doc_html;
    bool              doc_open;
    bool              doc_no_readme;
    bool              inspect_symbols; // --html (offline HTML output in doc)
    bool              has_help_target;
} BuildPlan;

typedef const char *(*TinocReadOverlayFn)(const char *path, void *userdata);

// Registers an optional in-memory source override for imported modules (LSP).
void tinoc_set_read_overlay(TinocReadOverlayFn fn, void *userdata);

// Enables/disables and manages the persistent module lex & path cache (LSP).
void tinoc_module_cache_enable(bool enabled);
void tinoc_module_cache_invalidate(const char *path);
void tinoc_module_cache_clear(void);

// Fast FNV-1a fingerprint of top-level declarations (skipping proc bodies,
// comments, and whitespace) for LSP body-only vs interface-change detection.
NODISCARD u64 tinoc_compute_export_hash(const char *source);

// Cooperative cancellation hook for frontend parsing, loading, and sema.
void           tinoc_set_cancel_flag(const volatile int *flag);
NODISCARD bool tinoc_is_cancelled(void);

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
