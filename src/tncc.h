// tncc.h — `tinoc.tncc` project manifest and `tinoc.lock` lockfile
// structures, version parsing, and fingerprint helpers.

#pragma once

#include "arena.h"
#include "fmt.h"
#include "str.h"
#include "types.h"
#include "vec.h"

typedef enum
{
    TNCC_KIND_BIN = 0,
    TNCC_KIND_LIB,
    TNCC_KIND_WORKSPACE,
} TnccKind;

typedef enum
{
    TNCC_LIB_STATIC = 0, // .a archive (default)
    TNCC_LIB_SHARED,     // .so / .dylib shared library
} TnccLibKind;

typedef enum
{
    TNCC_OPT_UNSET = -1,
    TNCC_OPT_0     = 0,
    TNCC_OPT_1     = 1,
    TNCC_OPT_2     = 2,
    TNCC_OPT_3     = 3,
    TNCC_OPT_S     = 4,
    TNCC_OPT_Z     = 5,
} TnccOptLevel;

typedef enum
{
    TNCC_LTO_UNSET = -1,
    TNCC_LTO_NONE  = 0,
    TNCC_LTO_THIN  = 1,
    TNCC_LTO_FULL  = 2,
} TnccLtoMode;

typedef struct TnccProfile TnccProfile;

struct TnccProfile
{
    TnccProfile *next;
    Str          name;
    Str          inherits;
    TnccOptLevel opt;
    int          debug_info; // -1 unset, 0 false, 1 true
    TnccLtoMode  lto;
    int          strip; // -1 unset, 0 false, 1 true
    StrVec       c_flags;
};

typedef struct TnccFeature TnccFeature;

struct TnccFeature
{
    TnccFeature *next;
    Str          name;
    StrVec       implies;
};

typedef struct TnccTargetCfg TnccTargetCfg;

struct TnccTargetCfg
{
    TnccTargetCfg *next;
    Str            key;
    Str            sysroot;
    StrVec         links;
    StrVec         c_flags;
    StrVec         c_sources;
    StrVec         c_includes;
    StrVec         pkg_config;
};

typedef struct TnccTarget TnccTarget;

struct TnccTarget
{
    TnccTarget *next;
    Str         name;
    Str         entry;
};

typedef struct TnccDep TnccDep;

struct TnccDep
{
    TnccDep *next;
    Str      name;
    Str      path;
    Str      git;
    Str      tag;
    Str      branch;
    Str      rev;
    bool     workspace;
};

typedef struct
{
    Str      root_dir;          // Directory containing `tinoc.tncc`
    Str      config_path;       // Full path to `tinoc.tncc`
    Str      name;              // package.name (required)
    Str      version;           // package.version (default "0.1.0")
    Str      min_tinoc_version; // package.min_tinoc_version (optional)
    Str      fingerprint_str;   // package.fingerprint raw hex string (optional)
    u64      fingerprint;       // parsed 64-bit package fingerprint
    bool     has_fingerprint;   // true if package.fingerprint was specified
    TnccKind kind;              // package.kind (default bin)
    Str      entry;       // package.entry (default src/main.tnc or src/mod.tnc)
    Str      description; // package.description
    Str      license;     // package.license
    Str      repository;  // package.repository (optional URL)
    Str      homepage;    // package.homepage (optional URL)
    StrVec   authors;     // package.authors (optional string list)

    Str            c_std;        // build.c_std ("c23" or "c11", default "c11")
    Str            out_dir;      // build.out_dir (default "tinoc-out")
    Str            cc;           // build.cc (optional)
    StrVec         links;        // build.links
    StrVec         c_flags;      // build.c_flags
    StrVec         c_sources;    // build.c_sources
    StrVec         c_includes;   // build.c_includes
    StrVec         pkg_config;   // build.pkg_config
    Str            std_path;     // build.std_path (optional)
    Str            build_script; // build.script (optional, default build.tnc)
    TnccTargetCfg *target_cfgs;  // target: { <os/arch>: { ... } }

    FmtStyle fmt_style;     // fmt.style (default modern)
    bool     has_fmt_style; // true if fmt.style was explicitly specified
    StrVec   fmt_ignore;    // fmt.ignore

    Str      test_dir;          // test.dir (default "tests")
    TnccDep *deps;              // deps.*
    StrVec   workspace_members; // workspace.members

    bool         has_lib;   // true if `lib: { ... }` section present
    Str          lib_name;  // lib.name (default package.name)
    Str          lib_entry; // lib.entry (default package.entry or src/mod.tnc)
    TnccLibKind  lib_kind;  // lib.kind ("static" | "shared", default static)
    bool         lib_emit_header; // lib.emit_header (default false)
    TnccTarget  *bins;            // bins: [ { name, entry }, ... ]
    TnccTarget  *examples;        // examples: [ { name, entry }, ... ]
    TnccProfile *profiles;        // profiles: { ... }
    TnccFeature *features;        // features: { ... }
    bool         has_features;    // true if `features: { ... }` section present
} TinocConfig;

// Walks upward from `start_dir` looking for `tinoc.tncc`.
// Writes the directory containing `tinoc.tncc` into `out_root` and returns
// true if found.
bool tncc_find_root(const char *start_dir, char *out_root, usize out_cap);

// Parses and validates a `.tncc` manifest file at `path` into `out`.
// Emits structured compiler diagnostics on syntax or schema errors.
bool tncc_load_file(Arena *arena, const char *path, TinocConfig *out);

typedef struct TnccLockEntry TnccLockEntry;

struct TnccLockEntry
{
    TnccLockEntry *next;
    Str            name;
    Str            git;
    Str            tag;
    Str            branch;
    Str            rev;
    Str            fingerprint;
    Str            sha256;
};

// Finds the nearest `tinoc.tncc` walking upward from `start_dir` and loads it.
// Returns false if no `tinoc.tncc` exists in any ancestor directory.
bool tncc_discover_and_load(
    Arena       *arena,
    const char  *start_dir,
    TinocConfig *out
);

// Parses `tinoc.lock` into a linked list of pinned package entries.
TnccLockEntry *tncc_load_lockfile(Arena *arena, const char *path);

// Parses a Tinoc/SemVer version string (e.g. "0.3.5-p1", "beta-v1.0-p1",
// "1.0.0", "1.2.3-beta.1") into (major, minor, patch, is_prerelease).
bool tncc_parse_version(
    Str   text,
    u32  *out_major,
    u32  *out_minor,
    u32  *out_patch,
    bool *out_prerelease
);

// Compares two version strings. Returns <0 if a < b, 0 if equal, >0 if a > b.
// Sets *ok = false if either version string is invalid.
int tncc_compare_versions(Str a, Str b, bool *ok);

// Parses a 64-bit package fingerprint ("0x" + 16 hex digits, non-zero).
bool tncc_parse_fingerprint(Str text, u64 *out);

// Generates a fresh non-zero 64-bit package fingerprint for `pkg_name`.
u64 tncc_generate_fingerprint(Str pkg_name);
