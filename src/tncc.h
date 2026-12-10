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
    Str      root_dir;    // Directory containing `tinoc.tncc`
    Str      config_path; // Full path to `tinoc.tncc`
    Str      name;        // package.name (required)
    Str      version;     // package.version (default "0.1.0")
    TnccKind kind;        // package.kind (default bin)
    Str      entry;       // package.entry (default src/main.tnc or src/mod.tnc)
    Str      description; // package.description
    Str      license;     // package.license

    Str    c_std;    // build.c_std ("c23" or "c11", default "c23")
    Str    out_dir;  // build.out_dir (default "tinoc-out")
    Str    cc;       // build.cc (optional)
    StrVec links;    // build.links
    StrVec c_flags;  // build.c_flags
    Str    std_path; // build.std_path (optional)

    FmtStyle fmt_style;     // fmt.style (default modern)
    bool     has_fmt_style; // true if fmt.style was explicitly specified
    StrVec   fmt_ignore;    // fmt.ignore

    Str      test_dir;          // test.dir (default "tests")
    TnccDep *deps;              // deps.*
    StrVec   workspace_members; // workspace.members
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
