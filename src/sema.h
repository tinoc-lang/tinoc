// sema.h — Semantic analysis entry points (`sema_analyze`,
// `sema_analyze_modules`) and the `LspIndex` symbol index structures.

#pragma once

#include "arena.h"
#include "map.h"
#include "parser.h"

// Runs semantic analysis and type checking on the procedure list.
// Fills `ty` / `ret_ty` fields and reports errors via the diagnostic system.
// On success the AST is fully typed and ready for codegen.
// Runs semantic analysis, global dependency/cycle resolution, and type
// checking. Reorders `prog->globals` into topological order so codegen emits
// valid C.
typedef enum
{
    LSP_SYM_VAR = 0,
    LSP_SYM_PARAM,
    LSP_SYM_GLOBAL,
    LSP_SYM_PROC,
    LSP_SYM_STRUCT,
    LSP_SYM_UNION,
    LSP_SYM_ENUM,
    LSP_SYM_ENUM_VARIANT,
    LSP_SYM_FIELD,
    LSP_SYM_ALIAS,
    LSP_SYM_NAMESPACE,
    LSP_SYM_TYPE_PARAM,
} LspSymKind;

typedef struct LspEntry LspEntry;

struct LspEntry
{
    LspEntry    *next;
    LspSymKind   kind;
    bool         is_def;
    bool         is_pub;
    bool         is_pkg;
    bool         is_mut;
    bool         is_const;
    bool         is_capture;    // true for `-> c` in for / catch / errdefer
    bool         is_field_init; // true for `.f = v` inside struct literal
    bool         has_layout;    // true when ABI layout_size/align are valid
    bool         is_assoc;      // true for associated & receiver procs
    ReceiverKind recv_kind;     // RECV_NONE for associated, RECV_* for receiver
    u64          sym_id;        // Hash of (def_path, def_line, def_col)
    u32          scope_start_line; // Enclosing proc start line (locals/params)
    u32          scope_end_line;   // Enclosing proc end line (locals/params)
    u32          layout_size;   // ABI size in bytes (structs, unions, fields)
    u32          layout_align;  // ABI alignment in bytes
    u32          layout_offset; // Field byte offset (for LSP_SYM_FIELD)
    Str          name;
    Str          owner;
    Str          type_name; // Canonical Tinoc type string (e.g. "Vec2", "[]u8")
    Str          hover;
    Str          doc;
    Str          path;
    u32          line;
    u32          col;
    u32          end_line;
    u32          end_col;
    u32          decl_end_line; // Full declaration end line (0 = fall back)
    u32          decl_end_col;  // Full declaration end col (0 = fall back)
    Str          def_path;
    u32          def_line;
    u32          def_col;
    u32          def_end_line;
    u32          def_end_col;
};

typedef struct LspImport LspImport;

struct LspImport
{
    LspImport *next;
    ImportKind kind;
    bool       is_pub;
    bool       is_pkg;
    Str        alias;     // Namespace alias or selective local alias
    Str        orig_name; // Original symbol name (IMP_SELECTIVE)
    Str        importer_path;
    Str        target_path;
    Str        doc; // Target module's `//!` doc comment (IMP_NAMESPACE)
};

typedef enum
{
    LSP_HINT_ARRAY_IDX = 0, // [0]= before array literal element
} LspHintKind;

typedef struct LspHint LspHint;

struct LspHint
{
    LspHint    *next;
    LspHintKind kind;
    Str         path;
    u32         line;
    u32         col;
    u32         index;
};

typedef struct
{
    Str        path;
    LspEntry **entries; // Sorted by (line, col, end_line, end_col)
    usize      count;
    bool       has_multiline;
} LspFileIndex;

typedef struct
{
    LspEntry **entries;
    usize      count;
} LspSymBucket;

typedef struct
{
    Arena     *arena;
    StrPool    str_pool;
    LspEntry  *head;
    LspEntry  *tail;
    usize      entry_count;
    LspImport *imports_head;
    LspImport *imports_tail;
    LspHint   *hints_head;
    LspHint   *hints_tail;
    StrMap     files_by_path;    // path -> LspFileIndex* (built by finalize)
    U64Map     syms_by_id;       // sym_id -> LspSymBucket* (built by finalize)
    StrMap     defs_by_name;     // name -> LspSymBucket* of is_def entries
    StrMap     members_by_owner; // owner -> LspSymBucket* of field/variant defs
    u32  max_dep_body_mods; // 0 = check all; >0 = skip dep bodies when mods > N
    bool finalized;
} LspIndex;

// Enables or disables LSP symbol indexing during semantic analysis.
void sema_set_lsp_index(LspIndex *idx);

// Computes a deterministic 64-bit symbol ID from a definition location.
NODISCARD u64 lsp_compute_sym_id(Str def_path, u32 def_line, u32 def_col);

// Computes a deterministic 64-bit symbol ID for a module reference using a
// distinct FNV-1a domain prefix so it never collides with (def_path, 0, 0).
NODISCARD u64 lsp_compute_mod_sym_id(Str def_path);

// Builds per-file sorted lookup arrays and O(1) sym_id index for LSP queries.
void lsp_index_finalize(LspIndex *idx);

// Returns the sorted per-file index for `path`, or nullptr if not present.
NODISCARD const LspFileIndex *
lsp_index_find_file(const LspIndex *idx, Str path);

// Returns all entries matching `sym_id` in O(1), or nullptr if not found.
NODISCARD const LspEntry *const *
lsp_index_find_by_sym_id(const LspIndex *idx, u64 sym_id, usize *out_count);

// Returns all `is_def` entries matching `name` in O(1), or nullptr if none.
NODISCARD const LspEntry *const *
lsp_index_find_defs_by_name(const LspIndex *idx, Str name, usize *out_count);

// Returns all `LSP_SYM_FIELD`, `LSP_SYM_ENUM_VARIANT`, and associated/receiver
// `LSP_SYM_PROC` `is_def` entries belonging to `owner` in O(1), or nullptr.
NODISCARD const LspEntry *const *lsp_index_find_members_by_owner(
    const LspIndex *idx,
    Str             owner,
    usize          *out_count
);

// Finds the tightest LspEntry covering `(line, col)` in `path` in O(log N).
NODISCARD const LspEntry *
lsp_index_find_at(const LspIndex *idx, Str path, u32 line, u32 col);

// Type-checks a single-module `Program` in place.
void sema_analyze(Arena *arena, Program *prog);

// Resolves imports and type-checks a multi-module program starting at
// `entry_mod`.
typedef struct
{
    const StrVec *features;         // Active feature names (may be nullptr)
    const char   *profile_name;     // Active profile name (nullptr -> "debug")
    const char   *target_os;        // Target OS override (nullptr -> host)
    const char   *target_arch;      // Target arch override (nullptr -> host)
    u32           target_ptr_width; // 32 or 64 (0 -> host)
    const char   *target_endian;    // "little" or "big" (nullptr -> host)
} SemaBuildCfg;

void sema_set_build_cfg(const SemaBuildCfg *cfg);

Program sema_analyze_modules(Arena *arena, Module *entry_mod);
