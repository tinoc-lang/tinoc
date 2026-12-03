#pragma once

#include "arena.h"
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
} LspSymKind;

typedef struct LspEntry LspEntry;

struct LspEntry
{
    LspEntry  *next;
    LspSymKind kind;
    bool       is_def;
    bool       is_pub;
    Str        name;
    Str        owner;
    Str        hover;
    Str        doc;
    Str        path;
    u32        line;
    u32        col;
    u32        end_line;
    u32        end_col;
    Str        def_path;
    u32        def_line;
    u32        def_col;
    u32        def_end_line;
    u32        def_end_col;
};

typedef struct LspImport LspImport;

struct LspImport
{
    LspImport *next;
    Str        alias;
    Str        importer_path;
    Str        target_path;
};

typedef struct
{
    Arena     *arena;
    LspEntry  *head;
    LspEntry  *tail;
    LspImport *imports_head;
    LspImport *imports_tail;
} LspIndex;

// Enables or disables LSP symbol indexing during semantic analysis.
void sema_set_lsp_index(LspIndex *idx);

void    sema_analyze(Arena *arena, Program *prog);
Program sema_analyze_modules(Arena *arena, Module *entry_mod);
