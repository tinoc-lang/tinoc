// sema.c — Type checking, name and module resolution, generic
// monomorphization, compile-time `when`/`where` evaluation, and LSP
// symbol indexing.

#ifndef TINOC_UNITY_BUILD
#include "sema.h"
#include "cli.h"
#include "diag.h"
#include "map.h"
#include "str.h"
#include "type.h"
#endif

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static SemaBuildCfg g_sema_build_cfg = {};

void sema_set_build_cfg(const SemaBuildCfg *cfg)
{
    if (cfg == nullptr)
    {
        g_sema_build_cfg = (SemaBuildCfg){};
    }
    else
    {
        g_sema_build_cfg = *cfg;
    }
}

static bool sema_has_feature(Str name)
{
    if (g_sema_build_cfg.features == nullptr)
    {
        return false;
    }
    for (usize i = 0; i < g_sema_build_cfg.features->len; i++)
    {
        if (str_eq(g_sema_build_cfg.features->items[i], name))
        {
            return true;
        }
    }
    return false;
}

static const char *sema_target_os(void)
{
    if (g_sema_build_cfg.target_os != nullptr &&
        g_sema_build_cfg.target_os[0] != '\0')
    {
        return g_sema_build_cfg.target_os;
    }
#if defined(__ANDROID__)
    return "android";
#elif defined(__APPLE__)
    return "macos";
#elif defined(_WIN32)
    return "windows";
#elif defined(__FreeBSD__)
    return "freebsd";
#elif defined(__linux__)
    return "linux";
#else
    return "unknown";
#endif
}

static const char *sema_target_arch(void)
{
    if (g_sema_build_cfg.target_arch != nullptr &&
        g_sema_build_cfg.target_arch[0] != '\0')
    {
        return g_sema_build_cfg.target_arch;
    }
#if defined(__x86_64__) || defined(_M_X64)
    return "x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
    return "aarch64";
#elif defined(__arm__) || defined(_M_ARM)
    return "arm";
#elif defined(__riscv) && (__riscv_xlen == 64)
    return "riscv64";
#elif defined(__i386__) || defined(_M_IX86)
    return "x86";
#else
    return "unknown";
#endif
}

static const char *sema_target_endian(void)
{
    if (g_sema_build_cfg.target_endian != nullptr &&
        g_sema_build_cfg.target_endian[0] != '\0')
    {
        return g_sema_build_cfg.target_endian;
    }
#if defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__) && \
    (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
    return "big";
#else
    return "little";
#endif
}

// === symbol table & analysis context ===

typedef enum
{
    RES_UNVISITED = 0,
    RES_VISITING,
    RES_RESOLVED,
} ResolveState;

typedef struct GlobalEntry GlobalEntry;
typedef struct ModInfo     ModInfo;
typedef struct Symbol      Symbol;

struct Symbol
{
    Str   name;
    Str   c_name;
    Type *ty;
    bool  is_mut;
    bool  is_const;
    bool  is_param;
    bool  is_local_ref;
    bool  is_known_null;
    bool  from_const_ptr;
    bool  has_const_val;
    i64   const_val;
    bool  has_const_str;
    Str   const_str;
    Span  span;
    const Node
        *const_init; // Initializer AST for `const` bindings (for const eval)
    GlobalEntry *global_entry; // Non-null for top-level globals
};

struct GlobalEntry
{
    GlobalEntry
            *next;  // Original registration list (safe to iterate during DFS)
    ModInfo *owner; // Defining module
    Node    *decl;  // ND_VAR_DECL AST node
    Symbol  *sym;   // Bound symbol in owner->scope
    ResolveState state; // 3-state DFS marker for cycle detection
};

typedef struct Scope Scope;

struct Scope
{
    Scope *parent;
    Arena *arena;
    StrMap symbols; // name -> Symbol*
};

enum
{
    MAX_LOOP_DEPTH     = 64,
    MAX_MONO_DEPTH     = 64,
    MAX_MONO_INSTANCES = 4096,
    MAX_MANGLED_LEN    = 16384,
    MAX_CONST_DEPTH    = 64,
    MAX_SEMA_DEPTH     = 512,
    MAX_WHEN_FOR_STMTS = 4096,
};

typedef struct
{
    Node *node;         // Enclosing loop AST node
    u32   switch_depth; // `switch` nesting depth when this loop was entered
    bool  has_break;    // true if any `break;` targets this loop
} LoopInfo;

typedef enum
{
    TY_DECL_ALIAS = 0,
    TY_DECL_ENUM,
    TY_DECL_STRUCT,
} TypeDeclKind;

typedef struct TypeEntry TypeEntry;

struct TypeEntry
{
    TypeDeclKind kind;
    Visibility   vis;
    ModInfo     *owner;
    Str          name;
    Span         span;
    Type        *resolved;   // Canonical Type* once resolved
    ResolveState state;      // 3-state DFS for alias & by-value struct cycles
    StrMap       type_procs; // Associated & receiver procs: name -> Proc*

    union
    {
        TypeAliasDecl *alias_decl;
        EnumDecl      *enum_decl;
        StructDecl    *struct_decl;
    };
};

typedef enum
{
    EXP_TYPE = 0,
    EXP_PROC,
    EXP_GLOBAL,
    EXP_NAMESPACE,
} ExportKind;

typedef struct
{
    ExportKind kind;
    Visibility vis;
    ModInfo   *source_mod; // Module that exported/re-exported this binding
    Span       span;
    bool       is_glob_export;
    bool       is_ambiguous;

    union
    {
        TypeEntry   *type_entry;
        Proc        *proc;
        GlobalEntry *global;
        ModInfo     *ns_mod;
    };
} ExportEntry;

struct ModInfo
{
    ModInfo *next;
    Module  *mod;
    Scope    scope;        // Module-level globals + imported globals
    StrMap   types;        // Local + imported: name -> TypeEntry*
    StrMap   procs;        // Local + imported: name -> Proc*
    StrMap   namespaces;   // Bound Tinoc namespaces: alias -> ModInfo*
    StrMap   c_namespaces; // Bound `extern import` C namespaces
    StrMap   exports;      // Exported/re-exported: name -> ExportEntry*
    StrMap   glob_origins; // Glob-imported names: name -> u64 GLOB_NS_* bitmask
    StrMap
        glob_ambiguous; // Ambiguous glob names: name -> u64 GLOB_NS_* bitmask
    GlobalEntry *global_entries;
};

typedef struct GenBind GenBind;

struct GenBind
{
    GenBind *next;
    Str      name;
    bool     is_const;
    bool     is_pack;
    Type    *ty;         // Bound Type* (type param) or const value's Type*
    i64      const_val;  // Bound integer value (const param)
    Str      pack_param; // Parameter name of variadic pack (e.g. "args")
    Type   **pack_tys;   // Concrete types bound to the pack (length pack_len)
    Str     *pack_names; // Synthetic param names ("__pack_0", ...)
    usize    pack_len;   // Number of arguments in the pack (0..N)
};

typedef struct GenEnv GenEnv;

struct GenEnv
{
    GenEnv  *parent;
    GenBind *binds;
};

typedef struct TypeEntryNode TypeEntryNode;

struct TypeEntryNode
{
    TypeEntryNode *next;
    TypeEntry     *entry;
};

typedef struct
{
    Arena   *arena;
    ModInfo *cur_mod; // Active module during analysis
    ModInfo *mods_head;
    ModInfo *mods_tail;
    U64Map   mod_by_ptr; // (uptr)Module* -> ModInfo*
    U64Map   mod_by_id;  // mod->id -> ModInfo*
    Proc
        *cur_proc; // Procedure currently being analyzed (nullptr at file scope)
    u32  cur_proc_start_line;
    u32  cur_proc_end_line;
    LoopInfo       loop_stack[MAX_LOOP_DEPTH];
    u32            loop_depth;            // Active enclosing loop count
    u32            switch_depth;          // Active enclosing switch count
    u32            defer_depth;           // Active enclosing defer count
    u32            next_label_id;         // Counter for `goto` exit labels
    StructDecl    *resolved_structs_head; // Topologically sorted structs head
    StructDecl    *resolved_structs_tail; // Topologically sorted structs tail
    TypeList      *anon_types_head;       // Interned TY_ARRAY & TY_SLICE head
    TypeList      *anon_types_tail;       // Interned TY_ARRAY & TY_SLICE tail
    u32            next_anon_id;          // 1-based canonical ID counter
    Node          *resolved_head;         // Topologically sorted globals head
    Node          *resolved_tail;         // Topologically sorted globals tail
    GenEnv        *gen_env;               // Active generic bindings stack
    U64Map         type_to_entry;         // (uptr)Type* -> TypeEntry*
    StrMap         mono_types;            // mangled_c_name -> Type*
    StrMap         mono_aliases;          // mangled_c_name -> Type*
    StrMap         mono_procs;            // mangled_c_name -> Proc*
    u32            mono_depth;        // Generic instantiation recursion depth
    u32            mono_instances;    // Global monomorphized instance count
    u32            struct_mono_depth; // Nested generic struct field resolution
    u32            unify_depth;       // Generic pattern unification depth
    u32            expr_depth;        // analyze_expr_expected recursion depth
    u32            stmt_depth;        // analyze_stmt recursion depth
    u32            type_res_depth;    // resolve_type_entry recursion depth
    u32            topo_depth;        // topo_sort_struct recursion depth
    u32            global_res_depth;  // resolve_global recursion depth
    u32            when_for_stmts;    // Unrolled when-for stmts in cur proc
    Str            active_gen_keys[MAX_MONO_DEPTH];
    u32            active_gen_depth;
    TypeEntryNode *pending_mono_structs; // Deferred until Pass 0d topo-sort
    bool           pass0d_done;
    EnumDecl      *mono_enums_head;
    EnumDecl      *mono_enums_tail;
    Proc          *mono_procs_head;
    Proc          *mono_procs_tail;
    struct LspStructLayoutRec *lsp_layouts_head;
    struct LspStructLayoutRec *lsp_layouts_tail;
    bool                       in_short_circuited_rhs;
    Span                       cur_inst_span;
} SemaCtx;

typedef struct LspStructLayoutRec LspStructLayoutRec;

struct LspStructLayoutRec
{
    LspStructLayoutRec *next;
    const Type         *ty;
    LspEntry           *struct_entry;
    LspEntry          **field_entries;
    usize               field_count;
};

static const GenBind *gen_env_lookup(const GenEnv *env, Str name)
{
    for (const GenEnv *e = env; e != nullptr; e = e->parent)
    {
        for (const GenBind *b = e->binds; b != nullptr; b = b->next)
        {
            if (str_eq(b->name, name))
            {
                return b;
            }
        }
    }
    return nullptr;
}

static void gen_env_add(
    Arena  *arena,
    GenEnv *env,
    Str     name,
    bool    is_const,
    Type   *ty,
    i64     const_val
)
{
    GenBind *b   = arena_push(arena, GenBind);
    b->name      = name;
    b->is_const  = is_const;
    b->ty        = ty;
    b->const_val = const_val;
    b->next      = nullptr;

    if (env->binds == nullptr)
    {
        env->binds = b;
    }
    else
    {
        GenBind *tail = env->binds;
        while (tail->next != nullptr)
        {
            tail = tail->next;
        }
        tail->next = b;
    }
}

static void gen_env_add_pack(
    Arena  *arena,
    GenEnv *env,
    Str     type_name,
    Str     param_name,
    Type  **pack_tys,
    Str    *pack_names,
    usize   pack_len
)
{
    GenBind *b    = arena_push(arena, GenBind);
    b->name       = type_name;
    b->is_const   = false;
    b->is_pack    = true;
    b->ty         = nullptr;
    b->const_val  = 0;
    b->pack_param = param_name;
    b->pack_tys   = pack_tys;
    b->pack_names = pack_names;
    b->pack_len   = pack_len;
    b->next       = nullptr;

    if (env->binds == nullptr)
    {
        env->binds = b;
    }
    else
    {
        GenBind *tail = env->binds;
        while (tail->next != nullptr)
        {
            tail = tail->next;
        }
        tail->next = b;
    }
}

static const GenBind *
gen_env_lookup_pack_param(const GenEnv *env, Str param_name)
{
    for (const GenEnv *e = env; e != nullptr; e = e->parent)
    {
        for (const GenBind *b = e->binds; b != nullptr; b = b->next)
        {
            if (b->is_pack && str_eq(b->pack_param, param_name))
            {
                return b;
            }
        }
    }
    return nullptr;
}

static Node     *clone_node(Arena *arena, const Node *src);
static TypeExpr *clone_type_expr(Arena *arena, const TypeExpr *src);

static TypeArg *clone_type_args(Arena *arena, const TypeArg *src)
{
    TypeArg  head = {};
    TypeArg *cur  = &head;
    for (const TypeArg *a = src; a != nullptr; a = a->next)
    {
        TypeArg *c   = arena_push(arena, TypeArg);
        *c           = *a;
        c->next      = nullptr;
        c->type_expr = clone_type_expr(arena, a->type_expr);
        c->expr      = clone_node(arena, a->expr);
        cur = cur->next = c;
    }
    return head.next;
}

static Param *clone_params(Arena *arena, const Param *src)
{
    Param  head = {};
    Param *cur  = &head;
    for (const Param *p = src; p != nullptr; p = p->next)
    {
        Param *c     = arena_push(arena, Param);
        *c           = *p;
        c->next      = nullptr;
        c->ty        = nullptr;
        c->type_expr = clone_type_expr(arena, p->type_expr);
        cur = cur->next = c;
    }
    return head.next;
}

static TypeExpr *clone_type_expr(Arena *arena, const TypeExpr *src)
{
    if (src == nullptr)
    {
        return nullptr;
    }
    TypeExpr *dst  = arena_push(arena, TypeExpr);
    *dst           = *src;
    dst->len_expr  = clone_node(arena, src->len_expr);
    dst->err_type  = clone_type_expr(arena, src->err_type);
    dst->inner     = clone_type_expr(arena, src->inner);
    dst->params    = clone_params(arena, src->params);
    dst->type_args = clone_type_args(arena, src->type_args);
    return dst;
}

static Node *clone_node_list(Arena *arena, const Node *src)
{
    Node  head = {};
    Node *cur  = &head;
    for (const Node *n = src; n != nullptr; n = n->next)
    {
        Node *c = clone_node(arena, n);
        cur = cur->next = c;
    }
    return head.next;
}

static Node *clone_node(Arena *arena, const Node *src)
{
    if (src == nullptr)
    {
        return nullptr;
    }
    Node *dst        = arena_push(arena, Node);
    *dst             = *src;
    dst->next        = nullptr;
    dst->lhs         = clone_node(arena, src->lhs);
    dst->rhs         = clone_node(arena, src->rhs);
    dst->body        = clone_node_list(arena, src->body);
    dst->init        = clone_node(arena, src->init);
    dst->args        = clone_node_list(arena, src->args);
    dst->cond        = clone_node(arena, src->cond);
    dst->step        = clone_node(arena, src->step);
    dst->then_branch = clone_node(arena, src->then_branch);
    dst->else_branch = clone_node(arena, src->else_branch);
    dst->type_expr   = clone_type_expr(arena, src->type_expr);
    dst->callee      = nullptr;
    dst->ty          = nullptr;
    dst->target_ty   = nullptr;
    dst->coerce_ty   = nullptr;
    return dst;
}

static bool node_has_generic(const Node *node);

static bool type_expr_has_generic(const TypeExpr *te)
{
    if (te == nullptr)
    {
        return false;
    }
    switch (te->kind)
    {
        case TYE_GENERIC_PARAM:
            return true;
        case TYE_GENERIC_INST:
            for (const TypeArg *a = te->type_args; a != nullptr; a = a->next)
            {
                if (type_expr_has_generic(a->type_expr) ||
                    node_has_generic(a->expr))
                {
                    return true;
                }
            }
            return false;
        case TYE_PTR:
        case TYE_MPTR:
        case TYE_REF:
        case TYE_SLICE:
            return type_expr_has_generic(te->inner);
        case TYE_ARRAY:
            return type_expr_has_generic(te->inner) ||
                   node_has_generic(te->len_expr);
        case TYE_ERR_UNION:
            return type_expr_has_generic(te->err_type) ||
                   type_expr_has_generic(te->inner);
        case TYE_FN:
            if (type_expr_has_generic(te->inner))
            {
                return true;
            }
            for (const Param *p = te->params; p != nullptr; p = p->next)
            {
                if (type_expr_has_generic(p->type_expr))
                {
                    return true;
                }
            }
            return false;
        case TYE_NAME:
            return false;
    }
    return false;
}

static bool node_has_generic(const Node *node)
{
    if (node == nullptr)
    {
        return false;
    }
    if (node->kind == ND_GENERIC_VAL)
    {
        return true;
    }
    if (type_expr_has_generic(node->type_expr))
    {
        return true;
    }
    if (node_has_generic(node->lhs) || node_has_generic(node->rhs) ||
        node_has_generic(node->init) || node_has_generic(node->cond))
    {
        return true;
    }
    for (const Node *a = node->args; a != nullptr; a = a->next)
    {
        if (node_has_generic(a))
        {
            return true;
        }
    }
    return false;
}

static bool proc_is_generic(const Proc *fn)
{
    if (fn->owner_gen_params != nullptr)
    {
        return true;
    }
    for (const Param *p = fn->params; p != nullptr; p = p->next)
    {
        if (p->is_type_param || p->is_const_param || p->is_pack ||
            type_expr_has_generic(p->type_expr))
        {
            return true;
        }
    }
    return type_expr_has_generic(fn->ret_type_expr);
}

static bool type_entry_is_generic(const TypeEntry *entry)
{
    if (entry == nullptr)
    {
        return false;
    }
    switch (entry->kind)
    {
        case TY_DECL_STRUCT:
            return entry->struct_decl->gen_params != nullptr;
        case TY_DECL_ENUM:
            return entry->enum_decl->gen_params != nullptr;
        case TY_DECL_ALIAS:
            return entry->alias_decl->gen_params != nullptr;
    }
    return false;
}

static GenericParam *type_entry_gen_params(const TypeEntry *entry)
{
    switch (entry->kind)
    {
        case TY_DECL_STRUCT:
            return entry->struct_decl->gen_params;
        case TY_DECL_ENUM:
            return entry->enum_decl->gen_params;
        case TY_DECL_ALIAS:
            return entry->alias_decl->gen_params;
    }
    return nullptr;
}

typedef struct LspLocalDef LspLocalDef;

struct LspLocalDef
{
    LspLocalDef *next;
    Str          name;
    Span         span;
    u64          sym_id;
};

static LspIndex    *g_lsp_index         = nullptr;
static u32          g_lsp_scope_lo      = 0;
static u32          g_lsp_scope_hi      = 0;
static u32          g_lsp_proc_scope_lo = 0;
static u32          g_lsp_proc_scope_hi = 0;
static bool         g_lsp_track_locals  = false;
static LspLocalDef *g_lsp_locals_head   = nullptr;
static LspLocalDef *g_lsp_locals_tail   = nullptr;

void sema_set_lsp_index(LspIndex *idx)
{
    g_lsp_index         = idx;
    g_lsp_scope_lo      = 0;
    g_lsp_scope_hi      = 0;
    g_lsp_proc_scope_lo = 0;
    g_lsp_proc_scope_hi = 0;
    g_lsp_track_locals  = false;
    g_lsp_locals_head   = nullptr;
    g_lsp_locals_tail   = nullptr;
}

typedef struct
{
    GenEnv      *gen_env;
    ModInfo     *cur_mod;
    Proc        *cur_proc;
    u32          cur_proc_start_line;
    u32          cur_proc_end_line;
    LspIndex    *lsp_index;
    u32          lsp_scope_lo;
    u32          lsp_scope_hi;
    u32          lsp_proc_scope_lo;
    u32          lsp_proc_scope_hi;
    bool         lsp_track_locals;
    LspLocalDef *lsp_locals_head;
    LspLocalDef *lsp_locals_tail;
    u32          mono_depth;
    u32          struct_mono_depth;
    u32          unify_depth;
    u32          expr_depth;
    u32          stmt_depth;
    u32          type_res_depth;
    u32          topo_depth;
    u32          global_res_depth;
    u32          when_for_stmts;
    u32          active_gen_depth;
    u32          loop_depth;
    u32          switch_depth;
    u32          defer_depth;
    LoopInfo     loop_stack[MAX_LOOP_DEPTH];
} SemaSavedState;

static void sema_save_state(const SemaCtx *ctx, SemaSavedState *out)
{
    out->gen_env             = ctx->gen_env;
    out->cur_mod             = ctx->cur_mod;
    out->cur_proc            = ctx->cur_proc;
    out->cur_proc_start_line = ctx->cur_proc_start_line;
    out->cur_proc_end_line   = ctx->cur_proc_end_line;
    out->lsp_index           = g_lsp_index;
    out->lsp_scope_lo        = g_lsp_scope_lo;
    out->lsp_scope_hi        = g_lsp_scope_hi;
    out->lsp_proc_scope_lo   = g_lsp_proc_scope_lo;
    out->lsp_proc_scope_hi   = g_lsp_proc_scope_hi;
    out->lsp_track_locals    = g_lsp_track_locals;
    out->lsp_locals_head     = g_lsp_locals_head;
    out->lsp_locals_tail     = g_lsp_locals_tail;
    out->mono_depth          = ctx->mono_depth;
    out->struct_mono_depth   = ctx->struct_mono_depth;
    out->unify_depth         = ctx->unify_depth;
    out->expr_depth          = ctx->expr_depth;
    out->stmt_depth          = ctx->stmt_depth;
    out->type_res_depth      = ctx->type_res_depth;
    out->topo_depth          = ctx->topo_depth;
    out->global_res_depth    = ctx->global_res_depth;
    out->when_for_stmts      = ctx->when_for_stmts;
    out->active_gen_depth    = ctx->active_gen_depth;
    out->loop_depth          = ctx->loop_depth;
    out->switch_depth        = ctx->switch_depth;
    out->defer_depth         = ctx->defer_depth;
    if (out->loop_depth > 0)
    {
        u32 n = out->loop_depth <= MAX_LOOP_DEPTH ? out->loop_depth
                                                  : MAX_LOOP_DEPTH;
        memcpy(out->loop_stack, ctx->loop_stack, n * sizeof(LoopInfo));
    }
}

static void sema_restore_state(SemaCtx *ctx, const SemaSavedState *saved)
{
    ctx->gen_env             = saved->gen_env;
    ctx->cur_mod             = saved->cur_mod;
    ctx->cur_proc            = saved->cur_proc;
    ctx->cur_proc_start_line = saved->cur_proc_start_line;
    ctx->cur_proc_end_line   = saved->cur_proc_end_line;
    g_lsp_index              = saved->lsp_index;
    g_lsp_scope_lo           = saved->lsp_scope_lo;
    g_lsp_scope_hi           = saved->lsp_scope_hi;
    g_lsp_proc_scope_lo      = saved->lsp_proc_scope_lo;
    g_lsp_proc_scope_hi      = saved->lsp_proc_scope_hi;
    g_lsp_track_locals       = saved->lsp_track_locals;
    g_lsp_locals_head        = saved->lsp_locals_head;
    g_lsp_locals_tail        = saved->lsp_locals_tail;
    ctx->mono_depth          = saved->mono_depth;
    ctx->struct_mono_depth   = saved->struct_mono_depth;
    ctx->unify_depth         = saved->unify_depth;
    ctx->expr_depth          = saved->expr_depth;
    ctx->stmt_depth          = saved->stmt_depth;
    ctx->type_res_depth      = saved->type_res_depth;
    ctx->topo_depth          = saved->topo_depth;
    ctx->global_res_depth    = saved->global_res_depth;
    ctx->when_for_stmts      = saved->when_for_stmts;
    ctx->active_gen_depth    = saved->active_gen_depth;
    ctx->loop_depth          = saved->loop_depth;
    ctx->switch_depth        = saved->switch_depth;
    ctx->defer_depth         = saved->defer_depth;
    if (saved->loop_depth > 0)
    {
        u32 n = saved->loop_depth <= MAX_LOOP_DEPTH ? saved->loop_depth
                                                    : MAX_LOOP_DEPTH;
        memcpy(ctx->loop_stack, saved->loop_stack, n * sizeof(LoopInfo));
    }
}

static bool active_gen_contains(const SemaCtx *ctx, Str key)
{
    for (u32 i = 0; i < ctx->active_gen_depth; i++)
    {
        if (str_eq(ctx->active_gen_keys[i], key))
        {
            return true;
        }
    }
    return false;
}

static void reset_visiting_type_entries(SemaCtx *ctx)
{
    for (ModInfo *m = ctx->mods_head; m != nullptr; m = m->next)
    {
        for (usize i = 0; i < m->types.cap; i++)
        {
            if (!m->types.slots[i].occupied)
            {
                continue;
            }
            TypeEntry *te = (TypeEntry *)m->types.slots[i].val;
            if (te != nullptr && te->resolved != nullptr &&
                (te->resolved->kind == TY_STRUCT ||
                 te->resolved->kind == TY_UNION))
            {
                te->resolved->fields_resolving = false;
            }
            if (te != nullptr && te->state == RES_VISITING)
            {
                te->state = RES_RESOLVED;
                if (te->resolved == nullptr)
                {
                    te->resolved = &ty_error;
                }
            }
        }
    }
    for (usize i = 0; i < ctx->type_to_entry.cap; i++)
    {
        if (!ctx->type_to_entry.slots[i].occupied)
        {
            continue;
        }
        TypeEntry *te = (TypeEntry *)ctx->type_to_entry.slots[i].val;
        if (te != nullptr && te->state == RES_VISITING)
        {
            te->state = RES_RESOLVED;
            if (te->resolved == nullptr)
            {
                te->resolved = &ty_error;
            }
        }
    }
}

static void reset_visiting_globals(SemaCtx *ctx)
{
    for (ModInfo *m = ctx->mods_head; m != nullptr; m = m->next)
    {
        for (GlobalEntry *ge = m->global_entries; ge != nullptr; ge = ge->next)
        {
            if (ge->state == RES_VISITING)
            {
                ge->state = RES_RESOLVED;
                if (ge->sym != nullptr && ge->sym->ty == nullptr)
                {
                    ge->sym->ty = &ty_error;
                }
            }
        }
    }
}

u64 lsp_compute_sym_id(Str def_path, u32 def_line, u32 def_col)
{
    if (def_path.len == 0)
    {
        return 0;
    }
    u64 h = str_hash(def_path);
    h ^= u64_hash(((u64)def_line << 32) | (u64)def_col);
    return h != 0 ? h : 1;
}

u64 lsp_compute_mod_sym_id(Str def_path)
{
    if (def_path.len == 0)
    {
        return 0;
    }
    u64        h        = 14695981039346656037ULL;
    const char prefix[] = "mod:";
    for (usize i = 0; i < sizeof(prefix) - 1; i++)
    {
        h ^= (u8)prefix[i];
        h *= 1099511628211ULL;
    }
    for (usize i = 0; i < def_path.len; i++)
    {
        h ^= (u8)def_path.ptr[i];
        h *= 1099511628211ULL;
    }
    return h != 0 ? h : 1;
}

static inline LspEntry *lsp_mark_pkg(LspEntry *e, Visibility vis)
{
    if (e != nullptr && vis == VIS_PKG)
    {
        e->is_pkg = true;
        e->is_pub = false;
    }
    return e;
}

static inline LspEntry *lsp_mark_assoc(LspEntry *e, const Proc *fn)
{
    if (e != nullptr && fn != nullptr && fn->is_assoc)
    {
        e->is_assoc  = true;
        e->recv_kind = fn->recv_kind;
    }
    return e;
}

static void lsp_set_capture_scope(LspEntry *ce, Span cap_span, Span body_span)
{
    if (ce == nullptr)
    {
        return;
    }
    Span    sp  = body_span.len > 0 ? span_join(cap_span, body_span) : cap_span;
    SpanLoc loc = diag_locate_span(sp);
    if (loc.ok)
    {
        ce->scope_start_line = loc.line;
        ce->scope_end_line   = loc.end_line;
    }
}

static Str lsp_intern(LspIndex *idx, Str s)
{
    if (s.ptr == nullptr || s.len == 0)
    {
        return STR_EMPTY;
    }
    if (idx->str_pool.arena == nullptr)
    {
        idx->str_pool = strpool_init(idx->arena);
    }
    return strpool_intern(&idx->str_pool, s);
}

static Str lsp_intern_cstr(LspIndex *idx, const char *s)
{
    if (s == nullptr || s[0] == '\0')
    {
        return STR_EMPTY;
    }
    return lsp_intern(idx, str_from_cstr(s));
}

static Str lsp_dup_str(Arena *arena, Str s)
{
    if (s.ptr == nullptr || s.len == 0)
    {
        return STR_EMPTY;
    }
    return arena_push_str(arena, s);
}

static LspEntry *lsp_record_typed(
    LspSymKind  kind,
    bool        is_def,
    bool        is_pub,
    Str         name,
    Str         owner,
    const char *type_cstr,
    Span        use_span,
    Span        def_span,
    Str         hover,
    Str         doc
)
{
    if (g_lsp_index == nullptr || g_lsp_index->arena == nullptr)
    {
        return nullptr;
    }

    SpanLoc uloc = diag_locate_span(use_span);
    if (!uloc.ok)
    {
        return nullptr;
    }

    bool same_span =
        (use_span.loc == def_span.loc && use_span.len == def_span.len);
    SpanLoc dloc = same_span ? uloc : diag_locate_span(def_span);
    Arena  *a    = g_lsp_index->arena;
    Str     path = lsp_intern_cstr(g_lsp_index, uloc.path);
    Str     def_path =
        same_span
                ? path
                : (dloc.ok ? lsp_intern_cstr(g_lsp_index, dloc.path) : STR_EMPTY);
    u32 dline = dloc.ok ? dloc.line : 0;
    u32 dcol  = dloc.ok ? dloc.col : 0;
    u32 sc_lo = 0;
    u32 sc_hi = 0;
    if (kind == LSP_SYM_PARAM)
    {
        sc_lo = g_lsp_proc_scope_lo;
        sc_hi = g_lsp_proc_scope_hi;
    }
    else if (kind == LSP_SYM_VAR)
    {
        sc_lo = g_lsp_scope_lo;
        sc_hi = g_lsp_scope_hi;
    }
    LspEntry *e = arena_push(a, LspEntry);
    *e          = (LspEntry){
                 .next             = nullptr,
                 .kind             = kind,
                 .is_def           = is_def,
                 .is_pub           = is_pub,
                 .sym_id           = lsp_compute_sym_id(def_path, dline, dcol),
                 .scope_start_line = sc_lo,
                 .scope_end_line   = sc_hi,
                 .name             = lsp_intern(g_lsp_index, name),
                 .owner            = lsp_intern(g_lsp_index, owner),
                 .type_name        = lsp_intern_cstr(g_lsp_index, type_cstr),
                 .hover            = hover,
                 .doc              = lsp_dup_str(a, doc),
                 .path             = path,
                 .line             = uloc.line,
                 .col              = uloc.col,
                 .end_line         = uloc.end_line,
                 .end_col          = uloc.end_col,
                 .def_path         = def_path,
                 .def_line         = dline,
                 .def_col          = dcol,
                 .def_end_line     = dloc.ok ? dloc.end_line : 0,
                 .def_end_col      = dloc.ok ? dloc.end_col : 0,
    };

    if (g_lsp_index->tail == nullptr)
    {
        g_lsp_index->head = e;
        g_lsp_index->tail = e;
    }
    else
    {
        g_lsp_index->tail->next = e;
        g_lsp_index->tail       = e;
    }
    g_lsp_index->entry_count++;
    g_lsp_index->finalized = false;

    if (g_lsp_track_locals && kind == LSP_SYM_VAR && is_def && e->sym_id != 0)
    {
        LspLocalDef *ld = arena_push(a, LspLocalDef);
        *ld             = (LspLocalDef){
                        .next   = nullptr,
                        .name   = e->name,
                        .span   = use_span,
                        .sym_id = e->sym_id,
        };
        if (g_lsp_locals_tail == nullptr)
        {
            g_lsp_locals_head = ld;
            g_lsp_locals_tail = ld;
        }
        else
        {
            g_lsp_locals_tail->next = ld;
            g_lsp_locals_tail       = ld;
        }
    }

    return e;
}

static LspEntry *lsp_record_full(
    LspSymKind kind,
    bool       is_def,
    bool       is_pub,
    Str        name,
    Str        owner,
    Span       use_span,
    Span       def_span,
    Str        hover,
    Str        doc
)
{
    return lsp_record_typed(
        kind,
        is_def,
        is_pub,
        name,
        owner,
        nullptr,
        use_span,
        def_span,
        hover,
        doc
    );
}

static void lsp_record(
    LspSymKind kind,
    bool       is_def,
    Str        name,
    Span       use_span,
    Span       def_span,
    Str        hover
)
{
    (void)lsp_record_typed(
        kind,
        is_def,
        false,
        name,
        STR_EMPTY,
        nullptr,
        use_span,
        def_span,
        hover,
        STR_EMPTY
    );
}

static void lsp_record_array_idx(Span elem_span, u32 index)
{
    if (g_lsp_index == nullptr || g_lsp_index->arena == nullptr)
    {
        return;
    }
    SpanLoc loc = diag_locate_span(elem_span);
    if (!loc.ok)
    {
        return;
    }
    LspHint *h = arena_push(g_lsp_index->arena, LspHint);
    *h         = (LspHint){
                .next  = nullptr,
                .kind  = LSP_HINT_ARRAY_IDX,
                .path  = lsp_intern_cstr(g_lsp_index, loc.path),
                .line  = loc.line,
                .col   = loc.col,
                .index = index,
    };
    if (g_lsp_index->hints_tail == nullptr)
    {
        g_lsp_index->hints_head = h;
        g_lsp_index->hints_tail = h;
    }
    else
    {
        g_lsp_index->hints_tail->next = h;
        g_lsp_index->hints_tail       = h;
    }
}

static void lsp_record_import_ext(
    ImportKind kind,
    Visibility vis,
    Str        alias,
    Str        orig_name,
    Str        importer_path,
    Str        target_path,
    Str        doc
)
{
    if (g_lsp_index == nullptr || g_lsp_index->arena == nullptr)
    {
        return;
    }

    Arena     *a   = g_lsp_index->arena;
    LspImport *imp = arena_push(a, LspImport);
    *imp           = (LspImport){
                  .next          = nullptr,
                  .kind          = kind,
                  .is_pub        = (vis == VIS_PUB),
                  .is_pkg        = (vis == VIS_PKG),
                  .alias         = lsp_intern(g_lsp_index, alias),
                  .orig_name     = lsp_intern(g_lsp_index, orig_name),
                  .importer_path = lsp_intern(g_lsp_index, importer_path),
                  .target_path   = lsp_intern(g_lsp_index, target_path),
                  .doc           = lsp_dup_str(a, doc),
    };

    if (g_lsp_index->imports_tail == nullptr)
    {
        g_lsp_index->imports_head = imp;
        g_lsp_index->imports_tail = imp;
    }
    else
    {
        g_lsp_index->imports_tail->next = imp;
        g_lsp_index->imports_tail       = imp;
    }
}

static void lsp_record_import(
    Visibility vis,
    Str        alias,
    Str        importer_path,
    Str        target_path,
    Str        doc
)
{
    lsp_record_import_ext(
        IMP_NAMESPACE,
        vis,
        alias,
        STR_EMPTY,
        importer_path,
        target_path,
        doc
    );
}

static void
lsp_record_module_ref(Str name, Span use_span, Str target_canon_path, Str doc)
{
    if (g_lsp_index == nullptr || g_lsp_index->arena == nullptr)
    {
        return;
    }
    SpanLoc uloc = diag_locate_span(use_span);
    if (!uloc.ok)
    {
        return;
    }

    Arena     *a        = g_lsp_index->arena;
    Str        path     = lsp_intern_cstr(g_lsp_index, uloc.path);
    Str        def_path = lsp_intern(g_lsp_index, target_canon_path);
    StrBuilder hsb      = sb_init(a);
    sb_append_cstr(&hsb, "module ");
    sb_append_str(&hsb, name);
    if (def_path.len > 0)
    {
        sb_append_cstr(&hsb, "\n// ");
        sb_append_str(&hsb, def_path);
    }

    LspEntry *e = arena_push(a, LspEntry);
    *e          = (LspEntry){
                 .next     = nullptr,
                 .kind     = LSP_SYM_NAMESPACE,
                 .is_def   = false,
                 .is_pub   = false,
                 .sym_id   = lsp_compute_mod_sym_id(def_path),
                 .name     = lsp_intern(g_lsp_index, name),
                 .hover    = sb_as_str(&hsb),
                 .doc      = lsp_dup_str(a, doc),
                 .path     = path,
                 .line     = uloc.line,
                 .col      = uloc.col,
                 .end_line = uloc.end_line,
                 .end_col  = uloc.end_col,
                 .def_path = def_path,
                 .def_line = 0,
                 .def_col  = 0,
    };

    if (g_lsp_index->tail == nullptr)
    {
        g_lsp_index->head = e;
        g_lsp_index->tail = e;
    }
    else
    {
        g_lsp_index->tail->next = e;
        g_lsp_index->tail       = e;
    }
    g_lsp_index->entry_count++;
    g_lsp_index->finalized = false;
}

static bool lsp_align_up_u32(u32 value, u32 align, u32 *out)
{
    if (align == 0 || (align & (align - 1)) != 0)
    {
        return false;
    }
    u32 mask = align - 1;
    if (value > UINT32_MAX - mask)
    {
        return false;
    }
    *out = (value + mask) & ~mask;
    return true;
}

static bool
lsp_type_layout(const Type *ty, u32 *out_size, u32 *out_align, int depth)
{
    if (ty == nullptr || depth > 16)
    {
        return false;
    }

    u32 sz = 0;
    u32 al = 0;

    switch (ty->kind)
    {
        case TY_BOOL:
        case TY_CHAR:
        case TY_I8:
        case TY_U8:
            sz = 1;
            al = 1;
            break;

        case TY_I16:
        case TY_U16:
            sz = 2;
            al = 2;
            break;

        case TY_I32:
        case TY_U32:
        case TY_F32:
            sz = 4;
            al = 4;
            break;

        case TY_I64:
        case TY_U64:
        case TY_F64:
        case TY_ISIZE:
        case TY_USIZE:
        case TY_CSTR:
        case TY_PTR:
        case TY_MPTR:
        case TY_REF:
        case TY_FN:
            sz = 8;
            al = 8;
            break;

        case TY_STR:
        case TY_SLICE:
            sz = 16;
            al = 8;
            break;

        case TY_ARRAY:
            {
                u32 elem_sz = 0;
                u32 elem_al = 0;
                if (!lsp_type_layout(ty->base, &elem_sz, &elem_al, depth + 1) ||
                    elem_al == 0)
                {
                    return false;
                }
                if (ty->array_len > 0)
                {
                    if (ty->array_len > (usize)UINT32_MAX ||
                        (u64)elem_sz * (u64)ty->array_len > (u64)UINT32_MAX)
                    {
                        return false;
                    }
                    sz = (u32)((u64)elem_sz * (u64)ty->array_len);
                }
                else
                {
                    sz = 0;
                }
                al = elem_al;
                break;
            }

        case TY_ENUM:
            if (ty->base != nullptr)
            {
                return lsp_type_layout(
                    ty->base,
                    out_size,
                    out_align,
                    depth + 1
                );
            }
            sz = 4;
            al = 4;
            break;

        case TY_ERR_UNION:
            {
                if (ty->base == nullptr || ty->base->kind == TY_VOID)
                {
                    return lsp_type_layout(
                        ty->err_ty,
                        out_size,
                        out_align,
                        depth + 1
                    );
                }
                u32 s_err = 0;
                u32 a_err = 0;
                u32 s_ok  = 0;
                u32 a_ok  = 0;
                if (!lsp_type_layout(ty->err_ty, &s_err, &a_err, depth + 1) ||
                    !lsp_type_layout(ty->base, &s_ok, &a_ok, depth + 1) ||
                    a_err == 0 || a_ok == 0)
                {
                    return false;
                }
                u32 u_align = a_err > a_ok ? a_err : a_ok;
                u32 u_size  = s_err > s_ok ? s_err : s_ok;
                u32 off     = 0;
                if (!lsp_align_up_u32(1, u_align, &off) ||
                    off > UINT32_MAX - u_size)
                {
                    return false;
                }
                u32 total = 0;
                if (!lsp_align_up_u32(off + u_size, u_align, &total))
                {
                    return false;
                }
                sz = total;
                al = u_align;
                break;
            }

        case TY_STRUCT:
            {
                if (ty->is_opaque)
                {
                    return false;
                }
                if (ty->align_override > 0 &&
                    (ty->align_override > (usize)UINT32_MAX ||
                     !is_power_of_two(ty->align_override)))
                {
                    return false;
                }
                u32 max_align = 1;
                u32 offset    = 0;
                if (ty->fields == nullptr)
                {
                    if (ty->align_override > (usize)max_align)
                    {
                        max_align = (u32)ty->align_override;
                    }
                    if (!lsp_align_up_u32(1, max_align, &sz))
                    {
                        return false;
                    }
                    al = max_align;
                    break;
                }
                for (const StructField *sf = ty->fields; sf != nullptr;
                     sf                    = sf->next)
                {
                    u32 fs = 0;
                    u32 fa = 0;
                    if (!lsp_type_layout(sf->ty, &fs, &fa, depth + 1) ||
                        fa == 0)
                    {
                        return false;
                    }
                    if (fa > max_align)
                    {
                        max_align = fa;
                    }
                    u32 aligned = 0;
                    if (!lsp_align_up_u32(offset, fa, &aligned) ||
                        aligned > UINT32_MAX - fs)
                    {
                        return false;
                    }
                    offset = aligned + fs;
                }
                if (ty->align_override > (usize)max_align)
                {
                    max_align = (u32)ty->align_override;
                }
                if (!lsp_align_up_u32(offset, max_align, &sz))
                {
                    return false;
                }
                al = max_align;
                break;
            }

        case TY_UNION:
            {
                if (ty->is_opaque)
                {
                    return false;
                }
                if (ty->align_override > 0 &&
                    (ty->align_override > (usize)UINT32_MAX ||
                     !is_power_of_two(ty->align_override)))
                {
                    return false;
                }
                u32 max_align = 1;
                u32 max_size  = ty->fields == nullptr ? 1 : 0;
                for (const StructField *sf = ty->fields; sf != nullptr;
                     sf                    = sf->next)
                {
                    u32 fs = 0;
                    u32 fa = 0;
                    if (!lsp_type_layout(sf->ty, &fs, &fa, depth + 1) ||
                        fa == 0)
                    {
                        return false;
                    }
                    if (fa > max_align)
                    {
                        max_align = fa;
                    }
                    if (fs > max_size)
                    {
                        max_size = fs;
                    }
                }
                if (max_size == 0)
                {
                    max_size = 1;
                }
                if (ty->align_override > (usize)max_align)
                {
                    max_align = (u32)ty->align_override;
                }
                if (!lsp_align_up_u32(max_size, max_align, &sz))
                {
                    return false;
                }
                al = max_align;
                break;
            }

        default:
            return false;
    }

    if (out_size != nullptr)
    {
        *out_size = sz;
    }
    if (out_align != nullptr)
    {
        *out_align = al;
    }
    return true;
}

static void lsp_populate_struct_layouts(const SemaCtx *ctx)
{
    for (const LspStructLayoutRec *rec = ctx->lsp_layouts_head; rec != nullptr;
         rec                           = rec->next)
    {
        const Type *ty = rec->ty;
        if (ty == nullptr)
        {
            continue;
        }
        u32 total_size  = 0;
        u32 total_align = 0;
        if (!lsp_type_layout(ty, &total_size, &total_align, 0))
        {
            continue;
        }
        if (rec->struct_entry != nullptr)
        {
            rec->struct_entry->has_layout    = true;
            rec->struct_entry->layout_size   = total_size;
            rec->struct_entry->layout_align  = total_align;
            rec->struct_entry->layout_offset = 0;
        }

        if (ty->kind == TY_STRUCT)
        {
            u32   offset = 0;
            usize idx    = 0;
            for (const StructField *sf = ty->fields;
                 sf != nullptr && idx < rec->field_count;
                 sf = sf->next, idx++)
            {
                u32 fs = 0;
                u32 fa = 0;
                if (!lsp_type_layout(sf->ty, &fs, &fa, 1) || fa == 0)
                {
                    break;
                }
                u32 aligned = 0;
                if (!lsp_align_up_u32(offset, fa, &aligned) ||
                    aligned > UINT32_MAX - fs)
                {
                    break;
                }
                if (rec->field_entries[idx] != nullptr)
                {
                    rec->field_entries[idx]->has_layout    = true;
                    rec->field_entries[idx]->layout_size   = fs;
                    rec->field_entries[idx]->layout_align  = fa;
                    rec->field_entries[idx]->layout_offset = aligned;
                }
                offset = aligned + fs;
            }
        }
        else if (ty->kind == TY_UNION)
        {
            usize idx = 0;
            for (const StructField *sf = ty->fields;
                 sf != nullptr && idx < rec->field_count;
                 sf = sf->next, idx++)
            {
                u32 fs = 0;
                u32 fa = 0;
                if (!lsp_type_layout(sf->ty, &fs, &fa, 1) || fa == 0)
                {
                    continue;
                }
                if (rec->field_entries[idx] != nullptr)
                {
                    rec->field_entries[idx]->has_layout    = true;
                    rec->field_entries[idx]->layout_size   = fs;
                    rec->field_entries[idx]->layout_align  = fa;
                    rec->field_entries[idx]->layout_offset = 0;
                }
            }
        }
    }
}

static Span lsp_find_brace_block_end(Span decl_span)
{
    if (decl_span.loc == nullptr || decl_span.len == 0)
    {
        return decl_span;
    }
    const char *p     = decl_span.loc + decl_span.len;
    int         depth = 0;
    while (*p != '\0')
    {
        char c = *p;
        if (c == '/' && p[1] == '/')
        {
            p += 2;
            while (*p != '\0' && *p != '\n')
            {
                p++;
            }
            continue;
        }
        if (c == '/' && p[1] == '*')
        {
            p += 2;
            while (*p != '\0' && !(*p == '*' && p[1] == '/'))
            {
                p++;
            }
            if (*p != '\0')
            {
                p += 2;
            }
            continue;
        }
        if (c == '"' || c == '\'')
        {
            char q = c;
            p++;
            while (*p != '\0' && *p != q)
            {
                if (*p == '\\' && p[1] != '\0')
                {
                    p += 2;
                    continue;
                }
                p++;
            }
            if (*p == q)
            {
                p++;
            }
            continue;
        }
        if (c == '{')
        {
            depth++;
        }
        else if (c == '}')
        {
            if (depth > 0)
            {
                depth--;
                if (depth == 0)
                {
                    return span_join(decl_span, span_make(p, 1));
                }
            }
            else
            {
                break;
            }
        }
        else if (c == ';' && depth == 0)
        {
            return span_join(decl_span, span_make(p, 1));
        }
        p++;
    }
    return decl_span;
}

static void lsp_set_decl_end(LspEntry *e, Span full_sp)
{
    if (e == nullptr || full_sp.loc == nullptr || full_sp.len == 0)
    {
        return;
    }
    SpanLoc loc = diag_locate_span(full_sp);
    if (!loc.ok)
    {
        return;
    }
    e->decl_end_line = loc.end_line;
    e->decl_end_col  = loc.end_col;
}

static int lsp_entry_cmp(const void *a, const void *b)
{
    const LspEntry *ea = *(const LspEntry *const *)a;
    const LspEntry *eb = *(const LspEntry *const *)b;
    if (ea->line != eb->line)
    {
        return ea->line < eb->line ? -1 : 1;
    }
    if (ea->col != eb->col)
    {
        return ea->col < eb->col ? -1 : 1;
    }
    if (ea->end_line != eb->end_line)
    {
        return ea->end_line < eb->end_line ? -1 : 1;
    }
    if (ea->end_col != eb->end_col)
    {
        return ea->end_col < eb->end_col ? -1 : 1;
    }
    return 0;
}

void lsp_index_finalize(LspIndex *idx)
{
    if (idx == nullptr || idx->arena == nullptr || idx->finalized)
    {
        return;
    }

    Arena *a              = idx->arena;
    idx->files_by_path    = strmap_init(a);
    idx->syms_by_id       = u64map_init(a);
    idx->defs_by_name     = strmap_init(a);
    idx->members_by_owner = strmap_init(a);

    if (idx->head == nullptr)
    {
        idx->finalized = true;
        return;
    }

    // Pass 1: count entries per file, per sym_id, per def name, and per owner
    for (LspEntry *e = idx->head; e != nullptr; e = e->next)
    {
        LspFileIndex *fi =
            (LspFileIndex *)strmap_get_ptr(&idx->files_by_path, e->path);
        if (fi == nullptr)
        {
            fi       = arena_push(a, LspFileIndex);
            fi->path = e->path;
            (void)strmap_put_ptr(&idx->files_by_path, e->path, fi);
        }
        fi->count++;
        if (e->end_line > e->line)
        {
            fi->has_multiline = true;
        }

        if (e->sym_id != 0)
        {
            LspSymBucket *sb =
                (LspSymBucket *)u64map_get_ptr(&idx->syms_by_id, e->sym_id);
            if (sb == nullptr)
            {
                sb = arena_push(a, LspSymBucket);
                (void)u64map_put_ptr(&idx->syms_by_id, e->sym_id, sb);
            }
            sb->count++;
        }

        if (e->is_def && e->name.len > 0)
        {
            LspSymBucket *db =
                (LspSymBucket *)strmap_get_ptr(&idx->defs_by_name, e->name);
            if (db == nullptr)
            {
                db = arena_push(a, LspSymBucket);
                (void)strmap_put_ptr(&idx->defs_by_name, e->name, db);
            }
            db->count++;
        }

        if (e->is_def &&
            (e->kind == LSP_SYM_FIELD || e->kind == LSP_SYM_ENUM_VARIANT ||
             (e->kind == LSP_SYM_PROC && e->is_assoc)) &&
            e->owner.len > 0)
        {
            LspSymBucket *mb = (LspSymBucket *)
                strmap_get_ptr(&idx->members_by_owner, e->owner);
            if (mb == nullptr)
            {
                mb = arena_push(a, LspSymBucket);
                (void)strmap_put_ptr(&idx->members_by_owner, e->owner, mb);
            }
            mb->count++;
        }
    }

    // Pass 2: allocate arrays and reset counts
    for (usize i = 0; i < idx->files_by_path.cap; i++)
    {
        if (!idx->files_by_path.slots[i].occupied)
        {
            continue;
        }
        LspFileIndex *fi =
            (LspFileIndex *)(uptr)idx->files_by_path.slots[i].val;
        fi->entries = arena_push_array(a, LspEntry *, fi->count);
        fi->count   = 0;
    }

    for (usize i = 0; i < idx->syms_by_id.cap; i++)
    {
        if (!idx->syms_by_id.slots[i].occupied)
        {
            continue;
        }
        LspSymBucket *sb = (LspSymBucket *)(uptr)idx->syms_by_id.slots[i].val;
        sb->entries      = arena_push_array(a, LspEntry *, sb->count);
        sb->count        = 0;
    }

    for (usize i = 0; i < idx->defs_by_name.cap; i++)
    {
        if (!idx->defs_by_name.slots[i].occupied)
        {
            continue;
        }
        LspSymBucket *db = (LspSymBucket *)(uptr)idx->defs_by_name.slots[i].val;
        db->entries      = arena_push_array(a, LspEntry *, db->count);
        db->count        = 0;
    }

    for (usize i = 0; i < idx->members_by_owner.cap; i++)
    {
        if (!idx->members_by_owner.slots[i].occupied)
        {
            continue;
        }
        LspSymBucket *mb =
            (LspSymBucket *)(uptr)idx->members_by_owner.slots[i].val;
        mb->entries = arena_push_array(a, LspEntry *, mb->count);
        mb->count   = 0;
    }

    // Pass 3: populate per-file, per-sym_id, defs_by_name, and members_by_owner
    for (LspEntry *e = idx->head; e != nullptr; e = e->next)
    {
        LspFileIndex *fi =
            (LspFileIndex *)strmap_get_ptr(&idx->files_by_path, e->path);
        fi->entries[fi->count++] = e;

        if (e->sym_id != 0)
        {
            LspSymBucket *sb =
                (LspSymBucket *)u64map_get_ptr(&idx->syms_by_id, e->sym_id);
            sb->entries[sb->count++] = e;
        }

        if (e->is_def && e->name.len > 0)
        {
            LspSymBucket *db =
                (LspSymBucket *)strmap_get_ptr(&idx->defs_by_name, e->name);
            db->entries[db->count++] = e;
        }

        if (e->is_def &&
            (e->kind == LSP_SYM_FIELD || e->kind == LSP_SYM_ENUM_VARIANT ||
             (e->kind == LSP_SYM_PROC && e->is_assoc)) &&
            e->owner.len > 0)
        {
            LspSymBucket *mb = (LspSymBucket *)
                strmap_get_ptr(&idx->members_by_owner, e->owner);
            mb->entries[mb->count++] = e;
        }
    }

    // Pass 4: sort each file's entries by (line, col, end_line, end_col)
    for (usize i = 0; i < idx->files_by_path.cap; i++)
    {
        if (!idx->files_by_path.slots[i].occupied)
        {
            continue;
        }
        LspFileIndex *fi =
            (LspFileIndex *)(uptr)idx->files_by_path.slots[i].val;
        if (fi->count > 1)
        {
            qsort(
                (void *)fi->entries,
                fi->count,
                sizeof(LspEntry *),
                lsp_entry_cmp
            );
        }
    }

    idx->finalized = true;
}

const LspFileIndex *lsp_index_find_file(const LspIndex *idx, Str path)
{
    if (idx == nullptr || !idx->finalized || idx->files_by_path.len == 0)
    {
        return nullptr;
    }
    return (const LspFileIndex *)strmap_get_ptr(&idx->files_by_path, path);
}

const LspEntry *const *
lsp_index_find_by_sym_id(const LspIndex *idx, u64 sym_id, usize *out_count)
{
    if (out_count != nullptr)
    {
        *out_count = 0;
    }
    if (idx == nullptr || !idx->finalized || sym_id == 0 ||
        idx->syms_by_id.len == 0)
    {
        return nullptr;
    }
    const LspSymBucket *sb =
        (const LspSymBucket *)u64map_get_ptr(&idx->syms_by_id, sym_id);
    if (sb == nullptr || sb->count == 0)
    {
        return nullptr;
    }
    if (out_count != nullptr)
    {
        *out_count = sb->count;
    }
    return (const LspEntry *const *)sb->entries;
}

const LspEntry *const *
lsp_index_find_defs_by_name(const LspIndex *idx, Str name, usize *out_count)
{
    if (out_count != nullptr)
    {
        *out_count = 0;
    }
    if (idx == nullptr || !idx->finalized || name.len == 0 ||
        idx->defs_by_name.len == 0)
    {
        return nullptr;
    }
    const LspSymBucket *sb =
        (const LspSymBucket *)strmap_get_ptr(&idx->defs_by_name, name);
    if (sb == nullptr || sb->count == 0)
    {
        return nullptr;
    }
    if (out_count != nullptr)
    {
        *out_count = sb->count;
    }
    return (const LspEntry *const *)sb->entries;
}

const LspEntry *const *lsp_index_find_members_by_owner(
    const LspIndex *idx,
    Str             owner,
    usize          *out_count
)
{
    if (out_count != nullptr)
    {
        *out_count = 0;
    }
    if (idx == nullptr || !idx->finalized || owner.len == 0 ||
        idx->members_by_owner.len == 0)
    {
        return nullptr;
    }
    const LspSymBucket *sb =
        (const LspSymBucket *)strmap_get_ptr(&idx->members_by_owner, owner);
    if (sb == nullptr || sb->count == 0)
    {
        return nullptr;
    }
    if (out_count != nullptr)
    {
        *out_count = sb->count;
    }
    return (const LspEntry *const *)sb->entries;
}

const LspEntry *
lsp_index_find_at(const LspIndex *idx, Str path, u32 line, u32 col)
{
    const LspFileIndex *fi = lsp_index_find_file(idx, path);
    if (fi == nullptr || fi->count == 0)
    {
        return nullptr;
    }

    // Upper bound: first entry with e->line > line
    usize lo = 0;
    usize hi = fi->count;
    while (lo < hi)
    {
        usize mid = lo + (hi - lo) / 2;
        if (fi->entries[mid]->line <= line)
        {
            lo = mid + 1;
        }
        else
        {
            hi = mid;
        }
    }

    const LspEntry *best          = nullptr;
    u64             best_score    = UINT64_MAX;
    const LspEntry *end_hit       = nullptr;
    u64             end_hit_score = UINT64_MAX;

    for (usize i = lo; i > 0; i--)
    {
        const LspEntry *e = fi->entries[i - 1];
        if (!fi->has_multiline && e->line < line)
        {
            break;
        }
        if (line < e->line || line > e->end_line)
        {
            continue;
        }
        if (line == e->line && col < e->col)
        {
            continue;
        }
        u32 dlines = (e->end_line >= e->line) ? (e->end_line - e->line) : 0;
        u32 dcols  = (e->end_line == e->line && e->end_col >= e->col)
                         ? (e->end_col - e->col)
                         : e->end_col;
        u64 score  = ((u64)dlines << 32) | (u64)dcols;

        if (line == e->end_line && col == e->end_col)
        {
            if (end_hit == nullptr || score < end_hit_score)
            {
                end_hit       = e;
                end_hit_score = score;
            }
            continue;
        }
        if (line == e->end_line && col > e->end_col)
        {
            continue;
        }

        if (best == nullptr || score < best_score)
        {
            best       = e;
            best_score = score;
        }
    }

    return best != nullptr ? best : end_hit;
}

static Str lsp_fmt_proc_hover(Arena *a, const Proc *fn)
{
    StrBuilder sb = sb_init(a);
    if (fn->is_extern)
    {
        sb_append_cstr(&sb, "extern ");
    }
    sb_append_cstr(&sb, "proc ");
    const Param *start_param = fn->params;
    if (fn->is_assoc && fn->recv_kind != RECV_NONE && fn->params != nullptr)
    {
        sb_append_char(&sb, '(');
        sb_append_str(&sb, fn->params->name);
        sb_append_cstr(&sb, ": ");
        sb_append_cstr(&sb, ty_name(fn->params->ty));
        sb_append_cstr(&sb, ") ");
        sb_append_str(&sb, fn->name);
        start_param = fn->params->next;
    }
    else if (fn->is_assoc && fn->owner_name.len > 0)
    {
        sb_append_str(&sb, fn->owner_name);
        sb_append_char(&sb, '.');
        sb_append_str(&sb, fn->name);
    }
    else
    {
        sb_append_str(&sb, fn->name);
    }
    sb_append_char(&sb, '(');
    for (const Param *p = start_param; p != nullptr; p = p->next)
    {
        if (p != start_param)
        {
            sb_append_cstr(&sb, ", ");
        }
        sb_append_str(&sb, p->name);
        sb_append_cstr(&sb, ": ");
        sb_append_cstr(&sb, ty_name(p->ty));
    }
    if (fn->is_variadic)
    {
        if (start_param != nullptr)
        {
            sb_append_cstr(&sb, ", ");
        }
        sb_append_cstr(&sb, "...");
    }
    sb_append_cstr(&sb, "): ");
    sb_append_cstr(&sb, ty_name(fn->ret_ty));
    return sb_as_str(&sb);
}

static Str lsp_fmt_sym_hover(Arena *a, const Symbol *sym)
{
    StrBuilder sb = sb_init(a);
    if (sym->is_param)
    {
        sb_append_cstr(&sb, "(param) ");
    }
    else if (sym->is_const)
    {
        sb_append_cstr(&sb, "const ");
    }
    else if (sym->is_mut)
    {
        sb_append_cstr(&sb, "mut ");
    }
    else
    {
        sb_append_cstr(&sb, "let ");
    }
    sb_append_str(&sb, sym->name);
    sb_append_cstr(&sb, ": ");
    sb_append_cstr(&sb, ty_name(sym->ty));
    if (sym->is_const && sym->has_const_val)
    {
        sb_append_fmt(&sb, " = %lld", (long long)sym->const_val);
    }
    else if (sym->is_const && sym->has_const_str)
    {
        sb_append_cstr(&sb, " = ");
        usize show = sym->const_str.len <= 48 ? sym->const_str.len : 48;
        sb_append_escaped_cstr(&sb, str_take(sym->const_str, show));
        if (sym->const_str.len > 48)
        {
            sb_append_cstr(&sb, "...");
        }
    }
    return sb_as_str(&sb);
}

static Str lsp_fmt_type_hover(Arena *a, const Type *ty, const TypeEntry *te)
{
    StrBuilder sb = sb_init(a);
    if (te != nullptr && te->kind == TY_DECL_ALIAS)
    {
        sb_append_cstr(&sb, "type ");
        sb_append_str(&sb, te->name);
        sb_append_cstr(&sb, " = ");
        sb_append_cstr(&sb, ty_name(ty));
        return sb_as_str(&sb);
    }
    if (ty == nullptr)
    {
        return STR_EMPTY;
    }
    if (ty->kind == TY_STRUCT || ty->kind == TY_UNION)
    {
        sb_append_cstr(&sb, ty->kind == TY_UNION ? "union " : "struct ");
        sb_append_cstr(&sb, ty->name);
        if (ty->is_opaque)
        {
            sb_append_char(&sb, ';');
            return sb_as_str(&sb);
        }
        sb_append_cstr(&sb, " {\n");
        for (const StructField *sf = ty->fields; sf != nullptr; sf = sf->next)
        {
            sb_append_cstr(&sb, "    ");
            sb_append_str(&sb, sf->name);
            sb_append_cstr(&sb, ": ");
            sb_append_cstr(&sb, ty_name(sf->ty));
            sb_append_cstr(&sb, ";\n");
        }
        sb_append_char(&sb, '}');
        return sb_as_str(&sb);
    }
    if (ty->kind == TY_ENUM)
    {
        sb_append_cstr(&sb, "enum ");
        sb_append_cstr(&sb, ty->name);
        if (ty->is_error)
        {
            sb_append_cstr(&sb, " : error");
        }
        else if (ty->base != nullptr)
        {
            sb_append_cstr(&sb, " : ");
            sb_append_cstr(&sb, ty_name(ty->base));
        }
        sb_append_cstr(&sb, " {\n");
        for (const EnumVariant *v = ty->variants; v != nullptr; v = v->next)
        {
            sb_append_cstr(&sb, "    ");
            sb_append_str(&sb, v->name);
            sb_append_fmt(&sb, " = %lld,\n", (long long)v->val);
        }
        sb_append_char(&sb, '}');
        return sb_as_str(&sb);
    }
    sb_append_cstr(&sb, ty_name(ty));
    return sb_as_str(&sb);
}

static LspSymKind lsp_kind_for_type_entry(const TypeEntry *te, const Type *ty)
{
    if (te != nullptr && te->kind == TY_DECL_ALIAS)
    {
        return LSP_SYM_ALIAS;
    }
    if (ty != nullptr && ty->kind == TY_UNION)
    {
        return LSP_SYM_UNION;
    }
    if (ty != nullptr && ty->kind == TY_ENUM)
    {
        return LSP_SYM_ENUM;
    }
    return LSP_SYM_STRUCT;
}

static void lsp_sb_append_type_expr(StrBuilder *sb, const TypeExpr *te);

static void lsp_sb_append_span_text(StrBuilder *sb, Span sp)
{
    if (sp.loc != nullptr && sp.len > 0)
    {
        sb_append_bytes(sb, sp.loc, sp.len);
    }
}

static void lsp_sb_append_gen_params(StrBuilder *sb, const GenericParam *gp)
{
    sb_append_char(sb, '(');
    for (const GenericParam *p = gp; p != nullptr; p = p->next)
    {
        if (p != gp)
        {
            sb_append_cstr(sb, ", ");
        }
        sb_append_char(sb, '$');
        sb_append_str(sb, p->name);
        if (p->is_const)
        {
            sb_append_cstr(sb, ": ");
            lsp_sb_append_type_expr(sb, p->type_expr);
            if (p->default_expr != nullptr)
            {
                sb_append_cstr(sb, " = ");
                lsp_sb_append_span_text(sb, p->default_expr->span);
            }
        }
        else if (p->default_type != nullptr)
        {
            sb_append_cstr(sb, " = ");
            lsp_sb_append_type_expr(sb, p->default_type);
        }
    }
    sb_append_char(sb, ')');
}

static void lsp_sb_append_where(StrBuilder *sb, const Node *wc)
{
    if (wc == nullptr)
    {
        return;
    }
    sb_append_cstr(sb, " where ");
    for (const Node *c = wc; c != nullptr; c = c->next)
    {
        if (c != wc)
        {
            sb_append_cstr(sb, ", ");
        }
        lsp_sb_append_span_text(sb, c->span);
    }
}

static void lsp_sb_append_type_expr(StrBuilder *sb, const TypeExpr *te)
{
    if (te == nullptr)
    {
        sb_append_cstr(sb, "void");
        return;
    }
    switch (te->kind)
    {
        case TYE_NAME:
            if (te->mod_name.len > 0)
            {
                sb_append_str(sb, te->mod_name);
                sb_append_char(sb, '.');
            }
            sb_append_str(sb, te->name);
            return;
        case TYE_GENERIC_PARAM:
            sb_append_char(sb, '$');
            sb_append_str(sb, te->name);
            return;
        case TYE_GENERIC_INST:
            if (te->mod_name.len > 0)
            {
                sb_append_str(sb, te->mod_name);
                sb_append_char(sb, '.');
            }
            sb_append_str(sb, te->name);
            sb_append_char(sb, '(');
            for (const TypeArg *a = te->type_args; a != nullptr; a = a->next)
            {
                if (a != te->type_args)
                {
                    sb_append_cstr(sb, ", ");
                }
                if (a->type_expr != nullptr)
                {
                    lsp_sb_append_type_expr(sb, a->type_expr);
                }
                else if (a->expr != nullptr)
                {
                    lsp_sb_append_span_text(sb, a->expr->span);
                }
            }
            sb_append_char(sb, ')');
            return;
        case TYE_PTR:
            sb_append_cstr(sb, te->is_mut ? "*mut " : "*");
            lsp_sb_append_type_expr(sb, te->inner);
            return;
        case TYE_MPTR:
            sb_append_cstr(sb, te->is_mut ? "[*]mut " : "[*]");
            lsp_sb_append_type_expr(sb, te->inner);
            return;
        case TYE_REF:
            sb_append_cstr(sb, te->is_mut ? "&mut " : "&");
            lsp_sb_append_type_expr(sb, te->inner);
            return;
        case TYE_SLICE:
            sb_append_cstr(sb, te->is_mut ? "[]mut " : "[]");
            lsp_sb_append_type_expr(sb, te->inner);
            return;
        case TYE_ARRAY:
            sb_append_char(sb, '[');
            if (te->len_expr != nullptr)
            {
                lsp_sb_append_span_text(sb, te->len_expr->span);
            }
            sb_append_char(sb, ']');
            lsp_sb_append_type_expr(sb, te->inner);
            return;
        case TYE_ERR_UNION:
            lsp_sb_append_type_expr(sb, te->err_type);
            sb_append_char(sb, '!');
            lsp_sb_append_type_expr(sb, te->inner);
            return;
        case TYE_FN:
            sb_append_cstr(sb, "proc(");
            for (const Param *p = te->params; p != nullptr; p = p->next)
            {
                if (p != te->params)
                {
                    sb_append_cstr(sb, ", ");
                }
                sb_append_str(sb, p->name);
                sb_append_cstr(sb, ": ");
                lsp_sb_append_type_expr(sb, p->type_expr);
            }
            if (te->is_variadic)
            {
                if (te->params != nullptr)
                {
                    sb_append_cstr(sb, ", ");
                }
                sb_append_cstr(sb, "...");
            }
            sb_append_cstr(sb, "): ");
            lsp_sb_append_type_expr(sb, te->inner);
            return;
    }
}

static Str lsp_fmt_generic_proc_hover(Arena *a, const Proc *fn)
{
    StrBuilder sb = sb_init(a);
    sb_append_cstr(&sb, "proc ");
    const Param *start_param = fn->params;
    if (fn->is_assoc && fn->recv_kind != RECV_NONE && fn->params != nullptr)
    {
        sb_append_char(&sb, '(');
        sb_append_str(&sb, fn->params->name);
        sb_append_cstr(&sb, ": ");
        lsp_sb_append_type_expr(&sb, fn->params->type_expr);
        sb_append_cstr(&sb, ") ");
        sb_append_str(&sb, fn->name);
        start_param = fn->params->next;
    }
    else if (fn->is_assoc && fn->owner_name.len > 0)
    {
        sb_append_str(&sb, fn->owner_name);
        lsp_sb_append_gen_params(&sb, fn->owner_gen_params);
        sb_append_char(&sb, '.');
        sb_append_str(&sb, fn->name);
    }
    else
    {
        sb_append_str(&sb, fn->name);
    }
    sb_append_char(&sb, '(');
    for (const Param *p = start_param; p != nullptr; p = p->next)
    {
        if (p != start_param)
        {
            sb_append_cstr(&sb, ", ");
        }
        if (p->is_type_param)
        {
            sb_append_char(&sb, '$');
            sb_append_str(&sb, p->name);
        }
        else if (p->is_const_param)
        {
            sb_append_char(&sb, '$');
            sb_append_str(&sb, p->name);
            sb_append_cstr(&sb, ": ");
            lsp_sb_append_type_expr(&sb, p->type_expr);
        }
        else
        {
            sb_append_str(&sb, p->name);
            sb_append_cstr(&sb, ": ");
            if (p->is_pack)
            {
                sb_append_cstr(&sb, "...");
            }
            lsp_sb_append_type_expr(&sb, p->type_expr);
        }
    }
    if (fn->is_variadic)
    {
        if (start_param != nullptr)
        {
            sb_append_cstr(&sb, ", ");
        }
        sb_append_cstr(&sb, "...");
    }
    sb_append_cstr(&sb, "): ");
    lsp_sb_append_type_expr(&sb, fn->ret_type_expr);
    lsp_sb_append_where(&sb, fn->where_clauses);
    return sb_as_str(&sb);
}

static Str lsp_fmt_generic_const_hover(Arena *a, const Node *decl)
{
    StrBuilder sb = sb_init(a);
    sb_append_cstr(&sb, "const ");
    sb_append_str(&sb, decl->name);
    lsp_sb_append_gen_params(&sb, decl->gen_params);
    if (decl->type_expr != nullptr)
    {
        sb_append_cstr(&sb, ": ");
        lsp_sb_append_type_expr(&sb, decl->type_expr);
    }
    return sb_as_str(&sb);
}

static Str lsp_fmt_generic_type_entry_hover(Arena *a, const TypeEntry *entry)
{
    StrBuilder sb = sb_init(a);
    switch (entry->kind)
    {
        case TY_DECL_STRUCT:
            {
                const StructDecl *sd = entry->struct_decl;
                sb_append_cstr(&sb, sd->is_union ? "union " : "struct ");
                sb_append_str(&sb, sd->name);
                lsp_sb_append_gen_params(&sb, sd->gen_params);
                lsp_sb_append_where(&sb, sd->where_clauses);
                sb_append_cstr(&sb, " {\n");
                for (const FieldDecl *fd = sd->fields; fd != nullptr;
                     fd                  = fd->next)
                {
                    sb_append_cstr(&sb, "    ");
                    sb_append_str(&sb, fd->name);
                    sb_append_cstr(&sb, ": ");
                    lsp_sb_append_type_expr(&sb, fd->type_expr);
                    sb_append_cstr(&sb, ";\n");
                }
                sb_append_char(&sb, '}');
                return sb_as_str(&sb);
            }
        case TY_DECL_ENUM:
            {
                const EnumDecl *ed = entry->enum_decl;
                sb_append_cstr(&sb, "enum ");
                sb_append_str(&sb, ed->name);
                lsp_sb_append_gen_params(&sb, ed->gen_params);
                if (ed->backing_type != nullptr)
                {
                    sb_append_cstr(&sb, " : ");
                    lsp_sb_append_type_expr(&sb, ed->backing_type);
                }
                lsp_sb_append_where(&sb, ed->where_clauses);
                sb_append_cstr(&sb, " {\n");
                for (const VariantDecl *vd = ed->variants; vd != nullptr;
                     vd                    = vd->next)
                {
                    sb_append_cstr(&sb, "    ");
                    sb_append_str(&sb, vd->name);
                    sb_append_cstr(&sb, ",\n");
                }
                sb_append_char(&sb, '}');
                return sb_as_str(&sb);
            }
        case TY_DECL_ALIAS:
            {
                const TypeAliasDecl *td = entry->alias_decl;
                sb_append_cstr(&sb, "type ");
                sb_append_str(&sb, td->name);
                lsp_sb_append_gen_params(&sb, td->gen_params);
                lsp_sb_append_where(&sb, td->where_clauses);
                sb_append_cstr(&sb, " = ");
                lsp_sb_append_type_expr(&sb, td->target);
                return sb_as_str(&sb);
            }
    }
    return STR_EMPTY;
}

static void lsp_record_gen_params(const GenericParam *gp)
{
    if (g_lsp_index == nullptr)
    {
        return;
    }
    for (const GenericParam *p = gp; p != nullptr; p = p->next)
    {
        StrBuilder hsb = sb_init(g_lsp_index->arena);
        sb_append_cstr(
            &hsb,
            p->is_const ? "(const generic) $" : "(type param) $"
        );
        sb_append_str(&hsb, p->name);
        if (p->is_const && p->type_expr != nullptr)
        {
            sb_append_cstr(&hsb, ": ");
            lsp_sb_append_type_expr(&hsb, p->type_expr);
        }
        Span psp = span_make(p->name.ptr, (u32)p->name.len);
        (void)lsp_record_typed(
            LSP_SYM_TYPE_PARAM,
            true,
            false,
            p->name,
            STR_EMPTY,
            nullptr,
            psp,
            psp,
            sb_as_str(&hsb),
            STR_EMPTY
        );
    }
}

static void lsp_record_type_expr_gen_params(const TypeExpr *te)
{
    if (g_lsp_index == nullptr || te == nullptr)
    {
        return;
    }
    switch (te->kind)
    {
        case TYE_GENERIC_PARAM:
            {
                StrBuilder hsb = sb_init(g_lsp_index->arena);
                sb_append_cstr(&hsb, "(type param) $");
                sb_append_str(&hsb, te->name);
                Span sp = span_make(te->name.ptr, (u32)te->name.len);
                (void)lsp_record_typed(
                    LSP_SYM_TYPE_PARAM,
                    false,
                    false,
                    te->name,
                    STR_EMPTY,
                    nullptr,
                    sp,
                    sp,
                    sb_as_str(&hsb),
                    STR_EMPTY
                );
                return;
            }
        case TYE_GENERIC_INST:
            for (const TypeArg *a = te->type_args; a != nullptr; a = a->next)
            {
                lsp_record_type_expr_gen_params(a->type_expr);
            }
            return;
        case TYE_PTR:
        case TYE_MPTR:
        case TYE_REF:
        case TYE_SLICE:
        case TYE_ARRAY:
            lsp_record_type_expr_gen_params(te->inner);
            return;
        case TYE_ERR_UNION:
            lsp_record_type_expr_gen_params(te->err_type);
            lsp_record_type_expr_gen_params(te->inner);
            return;
        case TYE_FN:
            for (const Param *p = te->params; p != nullptr; p = p->next)
            {
                lsp_record_type_expr_gen_params(p->type_expr);
            }
            lsp_record_type_expr_gen_params(te->inner);
            return;
        case TYE_NAME:
            return;
    }
}

static bool
is_vis_allowed(const ModInfo *user_mod, const ModInfo *def_mod, Visibility vis)
{
    if (user_mod == def_mod)
    {
        return true;
    }
    if (vis == VIS_PUB)
    {
        return true;
    }
    if (vis == VIS_PKG && user_mod->mod->pkg == def_mod->mod->pkg)
    {
        return true;
    }
    return false;
}

static bool
field_is_visible(const SemaCtx *ctx, const Type *st_ty, const StructField *sf)
{
    if (st_ty->owner_mod_id == 0 ||
        ctx->cur_mod->mod->id == st_ty->owner_mod_id)
    {
        return true;
    }
    if (sf->vis == VIS_PUB)
    {
        return true;
    }
    if (sf->vis == VIS_PKG && ctx->cur_mod->mod->pkg == st_ty->owner_pkg)
    {
        return true;
    }
    return false;
}

static void check_field_visible(
    const SemaCtx     *ctx,
    const Type        *st_ty,
    const StructField *sf,
    Span               span
)
{
    if (field_is_visible(ctx, st_ty, sf))
    {
        return;
    }

    char title_buf[128] = {};
    (void)snprintf(
        title_buf,
        sizeof(title_buf),
        "field '" STR_FMT "' of struct '%s' is %s",
        STR_ARG(sf->name),
        ty_name(st_ty),
        sf->vis == VIS_PKG ? "package-private ('pkg')" : "private"
    );
    Diag d = {
        .stage       = DIAG_SEMA,
        .title       = title_buf,
        .primary     = span,
        .primary_msg = "inaccessible struct field",
        .help        = "mark the field 'pub' in the struct definition to "
                       "expose it",
    };
    diag_emit(&d);
}

static ModInfo *find_mod_info(const SemaCtx *ctx, const Module *mod)
{
    if (mod == nullptr)
    {
        return nullptr;
    }
    return (ModInfo *)u64map_get_ptr(&ctx->mod_by_ptr, (u64)(uptr)mod);
}

static ExportEntry *lookup_mod_export(
    const SemaCtx *ctx,
    const ModInfo *target,
    Str            name,
    Span           use_span
)
{
    ExportEntry *exp = (ExportEntry *)strmap_get_ptr(&target->exports, name);
    if (exp != nullptr && exp->is_ambiguous)
    {
        char title_buf[512] = {};
        (void)snprintf(
            title_buf,
            sizeof(title_buf),
            "ambiguous glob-imported symbol '" STR_FMT "' in module '" STR_FMT
            "'",
            STR_ARG(name),
            STR_ARG(target->mod->path)
        );
        Diag d = {
            .stage       = DIAG_SEMA,
            .title       = title_buf,
            .primary     = use_span,
            .primary_msg = "multiple wildcard re-exports provide this symbol",
            .help        = "re-export or import the desired symbol explicitly",
        };
        diag_emit(&d);
    }
    if (exp == nullptr)
    {
        if (strmap_get_ptr(&target->namespaces, name) != nullptr)
        {
            char title_buf[512] = {};
            (void)snprintf(
                title_buf,
                sizeof(title_buf),
                "submodule '" STR_FMT "' in module '" STR_FMT "' is private",
                STR_ARG(name),
                STR_ARG(target->mod->path)
            );
            Diag d = {
                .stage       = DIAG_SEMA,
                .title       = title_buf,
                .primary     = use_span,
                .primary_msg = "cannot access private imported submodule",
                .help        = "import the submodule directly or add 'pub' to "
                               "its import to re-export it",
            };
            diag_emit(&d);
        }
        char title_buf[512] = {};
        (void)snprintf(
            title_buf,
            sizeof(title_buf),
            "symbol '" STR_FMT "' not found in module '" STR_FMT "'",
            STR_ARG(name),
            STR_ARG(target->mod->path)
        );
        Diag d = {
            .stage       = DIAG_SEMA,
            .title       = title_buf,
            .primary     = use_span,
            .primary_msg = "unknown exported symbol",
        };
        diag_emit(&d);
    }

    if (!is_vis_allowed(ctx->cur_mod, exp->source_mod, exp->vis))
    {
        char title_buf[512] = {};
        (void)snprintf(
            title_buf,
            sizeof(title_buf),
            "symbol '" STR_FMT "' in module '" STR_FMT "' is %s",
            STR_ARG(name),
            STR_ARG(target->mod->path),
            exp->vis == VIS_PKG ? "package-private ('pkg')" : "private"
        );
        Diag d = {
            .stage         = DIAG_SEMA,
            .title         = title_buf,
            .primary       = use_span,
            .primary_msg   = "cannot access non-public symbol",
            .secondary     = exp->span,
            .secondary_msg = "declared here",
            .help          = "add 'pub' to make it visible across modules",
        };
        diag_emit(&d);
    }

    return exp;
}

// Resolves a dot-separated namespace path (e.g. "std.mem") starting from
// `ctx->cur_mod->namespaces`. Returns nullptr if the root segment is not a
// bound namespace.
enum
{
    GLOB_NS_TYPE      = 1U << 0,
    GLOB_NS_PROC      = 1U << 1,
    GLOB_NS_GLOBAL    = 1U << 2,
    GLOB_NS_NAMESPACE = 1U << 3,
};

static bool mod_has_glob_bit(const StrMap *map, Str name, u32 bit)
{
    u64 v = 0;
    return strmap_get(map, name, &v) && ((v & (u64)bit) != 0);
}

static void mod_set_glob_bit(StrMap *map, Str name, u32 bit)
{
    u64 v = 0;
    (void)strmap_get(map, name, &v);
    strmap_put(map, name, v | (u64)bit);
}

static void mod_clear_glob_bit(StrMap *map, Str name, u32 bit)
{
    u64 v = 0;
    if (strmap_get(map, name, &v))
    {
        strmap_put(map, name, v & ~(u64)bit);
    }
}

static void
check_not_glob_ambiguous(const ModInfo *mi, Str name, u32 ns_bit, Span use_span)
{
    if (mi != nullptr && mod_has_glob_bit(&mi->glob_ambiguous, name, ns_bit))
    {
        char title_buf[512] = {};
        (void)snprintf(
            title_buf,
            sizeof(title_buf),
            "ambiguous glob-imported symbol '" STR_FMT "'",
            STR_ARG(name)
        );
        Diag d = {
            .stage       = DIAG_SEMA,
            .title       = title_buf,
            .primary     = use_span,
            .primary_msg = "multiple wildcard imports export this name",
            .help        = "import the symbol explicitly or qualify it with a "
                           "module namespace",
        };
        diag_emit(&d);
    }
}

static ModInfo *
resolve_namespace_path(const SemaCtx *ctx, Str dotted_ns, Span span)
{
    if (dotted_ns.len == 0)
    {
        return nullptr;
    }

    const char *p   = dotted_ns.ptr;
    const char *end = dotted_ns.ptr + dotted_ns.len;
    const char *dot = p;
    while (dot < end && *dot != '.')
    {
        dot++;
    }

    Str      first = str_from_parts(p, (usize)(dot - p));
    ModInfo *cur = (ModInfo *)strmap_get_ptr(&ctx->cur_mod->namespaces, first);
    if (cur != nullptr)
    {
        check_not_glob_ambiguous(ctx->cur_mod, first, GLOB_NS_NAMESPACE, span);
    }
    if (cur == nullptr)
    {
        return nullptr;
    }

    while (dot < end)
    {
        p   = dot + 1;
        dot = p;
        while (dot < end && *dot != '.')
        {
            dot++;
        }
        Str          seg = str_from_parts(p, (usize)(dot - p));
        ExportEntry *exp = lookup_mod_export(ctx, cur, seg, span);
        if (exp->kind != EXP_NAMESPACE)
        {
            Diag d = {
                .stage       = DIAG_SEMA,
                .primary     = span,
                .primary_msg = "expected a module namespace",
            };
            diag_emit(&d);
        }
        cur = exp->ns_mod;
    }

    return cur;
}

static Symbol *scope_lookup(Scope *scope, Str name);

// Resolves an expression chain (`std` or `std.io`) to a ModInfo* if it refers
// to a bound module namespace (and not a local variable). Also records LSP
// namespace spans for hover & go-to-definition.
static ModInfo *
resolve_namespace_expr(const SemaCtx *ctx, Scope *scope, const Node *expr)
{
    if (expr == nullptr)
    {
        return nullptr;
    }
    if (expr->kind == ND_IDENT)
    {
        if (scope_lookup(scope, expr->name) != nullptr)
        {
            return nullptr;
        }
        ModInfo *ns =
            (ModInfo *)strmap_get_ptr(&ctx->cur_mod->namespaces, expr->name);
        if (ns != nullptr)
        {
            check_not_glob_ambiguous(
                ctx->cur_mod,
                expr->name,
                GLOB_NS_NAMESPACE,
                expr->span
            );
        }
        if (ns != nullptr && g_lsp_index != nullptr)
        {
            lsp_record_module_ref(
                expr->name,
                expr->span,
                ns->mod->canon_path,
                ns->mod->ast.doc
            );
        }
        return ns;
    }
    if (expr->kind == ND_FIELD)
    {
        ModInfo *parent = resolve_namespace_expr(ctx, scope, expr->lhs);
        if (parent == nullptr)
        {
            return nullptr;
        }
        ExportEntry *exp =
            (ExportEntry *)strmap_get_ptr(&parent->exports, expr->name);
        if (exp == nullptr || exp->kind != EXP_NAMESPACE)
        {
            return nullptr;
        }
        if (!is_vis_allowed(ctx->cur_mod, exp->source_mod, exp->vis))
        {
            (void)lookup_mod_export(ctx, parent, expr->name, expr->span);
        }
        if (g_lsp_index != nullptr)
        {
            lsp_record_module_ref(
                expr->name,
                span_make(expr->name.ptr, (u32)expr->name.len),
                exp->ns_mod->mod->canon_path,
                exp->ns_mod->mod->ast.doc
            );
        }
        return exp->ns_mod;
    }
    return nullptr;
}

static Str make_mangled_name(Arena *arena, u32 mod_id, Str name)
{
    StrBuilder sb = sb_init(arena);
    sb_append_fmt(&sb, "tnc_m%u__", mod_id);
    sb_append_str(&sb, name);
    return sb_to_str(&sb, arena);
}

static Type *intern_array_type(SemaCtx *ctx, Type *elem, usize len)
{
    for (TypeList *tl = ctx->anon_types_head; tl != nullptr; tl = tl->next)
    {
        if (tl->ty->kind == TY_ARRAY && tl->ty->array_len == len &&
            ty_eq(tl->ty->base, elem))
        {
            return tl->ty;
        }
    }

    u32   id = ++ctx->next_anon_id;
    Type *ty = ty_make_array(ctx->arena, elem, len, id);

    TypeList *node = arena_push(ctx->arena, TypeList);
    node->next     = nullptr;
    node->ty       = ty;
    if (ctx->anon_types_tail == nullptr)
    {
        ctx->anon_types_head = node;
        ctx->anon_types_tail = node;
    }
    else
    {
        ctx->anon_types_tail->next = node;
        ctx->anon_types_tail       = node;
    }
    return ty;
}

static Type *intern_slice_type(SemaCtx *ctx, Type *elem, bool is_mut)
{
    for (TypeList *tl = ctx->anon_types_head; tl != nullptr; tl = tl->next)
    {
        if (tl->ty->kind == TY_SLICE && tl->ty->is_mut == is_mut &&
            ty_eq(tl->ty->base, elem))
        {
            return tl->ty;
        }
    }

    u32   id = ++ctx->next_anon_id;
    Type *ty = ty_make_slice(ctx->arena, elem, is_mut, id);

    TypeList *node = arena_push(ctx->arena, TypeList);
    node->next     = nullptr;
    node->ty       = ty;
    if (ctx->anon_types_tail == nullptr)
    {
        ctx->anon_types_head = node;
        ctx->anon_types_tail = node;
    }
    else
    {
        ctx->anon_types_tail->next = node;
        ctx->anon_types_tail       = node;
    }
    return ty;
}

static Type *intern_err_union_type(SemaCtx *ctx, Type *err_ty, Type *ok_ty)
{
    for (TypeList *tl = ctx->anon_types_head; tl != nullptr; tl = tl->next)
    {
        if (tl->ty->kind == TY_ERR_UNION && ty_eq(tl->ty->err_ty, err_ty) &&
            ty_eq(tl->ty->base, ok_ty))
        {
            return tl->ty;
        }
    }

    u32   id = ++ctx->next_anon_id;
    Type *ty = ty_make_err_union(ctx->arena, err_ty, ok_ty, id);

    TypeList *node = arena_push(ctx->arena, TypeList);
    node->next     = nullptr;
    node->ty       = ty;
    if (ctx->anon_types_tail == nullptr)
    {
        ctx->anon_types_head = node;
        ctx->anon_types_tail = node;
    }
    else
    {
        ctx->anon_types_tail->next = node;
        ctx->anon_types_tail       = node;
    }
    return ty;
}

static Type *
intern_fn_type(SemaCtx *ctx, TypeList *params, Type *ret, bool is_variadic)
{
    for (TypeList *tl = ctx->anon_types_head; tl != nullptr; tl = tl->next)
    {
        if (tl->ty->kind != TY_FN || tl->ty->is_variadic != is_variadic ||
            !ty_eq(tl->ty->base, ret))
        {
            continue;
        }
        const TypeList *pa = tl->ty->params;
        const TypeList *pb = params;
        bool            eq = true;
        while (pa != nullptr && pb != nullptr)
        {
            if (!ty_eq(pa->ty, pb->ty))
            {
                eq = false;
                break;
            }
            pa = pa->next;
            pb = pb->next;
        }
        if (eq && pa == nullptr && pb == nullptr)
        {
            return tl->ty;
        }
    }

    u32   id = ++ctx->next_anon_id;
    Type *ty = ty_make_fn(ctx->arena, params, ret, is_variadic, id);

    TypeList *node = arena_push(ctx->arena, TypeList);
    node->next     = nullptr;
    node->ty       = ty;
    if (ctx->anon_types_tail == nullptr)
    {
        ctx->anon_types_head = node;
        ctx->anon_types_tail = node;
    }
    else
    {
        ctx->anon_types_tail->next = node;
        ctx->anon_types_tail       = node;
    }
    return ty;
}

static void check_not_opaque(const Type *ty, Span span, const char *ctx_msg)
{
    if (ty == nullptr)
    {
        return;
    }
    if (ty->kind == TY_ARRAY || ty->kind == TY_ERR_UNION)
    {
        check_not_opaque(ty->base, span, ctx_msg);
        return;
    }
    if (ty->kind == TY_STRUCT && ty->is_opaque)
    {
        char title_buf[128] = {};
        (void)snprintf(
            title_buf,
            sizeof(title_buf),
            "opaque struct '%s' cannot be used %s",
            ty_name(ty),
            ctx_msg
        );
        Diag d = {
            .stage       = DIAG_TYPE,
            .title       = title_buf,
            .primary     = span,
            .primary_msg = "incomplete opaque C type",
            .help        = "opaque structs can only be used behind pointers "
                           "('*T' or '*mut T')",
        };
        diag_emit(&d);
    }
}

// Creates a new lexical scope chained to `parent` (nullptr for proc root).
static Scope scope_create(Arena *arena, Scope *parent)
{
    return (Scope){
        .parent  = parent,
        .arena   = arena,
        .symbols = strmap_init(arena),
    };
}

// Looks up a symbol in `scope` only (used to detect same-scope redeclaration).
static Symbol *scope_lookup_local(Scope *scope, Str name)
{
    return (Symbol *)strmap_get_ptr(&scope->symbols, name);
}

// Walks lexical scopes from innermost to outermost looking for `name`.
static Symbol *scope_lookup(Scope *scope, Str name)
{
    for (Scope *s = scope; s != nullptr; s = s->parent)
    {
        Symbol *sym = (Symbol *)strmap_get_ptr(&s->symbols, name);
        if (sym != nullptr)
        {
            return sym;
        }
    }
    return nullptr;
}

// Inserts `sym` into `scope`, emitting a diagnostic with secondary span on
// collision.
static void scope_define_or_error(Scope *scope, Symbol *sym)
{
    Symbol *existing = scope_lookup_local(scope, sym->name);
    if (existing != nullptr)
    {
        Diag d = {
            .stage         = DIAG_SEMA,
            .primary       = sym->span,
            .primary_msg   = "redeclaration of variable",
            .secondary     = existing->span,
            .secondary_msg = "previously declared here",
            .expected      = "a unique name in this scope",
        };
        diag_emit(&d);
    }

    strmap_put_ptr(&scope->symbols, sym->name, sym);
}

// === type checking helpers ===

// Checks whether an integer literal with unsigned magnitude `mag` and optional
// unary minus `is_neg` fits within target integer type `ty`.
static bool int_lit_fits_in_type(u64 mag, bool is_neg, const Type *ty)
{
    if (ty == nullptr)
    {
        return false;
    }

    if (is_neg)
    {
        if (mag == 0)
        {
            return ty_is_integer(ty);
        }

        switch (ty->kind)
        {
            case TY_I8:
                return mag <= 128ULL;
            case TY_I16:
                return mag <= 32768ULL;
            case TY_I32:
                return mag <= 2147483648ULL;
            case TY_I64:
            case TY_ISIZE:
                return mag <= 9223372036854775808ULL;
            default:
                return false;
        }
    }

    switch (ty->kind)
    {
        case TY_I8:
            return mag <= (u64)INT8_MAX;
        case TY_I16:
            return mag <= (u64)INT16_MAX;
        case TY_I32:
            return mag <= (u64)INT32_MAX;
        case TY_I64:
        case TY_ISIZE:
            return mag <= (u64)INT64_MAX;
        case TY_U8:
        case TY_CHAR:
            return mag <= (u64)UINT8_MAX;
        case TY_U16:
            return mag <= (u64)UINT16_MAX;
        case TY_U32:
            return mag <= (u64)UINT32_MAX;
        case TY_U64:
        case TY_USIZE:
            return true;
        default:
            return false;
    }
}

// Extracts unsigned magnitude and sign if `node` is `ND_NUM`, `ND_POS(ND_NUM)`,
// or `ND_NEG(ND_NUM)`.
static bool as_int_literal(const Node *node, u64 *out_mag, bool *out_neg)
{
    if (node == nullptr)
    {
        return false;
    }
    if (node->kind == ND_NUM)
    {
        *out_mag = (u64)node->val;
        *out_neg = false;
        return true;
    }
    if ((node->kind == ND_NEG || node->kind == ND_POS) &&
        node->lhs != nullptr && node->lhs->kind == ND_NUM)
    {
        *out_mag = (u64)node->lhs->val;
        *out_neg = node->kind == ND_NEG;
        return true;
    }
    return false;
}

// Sets the resolved type on a literal (and its inner node if wrapped in
// ND_POS/ND_NEG) so codegen emits matching C suffixes (e.g. `-2.5f`, `-42LL`).
static bool is_untyped_int_expr(const Node *node)
{
    if (node == nullptr)
    {
        return false;
    }
    switch (node->kind)
    {
        case ND_NUM:
            return true;
        case ND_POS:
        case ND_NEG:
        case ND_BITNOT:
            return is_untyped_int_expr(node->lhs);
        case ND_ADD:
        case ND_SUB:
        case ND_MUL:
        case ND_DIV:
        case ND_MOD:
        case ND_BITAND:
        case ND_BITXOR:
        case ND_BITOR:
        case ND_SHL:
        case ND_SHR:
            return is_untyped_int_expr(node->lhs) &&
                   is_untyped_int_expr(node->rhs);
        default:
            return false;
    }
}

static bool is_untyped_float_expr(const Node *node)
{
    if (node == nullptr)
    {
        return false;
    }
    switch (node->kind)
    {
        case ND_FLOAT:
            return true;
        case ND_POS:
        case ND_NEG:
            return is_untyped_float_expr(node->lhs);
        case ND_ADD:
        case ND_SUB:
        case ND_MUL:
        case ND_DIV:
            return is_untyped_float_expr(node->lhs) &&
                   is_untyped_float_expr(node->rhs);
        default:
            return false;
    }
}

static bool mag_neg_to_i64(u64 mag, bool neg, i64 *out)
{
    if (!neg)
    {
        if (mag > (u64)INT64_MAX)
        {
            return false;
        }
        *out = (i64)mag;
        return true;
    }
    if (mag == (u64)INT64_MAX + 1ULL)
    {
        *out = INT64_MIN;
        return true;
    }
    if (mag > (u64)INT64_MAX)
    {
        return false;
    }
    *out = -(i64)mag;
    return true;
}

static void i64_to_mag_neg(i64 v, u64 *out_mag, bool *out_neg)
{
    if (v >= 0)
    {
        *out_mag = (u64)v;
        *out_neg = false;
    }
    else if (v == INT64_MIN)
    {
        *out_mag = (u64)INT64_MAX + 1ULL;
        *out_neg = true;
    }
    else
    {
        *out_mag = (u64)(-v);
        *out_neg = true;
    }
}

static bool eval_untyped_int_mag(const Node *node, u64 *out_mag, bool *out_neg)
{
    if (node == nullptr)
    {
        return false;
    }
    switch (node->kind)
    {
        case ND_NUM:
            *out_mag = (u64)node->val;
            *out_neg = false;
            return true;
        case ND_POS:
            return eval_untyped_int_mag(node->lhs, out_mag, out_neg);
        case ND_NEG:
            if (!eval_untyped_int_mag(node->lhs, out_mag, out_neg))
            {
                return false;
            }
            if (*out_mag == 0)
            {
                *out_neg = false;
            }
            else
            {
                *out_neg = !*out_neg;
            }
            return true;
        case ND_BITNOT:
            {
                u64  mag = 0;
                bool neg = false;
                if (!eval_untyped_int_mag(node->lhs, &mag, &neg))
                {
                    return false;
                }
                i64 sv = 0;
                if (!mag_neg_to_i64(mag, neg, &sv))
                {
                    return false;
                }
                i64_to_mag_neg(~sv, out_mag, out_neg);
                return true;
            }
        case ND_ADD:
        case ND_SUB:
        case ND_MUL:
        case ND_DIV:
        case ND_MOD:
        case ND_BITAND:
        case ND_BITXOR:
        case ND_BITOR:
        case ND_SHL:
        case ND_SHR:
            {
                u64  lmag = 0;
                u64  rmag = 0;
                bool lneg = false;
                bool rneg = false;
                if (!eval_untyped_int_mag(node->lhs, &lmag, &lneg) ||
                    !eval_untyped_int_mag(node->rhs, &rmag, &rneg))
                {
                    return false;
                }
                // Non-negative fast path supports full 64-bit unsigned range.
                if (!lneg && !rneg)
                {
                    switch (node->kind)
                    {
                        case ND_ADD:
                            if (lmag > UINT64_MAX - rmag)
                            {
                                return false;
                            }
                            *out_mag = lmag + rmag;
                            *out_neg = false;
                            return true;
                        case ND_SUB:
                            if (lmag >= rmag)
                            {
                                *out_mag = lmag - rmag;
                                *out_neg = false;
                            }
                            else
                            {
                                *out_mag = rmag - lmag;
                                *out_neg = true;
                            }
                            return true;
                        case ND_MUL:
                            if (lmag != 0 && rmag > UINT64_MAX / lmag)
                            {
                                return false;
                            }
                            *out_mag = lmag * rmag;
                            *out_neg = false;
                            return true;
                        case ND_DIV:
                            if (rmag == 0)
                            {
                                return false;
                            }
                            *out_mag = lmag / rmag;
                            *out_neg = false;
                            return true;
                        case ND_MOD:
                            if (rmag == 0)
                            {
                                return false;
                            }
                            *out_mag = lmag % rmag;
                            *out_neg = false;
                            return true;
                        case ND_BITAND:
                            *out_mag = lmag & rmag;
                            *out_neg = false;
                            return true;
                        case ND_BITXOR:
                            *out_mag = lmag ^ rmag;
                            *out_neg = false;
                            return true;
                        case ND_BITOR:
                            *out_mag = lmag | rmag;
                            *out_neg = false;
                            return true;
                        case ND_SHL:
                            if (rmag >= 64)
                            {
                                return false;
                            }
                            if (rmag > 0 && (lmag >> (64 - rmag)) != 0)
                            {
                                return false;
                            }
                            *out_mag = lmag << rmag;
                            *out_neg = false;
                            return true;
                        case ND_SHR:
                            if (rmag >= 64)
                            {
                                return false;
                            }
                            *out_mag = lmag >> rmag;
                            *out_neg = false;
                            return true;
                        default:
                            return false;
                    }
                }
                i64 lv = 0;
                i64 rv = 0;
                if (!mag_neg_to_i64(lmag, lneg, &lv) ||
                    !mag_neg_to_i64(rmag, rneg, &rv))
                {
                    return false;
                }
                i64 res = 0;
                switch (node->kind)
                {
                    case ND_ADD:
                        if (__builtin_add_overflow(lv, rv, &res))
                        {
                            return false;
                        }
                        break;
                    case ND_SUB:
                        if (__builtin_sub_overflow(lv, rv, &res))
                        {
                            return false;
                        }
                        break;
                    case ND_MUL:
                        if (__builtin_mul_overflow(lv, rv, &res))
                        {
                            return false;
                        }
                        break;
                    case ND_DIV:
                        if (rv == 0 || (lv == INT64_MIN && rv == -1))
                        {
                            return false;
                        }
                        res = lv / rv;
                        break;
                    case ND_MOD:
                        if (rv == 0 || (lv == INT64_MIN && rv == -1))
                        {
                            return false;
                        }
                        res = lv % rv;
                        break;
                    case ND_BITAND:
                        res = lv & rv;
                        break;
                    case ND_BITXOR:
                        res = lv ^ rv;
                        break;
                    case ND_BITOR:
                        res = lv | rv;
                        break;
                    case ND_SHL:
                        if (rv < 0 || rv >= 64)
                        {
                            return false;
                        }
                        res = (i64)((u64)lv << (u64)rv);
                        break;
                    case ND_SHR:
                        if (rv < 0 || rv >= 64)
                        {
                            return false;
                        }
                        res = lv >> rv;
                        break;
                    default:
                        return false;
                }
                i64_to_mag_neg(res, out_mag, out_neg);
                return true;
            }
        default:
            return false;
    }
}

static bool untyped_int_expr_fits(const Node *node, const Type *target)
{
    if (node == nullptr || target == nullptr || !ty_is_integer(target))
    {
        return false;
    }
    if (node->kind == ND_BITNOT)
    {
        return untyped_int_expr_fits(node->lhs, target);
    }
    u64  mag = 0;
    bool neg = false;
    if (!eval_untyped_int_mag(node, &mag, &neg))
    {
        return false;
    }
    return int_lit_fits_in_type(mag, neg, target);
}

static void set_literal_type(Node *node, Type *ty)
{
    if (node == nullptr)
    {
        return;
    }
    node->ty = ty;
    switch (node->kind)
    {
        case ND_POS:
        case ND_NEG:
        case ND_BITNOT:
            set_literal_type(node->lhs, ty);
            break;
        case ND_ADD:
        case ND_SUB:
        case ND_MUL:
        case ND_DIV:
        case ND_MOD:
        case ND_BITAND:
        case ND_BITXOR:
        case ND_BITOR:
            set_literal_type(node->lhs, ty);
            set_literal_type(node->rhs, ty);
            break;
        case ND_SHL:
        case ND_SHR:
            set_literal_type(node->lhs, ty);
            break;
        default:
            break;
    }
}

// Assigns the default type to a literal node (i32 -> i64 -> u64; floats ->
// f64).
static Type *infer_literal_type(const Node *node)
{
    switch (node->kind)
    {
        case ND_NUM:
            {
                u64 mag = (u64)node->val;
                if (mag <= (u64)INT32_MAX)
                {
                    return &ty_i32;
                }
                if (mag <= (u64)INT64_MAX)
                {
                    return &ty_i64;
                }
                return &ty_u64;
            }
        case ND_FLOAT:
            return &ty_f64;
        case ND_CHAR:
            return &ty_char;
        case ND_STR:
            return &ty_str;
        case ND_BOOL:
            return &ty_bool;
        case ND_NULL:
            return &ty_null;
        default:
            return &ty_error;
    }
}

// Lets an untyped numeric literal (including `-literal`) adopt the sibling
// operand's matching numeric type when safe.
static void adopt_numeric_literal_type(
    Node  *lhs_node,
    Type **lhs,
    Node  *rhs_node,
    Type **rhs
)
{
    bool lhs_is_int   = is_untyped_int_expr(lhs_node);
    bool rhs_is_int   = is_untyped_int_expr(rhs_node);
    bool lhs_is_float = is_untyped_float_expr(lhs_node);
    bool rhs_is_float = is_untyped_float_expr(rhs_node);

    bool lhs_adopts =
        (lhs_is_int && !rhs_is_int && untyped_int_expr_fits(lhs_node, *rhs)) ||
        (lhs_is_float && !rhs_is_float && ty_is_float(*rhs));
    bool rhs_adopts =
        (rhs_is_int && !lhs_is_int && untyped_int_expr_fits(rhs_node, *lhs)) ||
        (rhs_is_float && !lhs_is_float && ty_is_float(*lhs));

    if (lhs_adopts)
    {
        *lhs = *rhs;
        set_literal_type(lhs_node, *rhs);
    }
    else if (rhs_adopts)
    {
        *rhs = *lhs;
        set_literal_type(rhs_node, *lhs);
    }
}

// Computes the result type of an integer binary operation (widening to the
// larger rank; preferring the wider or unsigned type when mixed).
static int int_rank(const Type *ty)
{
    switch (ty->kind)
    {
        case TY_CHAR:
        case TY_I8:
        case TY_U8:
            return 1;
        case TY_I16:
        case TY_U16:
            return 2;
        case TY_I32:
        case TY_U32:
            return 3;
        case TY_I64:
        case TY_U64:
            return 4;
        case TY_ISIZE:
        case TY_USIZE:
            return sizeof(usize) >= 8 ? 4 : 3;
        default:
            return 0;
    }
}

static Type *promote_int_type(Type *lhs, Type *rhs)
{
    if (ty_eq(lhs, rhs))
    {
        return lhs;
    }
    int rl = int_rank(lhs);
    int rr = int_rank(rhs);
    if (rl > rr)
    {
        return lhs;
    }
    if (rr > rl)
    {
        return rhs;
    }
    return ty_is_unsigned(lhs) ? lhs : rhs;
}

// Verifies that `node` can be evaluated at compile time in C23 `constexpr`.
// References to non-scalar `const` bindings (`str`, `c_str`) are rejected
// because C23 emits them as `const`, not `constexpr`.
static bool is_const_expr(Scope *scope, const Node *node)
{
    if (node == nullptr)
    {
        return false;
    }

    switch (node->kind)
    {
        case ND_NUM:
        case ND_GENERIC_VAL:
        case ND_FLOAT:
        case ND_CHAR:
        case ND_STR:
        case ND_BOOL:
        case ND_NULL:
        case ND_ENUM_LIT:
            return true;

        case ND_STRUCT_LIT:
            for (const Node *fi = node->args; fi != nullptr; fi = fi->next)
            {
                if (!is_const_expr(scope, fi->lhs))
                {
                    return false;
                }
            }
            return true;

        case ND_ARRAY_LIT:
            for (const Node *el = node->args; el != nullptr; el = el->next)
            {
                if (!is_const_expr(scope, el))
                {
                    return false;
                }
            }
            return true;

        case ND_FIELD:
            return node->lhs != nullptr && node->lhs->ty != nullptr &&
                   node->lhs->ty->kind == TY_ARRAY &&
                   str_eq_cstr(node->name, "len") &&
                   is_const_expr(scope, node->lhs);

        case ND_IDENT:
            {
                if (node->c_name.len > 0)
                {
                    if (node->is_const && node->ty != nullptr)
                    {
                        return ty_is_scalar(node->ty) ||
                               node->ty->kind == TY_ENUM ||
                               node->ty->kind == TY_NULL;
                    }
                    Symbol *sym = scope_lookup(scope, node->name);
                    if (sym != nullptr && str_eq(sym->c_name, node->c_name))
                    {
                        if (!sym->is_const || sym->ty == nullptr)
                        {
                            return false;
                        }
                        return ty_is_scalar(sym->ty) ||
                               sym->ty->kind == TY_ENUM ||
                               sym->ty->kind == TY_NULL;
                    }
                    return false;
                }
                Symbol *sym = scope_lookup(scope, node->name);
                if (sym != nullptr)
                {
                    if (!sym->is_const || sym->ty == nullptr)
                    {
                        return false;
                    }
                    return ty_is_scalar(sym->ty) || sym->ty->kind == TY_ENUM ||
                           sym->ty->kind == TY_NULL;
                }
                if (node->is_const && node->ty != nullptr)
                {
                    return ty_is_scalar(node->ty) ||
                           node->ty->kind == TY_ENUM ||
                           node->ty->kind == TY_NULL;
                }
                return false;
            }

        case ND_POS:
        case ND_NEG:
        case ND_NOT:
        case ND_BITNOT:
            return is_const_expr(scope, node->lhs);

        case ND_EQ:
        case ND_NE:
            if (node->lhs != nullptr && node->lhs->ty != nullptr &&
                node->lhs->ty->kind == TY_STR)
            {
                return false;
            }
            return is_const_expr(scope, node->lhs) &&
                   is_const_expr(scope, node->rhs);

        case ND_ADD:
        case ND_SUB:
        case ND_MUL:
        case ND_DIV:
        case ND_MOD:
        case ND_SHL:
        case ND_SHR:
        case ND_BITAND:
        case ND_BITXOR:
        case ND_BITOR:
        case ND_LT:
        case ND_LE:
        case ND_GT:
        case ND_GE:
        case ND_LOGAND:
        case ND_LOGOR:
            return is_const_expr(scope, node->lhs) &&
                   is_const_expr(scope, node->rhs);

        case ND_BUILTIN:
            switch (node->builtin)
            {
                case BLT_SIZE_OF:
                case BLT_ALIGN_OF:
                    return true;
                case BLT_CAST:
                case BLT_ABS:
                    return is_const_expr(scope, node->args);
                case BLT_MIN:
                case BLT_MAX:
                    return is_const_expr(scope, node->args) &&
                           is_const_expr(scope, node->args->next);
                case BLT_CLAMP:
                    return is_const_expr(scope, node->args) &&
                           is_const_expr(scope, node->args->next) &&
                           is_const_expr(scope, node->args->next->next);
                case BLT_IS_INT:
                case BLT_IS_FLOAT:
                case BLT_IS_SIGNED:
                case BLT_IS_UNSIGNED:
                case BLT_IS_BOOL:
                case BLT_IS_POINTER:
                case BLT_IS_REF:
                case BLT_IS_SLICE:
                case BLT_IS_ARRAY:
                case BLT_IS_STRUCT:
                case BLT_IS_UNION:
                case BLT_IS_ENUM:
                case BLT_IS_FN:
                case BLT_IS_VOID:
                case BLT_HAS_FIELD:
                case BLT_HAS_DECL:
                case BLT_OFFSET_OF:
                case BLT_TYPE_NAME:
                case BLT_TYPE_OF:
                case BLT_HAS_FEATURE:
                case BLT_TARGET_OS:
                case BLT_TARGET_ARCH:
                case BLT_TARGET_PTR_WIDTH:
                case BLT_TARGET_ENDIAN:
                case BLT_BUILD_PROFILE:
                    return true;
                case BLT_BIT_CAST:
                case BLT_ASSERT:
                case BLT_ASSERT_EQ:
                case BLT_ERROR_NAME:
                case BLT_VA_START:
                case BLT_VA_ARG:
                case BLT_VA_END:
                case BLT_VA_COPY:
                case BLT_COMPILE_ERROR:
                case BLT_COMPILE_WARN:
                case BLT_FIELDS_OF:
                case BLT_FIELD:
                case BLT_ENUM_NAME:
                    return false;
            }

            return false;

        default:
            return false;
    }
}

static bool eval_const_int(Scope *scope, const Node *node, i64 *out);

static bool ty_is_eq_comparable(const Type *ty)
{
    if (ty == nullptr)
    {
        return false;
    }
    if (ty_is_numeric(ty))
    {
        return true;
    }
    switch (ty->kind)
    {
        case TY_BOOL:
        case TY_STR:
        case TY_CSTR:
        case TY_ENUM:
        case TY_PTR:
        case TY_MPTR:
        case TY_REF:
        case TY_NULL:
        case TY_FN:
        case TY_C_RAW:
        case TY_ERROR:
            return true;
        default:
            return false;
    }
}

static bool expr_has_local_provenance(Scope *scope, const Node *n);

static bool lvalue_is_local_storage(Scope *scope, const Node *n)
{
    if (n == nullptr)
    {
        return false;
    }
    switch (n->kind)
    {
        case ND_IDENT:
            {
                Symbol *sym = scope_lookup(scope, n->name);
                if (sym == nullptr || sym->global_entry != nullptr)
                {
                    return false;
                }
                if (sym->is_const && sym->ty != nullptr &&
                    (sym->ty->kind == TY_STR || sym->ty->kind == TY_CSTR))
                {
                    return false;
                }
                return true;
            }
        case ND_FIELD:
            if (n->lhs != nullptr && n->lhs->ty != nullptr &&
                (ty_is_any_ptr(n->lhs->ty) || n->lhs->ty->kind == TY_REF))
            {
                return expr_has_local_provenance(scope, n->lhs);
            }
            return lvalue_is_local_storage(scope, n->lhs);
        case ND_INDEX:
            if (n->lhs != nullptr && n->lhs->ty != nullptr &&
                n->lhs->ty->kind == TY_ARRAY)
            {
                return lvalue_is_local_storage(scope, n->lhs);
            }
            return expr_has_local_provenance(scope, n->lhs);
        case ND_DEREF_PTR:
        case ND_DEREF_REF:
            return expr_has_local_provenance(scope, n->lhs);
        case ND_ARRAY_LIT:
        case ND_STRUCT_LIT:
            return true;
        default:
            return false;
    }
}

static bool ty_contains_ptr_or_slice(const Type *t, u32 depth)
{
    if (t == nullptr || depth > 16)
    {
        return false;
    }
    if (ty_is_any_ptr(t) || t->kind == TY_REF || t->kind == TY_SLICE ||
        t->kind == TY_STR)
    {
        return true;
    }
    if (t->kind == TY_ARRAY || t->kind == TY_ERR_UNION)
    {
        return ty_contains_ptr_or_slice(t->base, depth + 1);
    }
    if (t->kind == TY_STRUCT)
    {
        for (const StructField *f = t->fields; f != nullptr; f = f->next)
        {
            if (ty_contains_ptr_or_slice(f->ty, depth + 1))
            {
                return true;
            }
        }
    }
    return false;
}

typedef struct
{
    Str   names[16];
    usize count;
} TaintSet;

static bool taint_has(const TaintSet *ts, Str name)
{
    for (usize i = 0; i < ts->count; i++)
    {
        if (str_eq(ts->names[i], name))
        {
            return true;
        }
    }
    return false;
}

static void taint_add(TaintSet *ts, Str name)
{
    if (name.len == 0 || taint_has(ts, name) || ts->count >= 16)
    {
        return;
    }
    ts->names[ts->count++] = name;
}

static bool stmt_returns_tainted(const Node *n, TaintSet *ts, u32 depth);

static bool node_refs_tainted(const Node *n, const TaintSet *ts, u32 depth)
{
    if (n == nullptr || depth > 32)
    {
        return false;
    }
    switch (n->kind)
    {
        case ND_IDENT:
            return taint_has(ts, n->name);
        case ND_ADDR:
        case ND_DEREF_PTR:
        case ND_DEREF_REF:
        case ND_SLICE:
        case ND_FIELD:
        case ND_INDEX:
        case ND_TRY:
        case ND_NEG:
        case ND_BITNOT:
            return node_refs_tainted(n->lhs, ts, depth + 1);
        case ND_CATCH:
        case ND_ADD:
        case ND_SUB:
        case ND_MUL:
        case ND_DIV:
        case ND_MOD:
        case ND_SHL:
        case ND_SHR:
        case ND_BITOR:
        case ND_BITAND:
        case ND_BITXOR:
            return node_refs_tainted(n->lhs, ts, depth + 1) ||
                   node_refs_tainted(n->rhs, ts, depth + 1);
        case ND_BUILTIN:
            if (n->builtin == BLT_CAST || n->builtin == BLT_BIT_CAST)
            {
                return node_refs_tainted(n->args, ts, depth + 1);
            }
            return false;
        case ND_STRUCT_LIT:
            for (const Node *fi = n->args; fi != nullptr; fi = fi->next)
            {
                if (node_refs_tainted(fi->lhs, ts, depth + 1))
                {
                    return true;
                }
            }
            return false;
        case ND_ARRAY_LIT:
            for (const Node *el = n->args; el != nullptr; el = el->next)
            {
                if (node_refs_tainted(el, ts, depth + 1))
                {
                    return true;
                }
            }
            return false;
        case ND_CALL:
            if (n->args != nullptr && n->ty != nullptr &&
                ty_contains_ptr_or_slice(n->ty, 0))
            {
                if (n->callee == nullptr)
                {
                    for (const Node *a = n->args; a != nullptr; a = a->next)
                    {
                        if (node_refs_tainted(a, ts, depth + 1))
                        {
                            return true;
                        }
                    }
                    return false;
                }
                if (!n->callee->is_extern && n->callee->body != nullptr &&
                    depth < 16)
                {
                    const Param *pm = n->callee->params;
                    const Node  *a  = n->args;
                    while (pm != nullptr && a != nullptr)
                    {
                        if (node_refs_tainted(a, ts, depth + 1))
                        {
                            TaintSet sub = { .count = 0 };
                            taint_add(&sub, pm->name);
                            if (stmt_returns_tainted(
                                    n->callee->body,
                                    &sub,
                                    depth + 1
                                ))
                            {
                                return true;
                            }
                        }
                        pm = pm->next;
                        a  = a->next;
                    }
                }
            }
            return false;
        default:
            return false;
    }
}

static bool stmt_returns_tainted(const Node *n, TaintSet *ts, u32 depth)
{
    if (n == nullptr || depth > 64)
    {
        return false;
    }
    switch (n->kind)
    {
        case ND_VAR_DECL:
            if (node_refs_tainted(n->init, ts, 0))
            {
                taint_add(ts, n->name);
            }
            return false;
        case ND_ASSIGN:
            if (n->lhs != nullptr && n->lhs->kind == ND_IDENT &&
                node_refs_tainted(n->rhs, ts, 0))
            {
                taint_add(ts, n->lhs->name);
            }
            return false;
        case ND_RETURN:
            return node_refs_tainted(n->lhs, ts, 0);
        case ND_BLOCK:
            for (const Node *s = n->body; s != nullptr; s = s->next)
            {
                if (stmt_returns_tainted(s, ts, depth + 1))
                {
                    return true;
                }
            }
            return false;
        case ND_IF:
            return stmt_returns_tainted(n->body, ts, depth + 1) ||
                   stmt_returns_tainted(n->else_branch, ts, depth + 1);
        case ND_WHILE:
        case ND_LOOP:
        case ND_FOR:
        case ND_FOR_RANGE:
            return stmt_returns_tainted(n->body, ts, depth + 1);
        case ND_SWITCH:
            for (const Node *c = n->body; c != nullptr; c = c->next)
            {
                if (stmt_returns_tainted(c->body, ts, depth + 1))
                {
                    return true;
                }
            }
            return false;
        default:
            return false;
    }
}

static bool stmt_returns_param(const Node *n, Str pname, u32 depth)
{
    TaintSet ts = { .count = 0 };
    taint_add(&ts, pname);
    return stmt_returns_tainted(n, &ts, depth);
}

static bool expr_has_local_provenance(Scope *scope, const Node *n)
{
    if (n == nullptr)
    {
        return false;
    }
    switch (n->kind)
    {
        case ND_ADDR:
            return n->is_rvalue_temp || lvalue_is_local_storage(scope, n->lhs);
        case ND_DEREF_PTR:
        case ND_DEREF_REF:
            return expr_has_local_provenance(scope, n->lhs);
        case ND_SLICE:
            if (n->lhs != nullptr && n->lhs->ty != nullptr &&
                n->lhs->ty->kind == TY_ARRAY)
            {
                return lvalue_is_local_storage(scope, n->lhs);
            }
            return expr_has_local_provenance(scope, n->lhs);
        case ND_FIELD:
            if (n->lhs != nullptr && n->lhs->ty != nullptr)
            {
                if (n->lhs->ty->kind == TY_ARRAY && str_eq_cstr(n->name, "ptr"))
                {
                    return lvalue_is_local_storage(scope, n->lhs);
                }
                if ((n->lhs->ty->kind == TY_SLICE ||
                     n->lhs->ty->kind == TY_STR) &&
                    str_eq_cstr(n->name, "ptr"))
                {
                    return expr_has_local_provenance(scope, n->lhs);
                }
                if (n->ty != nullptr &&
                    (ty_is_any_ptr(n->ty) || n->ty->kind == TY_REF ||
                     n->ty->kind == TY_SLICE || n->ty->kind == TY_STR ||
                     ty_has_ref(n->ty)) &&
                    expr_has_local_provenance(scope, n->lhs))
                {
                    return true;
                }
            }
            return false;
        case ND_INDEX:
            if (n->ty != nullptr &&
                (ty_is_any_ptr(n->ty) || n->ty->kind == TY_REF ||
                 n->ty->kind == TY_SLICE || n->ty->kind == TY_STR ||
                 ty_has_ref(n->ty)) &&
                expr_has_local_provenance(scope, n->lhs))
            {
                return true;
            }
            return false;
        case ND_IDENT:
            {
                Symbol *sym = scope_lookup(scope, n->name);
                return sym != nullptr && sym->is_local_ref;
            }
        case ND_BUILTIN:
            if (n->builtin == BLT_CAST || n->builtin == BLT_BIT_CAST)
            {
                return expr_has_local_provenance(scope, n->args);
            }
            return false;
        case ND_ARRAY_LIT:
            for (const Node *el = n->args; el != nullptr; el = el->next)
            {
                if (expr_has_local_provenance(scope, el))
                {
                    return true;
                }
            }
            return false;
        case ND_STRUCT_LIT:
            for (const Node *fi = n->args; fi != nullptr; fi = fi->next)
            {
                if (expr_has_local_provenance(scope, fi->lhs))
                {
                    return true;
                }
            }
            return false;
        case ND_CATCH:
            return expr_has_local_provenance(scope, n->lhs) ||
                   expr_has_local_provenance(scope, n->rhs);
        case ND_TRY:
        case ND_NEG:
        case ND_BITNOT:
            return expr_has_local_provenance(scope, n->lhs);
        case ND_ADD:
        case ND_SUB:
        case ND_MUL:
        case ND_DIV:
        case ND_MOD:
        case ND_SHL:
        case ND_SHR:
        case ND_BITOR:
        case ND_BITAND:
        case ND_BITXOR:
            return expr_has_local_provenance(scope, n->lhs) ||
                   expr_has_local_provenance(scope, n->rhs);
        case ND_CALL:
            if (n->args != nullptr && n->ty != nullptr)
            {
                const Type *rt = n->ty;
                if (rt->kind == TY_ERR_UNION && rt->base != nullptr)
                {
                    rt = rt->base;
                }
                bool is_extern_call =
                    n->callee != nullptr && n->callee->is_extern;
                if (rt->kind == TY_REF || ty_has_ref(rt))
                {
                    for (const Node *arg = n->args; arg != nullptr;
                         arg             = arg->next)
                    {
                        if (expr_has_local_provenance(scope, arg))
                        {
                            return true;
                        }
                    }
                    return false;
                }
                if (!is_extern_call &&
                    (ty_is_any_ptr(rt) || rt->kind == TY_SLICE ||
                     rt->kind == TY_STR || rt->kind == TY_STRUCT))
                {
                    if (n->callee == nullptr)
                    {
                        if (ty_contains_ptr_or_slice(rt, 0))
                        {
                            for (const Node *arg = n->args; arg != nullptr;
                                 arg             = arg->next)
                            {
                                if (expr_has_local_provenance(scope, arg))
                                {
                                    return true;
                                }
                            }
                        }
                        return false;
                    }
                    if (n->callee->recv_kind != RECV_NONE &&
                        rt->kind != TY_STRUCT &&
                        expr_has_local_provenance(scope, n->args))
                    {
                        return true;
                    }
                    if (n->callee->body != nullptr)
                    {
                        const Param *pm  = n->callee->params;
                        const Node  *arg = n->args;
                        while (pm != nullptr && arg != nullptr)
                        {
                            if (expr_has_local_provenance(scope, arg) &&
                                stmt_returns_param(
                                    n->callee->body,
                                    pm->name,
                                    0
                                ))
                            {
                                return true;
                            }
                            pm  = pm->next;
                            arg = arg->next;
                        }
                    }
                    return false;
                }
            }
            return false;
        default:
            return false;
    }
}

typedef struct
{
    Symbol *sym;
    bool    val;
} LocalRefSnapEntry;

typedef struct
{
    LocalRefSnapEntry *items;
    usize              len;
} LocalRefSnap;

static LocalRefSnap local_ref_snapshot(Arena *arena, Scope *scope)
{
    usize count = 0;
    for (Scope *sc = scope; sc != nullptr && sc->parent != nullptr;
         sc        = sc->parent)
    {
        for (usize i = 0; i < sc->symbols.cap; i++)
        {
            if (!sc->symbols.slots[i].occupied)
            {
                continue;
            }
            Symbol *sym = (Symbol *)(uptr)sc->symbols.slots[i].val;
            if (sym != nullptr && sym->global_entry == nullptr)
            {
                count++;
            }
        }
    }
    if (count == 0)
    {
        return (LocalRefSnap){ .items = nullptr, .len = 0 };
    }
    LocalRefSnapEntry *items =
        arena_push_array(arena, LocalRefSnapEntry, count);
    usize idx = 0;
    for (Scope *sc = scope; sc != nullptr && sc->parent != nullptr;
         sc        = sc->parent)
    {
        for (usize i = 0; i < sc->symbols.cap; i++)
        {
            if (!sc->symbols.slots[i].occupied)
            {
                continue;
            }
            Symbol *sym = (Symbol *)(uptr)sc->symbols.slots[i].val;
            if (sym != nullptr && sym->global_entry == nullptr)
            {
                items[idx++] = (LocalRefSnapEntry){
                    .sym = sym,
                    .val = sym->is_local_ref,
                };
            }
        }
    }
    return (LocalRefSnap){ .items = items, .len = idx };
}

static void local_ref_restore(LocalRefSnap snap)
{
    for (usize i = 0; i < snap.len; i++)
    {
        snap.items[i].sym->is_local_ref = snap.items[i].val;
    }
}

static void local_ref_join_from(LocalRefSnap snap)
{
    for (usize i = 0; i < snap.len; i++)
    {
        if (snap.items[i].val)
        {
            snap.items[i].sym->is_local_ref = true;
        }
    }
}

static void local_ref_clear_all(LocalRefSnap snap)
{
    for (usize i = 0; i < snap.len; i++)
    {
        snap.items[i].val = false;
    }
}

static void local_ref_accum_current(LocalRefSnap *accum)
{
    for (usize i = 0; i < accum->len; i++)
    {
        if (accum->items[i].sym->is_local_ref)
        {
            accum->items[i].val = true;
        }
    }
}

static bool local_ref_any_grew(LocalRefSnap before)
{
    for (usize i = 0; i < before.len; i++)
    {
        if (!before.items[i].val && before.items[i].sym->is_local_ref)
        {
            return true;
        }
    }
    return false;
}

static Symbol *lvalue_root_local_sym(Scope *scope, const Node *n);

static void
check_loop_carried_escapes_node(Scope *scope, const Node *node, bool *changed)
{
    if (node == nullptr)
    {
        return;
    }

    switch (node->kind)
    {
        case ND_BLOCK:
            for (const Node *st = node->body; st != nullptr; st = st->next)
            {
                check_loop_carried_escapes_node(scope, st, changed);
            }
            return;

        case ND_IF:
            check_loop_carried_escapes_node(scope, node->then_branch, changed);
            check_loop_carried_escapes_node(scope, node->else_branch, changed);
            return;

        case ND_FOR:
            check_loop_carried_escapes_node(scope, node->init, changed);
            check_loop_carried_escapes_node(scope, node->step, changed);
            check_loop_carried_escapes_node(scope, node->body, changed);
            return;

        case ND_WHILE:
        case ND_LOOP:
        case ND_FOR_RANGE:
        case ND_FOR_EACH:
            check_loop_carried_escapes_node(scope, node->body, changed);
            return;

        case ND_SWITCH:
            for (const Node *arm = node->body; arm != nullptr; arm = arm->next)
            {
                check_loop_carried_escapes_node(scope, arm->body, changed);
            }
            return;

        case ND_VAR_DECL:
            if (node->init != nullptr &&
                expr_has_local_provenance(scope, node->init))
            {
                Symbol *vsym = scope_lookup(scope, node->name);
                if (vsym != nullptr && vsym->global_entry == nullptr &&
                    !vsym->is_local_ref)
                {
                    vsym->is_local_ref = true;
                    *changed           = true;
                }
            }
            return;

        case ND_DEFER:
        case ND_ERRDEFER:
            check_loop_carried_escapes_node(scope, node->body, changed);
            return;

        case ND_RETURN:
            if (node->lhs != nullptr &&
                expr_has_local_provenance(scope, node->lhs))
            {
                Diag d = {
                    .stage       = DIAG_SEMA,
                    .primary     = node->lhs->span,
                    .primary_msg = "cannot return reference or slice to local "
                                   "variable (dangling pointer)",
                };
                diag_emit(&d);
            }
            return;

        case ND_ASSIGN:
            if (node->assign_op == ASSIGN_PLAIN && node->lhs != nullptr &&
                node->rhs != nullptr &&
                expr_has_local_provenance(scope, node->rhs))
            {
                if (node->lhs->kind == ND_IDENT)
                {
                    Symbol *lsym = scope_lookup(scope, node->lhs->name);
                    if (lsym != nullptr && lsym->global_entry != nullptr)
                    {
                        Diag d = {
                            .stage       = DIAG_SEMA,
                            .primary     = node->rhs->span,
                            .primary_msg = "cannot assign reference or slice "
                                           "to local variable into global "
                                           "variable (dangling pointer)",
                        };
                        diag_emit(&d);
                    }
                    else if (lsym != nullptr && !lsym->is_local_ref)
                    {
                        lsym->is_local_ref = true;
                        *changed           = true;
                    }
                }
                else if (!lvalue_is_local_storage(scope, node->lhs))
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->rhs->span,
                        .primary_msg = "cannot store reference or slice to "
                                       "local variable into escaping location "
                                       "(dangling pointer)",
                    };
                    diag_emit(&d);
                }
                else
                {
                    Symbol *root = lvalue_root_local_sym(scope, node->lhs);
                    if (root != nullptr && !root->is_local_ref)
                    {
                        root->is_local_ref = true;
                        *changed           = true;
                    }
                }
            }
            return;

        default:
            return;
    }
}

static void check_loop_carried_escapes(Scope *scope, const Node *body)
{
    for (u32 iter = 0; iter < 256; iter++)
    {
        bool changed = false;
        check_loop_carried_escapes_node(scope, body, &changed);
        if (!changed)
        {
            break;
        }
    }
}

static bool expr_is_known_null(Scope *scope, const Node *n)
{
    if (n == nullptr)
    {
        return false;
    }
    if (n->kind == ND_NULL || (n->ty != nullptr && n->ty->kind == TY_NULL))
    {
        return true;
    }
    if (n->kind == ND_IDENT)
    {
        Symbol *sym = scope_lookup(scope, n->name);
        return sym != nullptr && sym->is_known_null;
    }
    if (n->kind == ND_BUILTIN &&
        (n->builtin == BLT_CAST || n->builtin == BLT_BIT_CAST))
    {
        return expr_is_known_null(scope, n->args);
    }
    return false;
}

static Symbol *lvalue_root_local_sym(Scope *scope, const Node *n)
{
    while (n != nullptr)
    {
        if (n->kind == ND_IDENT)
        {
            Symbol *sym = scope_lookup(scope, n->name);
            return (sym != nullptr && sym->global_entry == nullptr) ? sym
                                                                    : nullptr;
        }
        if (n->kind == ND_DEREF_PTR || n->kind == ND_DEREF_REF)
        {
            n = n->lhs;
            continue;
        }
        if (n->kind == ND_FIELD && n->lhs != nullptr && n->lhs->ty != nullptr &&
            (n->lhs->ty->kind == TY_STRUCT || n->lhs->ty->kind == TY_UNION ||
             ty_is_any_ptr(n->lhs->ty) || n->lhs->ty->kind == TY_REF))
        {
            n = n->lhs;
            continue;
        }
        if (n->kind == ND_INDEX && n->lhs != nullptr && n->lhs->ty != nullptr &&
            (n->lhs->ty->kind == TY_ARRAY || n->lhs->ty->kind == TY_SLICE ||
             n->lhs->ty->kind == TY_MPTR))
        {
            n = n->lhs;
            continue;
        }
        break;
    }
    return nullptr;
}

// Rejects constant zero divisors (including `+0.0`, `-0.0`, and const exprs)
// and signed INT_MIN / -1 overflow for `/`, `%`, `/=`, and `%=`.
static void
check_div_by_zero(Scope *scope, const Node *lhs, const Node *rhs, bool is_mod)
{
    if (rhs == nullptr)
    {
        return;
    }
    u64  rmag      = 0;
    bool rneg      = false;
    bool has_const = false;
    i64  rval      = 0;
    if (as_int_literal(rhs, &rmag, &rneg))
    {
        if (mag_neg_to_i64(rmag, rneg, &rval))
        {
            has_const = true;
        }
        else if (rmag == 0)
        {
            has_const = true;
            rval      = 0;
        }
    }
    else if (rhs->ty != nullptr && ty_is_integer(rhs->ty) &&
             is_const_expr(scope, rhs) && eval_const_int(scope, rhs, &rval))
    {
        has_const = true;
    }

    bool is_zero =
        (has_const && rval == 0) ||
        (rhs->kind == ND_FLOAT && rhs->fval == 0.0) ||
        ((rhs->kind == ND_NEG || rhs->kind == ND_POS) && rhs->lhs != nullptr &&
         rhs->lhs->kind == ND_FLOAT && rhs->lhs->fval == 0.0);

    if (is_zero)
    {
        Diag d = {
            .stage       = DIAG_SEMA,
            .primary     = rhs->span,
            .primary_msg = is_mod ? "modulo by zero" : "division by zero",
        };
        diag_emit(&d);
    }

    if (has_const && rval == -1 && lhs != nullptr && lhs->ty != nullptr &&
        ty_is_signed(lhs->ty) && is_const_expr(scope, lhs))
    {
        i64 lval = 0;
        if (eval_const_int(scope, lhs, &lval))
        {
            bool is_min = false;
            switch (lhs->ty->kind)
            {
                case TY_I8:
                    is_min = (lval == INT8_MIN);
                    break;
                case TY_I16:
                    is_min = (lval == INT16_MIN);
                    break;
                case TY_I32:
                    is_min = (lval == INT32_MIN);
                    break;
                case TY_I64:
                case TY_ISIZE:
                    is_min = (lval == INT64_MIN);
                    break;
                default:
                    break;
            }
            if (is_min)
            {
                Diag d = {
                    .stage       = DIAG_SEMA,
                    .primary     = rhs->span,
                    .primary_msg = is_mod
                                       ? "signed modulo overflow (INT_MIN % -1)"
                                       : "signed division overflow "
                                         "(INT_MIN / -1)",
                };
                diag_emit(&d);
            }
        }
    }
}

// Rejects mixed signed/unsigned integer operands after literal adoption so C23
// codegen never triggers `-Wsign-compare` or silent unsigned wraparound.
static void check_int_sign_compat(
    Span        span,
    const Type *lhs,
    const Type *rhs,
    const char *msg
)
{
    bool mixed = (ty_is_signed(lhs) && ty_is_unsigned(rhs)) ||
                 (ty_is_unsigned(lhs) && ty_is_signed(rhs));
    if (!mixed)
    {
        return;
    }

    char help_buf[96] = {};
    (void)snprintf(
        help_buf,
        sizeof(help_buf),
        "convert one operand explicitly with '@cast(%s, ...)'",
        ty_name(lhs)
    );

    Diag d = {
        .stage       = DIAG_TYPE,
        .primary     = span,
        .primary_msg = msg,
        .found       = ty_name(rhs),
        .expected    = ty_name(lhs),
        .note = "signed and unsigned integers cannot be mixed implicitly",
        .help = help_buf,
    };
    diag_emit(&d);
}

// Rejects negative or out-of-range literal shift counts for `<<`, `>>`,
// `<<=`, and `>>=`.
static void check_shift_count(Scope *scope, const Type *lhs_ty, const Node *rhs)
{
    u64  mag    = 0;
    bool is_neg = false;
    if (!as_int_literal(rhs, &mag, &is_neg))
    {
        i64 sval = 0;
        if (rhs->ty == nullptr || !ty_is_integer(rhs->ty) ||
            !is_const_expr(scope, rhs) || !eval_const_int(scope, rhs, &sval))
        {
            return;
        }
        if (ty_is_signed(rhs->ty) && sval < 0)
        {
            is_neg = true;
            mag    = 0ULL - (u64)sval;
        }
        else
        {
            is_neg = false;
            mag    = (u64)sval;
        }
    }

    if (is_neg && mag > 0)
    {
        Diag d = {
            .stage       = DIAG_SEMA,
            .primary     = rhs->span,
            .primary_msg = "shift count cannot be negative",
        };
        diag_emit(&d);
    }

    usize bits = ty_size(lhs_ty) * 8;
    if (bits > 0 && mag >= (u64)bits)
    {
        char msg_buf[96] = {};
        (void)snprintf(
            msg_buf,
            sizeof(msg_buf),
            "shift count %llu is >= width of '%s' (%zu bits)",
            (unsigned long long)mag,
            ty_name(lhs_ty),
            bits
        );
        Diag d = {
            .stage       = DIAG_SEMA,
            .primary     = rhs->span,
            .primary_msg = msg_buf,
        };
        diag_emit(&d);
    }
}

static Str find_closest_in_map(const StrMap *map, Str needle, u32 max_dist)
{
    if (map == nullptr || map->cap == 0 || needle.len == 0)
    {
        return STR_EMPTY;
    }

    u32 eff_max   = needle.len <= 2 ? 1U : max_dist;
    Str best      = STR_EMPTY;
    u32 best_dist = eff_max + 1;

    for (usize i = 0; i < map->cap; i++)
    {
        if (!map->slots[i].occupied)
        {
            continue;
        }
        u32 d = diag_edit_distance(needle, map->slots[i].key, eff_max);
        if (d < best_dist)
        {
            best_dist = d;
            best      = map->slots[i].key;
        }
    }
    return best;
}

static Str find_closest_symbol(const Scope *scope, Str needle)
{
    u32 eff_max   = needle.len <= 2 ? 1U : 2U;
    Str best      = STR_EMPTY;
    u32 best_dist = eff_max + 1;

    for (const Scope *s = scope; s != nullptr; s = s->parent)
    {
        for (usize i = 0; i < s->symbols.cap; i++)
        {
            if (!s->symbols.slots[i].occupied)
            {
                continue;
            }
            Str cand = s->symbols.slots[i].key;
            u32 d    = diag_edit_distance(needle, cand, eff_max);
            if (d < best_dist)
            {
                best_dist = d;
                best      = cand;
            }
        }
    }
    return best;
}

NORETURN static void emit_undeclared_ident_err(
    const SemaCtx *ctx,
    const Scope   *scope,
    Str            name,
    Span           span,
    bool           is_assign
)
{
    char title_buf[96] = {};
    char help_buf[96]  = {};
    (void)snprintf(
        title_buf,
        sizeof(title_buf),
        "%s '" STR_FMT "'",
        is_assign ? "assignment to undeclared identifier"
                  : "undeclared identifier",
        STR_ARG(name)
    );

    const char *help = nullptr;
    if (!is_assign && strmap_get_ptr(&ctx->cur_mod->procs, name) != nullptr)
    {
        (void)snprintf(
            help_buf,
            sizeof(help_buf),
            "did you mean to call '" STR_FMT "()'?",
            STR_ARG(name)
        );
        help = help_buf;
    }
    else
    {
        Str closest = find_closest_symbol(scope, name);
        if (closest.len > 0)
        {
            (void)snprintf(
                help_buf,
                sizeof(help_buf),
                "did you mean '" STR_FMT "'?",
                STR_ARG(closest)
            );
            help = help_buf;
        }
    }

    Diag d = {
        .stage       = DIAG_SEMA,
        .title       = title_buf,
        .primary     = span,
        .primary_msg = "not found in this scope",
        .help        = help,
    };
    diag_emit(&d);
}

NORETURN static void emit_immutable_assign_err(const Symbol *sym, Span lhs_span)
{
    char title_buf[96] = {};
    char help_buf[128] = {};

    if (sym->is_param)
    {
        (void)snprintf(
            title_buf,
            sizeof(title_buf),
            "cannot assign to immutable parameter '" STR_FMT "'",
            STR_ARG(sym->name)
        );
        (void)snprintf(
            help_buf,
            sizeof(help_buf),
            "copy into a local mutable variable: 'mut " STR_FMT
            "_mut = " STR_FMT ";'",
            STR_ARG(sym->name),
            STR_ARG(sym->name)
        );
        Diag d = {
            .stage         = DIAG_SEMA,
            .title         = title_buf,
            .primary       = lhs_span,
            .primary_msg   = "cannot mutate parameter",
            .secondary     = sym->span,
            .secondary_msg = "parameter declared here",
            .note          = "procedure parameters are immutable in Tinoc",
            .help          = help_buf,
        };
        diag_emit(&d);
    }

    if (sym->is_const)
    {
        (void)snprintf(
            title_buf,
            sizeof(title_buf),
            "cannot assign to constant '" STR_FMT "'",
            STR_ARG(sym->name)
        );
        Diag d = {
            .stage         = DIAG_SEMA,
            .title         = title_buf,
            .primary       = lhs_span,
            .primary_msg   = "cannot mutate 'const' binding",
            .secondary     = sym->span,
            .secondary_msg = "constant declared here",
            .note          = "'const' bindings are compile-time constants",
            .help          = "use 'mut' if this value needs to change at "
                             "runtime",
        };
        diag_emit(&d);
    }

    (void)snprintf(
        title_buf,
        sizeof(title_buf),
        "cannot assign to immutable variable '" STR_FMT "'",
        STR_ARG(sym->name)
    );
    Diag d = {
        .stage         = DIAG_SEMA,
        .title         = title_buf,
        .primary       = lhs_span,
        .primary_msg   = "cannot reassign immutable binding",
        .secondary     = sym->span,
        .secondary_msg = "declared with 'let' here",
        .help          = "declare with 'mut' instead of 'let' to allow "
                         "reassignment",
    };
    diag_emit(&d);
}

NORETURN static void emit_call_arity_err(const Proc *callee, const Node *call)
{
    u32 exp_cnt = 0;
    for (const Param *p = callee->params; p != nullptr; p = p->next)
    {
        exp_cnt++;
    }
    u32 got_cnt = 0;
    for (const Node *a = call->args; a != nullptr; a = a->next)
    {
        got_cnt++;
    }

    char title_buf[96] = {};
    char pri_buf[64]   = {};
    char found_buf[48] = {};
    char exp_buf[48]   = {};

    (void)snprintf(
        title_buf,
        sizeof(title_buf),
        "wrong number of arguments in call to '" STR_FMT "'",
        STR_ARG(callee->name)
    );
    (void)snprintf(
        pri_buf,
        sizeof(pri_buf),
        "expected %u, found %u",
        exp_cnt,
        got_cnt
    );
    (void)snprintf(
        found_buf,
        sizeof(found_buf),
        "%u %s",
        got_cnt,
        got_cnt == 1 ? "argument" : "arguments"
    );
    (void)snprintf(
        exp_buf,
        sizeof(exp_buf),
        "%u %s",
        exp_cnt,
        exp_cnt == 1 ? "argument" : "arguments"
    );

    Diag d = {
        .stage         = DIAG_SEMA,
        .title         = title_buf,
        .primary       = call->span,
        .primary_msg   = pri_buf,
        .secondary     = callee->span,
        .secondary_msg = "procedure defined here",
        .found         = found_buf,
        .expected      = exp_buf,
    };
    diag_emit(&d);
}

static const char *suggest_type_alias(Str name)
{
    static const struct
    {
        const char *alias;
        const char *hint;
    } ALIASES[] = {
        { "int", "use 'i32' (or 'c_int' for C interop) instead of 'int'" },
        { "uint", "use 'u32' instead of 'uint'" },
        { "short", "use 'i16' instead of 'short'" },
        { "long", "use 'i64' instead of 'long'" },
        { "float", "use 'f32' instead of 'float'" },
        { "double", "use 'f64' instead of 'double'" },
        { "string",
          "use 'str' (or 'c_str' for C strings) instead of "
          "'string'" },
        { "boolean", "use 'bool' instead of 'boolean'" },
        { "size_t", "use 'usize' instead of 'size_t'" },
        { "ssize_t", "use 'isize' instead of 'ssize_t'" },
        { "int8_t", "use 'i8' instead of 'int8_t'" },
        { "int16_t", "use 'i16' instead of 'int16_t'" },
        { "int32_t", "use 'i32' instead of 'int32_t'" },
        { "int64_t", "use 'i64' instead of 'int64_t'" },
        { "uint8_t", "use 'u8' instead of 'uint8_t'" },
        { "uint16_t", "use 'u16' instead of 'uint16_t'" },
        { "uint32_t", "use 'u32' instead of 'uint32_t'" },
        { "uint64_t", "use 'u64' instead of 'uint64_t'" },
    };

    for (usize i = 0; i < sizeof(ALIASES) / sizeof(ALIASES[0]); i++)
    {
        if (str_eq_cstr(name, ALIASES[i].alias))
        {
            return ALIASES[i].hint;
        }
    }
    return nullptr;
}

static Type *resolve_type_entry(SemaCtx *ctx, TypeEntry *entry, Span ref_span);
static Type *resolve_type_expr(
    SemaCtx        *ctx,
    const TypeExpr *te,
    const char     *msg,
    bool            allow_void
);
static bool eval_const_int(Scope *scope, const Node *node, i64 *out);
static Type *
analyze_expr_expected(SemaCtx *ctx, Scope *scope, Node *node, Type *expected);
static Type *analyze_expr(SemaCtx *ctx, Scope *scope, Node *node);
static void  check_init_type(
     Span        span,
     Span        sec_span,
     const char *sec_msg,
     Type       *expected,
     Node       *init,
     const char *msg
 );
static void resolve_enum_decl(SemaCtx *ctx, ModInfo *mi, EnumDecl *ed);
static void resolve_struct_fields(SemaCtx *ctx, ModInfo *mi, StructDecl *sd);

static void ensure_type_layout_resolved_impl(SemaCtx *ctx, Type *ty, u32 depth)
{
    if (ctx == nullptr || ty == nullptr || depth >= 64)
    {
        return;
    }

    switch (ty->kind)
    {
        case TY_ARRAY:
            ensure_type_layout_resolved_impl(ctx, ty->base, depth + 1);
            return;
        case TY_ERR_UNION:
            ensure_type_layout_resolved_impl(ctx, ty->err_ty, depth + 1);
            ensure_type_layout_resolved_impl(ctx, ty->base, depth + 1);
            return;
        case TY_STRUCT:
        case TY_UNION:
            if (ty->is_opaque)
            {
                return;
            }
            if (!ty->fields_resolved && !ty->fields_resolving)
            {
                TypeEntry *te = (TypeEntry *)
                    u64map_get_ptr(&ctx->type_to_entry, (u64)(uptr)ty);
                if (te != nullptr && te->struct_decl != nullptr &&
                    te->owner != nullptr)
                {
                    resolve_struct_fields(ctx, te->owner, te->struct_decl);
                }
            }
            if (ty->fields_resolved)
            {
                for (const StructField *sf = ty->fields; sf != nullptr;
                     sf                    = sf->next)
                {
                    ensure_type_layout_resolved_impl(ctx, sf->ty, depth + 1);
                }
            }
            return;
        default:
            return;
    }
}

static void ensure_type_layout_resolved(SemaCtx *ctx, Type *ty)
{
    ensure_type_layout_resolved_impl(ctx, ty, 0);
}

static void     topo_sort_struct(SemaCtx *ctx, TypeEntry *entry, Span ref_span);
static void     analyze_proc(SemaCtx *ctx, ModInfo *mi, Proc *fn);
static ModInfo *find_mod_by_id(const SemaCtx *ctx, u32 mod_id);

static Type *instantiate_generic_type(
    SemaCtx       *ctx,
    TypeEntry     *entry,
    const TypeArg *type_args,
    Span           inst_span,
    bool           allow_void
)
{
    if (entry == nullptr)
    {
        return &ty_error;
    }
    if (ctx->mono_depth >= MAX_MONO_DEPTH)
    {
        Diag d = {
            .stage         = DIAG_SEMA,
            .primary       = inst_span,
            .primary_msg   = "maximum generic instantiation depth exceeded",
            .secondary     = entry->span,
            .secondary_msg = "generic type declared here",
        };
        diag_emit(&d);
    }

    GenericParam *gp_head = type_entry_gen_params(entry);
    if (gp_head == nullptr)
    {
        char title_buf[128] = {};
        (void)snprintf(
            title_buf,
            sizeof(title_buf),
            "type '" STR_FMT "' is not generic",
            STR_ARG(entry->name)
        );
        Diag d = {
            .stage       = DIAG_TYPE,
            .title       = title_buf,
            .primary     = inst_span,
            .primary_msg = "unexpected generic arguments",
        };
        diag_emit(&d);
    }

    usize param_count = 0;
    usize min_args    = 0;
    for (const GenericParam *gp = gp_head; gp != nullptr; gp = gp->next)
    {
        param_count++;
        if (gp->default_type == nullptr && gp->default_expr == nullptr)
        {
            min_args = param_count;
        }
    }
    usize arg_count = 0;
    for (const TypeArg *a = type_args; a != nullptr; a = a->next)
    {
        arg_count++;
    }
    if (arg_count < min_args || arg_count > param_count)
    {
        char pri_buf[96] = {};
        if (min_args == param_count)
        {
            (void)snprintf(
                pri_buf,
                sizeof(pri_buf),
                "expected %zu generic argument(s), found %zu",
                param_count,
                arg_count
            );
        }
        else
        {
            (void)snprintf(
                pri_buf,
                sizeof(pri_buf),
                "expected %zu..%zu generic arguments, found %zu",
                min_args,
                param_count,
                arg_count
            );
        }
        Diag d = {
            .stage         = DIAG_TYPE,
            .primary       = inst_span,
            .primary_msg   = pri_buf,
            .secondary     = entry->span,
            .secondary_msg = "generic type declared here",
        };
        diag_emit(&d);
    }

    Type **bound_types    = arena_push_array(ctx->arena, Type *, param_count);
    i64   *bound_consts   = arena_push_array(ctx->arena, i64, param_count);
    bool  *bound_is_const = arena_push_array(ctx->arena, bool, param_count);

    GenEnv new_env = { .parent = nullptr, .binds = nullptr };

    const GenericParam *gp = gp_head;
    const TypeArg      *ta = type_args;
    for (usize idx = 0; idx < param_count; idx++, gp = gp->next)
    {
        if (!gp->is_const)
        {
            Type *arg_ty = nullptr;
            if (ta != nullptr)
            {
                if (ta->type_expr == nullptr)
                {
                    Diag d = {
                        .stage         = DIAG_TYPE,
                        .primary       = ta->span,
                        .primary_msg   = "expected a type argument for generic "
                                         "parameter",
                        .secondary     = gp->span,
                        .secondary_msg = "type parameter declared here",
                    };
                    diag_emit(&d);
                }
                arg_ty = resolve_type_expr(
                    ctx,
                    ta->type_expr,
                    "unknown generic type argument",
                    true
                );
                ta = ta->next;
            }
            else
            {
                ModInfo *saved_mod = ctx->cur_mod;
                GenEnv  *saved_env = ctx->gen_env;
                ctx->cur_mod       = entry->owner;
                ctx->gen_env       = &new_env;
                arg_ty             = resolve_type_expr(
                    ctx,
                    gp->default_type,
                    "unknown default generic type argument",
                    true
                );
                ctx->cur_mod = saved_mod;
                ctx->gen_env = saved_env;
            }
            bound_types[idx]    = arg_ty;
            bound_is_const[idx] = false;
            gen_env_add(ctx->arena, &new_env, gp->name, false, arg_ty, 0);
        }
        else
        {
            ModInfo *saved_mod = ctx->cur_mod;
            GenEnv  *saved_env = ctx->gen_env;
            ctx->cur_mod       = entry->owner;
            ctx->gen_env       = &new_env;
            Type *cty          = resolve_type_expr(
                ctx,
                gp->type_expr,
                "unknown const generic parameter type",
                false
            );
            ctx->cur_mod = saved_mod;
            ctx->gen_env = saved_env;

            if (!ty_is_integer(cty))
            {
                Diag d = {
                    .stage       = DIAG_TYPE,
                    .primary     = gp->span,
                    .primary_msg = "const generic parameter must have an "
                                   "integer type",
                    .found       = ty_name(cty),
                };
                diag_emit(&d);
            }

            Node *cexpr   = nullptr;
            Span  arg_sp  = {};
            bool  use_def = (ta == nullptr);
            if (!use_def)
            {
                arg_sp = ta->span;
                if (ta->expr != nullptr)
                {
                    cexpr = clone_node(ctx->arena, ta->expr);
                }
                else if (ta->type_expr != nullptr &&
                         ta->type_expr->kind == TYE_GENERIC_PARAM)
                {
                    cexpr       = arena_push(ctx->arena, Node);
                    cexpr->kind = ND_GENERIC_VAL;
                    cexpr->name = ta->type_expr->name;
                    cexpr->span = ta->span;
                }
                else if (ta->type_expr != nullptr &&
                         ta->type_expr->kind == TYE_NAME &&
                         ta->type_expr->mod_name.len == 0)
                {
                    cexpr       = arena_push(ctx->arena, Node);
                    cexpr->kind = ND_IDENT;
                    cexpr->name = ta->type_expr->name;
                    cexpr->span = ta->span;
                }
                else
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = ta->span,
                        .primary_msg = "expected a compile-time constant "
                                       "argument",
                        .secondary   = gp->span,
                        .secondary_msg =
                            "const generic parameter declared here",
                    };
                    diag_emit(&d);
                }
                ta = ta->next;
            }
            else
            {
                cexpr        = clone_node(ctx->arena, gp->default_expr);
                arg_sp       = gp->default_expr->span;
                ctx->cur_mod = entry->owner;
                ctx->gen_env = &new_env;
            }

            (void)analyze_expr_expected(ctx, &ctx->cur_mod->scope, cexpr, cty);
            i64 cval = 0;
            if (!is_const_expr(&ctx->cur_mod->scope, cexpr) ||
                !eval_const_int(&ctx->cur_mod->scope, cexpr, &cval))
            {
                ctx->cur_mod = saved_mod;
                ctx->gen_env = saved_env;
                Diag d       = {
                          .stage       = DIAG_SEMA,
                          .primary     = arg_sp,
                          .primary_msg = "generic const argument must be a "
                                         "compile-time integer constant",
                };
                diag_emit(&d);
            }
            check_init_type(
                arg_sp,
                gp->span,
                "const generic parameter declared here",
                cty,
                cexpr,
                "generic const argument type mismatch"
            );

            if (use_def)
            {
                ctx->cur_mod = saved_mod;
                ctx->gen_env = saved_env;
            }

            bound_types[idx]    = cty;
            bound_consts[idx]   = cval;
            bound_is_const[idx] = true;
            gen_env_add(ctx->arena, &new_env, gp->name, true, cty, cval);
        }
    }

    const Node *where_clauses =
        entry->kind == TY_DECL_STRUCT ? entry->struct_decl->where_clauses
        : entry->kind == TY_DECL_ENUM ? entry->enum_decl->where_clauses
                                      : entry->alias_decl->where_clauses;
    if (where_clauses != nullptr)
    {
        ModInfo  *saved_mod = ctx->cur_mod;
        GenEnv   *saved_env = ctx->gen_env;
        LspIndex *saved_lsp = g_lsp_index;
        g_lsp_index         = nullptr;
        ctx->cur_mod        = entry->owner;
        ctx->gen_env        = &new_env;
        for (const Node *wc = where_clauses; wc != nullptr; wc = wc->next)
        {
            Node *cl  = clone_node(ctx->arena, wc);
            Type *cty = analyze_expr(ctx, &entry->owner->scope, cl);
            i64   val = 0;
            if (cty->kind != TY_BOOL ||
                !is_const_expr(&entry->owner->scope, cl) ||
                !eval_const_int(&entry->owner->scope, cl, &val))
            {
                g_lsp_index  = saved_lsp;
                ctx->cur_mod = saved_mod;
                ctx->gen_env = saved_env;
                Diag d       = {
                          .stage       = DIAG_SEMA,
                          .primary     = wc->span,
                          .primary_msg = "'where' constraint must be a compile-time "
                                         "bool expression",
                };
                diag_emit(&d);
            }
            if (val == 0)
            {
                g_lsp_index         = saved_lsp;
                ctx->cur_mod        = saved_mod;
                ctx->gen_env        = saved_env;
                Str  expr_s         = wc->span.loc != nullptr
                                          ? str_from_parts(wc->span.loc, wc->span.len)
                                          : STR_LIT("where");
                char title_buf[160] = {};
                (void)snprintf(
                    title_buf,
                    sizeof(title_buf),
                    "generic 'where' constraint '" STR_FMT "' not satisfied",
                    STR_ARG(expr_s)
                );
                Diag d = {
                    .stage         = DIAG_SEMA,
                    .title         = title_buf,
                    .primary       = inst_span,
                    .primary_msg   = "constraint failed for this instantiation",
                    .secondary     = wc->span,
                    .secondary_msg = "failed 'where' constraint declared here",
                };
                diag_emit(&d);
            }
        }
        g_lsp_index  = saved_lsp;
        ctx->cur_mod = saved_mod;
        ctx->gen_env = saved_env;
    }

    // Build deterministic mangled C11 name and pretty display name
    StrBuilder cb = sb_init(ctx->arena);
    sb_append_fmt(
        &cb,
        "tnc_m%u__" STR_FMT,
        entry->owner->mod->id,
        STR_ARG(entry->name)
    );
    StrBuilder db = sb_init(ctx->arena);
    sb_append_str(&db, entry->name);
    sb_append_char(&db, '(');
    for (usize i = 0; i < param_count; i++)
    {
        if (i > 0)
        {
            sb_append_cstr(&db, ", ");
        }
        sb_append_cstr(&cb, "__");
        if (bound_is_const[i])
        {
            if (bound_consts[i] < 0)
            {
                sb_append_fmt(
                    &cb,
                    "n%llu",
                    (unsigned long long)(0ULL - (u64)bound_consts[i])
                );
            }
            else
            {
                sb_append_fmt(&cb, "%lld", (long long)bound_consts[i]);
            }
            sb_append_fmt(&db, "%lld", (long long)bound_consts[i]);
        }
        else
        {
            sb_append_str(&cb, ty_mangle(ctx->arena, bound_types[i]));
            sb_append_cstr(&db, ty_name(bound_types[i]));
        }
    }
    sb_append_char(&db, ')');

    Str mangled  = sb_to_str(&cb, ctx->arena);
    Str disp_str = sb_to_str(&db, ctx->arena);

    if (mangled.len > MAX_MANGLED_LEN)
    {
        Diag d = {
            .stage         = DIAG_SEMA,
            .primary       = inst_span,
            .primary_msg   = "mangled generic type name exceeds maximum length",
            .secondary     = entry->span,
            .secondary_msg = "generic type declared here",
        };
        diag_emit(&d);
    }

    if (entry->kind == TY_DECL_ALIAS)
    {
        Type *cached_alias =
            (Type *)strmap_get_ptr(&ctx->mono_aliases, mangled);
        if (cached_alias != nullptr)
        {
            if (!allow_void && cached_alias->kind == TY_VOID)
            {
                Diag d = {
                    .stage       = DIAG_TYPE,
                    .primary     = inst_span,
                    .primary_msg = "'void' is not a valid value type",
                };
                diag_emit(&d);
            }
            return cached_alias;
        }
        if (active_gen_contains(ctx, mangled))
        {
            Diag d = {
                .stage         = DIAG_SEMA,
                .primary       = inst_span,
                .primary_msg   = "cyclic generic type alias definition",
                .secondary     = entry->span,
                .secondary_msg = "generic alias declared here",
            };
            diag_emit(&d);
        }
        if (ctx->active_gen_depth >= MAX_MONO_DEPTH)
        {
            Diag d = {
                .stage         = DIAG_SEMA,
                .primary       = inst_span,
                .primary_msg   = "maximum generic instantiation depth exceeded",
                .secondary     = entry->span,
                .secondary_msg = "generic alias declared here",
            };
            diag_emit(&d);
        }
        ctx->active_gen_keys[ctx->active_gen_depth++] = mangled;
        ctx->mono_depth++;

        ModInfo *saved_mod = ctx->cur_mod;
        GenEnv  *saved_env = ctx->gen_env;
        ctx->cur_mod       = entry->owner;
        ctx->gen_env       = &new_env;
        Type *resolved     = &ty_error;
        if (diag_is_collecting() || diag_is_suppressed())
        {
            jmp_buf renv;
            bool    pushed = diag_recover_push(&renv);
            if (!pushed || setjmp(renv) == 0)
            {
                resolved = resolve_type_expr(
                    ctx,
                    entry->alias_decl->target,
                    "unknown target type in generic alias",
                    allow_void
                );
                if (pushed)
                {
                    diag_recover_pop();
                }
            }
        }
        else
        {
            resolved = resolve_type_expr(
                ctx,
                entry->alias_decl->target,
                "unknown target type in generic alias",
                allow_void
            );
        }
        ctx->cur_mod = saved_mod;
        ctx->gen_env = saved_env;
        ctx->mono_depth--;
        ctx->active_gen_depth--;
        if (resolved != nullptr && resolved->kind != TY_ERROR)
        {
            strmap_put_ptr(&ctx->mono_aliases, mangled, resolved);
        }
        return resolved;
    }

    Type *cached = (Type *)strmap_get_ptr(&ctx->mono_types, mangled);
    if (cached != nullptr)
    {
        return cached;
    }

    if (ctx->mono_instances >= MAX_MONO_INSTANCES)
    {
        Diag d = {
            .stage         = DIAG_SEMA,
            .primary       = inst_span,
            .primary_msg   = "maximum monomorphized instance limit exceeded",
            .secondary     = entry->span,
            .secondary_msg = "generic type declared here",
        };
        diag_emit(&d);
    }
    ctx->mono_instances++;

    if (entry->kind == TY_DECL_STRUCT)
    {
        StructDecl *tmpl = entry->struct_decl;
        Type *inst_ty    = tmpl->is_union ? ty_make_union(ctx->arena, disp_str)
                                          : ty_make_struct(ctx->arena, disp_str);
        inst_ty->owner_mod_id     = entry->owner->mod->id;
        inst_ty->owner_pkg        = entry->owner->mod->pkg;
        inst_ty->is_opaque        = tmpl->is_opaque;
        inst_ty->c_name           = arena_push_cstr(ctx->arena, mangled);
        inst_ty->gen_origin       = entry;
        inst_ty->gen_type_args    = bound_types;
        inst_ty->gen_const_args   = bound_consts;
        inst_ty->gen_arg_is_const = bound_is_const;
        inst_ty->gen_arg_count    = param_count;
        for (const Tag *t = tmpl->tags; t != nullptr; t = t->next)
        {
            if (t->kind == TAG_ALIGN)
            {
                inst_ty->align_override = (usize)t->int_val;
            }
            else if (t->kind == TAG_C_STRUCT)
            {
                inst_ty->is_c_struct = true;
            }
        }

        // Cache immediately before resolving fields to support recursive ptrs
        strmap_put_ptr(&ctx->mono_types, mangled, inst_ty);

        StructDecl *inst_sd = arena_push(ctx->arena, StructDecl);
        *inst_sd            = *tmpl;
        inst_sd->next       = nullptr;
        inst_sd->name       = disp_str;
        inst_sd->gen_params = nullptr;
        inst_sd->ty         = inst_ty;

        TypeEntry *inst_te = arena_push(ctx->arena, TypeEntry);
        *inst_te           = (TypeEntry){
                      .kind        = TY_DECL_STRUCT,
                      .vis         = entry->vis,
                      .owner       = entry->owner,
                      .name        = disp_str,
                      .span        = tmpl->span,
                      .resolved    = inst_ty,
                      .state       = RES_UNVISITED,
                      .struct_decl = inst_sd,
        };
        (void)u64map_put_ptr(&ctx->type_to_entry, (u64)(uptr)inst_ty, inst_te);

        ModInfo *volatile saved_mod   = ctx->cur_mod;
        GenEnv *volatile saved_env    = ctx->gen_env;
        LspIndex *volatile saved_lsp  = g_lsp_index;
        volatile u32 saved_mono_depth = ctx->mono_depth;
        volatile u32 saved_smono      = ctx->struct_mono_depth;
        volatile u32 saved_active_gen = ctx->active_gen_depth;
        g_lsp_index                   = nullptr;
        ctx->cur_mod                  = entry->owner;
        ctx->gen_env                  = &new_env;
        ctx->mono_depth++;
        ctx->struct_mono_depth++;
        if (diag_is_collecting() || diag_is_suppressed())
        {
            jmp_buf renv;
            bool    pushed = diag_recover_push(&renv);
            if (!pushed || setjmp(renv) == 0)
            {
                resolve_struct_fields(ctx, entry->owner, inst_sd);
                if (pushed)
                {
                    diag_recover_pop();
                }
            }
            else
            {
                (void)strmap_remove(&ctx->mono_types, mangled);
                ctx->active_gen_depth  = saved_active_gen;
                ctx->struct_mono_depth = saved_smono;
                ctx->mono_depth        = saved_mono_depth;
                g_lsp_index            = saved_lsp;
                ctx->cur_mod           = saved_mod;
                ctx->gen_env           = saved_env;
                return &ty_error;
            }
        }
        else
        {
            resolve_struct_fields(ctx, entry->owner, inst_sd);
        }
        ctx->active_gen_depth  = saved_active_gen;
        ctx->struct_mono_depth = saved_smono;
        ctx->mono_depth        = saved_mono_depth;
        g_lsp_index            = saved_lsp;
        ctx->cur_mod           = saved_mod;
        ctx->gen_env           = saved_env;

        TypeEntryNode *tn         = arena_push(ctx->arena, TypeEntryNode);
        tn->entry                 = inst_te;
        tn->next                  = ctx->pending_mono_structs;
        ctx->pending_mono_structs = tn;

        if (ctx->pass0d_done && ctx->struct_mono_depth == 0)
        {
            TypeEntryNode *pending    = ctx->pending_mono_structs;
            ctx->pending_mono_structs = nullptr;
            for (const TypeEntryNode *cur = pending; cur != nullptr;
                 cur                      = cur->next)
            {
                topo_sort_struct(ctx, cur->entry, inst_span);
            }
        }

        return inst_ty;
    }

    // TY_DECL_ENUM
    if (active_gen_contains(ctx, mangled))
    {
        Diag d = {
            .stage         = DIAG_SEMA,
            .primary       = inst_span,
            .primary_msg   = "cyclic generic enum definition",
            .secondary     = entry->span,
            .secondary_msg = "generic enum declared here",
        };
        diag_emit(&d);
    }
    if (ctx->active_gen_depth >= MAX_MONO_DEPTH)
    {
        Diag d = {
            .stage         = DIAG_SEMA,
            .primary       = inst_span,
            .primary_msg   = "maximum generic instantiation depth exceeded",
            .secondary     = entry->span,
            .secondary_msg = "generic enum declared here",
        };
        diag_emit(&d);
    }
    ctx->active_gen_keys[ctx->active_gen_depth++] = mangled;

    EnumDecl *tmpl            = entry->enum_decl;
    Type     *inst_ty         = ty_make_enum(ctx->arena, disp_str, &ty_i32);
    inst_ty->owner_mod_id     = entry->owner->mod->id;
    inst_ty->owner_pkg        = entry->owner->mod->pkg;
    inst_ty->c_name           = arena_push_cstr(ctx->arena, mangled);
    inst_ty->gen_origin       = entry;
    inst_ty->gen_type_args    = bound_types;
    inst_ty->gen_const_args   = bound_consts;
    inst_ty->gen_arg_is_const = bound_is_const;
    inst_ty->gen_arg_count    = param_count;

    VariantDecl  vhead = {};
    VariantDecl *vcur  = &vhead;
    for (const VariantDecl *vd = tmpl->variants; vd != nullptr; vd = vd->next)
    {
        VariantDecl *cv = arena_push(ctx->arena, VariantDecl);
        *cv             = *vd;
        cv->next        = nullptr;
        cv->init        = clone_node(ctx->arena, vd->init);
        vcur = vcur->next = cv;
    }

    EnumDecl *inst_ed   = arena_push(ctx->arena, EnumDecl);
    *inst_ed            = *tmpl;
    inst_ed->next       = nullptr;
    inst_ed->name       = disp_str;
    inst_ed->gen_params = nullptr;
    inst_ed->variants   = vhead.next;
    inst_ed->ty         = inst_ty;

    ModInfo     *saved_mod        = ctx->cur_mod;
    GenEnv      *saved_env        = ctx->gen_env;
    LspIndex    *saved_lsp        = g_lsp_index;
    volatile u32 saved_mono_depth = ctx->mono_depth;
    volatile u32 saved_active_gen = ctx->active_gen_depth - 1;
    g_lsp_index                   = nullptr;
    ctx->cur_mod                  = entry->owner;
    ctx->gen_env                  = &new_env;
    ctx->mono_depth++;
    if (diag_is_collecting() || diag_is_suppressed())
    {
        jmp_buf renv = {};
        if (diag_recover_push(&renv))
        {
            if (setjmp(renv) == 0)
            {
                resolve_enum_decl(ctx, entry->owner, inst_ed);
                diag_recover_pop();
            }
        }
        else
        {
            resolve_enum_decl(ctx, entry->owner, inst_ed);
        }
    }
    else
    {
        resolve_enum_decl(ctx, entry->owner, inst_ed);
    }
    ctx->mono_depth       = saved_mono_depth;
    ctx->active_gen_depth = saved_active_gen;
    g_lsp_index           = saved_lsp;
    ctx->cur_mod          = saved_mod;
    ctx->gen_env          = saved_env;

    strmap_put_ptr(&ctx->mono_types, mangled, inst_ty);

    if (ctx->mono_enums_tail == nullptr)
    {
        ctx->mono_enums_head = inst_ed;
        ctx->mono_enums_tail = inst_ed;
    }
    else
    {
        ctx->mono_enums_tail->next = inst_ed;
        ctx->mono_enums_tail       = inst_ed;
    }

    return inst_ty;
}

// Resolves a type name from source (built-ins + user-defined structs, enums,
// and type aliases). When `allow_void` is false, `void` is rejected.
static Type *resolve_type_name(
    SemaCtx    *ctx,
    Str         name,
    Span        span,
    const char *msg,
    bool        allow_void
)
{
    Type *ty = ty_from_name(name);
    if (ty == nullptr && ctx != nullptr)
    {
        TypeEntry *entry =
            (TypeEntry *)strmap_get_ptr(&ctx->cur_mod->types, name);
        if (entry != nullptr)
        {
            check_not_glob_ambiguous(ctx->cur_mod, name, GLOB_NS_TYPE, span);
        }
        if (entry != nullptr)
        {
            if (type_entry_is_generic(entry))
            {
                char title_buf[128] = {};
                (void)snprintf(
                    title_buf,
                    sizeof(title_buf),
                    "generic type '" STR_FMT "' requires type arguments",
                    STR_ARG(name)
                );
                Diag d = {
                    .stage         = DIAG_TYPE,
                    .title         = title_buf,
                    .primary       = span,
                    .primary_msg   = "missing generic arguments",
                    .secondary     = entry->span,
                    .secondary_msg = "generic type declared here",
                };
                diag_emit(&d);
            }
            ty = resolve_type_entry(ctx, entry, span);
            if (g_lsp_index != nullptr)
            {
                Span dspan = span_make(entry->name.ptr, (u32)entry->name.len);
                lsp_record(
                    lsp_kind_for_type_entry(entry, ty),
                    false,
                    entry->name,
                    span,
                    dspan,
                    lsp_fmt_type_hover(g_lsp_index->arena, ty, entry)
                );
            }
        }
    }

    if (ty == nullptr)
    {
        static const char *const TYPE_NAMES[] = {
            "void",  "bool",  "char", "i8",  "i16",   "i32",
            "i64",   "isize", "u8",   "u16", "u32",   "u64",
            "usize", "f32",   "f64",  "str", "c_str", "c_int",
        };
        char found_buf[64] = {};
        char title_buf[96] = {};
        char help_buf[96]  = {};
        (void)snprintf(found_buf, sizeof(found_buf), STR_FMT, STR_ARG(name));
        (void)snprintf(title_buf, sizeof(title_buf), "%s '%s'", msg, found_buf);

        const char *help = suggest_type_alias(name);
        if (help == nullptr)
        {
            const char *closest = diag_find_closest_cstr(
                name,
                TYPE_NAMES,
                sizeof(TYPE_NAMES) / sizeof(TYPE_NAMES[0]),
                2
            );
            if (closest != nullptr)
            {
                (void)snprintf(
                    help_buf,
                    sizeof(help_buf),
                    "did you mean '%s'?",
                    closest
                );
                help = help_buf;
            }
        }

        Diag d = {
            .stage       = DIAG_TYPE,
            .title       = title_buf,
            .primary     = span,
            .primary_msg = "unknown type",
            .found       = found_buf,
            .expected    = allow_void ? "void, bool, char, i8..i64, isize, "
                                        "u8..u64, usize, f32, f64, str, c_str"
                                      : "bool, char, i8..i64, isize, u8..u64, "
                                        "usize, f32, f64, str, c_str",
            .help        = help,
        };
        diag_emit(&d);
    }

    if (!allow_void && ty->kind == TY_VOID)
    {
        Diag d = {
            .stage       = DIAG_TYPE,
            .primary     = span,
            .primary_msg = "'void' is not a valid value type",
            .found       = "void",
            .expected    = "a concrete value type",
        };
        diag_emit(&d);
    }

    return ty;
}

// Recursively resolves a parsed TypeExpr into a canonical Type*.
static Type *resolve_type_expr(
    SemaCtx        *ctx,
    const TypeExpr *te,
    const char     *msg,
    bool            allow_void
)
{
    if (te == nullptr)
    {
        return &ty_void;
    }

    switch (te->kind)
    {
        case TYE_NAME:
            {
                if (te->mod_name.len > 0)
                {
                    ModInfo *ns =
                        resolve_namespace_path(ctx, te->mod_name, te->span);
                    if (ns == nullptr)
                    {
                        char title_buf[96] = {};
                        (void)snprintf(
                            title_buf,
                            sizeof(title_buf),
                            "unknown module namespace '" STR_FMT "'",
                            STR_ARG(te->mod_name)
                        );
                        Diag d = {
                            .stage       = DIAG_TYPE,
                            .title       = title_buf,
                            .primary     = te->span,
                            .primary_msg = "namespace not imported",
                        };
                        diag_emit(&d);
                    }

                    ExportEntry *exp =
                        lookup_mod_export(ctx, ns, te->name, te->span);
                    if (exp->kind != EXP_TYPE)
                    {
                        Diag d = {
                            .stage       = DIAG_TYPE,
                            .primary     = te->span,
                            .primary_msg = "expected a type in module "
                                           "namespace",
                        };
                        diag_emit(&d);
                    }

                    Type *ty =
                        resolve_type_entry(ctx, exp->type_entry, te->span);
                    if (g_lsp_index != nullptr)
                    {
                        Span dspan = span_make(
                            exp->type_entry->name.ptr,
                            (u32)exp->type_entry->name.len
                        );
                        lsp_record(
                            lsp_kind_for_type_entry(exp->type_entry, ty),
                            false,
                            exp->type_entry->name,
                            span_make(te->name.ptr, (u32)te->name.len),
                            dspan,
                            lsp_fmt_type_hover(
                                g_lsp_index->arena,
                                ty,
                                exp->type_entry
                            )
                        );
                    }
                    if (!allow_void && ty->kind == TY_VOID)
                    {
                        Diag d = {
                            .stage       = DIAG_TYPE,
                            .primary     = te->span,
                            .primary_msg = "'void' is not a valid value type",
                        };
                        diag_emit(&d);
                    }
                    return ty;
                }
                return resolve_type_name(
                    ctx,
                    te->name,
                    te->span,
                    msg,
                    allow_void
                );
            }

        case TYE_PTR:
            {
                Type *base = resolve_type_expr(ctx, te->inner, msg, true);
                return ty_make_ptr(ctx->arena, base, te->is_mut);
            }

        case TYE_MPTR:
            {
                if (te->inner == nullptr)
                {
                    return &ty_error;
                }
                Type *base = resolve_type_expr(ctx, te->inner, msg, false);
                check_not_opaque(
                    base,
                    te->inner->span,
                    "as a multi-pointer element type"
                );
                return ty_make_mptr(ctx->arena, base, te->is_mut);
            }

        case TYE_FN:
            {
                TypeList  phead = {};
                TypeList *pcur  = &phead;
                for (const Param *p = te->params; p != nullptr; p = p->next)
                {
                    Type *pty = resolve_type_expr(
                        ctx,
                        p->type_expr,
                        "unknown function pointer parameter type",
                        false
                    );
                    TypeList *tl = arena_push(ctx->arena, TypeList);
                    tl->ty       = pty;
                    pcur = pcur->next = tl;
                }
                Type *ret = te->inner != nullptr
                                ? resolve_type_expr(
                                      ctx,
                                      te->inner,
                                      "unknown function pointer return type",
                                      true
                                  )
                                : &ty_void;
                return intern_fn_type(ctx, phead.next, ret, te->is_variadic);
            }

        case TYE_REF:
            {
                if (te->inner == nullptr)
                {
                    return &ty_error;
                }
                Type *base = resolve_type_expr(ctx, te->inner, msg, false);
                check_not_opaque(base, te->inner->span, "behind a reference");
                return ty_make_ref(ctx->arena, base, te->is_mut);
            }

        case TYE_SLICE:
            {
                if (te->inner == nullptr)
                {
                    return &ty_error;
                }
                Type *elem = resolve_type_expr(ctx, te->inner, msg, false);
                check_not_opaque(
                    elem,
                    te->inner->span,
                    "as a slice element type"
                );
                return intern_slice_type(ctx, elem, te->is_mut);
            }

        case TYE_ERR_UNION:
            {
                if (te->err_type == nullptr || te->inner == nullptr)
                {
                    return &ty_error;
                }
                Type *err_ty = resolve_type_expr(
                    ctx,
                    te->err_type,
                    "unknown error type",
                    false
                );
                if (!ty_is_error_enum(err_ty))
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = te->err_type->span,
                        .primary_msg = "left side of '!' must be an error enum",
                        .found       = ty_name(err_ty),
                        .help =
                            "declare the enum with `enum Name : error { ... }`",
                    };
                    diag_emit(&d);
                }

                Type *ok_ty = resolve_type_expr(
                    ctx,
                    te->inner,
                    "unknown ok type in error union",
                    true
                );
                check_not_opaque(
                    ok_ty,
                    te->inner->span,
                    "as an error union payload type"
                );
                if (ty_eq(err_ty, ok_ty))
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = te->span,
                        .primary_msg = "error union ok type cannot be the same "
                                       "as its error type",
                    };
                    diag_emit(&d);
                }
                return intern_err_union_type(ctx, err_ty, ok_ty);
            }

        case TYE_GENERIC_PARAM:
            {
                const GenBind *b = gen_env_lookup(ctx->gen_env, te->name);
                if (b == nullptr)
                {
                    char title_buf[128] = {};
                    (void)snprintf(
                        title_buf,
                        sizeof(title_buf),
                        "unbound generic type parameter '$" STR_FMT "'",
                        STR_ARG(te->name)
                    );
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .title       = title_buf,
                        .primary     = te->span,
                        .primary_msg = "generic parameter not bound in this "
                                       "context",
                    };
                    diag_emit(&d);
                }
                if (b->is_const)
                {
                    char title_buf[128] = {};
                    (void)snprintf(
                        title_buf,
                        sizeof(title_buf),
                        "const generic parameter '$" STR_FMT
                        "' cannot be used as a type",
                        STR_ARG(te->name)
                    );
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .title       = title_buf,
                        .primary     = te->span,
                        .primary_msg = "expected a type parameter, found const "
                                       "parameter",
                    };
                    diag_emit(&d);
                }
                if (b->is_pack || b->ty == nullptr)
                {
                    char title_buf[128] = {};
                    (void)snprintf(
                        title_buf,
                        sizeof(title_buf),
                        "variadic pack type parameter '$" STR_FMT
                        "' cannot be used as a single value type",
                        STR_ARG(te->name)
                    );
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .title       = title_buf,
                        .primary     = te->span,
                        .primary_msg = "expected a single type, found variadic "
                                       "pack parameter",
                    };
                    diag_emit(&d);
                }
                if (!allow_void && b->ty->kind == TY_VOID)
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = te->span,
                        .primary_msg = "'void' is not a valid value type",
                    };
                    diag_emit(&d);
                }
                return b->ty;
            }

        case TYE_GENERIC_INST:
            {
                TypeEntry *entry = nullptr;
                if (te->mod_name.len > 0)
                {
                    ModInfo *ns =
                        resolve_namespace_path(ctx, te->mod_name, te->span);
                    if (ns == nullptr)
                    {
                        char title_buf[96] = {};
                        (void)snprintf(
                            title_buf,
                            sizeof(title_buf),
                            "unknown module namespace '" STR_FMT "'",
                            STR_ARG(te->mod_name)
                        );
                        Diag d = {
                            .stage       = DIAG_TYPE,
                            .title       = title_buf,
                            .primary     = te->span,
                            .primary_msg = "namespace not imported",
                        };
                        diag_emit(&d);
                    }
                    ExportEntry *exp =
                        lookup_mod_export(ctx, ns, te->name, te->span);
                    if (exp->kind != EXP_TYPE)
                    {
                        Diag d = {
                            .stage       = DIAG_TYPE,
                            .primary     = te->span,
                            .primary_msg = "expected a generic type in module "
                                           "namespace",
                        };
                        diag_emit(&d);
                    }
                    entry = exp->type_entry;
                }
                else
                {
                    entry = (TypeEntry *)
                        strmap_get_ptr(&ctx->cur_mod->types, te->name);
                    if (entry != nullptr)
                    {
                        check_not_glob_ambiguous(
                            ctx->cur_mod,
                            te->name,
                            GLOB_NS_TYPE,
                            te->span
                        );
                    }
                    if (entry == nullptr)
                    {
                        char title_buf[96] = {};
                        (void)snprintf(
                            title_buf,
                            sizeof(title_buf),
                            "unknown generic type '" STR_FMT "'",
                            STR_ARG(te->name)
                        );
                        Diag d = {
                            .stage       = DIAG_TYPE,
                            .title       = title_buf,
                            .primary     = te->span,
                            .primary_msg = "type not found",
                        };
                        diag_emit(&d);
                    }
                }
                Type *inst_ty = instantiate_generic_type(
                    ctx,
                    entry,
                    te->type_args,
                    te->span,
                    allow_void
                );
                if (g_lsp_index != nullptr)
                {
                    Span use_sp = span_make(te->name.ptr, (u32)te->name.len);
                    Span def_sp =
                        span_make(entry->name.ptr, (u32)entry->name.len);
                    Str hover = (entry->kind == TY_DECL_ALIAS)
                                    ? lsp_fmt_generic_type_entry_hover(
                                          g_lsp_index->arena,
                                          entry
                                      )
                                    : lsp_fmt_type_hover(
                                          g_lsp_index->arena,
                                          inst_ty,
                                          entry
                                      );
                    Str doc =
                        entry->kind == TY_DECL_STRUCT ? entry->struct_decl->doc
                        : entry->kind == TY_DECL_ENUM ? entry->enum_decl->doc
                                                      : entry->alias_decl->doc;
                    (void)lsp_mark_pkg(
                        lsp_record_typed(
                            lsp_kind_for_type_entry(entry, inst_ty),
                            false,
                            entry->vis != VIS_PRIVATE,
                            entry->name,
                            STR_EMPTY,
                            ty_name(inst_ty),
                            use_sp,
                            def_sp,
                            hover,
                            doc
                        ),
                        entry->vis
                    );
                }
                return inst_ty;
            }

        case TYE_ARRAY:
            {
                Type *elem  = resolve_type_expr(ctx, te->inner, msg, false);
                Node *len_n = ctx->gen_env != nullptr
                                  ? clone_node(ctx->arena, te->len_expr)
                                  : te->len_expr;
                Type *lty   = analyze_expr_expected(
                    ctx,
                    &ctx->cur_mod->scope,
                    len_n,
                    &ty_usize
                );
                i64 len_val = 0;
                if (!ty_is_integer(lty) ||
                    !is_const_expr(&ctx->cur_mod->scope, len_n) ||
                    !eval_const_int(&ctx->cur_mod->scope, len_n, &len_val))
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = len_n->span,
                        .primary_msg = "array length must be a compile-time "
                                       "integer constant",
                    };
                    diag_emit(&d);
                }
                if (len_val <= 0)
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = len_n->span,
                        .primary_msg = "array length must be greater than zero",
                    };
                    diag_emit(&d);
                }
                check_not_opaque(
                    elem,
                    te->inner->span,
                    "as an array element type"
                );
                ensure_type_layout_resolved(ctx, elem);
                usize elem_sz = ty_size(elem);
                if (elem_sz > 0 && (usize)len_val > USIZE_MAX_VAL / elem_sz)
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = te->span,
                        .primary_msg = "array byte size overflows platform "
                                       "address space",
                    };
                    diag_emit(&d);
                }
                return intern_array_type(ctx, elem, (usize)len_val);
            }
    }

    return &ty_error;
}

// Checks that `init` matches `expected`, updating literal node types on fit
// so codegen emits matching C integer suffixes.
static void check_init_type(
    Span        span,
    Span        sec_span,
    const char *sec_msg,
    Type       *expected,
    Node       *init,
    const char *msg
)
{
    if (init == nullptr || expected == nullptr)
    {
        return;
    }

    Type *actual = init->ty;
    if (actual == nullptr)
    {
        actual = &ty_error;
    }

    if (actual->kind == TY_C_RAW)
    {
        init->ty = expected;
        return;
    }

    if (ty_eq(expected, actual))
    {
        return;
    }

    // Implicit mut-to-const downgrade: `*mut T -> *T`, `[*]mut T -> [*]T`,
    // `&mut T -> &T`.
    if (ty_is_ptr_or_ref(expected) && actual->kind == expected->kind &&
        !expected->is_mut && actual->is_mut &&
        ty_eq(expected->base, actual->base))
    {
        return;
    }

    // Pointer-to-multi-pointer coercion: `*T -> [*]T`, `*mut T -> [*]mut T /
    // [*]T`.
    if (expected->kind == TY_MPTR && actual->kind == TY_PTR &&
        (!expected->is_mut || actual->is_mut) &&
        ty_eq(expected->base, actual->base))
    {
        return;
    }

    // Implicit mut-to-const slice downgrade: `[]mut T -> []T`.
    if (expected->kind == TY_SLICE && actual->kind == TY_SLICE &&
        !expected->is_mut && actual->is_mut &&
        ty_eq(expected->base, actual->base))
    {
        actual->ro_pair = expected;
        init->coerce_ty = expected;
        return;
    }

    // `nullptr` coerces to any raw pointer (`*T`, `[*]T`) or function pointer
    // (`TY_FN`).
    if ((expected->kind == TY_PTR || expected->kind == TY_MPTR ||
         expected->kind == TY_FN) &&
        actual->kind == TY_NULL)
    {
        init->ty = expected;
        return;
    }

    if (expected->kind == TY_REF && actual->kind == TY_NULL)
    {
        Diag d = {
            .stage         = DIAG_TYPE,
            .title         = msg,
            .primary       = span,
            .primary_msg   = "cannot assign 'nullptr' to a reference",
            .secondary     = sec_span,
            .secondary_msg = sec_msg,
            .found         = "nullptr",
            .expected      = ty_name(expected),
            .note          = "references are always non-null in Tinoc",
            .help          = "use a raw pointer ('*T' or '*mut T') for "
                             "nullable values",
        };
        diag_emit(&d);
    }

    if (is_untyped_int_expr(init) && ty_is_integer(expected) &&
        untyped_int_expr_fits(init, expected))
    {
        set_literal_type(init, expected);
        return;
    }

    if (is_untyped_float_expr(init) && ty_is_float(expected))
    {
        set_literal_type(init, expected);
        return;
    }

    if (init->kind == ND_CHAR && ty_is_integer(expected) &&
        int_lit_fits_in_type((u64)init->val, false, expected))
    {
        return;
    }

    // String literals and nullptr coerce zero-cost to c_str.
    if (expected->kind == TY_CSTR &&
        (init->kind == ND_STR || init->kind == ND_NULL))
    {
        init->ty = expected;
        return;
    }

    char pri_buf[96]  = {};
    char help_buf[96] = {};
    (void)snprintf(
        pri_buf,
        sizeof(pri_buf),
        "has type '%s', expected '%s'",
        ty_name(actual),
        ty_name(expected)
    );

    const char *help     = nullptr;
    bool        can_cast = (ty_is_numeric(actual) && ty_is_numeric(expected)) ||
                    (actual->kind == TY_BOOL && ty_is_integer(expected)) ||
                    (ty_is_integer(actual) && expected->kind == TY_BOOL);
    if (can_cast)
    {
        (void)snprintf(
            help_buf,
            sizeof(help_buf),
            "convert explicitly with '@cast(%s, ...)'",
            ty_name(expected)
        );
        help = help_buf;
    }

    Diag d = {
        .stage         = DIAG_TYPE,
        .title         = msg,
        .primary       = span,
        .primary_msg   = pri_buf,
        .secondary     = sec_span,
        .secondary_msg = sec_msg,
        .found         = ty_name(actual),
        .expected      = ty_name(expected),
        .help          = help,
    };
    diag_emit(&d);
}

// Evaluates a compile-time string expression (`"a"`, `const S`, `"a" ++ "b"`).
static bool eval_const_str_depth(
    Arena      *arena,
    Scope      *scope,
    const Node *node,
    Str        *out,
    u32         depth
)
{
    if (node == nullptr || depth >= MAX_CONST_DEPTH)
    {
        return false;
    }
    if (node->kind == ND_STR)
    {
        *out = node->str;
        return true;
    }
    if (node->kind == ND_IDENT)
    {
        if (node->c_name.len > 0)
        {
            if (node->is_const && node->bool_val && node->ty != nullptr &&
                node->ty->kind == TY_STR)
            {
                *out = node->str;
                return true;
            }
            Symbol *sym = scope_lookup(scope, node->name);
            if (sym != nullptr && str_eq(sym->c_name, node->c_name))
            {
                if (!sym->is_const)
                {
                    return false;
                }
                if (sym->has_const_str)
                {
                    *out = sym->const_str;
                    return true;
                }
                if (sym->const_init != nullptr)
                {
                    return eval_const_str_depth(
                        arena,
                        scope,
                        sym->const_init,
                        out,
                        depth + 1
                    );
                }
            }
            return false;
        }
        Symbol *sym = scope_lookup(scope, node->name);
        if (sym != nullptr)
        {
            if (!sym->is_const)
            {
                return false;
            }
            if (sym->has_const_str)
            {
                *out = sym->const_str;
                return true;
            }
            if (sym->const_init != nullptr)
            {
                return eval_const_str_depth(
                    arena,
                    scope,
                    sym->const_init,
                    out,
                    depth + 1
                );
            }
            return false;
        }
        if (node->is_const && node->bool_val && node->ty != nullptr &&
            node->ty->kind == TY_STR)
        {
            *out = node->str;
            return true;
        }
        return false;
    }
    if (node->kind == ND_STR_CONCAT)
    {
        if (arena == nullptr)
        {
            return false;
        }
        Str a = STR_EMPTY;
        Str b = STR_EMPTY;
        if (!eval_const_str_depth(arena, scope, node->lhs, &a, depth + 1) ||
            !eval_const_str_depth(arena, scope, node->rhs, &b, depth + 1))
        {
            return false;
        }
        if (a.len > mb(16) || b.len > mb(16) - a.len)
        {
            return false;
        }
        StrBuilder sb = sb_init(arena);
        sb_append_str(&sb, a);
        sb_append_str(&sb, b);
        *out = sb_to_str(&sb, arena);
        return true;
    }
    return false;
}

static bool
eval_const_str(Arena *arena, Scope *scope, const Node *node, Str *out)
{
    return eval_const_str_depth(arena, scope, node, out, 0);
}

// Evaluates a compile-time integer/char/bool expression to `i64` for switch
static i64 truncate_int_to_type(i64 v, const Type *ty)
{
    if (ty == nullptr)
    {
        return v;
    }
    if (ty->kind == TY_ENUM)
    {
        ty = ty->base;
    }
    if (ty == nullptr)
    {
        return v;
    }
    switch (ty->kind)
    {
        case TY_BOOL:
            return v != 0 ? 1 : 0;
        case TY_I8:
            return (i64)(i8)v;
        case TY_I16:
            return (i64)(i16)v;
        case TY_I32:
            return (i64)(i32)v;
        case TY_I64:
            return v;
        case TY_ISIZE:
            return (i64)(isize)v;
        case TY_CHAR:
        case TY_U8:
            return (i64)(u8)v;
        case TY_U16:
            return (i64)(u16)v;
        case TY_U32:
            return (i64)(u32)v;
        case TY_U64:
            return v;
        case TY_USIZE:
            return (i64)(u64)(usize)v;
        default:
            return v;
    }
}

// duplicate-case checking. Returns false if the expression cannot be folded.
static bool const_signed_bounds(const Type *ty, i64 *lo_out, i64 *hi_out)
{
    if (ty == nullptr || !ty_is_signed(ty))
    {
        return false;
    }
    usize sz = ty_size(ty);
    switch (sz)
    {
        case 1:
            *lo_out = INT8_MIN;
            *hi_out = INT8_MAX;
            return true;
        case 2:
            *lo_out = INT16_MIN;
            *hi_out = INT16_MAX;
            return true;
        case 4:
            *lo_out = INT32_MIN;
            *hi_out = INT32_MAX;
            return true;
        case 8:
            *lo_out = INT64_MIN;
            *hi_out = INT64_MAX;
            return true;
        default:
            return false;
    }
}

static bool eval_const_int_depth_ex(
    Scope      *scope,
    const Node *node,
    i64        *out,
    u32         depth,
    bool       *overflowed
);

static bool
eval_const_int_depth(Scope *scope, const Node *node, i64 *out, u32 depth)
{
    return eval_const_int_depth_ex(scope, node, out, depth, nullptr);
}

static bool eval_const_int_depth_ex(
    Scope      *scope,
    const Node *node,
    i64        *out,
    u32         depth,
    bool       *overflowed
)
{
    if (node == nullptr || depth >= MAX_CONST_DEPTH)
    {
        return false;
    }

    switch (node->kind)
    {
        case ND_NUM:
        case ND_GENERIC_VAL:
        case ND_CHAR:
        case ND_ENUM_LIT:
            *out = node->val;
            return true;

        case ND_FIELD:
            if (node->lhs != nullptr && node->lhs->ty != nullptr &&
                node->lhs->ty->kind == TY_ARRAY &&
                str_eq_cstr(node->name, "len") &&
                is_const_expr(scope, node->lhs))
            {
                *out = (i64)node->lhs->ty->array_len;
                return true;
            }
            return false;

        case ND_BOOL:
            *out = node->bool_val ? 1 : 0;
            return true;

        case ND_IDENT:
            {
                if (node->c_name.len > 0)
                {
                    if (node->is_const && node->bool_val &&
                        (node->ty == nullptr || node->ty->kind != TY_STR))
                    {
                        *out = node->val;
                        return true;
                    }
                    Symbol *sym = scope_lookup(scope, node->name);
                    if (sym != nullptr && str_eq(sym->c_name, node->c_name))
                    {
                        if (!sym->is_const)
                        {
                            return false;
                        }
                        if (sym->has_const_val)
                        {
                            *out = sym->const_val;
                            return true;
                        }
                        if (sym->const_init == nullptr)
                        {
                            return false;
                        }
                        return eval_const_int_depth(
                            scope,
                            sym->const_init,
                            out,
                            depth + 1
                        );
                    }
                    return false;
                }
                Symbol *sym = scope_lookup(scope, node->name);
                if (sym != nullptr)
                {
                    if (!sym->is_const)
                    {
                        return false;
                    }
                    if (sym->has_const_val)
                    {
                        *out = sym->const_val;
                        return true;
                    }
                    if (sym->const_init == nullptr)
                    {
                        return false;
                    }
                    return eval_const_int_depth(
                        scope,
                        sym->const_init,
                        out,
                        depth + 1
                    );
                }
                if (node->is_const && node->bool_val &&
                    (node->ty == nullptr || node->ty->kind != TY_STR))
                {
                    *out = node->val;
                    return true;
                }
                return false;
            }

        case ND_POS:
            return eval_const_int_depth_ex(
                scope,
                node->lhs,
                out,
                depth + 1,
                overflowed
            );

        case ND_NEG:
            {
                i64 v = 0;
                if (!eval_const_int_depth_ex(
                        scope,
                        node->lhs,
                        &v,
                        depth + 1,
                        overflowed
                    ))
                {
                    return false;
                }
                i64 lo = 0;
                i64 hi = 0;
                if (const_signed_bounds(node->ty, &lo, &hi))
                {
                    if (node->lhs != nullptr && node->lhs->kind == ND_NUM)
                    {
                        i64 res = (i64)(0ULL - (u64)v);
                        if (v < 0 || res < lo || res > hi)
                        {
                            if (overflowed != nullptr)
                            {
                                *overflowed = true;
                            }
                            return false;
                        }
                    }
                    else
                    {
                        i64 sv = truncate_int_to_type(v, node->ty);
                        if (sv == lo)
                        {
                            if (overflowed != nullptr)
                            {
                                *overflowed = true;
                            }
                            return false;
                        }
                    }
                }
                *out = truncate_int_to_type((i64)(0ULL - (u64)v), node->ty);
                return true;
            }

        case ND_NOT:
            {
                i64 v = 0;
                if (!eval_const_int_depth(scope, node->lhs, &v, depth + 1))
                {
                    return false;
                }
                *out = (v == 0) ? 1 : 0;
                return true;
            }

        case ND_BITNOT:
            {
                i64 v = 0;
                if (!eval_const_int_depth(scope, node->lhs, &v, depth + 1))
                {
                    return false;
                }
                *out = truncate_int_to_type((i64)(~(u64)v), node->ty);
                return true;
            }

        case ND_LOGAND:
            {
                i64 lv = 0;
                if (!eval_const_int_depth(scope, node->lhs, &lv, depth + 1))
                {
                    return false;
                }
                if (lv == 0)
                {
                    *out = 0;
                    return true;
                }
                i64 rv = 0;
                if (!eval_const_int_depth(scope, node->rhs, &rv, depth + 1))
                {
                    return false;
                }
                *out = (rv != 0) ? 1 : 0;
                return true;
            }
        case ND_LOGOR:
            {
                i64 lv = 0;
                if (!eval_const_int_depth(scope, node->lhs, &lv, depth + 1))
                {
                    return false;
                }
                if (lv != 0)
                {
                    *out = 1;
                    return true;
                }
                i64 rv = 0;
                if (!eval_const_int_depth(scope, node->rhs, &rv, depth + 1))
                {
                    return false;
                }
                *out = (rv != 0) ? 1 : 0;
                return true;
            }

        case ND_ADD:
        case ND_SUB:
        case ND_MUL:
        case ND_DIV:
        case ND_MOD:
        case ND_SHL:
        case ND_SHR:
        case ND_BITAND:
        case ND_BITXOR:
        case ND_BITOR:
        case ND_EQ:
        case ND_NE:
            {
                if (node->lhs != nullptr && node->rhs != nullptr &&
                    node->lhs->ty != nullptr && node->rhs->ty != nullptr &&
                    node->lhs->ty->kind == TY_STR &&
                    node->rhs->ty->kind == TY_STR)
                {
                    Str  ls = STR_EMPTY;
                    Str  rs = STR_EMPTY;
                    bool need_tmp =
                        (node->lhs->kind == ND_STR_CONCAT ||
                         node->rhs->kind == ND_STR_CONCAT);
                    Arena  eq_arena = {};
                    Arena *eq_ap    = nullptr;
                    if (need_tmp)
                    {
                        eq_arena = arena_create(kb(1));
                        eq_ap    = &eq_arena;
                    }
                    bool ok = eval_const_str(eq_ap, scope, node->lhs, &ls) &&
                              eval_const_str(eq_ap, scope, node->rhs, &rs);
                    bool eq = ok && str_eq(ls, rs);
                    if (need_tmp)
                    {
                        arena_destroy(&eq_arena);
                    }
                    if (ok)
                    {
                        *out =
                            (node->kind == ND_EQ) ? (eq ? 1 : 0) : (eq ? 0 : 1);
                        return true;
                    }
                    return false;
                }
            }
            // fallthrough
        case ND_LT:
        case ND_LE:
        case ND_GT:
        case ND_GE:
            {
                i64 lv = 0;
                i64 rv = 0;
                if (!eval_const_int_depth_ex(
                        scope,
                        node->lhs,
                        &lv,
                        depth + 1,
                        overflowed
                    ) ||
                    !eval_const_int_depth_ex(
                        scope,
                        node->rhs,
                        &rv,
                        depth + 1,
                        overflowed
                    ))
                {
                    return false;
                }
                switch (node->kind)
                {
                    case ND_ADD:
                        {
                            i64 lo = 0;
                            i64 hi = 0;
                            if (const_signed_bounds(node->ty, &lo, &hi))
                            {
                                i64 slv = truncate_int_to_type(lv, node->ty);
                                i64 srv = truncate_int_to_type(rv, node->ty);
                                i64 res = 0;
                                if (__builtin_add_overflow(slv, srv, &res) ||
                                    res < lo || res > hi)
                                {
                                    if (overflowed != nullptr)
                                    {
                                        *overflowed = true;
                                    }
                                    return false;
                                }
                                *out = res;
                                return true;
                            }
                            *out = truncate_int_to_type(
                                (i64)((u64)lv + (u64)rv),
                                node->ty
                            );
                            return true;
                        }
                    case ND_SUB:
                        {
                            i64 lo = 0;
                            i64 hi = 0;
                            if (const_signed_bounds(node->ty, &lo, &hi))
                            {
                                i64 slv = truncate_int_to_type(lv, node->ty);
                                i64 srv = truncate_int_to_type(rv, node->ty);
                                i64 res = 0;
                                if (__builtin_sub_overflow(slv, srv, &res) ||
                                    res < lo || res > hi)
                                {
                                    if (overflowed != nullptr)
                                    {
                                        *overflowed = true;
                                    }
                                    return false;
                                }
                                *out = res;
                                return true;
                            }
                            *out = truncate_int_to_type(
                                (i64)((u64)lv - (u64)rv),
                                node->ty
                            );
                            return true;
                        }
                    case ND_MUL:
                        {
                            i64 lo = 0;
                            i64 hi = 0;
                            if (const_signed_bounds(node->ty, &lo, &hi))
                            {
                                i64 slv = truncate_int_to_type(lv, node->ty);
                                i64 srv = truncate_int_to_type(rv, node->ty);
                                i64 res = 0;
                                if (__builtin_mul_overflow(slv, srv, &res) ||
                                    res < lo || res > hi)
                                {
                                    if (overflowed != nullptr)
                                    {
                                        *overflowed = true;
                                    }
                                    return false;
                                }
                                *out = res;
                                return true;
                            }
                            *out = truncate_int_to_type(
                                (i64)((u64)lv * (u64)rv),
                                node->ty
                            );
                            return true;
                        }
                    case ND_DIV:
                        {
                            bool is_u = (node->ty != nullptr &&
                                         ty_is_unsigned(node->ty)) ||
                                        (node->lhs != nullptr &&
                                         node->lhs->ty != nullptr &&
                                         ty_is_unsigned(node->lhs->ty));
                            if (is_u)
                            {
                                u64 ulv =
                                    (u64)truncate_int_to_type(lv, node->ty);
                                u64 urv =
                                    (u64)truncate_int_to_type(rv, node->ty);
                                if (urv == 0)
                                {
                                    return false;
                                }
                                *out = truncate_int_to_type(
                                    (i64)(ulv / urv),
                                    node->ty
                                );
                                return true;
                            }
                            i64 slv = truncate_int_to_type(lv, node->ty);
                            i64 srv = truncate_int_to_type(rv, node->ty);
                            if (srv == 0)
                            {
                                return false;
                            }
                            i64 lo = 0;
                            i64 hi = 0;
                            if (const_signed_bounds(node->ty, &lo, &hi) &&
                                slv == lo && srv == -1)
                            {
                                if (overflowed != nullptr)
                                {
                                    *overflowed = true;
                                }
                                return false;
                            }
                            if (slv == INT64_MIN && srv == -1)
                            {
                                if (overflowed != nullptr)
                                {
                                    *overflowed = true;
                                }
                                return false;
                            }
                            *out = truncate_int_to_type(slv / srv, node->ty);
                            return true;
                        }
                    case ND_MOD:
                        {
                            bool is_u = (node->ty != nullptr &&
                                         ty_is_unsigned(node->ty)) ||
                                        (node->lhs != nullptr &&
                                         node->lhs->ty != nullptr &&
                                         ty_is_unsigned(node->lhs->ty));
                            if (is_u)
                            {
                                u64 ulv =
                                    (u64)truncate_int_to_type(lv, node->ty);
                                u64 urv =
                                    (u64)truncate_int_to_type(rv, node->ty);
                                if (urv == 0)
                                {
                                    return false;
                                }
                                *out = truncate_int_to_type(
                                    (i64)(ulv % urv),
                                    node->ty
                                );
                                return true;
                            }
                            i64 slv = truncate_int_to_type(lv, node->ty);
                            i64 srv = truncate_int_to_type(rv, node->ty);
                            if (srv == 0)
                            {
                                return false;
                            }
                            i64 lo = 0;
                            i64 hi = 0;
                            if (const_signed_bounds(node->ty, &lo, &hi) &&
                                slv == lo && srv == -1)
                            {
                                if (overflowed != nullptr)
                                {
                                    *overflowed = true;
                                }
                                return false;
                            }
                            if (slv == INT64_MIN && srv == -1)
                            {
                                if (overflowed != nullptr)
                                {
                                    *overflowed = true;
                                }
                                return false;
                            }
                            *out = truncate_int_to_type(slv % srv, node->ty);
                            return true;
                        }
                    case ND_SHL:
                        {
                            const Type *shift_ty = (node->lhs != nullptr &&
                                                    node->lhs->ty != nullptr)
                                                       ? node->lhs->ty
                                                       : node->ty;
                            usize       shift_sz =
                                (shift_ty != nullptr && ty_is_integer(shift_ty))
                                          ? ty_size(shift_ty)
                                          : 8;
                            i64 max_bits = (shift_sz > 0 && shift_sz <= 8)
                                               ? (i64)(shift_sz * 8)
                                               : 64;
                            if (rv < 0 || rv >= max_bits)
                            {
                                if (overflowed != nullptr)
                                {
                                    *overflowed = true;
                                }
                                return false;
                            }
                            i64 lo = 0;
                            i64 hi = 0;
                            if (const_signed_bounds(node->ty, &lo, &hi))
                            {
                                i64 slv = truncate_int_to_type(lv, shift_ty);
                                u64 mag =
                                    slv < 0 ? (0ULL - (u64)slv) : (u64)slv;
                                u64 shifted = (u64)slv << (u64)rv;
                                i64 res     = truncate_int_to_type(
                                    (i64)shifted,
                                    node->ty
                                );
                                bool sign_flipped = (slv > 0 && res < 0) ||
                                                    (slv < 0 && res > 0);
                                bool bits_lost = (rv > 0 && ((mag << (u64)rv) >>
                                                             (u64)rv) != mag) ||
                                                 ((i64)(res >> (u64)rv) != slv);
                                if (sign_flipped || bits_lost || res < lo ||
                                    res > hi)
                                {
                                    if (overflowed != nullptr)
                                    {
                                        *overflowed = true;
                                    }
                                    return false;
                                }
                                *out = res;
                                return true;
                            }
                            u64 ulv = (u64)truncate_int_to_type(lv, shift_ty);
                            *out    = truncate_int_to_type(
                                (i64)(ulv << (u64)rv),
                                node->ty
                            );
                            return true;
                        }
                    case ND_SHR:
                        {
                            const Type *shift_ty = (node->lhs != nullptr &&
                                                    node->lhs->ty != nullptr)
                                                       ? node->lhs->ty
                                                       : node->ty;
                            usize       shift_sz =
                                (shift_ty != nullptr && ty_is_integer(shift_ty))
                                          ? ty_size(shift_ty)
                                          : 8;
                            i64 max_bits = (shift_sz > 0 && shift_sz <= 8)
                                               ? (i64)(shift_sz * 8)
                                               : 64;
                            if (rv < 0 || rv >= max_bits)
                            {
                                return false;
                            }
                            if (shift_ty != nullptr && ty_is_unsigned(shift_ty))
                            {
                                u64 ulv =
                                    (u64)truncate_int_to_type(lv, shift_ty);
                                *out = truncate_int_to_type(
                                    (i64)(ulv >> (u64)rv),
                                    node->ty
                                );
                            }
                            else
                            {
                                i64 slv = truncate_int_to_type(lv, shift_ty);
                                u64 ulv = (u64)slv;
                                u64 res = (slv < 0 && rv > 0)
                                              ? (~((~ulv) >> (u64)rv))
                                              : (ulv >> (u64)rv);
                                *out = truncate_int_to_type((i64)res, node->ty);
                            }
                            return true;
                        }

                    case ND_BITAND:
                        *out = truncate_int_to_type(
                            (i64)((u64)lv & (u64)rv),
                            node->ty
                        );
                        return true;
                    case ND_BITXOR:
                        *out = truncate_int_to_type(
                            (i64)((u64)lv ^ (u64)rv),
                            node->ty
                        );
                        return true;
                    case ND_BITOR:
                        *out = truncate_int_to_type(
                            (i64)((u64)lv | (u64)rv),
                            node->ty
                        );
                        return true;
                    case ND_EQ:
                        *out = (lv == rv) ? 1 : 0;
                        return true;
                    case ND_NE:
                        *out = (lv != rv) ? 1 : 0;
                        return true;
                    case ND_LT:
                        {
                            bool cmp_u = (node->lhs != nullptr &&
                                          node->lhs->ty != nullptr &&
                                          ty_is_unsigned(node->lhs->ty)) ||
                                         (node->rhs != nullptr &&
                                          node->rhs->ty != nullptr &&
                                          ty_is_unsigned(node->rhs->ty));
                            *out = (cmp_u ? ((u64)lv < (u64)rv) : (lv < rv))
                                       ? 1
                                       : 0;
                            return true;
                        }
                    case ND_LE:
                        {
                            bool cmp_u = (node->lhs != nullptr &&
                                          node->lhs->ty != nullptr &&
                                          ty_is_unsigned(node->lhs->ty)) ||
                                         (node->rhs != nullptr &&
                                          node->rhs->ty != nullptr &&
                                          ty_is_unsigned(node->rhs->ty));
                            *out = (cmp_u ? ((u64)lv <= (u64)rv) : (lv <= rv))
                                       ? 1
                                       : 0;
                            return true;
                        }
                    case ND_GT:
                        {
                            bool cmp_u = (node->lhs != nullptr &&
                                          node->lhs->ty != nullptr &&
                                          ty_is_unsigned(node->lhs->ty)) ||
                                         (node->rhs != nullptr &&
                                          node->rhs->ty != nullptr &&
                                          ty_is_unsigned(node->rhs->ty));
                            *out = (cmp_u ? ((u64)lv > (u64)rv) : (lv > rv))
                                       ? 1
                                       : 0;
                            return true;
                        }
                    case ND_GE:
                        {
                            bool cmp_u = (node->lhs != nullptr &&
                                          node->lhs->ty != nullptr &&
                                          ty_is_unsigned(node->lhs->ty)) ||
                                         (node->rhs != nullptr &&
                                          node->rhs->ty != nullptr &&
                                          ty_is_unsigned(node->rhs->ty));
                            *out = (cmp_u ? ((u64)lv >= (u64)rv) : (lv >= rv))
                                       ? 1
                                       : 0;
                            return true;
                        }
                    default:
                        return false;
                }
            }

        case ND_BUILTIN:
            switch (node->builtin)
            {
                case BLT_SIZE_OF:
                    {
                        usize sz = ty_size(node->target_ty);
                        if (sz == 0)
                        {
                            return false;
                        }
                        *out = (i64)sz;
                        return true;
                    }
                case BLT_ALIGN_OF:
                    {
                        usize al = ty_align(node->target_ty);
                        if (al == 0)
                        {
                            return false;
                        }
                        *out = (i64)al;
                        return true;
                    }

                case BLT_CAST:
                    {
                        i64 v = 0;
                        if (!eval_const_int_depth(
                                scope,
                                node->args,
                                &v,
                                depth + 1
                            ))
                        {
                            return false;
                        }
                        const Type *dst_ty = node->target_ty != nullptr
                                                 ? node->target_ty
                                                 : node->ty;
                        *out               = truncate_int_to_type(v, dst_ty);
                        return true;
                    }
                case BLT_MIN:
                case BLT_MAX:
                    {
                        if (node->args == nullptr ||
                            node->args->next == nullptr)
                        {
                            return false;
                        }
                        i64 a = 0;
                        i64 b = 0;
                        if (!eval_const_int_depth(
                                scope,
                                node->args,
                                &a,
                                depth + 1
                            ) ||
                            !eval_const_int_depth(
                                scope,
                                node->args->next,
                                &b,
                                depth + 1
                            ))
                        {
                            return false;
                        }
                        bool is_u =
                            (node->ty != nullptr && ty_is_unsigned(node->ty)) ||
                            (node->args != nullptr &&
                             node->args->ty != nullptr &&
                             ty_is_unsigned(node->args->ty));
                        if (is_u)
                        {
                            *out = (node->builtin == BLT_MIN)
                                       ? ((u64)a < (u64)b ? a : b)
                                       : ((u64)a > (u64)b ? a : b);
                        }
                        else
                        {
                            *out = (node->builtin == BLT_MIN) ? (a < b ? a : b)
                                                              : (a > b ? a : b);
                        }
                        return true;
                    }
                case BLT_CLAMP:
                    {
                        if (node->args == nullptr ||
                            node->args->next == nullptr ||
                            node->args->next->next == nullptr)
                        {
                            return false;
                        }
                        i64 x  = 0;
                        i64 lo = 0;
                        i64 hi = 0;
                        if (!eval_const_int_depth(
                                scope,
                                node->args,
                                &x,
                                depth + 1
                            ) ||
                            !eval_const_int_depth(
                                scope,
                                node->args->next,
                                &lo,
                                depth + 1
                            ) ||
                            !eval_const_int_depth(
                                scope,
                                node->args->next->next,
                                &hi,
                                depth + 1
                            ))
                        {
                            return false;
                        }
                        bool is_u =
                            (node->ty != nullptr && ty_is_unsigned(node->ty)) ||
                            (node->args != nullptr &&
                             node->args->ty != nullptr &&
                             ty_is_unsigned(node->args->ty));
                        if (is_u)
                        {
                            *out = (u64)x < (u64)lo
                                       ? lo
                                       : ((u64)x > (u64)hi ? hi : x);
                        }
                        else
                        {
                            *out = x < lo ? lo : (x > hi ? hi : x);
                        }
                        return true;
                    }
                case BLT_ABS:
                    {
                        i64 x = 0;
                        if (!eval_const_int_depth_ex(
                                scope,
                                node->args,
                                &x,
                                depth + 1,
                                overflowed
                            ))
                        {
                            return false;
                        }
                        i64 lo = 0;
                        i64 hi = 0;
                        if (const_signed_bounds(node->ty, &lo, &hi))
                        {
                            i64 sx = truncate_int_to_type(x, node->ty);
                            if (sx == lo)
                            {
                                if (overflowed != nullptr)
                                {
                                    *overflowed = true;
                                }
                                return false;
                            }
                        }
                        else if (x == INT64_MIN)
                        {
                            if (overflowed != nullptr)
                            {
                                *overflowed = true;
                            }
                            return false;
                        }
                        *out = truncate_int_to_type(
                            x < 0 ? (i64)(0ULL - (u64)x) : x,
                            node->ty
                        );
                        return true;
                    }
                default:
                    return false;
            }

        default:
            return false;
    }
}

static bool eval_const_int(Scope *scope, const Node *node, i64 *out)
{
    return eval_const_int_depth(scope, node, out, 0);
}

static void push_loop(SemaCtx *ctx, Node *loop_node)
{
    if (ctx->loop_depth >= MAX_LOOP_DEPTH)
    {
        diag_error(
            DIAG_SEMA,
            loop_node->span,
            "loop nesting exceeds maximum depth (%d)",
            MAX_LOOP_DEPTH
        );
    }

    ctx->loop_stack[ctx->loop_depth++] = (LoopInfo){
        .node         = loop_node,
        .switch_depth = ctx->switch_depth,
        .has_break    = false,
    };
}

static void pop_loop(SemaCtx *ctx, Node *loop_node)
{
    ctx->loop_depth--;
    loop_node->has_break = ctx->loop_stack[ctx->loop_depth].has_break;
}

// Conservatively checks whether all control-flow paths through `node` return.
static bool stmt_always_returns(const Node *node)
{
    if (node == nullptr)
    {
        return false;
    }

    switch (node->kind)
    {
        case ND_RETURN:
            return true;

        case ND_BLOCK:
            for (const Node *s = node->body; s != nullptr; s = s->next)
            {
                if (stmt_always_returns(s))
                {
                    return true;
                }
            }
            return false;

        case ND_IF:
            return node->else_branch != nullptr &&
                   stmt_always_returns(node->then_branch) &&
                   stmt_always_returns(node->else_branch);

        case ND_WHEN:
            return node->then_branch != nullptr &&
                   stmt_always_returns(node->then_branch);

        case ND_LOOP:
            return !node->has_break;

        case ND_FOR:
            return node->cond == nullptr && !node->has_break;

        case ND_SWITCH:
            {
                bool has_default = false;
                for (const Node *arm = node->body; arm != nullptr;
                     arm             = arm->next)
                {
                    if (arm->is_default)
                    {
                        has_default = true;
                    }
                    if (!stmt_always_returns(arm->body))
                    {
                        return false;
                    }
                }
                return node->body != nullptr &&
                       (has_default || node->is_exhaustive);
            }

        default:
            return false;
    }
}

// Checks whether all control-flow paths through `node` diverge (return, break,
// or continue) — used to validate non-void `catch { ... }` blocks.
static bool stmt_always_diverges(const Node *node)
{
    if (node == nullptr)
    {
        return false;
    }

    switch (node->kind)
    {
        case ND_RETURN:
        case ND_BREAK:
        case ND_CONTINUE:
            return true;

        case ND_BLOCK:
            for (const Node *s = node->body; s != nullptr; s = s->next)
            {
                if (stmt_always_diverges(s))
                {
                    return true;
                }
            }
            return false;

        case ND_IF:
            return node->else_branch != nullptr &&
                   stmt_always_diverges(node->then_branch) &&
                   stmt_always_diverges(node->else_branch);

        case ND_WHEN:
            return node->then_branch != nullptr &&
                   stmt_always_diverges(node->then_branch);

        case ND_LOOP:
            return !node->has_break;

        case ND_FOR:
            return node->cond == nullptr && !node->has_break;

        case ND_SWITCH:
            {
                bool has_default = false;
                for (const Node *arm = node->body; arm != nullptr;
                     arm             = arm->next)
                {
                    if (arm->is_default)
                    {
                        has_default = true;
                    }
                    if (!stmt_always_diverges(arm->body))
                    {
                        return false;
                    }
                }
                return node->body != nullptr &&
                       (has_default || node->is_exhaustive);
            }

        default:
            return false;
    }
}

// === expression & statement analysis ===

static void resolve_global(SemaCtx *ctx, GlobalEntry *entry, Span ref_span);
static Type *
analyze_expr_expected(SemaCtx *ctx, Scope *scope, Node *node, Type *expected);
static Type *analyze_expr(SemaCtx *ctx, Scope *scope, Node *node);
static void  analyze_stmt(SemaCtx *ctx, Scope *scope, Node *node);
static void  analyze_block_stmts(SemaCtx *ctx, Scope *scope, Node *block);

static void
check_condition(SemaCtx *ctx, Scope *scope, Node *cond, const char *stmt_name);

static bool ty_is_immut_indir(const Type *t)
{
    if (t == nullptr)
    {
        return false;
    }
    if (ty_is_any_ptr(t) || ty_is_ref(t) || t->kind == TY_SLICE)
    {
        return !t->is_mut;
    }
    return t->kind == TY_STR || t->kind == TY_CSTR;
}

static bool expr_from_const_ptr(Scope *scope, const Node *n, u32 depth)
{
    if (n == nullptr || depth >= MAX_SEMA_DEPTH)
    {
        return false;
    }
    switch (n->kind)
    {
        case ND_IDENT:
            if (scope != nullptr)
            {
                Symbol *sym = scope_lookup(scope, n->name);
                if (sym != nullptr && sym->from_const_ptr)
                {
                    return true;
                }
            }
            return false;
        case ND_BUILTIN:
            if (n->builtin == BLT_CAST && n->args != nullptr)
            {
                if (ty_is_immut_indir(n->args->ty))
                {
                    return true;
                }
                return expr_from_const_ptr(scope, n->args, depth + 1);
            }
            return false;
        case ND_POS:
        case ND_NEG:
        case ND_BITNOT:
            return expr_from_const_ptr(scope, n->lhs, depth + 1);
        case ND_ADD:
        case ND_SUB:
        case ND_MUL:
        case ND_DIV:
        case ND_MOD:
        case ND_SHL:
        case ND_SHR:
        case ND_BITAND:
        case ND_BITOR:
        case ND_BITXOR:
            return expr_from_const_ptr(scope, n->lhs, depth + 1) ||
                   expr_from_const_ptr(scope, n->rhs, depth + 1);
        default:
            return false;
    }
}

static Type *analyze_builtin(SemaCtx *ctx, Scope *scope, Node *node)
{
    switch (node->builtin)
    {
        case BLT_SIZE_OF:
        case BLT_ALIGN_OF:
            {
                node->target_ty = resolve_type_expr(
                    ctx,
                    node->type_expr,
                    "unknown type",
                    false
                );
                check_not_opaque(
                    node->target_ty,
                    node->type_expr != nullptr ? node->type_expr->span
                                               : node->span,
                    "in '@size_of' / '@align_of'"
                );
                ensure_type_layout_resolved(ctx, node->target_ty);
                node->ty = &ty_usize;
                return node->ty;
            }

        case BLT_CAST:
            {
                Type *dst = resolve_type_expr(
                    ctx,
                    node->type_expr,
                    "unknown cast target type",
                    false
                );

                Type *src = analyze_expr(ctx, scope, node->args);

                if (src->kind == TY_NULL && ty_is_ref(dst))
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "cannot cast 'nullptr' to non-null "
                                       "reference type",
                        .found       = ty_name(src),
                        .expected    = ty_name(dst),
                    };
                    diag_emit(&d);
                }

                if (ty_is_integer(src) && dst->kind == TY_ENUM && dst->is_error)
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "cannot cast integer to error enum",
                        .found       = ty_name(src),
                        .expected    = ty_name(dst),
                    };
                    diag_emit(&d);
                }

                bool strips_mut = false;
                {
                    const Type *sc = src;
                    const Type *dc = dst;
                    while (sc != nullptr && dc != nullptr)
                    {
                        bool sc_indir = ty_is_any_ptr(sc) || ty_is_ref(sc) ||
                                        sc->kind == TY_STR ||
                                        sc->kind == TY_CSTR ||
                                        sc->kind == TY_SLICE;
                        bool dc_indir = ty_is_any_ptr(dc) || ty_is_ref(dc) ||
                                        dc->kind == TY_SLICE;
                        if (!sc_indir || !dc_indir)
                        {
                            break;
                        }
                        if (dc->is_mut && !sc->is_mut)
                        {
                            strips_mut = true;
                            break;
                        }
                        sc = sc->base;
                        dc = dc->base;
                    }
                }
                if (!strips_mut &&
                    (ty_is_any_ptr(dst) || ty_is_ref(dst) ||
                     dst->kind == TY_SLICE) &&
                    dst->is_mut &&
                    !(dst->kind == TY_PTR && dst->base != nullptr &&
                      dst->base->kind == TY_VOID) &&
                    ((src->kind == TY_USIZE || src->kind == TY_ISIZE) ||
                     (src->kind == TY_PTR && src->base != nullptr &&
                      src->base->kind == TY_VOID)) &&
                    expr_from_const_ptr(scope, node->args, 0))
                {
                    strips_mut = true;
                }
                if (strips_mut)
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "cannot cast immutable pointer, "
                                       "reference, or string to mutable type",
                        .found       = ty_name(src),
                        .expected    = ty_name(dst),
                    };
                    diag_emit(&d);
                }

                bool ptr_cast =
                    (ty_is_any_ptr(src) && ty_is_any_ptr(dst)) ||
                    (ty_is_ref(src) && ty_is_any_ptr(dst)) ||
                    (ty_is_any_ptr(src) && dst->kind == TY_CSTR) ||
                    (src->kind == TY_CSTR && ty_is_any_ptr(dst)) ||
                    (src->kind == TY_NULL &&
                     (ty_is_any_ptr(dst) || dst->kind == TY_FN)) ||
                    (ty_is_any_ptr(src) &&
                     (dst->kind == TY_USIZE || dst->kind == TY_ISIZE)) ||
                    ((src->kind == TY_USIZE || src->kind == TY_ISIZE) &&
                     ty_is_any_ptr(dst)) ||
                    (src->kind == TY_C_RAW);

                bool enum_cast = (src->kind == TY_ENUM && ty_is_integer(dst)) ||
                                 (ty_is_integer(src) && dst->kind == TY_ENUM &&
                                  !dst->is_error);

                bool str_slice_cast =
                    (src->kind == TY_SLICE && src->base->kind == TY_U8 &&
                     dst->kind == TY_STR) ||
                    (src->kind == TY_STR && dst->kind == TY_SLICE &&
                     !dst->is_mut && dst->base->kind == TY_U8);

                bool ok = (src->kind != TY_VOID) &&
                          (ty_eq(src, dst) ||
                           (ty_is_numeric(src) && ty_is_numeric(dst)) ||
                           (src->kind == TY_BOOL && ty_is_integer(dst)) ||
                           (ty_is_integer(src) && dst->kind == TY_BOOL) ||
                           ptr_cast || enum_cast || str_slice_cast);

                if (!ok)
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "invalid type cast",
                        .found       = ty_name(src),
                        .expected    = ty_name(dst),
                    };
                    diag_emit(&d);
                }

                node->target_ty = dst;
                node->ty        = dst;
                return node->ty;
            }

        case BLT_BIT_CAST:
            {
                Type *dst = resolve_type_expr(
                    ctx,
                    node->type_expr,
                    "unknown bit_cast target type",
                    false
                );

                Type *src = analyze_expr(ctx, scope, node->args);

                if (!ty_is_numeric(src) || !ty_is_numeric(dst))
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "@bit_cast requires numeric types",
                        .found =
                            !ty_is_numeric(src) ? ty_name(src) : ty_name(dst),
                        .expected = "integer or float type",
                        .help     = "use '@cast(...)' to convert to or from "
                                    "'bool'",
                    };
                    diag_emit(&d);
                }

                ensure_type_layout_resolved(ctx, src);
                ensure_type_layout_resolved(ctx, dst);
                usize src_sz = ty_size(src);
                usize dst_sz = ty_size(dst);
                if (src_sz == 0 || src_sz != dst_sz)
                {
                    char found_buf[64] = {};
                    char exp_buf[64]   = {};
                    (void)snprintf(
                        found_buf,
                        sizeof(found_buf),
                        "%s (%zu bytes)",
                        ty_name(src),
                        src_sz
                    );
                    (void)snprintf(
                        exp_buf,
                        sizeof(exp_buf),
                        "%s (%zu bytes)",
                        ty_name(dst),
                        dst_sz
                    );
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "@bit_cast requires source and target "
                                       "types of equal size",
                        .found       = found_buf,
                        .expected    = exp_buf,
                    };
                    diag_emit(&d);
                }

                node->target_ty = dst;
                node->ty        = dst;
                return node->ty;
            }

        case BLT_MIN:
        case BLT_MAX:
            {
                Node *a  = node->args;
                Node *b  = a->next;
                Type *ta = analyze_expr(ctx, scope, a);
                Type *tb = analyze_expr(ctx, scope, b);

                bool both_int   = ty_is_integer(ta) && ty_is_integer(tb);
                bool both_float = ty_is_float(ta) && ty_is_float(tb);

                if (!both_int && !both_float)
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "@min/@max require matching integer or "
                                       "float arguments",
                        .found       = ty_name(ta),
                        .expected    = ty_name(tb),
                    };
                    diag_emit(&d);
                }

                adopt_numeric_literal_type(a, &ta, b, &tb);

                if (both_float)
                {
                    node->ty = (ta->kind == TY_F64 || tb->kind == TY_F64)
                                   ? &ty_f64
                                   : &ty_f32;
                }
                else
                {
                    check_int_sign_compat(
                        node->span,
                        ta,
                        tb,
                        "@min/@max cannot mix signed and unsigned integers"
                    );
                    node->ty = promote_int_type(ta, tb);
                }
                return node->ty;
            }

        case BLT_CLAMP:
            {
                Node *x  = node->args;
                Node *lo = x->next;
                Node *hi = lo->next;
                Type *tx = analyze_expr(ctx, scope, x);
                Type *tl = analyze_expr(ctx, scope, lo);
                Type *th = analyze_expr(ctx, scope, hi);

                bool all_int =
                    ty_is_integer(tx) && ty_is_integer(tl) && ty_is_integer(th);
                bool all_float =
                    ty_is_float(tx) && ty_is_float(tl) && ty_is_float(th);

                if (!all_int && !all_float)
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "@clamp requires matching integer or "
                                       "float arguments",
                        .found       = ty_name(tx),
                        .expected    = "all integers or all floats",
                    };
                    diag_emit(&d);
                }

                adopt_numeric_literal_type(x, &tx, lo, &tl);
                adopt_numeric_literal_type(x, &tx, hi, &th);
                adopt_numeric_literal_type(lo, &tl, hi, &th);

                if (all_float)
                {
                    node->ty = (tx->kind == TY_F64 || tl->kind == TY_F64 ||
                                th->kind == TY_F64)
                                   ? &ty_f64
                                   : &ty_f32;
                }
                else
                {
                    check_int_sign_compat(
                        node->span,
                        tx,
                        tl,
                        "@clamp cannot mix signed and unsigned integers"
                    );
                    check_int_sign_compat(
                        node->span,
                        tx,
                        th,
                        "@clamp cannot mix signed and unsigned integers"
                    );
                    node->ty = promote_int_type(promote_int_type(tx, tl), th);
                }
                return node->ty;
            }

        case BLT_ABS:
            {
                Node *x  = node->args;
                Type *tx = analyze_expr(ctx, scope, x);

                if (!ty_is_signed(tx) && !ty_is_float(tx))
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "@abs requires a signed integer or "
                                       "float operand",
                        .found       = ty_name(tx),
                        .expected    = "i8..i64, isize, f32, or f64",
                    };
                    diag_emit(&d);
                }

                node->ty = tx;
                return node->ty;
            }

        case BLT_ASSERT:
            {
                check_condition(ctx, scope, node->args, "@assert");
                node->ty = &ty_void;
                return node->ty;
            }

        case BLT_ASSERT_EQ:
            {
                Node *a  = node->args;
                Node *b  = a->next;
                Type *ta = analyze_expr(ctx, scope, a);
                Type *tb = analyze_expr_expected(ctx, scope, b, ta);

                if (ta->kind == TY_VOID || tb->kind == TY_VOID)
                {
                    Diag d = {
                        .stage   = DIAG_TYPE,
                        .primary = node->span,
                        .primary_msg =
                            "@assert_eq cannot compare 'void' values",
                    };
                    diag_emit(&d);
                }
                if (!ty_is_eq_comparable(ta) || !ty_is_eq_comparable(tb))
                {
                    const Type *bad = !ty_is_eq_comparable(ta) ? ta : tb;
                    char        msg_buf[128] = {};
                    (void)snprintf(
                        msg_buf,
                        sizeof(msg_buf),
                        "type '%s' does not support equality comparison in "
                        "'@assert_eq'",
                        ty_name(bad)
                    );
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = msg_buf,
                        .found       = ty_name(bad),
                    };
                    diag_emit(&d);
                }

                bool both_int   = ty_is_integer(ta) && ty_is_integer(tb);
                bool both_float = ty_is_float(ta) && ty_is_float(tb);
                bool cstr_null = (ta->kind == TY_CSTR && tb->kind == TY_NULL) ||
                                 (ta->kind == TY_NULL && tb->kind == TY_CSTR);
                bool ptr_null = ((ty_is_any_ptr(ta) || ta->kind == TY_FN) &&
                                 tb->kind == TY_NULL) ||
                                (ta->kind == TY_NULL &&
                                 (ty_is_any_ptr(tb) || tb->kind == TY_FN));
                bool compat_indir = ty_is_ptr_or_ref(ta) &&
                                    tb->kind == ta->kind &&
                                    ty_eq(ta->base, tb->base);

                if (both_int || both_float)
                {
                    adopt_numeric_literal_type(a, &ta, b, &tb);
                    if (both_int)
                    {
                        check_int_sign_compat(
                            node->span,
                            ta,
                            tb,
                            "@assert_eq cannot mix signed and unsigned integers"
                        );
                    }
                }
                else if (!ty_eq(ta, tb) && !cstr_null && !ptr_null &&
                         !compat_indir)
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "@assert_eq operands must have "
                                       "compatible types",
                        .found       = ty_name(tb),
                        .expected    = ty_name(ta),
                    };
                    diag_emit(&d);
                }

                node->ty = &ty_void;
                return node->ty;
            }

        case BLT_ERROR_NAME:
            {
                Type *arg_ty = analyze_expr(ctx, scope, node->args);
                if (!ty_is_error_enum(arg_ty))
                {
                    Diag d = {
                        .stage   = DIAG_TYPE,
                        .primary = node->args->span,
                        .primary_msg =
                            "@error_name expects an error enum value",
                        .found = ty_name(arg_ty),
                    };
                    diag_emit(&d);
                }
                node->ty = &ty_str;
                return node->ty;
            }

        case BLT_VA_START:
            {
                if (ctx->cur_proc == nullptr || !ctx->cur_proc->is_variadic)
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->span,
                        .primary_msg = "@va_start can only be used inside a "
                                       "variadic procedure ('...')",
                    };
                    diag_emit(&d);
                }
                Type *ap_ty = analyze_expr(ctx, scope, node->args);
                if (ap_ty->kind != TY_REF || !ap_ty->is_mut ||
                    ap_ty->base->kind != TY_VA_LIST)
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->args->span,
                        .primary_msg = "@va_start expects '&mut va_list'",
                        .found       = ty_name(ap_ty),
                        .expected    = "&mut va_list",
                    };
                    diag_emit(&d);
                }
                node->ty = &ty_void;
                return node->ty;
            }

        case BLT_VA_ARG:
            {
                if (node->type_expr == nullptr || node->args == nullptr)
                {
                    return &ty_error;
                }
                Type *dst = resolve_type_expr(
                    ctx,
                    node->type_expr,
                    "unknown @va_arg target type",
                    false
                );
                check_not_opaque(dst, node->type_expr->span, "in '@va_arg'");

                const char *promoted = nullptr;
                switch (dst->kind)
                {
                    case TY_BOOL:
                    case TY_CHAR:
                    case TY_I8:
                    case TY_U8:
                    case TY_I16:
                    case TY_U16:
                        promoted = "i32";
                        break;
                    case TY_F32:
                        promoted = "f64";
                        break;
                    default:
                        break;
                }
                if (promoted != nullptr)
                {
                    char help_buf[128] = {};
                    (void)snprintf(
                        help_buf,
                        sizeof(help_buf),
                        "read '%s' with '@va_arg(%s, &mut ap)' and convert "
                        "with '@cast(%s, ...)'",
                        promoted,
                        promoted,
                        ty_name(dst)
                    );
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->type_expr->span,
                        .primary_msg = "type is promoted by C variadic "
                                       "argument rules",
                        .found       = ty_name(dst),
                        .expected    = promoted,
                        .help        = help_buf,
                    };
                    diag_emit(&d);
                }

                Type *ap_ty = analyze_expr(ctx, scope, node->args);
                if (ap_ty->kind != TY_REF || !ap_ty->is_mut ||
                    ap_ty->base->kind != TY_VA_LIST)
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->args->span,
                        .primary_msg = "@va_arg second argument must be '&mut "
                                       "va_list'",
                        .found       = ty_name(ap_ty),
                        .expected    = "&mut va_list",
                    };
                    diag_emit(&d);
                }
                node->target_ty = dst;
                node->ty        = dst;
                return node->ty;
            }

        case BLT_VA_END:
            {
                if (node->args == nullptr)
                {
                    return &ty_void;
                }
                Type *ap_ty = analyze_expr(ctx, scope, node->args);
                if (ap_ty->kind != TY_REF || !ap_ty->is_mut ||
                    ap_ty->base->kind != TY_VA_LIST)
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->args->span,
                        .primary_msg = "@va_end expects '&mut va_list'",
                        .found       = ty_name(ap_ty),
                        .expected    = "&mut va_list",
                    };
                    diag_emit(&d);
                }
                node->ty = &ty_void;
                return node->ty;
            }

        case BLT_VA_COPY:
            {
                Node *dst_n  = node->args;
                Node *src_n  = dst_n->next;
                Type *dst_ty = analyze_expr(ctx, scope, dst_n);
                Type *src_ty = analyze_expr(ctx, scope, src_n);
                if (dst_ty->kind != TY_REF || !dst_ty->is_mut ||
                    dst_ty->base->kind != TY_VA_LIST)
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = dst_n->span,
                        .primary_msg = "@va_copy destination must be '&mut "
                                       "va_list'",
                        .found       = ty_name(dst_ty),
                        .expected    = "&mut va_list",
                    };
                    diag_emit(&d);
                }
                if (src_ty->kind != TY_REF || !src_ty->is_mut ||
                    src_ty->base->kind != TY_VA_LIST)
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = src_n->span,
                        .primary_msg = "@va_copy source must be '&mut va_list'",
                        .found       = ty_name(src_ty),
                        .expected    = "&mut va_list",
                    };
                    diag_emit(&d);
                }
                node->ty = &ty_void;
                return node->ty;
            }

        case BLT_COMPILE_ERROR:
            {
                if (node->args == nullptr)
                {
                    return &ty_error;
                }
                Type *mty = analyze_expr(ctx, scope, node->args);
                Str   msg = STR_EMPTY;
                if (mty->kind != TY_STR ||
                    !eval_const_str(ctx->arena, scope, node->args, &msg))
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->args->span,
                        .primary_msg = "@compile_error expects a compile-time "
                                       "string literal",
                    };
                    diag_emit(&d);
                }
                char title_buf[256] = {};
                (void)snprintf(
                    title_buf,
                    sizeof(title_buf),
                    "compile error: " STR_FMT,
                    STR_ARG(msg)
                );
                Diag d = {
                    .stage   = DIAG_SEMA,
                    .title   = title_buf,
                    .primary = ctx->cur_inst_span.len > 0 ? ctx->cur_inst_span
                                                          : node->span,
                    .primary_msg = ctx->cur_inst_span.len > 0
                                       ? "triggered by this call"
                                       : "triggered here",
                    .secondary =
                        ctx->cur_inst_span.len > 0 ? node->span : (Span){},
                    .secondary_msg = ctx->cur_inst_span.len > 0
                                         ? "@compile_error triggered here"
                                         : nullptr,
                };
                diag_emit(&d);
            }

        case BLT_IS_INT:
        case BLT_IS_FLOAT:
        case BLT_IS_SIGNED:
        case BLT_IS_UNSIGNED:
        case BLT_IS_BOOL:
        case BLT_IS_POINTER:
        case BLT_IS_REF:
        case BLT_IS_SLICE:
        case BLT_IS_ARRAY:
        case BLT_IS_STRUCT:
        case BLT_IS_UNION:
        case BLT_IS_ENUM:
        case BLT_IS_FN:
        case BLT_IS_VOID:
            {
                Type *t = resolve_type_expr(
                    ctx,
                    node->type_expr,
                    "unknown type in type predicate",
                    true
                );
                bool res = false;
                switch (node->builtin)
                {
                    case BLT_IS_INT:
                        res = ty_is_integer(t) && t->kind != TY_CHAR;
                        break;
                    case BLT_IS_FLOAT:
                        res = ty_is_float(t);
                        break;
                    case BLT_IS_SIGNED:
                        res = ty_is_signed(t);
                        break;
                    case BLT_IS_UNSIGNED:
                        res = ty_is_unsigned(t) && t->kind != TY_CHAR;
                        break;
                    case BLT_IS_BOOL:
                        res = t->kind == TY_BOOL;
                        break;
                    case BLT_IS_POINTER:
                        res = ty_is_any_ptr(t);
                        break;
                    case BLT_IS_REF:
                        res = t->kind == TY_REF;
                        break;
                    case BLT_IS_SLICE:
                        res = t->kind == TY_SLICE;
                        break;
                    case BLT_IS_ARRAY:
                        res = t->kind == TY_ARRAY;
                        break;
                    case BLT_IS_STRUCT:
                        res = t->kind == TY_STRUCT;
                        break;
                    case BLT_IS_UNION:
                        res = t->kind == TY_UNION;
                        break;
                    case BLT_IS_ENUM:
                        res = t->kind == TY_ENUM;
                        break;
                    case BLT_IS_FN:
                        res = t->kind == TY_FN;
                        break;
                    case BLT_IS_VOID:
                        res = t->kind == TY_VOID;
                        break;
                    default:
                        break;
                }
                node->kind     = ND_BOOL;
                node->bool_val = res;
                node->ty       = &ty_bool;
                return node->ty;
            }

        case BLT_HAS_FIELD:
            {
                if (node->args == nullptr)
                {
                    return &ty_bool;
                }
                Type *t = resolve_type_expr(
                    ctx,
                    node->type_expr,
                    "unknown type in @has_field",
                    true
                );
                Type *fty   = analyze_expr(ctx, scope, node->args);
                Str   fname = STR_EMPTY;
                if (fty->kind != TY_STR ||
                    !eval_const_str(ctx->arena, scope, node->args, &fname))
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->args->span,
                        .primary_msg = "@has_field field name must be a "
                                       "compile-time string",
                    };
                    diag_emit(&d);
                }
                bool has = false;
                if (t->kind == TY_STRUCT || t->kind == TY_UNION)
                {
                    ensure_type_layout_resolved(ctx, t);
                    const StructField *sf = ty_find_field(t, fname);
                    has = sf != nullptr && field_is_visible(ctx, t, sf);
                }
                else if (t->kind == TY_STR || t->kind == TY_ARRAY ||
                         t->kind == TY_SLICE)
                {
                    has =
                        str_eq_cstr(fname, "len") || str_eq_cstr(fname, "ptr");
                }
                node->kind     = ND_BOOL;
                node->bool_val = has;
                node->ty       = &ty_bool;
                return node->ty;
            }

        case BLT_HAS_DECL:
            {
                if (node->args == nullptr)
                {
                    return &ty_bool;
                }
                Type *t = resolve_type_expr(
                    ctx,
                    node->type_expr,
                    "unknown type in @has_decl",
                    true
                );
                Type *dty   = analyze_expr(ctx, scope, node->args);
                Str   dname = STR_EMPTY;
                if (dty->kind != TY_STR ||
                    !eval_const_str(ctx->arena, scope, node->args, &dname))
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->args->span,
                        .primary_msg = "@has_decl name must be a "
                                       "compile-time string",
                    };
                    diag_emit(&d);
                }
                bool has = false;
                if (t->kind == TY_STRUCT || t->kind == TY_UNION ||
                    t->kind == TY_ENUM)
                {
                    ModInfo *tmod = find_mod_by_id(ctx, t->owner_mod_id);
                    if (tmod != nullptr)
                    {
                        const TypeEntry *te =
                            t->gen_origin != nullptr
                                ? (const TypeEntry *)t->gen_origin
                                : (const TypeEntry *)strmap_get_ptr(
                                      &tmod->types,
                                      str_from_cstr(t->name)
                                  );
                        if (te != nullptr)
                        {
                            const Proc *mp = (const Proc *)
                                strmap_get_ptr(&te->type_procs, dname);
                            if (mp != nullptr &&
                                (mp->vis == VIS_PUB ||
                                 mp->owner_mod_id == ctx->cur_mod->mod->id))
                            {
                                has = true;
                            }
                        }
                    }
                }
                node->kind     = ND_BOOL;
                node->bool_val = has;
                node->ty       = &ty_bool;
                return node->ty;
            }

        case BLT_OFFSET_OF:
            {
                if (node->args == nullptr)
                {
                    return &ty_usize;
                }
                Type *t = resolve_type_expr(
                    ctx,
                    node->type_expr,
                    "unknown type in @offset_of",
                    false
                );
                Type *fty   = analyze_expr(ctx, scope, node->args);
                Str   fname = STR_EMPTY;
                if (fty->kind != TY_STR ||
                    !eval_const_str(ctx->arena, scope, node->args, &fname))
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->args->span,
                        .primary_msg = "@offset_of field name must be a "
                                       "compile-time string",
                    };
                    diag_emit(&d);
                }
                if (t->kind != TY_STRUCT && t->kind != TY_UNION)
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "@offset_of requires a struct or union "
                                       "type",
                        .found       = ty_name(t),
                    };
                    diag_emit(&d);
                }
                ensure_type_layout_resolved(ctx, t);
                usize off   = 0;
                bool  found = false;
                for (const StructField *sf = t->fields; sf != nullptr;
                     sf                    = sf->next)
                {
                    usize al = ty_align(sf->ty);
                    if (al == 0)
                    {
                        al = 1;
                    }
                    if (t->kind == TY_STRUCT)
                    {
                        off = (off + al - 1) & ~(al - 1);
                    }
                    if (str_eq(sf->name, fname))
                    {
                        found = true;
                        break;
                    }
                    if (t->kind == TY_STRUCT)
                    {
                        off += ty_size(sf->ty);
                    }
                }
                if (!found)
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->args->span,
                        .primary_msg = "field not found in type for @offset_of",
                    };
                    diag_emit(&d);
                }
                node->kind = ND_NUM;
                node->val  = (i64)off;
                node->ty   = &ty_usize;
                return node->ty;
            }

        case BLT_TYPE_OF:
            {
                if (node->args == nullptr)
                {
                    return &ty_str;
                }
                Type       *ety = analyze_expr(ctx, scope, node->args);
                const char *nm  = ty_name(ety);
                node->kind      = ND_STR;
                node->str       = arena_push_str(ctx->arena, str_from_cstr(nm));
                node->ty        = &ty_str;
                return node->ty;
            }

        case BLT_COMPILE_WARN:
            {
                if (node->args == nullptr)
                {
                    node->ty = &ty_void;
                    return node->ty;
                }
                Type *mty = analyze_expr(ctx, scope, node->args);
                Str   msg = STR_EMPTY;
                if (mty->kind != TY_STR ||
                    !eval_const_str(ctx->arena, scope, node->args, &msg))
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->args->span,
                        .primary_msg = "@compile_warn expects a compile-time "
                                       "string literal",
                    };
                    diag_emit(&d);
                }
                char title_buf[256] = {};
                (void)snprintf(
                    title_buf,
                    sizeof(title_buf),
                    "compile warning: " STR_FMT,
                    STR_ARG(msg)
                );
                Diag d = {
                    .stage    = DIAG_SEMA,
                    .severity = DIAG_SEV_WARN,
                    .title    = title_buf,
                    .primary  = ctx->cur_inst_span.len > 0 ? ctx->cur_inst_span
                                                           : node->span,
                    .primary_msg = ctx->cur_inst_span.len > 0
                                       ? "triggered by this call"
                                       : "triggered here",
                    .secondary =
                        ctx->cur_inst_span.len > 0 ? node->span : (Span){},
                    .secondary_msg = ctx->cur_inst_span.len > 0
                                         ? "@compile_warn triggered here"
                                         : nullptr,
                };
                if (diag_is_collecting())
                {
                    diag_emit_soft(&d);
                }
                else if (!diag_is_suppressed())
                {
                    (void)fprintf(stderr, "warning[SEMA]: %s\n", title_buf);
                }
                node->ty = &ty_void;
                return node->ty;
            }

        case BLT_FIELDS_OF:
            diag_error(
                DIAG_SEMA,
                node->span,
                "@fields_of() can only be used as the iterable in 'when for "
                "@fields_of($T) -> f { ... }'"
            );
            return &ty_error;

        case BLT_FIELD:
            {
                if (node->args == nullptr || node->args->next == nullptr)
                {
                    return &ty_error;
                }
                Node *base_expr = node->args;
                Node *name_arg  = node->args->next;
                Type *obj_ty    = analyze_expr(ctx, scope, base_expr);
                Type *name_ty   = analyze_expr(ctx, scope, name_arg);
                if (name_ty->kind != TY_STR)
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = name_arg->span,
                        .primary_msg = "@field() field name must be a 'str'",
                        .found       = ty_name(name_ty),
                        .expected    = "str",
                    };
                    diag_emit(&d);
                }
                Str fname = STR_EMPTY;
                if (!eval_const_str(ctx->arena, scope, name_arg, &fname))
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = name_arg->span,
                        .primary_msg = "@field() field name must be a "
                                       "compile-time constant string",
                    };
                    diag_emit(&d);
                }
                if (obj_ty->kind == TY_REF)
                {
                    Node *deref = arena_push(ctx->arena, Node);
                    *deref      = (Node){
                             .kind = ND_DEREF_REF,
                             .span = base_expr->span,
                             .lhs  = base_expr,
                             .ty   = obj_ty->base,
                    };
                    base_expr = deref;
                    obj_ty    = obj_ty->base;
                }
                if (obj_ty->kind != TY_STRUCT && obj_ty->kind != TY_UNION)
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->args->span,
                        .primary_msg = "@field() requires a struct, union, or "
                                       "reference to one",
                        .found       = ty_name(obj_ty),
                    };
                    diag_emit(&d);
                }
                check_not_opaque(obj_ty, base_expr->span, "for @field()");
                ensure_type_layout_resolved(ctx, obj_ty);
                const StructField *sf = ty_find_field(obj_ty, fname);
                if (sf == nullptr)
                {
                    char title_buf[128] = {};
                    (void)snprintf(
                        title_buf,
                        sizeof(title_buf),
                        "unknown field '" STR_FMT "' on type '%s'",
                        STR_ARG(fname),
                        ty_name(obj_ty)
                    );
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .title       = title_buf,
                        .primary     = node->span,
                        .primary_msg = "no such field",
                    };
                    diag_emit(&d);
                }
                check_field_visible(ctx, obj_ty, sf, node->span);
                node->kind = ND_FIELD;
                node->lhs  = base_expr;
                node->name = sf->name;
                node->args = nullptr;
                node->ty   = sf->ty;
                return node->ty;
            }

        case BLT_ENUM_NAME:
            {
                if (node->args == nullptr)
                {
                    return &ty_str;
                }
                Type *arg_ty = analyze_expr(ctx, scope, node->args);
                if (arg_ty->kind != TY_ENUM)
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->args->span,
                        .primary_msg = "@enum_name expects an enum value",
                        .found       = ty_name(arg_ty),
                    };
                    diag_emit(&d);
                }
                node->ty = &ty_str;
                return node->ty;
            }

        case BLT_TYPE_NAME:
            {
                Type *t = resolve_type_expr(
                    ctx,
                    node->type_expr,
                    "unknown type in @type_name",
                    true
                );
                const char *nm = ty_name(t);
                node->kind     = ND_STR;
                node->str      = arena_push_str(ctx->arena, str_from_cstr(nm));
                node->ty       = &ty_str;
                return node->ty;
            }

        case BLT_HAS_FEATURE:
            {
                if (node->args == nullptr)
                {
                    return &ty_bool;
                }
                Type *fty   = analyze_expr(ctx, scope, node->args);
                Str   fname = STR_EMPTY;
                if (fty->kind != TY_STR ||
                    !eval_const_str(ctx->arena, scope, node->args, &fname))
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->args->span,
                        .primary_msg = "@has_feature expects a compile-time "
                                       "string literal",
                    };
                    diag_emit(&d);
                }
                node->kind     = ND_BOOL;
                node->bool_val = sema_has_feature(fname);
                node->ty       = &ty_bool;
                return node->ty;
            }

        case BLT_TARGET_OS:
            {
                node->kind = ND_STR;
                node->str =
                    arena_push_str(ctx->arena, str_from_cstr(sema_target_os()));
                node->ty = &ty_str;
                return node->ty;
            }

        case BLT_TARGET_ARCH:
            {
                node->kind = ND_STR;
                node->str  = arena_push_str(
                    ctx->arena,
                    str_from_cstr(sema_target_arch())
                );
                node->ty = &ty_str;
                return node->ty;
            }

        case BLT_TARGET_PTR_WIDTH:
            {
                node->kind = ND_NUM;
                node->val  = g_sema_build_cfg.target_ptr_width != 0
                                 ? (i64)g_sema_build_cfg.target_ptr_width
                                 : (i64)(sizeof(void *) * 8U);
                node->ty   = &ty_usize;
                return node->ty;
            }

        case BLT_TARGET_ENDIAN:
            {
                node->kind = ND_STR;
                node->str  = arena_push_str(
                    ctx->arena,
                    str_from_cstr(sema_target_endian())
                );
                node->ty = &ty_str;
                return node->ty;
            }

        case BLT_BUILD_PROFILE:
            {
                const char *pname = (g_sema_build_cfg.profile_name != nullptr &&
                                     g_sema_build_cfg.profile_name[0] != '\0')
                                        ? g_sema_build_cfg.profile_name
                                        : "debug";
                node->kind        = ND_STR;
                node->str = arena_push_str(ctx->arena, str_from_cstr(pname));
                node->ty  = &ty_str;
                return node->ty;
            }
    }

    node->ty = &ty_error;
    return node->ty;
}

// Checks whether `node` (already analyzed) is an assignable/addressable lvalue,
// and whether the underlying storage is mutable.
static bool check_lvalue_mut(
    Scope       *scope,
    const Node  *node,
    bool        *out_is_mut,
    Span        *out_decl_sp,
    const char **out_decl_msg
)
{
    if (node == nullptr)
    {
        return false;
    }

    switch (node->kind)
    {
        case ND_IDENT:
            {
                if (node->c_name.len > 0)
                {
                    Symbol *sym = scope_lookup(scope, node->name);
                    if (sym != nullptr && str_eq(sym->c_name, node->c_name))
                    {
                        *out_is_mut   = sym->is_mut;
                        *out_decl_sp  = sym->span;
                        *out_decl_msg = "variable declared here";
                        return true;
                    }
                    *out_is_mut   = node->is_mut;
                    *out_decl_sp  = node->span;
                    *out_decl_msg = "imported global here";
                    return true;
                }
                Symbol *sym = scope_lookup(scope, node->name);
                if (sym == nullptr)
                {
                    return false;
                }
                *out_is_mut   = sym->is_mut;
                *out_decl_sp  = sym->span;
                *out_decl_msg = "variable declared here";
                return true;
            }

        case ND_DEREF_PTR:
        case ND_DEREF_REF:
            {
                if (node->lhs == nullptr)
                {
                    return false;
                }
                *out_is_mut = node->lhs->ty != nullptr && node->lhs->ty->is_mut;
                *out_decl_sp  = node->span;
                *out_decl_msg = "target here";
                return true;
            }

        case ND_FIELD:
            {
                if (node->lhs == nullptr || node->lhs->ty == nullptr ||
                    (node->lhs->ty->kind != TY_STRUCT &&
                     node->lhs->ty->kind != TY_UNION))
                {
                    return false;
                }
                return check_lvalue_mut(
                    scope,
                    node->lhs,
                    out_is_mut,
                    out_decl_sp,
                    out_decl_msg
                );
            }

        case ND_INDEX:
            {
                if (node->lhs == nullptr || node->lhs->ty == nullptr)
                {
                    return false;
                }
                if (node->lhs->ty->kind == TY_ARRAY)
                {
                    return check_lvalue_mut(
                        scope,
                        node->lhs,
                        out_is_mut,
                        out_decl_sp,
                        out_decl_msg
                    );
                }
                if (node->lhs->ty->kind == TY_SLICE ||
                    node->lhs->ty->kind == TY_MPTR)
                {
                    *out_is_mut   = node->lhs->ty->is_mut;
                    *out_decl_sp  = node->lhs->span;
                    *out_decl_msg = "pointer/slice here";
                    return true;
                }
                return false;
            }

        default:
            return false;
    }
}

static Type *analyze_expr(SemaCtx *ctx, Scope *scope, Node *node)
{
    return analyze_expr_expected(ctx, scope, node, nullptr);
}

static TypeExpr *node_to_type_expr(Arena *arena, const Node *arg)
{
    if (arg == nullptr)
    {
        return nullptr;
    }
    if (arg->kind == ND_TYPE_ARG)
    {
        return arg->type_expr;
    }
    if (arg->kind == ND_IDENT)
    {
        TypeExpr *te = arena_push_array(arena, TypeExpr, 1);
        te->kind     = TYE_NAME;
        te->name     = arg->name;
        te->span     = arg->span;
        return te;
    }
    if (arg->kind == ND_GENERIC_VAL)
    {
        TypeExpr *te = arena_push_array(arena, TypeExpr, 1);
        te->kind     = TYE_GENERIC_PARAM;
        te->name     = arg->name;
        te->span     = arg->span;
        return te;
    }
    if (arg->kind == ND_ADDR && arg->lhs != nullptr)
    {
        TypeExpr *inner = node_to_type_expr(arena, arg->lhs);
        if (inner == nullptr)
        {
            return nullptr;
        }
        TypeExpr *te = arena_push_array(arena, TypeExpr, 1);
        te->kind     = arg->is_raw ? TYE_PTR : TYE_REF;
        te->is_mut   = arg->is_mut;
        te->inner    = inner;
        te->span     = arg->span;
        return te;
    }
    if (arg->kind == ND_FIELD)
    {
        const Node *parts[32];
        usize       part_count = 0;
        const Node *p          = arg->lhs;
        while (p != nullptr && p->kind == ND_FIELD && part_count < 32)
        {
            parts[part_count++] = p;
            p                   = p->lhs;
        }
        if (p != nullptr && p->kind == ND_IDENT)
        {
            StrBuilder mb = sb_init(arena);
            sb_append_str(&mb, p->name);
            for (usize i = part_count; i > 0; i--)
            {
                sb_append_char(&mb, '.');
                sb_append_str(&mb, parts[i - 1]->name);
            }
            TypeExpr *te = arena_push_array(arena, TypeExpr, 1);
            te->kind     = TYE_NAME;
            te->mod_name = sb_to_str(&mb, arena);
            te->name     = arg->name;
            te->span     = arg->span;
            return te;
        }
        return nullptr;
    }
    if (arg->kind == ND_CALL && arg->lhs != nullptr)
    {
        TypeExpr *base = node_to_type_expr(arena, arg->lhs);
        if (base == nullptr || base->kind != TYE_NAME)
        {
            return nullptr;
        }
        TypeArg  head = {};
        TypeArg *cur  = &head;
        for (const Node *a = arg->args; a != nullptr; a = a->next)
        {
            TypeArg  *ta = arena_push_array(arena, TypeArg, 1);
            TypeExpr *ae = node_to_type_expr(arena, a);
            if (ae != nullptr)
            {
                ta->type_expr = ae;
            }
            else
            {
                ta->expr = (Node *)a;
            }
            ta->span = a->span;
            cur = cur->next = ta;
        }
        base->kind      = TYE_GENERIC_INST;
        base->type_args = head.next;
        base->span      = arg->span;
        return base;
    }
    return nullptr;
}

static Type *
resolve_call_type_arg(SemaCtx *ctx, const Node *arg, Span param_span)
{
    if (arg->kind == ND_TYPE_ARG)
    {
        return resolve_type_expr(
            ctx,
            arg->type_expr,
            "unknown type argument",
            true
        );
    }
    if (arg->kind == ND_IDENT)
    {
        return resolve_type_name(
            ctx,
            arg->name,
            arg->span,
            "unknown type argument",
            true
        );
    }
    if (arg->kind == ND_GENERIC_VAL)
    {
        const GenBind *b = gen_env_lookup(ctx->gen_env, arg->name);
        if (b == nullptr || b->is_const)
        {
            Diag d = {
                .stage         = DIAG_TYPE,
                .primary       = arg->span,
                .primary_msg   = "expected a type argument",
                .secondary     = param_span,
                .secondary_msg = "type parameter declared here",
            };
            diag_emit(&d);
        }
        return b->ty;
    }
    if (arg->kind == ND_ADDR && arg->lhs != nullptr)
    {
        Type *base = resolve_call_type_arg(ctx, arg->lhs, param_span);
        if (!arg->is_raw)
        {
            check_not_opaque(base, arg->lhs->span, "behind a reference");
        }
        return arg->is_raw ? ty_make_ptr(ctx->arena, base, arg->is_mut)
                           : ty_make_ref(ctx->arena, base, arg->is_mut);
    }
    if (arg->kind == ND_FIELD)
    {
        // Qualified type name `ns.Type` or `a.b.Type`
        const Node *parts[32];
        usize       part_count = 0;
        const Node *p          = arg->lhs;
        while (p != nullptr && p->kind == ND_FIELD && part_count < 32)
        {
            parts[part_count++] = p;
            p                   = p->lhs;
        }
        if (p != nullptr && p->kind == ND_IDENT)
        {
            StrBuilder mb = sb_init(ctx->arena);
            sb_append_str(&mb, p->name);
            for (usize i = part_count; i > 0; i--)
            {
                sb_append_char(&mb, '.');
                sb_append_str(&mb, parts[i - 1]->name);
            }
            TypeExpr synth = {
                .kind     = TYE_NAME,
                .mod_name = sb_to_str(&mb, ctx->arena),
                .name     = arg->name,
                .span     = arg->span,
            };
            return resolve_type_expr(
                ctx,
                &synth,
                "unknown type argument",
                true
            );
        }
    }
    if (arg->kind == ND_CALL)
    {
        TypeExpr *te = node_to_type_expr(ctx->arena, arg);
        if (te != nullptr)
        {
            return resolve_type_expr(ctx, te, "unknown type argument", true);
        }
    }

    Diag d = {
        .stage         = DIAG_TYPE,
        .primary       = arg->span,
        .primary_msg   = "expected a type argument for '$T' parameter",
        .secondary     = param_span,
        .secondary_msg = "type parameter declared here",
    };
    diag_emit(&d);
}

static void bind_or_check_gen_type(
    Arena  *arena,
    GenEnv *env,
    Str     name,
    Type   *actual,
    Node   *arg_node,
    Span    arg_span,
    Span    param_span
)
{
    const GenBind *existing = gen_env_lookup(env, name);
    if (existing == nullptr)
    {
        gen_env_add(arena, env, name, false, actual, 0);
        return;
    }
    if (existing->is_const)
    {
        Diag d = {
            .stage         = DIAG_TYPE,
            .primary       = arg_span,
            .primary_msg   = "generic parameter kind mismatch (type vs const)",
            .secondary     = param_span,
            .secondary_msg = "parameter declared here",
        };
        diag_emit(&d);
    }
    if (arg_node != nullptr)
    {
        check_init_type(
            arg_span,
            param_span,
            "generic parameter declared here",
            existing->ty,
            arg_node,
            "generic type argument mismatch"
        );
        return;
    }
    if (!ty_eq(existing->ty, actual))
    {
        char title_buf[128] = {};
        (void)snprintf(
            title_buf,
            sizeof(title_buf),
            "conflicting types inferred for generic parameter '$" STR_FMT "'",
            STR_ARG(name)
        );
        Diag d = {
            .stage         = DIAG_TYPE,
            .title         = title_buf,
            .primary       = arg_span,
            .primary_msg   = "type does not match earlier binding",
            .secondary     = param_span,
            .secondary_msg = "parameter declared here",
            .found         = ty_name(actual),
            .expected      = ty_name(existing->ty),
        };
        diag_emit(&d);
    }
}

static void bind_or_check_gen_const(
    Arena  *arena,
    GenEnv *env,
    Str     name,
    Type   *cty,
    i64     val,
    Span    arg_span,
    Span    param_span
)
{
    const GenBind *existing = gen_env_lookup(env, name);
    if (existing == nullptr)
    {
        gen_env_add(arena, env, name, true, cty, val);
        return;
    }
    if (!existing->is_const || existing->const_val != val)
    {
        char found_buf[64] = {};
        char exp_buf[64]   = {};
        (void)snprintf(found_buf, sizeof(found_buf), "%lld", (long long)val);
        (void)snprintf(
            exp_buf,
            sizeof(exp_buf),
            "%lld",
            (long long)existing->const_val
        );
        Diag d = {
            .stage         = DIAG_TYPE,
            .primary       = arg_span,
            .primary_msg   = "conflicting compile-time constant for generic "
                             "parameter",
            .secondary     = param_span,
            .secondary_msg = "parameter declared here",
            .found         = found_buf,
            .expected      = exp_buf,
        };
        diag_emit(&d);
    }
}

static TypeExpr *subst_type_expr(
    Arena              *arena,
    const TypeExpr     *te,
    const GenericParam *params,
    const TypeArg      *args,
    u32                 depth
);

static Node *subst_const_node(
    Arena              *arena,
    const Node         *node,
    const GenericParam *params,
    const TypeArg      *args,
    u32                 depth
)
{
    if (node == nullptr || depth >= 32)
    {
        return (Node *)(uptr)node;
    }
    if (node->kind == ND_GENERIC_VAL)
    {
        const GenericParam *gp = params;
        const TypeArg      *ta = args;
        while (gp != nullptr)
        {
            if (str_eq(gp->name, node->name) && gp->is_const)
            {
                const Node *rep = (ta != nullptr && ta->expr != nullptr)
                                      ? ta->expr
                                      : gp->default_expr;
                if (rep != nullptr)
                {
                    return clone_node(arena, rep);
                }
            }
            gp = gp->next;
            if (ta != nullptr)
            {
                ta = ta->next;
            }
        }
        return (Node *)(uptr)node;
    }
    Node *copy = arena_push(arena, Node);
    *copy      = *node;
    if (node->lhs != nullptr)
    {
        copy->lhs = subst_const_node(arena, node->lhs, params, args, depth + 1);
    }
    if (node->rhs != nullptr)
    {
        copy->rhs = subst_const_node(arena, node->rhs, params, args, depth + 1);
    }
    if (node->cond != nullptr)
    {
        copy->cond =
            subst_const_node(arena, node->cond, params, args, depth + 1);
    }
    if (node->then_branch != nullptr)
    {
        copy->then_branch =
            subst_const_node(arena, node->then_branch, params, args, depth + 1);
    }
    if (node->else_branch != nullptr)
    {
        copy->else_branch =
            subst_const_node(arena, node->else_branch, params, args, depth + 1);
    }
    if (node->init != nullptr)
    {
        copy->init =
            subst_const_node(arena, node->init, params, args, depth + 1);
    }
    if (node->step != nullptr)
    {
        copy->step =
            subst_const_node(arena, node->step, params, args, depth + 1);
    }
    if (node->body != nullptr)
    {
        copy->body =
            subst_const_node(arena, node->body, params, args, depth + 1);
    }
    if (node->args != nullptr)
    {
        Node  ahead = {};
        Node *acur  = &ahead;
        for (const Node *a = node->args; a != nullptr; a = a->next)
        {
            Node *ac = subst_const_node(arena, a, params, args, depth + 1);
            ac->next = nullptr;
            acur = acur->next = ac;
        }
        copy->args = ahead.next;
    }
    if (node->type_expr != nullptr)
    {
        copy->type_expr =
            subst_type_expr(arena, node->type_expr, params, args, depth + 1);
    }
    return copy;
}

static TypeExpr *subst_type_expr(
    Arena              *arena,
    const TypeExpr     *te,
    const GenericParam *params,
    const TypeArg      *args,
    u32                 depth
)
{
    if (te == nullptr || depth >= 32)
    {
        return (TypeExpr *)(uptr)te;
    }
    if (te->kind == TYE_GENERIC_PARAM)
    {
        const GenericParam *gp = params;
        const TypeArg      *ta = args;
        while (gp != nullptr)
        {
            if (str_eq(gp->name, te->name) && !gp->is_const)
            {
                TypeExpr *rep = (ta != nullptr && ta->type_expr != nullptr)
                                    ? ta->type_expr
                                    : gp->default_type;
                if (rep != nullptr)
                {
                    return rep;
                }
            }
            gp = gp->next;
            if (ta != nullptr)
            {
                ta = ta->next;
            }
        }
        return (TypeExpr *)(uptr)te;
    }
    TypeExpr *copy = arena_push(arena, TypeExpr);
    *copy          = *te;
    if (te->inner != nullptr)
    {
        copy->inner =
            subst_type_expr(arena, te->inner, params, args, depth + 1);
    }
    if (te->err_type != nullptr)
    {
        copy->err_type =
            subst_type_expr(arena, te->err_type, params, args, depth + 1);
    }
    if (te->kind == TYE_ARRAY && te->len_expr != nullptr)
    {
        copy->len_expr =
            subst_const_node(arena, te->len_expr, params, args, depth + 1);
    }
    if (te->kind == TYE_FN && te->params != nullptr)
    {
        Param  phead = {};
        Param *pcur  = &phead;
        for (const Param *fp = te->params; fp != nullptr; fp = fp->next)
        {
            Param *np = arena_push(arena, Param);
            *np       = *fp;
            np->next  = nullptr;
            np->type_expr =
                subst_type_expr(arena, fp->type_expr, params, args, depth + 1);
            pcur = pcur->next = np;
        }
        copy->params = phead.next;
    }
    if (te->type_args != nullptr)
    {
        TypeArg  head = {};
        TypeArg *cur  = &head;
        for (const TypeArg *a = te->type_args; a != nullptr; a = a->next)
        {
            TypeArg *na = arena_push(arena, TypeArg);
            *na         = *a;
            na->next    = nullptr;
            if (a->type_expr != nullptr)
            {
                na->type_expr = subst_type_expr(
                    arena,
                    a->type_expr,
                    params,
                    args,
                    depth + 1
                );
            }
            if (a->expr != nullptr)
            {
                na->expr =
                    subst_const_node(arena, a->expr, params, args, depth + 1);
            }
            cur = cur->next = na;
        }
        copy->type_args = head.next;
    }
    return copy;
}

static void unify_type_expr_impl(
    SemaCtx        *ctx,
    ModInfo        *callee_mod,
    GenEnv         *env,
    const TypeExpr *pat,
    Type           *actual,
    Node           *arg_node,
    Span            arg_span,
    Span            param_span
);

static void unify_type_expr(
    SemaCtx        *ctx,
    ModInfo        *callee_mod,
    GenEnv         *env,
    const TypeExpr *pat,
    Type           *actual,
    Node           *arg_node,
    Span            arg_span,
    Span            param_span
)
{
    if (pat == nullptr || actual == nullptr)
    {
        return;
    }
    if (ctx->unify_depth >= MAX_MONO_DEPTH)
    {
        Diag d = {
            .stage         = DIAG_SEMA,
            .primary       = arg_span,
            .primary_msg   = "maximum generic unification depth exceeded",
            .secondary     = param_span,
            .secondary_msg = "parameter declared here",
        };
        diag_emit(&d);
    }
    ctx->unify_depth++;
    unify_type_expr_impl(
        ctx,
        callee_mod,
        env,
        pat,
        actual,
        arg_node,
        arg_span,
        param_span
    );
    ctx->unify_depth--;
}

static void unify_type_expr_impl(
    SemaCtx        *ctx,
    ModInfo        *callee_mod,
    GenEnv         *env,
    const TypeExpr *pat,
    Type           *actual,
    Node           *arg_node,
    Span            arg_span,
    Span            param_span
)
{
    if (pat == nullptr || actual == nullptr)
    {
        return;
    }

    switch (pat->kind)
    {
        case TYE_GENERIC_PARAM:
            bind_or_check_gen_type(
                ctx->arena,
                env,
                pat->name,
                actual,
                arg_node,
                arg_span,
                param_span
            );
            return;

        case TYE_PTR:
        case TYE_MPTR:
        case TYE_REF:
        case TYE_SLICE:
            {
                TypeKind want    = pat->kind == TYE_PTR    ? TY_PTR
                                   : pat->kind == TYE_MPTR ? TY_MPTR
                                   : pat->kind == TYE_REF  ? TY_REF
                                                           : TY_SLICE;
                bool ptr_to_mptr = (want == TY_MPTR && actual->kind == TY_PTR);
                if (actual->kind != want && !ptr_to_mptr)
                {
                    Diag d = {
                        .stage         = DIAG_TYPE,
                        .primary       = arg_span,
                        .primary_msg   = "argument type does not match generic "
                                         "parameter pattern",
                        .secondary     = param_span,
                        .secondary_msg = "parameter declared here",
                        .found         = ty_name(actual),
                    };
                    diag_emit(&d);
                }
                if (pat->is_mut && !actual->is_mut)
                {
                    Diag d = {
                        .stage         = DIAG_TYPE,
                        .primary       = arg_span,
                        .primary_msg   = "expected mutable pointer/reference/"
                                         "slice argument",
                        .secondary     = param_span,
                        .secondary_msg = "parameter declared here",
                        .found         = ty_name(actual),
                    };
                    diag_emit(&d);
                }
                unify_type_expr(
                    ctx,
                    callee_mod,
                    env,
                    pat->inner,
                    actual->base,
                    nullptr,
                    arg_span,
                    param_span
                );
                return;
            }

        case TYE_ARRAY:
            {
                if (actual->kind != TY_ARRAY)
                {
                    Diag d = {
                        .stage         = DIAG_TYPE,
                        .primary       = arg_span,
                        .primary_msg   = "expected fixed-size array argument",
                        .secondary     = param_span,
                        .secondary_msg = "parameter declared here",
                        .found         = ty_name(actual),
                    };
                    diag_emit(&d);
                }
                if (pat->len_expr != nullptr &&
                    pat->len_expr->kind == ND_GENERIC_VAL)
                {
                    bind_or_check_gen_const(
                        ctx->arena,
                        env,
                        pat->len_expr->name,
                        &ty_usize,
                        (i64)actual->array_len,
                        arg_span,
                        param_span
                    );
                }
                unify_type_expr(
                    ctx,
                    callee_mod,
                    env,
                    pat->inner,
                    actual->base,
                    nullptr,
                    arg_span,
                    param_span
                );
                return;
            }

        case TYE_ERR_UNION:
            {
                if (actual->kind != TY_ERR_UNION)
                {
                    Diag d = {
                        .stage         = DIAG_TYPE,
                        .primary       = arg_span,
                        .primary_msg   = "expected error union argument",
                        .secondary     = param_span,
                        .secondary_msg = "parameter declared here",
                        .found         = ty_name(actual),
                    };
                    diag_emit(&d);
                }
                unify_type_expr(
                    ctx,
                    callee_mod,
                    env,
                    pat->err_type,
                    actual->err_ty,
                    nullptr,
                    arg_span,
                    param_span
                );
                unify_type_expr(
                    ctx,
                    callee_mod,
                    env,
                    pat->inner,
                    actual->base,
                    nullptr,
                    arg_span,
                    param_span
                );
                return;
            }

        case TYE_GENERIC_INST:
            {
                ModInfo *saved_mod = ctx->cur_mod;
                ctx->cur_mod       = callee_mod;
                TypeEntry *tmpl    = nullptr;
                if (pat->mod_name.len > 0)
                {
                    ModInfo *ns =
                        resolve_namespace_path(ctx, pat->mod_name, pat->span);
                    if (ns != nullptr)
                    {
                        ExportEntry *exp =
                            lookup_mod_export(ctx, ns, pat->name, pat->span);
                        if (exp->kind == EXP_TYPE)
                        {
                            tmpl = exp->type_entry;
                        }
                    }
                }
                else
                {
                    tmpl = (TypeEntry *)
                        strmap_get_ptr(&callee_mod->types, pat->name);
                    if (tmpl != nullptr)
                    {
                        check_not_glob_ambiguous(
                            callee_mod,
                            pat->name,
                            GLOB_NS_TYPE,
                            pat->span
                        );
                    }
                }
                ctx->cur_mod = saved_mod;

                if (tmpl != nullptr && tmpl->kind == TY_DECL_ALIAS &&
                    tmpl->alias_decl != nullptr &&
                    tmpl->alias_decl->target != nullptr)
                {
                    StrBuilder ak = sb_init(ctx->arena);
                    sb_append_fmt(
                        &ak,
                        "unify_alias_%u_" STR_FMT,
                        tmpl->owner->mod->id,
                        STR_ARG(tmpl->name)
                    );
                    Str alias_key = sb_to_str(&ak, ctx->arena);
                    if (active_gen_contains(ctx, alias_key))
                    {
                        Diag d = {
                            .stage         = DIAG_SEMA,
                            .primary       = arg_span,
                            .primary_msg   = "cyclic generic type alias "
                                             "definition",
                            .secondary     = tmpl->span,
                            .secondary_msg = "generic alias declared here",
                        };
                        diag_emit(&d);
                    }
                    if (ctx->active_gen_depth >= MAX_MONO_DEPTH)
                    {
                        Diag d = {
                            .stage         = DIAG_SEMA,
                            .primary       = arg_span,
                            .primary_msg   = "maximum generic instantiation "
                                             "depth exceeded",
                            .secondary     = tmpl->span,
                            .secondary_msg = "generic alias declared here",
                        };
                        diag_emit(&d);
                    }
                    ctx->active_gen_keys[ctx->active_gen_depth++] = alias_key;
                    TypeExpr *expanded = subst_type_expr(
                        ctx->arena,
                        tmpl->alias_decl->target,
                        tmpl->alias_decl->gen_params,
                        pat->type_args,
                        0
                    );
                    if (diag_is_collecting() || diag_is_suppressed())
                    {
                        jmp_buf renv;
                        bool    pushed = diag_recover_push(&renv);
                        if (!pushed || setjmp(renv) == 0)
                        {
                            unify_type_expr(
                                ctx,
                                tmpl->owner,
                                env,
                                expanded,
                                actual,
                                arg_node,
                                arg_span,
                                param_span
                            );
                            if (pushed)
                            {
                                diag_recover_pop();
                            }
                        }
                    }
                    else
                    {
                        unify_type_expr(
                            ctx,
                            tmpl->owner,
                            env,
                            expanded,
                            actual,
                            arg_node,
                            arg_span,
                            param_span
                        );
                    }
                    ctx->active_gen_depth--;
                    return;
                }

                if (tmpl == nullptr || actual->gen_origin != tmpl)
                {
                    char exp_buf[96] = {};
                    (void)snprintf(
                        exp_buf,
                        sizeof(exp_buf),
                        STR_FMT "(...)",
                        STR_ARG(pat->name)
                    );
                    Diag d = {
                        .stage         = DIAG_TYPE,
                        .primary       = arg_span,
                        .primary_msg   = "argument does not match generic "
                                         "struct/enum parameter",
                        .secondary     = param_span,
                        .secondary_msg = "parameter declared here",
                        .found         = ty_name(actual),
                        .expected      = exp_buf,
                    };
                    diag_emit(&d);
                }

                const TypeArg *ta = pat->type_args;
                for (usize i = 0; i < actual->gen_arg_count && ta != nullptr;
                     i++, ta = ta->next)
                {
                    if (actual->gen_arg_is_const[i])
                    {
                        if (ta->type_expr != nullptr &&
                            ta->type_expr->kind == TYE_GENERIC_PARAM)
                        {
                            bind_or_check_gen_const(
                                ctx->arena,
                                env,
                                ta->type_expr->name,
                                actual->gen_type_args[i],
                                actual->gen_const_args[i],
                                arg_span,
                                param_span
                            );
                        }
                        else if (ta->expr != nullptr &&
                                 ta->expr->kind == ND_GENERIC_VAL)
                        {
                            bind_or_check_gen_const(
                                ctx->arena,
                                env,
                                ta->expr->name,
                                actual->gen_type_args[i],
                                actual->gen_const_args[i],
                                arg_span,
                                param_span
                            );
                        }
                    }
                    else
                    {
                        unify_type_expr(
                            ctx,
                            callee_mod,
                            env,
                            ta->type_expr,
                            actual->gen_type_args[i],
                            nullptr,
                            arg_span,
                            param_span
                        );
                    }
                }
                return;
            }

        case TYE_FN:
            if (actual->kind == TY_FN)
            {
                const Param    *pp = pat->params;
                const TypeList *ap = actual->params;
                while (pp != nullptr && ap != nullptr)
                {
                    unify_type_expr(
                        ctx,
                        callee_mod,
                        env,
                        pp->type_expr,
                        ap->ty,
                        nullptr,
                        arg_span,
                        param_span
                    );
                    pp = pp->next;
                    ap = ap->next;
                }
                if (pat->inner != nullptr && actual->base != nullptr)
                {
                    unify_type_expr(
                        ctx,
                        callee_mod,
                        env,
                        pat->inner,
                        actual->base,
                        nullptr,
                        arg_span,
                        param_span
                    );
                }
            }
            return;

        default:
            return;
    }
}

static Proc *instantiate_generic_proc_call(
    SemaCtx *ctx,
    Scope   *scope,
    Proc    *tmpl,
    Node    *call_node
)
{
    if (ctx->mono_depth >= MAX_MONO_DEPTH)
    {
        Diag d = {
            .stage         = DIAG_SEMA,
            .primary       = call_node->span,
            .primary_msg   = "maximum generic instantiation depth exceeded",
            .secondary     = tmpl->span,
            .secondary_msg = "generic procedure declared here",
        };
        diag_emit(&d);
    }

    ModInfo *callee_mod = find_mod_by_id(ctx, tmpl->owner_mod_id);
    if (callee_mod == nullptr)
    {
        callee_mod = ctx->cur_mod;
    }

    GenEnv env = { .parent = nullptr, .binds = nullptr };

    typedef struct RtArgRef RtArgRef;

    struct RtArgRef
    {
        RtArgRef *next;
        Node     *node;
    };

    RtArgRef  rt_head = {};
    RtArgRef *rt_cur  = &rt_head;

    Param *p = tmpl->params;
    Node  *a = call_node->args;

    while (p != nullptr && a != nullptr)
    {
        if (p->is_pack)
        {
            break;
        }
        Node *next_a = a->next;

        if (p->is_type_param)
        {
            Type *arg_ty = resolve_call_type_arg(ctx, a, p->span);
            bind_or_check_gen_type(
                ctx->arena,
                &env,
                p->name,
                arg_ty,
                nullptr,
                a->span,
                p->span
            );
        }
        else if (p->is_const_param)
        {
            ModInfo *saved_mod = ctx->cur_mod;
            GenEnv  *saved_env = ctx->gen_env;
            ctx->cur_mod       = callee_mod;
            ctx->gen_env       = &env;
            Type *cty          = resolve_type_expr(
                ctx,
                p->type_expr,
                "unknown const generic parameter type",
                false
            );
            ctx->cur_mod = saved_mod;
            ctx->gen_env = saved_env;

            (void)analyze_expr_expected(ctx, scope, a, cty);
            i64 cval = 0;
            if (!is_const_expr(scope, a) || !eval_const_int(scope, a, &cval))
            {
                Diag d = {
                    .stage         = DIAG_SEMA,
                    .primary       = a->span,
                    .primary_msg   = "generic const argument must be a "
                                     "compile-time integer constant",
                    .secondary     = p->span,
                    .secondary_msg = "const generic parameter declared here",
                };
                diag_emit(&d);
            }
            check_init_type(
                a->span,
                p->span,
                "const generic parameter declared here",
                cty,
                a,
                "generic const argument type mismatch"
            );
            bind_or_check_gen_const(
                ctx->arena,
                &env,
                p->name,
                cty,
                cval,
                a->span,
                p->span
            );
        }
        else
        {
            if (type_expr_has_generic(p->type_expr))
            {
                Type *arg_ty = analyze_expr(ctx, scope, a);
                unify_type_expr(
                    ctx,
                    callee_mod,
                    &env,
                    p->type_expr,
                    arg_ty,
                    a,
                    a->span,
                    p->span
                );
            }
            else
            {
                ModInfo *saved_mod = ctx->cur_mod;
                GenEnv  *saved_env = ctx->gen_env;
                ctx->cur_mod       = callee_mod;
                ctx->gen_env       = &env;
                Type *exp_ty       = resolve_type_expr(
                    ctx,
                    p->type_expr,
                    "unknown parameter type",
                    false
                );
                ctx->cur_mod = saved_mod;
                ctx->gen_env = saved_env;

                (void)analyze_expr_expected(ctx, scope, a, exp_ty);
                check_init_type(
                    a->span,
                    p->span,
                    "parameter declared here",
                    exp_ty,
                    a,
                    "argument type mismatch"
                );
            }

            RtArgRef *ref = arena_push(ctx->arena, RtArgRef);
            ref->next     = nullptr;
            ref->node     = a;
            rt_cur = rt_cur->next = ref;
        }

        p = p->next;
        a = next_a;
    }

    if (p != nullptr && p->is_pack)
    {
        usize pack_len = 0;
        for (const Node *t = a; t != nullptr; t = t->next)
        {
            pack_len++;
        }
        Type **pack_tys   = pack_len > 0
                                ? arena_push_array(ctx->arena, Type *, pack_len)
                                : nullptr;
        Str   *pack_names = pack_len > 0
                                ? arena_push_array(ctx->arena, Str, pack_len)
                                : nullptr;
        usize  pi         = 0;
        while (a != nullptr)
        {
            Node *next_a = a->next;
            Type *arg_ty = analyze_expr(ctx, scope, a);
            check_not_opaque(arg_ty, a->span, "as variadic pack argument");
            if (arg_ty->kind == TY_VOID)
            {
                Diag d = {
                    .stage       = DIAG_TYPE,
                    .primary     = a->span,
                    .primary_msg = "cannot pass 'void' to variadic pack "
                                   "parameter",
                };
                diag_emit(&d);
            }
            pack_tys[pi]  = arg_ty;
            StrBuilder nb = sb_init(ctx->arena);
            sb_append_fmt(&nb, "__tnc_pack_%zu", pi);
            pack_names[pi] = sb_to_str(&nb, ctx->arena);
            RtArgRef *ref  = arena_push(ctx->arena, RtArgRef);
            ref->next      = nullptr;
            ref->node      = a;
            rt_cur = rt_cur->next = ref;
            a                     = next_a;
            pi++;
        }
        Str pack_ty_name =
            (p->type_expr != nullptr && p->type_expr->kind == TYE_GENERIC_PARAM)
                ? p->type_expr->name
                : p->name;
        gen_env_add_pack(
            ctx->arena,
            &env,
            pack_ty_name,
            p->name,
            pack_tys,
            pack_names,
            pack_len
        );
        p = p->next;
    }

    if (p != nullptr || (a != nullptr && !tmpl->is_variadic))
    {
        emit_call_arity_err(tmpl, call_node);
    }

    while (a != nullptr)
    {
        Node *next_a = a->next;
        (void)analyze_expr(ctx, scope, a);
        RtArgRef *ref = arena_push(ctx->arena, RtArgRef);
        ref->next     = nullptr;
        ref->node     = a;
        rt_cur = rt_cur->next = ref;
        a                     = next_a;
    }

    // Evaluate `where` constraints before instantiating the procedure body
    ModInfo  *saved_mod = ctx->cur_mod;
    GenEnv   *saved_env = ctx->gen_env;
    LspIndex *saved_wlp = g_lsp_index;
    g_lsp_index         = nullptr;
    ctx->cur_mod        = callee_mod;
    ctx->gen_env        = &env;

    for (const Node *wc = tmpl->where_clauses; wc != nullptr; wc = wc->next)
    {
        Node *cl  = clone_node(ctx->arena, wc);
        Type *cty = analyze_expr(ctx, &callee_mod->scope, cl);
        i64   val = 0;
        if (cty->kind != TY_BOOL || !is_const_expr(&callee_mod->scope, cl) ||
            !eval_const_int(&callee_mod->scope, cl, &val))
        {
            g_lsp_index  = saved_wlp;
            ctx->cur_mod = saved_mod;
            ctx->gen_env = saved_env;
            Diag d       = {
                      .stage       = DIAG_SEMA,
                      .primary     = wc->span,
                      .primary_msg = "'where' constraint must be a compile-time bool "
                                     "expression",
            };
            diag_emit(&d);
        }
        if (val == 0)
        {
            g_lsp_index         = saved_wlp;
            ctx->cur_mod        = saved_mod;
            ctx->gen_env        = saved_env;
            Str  expr_s         = wc->span.loc != nullptr
                                      ? str_from_parts(wc->span.loc, wc->span.len)
                                      : STR_LIT("where");
            char title_buf[160] = {};
            (void)snprintf(
                title_buf,
                sizeof(title_buf),
                "generic 'where' constraint '" STR_FMT "' not satisfied",
                STR_ARG(expr_s)
            );
            Diag d = {
                .stage         = DIAG_SEMA,
                .title         = title_buf,
                .primary       = call_node->span,
                .primary_msg   = "constraint failed for this call",
                .secondary     = wc->span,
                .secondary_msg = "failed 'where' constraint declared here",
            };
            diag_emit(&d);
        }
    }
    g_lsp_index = saved_wlp;

    Type *ret_ty = tmpl->ret_type_expr != nullptr
                       ? resolve_type_expr(
                             ctx,
                             tmpl->ret_type_expr,
                             "unknown generic return type",
                             true
                         )
                       : &ty_void;
    check_not_opaque(ret_ty, tmpl->span, "as return type");

    Param  phead = {};
    Param *pcur  = &phead;
    for (const Param *tp = tmpl->params; tp != nullptr; tp = tp->next)
    {
        if (tp->is_type_param || tp->is_const_param)
        {
            continue;
        }
        if (tp->is_pack)
        {
            const GenBind *pb = gen_env_lookup_pack_param(&env, tp->name);
            if (pb != nullptr)
            {
                for (usize pi = 0; pi < pb->pack_len; pi++)
                {
                    Param *cp     = arena_push(ctx->arena, Param);
                    *cp           = *tp;
                    cp->next      = nullptr;
                    cp->is_pack   = false;
                    cp->name      = pb->pack_names[pi];
                    cp->type_expr = nullptr;
                    cp->ty        = pb->pack_tys[pi];
                    pcur = pcur->next = cp;
                }
            }
            continue;
        }
        Param *cp     = arena_push(ctx->arena, Param);
        *cp           = *tp;
        cp->next      = nullptr;
        cp->type_expr = clone_type_expr(ctx->arena, tp->type_expr);
        cp->ty        = resolve_type_expr(
            ctx,
            cp->type_expr,
            "unknown parameter type",
            false
        );
        check_not_opaque(cp->ty, cp->span, "as parameter type");
        pcur = pcur->next = cp;
    }

    ctx->cur_mod = saved_mod;
    ctx->gen_env = saved_env;

    // Re-check runtime args against resolved concrete parameter types
    // (handles implicit mut-to-const downgrades like []mut T -> []T)
    Param    *cp_chk = phead.next;
    RtArgRef *ra_chk = rt_head.next;
    while (cp_chk != nullptr && ra_chk != nullptr)
    {
        check_init_type(
            ra_chk->node->span,
            cp_chk->span,
            "parameter declared here",
            cp_chk->ty,
            ra_chk->node,
            "argument type mismatch"
        );
        cp_chk = cp_chk->next;
        ra_chk = ra_chk->next;
    }

    // Build mangled C symbol name from ordered bindings
    StrBuilder cb = sb_init(ctx->arena);
    sb_append_fmt(
        &cb,
        "tnc_m%u__" STR_FMT,
        callee_mod->mod->id,
        STR_ARG(tmpl->name)
    );
    for (const GenBind *b = env.binds; b != nullptr; b = b->next)
    {
        sb_append_cstr(&cb, "__");
        if (b->is_pack)
        {
            sb_append_fmt(&cb, "P%zu", b->pack_len);
            for (usize pi = 0; pi < b->pack_len; pi++)
            {
                sb_append_cstr(&cb, "_");
                sb_append_str(&cb, ty_mangle(ctx->arena, b->pack_tys[pi]));
            }
        }
        else if (b->is_const)
        {
            if (b->const_val < 0)
            {
                sb_append_fmt(
                    &cb,
                    "n%llu",
                    (unsigned long long)(0ULL - (u64)b->const_val)
                );
            }
            else
            {
                sb_append_fmt(&cb, "%lld", (long long)b->const_val);
            }
        }
        else
        {
            sb_append_str(&cb, ty_mangle(ctx->arena, b->ty));
        }
    }
    Str mangled = sb_to_str(&cb, ctx->arena);

    if (mangled.len > MAX_MANGLED_LEN)
    {
        Diag d = {
            .stage         = DIAG_SEMA,
            .primary       = call_node->span,
            .primary_msg   = "mangled generic procedure name exceeds maximum "
                             "length",
            .secondary     = tmpl->span,
            .secondary_msg = "generic procedure declared here",
        };
        diag_emit(&d);
    }

    // Commit filtered runtime args only after validation passes.
    Node  final_head = {};
    Node *final_cur  = &final_head;
    for (RtArgRef *r = rt_head.next; r != nullptr; r = r->next)
    {
        r->node->next = nullptr;
        final_cur = final_cur->next = r->node;
    }
    call_node->args = final_head.next;

    Proc *cached = (Proc *)strmap_get_ptr(&ctx->mono_procs, mangled);
    if (cached != nullptr)
    {
        return cached;
    }

    if (ctx->mono_instances >= MAX_MONO_INSTANCES)
    {
        Diag d = {
            .stage         = DIAG_SEMA,
            .primary       = call_node->span,
            .primary_msg   = "maximum monomorphized instance limit exceeded",
            .secondary     = tmpl->span,
            .secondary_msg = "generic procedure declared here",
        };
        diag_emit(&d);
    }
    ctx->mono_instances++;

    Proc *inst        = arena_push(ctx->arena, Proc);
    *inst             = *tmpl;
    inst->next        = nullptr;
    inst->is_generic  = false;
    inst->is_exported = false;
    inst->c_name      = mangled;
    inst->params      = phead.next;
    inst->ret_ty      = ret_ty;
    inst->body        = clone_node(ctx->arena, tmpl->body);

    strmap_put_ptr(&ctx->mono_procs, mangled, inst);

    // Save caller analysis state and analyze the monomorphized body
    Proc *volatile saved_proc     = ctx->cur_proc;
    volatile u32 saved_loop       = ctx->loop_depth;
    volatile u32 saved_switch     = ctx->switch_depth;
    volatile u32 saved_defer      = ctx->defer_depth;
    volatile u32 saved_mono_depth = ctx->mono_depth;
    volatile u32 saved_active_gen = ctx->active_gen_depth;
    ModInfo *volatile saved_mod_v = saved_mod;
    GenEnv *volatile saved_env_v  = saved_env;
    LspIndex *volatile saved_lsp  = g_lsp_index;
    LoopInfo saved_loops[MAX_LOOP_DEPTH];
    if (saved_loop > 0)
    {
        memcpy(saved_loops, ctx->loop_stack, saved_loop * sizeof(LoopInfo));
    }

    Span saved_inst_span = ctx->cur_inst_span;
    if (ctx->cur_inst_span.len == 0 && call_node != nullptr &&
        call_node->span.len > 0)
    {
        ctx->cur_inst_span = call_node->span;
    }
    g_lsp_index  = nullptr;
    ctx->gen_env = &env;
    ctx->mono_depth++;
    bool mono_failed = false;
    if (diag_is_collecting() || diag_is_suppressed())
    {
        jmp_buf renv;
        bool    pushed = diag_recover_push(&renv);
        if (!pushed || setjmp(renv) == 0)
        {
            analyze_proc(ctx, callee_mod, inst);
            if (pushed)
            {
                diag_recover_pop();
            }
        }
        else
        {
            (void)strmap_remove(&ctx->mono_procs, mangled);
            mono_failed = true;
        }
    }
    else
    {
        analyze_proc(ctx, callee_mod, inst);
    }
    ctx->cur_inst_span    = saved_inst_span;
    ctx->active_gen_depth = saved_active_gen;
    ctx->mono_depth       = saved_mono_depth;
    g_lsp_index           = saved_lsp;
    ctx->cur_mod          = saved_mod_v;
    ctx->cur_proc         = saved_proc;
    ctx->gen_env          = saved_env_v;
    ctx->loop_depth       = saved_loop;
    ctx->switch_depth     = saved_switch;
    ctx->defer_depth      = saved_defer;
    if (saved_loop > 0)
    {
        memcpy(ctx->loop_stack, saved_loops, saved_loop * sizeof(LoopInfo));
    }
    if (mono_failed)
    {
        return inst;
    }

    if (ctx->mono_procs_tail == nullptr)
    {
        ctx->mono_procs_head = inst;
        ctx->mono_procs_tail = inst;
    }
    else
    {
        ctx->mono_procs_tail->next = inst;
        ctx->mono_procs_tail       = inst;
    }

    return inst;
}

static TypeEntry *find_owner_entry_for_type(SemaCtx *ctx, const Type *ty)
{
    if (ty == nullptr)
    {
        return nullptr;
    }
    if (ty->gen_origin != nullptr)
    {
        return (TypeEntry *)(uptr)ty->gen_origin;
    }
    return (TypeEntry *)u64map_get_ptr(&ctx->type_to_entry, (u64)(uptr)ty);
}

static void check_type_proc_visible(
    SemaCtx         *ctx,
    const TypeEntry *owner,
    const Proc      *type_proc,
    Span             span
)
{
    if (type_proc->vis == VIS_PUB || owner == nullptr ||
        ctx->cur_mod == owner->owner)
    {
        return;
    }
    if (type_proc->vis == VIS_PKG &&
        ctx->cur_mod->mod->pkg == owner->owner->mod->pkg)
    {
        return;
    }
    char title_buf[160] = {};
    (void)snprintf(
        title_buf,
        sizeof(title_buf),
        "%s '" STR_FMT "' on type '" STR_FMT "' is %s",
        type_proc->recv_kind != RECV_NONE ? "receiver proc" : "associated proc",
        STR_ARG(type_proc->name),
        STR_ARG(owner->name),
        type_proc->vis == VIS_PKG ? "package-private" : "private"
    );
    Diag d = {
        .stage         = DIAG_SEMA,
        .title         = title_buf,
        .primary       = span,
        .primary_msg   = "cannot access non-public proc",
        .secondary     = type_proc->span,
        .secondary_msg = "proc defined here",
        .help          = "mark the procedure with 'pub' to expose it across "
                         "modules",
    };
    diag_emit(&d);
}

static Type *proc_to_fn_type(SemaCtx *ctx, const Proc *fn)
{
    TypeList  phead = {};
    TypeList *pcur  = &phead;
    for (const Param *p = fn->params; p != nullptr; p = p->next)
    {
        TypeList *item = arena_push(ctx->arena, TypeList);
        item->next     = nullptr;
        item->ty       = p->ty;
        pcur = pcur->next = item;
    }
    return intern_fn_type(ctx, phead.next, fn->ret_ty, fn->is_variadic);
}

static TypeArg *call_args_to_type_args(
    Arena              *arena,
    const GenericParam *gp_head,
    const Node         *args
)
{
    TypeArg             head = {};
    TypeArg            *cur  = &head;
    const GenericParam *gp   = gp_head;
    for (const Node *a = args; a != nullptr; a = a->next)
    {
        TypeArg *ta = arena_push_array(arena, TypeArg, 1);
        ta->span    = a->span;
        if (gp != nullptr && gp->is_const)
        {
            ta->expr = (Node *)a;
        }
        else
        {
            TypeExpr *te = node_to_type_expr(arena, a);
            if (te != nullptr)
            {
                ta->type_expr = te;
            }
            else
            {
                ta->expr = (Node *)a;
            }
        }
        cur = cur->next = ta;
        if (gp != nullptr)
        {
            gp = gp->next;
        }
    }
    return head.next;
}

static TypeEntry *
lookup_type_entry_expr(SemaCtx *ctx, Scope *scope, Node *target)
{
    if (target == nullptr)
    {
        return nullptr;
    }
    if (target->kind == ND_IDENT)
    {
        if (scope_lookup(scope, target->name) != nullptr)
        {
            return nullptr;
        }
        TypeEntry *te =
            (TypeEntry *)strmap_get_ptr(&ctx->cur_mod->types, target->name);
        if (te != nullptr)
        {
            check_not_glob_ambiguous(
                ctx->cur_mod,
                target->name,
                GLOB_NS_TYPE,
                target->span
            );
        }
        return te;
    }
    if (target->kind == ND_FIELD)
    {
        ModInfo *ns = resolve_namespace_expr(ctx, scope, target->lhs);
        if (ns == nullptr)
        {
            return nullptr;
        }
        ExportEntry *raw =
            (ExportEntry *)strmap_get_ptr(&ns->exports, target->name);
        if (raw == nullptr || raw->kind != EXP_TYPE)
        {
            return nullptr;
        }
        ExportEntry *exp =
            lookup_mod_export(ctx, ns, target->name, target->span);
        return exp->type_entry;
    }
    return nullptr;
}

static void lsp_record_type_proc_use(
    const TypeEntry *owner_e,
    const Proc      *meth,
    const Proc      *inst,
    Span             use_sp
)
{
    if (g_lsp_index == nullptr || owner_e == nullptr || meth == nullptr)
    {
        return;
    }
    const char *ret_name =
        (inst != nullptr && inst->ret_ty != nullptr)
            ? ty_name(inst->ret_ty)
            : (meth->ret_ty != nullptr ? ty_name(meth->ret_ty) : "");
    Str hover = meth->is_generic
                    ? lsp_fmt_generic_proc_hover(g_lsp_index->arena, meth)
                    : lsp_fmt_proc_hover(g_lsp_index->arena, meth);
    (void)lsp_mark_assoc(
        lsp_mark_pkg(
            lsp_record_typed(
                LSP_SYM_PROC,
                false,
                meth->vis != VIS_PRIVATE,
                meth->name,
                owner_e->name,
                ret_name,
                use_sp,
                span_make(meth->name.ptr, (u32)meth->name.len),
                hover,
                meth->doc
            ),
            meth->vis
        ),
        meth
    );
}

static void
lsp_record_owner_type_ref(const TypeEntry *te, const Type *ty, Span use_sp)
{
    if (g_lsp_index == nullptr || te == nullptr || use_sp.len == 0)
    {
        return;
    }
    LspSymKind sk  = LSP_SYM_STRUCT;
    Str        doc = STR_EMPTY;
    if (te->kind == TY_DECL_STRUCT && te->struct_decl != nullptr)
    {
        sk  = te->struct_decl->is_union ? LSP_SYM_UNION : LSP_SYM_STRUCT;
        doc = te->struct_decl->doc;
    }
    else if (te->kind == TY_DECL_ENUM && te->enum_decl != nullptr)
    {
        sk  = LSP_SYM_ENUM;
        doc = te->enum_decl->doc;
    }
    else if (te->kind == TY_DECL_ALIAS && te->alias_decl != nullptr)
    {
        sk  = LSP_SYM_ALIAS;
        doc = te->alias_decl->doc;
    }
    Str hover = STR_EMPTY;
    if (ty != nullptr)
    {
        hover = lsp_fmt_type_hover(g_lsp_index->arena, ty, te);
    }
    else
    {
        StrBuilder hsb = sb_init(g_lsp_index->arena);
        sb_append_cstr(
            &hsb,
            sk == LSP_SYM_UNION
                ? "union "
                : (sk == LSP_SYM_ENUM
                       ? "enum "
                       : (sk == LSP_SYM_ALIAS ? "type " : "struct "))
        );
        sb_append_str(&hsb, te->name);
        lsp_sb_append_gen_params(&hsb, type_entry_gen_params(te));
        hover = sb_as_str(&hsb);
    }
    (void)lsp_mark_pkg(
        lsp_record_typed(
            sk,
            false,
            te->vis != VIS_PRIVATE,
            te->name,
            STR_EMPTY,
            ty != nullptr ? ty_name(ty)
                          : arena_push_cstr(g_lsp_index->arena, te->name),
            use_sp,
            span_make(te->name.ptr, (u32)te->name.len),
            hover,
            doc
        ),
        te->vis
    );
}

static bool resolve_type_target_expr(
    SemaCtx    *ctx,
    Scope      *scope,
    Node       *target,
    TypeEntry **out_entry,
    Type      **out_inst_ty
)
{
    if (target == nullptr)
    {
        return false;
    }

    // Generic type instantiation: `Option(i32)`, `FixedStack(i32, 8)`,
    // `mod.Option(i32)`
    if (target->kind == ND_CALL)
    {
        TypeEntry *te = lookup_type_entry_expr(ctx, scope, target->lhs);
        if (te == nullptr || type_entry_gen_params(te) == nullptr)
        {
            return false;
        }
        const GenericParam *gp_head = type_entry_gen_params(te);
        TypeArg *ta = call_args_to_type_args(ctx->arena, gp_head, target->args);
        Type    *inst_ty =
            instantiate_generic_type(ctx, te, ta, target->span, false);
        TypeEntry *nom = find_owner_entry_for_type(ctx, inst_ty);
        if (nom == nullptr)
        {
            return false;
        }
        if (g_lsp_index != nullptr)
        {
            Span tsp = target->lhs->kind == ND_FIELD
                           ? span_make(
                                 target->lhs->name.ptr,
                                 (u32)target->lhs->name.len
                             )
                           : target->lhs->span;
            lsp_record_owner_type_ref(te, inst_ty, tsp);
        }
        *out_entry   = nom;
        *out_inst_ty = inst_ty;
        return true;
    }

    TypeEntry *te = lookup_type_entry_expr(ctx, scope, target);
    if (te == nullptr)
    {
        return false;
    }
    if (type_entry_gen_params(te) != nullptr)
    {
        if (g_lsp_index != nullptr)
        {
            Span tsp = target->kind == ND_FIELD
                           ? span_make(target->name.ptr, (u32)target->name.len)
                           : target->span;
            lsp_record_owner_type_ref(te, nullptr, tsp);
        }
        *out_entry   = te;
        *out_inst_ty = nullptr;
        return true;
    }
    Type      *ty  = resolve_type_entry(ctx, te, target->span);
    TypeEntry *nom = find_owner_entry_for_type(ctx, ty);
    if (nom == nullptr)
    {
        return false;
    }
    if (g_lsp_index != nullptr)
    {
        Span tsp = target->kind == ND_FIELD
                       ? span_make(target->name.ptr, (u32)target->name.len)
                       : target->span;
        lsp_record_owner_type_ref(te, ty, tsp);
    }
    *out_entry   = nom;
    *out_inst_ty = ty;
    return true;
}

static void bind_owner_gen_env(
    SemaCtx         *ctx,
    const TypeEntry *owner,
    const Type      *inst_ty,
    const Proc      *tmpl,
    GenEnv          *env,
    Span             use_span
)
{
    if (inst_ty == nullptr || inst_ty->gen_arg_count == 0 || owner == nullptr)
    {
        return;
    }
    const GenericParam *owner_gp = type_entry_gen_params(owner);
    const GenericParam *decl_gp  = tmpl->owner_gen_params;
    const TypeArg      *recv_ta  = nullptr;

    if (tmpl->recv_kind != RECV_NONE && tmpl->params != nullptr &&
        tmpl->params->type_expr != nullptr)
    {
        const TypeExpr *inner = tmpl->params->type_expr;
        if (inner->kind == TYE_REF || inner->kind == TYE_PTR)
        {
            inner = inner->inner;
        }
        if (inner != nullptr && inner->kind == TYE_GENERIC_INST)
        {
            recv_ta = inner->type_args;
        }
    }

    for (usize i = 0; i < inst_ty->gen_arg_count && owner_gp != nullptr; i++)
    {
        Str param_name = owner_gp->name;
        if (tmpl->recv_kind == RECV_NONE && decl_gp != nullptr)
        {
            param_name = decl_gp->name;
        }
        else if (recv_ta != nullptr)
        {
            if (recv_ta->type_expr != nullptr &&
                recv_ta->type_expr->kind == TYE_GENERIC_PARAM)
            {
                param_name = recv_ta->type_expr->name;
            }
            else if (recv_ta->expr != nullptr &&
                     recv_ta->expr->kind == ND_GENERIC_VAL)
            {
                param_name = recv_ta->expr->name;
            }
        }

        if (inst_ty->gen_arg_is_const[i])
        {
            ModInfo *saved_mod = ctx->cur_mod;
            GenEnv  *saved_env = ctx->gen_env;
            ctx->cur_mod       = owner->owner;
            ctx->gen_env       = env;
            Type *cty          = resolve_type_expr(
                ctx,
                owner_gp->type_expr,
                "unknown const generic parameter type",
                false
            );
            ctx->cur_mod = saved_mod;
            ctx->gen_env = saved_env;
            bind_or_check_gen_const(
                ctx->arena,
                env,
                param_name,
                cty,
                inst_ty->gen_const_args[i],
                use_span,
                tmpl->span
            );
        }
        else
        {
            bind_or_check_gen_type(
                ctx->arena,
                env,
                param_name,
                inst_ty->gen_type_args[i],
                nullptr,
                use_span,
                tmpl->span
            );
        }

        owner_gp = owner_gp->next;
        if (decl_gp != nullptr)
        {
            decl_gp = decl_gp->next;
        }
        if (recv_ta != nullptr)
        {
            recv_ta = recv_ta->next;
        }
    }
}

static Str make_mono_type_proc_c_name(
    Arena        *arena,
    u32           mod_id,
    Str           owner_name,
    Str           proc_name,
    const GenEnv *env
)
{
    StrBuilder cb = sb_init(arena);
    sb_append_fmt(
        &cb,
        "tnc_a%u__" STR_FMT "__" STR_FMT,
        mod_id,
        STR_ARG(owner_name),
        STR_ARG(proc_name)
    );
    for (const GenBind *b = env->binds; b != nullptr; b = b->next)
    {
        sb_append_cstr(&cb, "__");
        if (b->is_pack)
        {
            sb_append_fmt(&cb, "P%zu", b->pack_len);
            for (usize pi = 0; pi < b->pack_len; pi++)
            {
                sb_append_cstr(&cb, "_");
                sb_append_str(&cb, ty_mangle(arena, b->pack_tys[pi]));
            }
        }
        else if (b->is_const)
        {
            if (b->const_val < 0)
            {
                sb_append_fmt(
                    &cb,
                    "n%llu",
                    (unsigned long long)(0ULL - (u64)b->const_val)
                );
            }
            else
            {
                sb_append_fmt(&cb, "%lld", (long long)b->const_val);
            }
        }
        else
        {
            sb_append_str(&cb, ty_mangle(arena, b->ty));
        }
    }
    return sb_to_str(&cb, arena);
}

static Proc *finish_mono_type_proc(
    SemaCtx *ctx,
    ModInfo *callee_mod,
    Proc    *tmpl,
    GenEnv  *env,
    Span     use_span
)
{
    ModInfo  *saved_mod = ctx->cur_mod;
    GenEnv   *saved_env = ctx->gen_env;
    LspIndex *saved_wlp = g_lsp_index;
    g_lsp_index         = nullptr;
    ctx->cur_mod        = callee_mod;
    ctx->gen_env        = env;

    for (const Node *wc = tmpl->where_clauses; wc != nullptr; wc = wc->next)
    {
        Node *cl  = clone_node(ctx->arena, wc);
        Type *cty = analyze_expr(ctx, &callee_mod->scope, cl);
        i64   val = 0;
        if (cty->kind != TY_BOOL || !is_const_expr(&callee_mod->scope, cl) ||
            !eval_const_int(&callee_mod->scope, cl, &val))
        {
            g_lsp_index  = saved_wlp;
            ctx->cur_mod = saved_mod;
            ctx->gen_env = saved_env;
            Diag d       = {
                      .stage       = DIAG_SEMA,
                      .primary     = wc->span,
                      .primary_msg = "'where' constraint must be a compile-time bool "
                                     "expression",
            };
            diag_emit(&d);
        }
        if (val == 0)
        {
            g_lsp_index         = saved_wlp;
            ctx->cur_mod        = saved_mod;
            ctx->gen_env        = saved_env;
            Str  expr_s         = wc->span.loc != nullptr
                                      ? str_from_parts(wc->span.loc, wc->span.len)
                                      : STR_LIT("where");
            char title_buf[160] = {};
            (void)snprintf(
                title_buf,
                sizeof(title_buf),
                "generic 'where' constraint '" STR_FMT "' not satisfied",
                STR_ARG(expr_s)
            );
            Diag d = {
                .stage         = DIAG_SEMA,
                .title         = title_buf,
                .primary       = use_span,
                .primary_msg   = "constraint failed for this call",
                .secondary     = wc->span,
                .secondary_msg = "failed 'where' constraint declared here",
            };
            diag_emit(&d);
        }
    }
    g_lsp_index = saved_wlp;

    Type *ret_ty = tmpl->ret_type_expr != nullptr
                       ? resolve_type_expr(
                             ctx,
                             tmpl->ret_type_expr,
                             "unknown generic return type",
                             true
                         )
                       : &ty_void;
    check_not_opaque(ret_ty, tmpl->span, "as return type");

    Param  phead = {};
    Param *pcur  = &phead;
    for (const Param *tp = tmpl->params; tp != nullptr; tp = tp->next)
    {
        if (tp->is_type_param || tp->is_const_param)
        {
            continue;
        }
        if (tp->is_pack)
        {
            const GenBind *pb = gen_env_lookup_pack_param(env, tp->name);
            if (pb != nullptr)
            {
                for (usize pi = 0; pi < pb->pack_len; pi++)
                {
                    Param *cp     = arena_push(ctx->arena, Param);
                    *cp           = *tp;
                    cp->next      = nullptr;
                    cp->is_pack   = false;
                    cp->name      = pb->pack_names[pi];
                    cp->type_expr = nullptr;
                    cp->ty        = pb->pack_tys[pi];
                    pcur = pcur->next = cp;
                }
            }
            continue;
        }
        Param *cp     = arena_push(ctx->arena, Param);
        *cp           = *tp;
        cp->next      = nullptr;
        cp->type_expr = clone_type_expr(ctx->arena, tp->type_expr);
        cp->ty        = resolve_type_expr(
            ctx,
            cp->type_expr,
            "unknown parameter type",
            false
        );
        check_not_opaque(cp->ty, cp->span, "as parameter type");
        pcur = pcur->next = cp;
    }

    ctx->cur_mod = saved_mod;
    ctx->gen_env = saved_env;

    Str mangled = make_mono_type_proc_c_name(
        ctx->arena,
        callee_mod->mod->id,
        tmpl->owner_name,
        tmpl->name,
        env
    );

    if (mangled.len > MAX_MANGLED_LEN)
    {
        Diag d = {
            .stage         = DIAG_SEMA,
            .primary       = use_span,
            .primary_msg   = "mangled generic proc name exceeds maximum "
                             "length",
            .secondary     = tmpl->span,
            .secondary_msg = "generic proc declared here",
        };
        diag_emit(&d);
    }

    Proc *cached = (Proc *)strmap_get_ptr(&ctx->mono_procs, mangled);
    if (cached != nullptr)
    {
        return cached;
    }

    if (ctx->mono_instances >= MAX_MONO_INSTANCES)
    {
        Diag d = {
            .stage         = DIAG_SEMA,
            .primary       = use_span,
            .primary_msg   = "maximum monomorphized instance limit exceeded",
            .secondary     = tmpl->span,
            .secondary_msg = "generic proc declared here",
        };
        diag_emit(&d);
    }
    ctx->mono_instances++;

    Proc *inst        = arena_push(ctx->arena, Proc);
    *inst             = *tmpl;
    inst->next        = nullptr;
    inst->is_generic  = false;
    inst->is_exported = false;
    inst->c_name      = mangled;
    inst->params      = phead.next;
    inst->ret_ty      = ret_ty;
    inst->body        = clone_node(ctx->arena, tmpl->body);

    strmap_put_ptr(&ctx->mono_procs, mangled, inst);

    Proc *volatile saved_proc     = ctx->cur_proc;
    volatile u32 saved_loop       = ctx->loop_depth;
    volatile u32 saved_switch     = ctx->switch_depth;
    volatile u32 saved_defer      = ctx->defer_depth;
    volatile u32 saved_mono_depth = ctx->mono_depth;
    volatile u32 saved_active_gen = ctx->active_gen_depth;
    ModInfo *volatile saved_mod_v = saved_mod;
    GenEnv *volatile saved_env_v  = saved_env;
    LspIndex *volatile saved_lsp  = g_lsp_index;
    LoopInfo saved_loops[MAX_LOOP_DEPTH];
    if (saved_loop > 0)
    {
        memcpy(saved_loops, ctx->loop_stack, saved_loop * sizeof(LoopInfo));
    }

    Span saved_inst_span = ctx->cur_inst_span;
    if (ctx->cur_inst_span.len == 0 && use_span.len > 0)
    {
        ctx->cur_inst_span = use_span;
    }
    g_lsp_index  = nullptr;
    ctx->gen_env = env;
    ctx->mono_depth++;
    bool mono_failed = false;
    if (diag_is_collecting() || diag_is_suppressed())
    {
        jmp_buf renv;
        bool    pushed = diag_recover_push(&renv);
        if (!pushed || setjmp(renv) == 0)
        {
            analyze_proc(ctx, callee_mod, inst);
            if (pushed)
            {
                diag_recover_pop();
            }
        }
        else
        {
            (void)strmap_remove(&ctx->mono_procs, mangled);
            mono_failed = true;
        }
    }
    else
    {
        analyze_proc(ctx, callee_mod, inst);
    }
    ctx->cur_inst_span    = saved_inst_span;
    ctx->active_gen_depth = saved_active_gen;
    ctx->mono_depth       = saved_mono_depth;
    g_lsp_index           = saved_lsp;
    ctx->cur_mod          = saved_mod_v;
    ctx->cur_proc         = saved_proc;
    ctx->gen_env          = saved_env_v;
    ctx->loop_depth       = saved_loop;
    ctx->switch_depth     = saved_switch;
    ctx->defer_depth      = saved_defer;
    if (saved_loop > 0)
    {
        memcpy(ctx->loop_stack, saved_loops, saved_loop * sizeof(LoopInfo));
    }
    if (mono_failed)
    {
        return inst;
    }

    if (ctx->mono_procs_tail == nullptr)
    {
        ctx->mono_procs_head = inst;
        ctx->mono_procs_tail = inst;
    }
    else
    {
        ctx->mono_procs_tail->next = inst;
        ctx->mono_procs_tail       = inst;
    }

    return inst;
}

static bool type_expr_all_bound(const TypeExpr *te, const GenEnv *env);

static bool node_all_gen_bound(const Node *n, const GenEnv *env)
{
    if (n == nullptr)
    {
        return true;
    }
    if (n->kind == ND_GENERIC_VAL)
    {
        return gen_env_lookup(env, n->name) != nullptr;
    }
    if (!type_expr_all_bound(n->type_expr, env))
    {
        return false;
    }
    if (!node_all_gen_bound(n->lhs, env) || !node_all_gen_bound(n->rhs, env) ||
        !node_all_gen_bound(n->cond, env) ||
        !node_all_gen_bound(n->init, env) ||
        !node_all_gen_bound(n->then_branch, env) ||
        !node_all_gen_bound(n->else_branch, env) ||
        !node_all_gen_bound(n->step, env) || !node_all_gen_bound(n->body, env))
    {
        return false;
    }
    for (const Node *a = n->args; a != nullptr; a = a->next)
    {
        if (!node_all_gen_bound(a, env))
        {
            return false;
        }
    }
    return true;
}

static bool type_expr_all_bound(const TypeExpr *te, const GenEnv *env)
{
    if (te == nullptr)
    {
        return true;
    }
    switch (te->kind)
    {
        case TYE_GENERIC_PARAM:
            return gen_env_lookup(env, te->name) != nullptr;
        case TYE_PTR:
        case TYE_MPTR:
        case TYE_REF:
        case TYE_SLICE:
            return type_expr_all_bound(te->inner, env);
        case TYE_ARRAY:
            return type_expr_all_bound(te->inner, env) &&
                   node_all_gen_bound(te->len_expr, env);
        case TYE_ERR_UNION:
            return type_expr_all_bound(te->err_type, env) &&
                   type_expr_all_bound(te->inner, env);
        case TYE_FN:
            for (const Param *p = te->params; p != nullptr; p = p->next)
            {
                if (!type_expr_all_bound(p->type_expr, env))
                {
                    return false;
                }
            }
            return type_expr_all_bound(te->inner, env);
        case TYE_GENERIC_INST:
            for (const TypeArg *ta = te->type_args; ta != nullptr;
                 ta                = ta->next)
            {
                if (ta->type_expr != nullptr &&
                    !type_expr_all_bound(ta->type_expr, env))
                {
                    return false;
                }
                if (ta->expr != nullptr && !node_all_gen_bound(ta->expr, env))
                {
                    return false;
                }
            }
            return true;
        case TYE_NAME:
            return true;
    }
    return true;
}

static Proc *instantiate_generic_type_proc_call(
    SemaCtx   *ctx,
    Scope     *scope,
    TypeEntry *owner,
    Type      *inst_ty,
    Proc      *tmpl,
    Node      *call_node,
    bool       recv_already_analyzed
)
{
    if (ctx->mono_depth >= MAX_MONO_DEPTH)
    {
        Diag d = {
            .stage         = DIAG_SEMA,
            .primary       = call_node->span,
            .primary_msg   = "maximum generic instantiation depth exceeded",
            .secondary     = tmpl->span,
            .secondary_msg = "generic proc declared here",
        };
        diag_emit(&d);
    }

    ModInfo *callee_mod = find_mod_by_id(ctx, tmpl->owner_mod_id);
    if (callee_mod == nullptr)
    {
        callee_mod = ctx->cur_mod;
    }

    GenEnv env = { .parent = nullptr, .binds = nullptr };
    bind_owner_gen_env(ctx, owner, inst_ty, tmpl, &env, call_node->span);

    typedef struct TypeProcRtArgRef TypeProcRtArgRef;

    struct TypeProcRtArgRef
    {
        TypeProcRtArgRef *next;
        Node             *node;
    };

    TypeProcRtArgRef  rt_head = {};
    TypeProcRtArgRef *rt_cur  = &rt_head;

    Param *p = tmpl->params;
    Node  *a = call_node->args;

    while (p != nullptr && a != nullptr)
    {
        if (p->is_pack)
        {
            break;
        }
        Node *next_a = a->next;

        if (p->is_type_param)
        {
            Type *arg_ty = resolve_call_type_arg(ctx, a, p->span);
            bind_or_check_gen_type(
                ctx->arena,
                &env,
                p->name,
                arg_ty,
                nullptr,
                a->span,
                p->span
            );
        }
        else if (p->is_const_param)
        {
            ModInfo *saved_mod = ctx->cur_mod;
            GenEnv  *saved_env = ctx->gen_env;
            ctx->cur_mod       = callee_mod;
            ctx->gen_env       = &env;
            Type *cty          = resolve_type_expr(
                ctx,
                p->type_expr,
                "unknown const generic parameter type",
                false
            );
            ctx->cur_mod = saved_mod;
            ctx->gen_env = saved_env;

            (void)analyze_expr_expected(ctx, scope, a, cty);
            i64 cval = 0;
            if (!is_const_expr(scope, a) || !eval_const_int(scope, a, &cval))
            {
                Diag d = {
                    .stage         = DIAG_SEMA,
                    .primary       = a->span,
                    .primary_msg   = "generic const argument must be a "
                                     "compile-time integer constant",
                    .secondary     = p->span,
                    .secondary_msg = "const generic parameter declared here",
                };
                diag_emit(&d);
            }
            check_init_type(
                a->span,
                p->span,
                "const generic parameter declared here",
                cty,
                a,
                "generic const argument type mismatch"
            );
            bind_or_check_gen_const(
                ctx->arena,
                &env,
                p->name,
                cty,
                cval,
                a->span,
                p->span
            );
        }
        else
        {
            if (recv_already_analyzed && p == tmpl->params)
            {
                if (type_expr_has_generic(p->type_expr))
                {
                    unify_type_expr(
                        ctx,
                        callee_mod,
                        &env,
                        p->type_expr,
                        a->ty,
                        a,
                        a->span,
                        p->span
                    );
                }
            }
            else if (type_expr_has_generic(p->type_expr))
            {
                if (type_expr_all_bound(p->type_expr, &env))
                {
                    ModInfo *saved_mod = ctx->cur_mod;
                    GenEnv  *saved_env = ctx->gen_env;
                    ctx->cur_mod       = callee_mod;
                    ctx->gen_env       = &env;
                    Type *exp_ty       = resolve_type_expr(
                        ctx,
                        p->type_expr,
                        "unknown parameter type",
                        false
                    );
                    ctx->cur_mod = saved_mod;
                    ctx->gen_env = saved_env;

                    (void)analyze_expr_expected(ctx, scope, a, exp_ty);
                    check_init_type(
                        a->span,
                        p->span,
                        "parameter declared here",
                        exp_ty,
                        a,
                        "argument type mismatch"
                    );
                }
                else
                {
                    Type *arg_ty = analyze_expr(ctx, scope, a);
                    unify_type_expr(
                        ctx,
                        callee_mod,
                        &env,
                        p->type_expr,
                        arg_ty,
                        a,
                        a->span,
                        p->span
                    );
                }
            }
            else
            {
                ModInfo *saved_mod = ctx->cur_mod;
                GenEnv  *saved_env = ctx->gen_env;
                ctx->cur_mod       = callee_mod;
                ctx->gen_env       = &env;
                Type *exp_ty       = resolve_type_expr(
                    ctx,
                    p->type_expr,
                    "unknown parameter type",
                    false
                );
                ctx->cur_mod = saved_mod;
                ctx->gen_env = saved_env;

                (void)analyze_expr_expected(ctx, scope, a, exp_ty);
                check_init_type(
                    a->span,
                    p->span,
                    "parameter declared here",
                    exp_ty,
                    a,
                    "argument type mismatch"
                );
            }

            TypeProcRtArgRef *ref = arena_push(ctx->arena, TypeProcRtArgRef);
            ref->next             = nullptr;
            ref->node             = a;
            rt_cur = rt_cur->next = ref;
        }

        p = p->next;
        a = next_a;
    }

    if (p != nullptr && p->is_pack)
    {
        usize pack_len = 0;
        for (const Node *t = a; t != nullptr; t = t->next)
        {
            pack_len++;
        }
        Type **pack_tys   = pack_len > 0
                                ? arena_push_array(ctx->arena, Type *, pack_len)
                                : nullptr;
        Str   *pack_names = pack_len > 0
                                ? arena_push_array(ctx->arena, Str, pack_len)
                                : nullptr;
        usize  pi         = 0;
        while (a != nullptr)
        {
            Node *next_a = a->next;
            Type *arg_ty = analyze_expr(ctx, scope, a);
            check_not_opaque(arg_ty, a->span, "as variadic pack argument");
            if (arg_ty->kind == TY_VOID)
            {
                Diag d = {
                    .stage       = DIAG_TYPE,
                    .primary     = a->span,
                    .primary_msg = "cannot pass 'void' to variadic pack "
                                   "parameter",
                };
                diag_emit(&d);
            }
            pack_tys[pi]  = arg_ty;
            StrBuilder nb = sb_init(ctx->arena);
            sb_append_fmt(&nb, "__tnc_pack_%zu", pi);
            pack_names[pi]        = sb_to_str(&nb, ctx->arena);
            TypeProcRtArgRef *ref = arena_push(ctx->arena, TypeProcRtArgRef);
            ref->next             = nullptr;
            ref->node             = a;
            rt_cur = rt_cur->next = ref;
            a                     = next_a;
            pi++;
        }
        Str pack_ty_name =
            (p->type_expr != nullptr && p->type_expr->kind == TYE_GENERIC_PARAM)
                ? p->type_expr->name
                : p->name;
        gen_env_add_pack(
            ctx->arena,
            &env,
            pack_ty_name,
            p->name,
            pack_tys,
            pack_names,
            pack_len
        );
        p = p->next;
    }

    if (p != nullptr || (a != nullptr && !tmpl->is_variadic))
    {
        emit_call_arity_err(tmpl, call_node);
    }

    while (a != nullptr)
    {
        Node *next_a = a->next;
        (void)analyze_expr(ctx, scope, a);
        TypeProcRtArgRef *ref = arena_push(ctx->arena, TypeProcRtArgRef);
        ref->next             = nullptr;
        ref->node             = a;
        rt_cur = rt_cur->next = ref;
        a                     = next_a;
    }

    // Verify all owner generic params were bound
    for (const GenericParam *ogp = tmpl->owner_gen_params; ogp != nullptr;
         ogp                     = ogp->next)
    {
        if (gen_env_lookup(&env, ogp->name) == nullptr)
        {
            char title_buf[128] = {};
            (void)snprintf(
                title_buf,
                sizeof(title_buf),
                "cannot infer generic parameter '$" STR_FMT "' for '" STR_FMT
                "." STR_FMT "'",
                STR_ARG(ogp->name),
                STR_ARG(tmpl->owner_name),
                STR_ARG(tmpl->name)
            );
            Diag d = {
                .stage       = DIAG_SEMA,
                .title       = title_buf,
                .primary     = call_node->span,
                .primary_msg = "specify generic arguments on the owner type",
            };
            diag_emit(&d);
        }
    }

    Proc *inst =
        finish_mono_type_proc(ctx, callee_mod, tmpl, &env, call_node->span);

    Node  new_args_head = {};
    Node *new_args_cur  = &new_args_head;
    for (TypeProcRtArgRef *r = rt_head.next; r != nullptr; r = r->next)
    {
        r->node->next = nullptr;
        new_args_cur = new_args_cur->next = r->node;
    }
    call_node->args = new_args_head.next;

    Param *cp_chk = inst->params;
    Node  *ra_chk = call_node->args;
    while (cp_chk != nullptr && ra_chk != nullptr)
    {
        check_init_type(
            ra_chk->span,
            cp_chk->span,
            "parameter declared here",
            cp_chk->ty,
            ra_chk,
            "argument type mismatch"
        );
        cp_chk = cp_chk->next;
        ra_chk = ra_chk->next;
    }

    return inst;
}

static Proc *instantiate_generic_type_proc_fn_ptr(
    SemaCtx   *ctx,
    TypeEntry *owner,
    Type      *inst_ty,
    Proc      *tmpl,
    Span       use_span
)
{
    if (inst_ty == nullptr)
    {
        Diag d = {
            .stage       = DIAG_SEMA,
            .primary     = use_span,
            .primary_msg = "cannot take function pointer of generic proc "
                           "without concrete type arguments",
            .help        = "specify generic arguments on the type, e.g. "
                           "'Option(i32).some'",
        };
        diag_emit(&d);
    }
    for (const Param *p = tmpl->params; p != nullptr; p = p->next)
    {
        if (p->is_type_param || p->is_const_param)
        {
            Diag d = {
                .stage       = DIAG_SEMA,
                .primary     = use_span,
                .primary_msg = "cannot take function pointer of a proc with "
                               "unbound proc-level generic parameters",
            };
            diag_emit(&d);
        }
    }

    ModInfo *callee_mod = find_mod_by_id(ctx, tmpl->owner_mod_id);
    if (callee_mod == nullptr)
    {
        callee_mod = ctx->cur_mod;
    }

    GenEnv env = { .parent = nullptr, .binds = nullptr };
    bind_owner_gen_env(ctx, owner, inst_ty, tmpl, &env, use_span);
    return finish_mono_type_proc(ctx, callee_mod, tmpl, &env, use_span);
}

static Type *eval_generic_const_call(
    SemaCtx     *ctx,
    Scope       *scope,
    GlobalEntry *ge,
    Node        *call_node
)
{
    if (ge == nullptr || ge->decl == nullptr || call_node == nullptr)
    {
        return &ty_error;
    }
    Node *decl = ge->decl;
    if (ctx->mono_depth >= MAX_MONO_DEPTH)
    {
        Diag d = {
            .stage         = DIAG_SEMA,
            .primary       = call_node->span,
            .primary_msg   = "maximum generic instantiation depth exceeded",
            .secondary     = decl->span,
            .secondary_msg = "generic const declared here",
        };
        diag_emit(&d);
    }
    const GenericParam *gp_head = decl->gen_params;

    usize param_count = 0;
    usize min_args    = 0;
    for (const GenericParam *gp = gp_head; gp != nullptr; gp = gp->next)
    {
        param_count++;
        if (gp->default_type == nullptr && gp->default_expr == nullptr)
        {
            min_args = param_count;
        }
    }
    usize arg_count = 0;
    for (const Node *a = call_node->args; a != nullptr; a = a->next)
    {
        arg_count++;
    }
    if (arg_count < min_args || arg_count > param_count)
    {
        char pri_buf[96] = {};
        (void)snprintf(
            pri_buf,
            sizeof(pri_buf),
            "expected %zu generic argument(s), found %zu",
            param_count,
            arg_count
        );
        Diag d = {
            .stage         = DIAG_SEMA,
            .primary       = call_node->span,
            .primary_msg   = pri_buf,
            .secondary     = decl->span,
            .secondary_msg = "generic const declared here",
        };
        diag_emit(&d);
    }

    GenEnv     new_env = { .parent = nullptr, .binds = nullptr };
    StrBuilder kb      = sb_init(ctx->arena);
    sb_append_fmt(
        &kb,
        "tnc_gc_m%u__" STR_FMT,
        ge->owner->mod->id,
        STR_ARG(decl->name)
    );

    const GenericParam *gp = gp_head;
    Node               *a  = call_node->args;
    for (; gp != nullptr; gp = gp->next)
    {
        sb_append_cstr(&kb, "__");
        if (!gp->is_const)
        {
            Type *arg_ty = nullptr;
            if (a != nullptr)
            {
                arg_ty = resolve_call_type_arg(ctx, a, gp->span);
                a      = a->next;
            }
            else
            {
                ModInfo *saved_mod = ctx->cur_mod;
                GenEnv  *saved_env = ctx->gen_env;
                ctx->cur_mod       = ge->owner;
                ctx->gen_env       = &new_env;
                arg_ty             = resolve_type_expr(
                    ctx,
                    gp->default_type,
                    "unknown default generic type argument",
                    true
                );
                ctx->cur_mod = saved_mod;
                ctx->gen_env = saved_env;
            }
            sb_append_str(&kb, ty_mangle(ctx->arena, arg_ty));
            gen_env_add(ctx->arena, &new_env, gp->name, false, arg_ty, 0);
        }
        else
        {
            ModInfo *saved_mod = ctx->cur_mod;
            GenEnv  *saved_env = ctx->gen_env;
            ctx->cur_mod       = ge->owner;
            ctx->gen_env       = &new_env;
            Type *cty          = resolve_type_expr(
                ctx,
                gp->type_expr,
                "unknown const generic parameter type",
                false
            );
            ctx->cur_mod = saved_mod;
            ctx->gen_env = saved_env;

            if (!ty_is_integer(cty))
            {
                Diag d = {
                    .stage       = DIAG_TYPE,
                    .primary     = gp->type_expr->span,
                    .primary_msg = "const generic parameter type must be an "
                                   "integer type",
                    .found       = ty_name(cty),
                };
                diag_emit(&d);
            }

            Node *cexpr   = nullptr;
            bool  use_def = (a == nullptr);
            if (!use_def)
            {
                cexpr = a;
                a     = a->next;
                (void)analyze_expr_expected(ctx, scope, cexpr, cty);
            }
            else
            {
                cexpr        = clone_node(ctx->arena, gp->default_expr);
                ctx->cur_mod = ge->owner;
                ctx->gen_env = &new_env;
                (void)analyze_expr_expected(ctx, &ge->owner->scope, cexpr, cty);
            }
            check_init_type(
                cexpr->span,
                gp->span,
                "const generic parameter declared here",
                cty,
                cexpr,
                "type mismatch in generic const argument"
            );
            Scope *eval_sc = use_def ? &ge->owner->scope : scope;
            i64    cval    = 0;
            if (!is_const_expr(eval_sc, cexpr) ||
                !eval_const_int(eval_sc, cexpr, &cval))
            {
                ctx->cur_mod = saved_mod;
                ctx->gen_env = saved_env;
                Diag d       = {
                          .stage       = DIAG_SEMA,
                          .primary     = cexpr->span,
                          .primary_msg = "generic const argument must be a "
                                         "compile-time integer constant",
                };
                diag_emit(&d);
            }
            if (use_def)
            {
                ctx->cur_mod = saved_mod;
                ctx->gen_env = saved_env;
            }
            if (cval < 0)
            {
                sb_append_fmt(
                    &kb,
                    "n%llu",
                    (unsigned long long)(0ULL - (u64)cval)
                );
            }
            else
            {
                sb_append_fmt(&kb, "%lld", (long long)cval);
            }
            gen_env_add(ctx->arena, &new_env, gp->name, true, cty, cval);
        }
    }

    Str const_key = sb_to_str(&kb, ctx->arena);
    if (active_gen_contains(ctx, const_key))
    {
        Diag d = {
            .stage         = DIAG_SEMA,
            .primary       = call_node->span,
            .primary_msg   = "cyclic generic const evaluation",
            .secondary     = decl->span,
            .secondary_msg = "generic const declared here",
        };
        diag_emit(&d);
    }
    if (ctx->active_gen_depth >= MAX_MONO_DEPTH)
    {
        Diag d = {
            .stage         = DIAG_SEMA,
            .primary       = call_node->span,
            .primary_msg   = "maximum generic instantiation depth exceeded",
            .secondary     = decl->span,
            .secondary_msg = "generic const declared here",
        };
        diag_emit(&d);
    }

    ctx->active_gen_keys[ctx->active_gen_depth++] = const_key;
    ctx->mono_depth++;

    ModInfo *saved_mod = ctx->cur_mod;
    GenEnv  *saved_env = ctx->gen_env;
    ctx->cur_mod       = ge->owner;
    ctx->gen_env       = &new_env;

    Type *decl_ty = nullptr;
    if (decl->type_expr != nullptr)
    {
        decl_ty = resolve_type_expr(
            ctx,
            decl->type_expr,
            "unknown generic const type",
            false
        );
    }

    LspIndex *saved_lsp = g_lsp_index;
    g_lsp_index         = nullptr;
    Node *init_cl       = clone_node(ctx->arena, decl->init);
    Type *init_ty =
        analyze_expr_expected(ctx, &ge->owner->scope, init_cl, decl_ty);
    g_lsp_index = saved_lsp;
    if (decl_ty != nullptr)
    {
        check_init_type(
            init_cl->span,
            decl->span,
            "generic const declared here",
            decl_ty,
            init_cl,
            "type mismatch in generic const"
        );
        init_ty = decl_ty;
    }

    if (init_ty->kind == TY_STR)
    {
        Str s = STR_EMPTY;
        if (!eval_const_str(ctx->arena, &ge->owner->scope, init_cl, &s))
        {
            ctx->cur_mod = saved_mod;
            ctx->gen_env = saved_env;
            ctx->mono_depth--;
            ctx->active_gen_depth--;
            Diag d = {
                .stage       = DIAG_SEMA,
                .primary     = decl->init->span,
                .primary_msg = "generic const did not fold to a compile-time "
                               "string",
            };
            diag_emit(&d);
        }
        ctx->cur_mod = saved_mod;
        ctx->gen_env = saved_env;
        ctx->mono_depth--;
        ctx->active_gen_depth--;
        call_node->kind = ND_STR;
        call_node->str  = s;
        call_node->ty   = &ty_str;
        return call_node->ty;
    }

    i64 val = 0;
    if (!is_const_expr(&ge->owner->scope, init_cl) ||
        !eval_const_int(&ge->owner->scope, init_cl, &val))
    {
        ctx->cur_mod = saved_mod;
        ctx->gen_env = saved_env;
        ctx->mono_depth--;
        ctx->active_gen_depth--;
        Diag d = {
            .stage       = DIAG_SEMA,
            .primary     = decl->init->span,
            .primary_msg = "generic const must evaluate to a compile-time "
                           "constant",
        };
        diag_emit(&d);
    }

    ctx->cur_mod = saved_mod;
    ctx->gen_env = saved_env;
    ctx->mono_depth--;
    ctx->active_gen_depth--;

    if (g_lsp_index != nullptr && call_node->lhs != nullptr)
    {
        Span       use_sp = call_node->lhs->kind == ND_FIELD
                                ? span_make(
                                call_node->lhs->name.ptr,
                                (u32)call_node->lhs->name.len
                            )
                                : call_node->lhs->span;
        Span       def_sp = span_make(decl->name.ptr, (u32)decl->name.len);
        StrBuilder hsb    = sb_init(g_lsp_index->arena);
        sb_append_str(
            &hsb,
            lsp_fmt_generic_const_hover(g_lsp_index->arena, decl)
        );
        if (init_ty->kind == TY_BOOL)
        {
            sb_append_cstr(&hsb, val != 0 ? " // => true" : " // => false");
        }
        else if (ty_is_unsigned(init_ty))
        {
            sb_append_fmt(&hsb, " // => %llu", (unsigned long long)(u64)val);
        }
        else
        {
            sb_append_fmt(&hsb, " // => %lld", (long long)val);
        }
        LspEntry *ce = lsp_mark_pkg(
            lsp_record_typed(
                LSP_SYM_GLOBAL,
                false,
                decl->vis != VIS_PRIVATE,
                decl->name,
                STR_EMPTY,
                ty_name(init_ty),
                use_sp,
                def_sp,
                sb_as_str(&hsb),
                decl->doc
            ),
            decl->vis
        );
        if (ce != nullptr)
        {
            ce->is_const = true;
        }
    }

    if (init_ty->kind == TY_BOOL)
    {
        call_node->kind     = ND_BOOL;
        call_node->bool_val = (val != 0);
        call_node->ty       = &ty_bool;
    }
    else if (ty_is_signed(init_ty) && val < 0)
    {
        Node *mag = arena_push(ctx->arena, Node);
        *mag      = (Node){
                 .kind = ND_NUM,
                 .span = call_node->span,
                 .val  = (i64)(0ULL - (u64)val),
                 .ty   = init_ty,
        };
        call_node->kind = ND_NEG;
        call_node->lhs  = mag;
        call_node->rhs  = nullptr;
        call_node->args = nullptr;
        call_node->ty   = init_ty;
    }
    else
    {
        call_node->kind = ND_NUM;
        call_node->val  = val;
        call_node->ty   = init_ty;
    }
    return call_node->ty;
}

static Type *try_resolve_type_operand(SemaCtx *ctx, Scope *scope, const Node *n)
{
    if (n == nullptr)
    {
        return nullptr;
    }
    if (n->kind == ND_GENERIC_VAL)
    {
        const GenBind *b = gen_env_lookup(ctx->gen_env, n->name);
        return (b != nullptr && !b->is_const) ? b->ty : nullptr;
    }
    if (n->kind == ND_TYPE_ARG)
    {
        return resolve_type_expr(ctx, n->type_expr, "unknown type", true);
    }
    if (n->kind == ND_IDENT && scope_lookup(scope, n->name) == nullptr)
    {
        Type *prim = ty_from_name(n->name);
        if (prim != nullptr)
        {
            return prim;
        }
        TypeEntry *te =
            (TypeEntry *)strmap_get_ptr(&ctx->cur_mod->types, n->name);
        if (te != nullptr && !type_entry_is_generic(te))
        {
            return resolve_type_entry(ctx, te, n->span);
        }
    }
    return nullptr;
}

static Type *analyze_expr_expected_impl(
    SemaCtx *ctx,
    Scope   *scope,
    Node    *node,
    Type    *expected
);

static Type *
analyze_expr_expected(SemaCtx *ctx, Scope *scope, Node *node, Type *expected)
{
    if (node == nullptr)
    {
        return &ty_error;
    }
    if (ctx->expr_depth >= MAX_SEMA_DEPTH)
    {
        Diag d = {
            .stage       = DIAG_SEMA,
            .primary     = node->span,
            .primary_msg = "expression nesting exceeds maximum depth",
        };
        diag_emit(&d);
    }
    ctx->expr_depth++;
    Type *res = analyze_expr_expected_impl(ctx, scope, node, expected);
    ctx->expr_depth--;
    return res;
}

static Type *analyze_expr_expected_impl(
    SemaCtx *ctx,
    Scope   *scope,
    Node    *node,
    Type    *expected
)
{
    if (node == nullptr)
    {
        return &ty_error;
    }

    switch (node->kind)
    {
        case ND_NUM:
            {
                if (expected != nullptr && ty_is_integer(expected) &&
                    int_lit_fits_in_type((u64)node->val, false, expected))
                {
                    node->ty = expected;
                    return node->ty;
                }
                node->ty = infer_literal_type(node);
                return node->ty;
            }
        case ND_FLOAT:
            {
                if (expected != nullptr && ty_is_float(expected))
                {
                    node->ty = expected;
                    return node->ty;
                }
                node->ty = infer_literal_type(node);
                return node->ty;
            }
        case ND_CHAR:
        case ND_STR:
        case ND_BOOL:
        case ND_NULL:
            {
                node->ty = infer_literal_type(node);
                return node->ty;
            }

        case ND_GENERIC_VAL:
            {
                const GenBind *b = gen_env_lookup(ctx->gen_env, node->name);
                if (b == nullptr)
                {
                    char title_buf[128] = {};
                    (void)snprintf(
                        title_buf,
                        sizeof(title_buf),
                        "unbound generic constant '$" STR_FMT "'",
                        STR_ARG(node->name)
                    );
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .title       = title_buf,
                        .primary     = node->span,
                        .primary_msg = "generic parameter not bound in this "
                                       "context",
                    };
                    diag_emit(&d);
                }
                if (!b->is_const)
                {
                    char title_buf[128] = {};
                    (void)snprintf(
                        title_buf,
                        sizeof(title_buf),
                        "type parameter '$" STR_FMT
                        "' cannot be used as a runtime value",
                        STR_ARG(node->name)
                    );
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .title       = title_buf,
                        .primary     = node->span,
                        .primary_msg = "expected a value, found type parameter",
                    };
                    diag_emit(&d);
                }
                node->val = b->const_val;
                node->ty  = b->ty;
                return node->ty;
            }

        case ND_STRUCT_LIT:
            {
                // Contextual zero-init `.{}` for `va_list`
                if (node->type_expr == nullptr && node->args == nullptr &&
                    expected != nullptr && expected->kind == TY_VA_LIST)
                {
                    node->ty = expected;
                    return node->ty;
                }

                // Arrays use `[]` rather than `.{}` for zero-initialization.
                if (node->type_expr == nullptr && node->args == nullptr &&
                    expected != nullptr && expected->kind == TY_ARRAY)
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->span,
                        .primary_msg = "use '[]' instead of '.{}' to "
                                       "zero-initialize an array",
                        .expected    = ty_name(expected),
                        .help        = "replace '.{}' with '[]'",
                    };
                    diag_emit(&d);
                }

                Type *st_ty = nullptr;
                if (node->type_expr != nullptr)
                {
                    st_ty = resolve_type_expr(
                        ctx,
                        node->type_expr,
                        "unknown struct type",
                        false
                    );
                }
                else if (expected != nullptr && (expected->kind == TY_STRUCT ||
                                                 expected->kind == TY_UNION))
                {
                    st_ty = expected;
                }
                else
                {
                    Diag d = {
                        .stage   = DIAG_TYPE,
                        .primary = node->span,
                        .primary_msg =
                            "cannot infer struct/union type for '.{ ... }'",
                        .expected = expected != nullptr
                                        ? ty_name(expected)
                                        : "a struct or union type",
                        .help     = "add a type annotation or use an "
                                    "explicit name 'MyStruct { ... }'",
                    };
                    diag_emit(&d);
                }

                if (st_ty->kind != TY_STRUCT && st_ty->kind != TY_UNION)
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "literal requires a struct or union "
                                       "type",
                        .found       = ty_name(st_ty),
                        .expected    = "a struct or union type",
                    };
                    diag_emit(&d);
                }

                check_not_opaque(st_ty, node->span, "in a struct literal");

                if (st_ty->kind == TY_UNION && node->args != nullptr &&
                    node->args->next != nullptr)
                {
                    Diag d = {
                        .stage         = DIAG_SEMA,
                        .primary       = node->args->next->span,
                        .primary_msg   = "union literal can initialize at most "
                                         "one field",
                        .secondary     = node->args->span,
                        .secondary_msg = "first union field initialized here",
                    };
                    diag_emit(&d);
                }

                // Track initialized fields to catch duplicates and missing
                // refs.
                typedef struct SeenField SeenField;

                struct SeenField
                {
                    SeenField *next;
                    Str        name;
                    Span       span;
                };

                SeenField *seen = nullptr;

                for (Node *fi = node->args; fi != nullptr; fi = fi->next)
                {
                    const StructField *sf = ty_find_field(st_ty, fi->name);
                    if (sf == nullptr)
                    {
                        char title_buf[96] = {};
                        (void)snprintf(
                            title_buf,
                            sizeof(title_buf),
                            "unknown field '" STR_FMT "' in struct '%s'",
                            STR_ARG(fi->name),
                            ty_name(st_ty)
                        );
                        Diag d = {
                            .stage       = DIAG_TYPE,
                            .title       = title_buf,
                            .primary     = fi->span,
                            .primary_msg = "no such field on struct",
                        };
                        diag_emit(&d);
                    }

                    check_field_visible(ctx, st_ty, sf, fi->span);

                    for (SeenField *s = seen; s != nullptr; s = s->next)
                    {
                        if (str_eq(s->name, fi->name))
                        {
                            Diag d = {
                                .stage         = DIAG_SEMA,
                                .primary       = fi->span,
                                .primary_msg   = "duplicate field initializer",
                                .secondary     = s->span,
                                .secondary_msg = "field first initialized here",
                            };
                            diag_emit(&d);
                        }
                    }

                    SeenField *entry = arena_push(ctx->arena, SeenField);
                    *entry           = (SeenField){
                                  .next = seen,
                                  .name = fi->name,
                                  .span = fi->span,
                    };
                    seen = entry;

                    analyze_expr_expected(ctx, scope, fi->lhs, sf->ty);
                    check_init_type(
                        fi->lhs->span,
                        fi->span,
                        "field initializer here",
                        sf->ty,
                        fi->lhs,
                        "struct field type mismatch"
                    );
                    fi->ty = sf->ty;
                    if (g_lsp_index != nullptr)
                    {
                        StrBuilder hsb = sb_init(g_lsp_index->arena);
                        sb_append_fmt(&hsb, "(field) %s.", ty_name(st_ty));
                        sb_append_str(&hsb, sf->name);
                        sb_append_fmt(&hsb, ": %s", ty_name(sf->ty));
                        LspEntry *fe = lsp_mark_pkg(
                            lsp_record_typed(
                                LSP_SYM_FIELD,
                                false,
                                sf->vis != VIS_PRIVATE,
                                sf->name,
                                str_from_cstr(ty_name(st_ty)),
                                ty_name(sf->ty),
                                span_make(fi->name.ptr, (u32)fi->name.len),
                                span_make(sf->name.ptr, (u32)sf->name.len),
                                sb_as_str(&hsb),
                                STR_EMPTY
                            ),
                            sf->vis
                        );
                        if (fe != nullptr)
                        {
                            fe->is_field_init = true;
                        }
                    }
                }

                // Reference fields cannot be zero-initialized.
                for (const StructField *sf = st_ty->fields; sf != nullptr;
                     sf                    = sf->next)
                {
                    bool needs_init = ty_has_ref(sf->ty);
                    if (!needs_init)
                    {
                        continue;
                    }

                    bool found = false;
                    for (SeenField *s = seen; s != nullptr; s = s->next)
                    {
                        if (str_eq(s->name, sf->name))
                        {
                            found = true;
                            break;
                        }
                    }
                    if (!found)
                    {
                        char msg_buf[128] = {};
                        (void)snprintf(
                            msg_buf,
                            sizeof(msg_buf),
                            "field '" STR_FMT "' contains a reference and "
                            "cannot be zero-initialized",
                            STR_ARG(sf->name)
                        );
                        Diag d = {
                            .stage       = DIAG_SEMA,
                            .primary     = node->span,
                            .primary_msg = msg_buf,
                            .note        = "references are always non-null in "
                                           "Tinoc",
                        };
                        diag_emit(&d);
                    }
                }

                node->ty = st_ty;
                return node->ty;
            }

        case ND_ENUM_LIT:
            {
                if (node->ty != nullptr && node->ty->kind == TY_ENUM)
                {
                    return node->ty;
                }

                if (expected == nullptr || expected->kind != TY_ENUM)
                {
                    char title_buf[96] = {};
                    (void)snprintf(
                        title_buf,
                        sizeof(title_buf),
                        "cannot infer enum type for '." STR_FMT "'",
                        STR_ARG(node->name)
                    );
                    char help_buf[128] = {};
                    (void)snprintf(
                        help_buf,
                        sizeof(help_buf),
                        "qualify explicitly as 'EnumName." STR_FMT "'",
                        STR_ARG(node->name)
                    );
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .title       = title_buf,
                        .primary     = node->span,
                        .primary_msg = "no expected enum type in this context",
                        .expected    = expected != nullptr ? ty_name(expected)
                                                           : "an enum type",
                        .help        = help_buf,
                    };
                    diag_emit(&d);
                }

                const EnumVariant *v = ty_find_variant(expected, node->name);
                if (v == nullptr)
                {
                    char title_buf[96] = {};
                    (void)snprintf(
                        title_buf,
                        sizeof(title_buf),
                        "unknown variant '" STR_FMT "' on enum '%s'",
                        STR_ARG(node->name),
                        ty_name(expected)
                    );
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .title       = title_buf,
                        .primary     = node->span,
                        .primary_msg = "no such variant on enum",
                    };
                    diag_emit(&d);
                }

                node->val = v->val;
                node->ty  = expected;
                if (g_lsp_index != nullptr)
                {
                    StrBuilder hsb = sb_init(g_lsp_index->arena);
                    sb_append_fmt(&hsb, "%s.", ty_name(expected));
                    sb_append_str(&hsb, v->name);
                    sb_append_fmt(&hsb, " = %lld", (long long)v->val);
                    (void)lsp_record_typed(
                        LSP_SYM_ENUM_VARIANT,
                        false,
                        false,
                        v->name,
                        str_from_cstr(ty_name(expected)),
                        ty_name(expected),
                        span_make(node->name.ptr, (u32)node->name.len),
                        span_make(v->name.ptr, (u32)v->name.len),
                        sb_as_str(&hsb),
                        STR_EMPTY
                    );
                }

                return node->ty;
            }

        case ND_ARRAY_LIT:
            {
                // 1. Empty `[]`: zero-init `[N]T` or empty slice `[]T` / `[]mut
                // T`
                if (node->args == nullptr)
                {
                    if (expected != nullptr && expected->kind == TY_ARRAY)
                    {
                        if (ty_has_ref(expected))
                        {
                            Diag d = {
                                .stage       = DIAG_SEMA,
                                .primary     = node->span,
                                .primary_msg = "cannot zero-initialize array "
                                               "containing references",
                                .note        = "references are always non-null "
                                               "in Tinoc",
                            };
                            diag_emit(&d);
                        }
                        node->ty = expected;
                        return node->ty;
                    }
                    if (expected != nullptr && expected->kind == TY_SLICE)
                    {
                        node->ty = expected;
                        return node->ty;
                    }
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "cannot infer array or slice type for "
                                       "'[]'",
                        .expected    = expected != nullptr
                                           ? ty_name(expected)
                                           : "an array '[N]T' or slice '[]T'",
                        .help        = "add an explicit type annotation (e.g. "
                                       "'let a: [4]i32 = [];')",
                    };
                    diag_emit(&d);
                }

                // 2. Repeat literal `[val; N]`
                if (node->rhs != nullptr)
                {
                    Type *cnt_ty =
                        analyze_expr_expected(ctx, scope, node->rhs, &ty_usize);
                    i64 cnt_val = 0;
                    if (!ty_is_integer(cnt_ty) ||
                        !is_const_expr(scope, node->rhs) ||
                        !eval_const_int(scope, node->rhs, &cnt_val))
                    {
                        Diag d = {
                            .stage       = DIAG_SEMA,
                            .primary     = node->rhs->span,
                            .primary_msg = "array repeat count must be a "
                                           "compile-time integer constant",
                        };
                        diag_emit(&d);
                    }
                    if (cnt_val <= 0)
                    {
                        Diag d = {
                            .stage       = DIAG_SEMA,
                            .primary     = node->rhs->span,
                            .primary_msg = "array repeat count must be greater "
                                           "than zero",
                        };
                        diag_emit(&d);
                    }

                    usize count         = (usize)cnt_val;
                    Type *elem_expected = nullptr;
                    if (expected != nullptr && expected->kind == TY_ARRAY)
                    {
                        if (count != expected->array_len)
                        {
                            char found_buf[48] = {};
                            char exp_buf[48]   = {};
                            (void)snprintf(
                                found_buf,
                                sizeof(found_buf),
                                "%zu elements",
                                count
                            );
                            (void)snprintf(
                                exp_buf,
                                sizeof(exp_buf),
                                "%zu elements",
                                expected->array_len
                            );
                            Diag d = {
                                .stage       = DIAG_TYPE,
                                .primary     = node->span,
                                .primary_msg = "array literal length mismatch",
                                .found       = found_buf,
                                .expected    = exp_buf,
                            };
                            diag_emit(&d);
                        }
                        elem_expected = expected->base;
                    }

                    Type *elem_ty = analyze_expr_expected(
                        ctx,
                        scope,
                        node->args,
                        elem_expected
                    );
                    if (elem_expected != nullptr)
                    {
                        check_init_type(
                            node->args->span,
                            node->span,
                            "array repeat literal here",
                            elem_expected,
                            node->args,
                            "array element type mismatch"
                        );
                        elem_ty = elem_expected;
                    }

                    if (elem_ty->kind == TY_VOID)
                    {
                        Diag d = {
                            .stage       = DIAG_TYPE,
                            .primary     = node->args->span,
                            .primary_msg = "'void' is not a valid array "
                                           "element type",
                        };
                        diag_emit(&d);
                    }
                    check_not_opaque(
                        elem_ty,
                        node->args->span,
                        "as an array element type"
                    );
                    usize elem_sz = ty_size(elem_ty);
                    if (elem_sz > 0 && count > USIZE_MAX_VAL / elem_sz)
                    {
                        Diag d = {
                            .stage       = DIAG_SEMA,
                            .primary     = node->span,
                            .primary_msg = "array byte size overflows platform "
                                           "address space",
                        };
                        diag_emit(&d);
                    }

                    node->val = cnt_val;
                    node->ty =
                        (expected != nullptr && expected->kind == TY_ARRAY)
                            ? expected
                            : intern_array_type(ctx, elem_ty, count);
                    return node->ty;
                }

                // 3. Explicit element list `[e0, e1, ...]`
                usize count = 0;
                for (const Node *el = node->args; el != nullptr; el = el->next)
                {
                    count++;
                }

                Type *elem_expected = nullptr;
                if (expected != nullptr && expected->kind == TY_ARRAY)
                {
                    if (count != expected->array_len)
                    {
                        char found_buf[48] = {};
                        char exp_buf[48]   = {};
                        (void)snprintf(
                            found_buf,
                            sizeof(found_buf),
                            "%zu elements",
                            count
                        );
                        (void)snprintf(
                            exp_buf,
                            sizeof(exp_buf),
                            "%zu elements",
                            expected->array_len
                        );
                        Diag d = {
                            .stage       = DIAG_TYPE,
                            .primary     = node->span,
                            .primary_msg = "array literal length mismatch",
                            .found       = found_buf,
                            .expected    = exp_buf,
                        };
                        diag_emit(&d);
                    }
                    elem_expected = expected->base;
                }

                Type *elem_ty  = elem_expected;
                Type *first_ty = nullptr;
                u32   elem_idx = 0;
                for (Node *el = node->args; el != nullptr; el = el->next)
                {
                    Type *et = analyze_expr_expected(ctx, scope, el, elem_ty);
                    if (first_ty == nullptr)
                    {
                        first_ty = et;
                    }
                    if (elem_ty == nullptr && !is_untyped_int_expr(el) &&
                        !is_untyped_float_expr(el))
                    {
                        elem_ty = et;
                    }
                    if (g_lsp_index != nullptr && count <= 64)
                    {
                        lsp_record_array_idx(el->span, elem_idx);
                    }
                    elem_idx++;
                }
                if (elem_ty == nullptr)
                {
                    elem_ty = first_ty;
                }
                for (Node *el = node->args; el != nullptr; el = el->next)
                {
                    check_init_type(
                        el->span,
                        node->span,
                        "array literal here",
                        elem_ty,
                        el,
                        "array element type mismatch"
                    );
                }

                if (elem_ty != nullptr && elem_ty->kind == TY_VOID)
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "'void' is not a valid array element "
                                       "type",
                    };
                    diag_emit(&d);
                }
                check_not_opaque(
                    elem_ty,
                    node->span,
                    "as an array element type"
                );
                usize elem_sz = ty_size(elem_ty);
                if (elem_sz > 0 && count > USIZE_MAX_VAL / elem_sz)
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->span,
                        .primary_msg = "array byte size overflows platform "
                                       "address space",
                    };
                    diag_emit(&d);
                }

                node->ty = (expected != nullptr && expected->kind == TY_ARRAY)
                               ? expected
                               : intern_array_type(ctx, elem_ty, count);
                return node->ty;
            }

        case ND_INDEX:
            {
                Type *obj_ty = analyze_expr(ctx, scope, node->lhs);
                if (expr_is_known_null(scope, node->lhs))
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->span,
                        .primary_msg = "cannot index into 'nullptr'",
                    };
                    diag_emit(&d);
                }
                Type *idx_exp = (is_untyped_int_expr(node->rhs) &&
                                 untyped_int_expr_fits(node->rhs, &ty_usize))
                                    ? &ty_usize
                                    : nullptr;
                Type *idx_ty =
                    analyze_expr_expected(ctx, scope, node->rhs, idx_exp);

                if (!ty_is_integer(idx_ty))
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->rhs->span,
                        .primary_msg = "index must be an integer",
                        .found       = ty_name(idx_ty),
                        .expected    = "integer type",
                    };
                    diag_emit(&d);
                }

                if (is_const_expr(scope, node->rhs))
                {
                    i64 idx_val = 0;
                    if (eval_const_int(scope, node->rhs, &idx_val))
                    {
                        if (ty_is_signed(idx_ty) && idx_val < 0)
                        {
                            Diag d = {
                                .stage       = DIAG_SEMA,
                                .primary     = node->rhs->span,
                                .primary_msg = "index cannot be negative",
                            };
                            diag_emit(&d);
                        }
                        if (obj_ty->kind == TY_ARRAY &&
                            (u64)idx_val >= (u64)obj_ty->array_len)
                        {
                            char msg_buf[128] = {};
                            (void)snprintf(
                                msg_buf,
                                sizeof(msg_buf),
                                "index %lld out of bounds for array of length "
                                "%zu",
                                (long long)idx_val,
                                obj_ty->array_len
                            );
                            Diag d = {
                                .stage       = DIAG_SEMA,
                                .primary     = node->rhs->span,
                                .primary_msg = msg_buf,
                            };
                            diag_emit(&d);
                        }
                    }
                }

                if (obj_ty->kind == TY_ARRAY || obj_ty->kind == TY_SLICE ||
                    obj_ty->kind == TY_MPTR)
                {
                    check_not_opaque(obj_ty->base, node->span, "for indexing");
                    node->ty = obj_ty->base;
                    return node->ty;
                }

                if (obj_ty->kind == TY_STR)
                {
                    node->ty = &ty_u8;
                    return node->ty;
                }

                if (obj_ty->kind == TY_CSTR)
                {
                    node->ty = &ty_char;
                    return node->ty;
                }

                Diag d = {
                    .stage       = DIAG_TYPE,
                    .primary     = node->span,
                    .primary_msg = "cannot index into this type",
                    .found       = ty_name(obj_ty),
                    .expected    = "[N]T, []T, []mut T, [*]T, str, or c_str",
                };

                diag_emit(&d);
            }

        case ND_SLICE:
            {
                Type *obj_ty = analyze_expr(ctx, scope, node->lhs);
                if (obj_ty->kind != TY_ARRAY && obj_ty->kind != TY_SLICE &&
                    obj_ty->kind != TY_MPTR && obj_ty->kind != TY_STR)
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "cannot slice this type",
                        .found       = ty_name(obj_ty),
                        .expected    = "[N]T, []T, []mut T, [*]T, [*]mut T, "
                                       "or str",
                    };
                    diag_emit(&d);
                }

                if (obj_ty->kind == TY_MPTR && node->rhs == nullptr)
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->span,
                        .primary_msg = "slicing a multi-pointer requires an "
                                       "explicit end bound",
                        .help        = "example: ptr[0..len]",
                    };
                    diag_emit(&d);
                }

                bool has_lo = false;
                i64  lo_val = 0;
                if (node->init != nullptr)
                {
                    Type *lo_exp =
                        (is_untyped_int_expr(node->init) &&
                         untyped_int_expr_fits(node->init, &ty_usize))
                            ? &ty_usize
                            : nullptr;
                    Type *lo_ty =
                        analyze_expr_expected(ctx, scope, node->init, lo_exp);
                    if (!ty_is_integer(lo_ty))
                    {
                        Diag d = {
                            .stage       = DIAG_TYPE,
                            .primary     = node->init->span,
                            .primary_msg = "slice start bound must be an "
                                           "integer",
                            .found       = ty_name(lo_ty),
                            .expected    = "integer type",
                        };
                        diag_emit(&d);
                    }
                    if (is_const_expr(scope, node->init) &&
                        eval_const_int(scope, node->init, &lo_val))
                    {
                        has_lo = true;
                        if (ty_is_signed(lo_ty) && lo_val < 0)
                        {
                            Diag d = {
                                .stage       = DIAG_SEMA,
                                .primary     = node->init->span,
                                .primary_msg = "slice start bound cannot be "
                                               "negative",
                            };
                            diag_emit(&d);
                        }
                        if (obj_ty->kind == TY_ARRAY &&
                            (u64)lo_val > (u64)obj_ty->array_len)
                        {
                            Diag d = {
                                .stage       = DIAG_SEMA,
                                .primary     = node->init->span,
                                .primary_msg = "slice start bound out of "
                                               "bounds for array",
                            };
                            diag_emit(&d);
                        }
                    }
                }

                bool has_hi = false;
                i64  hi_val = 0;
                if (node->rhs != nullptr)
                {
                    Type *hi_exp = (is_untyped_int_expr(node->rhs) &&
                                    untyped_int_expr_fits(node->rhs, &ty_usize))
                                       ? &ty_usize
                                       : nullptr;
                    Type *hi_ty =
                        analyze_expr_expected(ctx, scope, node->rhs, hi_exp);
                    if (!ty_is_integer(hi_ty))
                    {
                        Diag d = {
                            .stage       = DIAG_TYPE,
                            .primary     = node->rhs->span,
                            .primary_msg = "slice end bound must be an integer",
                            .found       = ty_name(hi_ty),
                            .expected    = "integer type",
                        };
                        diag_emit(&d);
                    }
                    if (is_const_expr(scope, node->rhs) &&
                        eval_const_int(scope, node->rhs, &hi_val))
                    {
                        has_hi = true;
                        if (ty_is_signed(hi_ty) && hi_val < 0)
                        {
                            Diag d = {
                                .stage       = DIAG_SEMA,
                                .primary     = node->rhs->span,
                                .primary_msg = "slice end bound cannot be "
                                               "negative",
                            };
                            diag_emit(&d);
                        }
                        if (obj_ty->kind == TY_ARRAY &&
                            (u64)hi_val > (u64)obj_ty->array_len)
                        {
                            Diag d = {
                                .stage       = DIAG_SEMA,
                                .primary     = node->rhs->span,
                                .primary_msg = "slice end bound out of bounds "
                                               "for array",
                            };
                            diag_emit(&d);
                        }
                    }
                }

                if (has_lo && has_hi && (u64)lo_val > (u64)hi_val)
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->span,
                        .primary_msg = "slice start bound cannot exceed end "
                                       "bound",
                    };
                    diag_emit(&d);
                }

                if (obj_ty->kind == TY_STR)
                {
                    node->ty = &ty_str;
                    return node->ty;
                }

                bool can_mut = false;
                if (obj_ty->kind == TY_SLICE || obj_ty->kind == TY_MPTR)
                {
                    can_mut = obj_ty->is_mut;
                }
                else
                {
                    Span        dsp  = node->lhs->span;
                    const char *dmsg = nullptr;
                    bool        lv   = check_lvalue_mut(
                        scope,
                        node->lhs,
                        &can_mut,
                        &dsp,
                        &dmsg
                    );
                    if (!lv)
                    {
                        Diag d = {
                            .stage       = DIAG_SEMA,
                            .primary     = node->lhs->span,
                            .primary_msg = "cannot slice a temporary array "
                                           "value",
                            .help        = "bind the array to a variable "
                                           "before slicing",
                        };
                        diag_emit(&d);
                    }
                }

                bool want_mut = false;
                if (expected != nullptr && expected->kind == TY_SLICE)
                {
                    want_mut = expected->is_mut;
                }

                if (want_mut && !can_mut)
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->span,
                        .primary_msg = "cannot take mutable slice '[]mut' from "
                                       "immutable array or slice",
                        .help        = "declare the array with 'mut' or use "
                                       "an immutable '[]' slice",
                    };
                    diag_emit(&d);
                }

                node->ty = intern_slice_type(ctx, obj_ty->base, want_mut);
                if (obj_ty->kind == TY_SLICE && obj_ty->is_mut && !want_mut)
                {
                    obj_ty->ro_pair = node->ty;
                }
                return node->ty;
            }

        case ND_IDENT:
            {
                Symbol *sym = scope_lookup(scope, node->name);
                if (sym != nullptr && sym->global_entry != nullptr)
                {
                    check_not_glob_ambiguous(
                        ctx->cur_mod,
                        node->name,
                        GLOB_NS_GLOBAL,
                        node->span
                    );
                }
                if (sym == nullptr)
                {
                    if (gen_env_lookup_pack_param(ctx->gen_env, node->name) !=
                        nullptr)
                    {
                        Diag d = {
                            .stage       = DIAG_SEMA,
                            .primary     = node->span,
                            .primary_msg = "cannot use variadic pack parameter "
                                           "as a runtime value",
                            .help        = "use 'when for', '.len', or '...' "
                                           "spread in a call",
                        };
                        diag_emit(&d);
                    }
                    Proc *fn = (Proc *)
                        strmap_get_ptr(&ctx->cur_mod->procs, node->name);
                    if (fn != nullptr)
                    {
                        if (fn->is_generic)
                        {
                            char title_buf[128] = {};
                            (void)snprintf(
                                title_buf,
                                sizeof(title_buf),
                                "cannot use generic procedure '" STR_FMT
                                "' as a function value",
                                STR_ARG(fn->name)
                            );
                            Diag d = {
                                .stage         = DIAG_SEMA,
                                .title         = title_buf,
                                .primary       = node->span,
                                .primary_msg   = "generic procedures cannot be "
                                                 "used as first-class function "
                                                 "values",
                                .secondary     = fn->span,
                                .secondary_msg = "generic procedure declared "
                                                 "here",
                            };
                            diag_emit(&d);
                        }
                        TypeList  phead = {};
                        TypeList *pcur  = &phead;
                        for (const Param *p = fn->params; p != nullptr;
                             p              = p->next)
                        {
                            TypeList *tl = arena_push(ctx->arena, TypeList);
                            tl->ty       = p->ty;
                            pcur = pcur->next = tl;
                        }
                        node->c_name = fn->c_name;
                        node->ty     = intern_fn_type(
                            ctx,
                            phead.next,
                            fn->ret_ty,
                            fn->is_variadic
                        );
                        if (g_lsp_index != nullptr)
                        {
                            lsp_record(
                                LSP_SYM_PROC,
                                false,
                                fn->name,
                                node->span,
                                span_make(fn->name.ptr, (u32)fn->name.len),
                                lsp_fmt_proc_hover(g_lsp_index->arena, fn)
                            );
                        }
                        return node->ty;
                    }
                    emit_undeclared_ident_err(
                        ctx,
                        scope,
                        node->name,
                        node->span,
                        false
                    );
                }

                if (sym->global_entry != nullptr &&
                    sym->global_entry->decl != nullptr &&
                    sym->global_entry->decl->gen_params != nullptr)
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->span,
                        .primary_msg = "generic const must be called with "
                                       "type arguments",
                    };
                    diag_emit(&d);
                }

                if (sym->global_entry != nullptr &&
                    sym->global_entry->state != RES_RESOLVED)
                {
                    resolve_global(ctx, sym->global_entry, node->span);
                }

                node->c_name = sym->c_name;
                if (sym->c_name.len > 0)
                {
                    node->is_mut   = sym->is_mut;
                    node->is_const = sym->is_const;
                    node->bool_val = sym->has_const_val || sym->has_const_str;
                    node->val      = sym->const_val;
                    node->str      = sym->const_str;
                }
                node->ty = sym->ty;
                if (g_lsp_index != nullptr)
                {
                    LspSymKind sk =
                        sym->is_param
                            ? LSP_SYM_PARAM
                            : (sym->global_entry != nullptr ? LSP_SYM_GLOBAL
                                                            : LSP_SYM_VAR);
                    LspEntry *ie = lsp_record_typed(
                        sk,
                        false,
                        false,
                        sym->name,
                        STR_EMPTY,
                        ty_name(sym->ty),
                        node->span,
                        span_make(sym->name.ptr, (u32)sym->name.len),
                        lsp_fmt_sym_hover(g_lsp_index->arena, sym),
                        STR_EMPTY
                    );
                    if (ie != nullptr)
                    {
                        ie->is_mut   = sym->is_mut;
                        ie->is_const = sym->is_const;
                    }
                }

                return node->ty;
            }

        case ND_FIELD:
            {
                if (node->lhs == nullptr)
                {
                    return &ty_error;
                }
                // 0. Variadic generic pack `.len`
                if (node->lhs != nullptr && node->lhs->kind == ND_IDENT &&
                    scope_lookup(scope, node->lhs->name) == nullptr)
                {
                    const GenBind *pb = gen_env_lookup_pack_param(
                        ctx->gen_env,
                        node->lhs->name
                    );
                    if (pb != nullptr)
                    {
                        if (str_eq_cstr(node->name, "len"))
                        {
                            Node *num = arena_push(ctx->arena, Node);
                            *num      = (Node){
                                     .kind = ND_NUM,
                                     .span = node->span,
                                     .val  = (i64)pb->pack_len,
                                     .ty   = &ty_usize,
                            };
                            node->kind      = ND_BUILTIN;
                            node->builtin   = BLT_CAST;
                            node->target_ty = &ty_usize;
                            node->args      = num;
                            node->lhs       = nullptr;
                            node->ty        = &ty_usize;
                            return node->ty;
                        }
                        Diag d = {
                            .stage   = DIAG_SEMA,
                            .primary = node->span,
                            .primary_msg =
                                "variadic pack only supports '.len', "
                                "'when for', or '...' spread",
                        };
                        diag_emit(&d);
                    }
                }

                // 1. Qualified enum variant: `ns.EnumName.Variant` or
                // `std.io.IoErr.Eof`
                if (node->lhs->kind == ND_FIELD)
                {
                    ModInfo *ns =
                        resolve_namespace_expr(ctx, scope, node->lhs->lhs);
                    if (ns != nullptr)
                    {
                        ExportEntry *exp = lookup_mod_export(
                            ctx,
                            ns,
                            node->lhs->name,
                            node->lhs->span
                        );
                        if (exp->kind == EXP_TYPE)
                        {
                            Type *et = resolve_type_entry(
                                ctx,
                                exp->type_entry,
                                node->lhs->span
                            );
                            if (et->kind == TY_ENUM)
                            {
                                const EnumVariant *v =
                                    ty_find_variant(et, node->name);
                                if (v == nullptr)
                                {
                                    TypeEntry *nom_e =
                                        find_owner_entry_for_type(ctx, et);
                                    Proc *meth = nom_e != nullptr
                                                     ? (Proc *)strmap_get_ptr(
                                                           &nom_e->type_procs,
                                                           node->name
                                                       )
                                                     : nullptr;
                                    if (meth != nullptr)
                                    {
                                        check_type_proc_visible(
                                            ctx,
                                            nom_e,
                                            meth,
                                            node->span
                                        );
                                        Proc *conc =
                                            meth->is_generic
                                                ? instantiate_generic_type_proc_fn_ptr(
                                                      ctx,
                                                      nom_e,
                                                      et,
                                                      meth,
                                                      node->span
                                                  )
                                                : meth;
                                        lsp_record_type_proc_use(
                                            nom_e,
                                            meth,
                                            conc,
                                            span_make(
                                                node->name.ptr,
                                                (u32)node->name.len
                                            )
                                        );
                                        node->kind   = ND_IDENT;
                                        node->name   = conc->name;
                                        node->c_name = conc->c_name;
                                        node->ty = proc_to_fn_type(ctx, conc);
                                        return node->ty;
                                    }
                                    char title_buf[96] = {};
                                    (void)snprintf(
                                        title_buf,
                                        sizeof(title_buf),
                                        "unknown variant '" STR_FMT
                                        "' on enum '%s'",
                                        STR_ARG(node->name),
                                        ty_name(et)
                                    );
                                    Diag d = {
                                        .stage   = DIAG_TYPE,
                                        .title   = title_buf,
                                        .primary = node->span,
                                        .primary_msg =
                                            "no such variant on enum",
                                    };
                                    diag_emit(&d);
                                }
                                if (g_lsp_index != nullptr)
                                {
                                    Span edef = span_make(
                                        exp->type_entry->name.ptr,
                                        (u32)exp->type_entry->name.len
                                    );
                                    (void)lsp_mark_pkg(
                                        lsp_record_typed(
                                            LSP_SYM_ENUM,
                                            false,
                                            exp->vis != VIS_PRIVATE,
                                            exp->type_entry->name,
                                            STR_EMPTY,
                                            ty_name(et),
                                            span_make(
                                                node->lhs->name.ptr,
                                                (u32)node->lhs->name.len
                                            ),
                                            edef,
                                            lsp_fmt_type_hover(
                                                g_lsp_index->arena,
                                                et,
                                                exp->type_entry
                                            ),
                                            STR_EMPTY
                                        ),
                                        exp->vis
                                    );
                                    StrBuilder hsb =
                                        sb_init(g_lsp_index->arena);
                                    sb_append_fmt(&hsb, "%s.", ty_name(et));
                                    sb_append_str(&hsb, v->name);
                                    sb_append_fmt(
                                        &hsb,
                                        " = %lld",
                                        (long long)v->val
                                    );
                                    (void)lsp_mark_pkg(
                                        lsp_record_typed(
                                            LSP_SYM_ENUM_VARIANT,
                                            false,
                                            exp->vis != VIS_PRIVATE,
                                            v->name,
                                            exp->type_entry->name,
                                            ty_name(et),
                                            span_make(
                                                node->name.ptr,
                                                (u32)node->name.len
                                            ),
                                            span_make(
                                                v->name.ptr,
                                                (u32)v->name.len
                                            ),
                                            sb_as_str(&hsb),
                                            STR_EMPTY
                                        ),
                                        exp->vis
                                    );
                                }
                                node->kind = ND_ENUM_LIT;
                                node->val  = v->val;
                                node->ty   = et;
                                return node->ty;
                            }
                        }
                    }
                }

                // 2a. Qualified global (`ns.GLOBAL`, `std.io.STDOUT`)
                {
                    ModInfo *ns = resolve_namespace_expr(ctx, scope, node->lhs);
                    if (ns != nullptr)
                    {
                        ExportEntry *exp =
                            lookup_mod_export(ctx, ns, node->name, node->span);
                        if (exp->kind == EXP_GLOBAL)
                        {
                            GlobalEntry *ge = exp->global;
                            if (ge->decl != nullptr &&
                                ge->decl->gen_params != nullptr)
                            {
                                Diag d = {
                                    .stage   = DIAG_SEMA,
                                    .primary = node->span,
                                    .primary_msg =
                                        "generic const must be called with "
                                        "type arguments",
                                };
                                diag_emit(&d);
                            }
                            if (ge->state != RES_RESOLVED)
                            {
                                resolve_global(ctx, ge, node->span);
                            }
                            Span use_sp =
                                span_make(node->name.ptr, (u32)node->name.len);
                            node->kind     = ND_IDENT;
                            node->name     = ge->sym->name;
                            node->c_name   = ge->sym->c_name;
                            node->is_mut   = ge->sym->is_mut;
                            node->is_const = ge->sym->is_const;
                            node->bool_val = ge->sym->has_const_val ||
                                             ge->sym->has_const_str;
                            node->val = ge->sym->const_val;
                            node->str = ge->sym->const_str;
                            node->ty  = ge->sym->ty;

                            if (g_lsp_index != nullptr)
                            {
                                lsp_mark_pkg(
                                    lsp_record_typed(
                                        LSP_SYM_GLOBAL,
                                        false,
                                        ge->decl->vis != VIS_PRIVATE,
                                        ge->sym->name,
                                        STR_EMPTY,
                                        ty_name(ge->sym->ty),
                                        use_sp,
                                        span_make(
                                            ge->sym->name.ptr,
                                            (u32)ge->sym->name.len
                                        ),
                                        lsp_fmt_sym_hover(
                                            g_lsp_index->arena,
                                            ge->sym
                                        ),
                                        ge->decl->doc
                                    ),
                                    ge->decl->vis
                                );
                            }
                            return node->ty;
                        }

                        char        help_buf[96] = {};
                        const char *help         = nullptr;
                        if (exp->kind == EXP_PROC)
                        {
                            (void)snprintf(
                                help_buf,
                                sizeof(help_buf),
                                "did you mean to call '" STR_FMT "." STR_FMT
                                "()'?",
                                STR_ARG(node->lhs->name),
                                STR_ARG(node->name)
                            );
                            help = help_buf;
                        }
                        Diag d = {
                            .stage       = DIAG_SEMA,
                            .primary     = node->span,
                            .primary_msg = "expected a value in module "
                                           "namespace",
                            .help        = help,
                        };
                        diag_emit(&d);
                    }
                }

                // 2b. `extern import` C symbol (`c.errno`) or local
                // `Enum.Variant`
                if (node->lhs->kind == ND_IDENT &&
                    scope_lookup(scope, node->lhs->name) == nullptr)
                {
                    if (strmap_get_ptr(
                            &ctx->cur_mod->c_namespaces,
                            node->lhs->name
                        ) != nullptr)
                    {
                        node->kind   = ND_IDENT;
                        node->c_name = node->name;
                        node->ty = expected != nullptr ? expected : &ty_c_raw;
                        return node->ty;
                    }

                    TypeEntry *te = (TypeEntry *)
                        strmap_get_ptr(&ctx->cur_mod->types, node->lhs->name);
                    if (te != nullptr)
                    {
                        Type *et = resolve_type_entry(ctx, te, node->lhs->span);
                        if (et->kind == TY_ENUM)
                        {
                            const EnumVariant *v =
                                ty_find_variant(et, node->name);
                            if (v == nullptr)
                            {
                                TypeEntry *nom_e =
                                    find_owner_entry_for_type(ctx, et);
                                Proc *meth = nom_e != nullptr
                                                 ? (Proc *)strmap_get_ptr(
                                                       &nom_e->type_procs,
                                                       node->name
                                                   )
                                                 : nullptr;
                                if (meth != nullptr)
                                {
                                    check_type_proc_visible(
                                        ctx,
                                        nom_e,
                                        meth,
                                        node->span
                                    );
                                    Proc *conc =
                                        meth->is_generic
                                            ? instantiate_generic_type_proc_fn_ptr(
                                                  ctx,
                                                  nom_e,
                                                  et,
                                                  meth,
                                                  node->span
                                              )
                                            : meth;
                                    lsp_record_type_proc_use(
                                        nom_e,
                                        meth,
                                        conc,
                                        span_make(
                                            node->name.ptr,
                                            (u32)node->name.len
                                        )
                                    );
                                    node->kind   = ND_IDENT;
                                    node->name   = conc->name;
                                    node->c_name = conc->c_name;
                                    node->ty     = proc_to_fn_type(ctx, conc);
                                    return node->ty;
                                }
                                char title_buf[96] = {};
                                (void)snprintf(
                                    title_buf,
                                    sizeof(title_buf),
                                    "unknown variant '" STR_FMT
                                    "' on enum '%s'",
                                    STR_ARG(node->name),
                                    ty_name(et)
                                );
                                Diag d = {
                                    .stage       = DIAG_TYPE,
                                    .title       = title_buf,
                                    .primary     = node->span,
                                    .primary_msg = "no such variant on enum",
                                };
                                diag_emit(&d);
                            }
                            if (g_lsp_index != nullptr)
                            {
                                Span edef =
                                    span_make(te->name.ptr, (u32)te->name.len);
                                (void)lsp_mark_pkg(
                                    lsp_record_typed(
                                        LSP_SYM_ENUM,
                                        false,
                                        te->vis != VIS_PRIVATE,
                                        te->name,
                                        STR_EMPTY,
                                        ty_name(et),
                                        node->lhs->span,
                                        edef,
                                        lsp_fmt_type_hover(
                                            g_lsp_index->arena,
                                            et,
                                            te
                                        ),
                                        STR_EMPTY
                                    ),
                                    te->vis
                                );
                                StrBuilder hsb = sb_init(g_lsp_index->arena);
                                sb_append_fmt(&hsb, "%s.", ty_name(et));
                                sb_append_str(&hsb, v->name);
                                sb_append_fmt(
                                    &hsb,
                                    " = %lld",
                                    (long long)v->val
                                );
                                (void)lsp_mark_pkg(
                                    lsp_record_typed(
                                        LSP_SYM_ENUM_VARIANT,
                                        false,
                                        te->vis != VIS_PRIVATE,
                                        v->name,
                                        te->name,
                                        ty_name(et),
                                        span_make(
                                            node->name.ptr,
                                            (u32)node->name.len
                                        ),
                                        span_make(
                                            v->name.ptr,
                                            (u32)v->name.len
                                        ),
                                        sb_as_str(&hsb),
                                        STR_EMPTY
                                    ),
                                    te->vis
                                );
                            }
                            node->kind = ND_ENUM_LIT;
                            node->val  = v->val;
                            node->ty   = et;
                            return node->ty;
                        }
                    }
                }

                // 2c. First-class function pointer value from
                // associated/receiver proc: `Vec2.scale`, `mod.Vec2.new`,
                // `FixedStack(i32, 8).push`
                {
                    TypeEntry *owner_e = nullptr;
                    Type      *inst_ty = nullptr;
                    if (resolve_type_target_expr(
                            ctx,
                            scope,
                            node->lhs,
                            &owner_e,
                            &inst_ty
                        ))
                    {
                        if (inst_ty != nullptr && inst_ty->kind == TY_ENUM)
                        {
                            const EnumVariant *ev =
                                ty_find_variant(inst_ty, node->name);
                            if (ev != nullptr)
                            {
                                node->kind = ND_ENUM_LIT;
                                node->val  = ev->val;
                                node->ty   = inst_ty;
                                return node->ty;
                            }
                        }
                        Proc *meth = (Proc *)
                            strmap_get_ptr(&owner_e->type_procs, node->name);
                        if (meth != nullptr)
                        {
                            check_type_proc_visible(
                                ctx,
                                owner_e,
                                meth,
                                node->span
                            );
                            Proc *conc =
                                meth->is_generic
                                    ? instantiate_generic_type_proc_fn_ptr(
                                          ctx,
                                          owner_e,
                                          inst_ty,
                                          meth,
                                          node->span
                                      )
                                    : meth;
                            lsp_record_type_proc_use(
                                owner_e,
                                meth,
                                conc,
                                span_make(node->name.ptr, (u32)node->name.len)
                            );
                            node->kind   = ND_IDENT;
                            node->name   = conc->name;
                            node->c_name = conc->c_name;
                            node->ty     = proc_to_fn_type(ctx, conc);
                            return node->ty;
                        }
                        char title_buf[160] = {};
                        (void)snprintf(
                            title_buf,
                            sizeof(title_buf),
                            "no associated or receiver proc '" STR_FMT
                            "' on type '" STR_FMT "'",
                            STR_ARG(node->name),
                            STR_ARG(owner_e->name)
                        );
                        Diag d = {
                            .stage       = DIAG_SEMA,
                            .title       = title_buf,
                            .primary     = node->span,
                            .primary_msg = "proc not found on type",
                        };
                        diag_emit(&d);
                    }
                }

                Type *obj_ty = analyze_expr(ctx, scope, node->lhs);

                if (obj_ty->kind == TY_STR)
                {
                    if (str_eq_cstr(node->name, "len"))
                    {
                        node->ty = &ty_usize;
                        if (g_lsp_index != nullptr)
                        {
                            (void)lsp_record_typed(
                                LSP_SYM_FIELD,
                                false,
                                true,
                                STR_LIT("len"),
                                STR_LIT("str"),
                                "usize",
                                span_make(node->name.ptr, (u32)node->name.len),
                                (Span){},
                                STR_LIT("(field) str.len: usize"),
                                STR_EMPTY
                            );
                        }
                        return node->ty;
                    }
                    if (str_eq_cstr(node->name, "ptr"))
                    {
                        node->ty = ty_make_mptr(ctx->arena, &ty_u8, false);
                        if (g_lsp_index != nullptr)
                        {
                            (void)lsp_record_typed(
                                LSP_SYM_FIELD,
                                false,
                                true,
                                STR_LIT("ptr"),
                                STR_LIT("str"),
                                ty_name(node->ty),
                                span_make(node->name.ptr, (u32)node->name.len),
                                (Span){},
                                STR_LIT("(field) str.ptr: [*]u8"),
                                STR_EMPTY
                            );
                        }
                        return node->ty;
                    }

                    char title_buf[96] = {};
                    (void)snprintf(
                        title_buf,
                        sizeof(title_buf),
                        "unknown field '" STR_FMT "' on 'str'",
                        STR_ARG(node->name)
                    );
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .title       = title_buf,
                        .primary     = node->span,
                        .primary_msg = "no such field on 'str'",
                        .expected    = "'len' or 'ptr'",
                        .help        = "'str' has fields 'len' (usize) and "
                                       "'ptr' ([*]u8)",
                    };
                    diag_emit(&d);
                }

                if (obj_ty->kind == TY_ARRAY || obj_ty->kind == TY_SLICE)
                {
                    if (str_eq_cstr(node->name, "len"))
                    {
                        node->ty = &ty_usize;
                        if (g_lsp_index != nullptr)
                        {
                            StrBuilder hsb = sb_init(g_lsp_index->arena);
                            sb_append_fmt(
                                &hsb,
                                "(field) %s.len: usize",
                                ty_name(obj_ty)
                            );
                            (void)lsp_record_typed(
                                LSP_SYM_FIELD,
                                false,
                                true,
                                STR_LIT("len"),
                                str_from_cstr(ty_name(obj_ty)),
                                "usize",
                                span_make(node->name.ptr, (u32)node->name.len),
                                (Span){},
                                sb_as_str(&hsb),
                                STR_EMPTY
                            );
                        }
                        return node->ty;
                    }
                    if (str_eq_cstr(node->name, "ptr"))
                    {
                        bool ptr_mut = false;
                        if (obj_ty->kind == TY_SLICE)
                        {
                            ptr_mut = obj_ty->is_mut;
                        }
                        else
                        {
                            Span        dsp  = node->lhs->span;
                            const char *dmsg = nullptr;
                            bool        lv   = check_lvalue_mut(
                                scope,
                                node->lhs,
                                &ptr_mut,
                                &dsp,
                                &dmsg
                            );
                            if (!lv)
                            {
                                Diag d = {
                                    .stage       = DIAG_SEMA,
                                    .primary     = node->lhs->span,
                                    .primary_msg = "cannot take '.ptr' of a "
                                                   "temporary array value",
                                    .help        = "bind the array to a "
                                                   "variable first",
                                };
                                diag_emit(&d);
                            }
                        }

                        node->ty =
                            ty_make_ptr(ctx->arena, obj_ty->base, ptr_mut);
                        if (g_lsp_index != nullptr)
                        {
                            StrBuilder hsb = sb_init(g_lsp_index->arena);
                            sb_append_fmt(
                                &hsb,
                                "(field) %s.ptr: %s",
                                ty_name(obj_ty),
                                ty_name(node->ty)
                            );
                            (void)lsp_record_typed(
                                LSP_SYM_FIELD,
                                false,
                                true,
                                STR_LIT("ptr"),
                                str_from_cstr(ty_name(obj_ty)),
                                ty_name(node->ty),
                                span_make(node->name.ptr, (u32)node->name.len),
                                (Span){},
                                sb_as_str(&hsb),
                                STR_EMPTY
                            );
                        }
                        return node->ty;
                    }

                    char title_buf[96] = {};
                    (void)snprintf(
                        title_buf,
                        sizeof(title_buf),
                        "unknown field '" STR_FMT "' on '%s'",
                        STR_ARG(node->name),
                        ty_name(obj_ty)
                    );
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .title       = title_buf,
                        .primary     = node->span,
                        .primary_msg = "no such field",
                        .expected    = "'len' or 'ptr'",
                    };
                    diag_emit(&d);
                }

                if (obj_ty->kind == TY_STRUCT || obj_ty->kind == TY_UNION)
                {
                    check_not_opaque(
                        obj_ty,
                        node->lhs->span,
                        "for field access"
                    );
                    const StructField *sf = ty_find_field(obj_ty, node->name);
                    if (sf == nullptr)
                    {
                        char title_buf[96] = {};
                        (void)snprintf(
                            title_buf,
                            sizeof(title_buf),
                            "unknown field '" STR_FMT "' on struct '%s'",
                            STR_ARG(node->name),
                            ty_name(obj_ty)
                        );
                        Diag d = {
                            .stage       = DIAG_TYPE,
                            .title       = title_buf,
                            .primary     = node->span,
                            .primary_msg = "no such field on struct",
                        };
                        diag_emit(&d);
                    }
                    check_field_visible(ctx, obj_ty, sf, node->span);
                    node->ty = sf->ty;
                    if (g_lsp_index != nullptr)
                    {
                        StrBuilder hsb = sb_init(g_lsp_index->arena);
                        sb_append_fmt(&hsb, "(field) %s.", ty_name(obj_ty));
                        sb_append_str(&hsb, sf->name);
                        sb_append_fmt(&hsb, ": %s", ty_name(sf->ty));
                        (void)lsp_mark_pkg(
                            lsp_record_typed(
                                LSP_SYM_FIELD,
                                false,
                                sf->vis != VIS_PRIVATE,
                                sf->name,
                                str_from_cstr(ty_name(obj_ty)),
                                ty_name(sf->ty),
                                span_make(node->name.ptr, (u32)node->name.len),
                                span_make(sf->name.ptr, (u32)sf->name.len),
                                sb_as_str(&hsb),
                                STR_EMPTY
                            ),
                            sf->vis
                        );
                    }

                    return node->ty;
                }

                if (obj_ty->kind == TY_REF)
                {
                    Diag d = {
                        .stage   = DIAG_TYPE,
                        .primary = node->span,
                        .primary_msg =
                            "cannot access field directly on a reference",
                        .found = ty_name(obj_ty),
                        .help  = "dereference explicitly with '.&' before "
                                 "accessing fields",
                    };
                    diag_emit(&d);
                }
                if (ty_is_any_ptr(obj_ty))
                {
                    Diag d = {
                        .stage   = DIAG_TYPE,
                        .primary = node->span,
                        .primary_msg =
                            "cannot access field directly on a raw pointer",
                        .found = ty_name(obj_ty),
                        .help  = "dereference explicitly with '.*' after "
                                 "checking for nullptr",
                    };
                    diag_emit(&d);
                }
                Diag d = {
                    .stage       = DIAG_TYPE,
                    .primary     = node->span,
                    .primary_msg = "field access is not supported on this type",
                    .found       = ty_name(obj_ty),
                };
                diag_emit(&d);
            }

        case ND_PACK_SPREAD:
            {
                Diag d = {
                    .stage       = DIAG_SEMA,
                    .primary     = node->span,
                    .primary_msg = "'...' pack spread can only be used inside "
                                   "a procedure call argument list",
                };
                diag_emit(&d);
                return &ty_error;
            }

        case ND_CALL:
            {
                if (node->lhs == nullptr)
                {
                    return &ty_error;
                }
                // Expand any `...pack` spread arguments into synthetic pack
                // params
                bool has_spread = false;
                for (const Node *sa = node->args; sa != nullptr; sa = sa->next)
                {
                    if (sa->kind == ND_PACK_SPREAD)
                    {
                        has_spread = true;
                        break;
                    }
                }
                if (has_spread)
                {
                    Node  exp_head = {};
                    Node *exp_cur  = &exp_head;
                    for (Node *sa = node->args; sa != nullptr;)
                    {
                        Node *next_sa = sa->next;
                        if (sa->kind == ND_PACK_SPREAD)
                        {
                            const GenBind *pb = nullptr;
                            if (sa->lhs != nullptr &&
                                sa->lhs->kind == ND_IDENT &&
                                scope_lookup(scope, sa->lhs->name) == nullptr)
                            {
                                pb = gen_env_lookup_pack_param(
                                    ctx->gen_env,
                                    sa->lhs->name
                                );
                            }
                            if (pb == nullptr)
                            {
                                Diag d = {
                                    .stage       = DIAG_SEMA,
                                    .primary     = sa->span,
                                    .primary_msg = "'...' spread can only be "
                                                   "applied to a variadic "
                                                   "generic pack parameter",
                                };
                                diag_emit(&d);
                            }
                            for (usize pi = 0; pi < pb->pack_len; pi++)
                            {
                                Node *id = arena_push(ctx->arena, Node);
                                *id      = (Node){
                                         .kind = ND_IDENT,
                                         .span = sa->span,
                                         .name = pb->pack_names[pi],
                                };
                                exp_cur = exp_cur->next = id;
                            }
                        }
                        else
                        {
                            sa->next = nullptr;
                            exp_cur = exp_cur->next = sa;
                        }
                        sa = next_sa;
                    }
                    node->args = exp_head.next;
                }

                Proc *callee = nullptr;

                // 0. Generic `const` concept call: `Numeric($T)` or
                // `mod.Numeric($T)`
                if (node->lhs != nullptr && node->lhs->kind == ND_IDENT)
                {
                    Symbol *gsym = scope_lookup(scope, node->lhs->name);
                    if (gsym != nullptr && gsym->global_entry != nullptr &&
                        gsym->global_entry->decl->gen_params != nullptr)
                    {
                        return eval_generic_const_call(
                            ctx,
                            scope,
                            gsym->global_entry,
                            node
                        );
                    }
                }
                else if (node->lhs != nullptr && node->lhs->kind == ND_FIELD)
                {
                    // 1. `extern import c` raw call: `c.malloc(64)`,
                    // `c.free(mem)`
                    if (node->lhs->lhs != nullptr &&
                        node->lhs->lhs->kind == ND_IDENT &&
                        scope_lookup(scope, node->lhs->lhs->name) == nullptr &&
                        strmap_get_ptr(
                            &ctx->cur_mod->c_namespaces,
                            node->lhs->lhs->name
                        ) != nullptr)
                    {
                        for (Node *a = node->args; a != nullptr; a = a->next)
                        {
                            (void)analyze_expr(ctx, scope, a);
                        }
                        node->lhs->kind   = ND_IDENT;
                        node->lhs->c_name = node->lhs->name;
                        node->ty = expected != nullptr ? expected : &ty_c_raw;
                        return node->ty;
                    }

                    // 2. Qualified module generic const or proc call
                    ModInfo *ns =
                        resolve_namespace_expr(ctx, scope, node->lhs->lhs);
                    if (ns != nullptr)
                    {
                        ExportEntry *exp = lookup_mod_export(
                            ctx,
                            ns,
                            node->lhs->name,
                            node->lhs->span
                        );
                        if (exp->kind == EXP_GLOBAL &&
                            exp->global->decl->gen_params != nullptr)
                        {
                            return eval_generic_const_call(
                                ctx,
                                scope,
                                exp->global,
                                node
                            );
                        }
                        if (exp->kind != EXP_PROC)
                        {
                            Diag d = {
                                .stage       = DIAG_SEMA,
                                .primary     = node->lhs->span,
                                .primary_msg = "symbol in module namespace is "
                                               "not a procedure",
                            };
                            diag_emit(&d);
                        }
                        callee = exp->proc;
                    }

                    // 2b. Qualified associated / UFCS call:
                    // `Vec2.new(...)`, `Vec2.scale(&mut v, 2.0)`,
                    // `Option(i32).some(42)`, `mod.FixedStack(i32, 8).init()`
                    if (callee == nullptr)
                    {
                        TypeEntry *owner_e = nullptr;
                        Type      *inst_ty = nullptr;
                        if (resolve_type_target_expr(
                                ctx,
                                scope,
                                node->lhs->lhs,
                                &owner_e,
                                &inst_ty
                            ))
                        {
                            Proc *meth = (Proc *)strmap_get_ptr(
                                &owner_e->type_procs,
                                node->lhs->name
                            );
                            if (meth == nullptr)
                            {
                                char title_buf[160] = {};
                                (void)snprintf(
                                    title_buf,
                                    sizeof(title_buf),
                                    "no associated or receiver proc "
                                    "'" STR_FMT "' on type '" STR_FMT "'",
                                    STR_ARG(node->lhs->name),
                                    STR_ARG(owner_e->name)
                                );
                                Diag d = {
                                    .stage       = DIAG_SEMA,
                                    .title       = title_buf,
                                    .primary     = node->lhs->span,
                                    .primary_msg = "proc not found on type",
                                };
                                diag_emit(&d);
                            }
                            check_type_proc_visible(
                                ctx,
                                owner_e,
                                meth,
                                node->lhs->span
                            );
                            if (meth->is_generic)
                            {
                                Proc *inst = instantiate_generic_type_proc_call(
                                    ctx,
                                    scope,
                                    owner_e,
                                    inst_ty,
                                    meth,
                                    node,
                                    false
                                );
                                lsp_record_type_proc_use(
                                    owner_e,
                                    meth,
                                    inst,
                                    span_make(
                                        node->lhs->name.ptr,
                                        (u32)node->lhs->name.len
                                    )
                                );
                                node->callee = inst;
                                node->ty     = inst->ret_ty;
                                return node->ty;
                            }
                            callee = meth;
                        }
                    }

                    // 2c. Value / Receiver dot-call: `x.type_proc(args...)`
                    if (callee == nullptr)
                    {
                        Node *obj_expr = node->lhs->lhs;
                        Type *obj_ty   = analyze_expr(ctx, scope, obj_expr);

                        // Preserve precedence for struct/union fields of TY_FN
                        // (e.g. `obj.callback(args)`) without re-analyzing
                        // `obj_expr`.
                        if (obj_ty->kind == TY_STRUCT ||
                            obj_ty->kind == TY_UNION)
                        {
                            const StructField *sf =
                                ty_find_field(obj_ty, node->lhs->name);
                            if (sf != nullptr && sf->ty != nullptr &&
                                sf->ty->kind == TY_FN)
                            {
                                check_field_visible(
                                    ctx,
                                    obj_ty,
                                    sf,
                                    node->lhs->span
                                );
                                Type *ft          = sf->ty;
                                node->lhs->ty     = ft;
                                const TypeList *p = ft->params;
                                Node           *a = node->args;
                                while (p != nullptr && a != nullptr)
                                {
                                    analyze_expr_expected(ctx, scope, a, p->ty);
                                    check_init_type(
                                        a->span,
                                        node->lhs->span,
                                        "function pointer called here",
                                        p->ty,
                                        a,
                                        "argument type mismatch"
                                    );
                                    p = p->next;
                                    a = a->next;
                                }
                                if (p != nullptr ||
                                    (a != nullptr && !ft->is_variadic))
                                {
                                    Diag d = {
                                        .stage   = DIAG_SEMA,
                                        .primary = node->span,
                                        .primary_msg =
                                            "wrong number of arguments in "
                                            "function pointer call",
                                    };
                                    diag_emit(&d);
                                }
                                while (a != nullptr)
                                {
                                    (void)analyze_expr(ctx, scope, a);
                                    a = a->next;
                                }
                                node->ty = ft->base;
                                return node->ty;
                            }
                        }
                        ReceiverKind obj_mode   = RECV_VAL;
                        Type        *nominal_ty = obj_ty;
                        if (obj_ty->kind == TY_REF)
                        {
                            obj_mode = obj_ty->is_mut ? RECV_MUT_REF : RECV_REF;
                            nominal_ty = obj_ty->base;
                        }
                        else if (obj_ty->kind == TY_PTR)
                        {
                            obj_mode = obj_ty->is_mut ? RECV_MUT_PTR : RECV_PTR;
                            nominal_ty = obj_ty->base;
                        }

                        TypeEntry *owner_e =
                            find_owner_entry_for_type(ctx, nominal_ty);
                        Proc *meth = owner_e != nullptr
                                         ? (Proc *)strmap_get_ptr(
                                               &owner_e->type_procs,
                                               node->lhs->name
                                           )
                                         : nullptr;

                        if (meth != nullptr)
                        {
                            if (meth->recv_kind == RECV_NONE)
                            {
                                char title_buf[160] = {};
                                char help_buf[160]  = {};
                                (void)snprintf(
                                    title_buf,
                                    sizeof(title_buf),
                                    "'" STR_FMT "." STR_FMT
                                    "' is an associated procedure with no "
                                    "receiver",
                                    STR_ARG(owner_e->name),
                                    STR_ARG(meth->name)
                                );
                                (void)snprintf(
                                    help_buf,
                                    sizeof(help_buf),
                                    "call it on the type instead: '" STR_FMT
                                    "." STR_FMT "(...)'",
                                    STR_ARG(owner_e->name),
                                    STR_ARG(meth->name)
                                );
                                Diag d = {
                                    .stage   = DIAG_SEMA,
                                    .title   = title_buf,
                                    .primary = node->lhs->span,
                                    .primary_msg =
                                        "cannot call associated procedure "
                                        "with dot-receiver syntax",
                                    .secondary     = meth->span,
                                    .secondary_msg = "procedure declared "
                                                     "here",
                                    .help          = help_buf,
                                };
                                diag_emit(&d);
                            }

                            check_type_proc_visible(
                                ctx,
                                owner_e,
                                meth,
                                node->lhs->span
                            );

                            Node *recv_arg = nullptr;
                            switch (meth->recv_kind)
                            {
                                case RECV_VAL:
                                    if (obj_mode == RECV_VAL)
                                    {
                                        recv_arg = obj_expr;
                                    }
                                    else if (obj_mode == RECV_REF ||
                                             obj_mode == RECV_MUT_REF)
                                    {
                                        Diag d = {
                                            .stage   = DIAG_TYPE,
                                            .primary = obj_expr->span,
                                            .primary_msg =
                                                "cannot implicitly copy "
                                                "by-value receiver through "
                                                "a reference",
                                            .found    = ty_name(obj_ty),
                                            .expected = ty_name(nominal_ty),
                                            .help = "dereference explicitly "
                                                    "with '.&' before calling",
                                        };
                                        diag_emit(&d);
                                    }
                                    else
                                    {
                                        Diag d = {
                                            .stage   = DIAG_TYPE,
                                            .primary = obj_expr->span,
                                            .primary_msg =
                                                "cannot call by-value "
                                                "receiver proc directly on a "
                                                "raw "
                                                "pointer",
                                            .found    = ty_name(obj_ty),
                                            .expected = ty_name(nominal_ty),
                                            .help = "dereference explicitly "
                                                    "with '.*' after checking "
                                                    "for nullptr",
                                        };
                                        diag_emit(&d);
                                    }
                                    break;

                                case RECV_REF:
                                    if (obj_mode == RECV_REF ||
                                        obj_mode == RECV_MUT_REF)
                                    {
                                        Diag d = {
                                            .stage   = DIAG_TYPE,
                                            .primary = obj_expr->span,
                                            .primary_msg =
                                                "cannot call '&T' receiver "
                                                "receiver proc directly on a "
                                                "reference",
                                            .found = ty_name(obj_ty),
                                            .help  = "dereference explicitly "
                                                     "with '.&' before calling",
                                        };
                                        diag_emit(&d);
                                    }
                                    else if (obj_mode == RECV_VAL)
                                    {
                                        bool        is_mut   = false;
                                        Span        decl_sp  = obj_expr->span;
                                        const char *decl_msg = "target here";
                                        bool        is_lval  = check_lvalue_mut(
                                            scope,
                                            obj_expr,
                                            &is_mut,
                                            &decl_sp,
                                            &decl_msg
                                        );
                                        Node *addr = arena_push_array(
                                            ctx->arena,
                                            Node,
                                            1
                                        );
                                        addr->kind           = ND_ADDR;
                                        addr->lhs            = obj_expr;
                                        addr->is_mut         = false;
                                        addr->is_raw         = false;
                                        addr->is_rvalue_temp = !is_lval;
                                        addr->ty             = ty_make_ref(
                                            ctx->arena,
                                            nominal_ty,
                                            false
                                        );
                                        addr->span = obj_expr->span;
                                        recv_arg   = addr;
                                    }
                                    else
                                    {
                                        Diag d = {
                                            .stage   = DIAG_TYPE,
                                            .primary = obj_expr->span,
                                            .primary_msg =
                                                "cannot call '&T' receiver "
                                                "receiver proc directly on a "
                                                "raw "
                                                "pointer",
                                            .found = ty_name(obj_ty),
                                            .help  = "dereference explicitly "
                                                     "with '.*' after checking "
                                                     "for nullptr",
                                        };
                                        diag_emit(&d);
                                    }
                                    break;

                                case RECV_MUT_REF:
                                    if (obj_mode == RECV_MUT_REF)
                                    {
                                        Diag d = {
                                            .stage   = DIAG_TYPE,
                                            .primary = obj_expr->span,
                                            .primary_msg =
                                                "cannot call '&mut' receiver "
                                                "receiver proc directly on a "
                                                "reference",
                                            .found = ty_name(obj_ty),
                                            .help  = "dereference explicitly "
                                                     "with '.&' before calling",
                                        };
                                        diag_emit(&d);
                                    }
                                    else if (obj_mode == RECV_REF)
                                    {
                                        Diag d = {
                                            .stage       = DIAG_TYPE,
                                            .primary     = obj_expr->span,
                                            .primary_msg = "cannot call '&mut' "
                                                           "receiver proc on a "
                                                           "shared reference",
                                            .found       = ty_name(obj_ty),
                                            .secondary   = meth->span,
                                            .secondary_msg =
                                                "mutable receiver proc "
                                                "declared here",
                                        };
                                        diag_emit(&d);
                                    }
                                    else if (obj_mode == RECV_VAL)
                                    {
                                        bool        is_mut   = false;
                                        Span        decl_sp  = obj_expr->span;
                                        const char *decl_msg = "target here";
                                        bool        is_lval  = check_lvalue_mut(
                                            scope,
                                            obj_expr,
                                            &is_mut,
                                            &decl_sp,
                                            &decl_msg
                                        );
                                        if (!is_lval)
                                        {
                                            Diag d = {
                                                .stage   = DIAG_SEMA,
                                                .primary = obj_expr->span,
                                                .primary_msg =
                                                    "cannot call '&mut' "
                                                    "receiver proc on a "
                                                    "temporary value",
                                            };
                                            diag_emit(&d);
                                        }
                                        if (!is_mut)
                                        {
                                            Diag d = {
                                                .stage   = DIAG_SEMA,
                                                .primary = obj_expr->span,
                                                .primary_msg =
                                                    "cannot call '&mut' "
                                                    "receiver proc on an "
                                                    "immutable value",
                                                .secondary     = decl_sp,
                                                .secondary_msg = decl_msg,
                                                .help = "declare with 'mut' to "
                                                        "allow mutable "
                                                        "borrowing",
                                            };
                                            diag_emit(&d);
                                        }
                                        Node *addr = arena_push_array(
                                            ctx->arena,
                                            Node,
                                            1
                                        );
                                        addr->kind   = ND_ADDR;
                                        addr->lhs    = obj_expr;
                                        addr->is_mut = true;
                                        addr->is_raw = false;
                                        addr->ty     = ty_make_ref(
                                            ctx->arena,
                                            nominal_ty,
                                            true
                                        );
                                        addr->span = obj_expr->span;
                                        recv_arg   = addr;
                                    }
                                    else
                                    {
                                        Diag d = {
                                            .stage   = DIAG_TYPE,
                                            .primary = obj_expr->span,
                                            .primary_msg =
                                                "cannot call '&mut' "
                                                "receiver proc directly "
                                                "on a raw pointer",
                                            .found = ty_name(obj_ty),
                                            .help  = "dereference explicitly "
                                                     "with '.*' after checking "
                                                     "for nullptr",
                                        };
                                        diag_emit(&d);
                                    }
                                    break;

                                case RECV_PTR:
                                    if (obj_mode == RECV_PTR ||
                                        obj_mode == RECV_MUT_PTR)
                                    {
                                        Diag d = {
                                            .stage   = DIAG_TYPE,
                                            .primary = obj_expr->span,
                                            .primary_msg =
                                                "cannot call '*T' receiver "
                                                "receiver proc directly on a "
                                                "raw "
                                                "pointer",
                                            .found = ty_name(obj_ty),
                                            .help =
                                                "call via UFCS "
                                                "'Type.proc_name(ptr, ...)'",
                                        };
                                        diag_emit(&d);
                                    }
                                    else
                                    {
                                        Diag d = {
                                            .stage   = DIAG_TYPE,
                                            .primary = obj_expr->span,
                                            .primary_msg =
                                                "cannot implicitly convert "
                                                "receiver to raw pointer "
                                                "'*T'",
                                            .found = ty_name(obj_ty),
                                            .help  = "take an explicit raw "
                                                     "pointer with '&raw' "
                                                     "first",
                                        };
                                        diag_emit(&d);
                                    }
                                    break;

                                case RECV_MUT_PTR:
                                    if (obj_mode == RECV_MUT_PTR)
                                    {
                                        Diag d = {
                                            .stage   = DIAG_TYPE,
                                            .primary = obj_expr->span,
                                            .primary_msg =
                                                "cannot call '*mut' receiver "
                                                "receiver proc directly on a "
                                                "raw "
                                                "pointer",
                                            .found = ty_name(obj_ty),
                                            .help =
                                                "call via UFCS "
                                                "'Type.proc_name(ptr, ...)'",
                                        };
                                        diag_emit(&d);
                                    }
                                    else if (obj_mode == RECV_PTR)
                                    {
                                        Diag d = {
                                            .stage   = DIAG_TYPE,
                                            .primary = obj_expr->span,
                                            .primary_msg =
                                                "cannot call '*mut' "
                                                "receiver proc on a "
                                                "const raw pointer '*T'",
                                            .found     = ty_name(obj_ty),
                                            .secondary = meth->span,
                                            .secondary_msg =
                                                "mutable pointer receiver "
                                                "declared here",
                                        };
                                        diag_emit(&d);
                                    }
                                    else
                                    {
                                        Diag d = {
                                            .stage   = DIAG_TYPE,
                                            .primary = obj_expr->span,
                                            .primary_msg =
                                                "cannot implicitly convert "
                                                "receiver to raw pointer "
                                                "'*mut T'",
                                            .found = ty_name(obj_ty),
                                            .help  = "take an explicit mutable "
                                                     "raw pointer with '&raw "
                                                     "mut' first",
                                        };
                                        diag_emit(&d);
                                    }
                                    break;

                                case RECV_NONE:
                                    break;
                            }

                            // Prepend receiver argument to call args
                            recv_arg->next = node->args;
                            node->args     = recv_arg;

                            if (meth->is_generic)
                            {
                                Proc *inst = instantiate_generic_type_proc_call(
                                    ctx,
                                    scope,
                                    owner_e,
                                    nominal_ty,
                                    meth,
                                    node,
                                    true
                                );
                                lsp_record_type_proc_use(
                                    owner_e,
                                    meth,
                                    inst,
                                    span_make(
                                        node->lhs->name.ptr,
                                        (u32)node->lhs->name.len
                                    )
                                );
                                node->callee = inst;
                                node->ty     = inst->ret_ty;
                                return node->ty;
                            }

                            // Non-generic receiver proc: recv_arg is
                            // already analyzed, check it and remaining args
                            Param *p = meth->params;
                            Node  *a = node->args;
                            check_init_type(
                                a->span,
                                p->span,
                                "receiver parameter declared here",
                                p->ty,
                                a,
                                "receiver type mismatch"
                            );
                            p = p->next;
                            a = a->next;
                            while (p != nullptr && a != nullptr)
                            {
                                analyze_expr_expected(ctx, scope, a, p->ty);
                                check_init_type(
                                    a->span,
                                    p->span,
                                    "parameter declared here",
                                    p->ty,
                                    a,
                                    "argument type mismatch"
                                );
                                p = p->next;
                                a = a->next;
                            }
                            if (p != nullptr ||
                                (a != nullptr && !meth->is_variadic))
                            {
                                emit_call_arity_err(meth, node);
                            }
                            while (a != nullptr)
                            {
                                (void)analyze_expr(ctx, scope, a);
                                a = a->next;
                            }
                            lsp_record_type_proc_use(
                                owner_e,
                                meth,
                                meth,
                                span_make(
                                    node->lhs->name.ptr,
                                    (u32)node->lhs->name.len
                                )
                            );
                            node->callee = meth;
                            node->ty     = meth->ret_ty;
                            return node->ty;
                        }

                        // No matching type_proc or TY_FN field: emit clean
                        // diagnostic without re-analyzing `obj_expr`.
                        char title_buf[160] = {};
                        (void)snprintf(
                            title_buf,
                            sizeof(title_buf),
                            "no receiver proc '" STR_FMT "' found on type '%s'",
                            STR_ARG(node->lhs->name),
                            ty_name(obj_ty)
                        );
                        Diag d = {
                            .stage       = DIAG_TYPE,
                            .title       = title_buf,
                            .primary     = node->lhs->span,
                            .primary_msg = "receiver proc not found on type",
                        };
                        diag_emit(&d);
                    }
                }

                // 3. Direct local/imported proc call
                if (callee == nullptr && node->lhs != nullptr &&
                    node->lhs->kind == ND_IDENT &&
                    scope_lookup(scope, node->lhs->name) == nullptr)
                {
                    callee = (Proc *)
                        strmap_get_ptr(&ctx->cur_mod->procs, node->lhs->name);
                    if (callee != nullptr)
                    {
                        check_not_glob_ambiguous(
                            ctx->cur_mod,
                            node->lhs->name,
                            GLOB_NS_PROC,
                            node->lhs->span
                        );
                    }
                }

                // 4. Indirect function pointer call (`fn_ptr(...)`)
                if (callee == nullptr && node->lhs != nullptr)
                {
                    bool is_unbound_ident =
                        node->lhs->kind == ND_IDENT &&
                        scope_lookup(scope, node->lhs->name) == nullptr;
                    if (!is_unbound_ident)
                    {
                        Type *ft = analyze_expr(ctx, scope, node->lhs);
                        if (ft->kind != TY_FN)
                        {
                            Diag d = {
                                .stage       = DIAG_TYPE,
                                .primary     = node->lhs->span,
                                .primary_msg = "expression is not callable",
                                .found       = ty_name(ft),
                                .expected    = "a procedure or function "
                                               "pointer",
                            };
                            diag_emit(&d);
                        }

                        const TypeList *p = ft->params;
                        Node           *a = node->args;
                        while (p != nullptr && a != nullptr)
                        {
                            analyze_expr_expected(ctx, scope, a, p->ty);
                            check_init_type(
                                a->span,
                                node->lhs->span,
                                "function pointer called here",
                                p->ty,
                                a,
                                "argument type mismatch"
                            );
                            p = p->next;
                            a = a->next;
                        }
                        if (p != nullptr || (a != nullptr && !ft->is_variadic))
                        {
                            Diag d = {
                                .stage       = DIAG_SEMA,
                                .primary     = node->span,
                                .primary_msg = "wrong number of arguments in "
                                               "function pointer call",
                            };
                            diag_emit(&d);
                        }
                        while (a != nullptr)
                        {
                            (void)analyze_expr(ctx, scope, a);
                            a = a->next;
                        }
                        node->ty = ft->base;
                        return node->ty;
                    }
                }

                if (callee == nullptr)
                {
                    char title_buf[96] = {};
                    char help_buf[96]  = {};
                    (void)snprintf(
                        title_buf,
                        sizeof(title_buf),
                        "call to undeclared procedure '" STR_FMT "'",
                        STR_ARG(node->lhs->name)
                    );
                    Str closest = find_closest_in_map(
                        &ctx->cur_mod->procs,
                        node->lhs->name,
                        2
                    );
                    if (closest.len > 0)
                    {
                        (void)snprintf(
                            help_buf,
                            sizeof(help_buf),
                            "did you mean '" STR_FMT "()'?",
                            STR_ARG(closest)
                        );
                    }
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .title       = title_buf,
                        .primary     = node->lhs->span,
                        .primary_msg = "procedure not found",
                        .help        = closest.len > 0 ? help_buf : nullptr,
                    };
                    diag_emit(&d);
                }

                if (callee->is_generic)
                {
                    Proc *inst =
                        instantiate_generic_proc_call(ctx, scope, callee, node);
                    node->callee = inst;
                    node->ty     = inst->ret_ty;
                    if (g_lsp_index != nullptr)
                    {
                        Span call_name_sp = node->lhs->kind == ND_FIELD
                                                ? span_make(
                                                      node->lhs->name.ptr,
                                                      (u32)node->lhs->name.len
                                                  )
                                                : node->lhs->span;
                        lsp_mark_pkg(
                            lsp_record_typed(
                                LSP_SYM_PROC,
                                false,
                                callee->vis != VIS_PRIVATE,
                                callee->name,
                                STR_EMPTY,
                                ty_name(inst->ret_ty),
                                call_name_sp,
                                span_make(
                                    callee->name.ptr,
                                    (u32)callee->name.len
                                ),
                                lsp_fmt_generic_proc_hover(
                                    g_lsp_index->arena,
                                    callee
                                ),
                                callee->doc
                            ),
                            callee->vis
                        );
                    }
                    return node->ty;
                }

                Param *p = callee->params;
                Node  *a = node->args;

                while (p != nullptr && a != nullptr)
                {
                    analyze_expr_expected(ctx, scope, a, p->ty);
                    check_init_type(
                        a->span,
                        p->span,
                        "parameter declared here",
                        p->ty,
                        a,
                        "argument type mismatch"
                    );
                    p = p->next;
                    a = a->next;
                }

                if (p != nullptr || (a != nullptr && !callee->is_variadic))
                {
                    emit_call_arity_err(callee, node);
                }

                while (a != nullptr)
                {
                    (void)analyze_expr(ctx, scope, a);
                    a = a->next;
                }

                node->callee = callee;
                node->ty     = callee->ret_ty;
                if (g_lsp_index != nullptr)
                {
                    Span call_name_sp = node->lhs->kind == ND_FIELD
                                            ? span_make(
                                                  node->lhs->name.ptr,
                                                  (u32)node->lhs->name.len
                                              )
                                            : node->lhs->span;
                    (void)lsp_mark_assoc(
                        lsp_mark_pkg(
                            lsp_record_typed(
                                LSP_SYM_PROC,
                                false,
                                callee->vis != VIS_PRIVATE,
                                callee->name,
                                callee->is_assoc ? callee->owner_name
                                                 : STR_EMPTY,
                                ty_name(callee->ret_ty),
                                call_name_sp,
                                span_make(
                                    callee->name.ptr,
                                    (u32)callee->name.len
                                ),
                                lsp_fmt_proc_hover(g_lsp_index->arena, callee),
                                callee->doc
                            ),
                            callee->vis
                        ),
                        callee
                    );
                }
                return node->ty;
            }

        case ND_BUILTIN:
            return analyze_builtin(ctx, scope, node);

        case ND_ADDR:
            {
                Node *target   = node->lhs;
                Type *inner_ty = analyze_expr(ctx, scope, target);

                bool        is_mut   = false;
                Span        decl_sp  = target->span;
                const char *decl_msg = "target here";
                bool        is_lval  = check_lvalue_mut(
                    scope,
                    target,
                    &is_mut,
                    &decl_sp,
                    &decl_msg
                );

                if (!is_lval)
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->span,
                        .primary_msg = "cannot take address of a temporary "
                                       "value",
                        .expected    = "a variable, struct field, or "
                                       "dereferenced pointer/reference",
                    };
                    diag_emit(&d);
                }

                if (target->kind == ND_FIELD && target->lhs != nullptr &&
                    target->lhs->ty != nullptr &&
                    (target->lhs->ty->kind == TY_STRUCT ||
                     target->lhs->ty->kind == TY_UNION))
                {
                    const StructField *sf =
                        ty_find_field(target->lhs->ty, target->name);
                    if (sf != nullptr)
                    {
                        check_field_visible(
                            ctx,
                            target->lhs->ty,
                            sf,
                            target->span
                        );
                    }
                }

                if (node->is_mut && !is_mut)
                {
                    Diag d = {
                        .stage         = DIAG_SEMA,
                        .primary       = node->span,
                        .primary_msg   = node->is_raw
                                             ? "cannot take '*mut' pointer to "
                                               "immutable value"
                                             : "cannot take '&mut' reference to "
                                               "immutable value",
                        .secondary     = decl_sp,
                        .secondary_msg = decl_msg,
                        .help          = "declare with 'mut' to allow mutable "
                                         "borrowing",
                    };
                    diag_emit(&d);
                }

                node->ty =
                    node->is_raw
                        ? ty_make_ptr(ctx->arena, inner_ty, node->is_mut)
                        : ty_make_ref(ctx->arena, inner_ty, node->is_mut);
                return node->ty;
            }

        case ND_DEREF_PTR:
            {
                Type *lhs_ty = analyze_expr(ctx, scope, node->lhs);
                if (lhs_ty->kind == TY_REF)
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "cannot use '.*' on a reference",
                        .found       = ty_name(lhs_ty),
                        .help        = "use '.&' to dereference a reference",
                    };
                    diag_emit(&d);
                }
                if (expr_is_known_null(scope, node->lhs))
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->span,
                        .primary_msg = "cannot dereference 'nullptr'",
                    };
                    diag_emit(&d);
                }
                if (!ty_is_any_ptr(lhs_ty))
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "cannot dereference non-pointer type",
                        .found       = ty_name(lhs_ty),
                        .expected    = "*T, *mut T, [*]T, or [*]mut T",
                    };
                    diag_emit(&d);
                }
                if (lhs_ty->base->kind == TY_VOID)
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "cannot dereference a void pointer",
                        .found       = ty_name(lhs_ty),
                        .help        = "cast to a concrete pointer type with "
                                       "'@cast(*T, ...)' first",
                    };
                    diag_emit(&d);
                }
                check_not_opaque(lhs_ty->base, node->span, "for dereference");

                node->ty = lhs_ty->base;
                return node->ty;
            }

        case ND_DEREF_REF:
            {
                Type *lhs_ty = analyze_expr(ctx, scope, node->lhs);
                if (lhs_ty->kind == TY_PTR)
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "cannot use '.&' on a raw pointer",
                        .found       = ty_name(lhs_ty),
                        .help        = "use '.*' to dereference a raw pointer",
                    };
                    diag_emit(&d);
                }
                if (lhs_ty->kind != TY_REF)
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "cannot dereference non-reference type",
                        .found       = ty_name(lhs_ty),
                        .expected    = "&T or &mut T",
                    };
                    diag_emit(&d);
                }

                node->ty = lhs_ty->base;
                return node->ty;
            }

        case ND_POS:
            {
                Type *pos_exp = (expected != nullptr &&
                                 ((ty_is_integer(expected) &&
                                   is_untyped_int_expr(node->lhs) &&
                                   untyped_int_expr_fits(node, expected)) ||
                                  (ty_is_float(expected) &&
                                   is_untyped_float_expr(node->lhs))))
                                    ? expected
                                    : nullptr;
                Type *inner =
                    analyze_expr_expected(ctx, scope, node->lhs, pos_exp);
                if (!ty_is_numeric(inner))
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "unary '+' requires a numeric operand",
                        .found       = ty_name(inner),
                        .expected    = "integer or float type",
                    };
                    diag_emit(&d);
                }
                node->ty = inner;
                return node->ty;
            }

        case ND_TRY:
            {
                if (ctx->cur_proc == nullptr ||
                    !ty_is_err_union(ctx->cur_proc->ret_ty))
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->span,
                        .primary_msg = "'try' can only be used inside a "
                                       "procedure returning an error union",
                    };
                    diag_emit(&d);
                }

                if (ctx->defer_depth > 0)
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->span,
                        .primary_msg = "'try' is not allowed inside 'defer' "
                                       "or 'errdefer'",
                    };
                    diag_emit(&d);
                }

                Type *inner = analyze_expr(ctx, scope, node->lhs);
                if (!ty_is_err_union(inner))
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->lhs->span,
                        .primary_msg = "'try' operand must be an error union",
                        .found       = ty_name(inner),
                    };
                    diag_emit(&d);
                }

                Type *proc_err = ctx->cur_proc->ret_ty->err_ty;
                if (!ty_eq(inner->err_ty, proc_err))
                {
                    Diag d = {
                        .stage         = DIAG_TYPE,
                        .primary       = node->span,
                        .primary_msg   = "error type in 'try' does not match "
                                         "procedure error type",
                        .secondary     = ctx->cur_proc->span,
                        .secondary_msg = "procedure declared here",
                        .found         = ty_name(inner->err_ty),
                        .expected      = ty_name(proc_err),
                    };
                    diag_emit(&d);
                }

                node->ty = inner->base;
                return node->ty;
            }

        case ND_CATCH:
            {
                if (node->lhs == nullptr || node->rhs == nullptr)
                {
                    return &ty_error;
                }
                Type *inner = analyze_expr(ctx, scope, node->lhs);
                if (!ty_is_err_union(inner))
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->lhs->span,
                        .primary_msg = "left side of 'catch' must be an error "
                                       "union",
                        .found       = ty_name(inner),
                    };
                    diag_emit(&d);
                }

                Type *ok_ty  = inner->base;
                Type *err_ty = inner->err_ty;

                Scope catch_scope = scope_create(ctx->arena, scope);
                if (node->name.len > 0 && !str_eq_cstr(node->name, "_"))
                {
                    Symbol *sym = arena_push(catch_scope.arena, Symbol);
                    *sym        = (Symbol){
                               .name     = node->name,
                               .ty       = err_ty,
                               .is_mut   = false,
                               .is_const = false,
                               .span     = node->annot_span,
                    };
                    scope_define_or_error(&catch_scope, sym);
                    if (g_lsp_index != nullptr)
                    {
                        Span csp =
                            span_make(node->name.ptr, (u32)node->name.len);
                        LspEntry *ce = lsp_record_typed(
                            LSP_SYM_VAR,
                            true,
                            false,
                            sym->name,
                            STR_EMPTY,
                            ty_name(sym->ty),
                            csp,
                            csp,
                            lsp_fmt_sym_hover(g_lsp_index->arena, sym),
                            STR_EMPTY
                        );
                        if (ce != nullptr)
                        {
                            ce->is_capture = true;
                            lsp_set_capture_scope(ce, csp, node->rhs->span);
                        }
                    }
                }

                if (node->rhs->kind == ND_BLOCK)
                {
                    analyze_block_stmts(ctx, &catch_scope, node->rhs);
                    if (ok_ty->kind != TY_VOID &&
                        !stmt_always_diverges(node->rhs))
                    {
                        Diag d = {
                            .stage       = DIAG_SEMA,
                            .primary     = node->rhs->span,
                            .primary_msg = "catch block for non-void error "
                                           "union must return, break, or "
                                           "continue",
                            .expected    = ty_name(ok_ty),
                        };
                        diag_emit(&d);
                    }
                }
                else
                {
                    analyze_expr_expected(ctx, &catch_scope, node->rhs, ok_ty);
                    if (ok_ty->kind == TY_VOID)
                    {
                        if (node->rhs->ty != nullptr &&
                            node->rhs->ty->kind != TY_VOID &&
                            node->rhs->ty->kind != TY_ERROR)
                        {
                            Diag d = {
                                .stage       = DIAG_TYPE,
                                .primary     = node->rhs->span,
                                .primary_msg = "catch fallback for 'E!void' "
                                               "must be a void expression or "
                                               "block `{ ... }`",
                                .expected    = "void",
                                .found       = ty_name(node->rhs->ty),
                            };
                            diag_emit(&d);
                        }
                    }
                    else
                    {
                        check_init_type(
                            node->rhs->span,
                            node->lhs->span,
                            "error union expression here",
                            ok_ty,
                            node->rhs,
                            "catch fallback type mismatch"
                        );
                    }
                }

                node->ty = ok_ty;
                return node->ty;
            }

        case ND_NEG:
        case ND_NOT:
        case ND_BITNOT:
            {
                Type *un_exp = nullptr;
                if (expected != nullptr)
                {
                    if ((node->kind == ND_NEG &&
                         ((ty_is_signed(expected) &&
                           is_untyped_int_expr(node->lhs) &&
                           untyped_int_expr_fits(node, expected)) ||
                          (ty_is_float(expected) &&
                           is_untyped_float_expr(node->lhs)))) ||
                        (node->kind == ND_BITNOT && ty_is_integer(expected) &&
                         is_untyped_int_expr(node->lhs) &&
                         untyped_int_expr_fits(node, expected)))
                    {
                        un_exp = expected;
                    }
                }
                Type *inner =
                    analyze_expr_expected(ctx, scope, node->lhs, un_exp);
                if (node->kind == ND_NOT)
                {
                    if (!ty_eq(inner, &ty_bool) && !ty_is_integer(inner))
                    {
                        Diag d = {
                            .stage   = DIAG_TYPE,
                            .primary = node->span,
                            .primary_msg =
                                "logical not requires bool or integer",
                            .found = ty_name(inner),
                        };
                        diag_emit(&d);
                    }
                    node->ty = &ty_bool;
                }
                else if (node->kind == ND_NEG)
                {
                    if (node->lhs->kind == ND_NUM)
                    {
                        u64 mag = (u64)node->lhs->val;
                        if (expected != nullptr && ty_is_signed(expected) &&
                            int_lit_fits_in_type(mag, true, expected))
                        {
                            set_literal_type(node, expected);
                            return node->ty;
                        }
                        if (mag <= 2147483648ULL)
                        {
                            set_literal_type(node, &ty_i32);
                        }
                        else if (mag <= 9223372036854775808ULL)
                        {
                            set_literal_type(node, &ty_i64);
                        }
                        else
                        {
                            Diag d = {
                                .stage       = DIAG_TYPE,
                                .primary     = node->span,
                                .primary_msg = "negated integer literal "
                                               "overflows signed 64-bit range",
                            };
                            diag_emit(&d);
                        }
                        return node->ty;
                    }

                    if (!ty_is_signed(inner) && !ty_is_float(inner))
                    {
                        Diag d = {
                            .stage   = DIAG_TYPE,
                            .primary = node->span,
                            .primary_msg =
                                "unary '-' requires a signed numeric operand",
                            .found    = ty_name(inner),
                            .expected = "i8..i64, isize, f32, or f64",
                        };
                        diag_emit(&d);
                    }
                    node->ty = inner;
                }
                else
                {
                    if (!ty_is_integer(inner))
                    {
                        Diag d = {
                            .stage   = DIAG_TYPE,
                            .primary = node->span,
                            .primary_msg =
                                "bitwise not requires integer operand",
                            .found = ty_name(inner),
                        };
                        diag_emit(&d);
                    }
                    node->ty = inner;
                }
                return node->ty;
            }

        case ND_STR_CONCAT:
            {
                Type *lhs = analyze_expr(ctx, scope, node->lhs);
                Type *rhs = analyze_expr(ctx, scope, node->rhs);

                if (lhs->kind != TY_STR || rhs->kind != TY_STR)
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "'++' requires 'str' operands",
                        .found =
                            lhs->kind != TY_STR ? ty_name(lhs) : ty_name(rhs),
                        .expected = "str",
                    };
                    diag_emit(&d);
                }

                Str folded = STR_EMPTY;
                if (!eval_const_str(ctx->arena, scope, node, &folded))
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->span,
                        .primary_msg = "'++' requires compile-time constant "
                                       "strings",
                        .note        = "Tinoc does not perform hidden heap "
                                       "allocations for string concatenation",
                        .help        = "use 'const' strings with '++', or use "
                                       "'std.string' for runtime concatenation",
                    };
                    diag_emit(&d);
                }

                node->kind = ND_STR;
                node->str  = folded;
                node->ty   = &ty_str;
                return node->ty;
            }

        case ND_ADD:
        case ND_SUB:
        case ND_MUL:
        case ND_DIV:
            {
                Type *bin_exp = nullptr;
                if (expected != nullptr &&
                    ((ty_is_integer(expected) && is_untyped_int_expr(node) &&
                      untyped_int_expr_fits(node, expected)) ||
                     (ty_is_float(expected) && is_untyped_float_expr(node))))
                {
                    bin_exp = expected;
                }
                Type *lhs =
                    analyze_expr_expected(ctx, scope, node->lhs, bin_exp);
                Type *rhs =
                    analyze_expr_expected(ctx, scope, node->rhs, bin_exp);

                bool both_int   = ty_is_integer(lhs) && ty_is_integer(rhs);
                bool both_float = ty_is_float(lhs) && ty_is_float(rhs);

                if (!both_int && !both_float)
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "arithmetic operator requires matching "
                                       "integer or float operands",
                        .found       = ty_name(lhs),
                        .expected    = ty_name(rhs),
                    };
                    diag_emit(&d);
                }

                adopt_numeric_literal_type(node->lhs, &lhs, node->rhs, &rhs);

                if (node->kind == ND_DIV)
                {
                    if (!ctx->in_short_circuited_rhs)
                    {
                        check_div_by_zero(scope, node->lhs, node->rhs, false);
                    }
                }

                if (both_float)
                {
                    node->ty = (lhs->kind == TY_F64 || rhs->kind == TY_F64)
                                   ? &ty_f64
                                   : &ty_f32;
                }
                else
                {
                    check_int_sign_compat(
                        node->span,
                        lhs,
                        rhs,
                        "arithmetic operator cannot mix signed and unsigned "
                        "integers"
                    );
                    node->ty = promote_int_type(lhs, rhs);
                }
                return node->ty;
            }

        case ND_SHL:
        case ND_SHR:
            {
                Type *sh_exp =
                    (expected != nullptr && ty_is_integer(expected) &&
                     is_untyped_int_expr(node) &&
                     untyped_int_expr_fits(node, expected))
                        ? expected
                        : nullptr;
                Type *lhs =
                    analyze_expr_expected(ctx, scope, node->lhs, sh_exp);
                Type *rhs = analyze_expr(ctx, scope, node->rhs);

                if (!ty_is_integer(lhs) || !ty_is_integer(rhs))
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "shift operator requires integer "
                                       "operands",
                        .found =
                            !ty_is_integer(lhs) ? ty_name(lhs) : ty_name(rhs),
                    };
                    diag_emit(&d);
                }

                if (!ctx->in_short_circuited_rhs)
                {
                    check_shift_count(scope, lhs, node->rhs);
                }
                node->ty = lhs;
                return node->ty;
            }

        case ND_MOD:
        case ND_BITAND:
        case ND_BITXOR:
        case ND_BITOR:
            {
                Type *bit_exp =
                    (expected != nullptr && ty_is_integer(expected) &&
                     is_untyped_int_expr(node) &&
                     untyped_int_expr_fits(node, expected))
                        ? expected
                        : nullptr;
                Type *lhs =
                    analyze_expr_expected(ctx, scope, node->lhs, bit_exp);
                Type *rhs =
                    analyze_expr_expected(ctx, scope, node->rhs, bit_exp);

                if (!ty_is_integer(lhs) || !ty_is_integer(rhs))
                {
                    Diag d = {
                        .stage   = DIAG_TYPE,
                        .primary = node->span,
                        .primary_msg =
                            "modulo/bitwise operator requires integer operands",
                        .found =
                            !ty_is_integer(lhs) ? ty_name(lhs) : ty_name(rhs),
                    };
                    diag_emit(&d);
                }

                adopt_numeric_literal_type(node->lhs, &lhs, node->rhs, &rhs);

                if (node->kind == ND_MOD)
                {
                    if (!ctx->in_short_circuited_rhs)
                    {
                        check_div_by_zero(scope, node->lhs, node->rhs, true);
                    }
                }
                check_int_sign_compat(
                    node->span,
                    lhs,
                    rhs,
                    "modulo/bitwise operator cannot mix signed and unsigned "
                    "integers"
                );
                node->ty = promote_int_type(lhs, rhs);
                return node->ty;
            }

        case ND_EQ:
        case ND_NE:
            {
                Type *lt_ty = try_resolve_type_operand(ctx, scope, node->lhs);
                Type *rt_ty = try_resolve_type_operand(ctx, scope, node->rhs);
                if (lt_ty != nullptr && rt_ty != nullptr)
                {
                    bool is_eq     = (node->kind == ND_EQ);
                    bool same      = ty_eq(lt_ty, rt_ty);
                    node->kind     = ND_BOOL;
                    node->bool_val = is_eq ? same : !same;
                    node->ty       = &ty_bool;
                    return node->ty;
                }

                Type *lhs = nullptr;
                Type *rhs = nullptr;

                if (node->lhs->kind == ND_ENUM_LIT &&
                    node->lhs->ty == nullptr && node->rhs->kind != ND_ENUM_LIT)
                {
                    rhs = analyze_expr(ctx, scope, node->rhs);
                    lhs = analyze_expr_expected(ctx, scope, node->lhs, rhs);
                }
                else
                {
                    lhs = analyze_expr(ctx, scope, node->lhs);
                    rhs = analyze_expr_expected(ctx, scope, node->rhs, lhs);
                }

                if (lhs->kind == TY_VOID || rhs->kind == TY_VOID)
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "cannot compare 'void' values",
                    };
                    diag_emit(&d);
                }
                if (!ty_is_eq_comparable(lhs) || !ty_is_eq_comparable(rhs))
                {
                    const Type *bad = !ty_is_eq_comparable(lhs) ? lhs : rhs;
                    char        msg_buf[128] = {};
                    (void)snprintf(
                        msg_buf,
                        sizeof(msg_buf),
                        "type '%s' does not support equality comparison",
                        ty_name(bad)
                    );
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = msg_buf,
                        .found       = ty_name(bad),
                    };
                    diag_emit(&d);
                }

                bool both_int   = ty_is_integer(lhs) && ty_is_integer(rhs);
                bool both_float = ty_is_float(lhs) && ty_is_float(rhs);
                bool cstr_null =
                    (lhs->kind == TY_CSTR && rhs->kind == TY_NULL) ||
                    (lhs->kind == TY_NULL && rhs->kind == TY_CSTR);
                bool ptr_null = ((ty_is_any_ptr(lhs) || lhs->kind == TY_FN) &&
                                 rhs->kind == TY_NULL) ||
                                (lhs->kind == TY_NULL &&
                                 (ty_is_any_ptr(rhs) || rhs->kind == TY_FN));

                bool ref_null = (lhs->kind == TY_REF && rhs->kind == TY_NULL) ||
                                (lhs->kind == TY_NULL && rhs->kind == TY_REF);
                bool compat_indir = ty_is_ptr_or_ref(lhs) &&
                                    rhs->kind == lhs->kind &&
                                    ty_eq(lhs->base, rhs->base);

                if (ref_null)
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "cannot compare a reference to "
                                       "'nullptr'",
                        .note        = "references are always non-null in "
                                       "Tinoc",
                    };
                    diag_emit(&d);
                }

                if (both_int || both_float)
                {
                    adopt_numeric_literal_type(
                        node->lhs,
                        &lhs,
                        node->rhs,
                        &rhs
                    );
                    if (both_int)
                    {
                        check_int_sign_compat(
                            node->span,
                            lhs,
                            rhs,
                            "cannot compare signed and unsigned integers"
                        );
                    }
                }
                else if (!ty_eq(lhs, rhs) && !cstr_null && !ptr_null &&
                         !compat_indir)
                {
                    Diag d = {
                        .stage   = DIAG_TYPE,
                        .primary = node->span,
                        .primary_msg =
                            "equality operands must have compatible types",
                        .found    = ty_name(lhs),
                        .expected = ty_name(rhs),
                    };
                    diag_emit(&d);
                }

                if (lhs->kind == TY_STR && rhs->kind == TY_STR)
                {
                    Str ls = STR_EMPTY;
                    Str rs = STR_EMPTY;
                    if (eval_const_str(ctx->arena, scope, node->lhs, &ls) &&
                        eval_const_str(ctx->arena, scope, node->rhs, &rs))
                    {
                        bool eq        = str_eq(ls, rs);
                        bool is_eq     = (node->kind == ND_EQ);
                        node->kind     = ND_BOOL;
                        node->bool_val = is_eq ? eq : !eq;
                        node->lhs      = nullptr;
                        node->rhs      = nullptr;
                    }
                }

                node->ty = &ty_bool;
                return node->ty;
            }

        case ND_LT:
        case ND_LE:
        case ND_GT:
        case ND_GE:
            {
                Type *lhs = analyze_expr(ctx, scope, node->lhs);
                Type *rhs = analyze_expr(ctx, scope, node->rhs);

                bool both_int   = ty_is_integer(lhs) && ty_is_integer(rhs);
                bool both_float = ty_is_float(lhs) && ty_is_float(rhs);

                if (!both_int && !both_float)
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "ordered comparison requires matching "
                                       "integer or float operands",
                        .found       = ty_name(lhs),
                        .expected    = ty_name(rhs),
                    };
                    diag_emit(&d);
                }

                adopt_numeric_literal_type(node->lhs, &lhs, node->rhs, &rhs);
                if (both_int)
                {
                    check_int_sign_compat(
                        node->span,
                        lhs,
                        rhs,
                        "cannot compare signed and unsigned integers"
                    );
                }

                node->ty = &ty_bool;
                return node->ty;
            }

        case ND_LOGAND:
        case ND_LOGOR:
            {
                Type *lhs      = analyze_expr(ctx, scope, node->lhs);
                bool  saved_sc = ctx->in_short_circuited_rhs;
                i64   lv       = 0;
                if (!saved_sc && eval_const_int(scope, node->lhs, &lv))
                {
                    if ((node->kind == ND_LOGAND && lv == 0) ||
                        (node->kind == ND_LOGOR && lv != 0))
                    {
                        ctx->in_short_circuited_rhs = true;
                    }
                }
                Type *rhs = analyze_expr(ctx, scope, node->rhs);
                ctx->in_short_circuited_rhs = saved_sc;

                if ((!ty_eq(lhs, &ty_bool) && !ty_is_integer(lhs)) ||
                    (!ty_eq(rhs, &ty_bool) && !ty_is_integer(rhs)))
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "logical operator requires bool or "
                                       "integer operands",
                    };
                    diag_emit(&d);
                }

                node->ty = &ty_bool;
                return node->ty;
            }

        default:
            {
                node->ty = &ty_error;
                return node->ty;
            }
    }
}

static void
check_condition(SemaCtx *ctx, Scope *scope, Node *cond, const char *stmt_name)
{
    Type *cond_ty = analyze_expr(ctx, scope, cond);
    if (!ty_eq(cond_ty, &ty_bool) && !ty_is_integer(cond_ty))
    {
        char msg_buf[64] = {};
        (void)snprintf(
            msg_buf,
            sizeof(msg_buf),
            "'%s' condition must be bool or integer",
            stmt_name
        );

        Diag d = {
            .stage       = DIAG_TYPE,
            .primary     = cond->span,
            .primary_msg = msg_buf,
            .found       = ty_name(cond_ty),
            .expected    = "bool",
        };
        diag_emit(&d);
    }
}

static void analyze_block_stmts(SemaCtx *ctx, Scope *scope, Node *block)
{
    if (block == nullptr)
    {
        return;
    }
    u32 prev_scope_lo = g_lsp_scope_lo;
    u32 prev_scope_hi = g_lsp_scope_hi;
    if (g_lsp_index != nullptr && block->span.len > 0)
    {
        SpanLoc bloc = diag_locate_span(block->span);
        if (bloc.ok)
        {
            g_lsp_scope_lo = bloc.line;
            g_lsp_scope_hi = bloc.end_line;
        }
    }
    Node *volatile s = block->body;
    while (s != nullptr)
    {
        if (tinoc_is_cancelled())
        {
            break;
        }
        SemaSavedState saved;
        sema_save_state(ctx, &saved);
        jmp_buf renv;
        bool    pushed = diag_recover_push(&renv);
        if (!pushed || setjmp(renv) == 0)
        {
            analyze_stmt(ctx, scope, s);
            if (pushed)
            {
                diag_recover_pop();
            }
        }
        else
        {
            sema_restore_state(ctx, &saved);
            reset_visiting_type_entries(ctx);
        }
        s = s->next;
    }
    g_lsp_scope_lo = prev_scope_lo;
    g_lsp_scope_hi = prev_scope_hi;
}

static void make_usize_const_inplace(Arena *arena, Node *n, usize val)
{
    Span  sp  = n->span;
    Node *num = arena_push(arena, Node);
    *num      = (Node){
             .kind = ND_NUM,
             .span = sp,
             .val  = (i64)val,
    };
    TypeExpr *te = arena_push(arena, TypeExpr);
    *te          = (TypeExpr){
                 .kind = TYE_NAME,
                 .span = sp,
                 .name = STR_LIT("usize"),
    };
    n->kind      = ND_BUILTIN;
    n->builtin   = BLT_CAST;
    n->type_expr = te;
    n->args      = num;
    n->lhs       = nullptr;
    n->rhs       = nullptr;
    n->name      = STR_EMPTY;
    n->c_name    = STR_EMPTY;
}

typedef struct
{
    bool               is_field;
    bool               in_when_branch;
    Str                item_name;
    Str                pack_param_name;
    const StructField *sf;
    Str                idx_name;
    usize              idx_val;
} WhenForSub;

static void make_compile_error_inplace(Arena *arena, Node *n, const char *msg)
{
    Span  sp  = n->span;
    Node *arg = arena_push(arena, Node);
    *arg      = (Node){
             .kind = ND_STR,
             .span = sp,
             .str  = str_from_cstr(msg),
    };
    n->kind      = ND_BUILTIN;
    n->builtin   = BLT_COMPILE_ERROR;
    n->args      = arg;
    n->lhs       = nullptr;
    n->rhs       = nullptr;
    n->type_expr = nullptr;
    n->name      = STR_EMPTY;
    n->c_name    = STR_EMPTY;
}

static void
sub_when_for_node_depth(Arena *arena, Node *n, WhenForSub sub, u32 depth);

static void sub_when_for_type_expr_depth(
    Arena     *arena,
    TypeExpr  *te,
    WhenForSub sub,
    u32        depth
)
{
    if (te == nullptr || depth >= MAX_SEMA_DEPTH)
    {
        return;
    }
    switch (te->kind)
    {
        case TYE_ARRAY:
            sub_when_for_type_expr_depth(arena, te->inner, sub, depth + 1);
            sub_when_for_node_depth(arena, te->len_expr, sub, depth + 1);
            break;
        case TYE_GENERIC_INST:
            for (TypeArg *ta = te->type_args; ta != nullptr; ta = ta->next)
            {
                sub_when_for_type_expr_depth(
                    arena,
                    ta->type_expr,
                    sub,
                    depth + 1
                );
                sub_when_for_node_depth(arena, ta->expr, sub, depth + 1);
            }
            break;
        case TYE_PTR:
        case TYE_MPTR:
        case TYE_REF:
        case TYE_SLICE:
            sub_when_for_type_expr_depth(arena, te->inner, sub, depth + 1);
            break;
        case TYE_ERR_UNION:
            sub_when_for_type_expr_depth(arena, te->err_type, sub, depth + 1);
            sub_when_for_type_expr_depth(arena, te->inner, sub, depth + 1);
            break;
        case TYE_FN:
            sub_when_for_type_expr_depth(arena, te->inner, sub, depth + 1);
            for (Param *fp = te->params; fp != nullptr; fp = fp->next)
            {
                sub_when_for_type_expr_depth(
                    arena,
                    fp->type_expr,
                    sub,
                    depth + 1
                );
            }
            break;
        case TYE_NAME:
        case TYE_GENERIC_PARAM:
            break;
    }
}

static void
sub_when_for_list_depth(Arena *arena, Node *head, WhenForSub sub, u32 depth)
{
    if (depth >= MAX_SEMA_DEPTH)
    {
        return;
    }
    for (Node *cur = head; cur != nullptr; cur = cur->next)
    {
        sub_when_for_node_depth(arena, cur, sub, depth + 1);
    }
}

static void
sub_when_for_node_depth(Arena *arena, Node *n, WhenForSub sub, u32 depth)
{
    if (n == nullptr || depth >= MAX_SEMA_DEPTH)
    {
        return;
    }

    if (sub.is_field && n->kind == ND_FIELD && n->lhs != nullptr &&
        n->lhs->kind == ND_IDENT && sub.item_name.len > 0 &&
        str_eq(n->lhs->name, sub.item_name))
    {
        if (str_eq_cstr(n->name, "name"))
        {
            n->kind   = ND_STR;
            n->str    = sub.sf->name;
            n->lhs    = nullptr;
            n->name   = STR_EMPTY;
            n->c_name = STR_EMPTY;
            return;
        }
        if (str_eq_cstr(n->name, "index"))
        {
            make_usize_const_inplace(arena, n, sub.idx_val);
            return;
        }
        if (str_eq_cstr(n->name, "is_pub"))
        {
            n->kind     = ND_BOOL;
            n->bool_val = (sub.sf->vis == VIS_PUB);
            n->lhs      = nullptr;
            n->name     = STR_EMPTY;
            n->c_name   = STR_EMPTY;
            return;
        }
        if (sub.in_when_branch)
        {
            make_compile_error_inplace(
                arena,
                n,
                "field descriptor only supports '.name', '.index', and "
                "'.is_pub'"
            );
            return;
        }
        Diag d = {
            .stage       = DIAG_SEMA,
            .primary     = n->span,
            .primary_msg = "field descriptor only supports '.name', '.index', "
                           "and '.is_pub'",
        };
        diag_emit(&d);
    }

    if (n->kind == ND_IDENT)
    {
        if (sub.item_name.len > 0 && str_eq(n->name, sub.item_name))
        {
            if (sub.is_field)
            {
                if (sub.in_when_branch)
                {
                    make_compile_error_inplace(
                        arena,
                        n,
                        "cannot use compile-time field descriptor as a runtime "
                        "value"
                    );
                    return;
                }
                Diag d = {
                    .stage       = DIAG_SEMA,
                    .primary     = n->span,
                    .primary_msg = "cannot use compile-time field descriptor "
                                   "as a runtime value",
                    .help        = "access '.name', '.index', or '.is_pub'",
                };
                diag_emit(&d);
            }
            n->name   = sub.pack_param_name;
            n->c_name = STR_EMPTY;
            return;
        }
        if (sub.idx_name.len > 0 && str_eq(n->name, sub.idx_name))
        {
            make_usize_const_inplace(arena, n, sub.idx_val);
            return;
        }
        return;
    }

    if (n->kind == ND_BLOCK)
    {
        WhenForSub cur_sub = sub;
        for (Node *s = n->body; s != nullptr; s = s->next)
        {
            if (s->kind == ND_VAR_DECL)
            {
                sub_when_for_type_expr_depth(
                    arena,
                    s->type_expr,
                    cur_sub,
                    depth + 1
                );
                sub_when_for_node_depth(arena, s->init, cur_sub, depth + 1);
                if (cur_sub.item_name.len > 0 &&
                    str_eq(s->name, cur_sub.item_name))
                {
                    cur_sub.item_name = STR_EMPTY;
                }
                if (cur_sub.idx_name.len > 0 &&
                    str_eq(s->name, cur_sub.idx_name))
                {
                    cur_sub.idx_name = STR_EMPTY;
                }
            }
            else
            {
                sub_when_for_node_depth(arena, s, cur_sub, depth + 1);
            }
        }
        return;
    }

    if (n->kind == ND_FOR || n->kind == ND_FOR_RANGE || n->kind == ND_FOR_EACH)
    {
        sub_when_for_node_depth(arena, n->init, sub, depth + 1);
        sub_when_for_node_depth(arena, n->lhs, sub, depth + 1);
        sub_when_for_node_depth(arena, n->rhs, sub, depth + 1);
        sub_when_for_node_depth(arena, n->cond, sub, depth + 1);
        sub_when_for_node_depth(arena, n->step, sub, depth + 1);
        WhenForSub inner = sub;
        if (inner.item_name.len > 0 && (str_eq(n->name, inner.item_name) ||
                                        str_eq(n->idx_name, inner.item_name)))
        {
            inner.item_name = STR_EMPTY;
        }
        if (inner.idx_name.len > 0 && (str_eq(n->name, inner.idx_name) ||
                                       str_eq(n->idx_name, inner.idx_name)))
        {
            inner.idx_name = STR_EMPTY;
        }
        sub_when_for_node_depth(arena, n->body, inner, depth + 1);
        return;
    }

    if (n->kind == ND_CATCH)
    {
        sub_when_for_node_depth(arena, n->lhs, sub, depth + 1);
        WhenForSub inner = sub;
        if (n->name.len > 0)
        {
            if (inner.item_name.len > 0 && str_eq(n->name, inner.item_name))
            {
                inner.item_name = STR_EMPTY;
            }
            if (inner.idx_name.len > 0 && str_eq(n->name, inner.idx_name))
            {
                inner.idx_name = STR_EMPTY;
            }
        }
        sub_when_for_node_depth(arena, n->rhs, inner, depth + 1);
        return;
    }

    if (n->kind == ND_ERRDEFER)
    {
        WhenForSub inner = sub;
        if (n->name.len > 0)
        {
            if (inner.item_name.len > 0 && str_eq(n->name, inner.item_name))
            {
                inner.item_name = STR_EMPTY;
            }
            if (inner.idx_name.len > 0 && str_eq(n->name, inner.idx_name))
            {
                inner.idx_name = STR_EMPTY;
            }
        }
        sub_when_for_node_depth(arena, n->body, inner, depth + 1);
        return;
    }

    if (n->kind == ND_WHEN_FOR)
    {
        sub_when_for_node_depth(arena, n->lhs, sub, depth + 1);
        WhenForSub inner = sub;
        if (inner.item_name.len > 0 && (str_eq(n->name, inner.item_name) ||
                                        str_eq(n->idx_name, inner.item_name)))
        {
            inner.item_name = STR_EMPTY;
        }
        if (inner.idx_name.len > 0 && (str_eq(n->name, inner.idx_name) ||
                                       str_eq(n->idx_name, inner.idx_name)))
        {
            inner.idx_name = STR_EMPTY;
        }
        sub_when_for_node_depth(arena, n->body, inner, depth + 1);
        return;
    }

    if (n->kind == ND_CASE)
    {
        sub_when_for_list_depth(arena, n->args, sub, depth + 1);
        WhenForSub inner = sub;
        if (n->name.len > 0)
        {
            if (inner.item_name.len > 0 && str_eq(n->name, inner.item_name))
            {
                inner.item_name = STR_EMPTY;
            }
            if (inner.idx_name.len > 0 && str_eq(n->name, inner.idx_name))
            {
                inner.idx_name = STR_EMPTY;
            }
        }
        sub_when_for_node_depth(arena, n->body, inner, depth + 1);
        return;
    }

    sub_when_for_node_depth(arena, n->lhs, sub, depth + 1);
    sub_when_for_node_depth(arena, n->rhs, sub, depth + 1);
    sub_when_for_list_depth(arena, n->body, sub, depth + 1);
    sub_when_for_node_depth(arena, n->init, sub, depth + 1);
    sub_when_for_list_depth(arena, n->args, sub, depth + 1);
    sub_when_for_node_depth(arena, n->cond, sub, depth + 1);
    sub_when_for_node_depth(arena, n->step, sub, depth + 1);
    WhenForSub branch_sub = sub;
    if (n->kind == ND_WHEN)
    {
        branch_sub.in_when_branch = true;
    }
    sub_when_for_node_depth(arena, n->then_branch, branch_sub, depth + 1);
    sub_when_for_node_depth(arena, n->else_branch, branch_sub, depth + 1);
    sub_when_for_type_expr_depth(arena, n->type_expr, sub, depth + 1);
}

static void sub_when_for_node(Arena *arena, Node *n, WhenForSub sub)
{
    sub_when_for_node_depth(arena, n, sub, 0);
}

static void analyze_stmt_impl(SemaCtx *ctx, Scope *scope, Node *node);

static void analyze_stmt(SemaCtx *ctx, Scope *scope, Node *node)
{
    if (node == nullptr)
    {
        return;
    }
    if (ctx->stmt_depth >= MAX_SEMA_DEPTH)
    {
        Diag d = {
            .stage       = DIAG_SEMA,
            .primary     = node->span,
            .primary_msg = "statement nesting exceeds maximum depth",
        };
        diag_emit(&d);
    }
    ctx->stmt_depth++;
    analyze_stmt_impl(ctx, scope, node);
    ctx->stmt_depth--;
}

static void analyze_stmt_impl(SemaCtx *ctx, Scope *scope, Node *node)
{
    if (node == nullptr)
    {
        return;
    }

    switch (node->kind)
    {
        case ND_VAR_DECL:
            {
                Type *ty = nullptr;

                if (node->type_expr != nullptr)
                {
                    ty = resolve_type_expr(
                        ctx,
                        node->type_expr,
                        "unknown type",
                        false
                    );
                }

                if (node->init != nullptr)
                {
                    Type *init_ty =
                        analyze_expr_expected(ctx, scope, node->init, ty);

                    if (init_ty->kind == TY_VOID)
                    {
                        Diag d = {
                            .stage       = DIAG_TYPE,
                            .primary     = node->init->span,
                            .primary_msg = "cannot initialize a variable with "
                                           "a 'void' expression",
                            .found       = "void",
                        };
                        diag_emit(&d);
                    }

                    if (node->is_const && !is_const_expr(scope, node->init))
                    {
                        Diag d = {
                            .stage       = DIAG_SEMA,
                            .primary     = node->init->span,
                            .primary_msg = "'const' requires a compile-time "
                                           "constant initializer",
                            .note        = "use 'let' for runtime-initialized "
                                           "immutable bindings",
                        };
                        diag_emit(&d);
                    }

                    if (ty == nullptr)
                    {
                        if (init_ty->kind == TY_C_RAW)
                        {
                            Diag d = {
                                .stage       = DIAG_TYPE,
                                .primary     = node->init->span,
                                .primary_msg = "cannot infer type from 'extern "
                                               "import' C expression",
                                .help        = "add an explicit type "
                                               "annotation (e.g. 'let x: "
                                               "c_int = c.errno;')",
                            };
                            diag_emit(&d);
                        }
                        ty = init_ty;
                    }

                    else
                    {
                        check_init_type(
                            node->init->span,
                            node->span,
                            "variable declared here",
                            ty,
                            node->init,
                            "type mismatch in initializer"
                        );
                    }
                }
                else
                {
                    Diag d = {
                        .stage   = DIAG_SEMA,
                        .primary = node->span,
                        .primary_msg =
                            "variable declaration requires an initializer",
                    };
                    diag_emit(&d);
                }

                if (ty == nullptr || ty == &ty_error)
                {
                    ty = &ty_error;
                }

                check_not_opaque(ty, node->span, "as a variable type");
                node->ty = ty;

                Symbol *sym = arena_push(scope->arena, Symbol);
                bool    init_local_ref =
                    node->init != nullptr &&
                    expr_has_local_provenance(scope, node->init);
                bool init_known_null = !node->is_mut && node->init != nullptr &&
                                       expr_is_known_null(scope, node->init);
                *sym = (Symbol){
                    .name           = node->name,
                    .ty             = ty,
                    .is_mut         = node->is_mut,
                    .is_const       = node->is_const,
                    .is_local_ref   = init_local_ref,
                    .is_known_null  = init_known_null,
                    .from_const_ptr = expr_from_const_ptr(scope, node->init, 0),
                    .span           = node->span,
                    .const_init     = node->is_const ? node->init : nullptr,
                };
                if (node->is_const)
                {
                    if (ty->kind == TY_STR)
                    {
                        sym->has_const_str = eval_const_str(
                            ctx->arena,
                            scope,
                            node->init,
                            &sym->const_str
                        );
                    }
                    else
                    {
                        bool const_ovf     = false;
                        sym->has_const_val = eval_const_int_depth_ex(
                            scope,
                            node->init,
                            &sym->const_val,
                            0,
                            &const_ovf
                        );
                        if (const_ovf)
                        {
                            Diag d = {
                                .stage       = DIAG_SEMA,
                                .primary     = node->init->span,
                                .primary_msg = "constant integer expression "
                                               "overflows target signed type",
                            };
                            diag_emit(&d);
                        }
                    }
                }

                Proc *proc_clash =
                    (Proc *)strmap_get_ptr(&ctx->cur_mod->procs, node->name);
                if (proc_clash != nullptr)
                {
                    Diag d = {
                        .stage         = DIAG_SEMA,
                        .primary       = node->span,
                        .primary_msg   = "variable name conflicts with a "
                                         "procedure",
                        .secondary     = proc_clash->span,
                        .secondary_msg = "procedure defined here",
                    };
                    diag_emit(&d);
                }

                scope_define_or_error(scope, sym);
                if (g_lsp_index != nullptr)
                {
                    Span nsp = span_make(node->name.ptr, (u32)node->name.len);
                    LspEntry *ve = lsp_record_typed(
                        LSP_SYM_VAR,
                        true,
                        false,
                        sym->name,
                        STR_EMPTY,
                        ty_name(sym->ty),
                        nsp,
                        nsp,
                        lsp_fmt_sym_hover(g_lsp_index->arena, sym),
                        STR_EMPTY
                    );
                    if (ve != nullptr)
                    {
                        ve->is_mut   = sym->is_mut;
                        ve->is_const = sym->is_const;
                    }
                }

                break;
            }

        case ND_ASSIGN:
            {
                if (node->lhs == nullptr || node->rhs == nullptr)
                {
                    break;
                }
                Type *lhs_ty = nullptr;
                Span  decl_sp =
                    node->lhs != nullptr ? node->lhs->span : node->span;
                const char *decl_msg = "target here";

                if (node->lhs != nullptr && node->lhs->kind == ND_IDENT)
                {
                    Symbol *sym = scope_lookup(scope, node->lhs->name);
                    if (sym == nullptr)
                    {
                        emit_undeclared_ident_err(
                            ctx,
                            scope,
                            node->lhs->name,
                            node->lhs->span,
                            true
                        );
                    }

                    if (sym->global_entry != nullptr)
                    {
                        check_not_glob_ambiguous(
                            ctx->cur_mod,
                            node->lhs->name,
                            GLOB_NS_GLOBAL,
                            node->lhs->span
                        );
                    }
                    if (!sym->is_mut)
                    {
                        emit_immutable_assign_err(sym, node->lhs->span);
                    }

                    node->lhs->c_name = sym->c_name;
                    node->lhs->ty     = sym->ty;
                    lhs_ty            = sym->ty;
                    decl_sp           = sym->span;
                    decl_msg          = "variable declared here";
                    if (g_lsp_index != nullptr)
                    {
                        LspSymKind sk = sym->global_entry != nullptr
                                            ? LSP_SYM_GLOBAL
                                            : LSP_SYM_VAR;
                        LspEntry  *ae = lsp_record_typed(
                            sk,
                            false,
                            false,
                            sym->name,
                            STR_EMPTY,
                            ty_name(sym->ty),
                            node->lhs->span,
                            span_make(sym->name.ptr, (u32)sym->name.len),
                            lsp_fmt_sym_hover(g_lsp_index->arena, sym),
                            STR_EMPTY
                        );
                        if (ae != nullptr)
                        {
                            ae->is_mut   = sym->is_mut;
                            ae->is_const = sym->is_const;
                        }
                    }
                }

                else if (node->lhs != nullptr)
                {
                    lhs_ty      = analyze_expr(ctx, scope, node->lhs);
                    bool is_mut = false;
                    if (!check_lvalue_mut(
                            scope,
                            node->lhs,
                            &is_mut,
                            &decl_sp,
                            &decl_msg
                        ))
                    {
                        Diag d = {
                            .stage       = DIAG_SEMA,
                            .primary     = node->lhs->span,
                            .primary_msg = "expression is not assignable",
                            .expected    = "a mutable variable, struct field, "
                                           "or dereferenced pointer/reference",
                        };
                        diag_emit(&d);
                    }
                    if (!is_mut)
                    {
                        Diag d = {
                            .stage         = DIAG_SEMA,
                            .primary       = node->lhs->span,
                            .primary_msg   = "cannot assign to immutable value",
                            .secondary     = decl_sp,
                            .secondary_msg = decl_msg,
                        };
                        diag_emit(&d);
                    }
                    if (node->lhs->kind == ND_FIELD &&
                        node->lhs->lhs != nullptr &&
                        node->lhs->lhs->ty != nullptr &&
                        (node->lhs->lhs->ty->kind == TY_STRUCT ||
                         node->lhs->lhs->ty->kind == TY_UNION))
                    {
                        const StructField *sf =
                            ty_find_field(node->lhs->lhs->ty, node->lhs->name);
                        if (sf != nullptr)
                        {
                            check_field_visible(
                                ctx,
                                node->lhs->lhs->ty,
                                sf,
                                node->lhs->span
                            );
                        }
                    }
                }
                else
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->span,
                        .primary_msg = "expression is not assignable",
                    };
                    diag_emit(&d);
                }

                Type *rhs_ty =
                    analyze_expr_expected(ctx, scope, node->rhs, lhs_ty);

                switch (node->assign_op)
                {
                    case ASSIGN_PLAIN:
                        check_init_type(
                            node->rhs->span,
                            decl_sp,
                            decl_msg,
                            lhs_ty,
                            node->rhs,
                            "type mismatch in assignment"
                        );
                        if (node->lhs != nullptr && node->lhs->kind == ND_IDENT)
                        {
                            Symbol *asym = scope_lookup(scope, node->lhs->name);
                            if (asym != nullptr)
                            {
                                asym->from_const_ptr =
                                    expr_from_const_ptr(scope, node->rhs, 0);
                            }
                        }
                        if (node->rhs != nullptr &&
                            expr_has_local_provenance(scope, node->rhs))
                        {
                            if (node->lhs->kind == ND_IDENT)
                            {
                                Symbol *lsym =
                                    scope_lookup(scope, node->lhs->name);
                                if (lsym != nullptr &&
                                    lsym->global_entry != nullptr)
                                {
                                    Diag d = {
                                        .stage       = DIAG_SEMA,
                                        .primary     = node->rhs->span,
                                        .primary_msg = "cannot assign "
                                                       "reference or slice to "
                                                       "local variable into "
                                                       "global variable "
                                                       "(dangling pointer)",
                                    };
                                    diag_emit(&d);
                                }
                                else if (lsym != nullptr)
                                {
                                    lsym->is_local_ref = true;
                                }
                            }
                            else if (!lvalue_is_local_storage(scope, node->lhs))
                            {
                                Diag d = {
                                    .stage       = DIAG_SEMA,
                                    .primary     = node->rhs->span,
                                    .primary_msg = "cannot store reference or "
                                                   "slice to local variable "
                                                   "into escaping location "
                                                   "(dangling pointer)",
                                };
                                diag_emit(&d);
                            }
                            else
                            {
                                Symbol *root =
                                    lvalue_root_local_sym(scope, node->lhs);
                                if (root != nullptr)
                                {
                                    root->is_local_ref = true;
                                }
                            }
                        }
                        else if (ctx->loop_depth == 0 &&
                                 node->lhs->kind == ND_IDENT)
                        {
                            Symbol *lsym = scope_lookup(scope, node->lhs->name);
                            if (lsym != nullptr &&
                                lsym->global_entry == nullptr)
                            {
                                lsym->is_local_ref = false;
                            }
                        }
                        break;

                    case ASSIGN_ADD:
                    case ASSIGN_SUB:
                    case ASSIGN_MUL:
                    case ASSIGN_DIV:
                        if (!ty_is_numeric(lhs_ty))
                        {
                            Diag d = {
                                .stage       = DIAG_TYPE,
                                .primary     = node->span,
                                .primary_msg = "arithmetic compound assignment "
                                               "requires a numeric target",
                                .found       = ty_name(lhs_ty),
                                .expected    = "integer or float type",
                            };
                            diag_emit(&d);
                        }
                        if (node->assign_op == ASSIGN_DIV)
                        {
                            check_div_by_zero(
                                scope,
                                node->lhs,
                                node->rhs,
                                false
                            );
                        }
                        check_init_type(
                            node->rhs->span,
                            decl_sp,
                            decl_msg,
                            lhs_ty,
                            node->rhs,
                            "type mismatch in compound assignment"
                        );
                        break;

                    case ASSIGN_MOD:
                    case ASSIGN_BITAND:
                    case ASSIGN_BITXOR:
                    case ASSIGN_BITOR:
                        if (!ty_is_integer(lhs_ty))
                        {
                            Diag d = {
                                .stage       = DIAG_TYPE,
                                .primary     = node->span,
                                .primary_msg = "modulo/bitwise compound "
                                               "assignment requires an integer "
                                               "target",
                                .found       = ty_name(lhs_ty),
                                .expected    = "integer type",
                            };
                            diag_emit(&d);
                        }
                        if (node->assign_op == ASSIGN_MOD)
                        {
                            check_div_by_zero(
                                scope,
                                node->lhs,
                                node->rhs,
                                true
                            );
                        }
                        check_init_type(
                            node->rhs->span,
                            decl_sp,
                            decl_msg,
                            lhs_ty,
                            node->rhs,
                            "type mismatch in compound assignment"
                        );
                        break;

                    case ASSIGN_SHL:
                    case ASSIGN_SHR:
                        if (!ty_is_integer(lhs_ty) || !ty_is_integer(rhs_ty))
                        {
                            Diag d = {
                                .stage       = DIAG_TYPE,
                                .primary     = node->span,
                                .primary_msg = "shift compound assignment "
                                               "requires integer operands",
                                .found       = !ty_is_integer(lhs_ty)
                                                   ? ty_name(lhs_ty)
                                                   : ty_name(rhs_ty),
                                .expected    = "integer type",
                            };
                            diag_emit(&d);
                        }
                        check_shift_count(scope, lhs_ty, node->rhs);
                        break;
                }

                node->ty = lhs_ty;
                break;
            }

        case ND_RETURN:
            {
                if (ctx->defer_depth > 0)
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->span,
                        .primary_msg = "'return' is not allowed inside 'defer'",
                    };
                    diag_emit(&d);
                }

                Type *ret_ty = ctx->cur_proc->ret_ty;

                if (ty_is_err_union(ret_ty))
                {
                    Type *err_ty = ret_ty->err_ty;
                    Type *ok_ty  = ret_ty->base;

                    if (node->lhs == nullptr)
                    {
                        if (ok_ty->kind != TY_VOID)
                        {
                            Diag d = {
                                .stage       = DIAG_TYPE,
                                .primary     = node->span,
                                .primary_msg = "non-void error union procedure "
                                               "must return a value or error",
                                .secondary   = ctx->cur_proc->span,
                                .secondary_msg = "procedure declared here",
                                .expected      = ty_name(ret_ty),
                            };
                            diag_emit(&d);
                        }
                        break;
                    }

                    // Contextual `.Variant` resolves against both `err_ty`
                    // and `ok_ty` when `ok_ty` is an enum.
                    Type *hint = (ok_ty->kind == TY_VOID) ? err_ty : ok_ty;
                    if (node->lhs->kind == ND_ENUM_LIT &&
                        node->lhs->ty == nullptr)
                    {
                        if (!ty_is_enum(ok_ty))
                        {
                            hint = err_ty;
                        }
                        else
                        {
                            bool in_err =
                                ty_find_variant(err_ty, node->lhs->name) !=
                                nullptr;
                            bool in_ok =
                                ty_find_variant(ok_ty, node->lhs->name) !=
                                nullptr;
                            if (in_err && in_ok)
                            {
                                char msg_buf[160] = {};
                                (void)snprintf(
                                    msg_buf,
                                    sizeof(msg_buf),
                                    "ambiguous variant '." STR_FMT
                                    "' exists in both '%s' and '%s'",
                                    STR_ARG(node->lhs->name),
                                    ty_name(err_ty),
                                    ty_name(ok_ty)
                                );
                                Diag d = {
                                    .stage       = DIAG_SEMA,
                                    .primary     = node->lhs->span,
                                    .primary_msg = msg_buf,
                                    .help        = "qualify explicitly as "
                                                   "'ErrType.Variant' or "
                                                   "'OkType.Variant'",
                                };
                                diag_emit(&d);
                            }
                            hint = in_err ? err_ty : ok_ty;
                        }
                    }
                    Type *val_ty =
                        analyze_expr_expected(ctx, scope, node->lhs, hint);

                    if (expr_has_local_provenance(scope, node->lhs))
                    {
                        Diag d = {
                            .stage       = DIAG_SEMA,
                            .primary     = node->lhs->span,
                            .primary_msg = "cannot return reference or slice "
                                           "to local variable (dangling "
                                           "pointer)",
                        };
                        diag_emit(&d);
                    }

                    if (ty_eq(val_ty, err_ty) || ty_eq(val_ty, ret_ty))
                    {
                        break;
                    }

                    if (ok_ty->kind == TY_VOID)
                    {
                        Diag d = {
                            .stage         = DIAG_TYPE,
                            .primary       = node->lhs->span,
                            .primary_msg   = "expected error value or bare "
                                             "'return;' for E!void procedure",
                            .secondary     = ctx->cur_proc->span,
                            .secondary_msg = "procedure declared here",
                            .found         = ty_name(val_ty),
                            .expected      = ty_name(err_ty),
                        };
                        diag_emit(&d);
                    }
                    check_init_type(
                        node->lhs->span,
                        ctx->cur_proc->span,
                        "procedure declared here",
                        ok_ty,
                        node->lhs,
                        "return type mismatch"
                    );
                    break;
                }

                if (node->lhs == nullptr)
                {
                    if (ret_ty->kind != TY_VOID)
                    {
                        Diag d = {
                            .stage   = DIAG_TYPE,
                            .primary = node->span,
                            .primary_msg =
                                "non-void procedure must return a value",
                            .secondary     = ctx->cur_proc->span,
                            .secondary_msg = "procedure declared here",
                            .expected      = ty_name(ret_ty),
                        };
                        diag_emit(&d);
                    }
                }
                else
                {
                    analyze_expr_expected(ctx, scope, node->lhs, ret_ty);

                    if (ret_ty->kind == TY_VOID)
                    {
                        Diag d = {
                            .stage   = DIAG_TYPE,
                            .primary = node->lhs->span,
                            .primary_msg =
                                "void procedure cannot return a value",
                            .secondary     = ctx->cur_proc->span,
                            .secondary_msg = "procedure declared here",
                        };
                        diag_emit(&d);
                    }
                    check_init_type(
                        node->lhs->span,
                        ctx->cur_proc->span,
                        "procedure declared here",
                        ret_ty,
                        node->lhs,
                        "return type mismatch"
                    );
                    if (expr_has_local_provenance(scope, node->lhs))
                    {
                        Diag d = {
                            .stage       = DIAG_SEMA,
                            .primary     = node->lhs->span,
                            .primary_msg = "cannot return reference or slice "
                                           "to local variable (dangling "
                                           "pointer)",
                        };
                        diag_emit(&d);
                    }
                }
                break;
            }

        case ND_EXPR_STMT:
            {
                if (node->lhs != nullptr)
                {
                    Type *expr_ty = analyze_expr(ctx, scope, node->lhs);
                    if (ty_is_err_union(expr_ty))
                    {
                        Diag d = {
                            .stage       = DIAG_SEMA,
                            .primary     = node->lhs->span,
                            .primary_msg = "error union value must be handled",
                            .found       = ty_name(expr_ty),
                            .help        = "handle with 'try', 'catch', or "
                                           "assign to a variable",
                        };
                        diag_emit(&d);
                    }
                }
                break;
            }

        case ND_BLOCK:
            {
                Scope child = scope_create(ctx->arena, scope);
                analyze_block_stmts(ctx, &child, node);
                break;
            }

        case ND_IF:
            {
                check_condition(ctx, scope, node->cond, "if");
                LocalRefSnap snap_before =
                    local_ref_snapshot(ctx->arena, scope);
                analyze_stmt(ctx, scope, node->then_branch);
                bool then_ret = stmt_always_returns(node->then_branch);
                if (node->else_branch != nullptr)
                {
                    LocalRefSnap snap_then =
                        local_ref_snapshot(ctx->arena, scope);
                    local_ref_restore(snap_before);
                    analyze_stmt(ctx, scope, node->else_branch);
                    bool else_ret = stmt_always_returns(node->else_branch);
                    if (else_ret && !then_ret)
                    {
                        local_ref_restore(snap_then);
                    }
                    else if (!then_ret && !else_ret)
                    {
                        local_ref_join_from(snap_then);
                    }
                }
                else if (then_ret)
                {
                    local_ref_restore(snap_before);
                }
                else
                {
                    local_ref_join_from(snap_before);
                }
                break;
            }

        case ND_WHEN:
            {
                Node *cur    = node;
                Node *chosen = nullptr;
                while (cur != nullptr)
                {
                    if (cur->kind == ND_WHEN)
                    {
                        Type *cty = analyze_expr(ctx, scope, cur->cond);
                        if (cty->kind != TY_BOOL)
                        {
                            Diag d = {
                                .stage       = DIAG_TYPE,
                                .primary     = cur->cond->span,
                                .primary_msg = "'when' condition must be a "
                                               "bool",
                                .found       = ty_name(cty),
                                .expected    = "bool",
                            };
                            diag_emit(&d);
                        }
                        i64 cval = 0;
                        if (!is_const_expr(scope, cur->cond) ||
                            !eval_const_int(scope, cur->cond, &cval))
                        {
                            Diag d = {
                                .stage       = DIAG_SEMA,
                                .primary     = cur->cond->span,
                                .primary_msg = "'when' condition must be a "
                                               "compile-time constant",
                            };
                            diag_emit(&d);
                        }
                        if (cval != 0)
                        {
                            chosen = cur->then_branch;
                            break;
                        }
                        cur = cur->else_branch;
                    }
                    else
                    {
                        chosen = cur;
                        break;
                    }
                }

                node->then_branch = chosen;
                node->else_branch = nullptr;
                if (chosen != nullptr)
                {
                    analyze_stmt(ctx, scope, chosen);
                }
                break;
            }

        case ND_WHEN_FOR:
            {
                Node  out_head = {};
                Node *out_cur  = &out_head;

                if (node->body == nullptr)
                {
                    break;
                }

                if (node->lhs != nullptr && node->lhs->kind == ND_IDENT &&
                    scope_lookup(scope, node->lhs->name) == nullptr)
                {
                    const GenBind *pb = gen_env_lookup_pack_param(
                        ctx->gen_env,
                        node->lhs->name
                    );
                    if (pb != nullptr)
                    {
                        for (usize pi = 0; pi < pb->pack_len; pi++)
                        {
                            if (ctx->when_for_stmts >= MAX_WHEN_FOR_STMTS)
                            {
                                Diag d = {
                                    .stage   = DIAG_SEMA,
                                    .primary = node->span,
                                    .primary_msg =
                                        "maximum 'when for' unrolled "
                                        "statement limit exceeded",
                                };
                                diag_emit(&d);
                            }
                            ctx->when_for_stmts++;
                            Node *iter_body =
                                clone_node(ctx->arena, node->body);
                            WhenForSub sub = {
                                .is_field        = false,
                                .item_name       = node->name,
                                .pack_param_name = pb->pack_names[pi],
                                .sf              = nullptr,
                                .idx_name        = node->idx_name,
                                .idx_val         = pi,
                            };
                            sub_when_for_node(ctx->arena, iter_body, sub);
                            iter_body->next = nullptr;
                            out_cur = out_cur->next = iter_body;
                        }
                        node->kind = ND_BLOCK;
                        node->body = out_head.next;
                        node->lhs  = nullptr;
                        analyze_stmt(ctx, scope, node);
                        break;
                    }
                }

                if (node->lhs != nullptr && node->lhs->kind == ND_BUILTIN &&
                    node->lhs->builtin == BLT_FIELDS_OF)
                {
                    Type *t = resolve_type_expr(
                        ctx,
                        node->lhs->type_expr,
                        "unknown type in @fields_of",
                        false
                    );
                    if (t->kind != TY_STRUCT)
                    {
                        Diag d = {
                            .stage       = DIAG_TYPE,
                            .primary     = node->lhs->span,
                            .primary_msg = "@fields_of() requires a struct "
                                           "type",
                            .found       = ty_name(t),
                        };
                        diag_emit(&d);
                    }
                    check_not_opaque(t, node->lhs->span, "for @fields_of()");
                    ensure_type_layout_resolved(ctx, t);
                    usize fi = 0;
                    for (const StructField *sf = t->fields; sf != nullptr;
                         sf                    = sf->next)
                    {
                        if (!field_is_visible(ctx, t, sf))
                        {
                            continue;
                        }
                        if (ctx->when_for_stmts >= MAX_WHEN_FOR_STMTS)
                        {
                            Diag d = {
                                .stage       = DIAG_SEMA,
                                .primary     = node->span,
                                .primary_msg = "maximum 'when for' unrolled "
                                               "statement limit exceeded",
                            };
                            diag_emit(&d);
                        }
                        ctx->when_for_stmts++;
                        Node *iter_body = clone_node(ctx->arena, node->body);
                        WhenForSub sub  = {
                             .is_field        = true,
                             .item_name       = node->name,
                             .pack_param_name = STR_EMPTY,
                             .sf              = sf,
                             .idx_name        = node->idx_name,
                             .idx_val         = fi,
                        };
                        sub_when_for_node(ctx->arena, iter_body, sub);
                        iter_body->next = nullptr;
                        out_cur = out_cur->next = iter_body;
                        fi++;
                    }
                    node->kind = ND_BLOCK;
                    node->body = out_head.next;
                    node->lhs  = nullptr;
                    analyze_stmt(ctx, scope, node);
                    break;
                }

                Diag d = {
                    .stage = DIAG_SEMA,
                    .primary =
                        node->lhs != nullptr ? node->lhs->span : node->span,
                    .primary_msg = "'when for' iterable must be a variadic "
                                   "generic pack parameter or '@fields_of($T)'",
                };
                diag_emit(&d);
                break;
            }

        case ND_WHILE:
            {
                check_condition(ctx, scope, node->cond, "while");
                LocalRefSnap loop_before =
                    local_ref_snapshot(ctx->arena, scope);
                push_loop(ctx, node);
                analyze_stmt(ctx, scope, node->body);
                if (local_ref_any_grew(loop_before))
                {
                    check_loop_carried_escapes(scope, node->body);
                }
                pop_loop(ctx, node);
                break;
            }

        case ND_LOOP:
            {
                LocalRefSnap loop_before =
                    local_ref_snapshot(ctx->arena, scope);
                push_loop(ctx, node);
                analyze_stmt(ctx, scope, node->body);
                if (local_ref_any_grew(loop_before))
                {
                    check_loop_carried_escapes(scope, node->body);
                }
                pop_loop(ctx, node);
                break;
            }

        case ND_FOR:
            {
                Scope loop_scope = scope_create(ctx->arena, scope);

                if (node->init != nullptr)
                {
                    analyze_stmt(ctx, &loop_scope, node->init);
                }
                if (node->cond != nullptr)
                {
                    check_condition(ctx, &loop_scope, node->cond, "for");
                }
                LocalRefSnap loop_before =
                    local_ref_snapshot(ctx->arena, &loop_scope);
                push_loop(ctx, node);
                if (node->step != nullptr)
                {
                    analyze_stmt(ctx, &loop_scope, node->step);
                }
                analyze_block_stmts(ctx, &loop_scope, node->body);
                if (local_ref_any_grew(loop_before))
                {
                    check_loop_carried_escapes(&loop_scope, node->body);
                    if (node->step != nullptr)
                    {
                        check_loop_carried_escapes(&loop_scope, node->step);
                    }
                }
                pop_loop(ctx, node);
                break;
            }

        case ND_FOR_RANGE:
            {
                if (node->lhs == nullptr || node->rhs == nullptr)
                {
                    break;
                }
                Type *lo_ty = analyze_expr(ctx, scope, node->lhs);
                Type *hi_ty = analyze_expr(ctx, scope, node->rhs);

                if (!ty_is_integer(lo_ty) || !ty_is_integer(hi_ty))
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "range bounds must be integers",
                        .found       = !ty_is_integer(lo_ty) ? ty_name(lo_ty)
                                                             : ty_name(hi_ty),
                        .expected    = "integer type",
                    };
                    diag_emit(&d);
                }

                adopt_numeric_literal_type(
                    node->lhs,
                    &lo_ty,
                    node->rhs,
                    &hi_ty
                );

                if (!ty_eq(lo_ty, hi_ty))
                {
                    char help_buf[96] = {};
                    (void)snprintf(
                        help_buf,
                        sizeof(help_buf),
                        "convert explicitly with '@cast(%s, ...)'",
                        ty_name(lo_ty)
                    );
                    Diag d = {
                        .stage         = DIAG_TYPE,
                        .title         = "range bounds have mismatched types",
                        .primary       = node->rhs->span,
                        .primary_msg   = "does not match range start type",
                        .secondary     = node->lhs->span,
                        .secondary_msg = "range start has this type",
                        .found         = ty_name(hi_ty),
                        .expected      = ty_name(lo_ty),
                        .help          = help_buf,
                    };
                    diag_emit(&d);
                }

                node->ty = lo_ty;

                Scope loop_scope = scope_create(ctx->arena, scope);
                if (!str_eq_cstr(node->name, "_"))
                {
                    Proc *proc_clash = (Proc *)
                        strmap_get_ptr(&ctx->cur_mod->procs, node->name);
                    if (proc_clash != nullptr)
                    {
                        Diag d = {
                            .stage         = DIAG_SEMA,
                            .primary       = node->annot_span,
                            .primary_msg   = "loop capture conflicts with a "
                                             "procedure",
                            .secondary     = proc_clash->span,
                            .secondary_msg = "procedure defined here",
                        };
                        diag_emit(&d);
                    }

                    Symbol *sym = arena_push(loop_scope.arena, Symbol);
                    *sym        = (Symbol){
                               .name     = node->name,
                               .ty       = lo_ty,
                               .is_mut   = false,
                               .is_const = false,
                               .span     = node->annot_span,
                    };
                    scope_define_or_error(&loop_scope, sym);
                    if (g_lsp_index != nullptr)
                    {
                        Span csp =
                            span_make(node->name.ptr, (u32)node->name.len);
                        LspEntry *ce = lsp_record_typed(
                            LSP_SYM_VAR,
                            true,
                            false,
                            sym->name,
                            STR_EMPTY,
                            ty_name(sym->ty),
                            csp,
                            csp,
                            lsp_fmt_sym_hover(g_lsp_index->arena, sym),
                            STR_EMPTY
                        );
                        if (ce != nullptr)
                        {
                            ce->is_capture = true;
                            lsp_set_capture_scope(ce, csp, node->body->span);
                        }
                    }
                }

                LocalRefSnap loop_before =
                    local_ref_snapshot(ctx->arena, &loop_scope);
                push_loop(ctx, node);
                analyze_block_stmts(ctx, &loop_scope, node->body);
                if (local_ref_any_grew(loop_before))
                {
                    check_loop_carried_escapes(&loop_scope, node->body);
                }
                pop_loop(ctx, node);
                break;
            }

        case ND_FOR_EACH:
            {
                if (node->lhs == nullptr)
                {
                    break;
                }
                Type *col_ty  = analyze_expr(ctx, scope, node->lhs);
                Type *elem_ty = nullptr;

                if (col_ty->kind == TY_ARRAY || col_ty->kind == TY_SLICE)
                {
                    elem_ty = col_ty->base;
                }
                else if (col_ty->kind == TY_STR)
                {
                    elem_ty = &ty_u8;
                }
                else
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->lhs->span,
                        .primary_msg = "cannot iterate over this type with "
                                       "'for'",
                        .found       = ty_name(col_ty),
                        .expected    = "[N]T, []T, []mut T, or str",
                    };
                    diag_emit(&d);
                }

                node->ty = elem_ty;

                Scope loop_scope = scope_create(ctx->arena, scope);
                if (!str_eq_cstr(node->name, "_"))
                {
                    Proc *proc_clash = (Proc *)
                        strmap_get_ptr(&ctx->cur_mod->procs, node->name);
                    if (proc_clash != nullptr)
                    {
                        Diag d = {
                            .stage         = DIAG_SEMA,
                            .primary       = node->annot_span,
                            .primary_msg   = "loop capture conflicts with a "
                                             "procedure",
                            .secondary     = proc_clash->span,
                            .secondary_msg = "procedure defined here",
                        };
                        diag_emit(&d);
                    }

                    Symbol *sym = arena_push(loop_scope.arena, Symbol);
                    *sym        = (Symbol){
                               .name     = node->name,
                               .ty       = elem_ty,
                               .is_mut   = false,
                               .is_const = false,
                               .span     = node->annot_span,
                    };
                    scope_define_or_error(&loop_scope, sym);
                    if (g_lsp_index != nullptr)
                    {
                        Span csp =
                            span_make(node->name.ptr, (u32)node->name.len);
                        LspEntry *ce = lsp_record_typed(
                            LSP_SYM_VAR,
                            true,
                            false,
                            sym->name,
                            STR_EMPTY,
                            ty_name(sym->ty),
                            csp,
                            csp,
                            lsp_fmt_sym_hover(g_lsp_index->arena, sym),
                            STR_EMPTY
                        );
                        if (ce != nullptr)
                        {
                            ce->is_capture = true;
                            lsp_set_capture_scope(ce, csp, node->body->span);
                        }
                    }
                }

                LocalRefSnap loop_before =
                    local_ref_snapshot(ctx->arena, &loop_scope);
                push_loop(ctx, node);
                analyze_block_stmts(ctx, &loop_scope, node->body);
                if (local_ref_any_grew(loop_before))
                {
                    check_loop_carried_escapes(&loop_scope, node->body);
                }
                pop_loop(ctx, node);
                break;
            }

        case ND_SWITCH:
            {
                if (node->cond == nullptr)
                {
                    break;
                }
                Type *scrut_ty = analyze_expr(ctx, scope, node->cond);
                if (!ty_is_integer(scrut_ty) && scrut_ty->kind != TY_BOOL &&
                    scrut_ty->kind != TY_ENUM)
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->cond->span,
                        .primary_msg = "switch expression must be an integer, "
                                       "char, bool, or enum",
                        .found       = ty_name(scrut_ty),
                        .expected    = "integer, char, bool, or enum",
                    };
                    diag_emit(&d);
                }

                node->ty = scrut_ty;

                typedef struct SeenCase SeenCase;

                struct SeenCase
                {
                    SeenCase *next;
                    i64       val;
                    Span      span;
                };

                SeenCase *seen_cases  = nullptr;
                Node     *default_arm = nullptr;

                ctx->switch_depth++;
                LocalRefSnap sw_before = local_ref_snapshot(ctx->arena, scope);
                LocalRefSnap sw_accum  = local_ref_snapshot(ctx->arena, scope);
                local_ref_clear_all(sw_accum);

                for (Node *arm = node->body; arm != nullptr; arm = arm->next)
                {
                    if (default_arm != nullptr)
                    {
                        Diag d = {
                            .stage         = DIAG_SEMA,
                            .primary       = arm->span,
                            .primary_msg   = arm->is_default
                                                 ? "duplicate 'else' arm in "
                                                   "'switch'"
                                                 : "arm cannot appear after "
                                                   "'else' in 'switch'",
                            .secondary     = default_arm->span,
                            .secondary_msg = "'else' arm defined here",
                            .help = "place a single 'else =>' arm last in "
                                    "'switch'",
                        };
                        diag_emit(&d);
                    }

                    if (arm->is_default)
                    {
                        default_arm = arm;
                    }
                    else
                    {
                        for (Node *v = arm->args; v != nullptr; v = v->next)
                        {
                            analyze_expr_expected(ctx, scope, v, scrut_ty);

                            if (!is_const_expr(scope, v))
                            {
                                Diag d = {
                                    .stage   = DIAG_SEMA,
                                    .primary = v->span,
                                    .primary_msg =
                                        "switch case value must be a "
                                        "compile-time constant",
                                };
                                diag_emit(&d);
                            }

                            check_init_type(
                                v->span,
                                node->cond->span,
                                "switch expression here",
                                scrut_ty,
                                v,
                                "switch case type mismatch"
                            );

                            i64 cval = 0;
                            if (eval_const_int(scope, v, &cval))
                            {
                                for (SeenCase *sc = seen_cases; sc != nullptr;
                                     sc           = sc->next)
                                {
                                    if (sc->val == cval)
                                    {
                                        Diag d = {
                                            .stage         = DIAG_SEMA,
                                            .primary       = v->span,
                                            .primary_msg   = "duplicate case "
                                                             "value in 'switch'",
                                            .secondary     = sc->span,
                                            .secondary_msg = "first matched "
                                                             "here",
                                        };
                                        diag_emit(&d);
                                    }
                                }

                                SeenCase *sc = arena_push(ctx->arena, SeenCase);
                                *sc          = (SeenCase){
                                             .next = seen_cases,
                                             .val  = cval,
                                             .span = v->span,
                                };
                                seen_cases = sc;
                            }
                            else
                            {
                                Diag d = {
                                    .stage   = DIAG_SEMA,
                                    .primary = v->span,
                                    .primary_msg =
                                        "switch case value could not be "
                                        "evaluated as a compile-time integer "
                                        "constant",
                                };
                                diag_emit(&d);
                            }
                        }
                    }

                    local_ref_restore(sw_before);
                    if (arm->body == nullptr)
                    {
                        local_ref_accum_current(&sw_accum);
                        continue;
                    }
                    if (arm->body->kind == ND_BLOCK)
                    {
                        analyze_stmt(ctx, scope, arm->body);
                    }
                    else
                    {
                        Scope arm_scope = scope_create(ctx->arena, scope);
                        analyze_stmt(ctx, &arm_scope, arm->body);
                    }
                    if (!stmt_always_returns(arm->body))
                    {
                        local_ref_accum_current(&sw_accum);
                    }
                }

                ctx->switch_depth--;

                if (default_arm != nullptr)
                {
                    node->is_exhaustive = true;
                }
                else if (scrut_ty->kind == TY_BOOL)
                {
                    bool has_false = false;
                    bool has_true  = false;
                    for (SeenCase *sc = seen_cases; sc != nullptr;
                         sc           = sc->next)
                    {
                        if (sc->val == 0)
                        {
                            has_false = true;
                        }
                        else if (sc->val == 1)
                        {
                            has_true = true;
                        }
                    }
                    if (!has_false || !has_true)
                    {
                        const char *missing      = (!has_true && !has_false)
                                                       ? "'true', 'false'"
                                                   : !has_true ? "'true'"
                                                               : "'false'";
                        char        msg_buf[128] = {};
                        (void)snprintf(
                            msg_buf,
                            sizeof(msg_buf),
                            "non-exhaustive switch on 'bool': missing %s",
                            missing
                        );
                        Diag d = {
                            .stage       = DIAG_SEMA,
                            .primary     = node->span,
                            .primary_msg = msg_buf,
                            .help        = "handle all cases or add an "
                                           "'else =>' arm",
                        };
                        diag_emit(&d);
                    }
                    node->is_exhaustive = true;
                }
                else if (scrut_ty->kind == TY_ENUM)
                {
                    StrBuilder msb      = sb_init(ctx->arena);
                    usize      miss_cnt = 0;
                    for (const EnumVariant *ev = scrut_ty->variants;
                         ev != nullptr;
                         ev = ev->next)
                    {
                        bool covered = false;
                        for (SeenCase *sc = seen_cases; sc != nullptr;
                             sc           = sc->next)
                        {
                            if (sc->val == ev->val)
                            {
                                covered = true;
                                break;
                            }
                        }
                        if (!covered)
                        {
                            if (miss_cnt > 0)
                            {
                                sb_append_cstr(&msb, ", ");
                            }
                            if (miss_cnt < 5)
                            {
                                sb_append_char(&msb, '.');
                                sb_append_str(&msb, ev->name);
                            }
                            else if (miss_cnt == 5)
                            {
                                sb_append_cstr(&msb, "...");
                            }
                            miss_cnt++;
                        }
                    }
                    if (miss_cnt > 0)
                    {
                        Str  miss_str     = sb_as_str(&msb);
                        char msg_buf[256] = {};
                        (void)snprintf(
                            msg_buf,
                            sizeof(msg_buf),
                            "non-exhaustive switch on enum '%s': "
                            "missing " STR_FMT,
                            ty_name(scrut_ty),
                            STR_ARG(miss_str)
                        );
                        Diag d = {
                            .stage       = DIAG_SEMA,
                            .primary     = node->span,
                            .primary_msg = msg_buf,
                            .help        = "handle the missing variant(s) or "
                                           "add an 'else =>' arm",
                        };
                        diag_emit(&d);
                    }
                    node->is_exhaustive = true;
                }
                if (default_arm != nullptr || node->is_exhaustive)
                {
                    local_ref_restore(sw_accum);
                }
                else
                {
                    local_ref_restore(sw_before);
                    local_ref_join_from(sw_accum);
                }
                break;
            }

        case ND_BREAK:
            {
                if (ctx->loop_depth == 0)
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->span,
                        .primary_msg = "'break' outside of loop",
                        .note        = ctx->switch_depth > 0
                                           ? "switch arms do not fall through "
                                             "in Tinoc; 'break' only exits an "
                                             "enclosing loop"
                                           : nullptr,
                    };
                    diag_emit(&d);
                }

                LoopInfo *top  = &ctx->loop_stack[ctx->loop_depth - 1];
                top->has_break = true;

                if (ctx->switch_depth > top->switch_depth)
                {
                    if (top->node->break_label_id == 0)
                    {
                        top->node->break_label_id = ++ctx->next_label_id;
                    }
                    node->break_label_id = top->node->break_label_id;
                }
                break;
            }

        case ND_CONTINUE:
            {
                if (ctx->loop_depth == 0)
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->span,
                        .primary_msg = "'continue' outside of loop",
                        .note        = ctx->defer_depth > 0
                                           ? "cannot 'continue' out of a 'defer' block"
                                           : nullptr,
                    };
                    diag_emit(&d);
                }
                break;
            }

        case ND_DEFER:
            {
                u32      saved_loop   = ctx->loop_depth;
                u32      saved_switch = ctx->switch_depth;
                LoopInfo saved_loops[MAX_LOOP_DEPTH];
                if (saved_loop > 0)
                {
                    memcpy(
                        saved_loops,
                        ctx->loop_stack,
                        saved_loop * sizeof(LoopInfo)
                    );
                }
                ctx->loop_depth   = 0;
                ctx->switch_depth = 0;
                ctx->defer_depth++;

                if (node->body == nullptr)
                {
                    ctx->defer_depth--;
                    ctx->loop_depth   = saved_loop;
                    ctx->switch_depth = saved_switch;
                    if (saved_loop > 0)
                    {
                        memcpy(
                            ctx->loop_stack,
                            saved_loops,
                            saved_loop * sizeof(LoopInfo)
                        );
                    }
                    break;
                }
                if (node->body->kind == ND_BLOCK)
                {
                    analyze_stmt(ctx, scope, node->body);
                }
                else
                {
                    Scope child = scope_create(ctx->arena, scope);
                    analyze_stmt(ctx, &child, node->body);
                }

                ctx->defer_depth--;
                ctx->loop_depth   = saved_loop;
                ctx->switch_depth = saved_switch;
                if (saved_loop > 0)
                {
                    memcpy(
                        ctx->loop_stack,
                        saved_loops,
                        saved_loop * sizeof(LoopInfo)
                    );
                }
                break;
            }

        case ND_ERRDEFER:
            {
                if (node->body == nullptr)
                {
                    break;
                }
                if (ctx->cur_proc == nullptr ||
                    !ty_is_err_union(ctx->cur_proc->ret_ty))
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->span,
                        .primary_msg = "'errdefer' can only be used inside a "
                                       "procedure returning an error union",
                    };
                    diag_emit(&d);
                }

                u32      saved_loop   = ctx->loop_depth;
                u32      saved_switch = ctx->switch_depth;
                LoopInfo saved_loops[MAX_LOOP_DEPTH];
                if (saved_loop > 0)
                {
                    memcpy(
                        saved_loops,
                        ctx->loop_stack,
                        saved_loop * sizeof(LoopInfo)
                    );
                }
                ctx->loop_depth   = 0;
                ctx->switch_depth = 0;
                ctx->defer_depth++;

                Scope child = scope_create(ctx->arena, scope);
                if (node->name.len > 0 && !str_eq_cstr(node->name, "_"))
                {
                    Symbol *sym = arena_push(child.arena, Symbol);
                    *sym        = (Symbol){
                               .name     = node->name,
                               .ty       = ctx->cur_proc->ret_ty->err_ty,
                               .is_mut   = false,
                               .is_const = false,
                               .span     = node->annot_span,
                    };
                    scope_define_or_error(&child, sym);
                    if (g_lsp_index != nullptr)
                    {
                        Span csp =
                            span_make(node->name.ptr, (u32)node->name.len);
                        LspEntry *ce = lsp_record_typed(
                            LSP_SYM_VAR,
                            true,
                            false,
                            sym->name,
                            STR_EMPTY,
                            ty_name(sym->ty),
                            csp,
                            csp,
                            lsp_fmt_sym_hover(g_lsp_index->arena, sym),
                            STR_EMPTY
                        );
                        if (ce != nullptr)
                        {
                            ce->is_capture = true;
                            lsp_set_capture_scope(ce, csp, node->body->span);
                        }
                    }
                }

                if (node->body->kind == ND_BLOCK)
                {
                    analyze_block_stmts(ctx, &child, node->body);
                }
                else
                {
                    analyze_stmt(ctx, &child, node->body);
                }

                ctx->defer_depth--;
                ctx->loop_depth   = saved_loop;
                ctx->switch_depth = saved_switch;
                if (saved_loop > 0)
                {
                    memcpy(
                        ctx->loop_stack,
                        saved_loops,
                        saved_loop * sizeof(LoopInfo)
                    );
                }
                break;
            }

        default:
            break;
    }
}

// Resolves a single top-level global via 3-state DFS, detecting cycles and
// appending each resolved declaration in post-order for valid C emission.
static void
resolve_global_impl(SemaCtx *ctx, GlobalEntry *entry, Span ref_span);

static void resolve_global(SemaCtx *ctx, GlobalEntry *entry, Span ref_span)
{
    if (entry == nullptr)
    {
        return;
    }
    if (ctx->global_res_depth >= MAX_SEMA_DEPTH)
    {
        Diag d = {
            .stage       = DIAG_SEMA,
            .primary     = ref_span,
            .primary_msg = "global resolution exceeds maximum depth",
            .secondary = entry->decl != nullptr ? entry->decl->span : ref_span,
            .secondary_msg = "global declared here",
        };
        diag_emit(&d);
    }
    ctx->global_res_depth++;
    resolve_global_impl(ctx, entry, ref_span);
    ctx->global_res_depth--;
}

static void resolve_global_impl(SemaCtx *ctx, GlobalEntry *entry, Span ref_span)
{
    if (entry->state == RES_RESOLVED)
    {
        return;
    }

    if (entry->state == RES_VISITING)
    {
        Diag d = {
            .stage         = DIAG_SEMA,
            .primary       = ref_span,
            .primary_msg   = "cyclic dependency in global initializer",
            .secondary     = entry->decl->span,
            .secondary_msg = "dependency cycle starts here",
        };
        diag_emit(&d);
    }

    if (entry->decl->gen_params != nullptr)
    {
        if (g_lsp_index != nullptr)
        {
            Span nsp =
                span_make(entry->decl->name.ptr, (u32)entry->decl->name.len);
            LspEntry *ge = lsp_mark_pkg(
                lsp_record_typed(
                    LSP_SYM_GLOBAL,
                    true,
                    entry->decl->vis != VIS_PRIVATE,
                    entry->decl->name,
                    STR_EMPTY,
                    "bool",
                    nsp,
                    nsp,
                    lsp_fmt_generic_const_hover(
                        g_lsp_index->arena,
                        entry->decl
                    ),
                    entry->decl->doc
                ),
                entry->decl->vis
            );
            if (ge != nullptr)
            {
                ge->is_const = true;
            }
            lsp_record_gen_params(entry->decl->gen_params);
        }
        entry->state = RES_RESOLVED;
        return;
    }

    entry->state       = RES_VISITING;
    ModInfo *saved_mod = ctx->cur_mod;
    ctx->cur_mod       = entry->owner;

    Node *decl = entry->decl;
    Type *ty   = nullptr;

    if (decl->type_expr != nullptr)
    {
        ty = resolve_type_expr(ctx, decl->type_expr, "unknown type", false);
    }

    if (decl->is_extern)
    {
        check_not_opaque(ty, decl->span, "as an extern variable type");
        decl->ty       = ty;
        entry->sym->ty = ty;
        if (g_lsp_index != nullptr)
        {
            Span      nsp = span_make(decl->name.ptr, (u32)decl->name.len);
            LspEntry *ge  = lsp_mark_pkg(
                lsp_record_typed(
                    LSP_SYM_GLOBAL,
                    true,
                    decl->vis != VIS_PRIVATE,
                    entry->sym->name,
                    STR_EMPTY,
                    ty_name(entry->sym->ty),
                    nsp,
                    nsp,
                    lsp_fmt_sym_hover(g_lsp_index->arena, entry->sym),
                    decl->doc
                ),
                decl->vis
            );
            if (ge != nullptr)
            {
                ge->is_mut   = entry->sym->is_mut;
                ge->is_const = entry->sym->is_const;
            }
        }

        entry->state = RES_RESOLVED;
        ctx->cur_mod = saved_mod;

        decl->next = nullptr;
        if (ctx->resolved_tail == nullptr)
        {
            ctx->resolved_head = decl;
            ctx->resolved_tail = decl;
        }
        else
        {
            ctx->resolved_tail->next = decl;
            ctx->resolved_tail       = decl;
        }
        return;
    }

    if (decl->init == nullptr)
    {
        Diag d = {
            .stage       = DIAG_SEMA,
            .primary     = decl->span,
            .primary_msg = "top-level declaration requires an initializer",
        };
        diag_emit(&d);
    }

    Type *init_ty =
        analyze_expr_expected(ctx, &entry->owner->scope, decl->init, ty);

    if (init_ty->kind == TY_VOID)
    {
        Diag d = {
            .stage   = DIAG_TYPE,
            .primary = decl->init->span,
            .primary_msg =
                "cannot initialize a global with a 'void' expression",
            .found = "void",
        };
        diag_emit(&d);
    }

    if (!is_const_expr(&entry->owner->scope, decl->init))
    {
        Diag d = {
            .stage   = DIAG_SEMA,
            .primary = decl->init->span,
            .primary_msg =
                "top-level initializer must be a compile-time constant",
            .note = "top-level 'const' and 'mut' cannot depend on 'mut' "
                    "globals, procedure calls, or non-scalar globals",
        };
        diag_emit(&d);
    }

    if (ty == nullptr)
    {
        ty = init_ty;
    }
    else
    {
        check_init_type(
            decl->init->span,
            decl->span,
            "global declared here",
            ty,
            decl->init,
            "type mismatch in global initializer"
        );
    }

    decl->ty               = ty;
    entry->sym->ty         = ty;
    entry->sym->const_init = decl->is_const ? decl->init : nullptr;
    if (decl->is_const)
    {
        if (ty->kind == TY_STR)
        {
            entry->sym->has_const_str = eval_const_str(
                ctx->arena,
                &entry->owner->scope,
                decl->init,
                &entry->sym->const_str
            );
        }
        else
        {
            bool const_ovf            = false;
            entry->sym->has_const_val = eval_const_int_depth_ex(
                &entry->owner->scope,
                decl->init,
                &entry->sym->const_val,
                0,
                &const_ovf
            );
            if (const_ovf)
            {
                Diag d = {
                    .stage       = DIAG_SEMA,
                    .primary     = decl->init->span,
                    .primary_msg = "constant integer expression overflows "
                                   "target signed type",
                };
                diag_emit(&d);
            }
        }
    }

    if (g_lsp_index != nullptr)
    {
        Span      nsp = span_make(decl->name.ptr, (u32)decl->name.len);
        LspEntry *ge  = lsp_mark_pkg(
            lsp_record_typed(
                LSP_SYM_GLOBAL,
                true,
                decl->vis != VIS_PRIVATE,
                entry->sym->name,
                STR_EMPTY,
                ty_name(entry->sym->ty),
                nsp,
                nsp,
                lsp_fmt_sym_hover(g_lsp_index->arena, entry->sym),
                decl->doc
            ),
            decl->vis
        );
        if (ge != nullptr)
        {
            ge->is_mut   = entry->sym->is_mut;
            ge->is_const = entry->sym->is_const;
        }
    }

    entry->state = RES_RESOLVED;

    ctx->cur_mod = saved_mod;

    // Append in post-order so dependencies are always emitted before
    // dependents.
    decl->next = nullptr;
    if (ctx->resolved_tail == nullptr)
    {
        ctx->resolved_head = decl;
        ctx->resolved_tail = decl;
    }
    else
    {
        ctx->resolved_tail->next = decl;
        ctx->resolved_tail       = decl;
    }
}

typedef enum
{
    TAG_TARGET_PROC = 0,
    TAG_TARGET_STRUCT,
    TAG_TARGET_GLOBAL,
    TAG_TARGET_OTHER,
} TagTarget;

static void validate_tags(const Tag *tags, TagTarget target, bool is_main)
{
    for (const Tag *t = tags; t != nullptr; t = t->next)
    {
        switch (t->kind)
        {
            case TAG_ALIGN:
                if (target != TAG_TARGET_STRUCT)
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = t->span,
                        .primary_msg = "'#align' is only valid on struct "
                                       "declarations",
                    };
                    diag_emit(&d);
                }
                if (!is_power_of_two((usize)t->int_val) ||
                    t->int_val > (1ULL << 28))
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = t->span,
                        .primary_msg = "'#align' value must be a power of two "
                                       "(1..268435456)",
                    };
                    diag_emit(&d);
                }
                break;

            case TAG_C_STRUCT:
                if (target != TAG_TARGET_STRUCT)
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = t->span,
                        .primary_msg = "'#c_struct' is only valid on struct "
                                       "declarations",
                    };
                    diag_emit(&d);
                }
                break;

            case TAG_EXPORT:
            case TAG_CNAME:
                if (target != TAG_TARGET_PROC && target != TAG_TARGET_GLOBAL)
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = t->span,
                        .primary_msg = t->kind == TAG_EXPORT
                                           ? "'#export' is only valid on "
                                             "procedures and globals"
                                           : "'#cname' is only valid on "
                                             "procedures and globals",
                    };
                    diag_emit(&d);
                }
                if (is_main)
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = t->span,
                        .primary_msg = "cannot apply '#export' or '#cname' to "
                                       "'main'",
                    };
                    diag_emit(&d);
                }
                if (t->kind == TAG_CNAME && t->str_val.len == 0)
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = t->span,
                        .primary_msg = "'#cname' symbol name cannot be empty",
                    };
                    diag_emit(&d);
                }
                if ((t->kind == TAG_CNAME ||
                     (t->kind == TAG_EXPORT && t->str_val.len > 0)) &&
                    !str_is_c_ident(t->str_val))
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = t->span,
                        .primary_msg = t->kind == TAG_CNAME
                                           ? "'#cname' symbol name must be a "
                                             "valid C identifier"
                                           : "'#export' symbol name must be a "
                                             "valid C identifier",
                    };
                    diag_emit(&d);
                }
                break;

            case TAG_LINK:
                if (t->str_val.len == 0)
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = t->span,
                        .primary_msg = "'#link' library name cannot be empty",
                    };
                    diag_emit(&d);
                }
                break;

            case TAG_TEST:
                if (target != TAG_TARGET_PROC)
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = t->span,
                        .primary_msg = "'#test' is only valid on procedure "
                                       "declarations",
                    };
                    diag_emit(&d);
                }
                if (is_main)
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = t->span,
                        .primary_msg = "cannot apply '#test' to 'main'",
                    };
                    diag_emit(&d);
                }
                break;
        }
    }
}

static GlobalEntry *register_globals(SemaCtx *ctx, ModInfo *mi, Node *globals)
{
    GlobalEntry  head = {};
    GlobalEntry *cur  = &head;

    for (Node *decl = globals; decl != nullptr; decl = decl->next)
    {
        validate_tags(decl->tags, TAG_TARGET_GLOBAL, false);

        Str  custom_c_name = STR_EMPTY;
        bool has_export    = false;
        for (const Tag *t = decl->tags; t != nullptr; t = t->next)
        {
            if (t->kind == TAG_CNAME && t->str_val.len > 0)
            {
                custom_c_name = t->str_val;
                has_export    = true;
                break;
            }
            if (t->kind == TAG_EXPORT)
            {
                has_export = true;
                if (t->str_val.len > 0 && custom_c_name.len == 0)
                {
                    custom_c_name = t->str_val;
                }
            }
        }

        if (custom_c_name.len == 0)
        {
            custom_c_name =
                (has_export || decl->is_extern)
                    ? decl->name
                    : make_mangled_name(ctx->arena, mi->mod->id, decl->name);
        }

        decl->c_name = custom_c_name;

        Symbol *sym = arena_push(ctx->arena, Symbol);
        *sym        = (Symbol){
                   .name         = decl->name,
                   .c_name       = custom_c_name,
                   .ty           = nullptr,
                   .is_mut       = decl->is_mut,
                   .is_const     = decl->is_const,
                   .span         = decl->span,
                   .global_entry = nullptr,
        };

        scope_define_or_error(&mi->scope, sym);

        GlobalEntry *entry = arena_push(ctx->arena, GlobalEntry);
        *entry             = (GlobalEntry){
                        .next  = nullptr,
                        .owner = mi,
                        .decl  = decl,
                        .sym   = sym,
                        .state = RES_UNVISITED,
        };

        sym->global_entry = entry;
        cur = cur->next = entry;

        ExportEntry *exp = arena_push(ctx->arena, ExportEntry);
        *exp             = (ExportEntry){
                        .kind       = EXP_GLOBAL,
                        .vis        = decl->vis,
                        .source_mod = mi,
                        .span       = decl->span,
                        .global     = entry,
        };
        strmap_put_ptr(&mi->exports, decl->name, exp);
    }

    return head.next;
}

static Str
make_assoc_mangled_name(Arena *arena, u32 mod_id, Str owner_name, Str proc_name)
{
    StrBuilder sb = sb_init(arena);
    sb_append_fmt(
        &sb,
        "tnc_a%u__" STR_FMT "__" STR_FMT,
        mod_id,
        STR_ARG(owner_name),
        STR_ARG(proc_name)
    );
    return sb_to_str(&sb, arena);
}

static void register_proc_shell(SemaCtx *ctx, ModInfo *mi, Proc *fn)
{
    if (fn->is_assoc)
    {
        validate_tags(fn->tags, TAG_TARGET_PROC, false);

        TypeEntry *owner =
            (TypeEntry *)strmap_get_ptr(&mi->types, fn->owner_name);
        if (owner == nullptr || owner->owner != mi)
        {
            char title_buf[128] = {};
            (void)snprintf(
                title_buf,
                sizeof(title_buf),
                "cannot define proc '" STR_FMT "' on type '" STR_FMT "'",
                STR_ARG(fn->name),
                STR_ARG(fn->owner_name)
            );
            Diag d = {
                .stage       = DIAG_SEMA,
                .title       = title_buf,
                .primary     = fn->owner_span,
                .primary_msg = "type is not declared in this module",
                .help        = "associated and receiver procedures must be "
                               "defined in the same module as the type",
            };
            diag_emit(&d);
        }

        if (owner->kind == TY_DECL_ALIAS)
        {
            Diag d = {
                .stage       = DIAG_SEMA,
                .primary     = fn->owner_span,
                .primary_msg = "cannot define associated or receiver procs on "
                               "a type alias",
                .secondary   = owner->span,
                .secondary_msg = "type alias declared here",
                .help          = "define procs on the underlying struct, "
                                 "union, or enum instead",
            };
            diag_emit(&d);
        }

        const GenericParam *owner_gp  = type_entry_gen_params(owner);
        usize               owner_cnt = 0;
        for (const GenericParam *g = owner_gp; g != nullptr; g = g->next)
        {
            owner_cnt++;
        }

        if (fn->recv_kind == RECV_NONE)
        {
            usize decl_cnt = 0;
            for (const GenericParam *g = fn->owner_gen_params; g != nullptr;
                 g                     = g->next)
            {
                decl_cnt++;
            }
            if (owner_cnt == 0 && decl_cnt > 0)
            {
                Diag d = {
                    .stage         = DIAG_SEMA,
                    .primary       = fn->owner_span,
                    .primary_msg   = "owner type is not generic",
                    .secondary     = owner->span,
                    .secondary_msg = "type declared here",
                };
                diag_emit(&d);
            }
            if (owner_cnt > 0 && decl_cnt != owner_cnt)
            {
                Diag d = {
                    .stage         = DIAG_SEMA,
                    .primary       = fn->owner_span,
                    .primary_msg   = "generic parameter count on associated "
                                     "procedure does not match owner type",
                    .secondary     = owner->span,
                    .secondary_msg = "generic type declared here",
                };
                diag_emit(&d);
            }
        }
        else if (fn->params != nullptr && fn->params->type_expr != nullptr)
        {
            const TypeExpr *inner = fn->params->type_expr;
            if (inner->kind == TYE_REF || inner->kind == TYE_PTR)
            {
                inner = inner->inner;
            }
            usize arg_cnt = 0;
            if (inner != nullptr && inner->kind == TYE_GENERIC_INST)
            {
                for (const TypeArg *ta = inner->type_args; ta != nullptr;
                     ta                = ta->next)
                {
                    arg_cnt++;
                }
            }
            if (owner_cnt == 0 && inner != nullptr &&
                inner->kind == TYE_GENERIC_INST)
            {
                Diag d = {
                    .stage         = DIAG_SEMA,
                    .primary       = inner->span,
                    .primary_msg   = "receiver owner type is not generic",
                    .secondary     = owner->span,
                    .secondary_msg = "type declared here",
                };
                diag_emit(&d);
            }
            if (owner_cnt > 0 &&
                (inner == nullptr || inner->kind != TYE_GENERIC_INST ||
                 arg_cnt != owner_cnt))
            {
                Diag d = {
                    .stage       = DIAG_SEMA,
                    .primary     = fn->params->span,
                    .primary_msg = "generic arguments on receiver type do not "
                                   "match owner type declaration",
                    .secondary   = owner->span,
                    .secondary_msg = "generic type declared here",
                };
                diag_emit(&d);
            }
        }

        Proc *existing = (Proc *)strmap_get_ptr(&owner->type_procs, fn->name);
        if (existing != nullptr)
        {
            Diag d = {
                .stage         = DIAG_SEMA,
                .primary       = fn->span,
                .primary_msg   = "duplicate proc definition on type",
                .secondary     = existing->span,
                .secondary_msg = "previously defined here",
            };
            diag_emit(&d);
        }

        Str  c_name      = STR_EMPTY;
        bool is_exported = false;
        for (const Tag *t = fn->tags; t != nullptr; t = t->next)
        {
            if (t->kind == TAG_CNAME && t->str_val.len > 0)
            {
                c_name      = t->str_val;
                is_exported = true;
            }
            if (t->kind == TAG_EXPORT)
            {
                is_exported = true;
                if (t->str_val.len > 0 && c_name.len == 0)
                {
                    c_name = t->str_val;
                }
            }
            if (t->kind == TAG_TEST)
            {
                Diag d = {
                    .stage       = DIAG_SEMA,
                    .primary     = t->span,
                    .primary_msg = "'#test' cannot be applied to an "
                                   "associated or receiver procedure",
                };
                diag_emit(&d);
            }
        }

        if (c_name.len == 0)
        {
            c_name = make_assoc_mangled_name(
                ctx->arena,
                mi->mod->id,
                fn->owner_name,
                fn->name
            );
        }

        for (const Param *vp = fn->params; vp != nullptr; vp = vp->next)
        {
            if (!vp->is_pack)
            {
                continue;
            }
            if (fn->is_extern)
            {
                Diag d = {
                    .stage       = DIAG_SEMA,
                    .primary     = vp->span,
                    .primary_msg = "variadic generic pack parameter cannot be "
                                   "used on an 'extern' procedure",
                };
                diag_emit(&d);
            }
            if (fn->is_variadic)
            {
                Diag d = {
                    .stage       = DIAG_SEMA,
                    .primary     = vp->span,
                    .primary_msg = "cannot combine variadic generic pack "
                                   "parameter with C varargs '...'",
                };
                diag_emit(&d);
            }
            if (vp->next != nullptr)
            {
                Diag d = {
                    .stage       = DIAG_SEMA,
                    .primary     = vp->span,
                    .primary_msg = "variadic generic pack parameter must be "
                                   "the last parameter",
                };
                diag_emit(&d);
            }
        }

        fn->owner_mod_id = mi->mod->id;
        fn->is_generic   = (owner_cnt > 0) || proc_is_generic(fn);
        fn->is_exported  = is_exported;
        fn->c_name       = c_name;

        strmap_put_ptr(&owner->type_procs, fn->name, fn);
        return;
    }

    bool is_main = !fn->is_extern && str_eq_cstr(fn->name, "main");
    validate_tags(fn->tags, TAG_TARGET_PROC, is_main);

    Symbol *global_clash = scope_lookup_local(&mi->scope, fn->name);
    if (global_clash != nullptr)
    {
        Diag d = {
            .stage         = DIAG_SEMA,
            .primary       = fn->span,
            .primary_msg   = "procedure name conflicts with a global variable",
            .secondary     = global_clash->span,
            .secondary_msg = "global declared here",
        };
        diag_emit(&d);
    }

    Proc *existing = (Proc *)strmap_get_ptr(&mi->procs, fn->name);
    if (existing != nullptr)
    {
        Diag d = {
            .stage         = DIAG_SEMA,
            .primary       = fn->span,
            .primary_msg   = "duplicate procedure definition",
            .secondary     = existing->span,
            .secondary_msg = "previously defined here",
        };
        diag_emit(&d);
    }

    Str  c_name      = STR_EMPTY;
    bool is_exported = is_main || fn->is_extern;
    for (const Tag *t = fn->tags; t != nullptr; t = t->next)
    {
        if (t->kind == TAG_CNAME && t->str_val.len > 0)
        {
            c_name      = t->str_val;
            is_exported = true;
        }
        if (t->kind == TAG_EXPORT)
        {
            is_exported = true;
            if (t->str_val.len > 0 && c_name.len == 0)
            {
                c_name = t->str_val;
            }
        }
        if (t->kind == TAG_TEST)
        {
            if (fn->is_extern)
            {
                Diag d = {
                    .stage       = DIAG_SEMA,
                    .primary     = t->span,
                    .primary_msg = "'#test' cannot be applied to an "
                                   "'extern' procedure",
                };
                diag_emit(&d);
            }
            fn->is_test   = true;
            fn->test_name = t->str_val.len > 0 ? t->str_val : fn->name;
        }
    }

    if (is_main)
    {
        c_name = STR_LIT("main");
    }
    else if (c_name.len == 0)
    {
        c_name = is_exported
                     ? fn->name
                     : make_mangled_name(ctx->arena, mi->mod->id, fn->name);
    }

    for (const Param *vp = fn->params; vp != nullptr; vp = vp->next)
    {
        if (!vp->is_pack)
        {
            continue;
        }
        if (fn->is_extern)
        {
            Diag d = {
                .stage       = DIAG_SEMA,
                .primary     = vp->span,
                .primary_msg = "variadic generic pack parameter cannot be used "
                               "on an 'extern' procedure",
            };
            diag_emit(&d);
        }
        if (fn->is_variadic)
        {
            Diag d = {
                .stage       = DIAG_SEMA,
                .primary     = vp->span,
                .primary_msg = "cannot combine variadic generic pack parameter "
                               "with C varargs '...'",
            };
            diag_emit(&d);
        }
        if (vp->next != nullptr)
        {
            Diag d = {
                .stage       = DIAG_SEMA,
                .primary     = vp->span,
                .primary_msg = "variadic generic pack parameter must be the "
                               "last parameter",
            };
            diag_emit(&d);
        }
    }

    fn->owner_mod_id = mi->mod->id;
    fn->is_generic   = proc_is_generic(fn);
    fn->is_exported  = is_exported;
    fn->c_name       = c_name;

    strmap_put_ptr(&mi->procs, fn->name, fn);

    ExportEntry *exp = arena_push(ctx->arena, ExportEntry);
    *exp             = (ExportEntry){
                    .kind       = EXP_PROC,
                    .vis        = fn->vis,
                    .source_mod = mi,
                    .span       = fn->span,
                    .proc       = fn,
    };
    strmap_put_ptr(&mi->exports, fn->name, exp);
}

static void resolve_proc_sig(SemaCtx *ctx, ModInfo *mi, Proc *fn)
{
    ctx->cur_mod = mi;

    if (fn->ret_type_expr == nullptr)
    {
        fn->ret_ty = &ty_void;
    }
    else
    {
        fn->ret_ty = resolve_type_expr(
            ctx,
            fn->ret_type_expr,
            "unknown return type",
            true
        );
        check_not_opaque(fn->ret_ty, fn->ret_type_expr->span, "as return type");
    }

    for (Param *p = fn->params; p != nullptr; p = p->next)
    {
        p->ty = resolve_type_expr(
            ctx,
            p->type_expr,
            "unknown parameter type",
            false
        );
        check_not_opaque(p->ty, p->span, "as parameter type");
    }

    if (!fn->is_assoc && str_eq_cstr(fn->name, "main") && !fn->is_extern)
    {
        if (fn->ret_ty == nullptr || fn->ret_ty->kind != TY_I32)
        {
            Span ret_sp = fn->ret_type_expr != nullptr ? fn->ret_type_expr->span
                                                       : fn->span;
            Diag d      = {
                     .stage         = DIAG_TYPE,
                     .primary       = ret_sp,
                     .primary_msg   = "invalid return type for 'main'",
                     .secondary     = fn->span,
                     .secondary_msg = "in entry point procedure 'main'",
                     .found = fn->ret_ty != nullptr ? ty_name(fn->ret_ty) : "void",
                     .expected = "'c_int' or 'i32'",
                     .fix_text = "proc main(): c_int",
            };
            diag_emit(&d);
        }
    }

    if (!fn->is_assoc && !fn->is_extern && str_eq_cstr(fn->name, "main") &&
        (fn->params != nullptr || fn->is_variadic))
    {
        const Param *p0 = fn->params;
        const Param *p1 = p0 != nullptr ? p0->next : nullptr;
        bool         ok = !fn->is_variadic && p0 != nullptr && p1 != nullptr &&
                  p1->next == nullptr && p0->ty->kind == TY_I32 &&
                  p1->ty->kind == TY_MPTR && !p1->ty->is_mut &&
                  p1->ty->base->kind == TY_CSTR;
        if (!ok)
        {
            Diag d = {
                .stage   = DIAG_SEMA,
                .primary = fn->params != nullptr ? fn->params->span : fn->span,
                .primary_msg = "invalid 'main' parameters",
                .expected    = "proc main(): c_int or proc main(argc: c_int, "
                               "argv: [*]c_str): c_int",
            };
            diag_emit(&d);
        }
    }

    if (fn->is_test)
    {
        if (fn->params != nullptr || fn->is_variadic)
        {
            Diag d = {
                .stage   = DIAG_SEMA,
                .primary = fn->params != nullptr ? fn->params->span : fn->span,
                .primary_msg = "'#test' procedure cannot take parameters",
                .expected    = "proc test_name(): void",
            };
            diag_emit(&d);
        }
        bool valid_ret =
            fn->ret_ty->kind == TY_VOID ||
            (ty_is_err_union(fn->ret_ty) && fn->ret_ty->base->kind == TY_VOID);
        if (!valid_ret)
        {
            Diag d = {
                .stage       = DIAG_TYPE,
                .primary     = fn->ret_type_expr != nullptr
                                   ? fn->ret_type_expr->span
                                   : fn->span,
                .primary_msg = "'#test' procedure must return 'void' or "
                               "'E!void'",
                .found       = ty_name(fn->ret_ty),
                .expected    = "void or E!void",
            };
            diag_emit(&d);
        }
    }

    if (g_lsp_index != nullptr)
    {
        Span      fsp = span_make(fn->name.ptr, (u32)fn->name.len);
        LspEntry *pe  = lsp_mark_assoc(
            lsp_mark_pkg(
                lsp_record_typed(
                    LSP_SYM_PROC,
                    true,
                    fn->vis != VIS_PRIVATE,
                    fn->name,
                    fn->is_assoc ? fn->owner_name : STR_EMPTY,
                    ty_name(fn->ret_ty),
                    fsp,
                    fsp,
                    lsp_fmt_proc_hover(g_lsp_index->arena, fn),
                    fn->doc
                ),
                fn->vis
            ),
            fn
        );
        Span full_sp = (fn->body != nullptr && fn->body->span.loc != nullptr &&
                        fn->body->span.len > 0)
                           ? span_join(fn->span, fn->body->span)
                           : lsp_find_brace_block_end(fn->span);
        lsp_set_decl_end(pe, full_sp);
        if (fn->is_assoc && fn->recv_kind == RECV_NONE &&
            fn->owner_span.len > 0)
        {
            TypeEntry *ote = (TypeEntry *)
                strmap_get_ptr(&ctx->cur_mod->types, fn->owner_name);
            if (ote != nullptr)
            {
                lsp_record_owner_type_ref(ote, ote->resolved, fn->owner_span);
            }
        }
    }
}

static void lsp_emit_unused_local_hints(
    Arena             *arena,
    const LspEntry    *first_entry,
    const LspLocalDef *locals_head
)
{
    U64Map used = u64map_init(arena);
    for (const LspEntry *e = first_entry; e != nullptr; e = e->next)
    {
        if (!e->is_def && e->sym_id != 0)
        {
            (void)u64map_put(&used, e->sym_id, 1);
        }
    }

    for (const LspLocalDef *ld = locals_head; ld != nullptr; ld = ld->next)
    {
        if (ld->name.len == 0 || ld->name.ptr[0] == '_')
        {
            continue;
        }
        if (u64map_has(&used, ld->sym_id))
        {
            continue;
        }
        char msg[256] = {};
        (void)snprintf(
            msg,
            sizeof(msg),
            "unused variable '" STR_FMT "'",
            STR_ARG(ld->name)
        );
        Diag d = {
            .stage       = DIAG_SEMA,
            .severity    = DIAG_SEV_HINT,
            .tags        = DIAG_TAG_UNNECESSARY,
            .code        = "W001",
            .primary     = ld->span,
            .primary_msg = msg,
        };
        diag_emit_soft(&d);
    }
}

static void analyze_proc(SemaCtx *ctx, ModInfo *mi, Proc *fn)
{
    ctx->cur_mod        = mi;
    ctx->cur_proc       = fn;
    ctx->loop_depth     = 0;
    ctx->switch_depth   = 0;
    ctx->defer_depth    = 0;
    ctx->when_for_stmts = 0;

    if (g_lsp_index != nullptr)
    {
        Span full_sp = fn->body != nullptr ? span_join(fn->span, fn->body->span)
                                           : fn->span;
        SpanLoc ploc = diag_locate_span(full_sp);
        g_lsp_proc_scope_lo = ploc.ok ? ploc.line : 0;
        g_lsp_proc_scope_hi = ploc.ok ? ploc.end_line : 0;
        g_lsp_scope_lo      = g_lsp_proc_scope_lo;
        g_lsp_scope_hi      = g_lsp_proc_scope_hi;
    }

    Scope scope = scope_create(ctx->arena, &mi->scope);

    for (Param *p = fn->params; p != nullptr; p = p->next)
    {
        Proc *proc_clash = (Proc *)strmap_get_ptr(&mi->procs, p->name);
        if (proc_clash != nullptr)
        {
            Diag d = {
                .stage         = DIAG_SEMA,
                .primary       = p->span,
                .primary_msg   = "parameter name conflicts with a procedure",
                .secondary     = proc_clash->span,
                .secondary_msg = "procedure defined here",
            };
            diag_emit(&d);
        }

        Symbol *sym = arena_push(ctx->arena, Symbol);
        *sym        = (Symbol){
                   .name         = p->name,
                   .ty           = p->ty != nullptr ? p->ty : &ty_error,
                   .is_mut       = false,
                   .is_const     = false,
                   .is_param     = true,
                   .span         = p->span,
                   .global_entry = nullptr,
        };
        scope_define_or_error(&scope, sym);
        if (g_lsp_index != nullptr)
        {
            Span psp = span_make(p->name.ptr, (u32)p->name.len);
            lsp_record_typed(
                LSP_SYM_PARAM,
                true,
                false,
                sym->name,
                STR_EMPTY,
                ty_name(sym->ty),
                psp,
                psp,
                lsp_fmt_sym_hover(g_lsp_index->arena, sym),
                STR_EMPTY
            );
        }
    }

    bool         prev_track_locals = g_lsp_track_locals;
    LspLocalDef *prev_locals_head  = g_lsp_locals_head;
    LspLocalDef *prev_locals_tail  = g_lsp_locals_tail;
    bool         track_locals =
        (g_lsp_index != nullptr && diag_is_collecting() &&
         !diag_is_suppressed());
    LspEntry *entries_before = track_locals ? g_lsp_index->tail : nullptr;
    g_lsp_track_locals       = track_locals;
    g_lsp_locals_head        = nullptr;
    g_lsp_locals_tail        = nullptr;

    if (fn->body != nullptr)
    {
        analyze_block_stmts(ctx, &scope, fn->body);
    }

    LspLocalDef *collected_locals = g_lsp_locals_head;
    g_lsp_track_locals            = prev_track_locals;
    g_lsp_locals_head             = prev_locals_head;
    g_lsp_locals_tail             = prev_locals_tail;

    if (track_locals && collected_locals != nullptr && !tinoc_is_cancelled())
    {
        const LspEntry *first_proc_entry = entries_before != nullptr
                                               ? entries_before->next
                                               : g_lsp_index->head;
        lsp_emit_unused_local_hints(
            ctx->arena,
            first_proc_entry,
            collected_locals
        );
    }

    bool implicit_ok =
        fn->ret_ty->kind == TY_VOID ||
        (ty_is_err_union(fn->ret_ty) && fn->ret_ty->base->kind == TY_VOID);
    if (!implicit_ok && !stmt_always_returns(fn->body))
    {
        char title_buf[96] = {};
        char help_buf[96]  = {};
        (void)snprintf(
            title_buf,
            sizeof(title_buf),
            "not all control paths return a value in '" STR_FMT "'",
            STR_ARG(fn->name)
        );
        (void)snprintf(
            help_buf,
            sizeof(help_buf),
            "add a 'return' statement returning '%s' at the end of '" STR_FMT
            "'",
            ty_name(fn->ret_ty),
            STR_ARG(fn->name)
        );
        Diag d = {
            .stage       = DIAG_SEMA,
            .title       = title_buf,
            .primary     = fn->span,
            .primary_msg = "procedure can reach end without returning",
            .expected    = ty_name(fn->ret_ty),
            .help        = help_buf,
        };
        diag_emit(&d);
    }
}

static void register_type_entry(SemaCtx *ctx, ModInfo *mi, TypeEntry *entry)
{
    if (ty_from_name(entry->name) != nullptr)
    {
        Diag d = {
            .stage       = DIAG_SEMA,
            .primary     = entry->span,
            .primary_msg = "cannot redefine built-in type name",
        };
        diag_emit(&d);
    }

    TypeEntry *existing = (TypeEntry *)strmap_get_ptr(&mi->types, entry->name);
    if (existing != nullptr)
    {
        Diag d = {
            .stage         = DIAG_SEMA,
            .primary       = entry->span,
            .primary_msg   = "duplicate type declaration",
            .secondary     = existing->span,
            .secondary_msg = "previously declared here",
        };
        diag_emit(&d);
    }

    entry->type_procs = strmap_init(ctx->arena);
    strmap_put_ptr(&mi->types, entry->name, entry);

    ExportEntry *exp = arena_push(ctx->arena, ExportEntry);
    *exp             = (ExportEntry){
                    .kind       = EXP_TYPE,
                    .vis        = entry->vis,
                    .source_mod = mi,
                    .span       = entry->span,
                    .type_entry = entry,
    };
    strmap_put_ptr(&mi->exports, entry->name, exp);
}

static Type *
resolve_type_entry_impl(SemaCtx *ctx, TypeEntry *entry, Span ref_span);

static Type *resolve_type_entry(SemaCtx *ctx, TypeEntry *entry, Span ref_span)
{
    if (entry == nullptr)
    {
        return &ty_error;
    }
    if (ctx->type_res_depth >= MAX_SEMA_DEPTH)
    {
        Diag d = {
            .stage         = DIAG_SEMA,
            .primary       = ref_span,
            .primary_msg   = "type resolution exceeds maximum depth",
            .secondary     = entry->span,
            .secondary_msg = "type declared here",
        };
        diag_emit(&d);
    }
    ctx->type_res_depth++;
    Type *res = resolve_type_entry_impl(ctx, entry, ref_span);
    ctx->type_res_depth--;
    return res;
}

static Type *
resolve_type_entry_impl(SemaCtx *ctx, TypeEntry *entry, Span ref_span)
{
    if (type_entry_is_generic(entry))
    {
        char title_buf[128] = {};
        (void)snprintf(
            title_buf,
            sizeof(title_buf),
            "generic type '" STR_FMT "' requires type arguments",
            STR_ARG(entry->name)
        );
        Diag d = {
            .stage         = DIAG_SEMA,
            .title         = title_buf,
            .primary       = ref_span,
            .primary_msg   = "missing generic arguments for this type",
            .secondary     = entry->span,
            .secondary_msg = "generic type declared here",
        };
        diag_emit(&d);
    }

    if (entry->kind == TY_DECL_STRUCT || entry->kind == TY_DECL_ENUM)
    {
        return entry->resolved;
    }

    if (entry->state == RES_RESOLVED)
    {
        return entry->resolved;
    }

    if (entry->state == RES_VISITING)
    {
        Diag d = {
            .stage         = DIAG_SEMA,
            .primary       = ref_span,
            .primary_msg   = "cyclic type alias definition",
            .secondary     = entry->span,
            .secondary_msg = "alias cycle starts here",
        };
        diag_emit(&d);
    }

    entry->state       = RES_VISITING;
    ModInfo *saved_mod = ctx->cur_mod;
    ctx->cur_mod       = entry->owner;
    entry->resolved    = resolve_type_expr(
        ctx,
        entry->alias_decl->target,
        "unknown target type in alias",
        true
    );
    ctx->cur_mod = saved_mod;
    entry->state = RES_RESOLVED;
    return entry->resolved;
}

static void resolve_enum_decl(SemaCtx *ctx, ModInfo *mi, EnumDecl *ed)
{
    ctx->cur_mod = mi;

    Type *backing = &ty_i32;
    if (ed->backing_type != nullptr)
    {
        backing = resolve_type_expr(
            ctx,
            ed->backing_type,
            "unknown enum backing type",
            false
        );
        if (!ty_is_integer(backing) || backing->kind == TY_CHAR)
        {
            Diag d = {
                .stage       = DIAG_TYPE,
                .primary     = ed->backing_type->span,
                .primary_msg = "enum backing type must be an integer type",
                .found       = ty_name(backing),
                .expected    = "i8..i64, isize, u8..u64, or usize",
            };
            diag_emit(&d);
        }
    }

    ed->ty->base     = backing;
    ed->ty->is_error = ed->is_error;

    if (ed->variants == nullptr)
    {
        Diag d = {
            .stage       = DIAG_SEMA,
            .primary     = ed->span,
            .primary_msg = "enum must have at least one variant",
        };
        diag_emit(&d);
    }

    EnumVariant  vhead             = {};
    EnumVariant *vcur              = &vhead;
    i64          next_val          = ed->is_error ? 1 : 0;
    bool         next_val_overflow = false;

    for (VariantDecl *vd = ed->variants; vd != nullptr; vd = vd->next)
    {
        for (EnumVariant *prev = vhead.next; prev != nullptr; prev = prev->next)
        {
            if (str_eq(prev->name, vd->name))
            {
                Diag d = {
                    .stage       = DIAG_SEMA,
                    .primary     = vd->span,
                    .primary_msg = "duplicate variant in enum",
                };
                diag_emit(&d);
            }
        }

        i64 val = next_val;
        if (vd->init != nullptr)
        {
            analyze_expr_expected(ctx, &mi->scope, vd->init, backing);
            if (!is_const_expr(&mi->scope, vd->init) ||
                !eval_const_int(&mi->scope, vd->init, &val))
            {
                Diag d = {
                    .stage       = DIAG_SEMA,
                    .primary     = vd->init->span,
                    .primary_msg = "enum variant value must be a compile-time "
                                   "integer constant",
                };
                diag_emit(&d);
            }
            check_init_type(
                vd->init->span,
                vd->span,
                "variant declared here",
                backing,
                vd->init,
                "enum variant value does not fit backing type"
            );
        }
        else
        {
            bool fits = !next_val_overflow;
            if (fits)
            {
                switch (backing->kind)
                {
                    case TY_I8:
                        fits = (val >= I8_MIN_VAL && val <= I8_MAX_VAL);
                        break;
                    case TY_I16:
                        fits = (val >= I16_MIN_VAL && val <= I16_MAX_VAL);
                        break;
                    case TY_I32:
                        fits = (val >= I32_MIN_VAL && val <= I32_MAX_VAL);
                        break;
                    case TY_ISIZE:
                        fits =
                            (val >= (i64)ISIZE_MIN_VAL &&
                             val <= (i64)ISIZE_MAX_VAL);
                        break;
                    case TY_I64:
                        fits = true;
                        break;
                    case TY_U8:
                        fits = ((u64)val <= U8_MAX_VAL);
                        break;
                    case TY_U16:
                        fits = ((u64)val <= U16_MAX_VAL);
                        break;
                    case TY_U32:
                        fits = ((u64)val <= U32_MAX_VAL);
                        break;
                    case TY_USIZE:
                        fits = ((u64)val <= (u64)USIZE_MAX_VAL);
                        break;
                    case TY_U64:
                        fits = true;
                        break;
                    default:
                        break;
                }
            }
            if (!fits)
            {
                Diag d = {
                    .stage       = DIAG_TYPE,
                    .primary     = vd->span,
                    .primary_msg = "enum variant value overflows backing type",
                    .expected    = ty_name(backing),
                };
                diag_emit(&d);
            }
        }

        if (ed->is_error && val == 0)
        {
            Diag d = {
                .stage       = DIAG_SEMA,
                .primary     = vd->init != nullptr ? vd->init->span : vd->span,
                .primary_msg = "error enum variant cannot have value 0",
                .note        = "0 is reserved for OK in `E!void` error unions",
            };
            diag_emit(&d);
        }

        if (ed->is_error || vd->init == nullptr)
        {
            for (const EnumVariant *prev = vhead.next; prev != nullptr;
                 prev                    = prev->next)
            {
                if (prev->val == val)
                {
                    Diag d = {
                        .stage = DIAG_SEMA,
                        .primary =
                            vd->init != nullptr ? vd->init->span : vd->span,
                        .primary_msg = ed->is_error
                                           ? "duplicate discriminant value in "
                                             "error enum"
                                           : "implicit enum variant value "
                                             "collides with an earlier variant",
                    };
                    diag_emit(&d);
                }
            }
        }

        EnumVariant *ev = arena_push(ctx->arena, EnumVariant);
        *ev             = (EnumVariant){
                        .next = nullptr,
                        .name = vd->name,
                        .val  = val,
        };
        vcur = vcur->next = ev;
        if ((ty_is_signed(backing) && val == I64_MAX_VAL) ||
            (ty_is_unsigned(backing) && (u64)val == U64_MAX_VAL))
        {
            next_val_overflow = true;
        }
        else
        {
            next_val          = (i64)((u64)val + 1ULL);
            next_val_overflow = false;
        }
    }

    ed->ty->variants = vhead.next;
    if (g_lsp_index != nullptr)
    {
        bool      is_pub = ed->vis != VIS_PRIVATE;
        Span      esp    = span_make(ed->name.ptr, (u32)ed->name.len);
        LspEntry *ee     = lsp_mark_pkg(
            lsp_record_full(
                LSP_SYM_ENUM,
                true,
                is_pub,
                ed->name,
                STR_EMPTY,
                esp,
                esp,
                lsp_fmt_type_hover(g_lsp_index->arena, ed->ty, nullptr),
                ed->doc
            ),
            ed->vis
        );
        lsp_set_decl_end(ee, lsp_find_brace_block_end(ed->span));
        const VariantDecl *vd = ed->variants;
        for (const EnumVariant *v = ed->ty->variants; v != nullptr;
             v = v->next, vd = vd != nullptr ? vd->next : nullptr)
        {
            StrBuilder hsb = sb_init(g_lsp_index->arena);
            sb_append_fmt(&hsb, "%s.", ty_name(ed->ty));
            sb_append_str(&hsb, v->name);
            if (ed->ty->base != nullptr && ty_is_unsigned(ed->ty->base))
            {
                sb_append_fmt(&hsb, " = %llu", (unsigned long long)(u64)v->val);
            }
            else
            {
                sb_append_fmt(&hsb, " = %lld", (long long)v->val);
            }
            Span vsp = span_make(v->name.ptr, (u32)v->name.len);
            (void)lsp_mark_pkg(
                lsp_record_full(
                    LSP_SYM_ENUM_VARIANT,
                    true,
                    is_pub,
                    v->name,
                    ed->name,
                    vsp,
                    vsp,
                    sb_as_str(&hsb),
                    vd != nullptr ? vd->doc : STR_EMPTY
                ),
                ed->vis
            );
        }
    }
}

static void resolve_struct_fields(SemaCtx *ctx, ModInfo *mi, StructDecl *sd)
{
    if (sd->ty->fields_resolved || sd->ty->fields_resolving)
    {
        return;
    }
    ModInfo *saved_mod       = ctx->cur_mod;
    sd->ty->fields_resolving = true;
    ctx->cur_mod             = mi;

    StructField  fhead = {};
    StructField *fcur  = &fhead;

    for (FieldDecl *fd = sd->fields; fd != nullptr; fd = fd->next)
    {
        for (StructField *prev = fhead.next; prev != nullptr; prev = prev->next)
        {
            if (str_eq(prev->name, fd->name))
            {
                Diag d = {
                    .stage       = DIAG_SEMA,
                    .primary     = fd->span,
                    .primary_msg = "duplicate field name in struct",
                };
                diag_emit(&d);
            }
        }

        Type *fty =
            resolve_type_expr(ctx, fd->type_expr, "unknown field type", false);
        check_not_opaque(fty, fd->span, "as a struct/union field");
        if (sd->is_union && fty->kind == TY_REF)
        {
            Diag d = {
                .stage       = DIAG_TYPE,
                .primary     = fd->span,
                .primary_msg = "non-null reference '&T' is not allowed inside "
                               "a union",
                .note        = "untagged unions allow reinterpreting zeroed or "
                               "uninitialized bytes as a reference",
                .help        = "use a nullable pointer '*T' or '*mut T' "
                               "instead",
            };
            diag_emit(&d);
        }

        StructField *sf = arena_push(ctx->arena, StructField);
        *sf             = (StructField){
                        .next = nullptr,
                        .vis  = fd->vis,
                        .name = fd->name,
                        .ty   = fty,
        };
        fcur = fcur->next = sf;
    }

    sd->ty->fields           = fhead.next;
    sd->ty->layout_cached    = false;
    sd->ty->fields_resolved  = true;
    sd->ty->fields_resolving = false;
    ctx->cur_mod             = saved_mod;
    if (g_lsp_index != nullptr)
    {
        Span      ssp = span_make(sd->name.ptr, (u32)sd->name.len);
        LspEntry *se  = lsp_mark_pkg(
            lsp_record_full(
                sd->is_union ? LSP_SYM_UNION : LSP_SYM_STRUCT,
                true,
                sd->vis != VIS_PRIVATE,
                sd->name,
                STR_EMPTY,
                ssp,
                ssp,
                lsp_fmt_type_hover(g_lsp_index->arena, sd->ty, nullptr),
                sd->doc
            ),
            sd->vis
        );
        lsp_set_decl_end(se, lsp_find_brace_block_end(sd->span));

        usize field_count = 0;
        for (const StructField *sf = sd->ty->fields; sf != nullptr;
             sf                    = sf->next)
        {
            field_count++;
        }
        LspEntry **field_entries =
            field_count > 0
                ? arena_push_array(ctx->arena, LspEntry *, field_count)
                : nullptr;

        usize            fi = 0;
        const FieldDecl *fd = sd->fields;
        for (const StructField *sf = sd->ty->fields; sf != nullptr;
             sf = sf->next, fd = fd != nullptr ? fd->next : nullptr, fi++)
        {
            StrBuilder hsb = sb_init(g_lsp_index->arena);
            sb_append_fmt(&hsb, "(field) %s.", ty_name(sd->ty));
            sb_append_str(&hsb, sf->name);
            sb_append_fmt(&hsb, ": %s", ty_name(sf->ty));
            Span      fsp = span_make(sf->name.ptr, (u32)sf->name.len);
            LspEntry *fe  = lsp_mark_pkg(
                lsp_record_typed(
                    LSP_SYM_FIELD,
                    true,
                    sf->vis != VIS_PRIVATE,
                    sf->name,
                    sd->name,
                    ty_name(sf->ty),
                    fsp,
                    fsp,
                    sb_as_str(&hsb),
                    fd != nullptr ? fd->doc : STR_EMPTY
                ),
                sf->vis
            );
            if (field_entries != nullptr && fi < field_count)
            {
                field_entries[fi] = fe;
            }
        }

        if (sd->ty != nullptr && !sd->ty->is_opaque)
        {
            LspStructLayoutRec *rec =
                arena_push(ctx->arena, LspStructLayoutRec);
            *rec = (LspStructLayoutRec){
                .next          = nullptr,
                .ty            = sd->ty,
                .struct_entry  = se,
                .field_entries = field_entries,
                .field_count   = field_count,
            };
            if (ctx->lsp_layouts_tail == nullptr)
            {
                ctx->lsp_layouts_head = rec;
                ctx->lsp_layouts_tail = rec;
            }
            else
            {
                ctx->lsp_layouts_tail->next = rec;
                ctx->lsp_layouts_tail       = rec;
            }
        }
    }
}

static ModInfo *find_mod_by_id(const SemaCtx *ctx, u32 mod_id)
{
    if (mod_id == 0)
    {
        return nullptr;
    }
    return (ModInfo *)u64map_get_ptr(&ctx->mod_by_id, (u64)mod_id);
}

// Topologically sorts structs by by-value field dependencies across all
// modules and detects infinite-size recursive struct cycles.
static void
topo_sort_struct_impl(SemaCtx *ctx, TypeEntry *entry, Span ref_span);

static void topo_sort_struct(SemaCtx *ctx, TypeEntry *entry, Span ref_span)
{
    if (entry == nullptr)
    {
        return;
    }
    if (ctx->topo_depth >= MAX_SEMA_DEPTH)
    {
        Diag d = {
            .stage         = DIAG_SEMA,
            .primary       = ref_span,
            .primary_msg   = "struct nesting exceeds maximum depth",
            .secondary     = entry->span,
            .secondary_msg = "struct defined here",
        };
        diag_emit(&d);
    }
    ctx->topo_depth++;
    topo_sort_struct_impl(ctx, entry, ref_span);
    ctx->topo_depth--;
}

static void topo_sort_struct_impl(SemaCtx *ctx, TypeEntry *entry, Span ref_span)
{
    if (entry->state == RES_RESOLVED)
    {
        return;
    }

    if (entry->state == RES_VISITING)
    {
        Diag d = {
            .stage         = DIAG_SEMA,
            .primary       = ref_span,
            .primary_msg   = "recursive struct has infinite size",
            .secondary     = entry->span,
            .secondary_msg = "struct defined here",
            .help          = "use a raw pointer ('*T' or '*mut T') for "
                             "self-referential fields",
        };
        diag_emit(&d);
    }

    entry->state = RES_VISITING;

    StructDecl *sd      = entry->struct_decl;
    bool        has_ref = false;

    const FieldDecl   *fd = sd->fields;
    const StructField *sf = sd->ty->fields;
    while (fd != nullptr && sf != nullptr)
    {
        Type *inner = sf->ty;
        while (inner != nullptr &&
               (inner->kind == TY_ARRAY || inner->kind == TY_ERR_UNION))
        {
            inner = inner->base;
        }

        if (inner != nullptr && inner->kind == TY_REF)
        {
            has_ref = true;
        }
        else if (inner != nullptr &&
                 (inner->kind == TY_STRUCT || inner->kind == TY_UNION))
        {
            TypeEntry *dep = (TypeEntry *)
                u64map_get_ptr(&ctx->type_to_entry, (u64)(uptr)inner);
            if (dep == nullptr && inner->name != nullptr)
            {
                Str dep_name = {
                    .ptr = inner->name,
                    .len = strlen(inner->name),
                };
                ModInfo *dep_mod = find_mod_by_id(ctx, inner->owner_mod_id);
                if (dep_mod != nullptr)
                {
                    dep =
                        (TypeEntry *)strmap_get_ptr(&dep_mod->types, dep_name);
                }
            }
            if (dep != nullptr)
            {
                topo_sort_struct(ctx, dep, fd->span);
            }
            if (ty_has_ref(inner))
            {
                has_ref = true;
            }
        }
        fd = fd->next;
        sf = sf->next;
    }

    if (sd->is_union && has_ref)
    {
        Diag d = {
            .stage       = DIAG_TYPE,
            .primary     = sd->span,
            .primary_msg = "non-null reference '&T' is not allowed inside a "
                           "union",
            .note        = "untagged unions allow reinterpreting zeroed or "
                           "uninitialized bytes as a reference",
            .help        = "use a nullable pointer '*T' or '*mut T' instead",
        };
        diag_emit(&d);
    }
    sd->ty->has_ref = has_ref;
    entry->state    = RES_RESOLVED;

    sd->next = nullptr;
    if (ctx->resolved_structs_tail == nullptr)
    {
        ctx->resolved_structs_head = sd;
        ctx->resolved_structs_tail = sd;
    }
    else
    {
        ctx->resolved_structs_tail->next = sd;
        ctx->resolved_structs_tail       = sd;
    }
}

static Str sema_last_dot_segment(Str path)
{
    usize start = 0;
    for (usize i = 0; i < path.len; i++)
    {
        if (path.ptr[i] == '.')
        {
            start = i + 1;
        }
    }
    return str_slice(path, start);
}

static bool export_same_target(const ExportEntry *a, const ExportEntry *b)
{
    if (a->kind != b->kind)
    {
        return false;
    }
    switch (a->kind)
    {
        case EXP_TYPE:
            return a->type_entry == b->type_entry;
        case EXP_PROC:
            return a->proc == b->proc;
        case EXP_GLOBAL:
            return a->global == b->global;
        case EXP_NAMESPACE:
            return a->ns_mod == b->ns_mod;
    }
    return false;
}

static void emit_import_conflict_diag(
    const char *kind_label,
    Str         local_name,
    Span        import_span
)
{
    char title_buf[512] = {};
    (void)snprintf(
        title_buf,
        sizeof(title_buf),
        "conflicting import for %s '" STR_FMT "'",
        kind_label,
        STR_ARG(local_name)
    );
    Diag d = {
        .stage       = DIAG_SEMA,
        .title       = title_buf,
        .primary     = import_span,
        .primary_msg = "name already bound in this module",
        .help        = "use 'as <alias>' to rename one of the imports",
    };
    diag_emit(&d);
}

static void bind_imported_export(
    SemaCtx           *ctx,
    ModInfo           *mi,
    Str                local_name,
    const ExportEntry *exp,
    Visibility         reexport_vis,
    Span               import_span,
    bool               is_glob
)
{
    u32 ns_bit = 0;
    switch (exp->kind)
    {
        case EXP_TYPE:
            ns_bit = GLOB_NS_TYPE;
            break;
        case EXP_PROC:
            ns_bit = GLOB_NS_PROC;
            break;
        case EXP_GLOBAL:
            ns_bit = GLOB_NS_GLOBAL;
            break;
        case EXP_NAMESPACE:
            ns_bit = GLOB_NS_NAMESPACE;
            break;
    }
    bool prev_is_glob = mod_has_glob_bit(&mi->glob_origins, local_name, ns_bit);
    switch (exp->kind)
    {
        case EXP_TYPE:
            {
                void *existing = strmap_get_ptr(&mi->types, local_name);
                if (existing == nullptr)
                {
                    strmap_put_ptr(&mi->types, local_name, exp->type_entry);
                    if (is_glob)
                    {
                        mod_set_glob_bit(&mi->glob_origins, local_name, ns_bit);
                    }
                }
                else if (existing != exp->type_entry)
                {
                    if (!is_glob)
                    {
                        if (prev_is_glob)
                        {
                            // Explicit import shadows a glob import in same
                            // namespace
                            strmap_put_ptr(
                                &mi->types,
                                local_name,
                                exp->type_entry
                            );
                            mod_clear_glob_bit(
                                &mi->glob_origins,
                                local_name,
                                ns_bit
                            );
                            mod_clear_glob_bit(
                                &mi->glob_ambiguous,
                                local_name,
                                ns_bit
                            );
                        }
                        else
                        {
                            emit_import_conflict_diag(
                                "type",
                                local_name,
                                import_span
                            );
                        }
                    }
                    else if (prev_is_glob)
                    {
                        mod_set_glob_bit(
                            &mi->glob_ambiguous,
                            local_name,
                            ns_bit
                        );
                    }
                }
                else if (!is_glob && prev_is_glob)
                {
                    mod_clear_glob_bit(&mi->glob_origins, local_name, ns_bit);
                    mod_clear_glob_bit(&mi->glob_ambiguous, local_name, ns_bit);
                }
                break;
            }

        case EXP_PROC:
            {
                void *existing = strmap_get_ptr(&mi->procs, local_name);
                if (existing == nullptr)
                {
                    strmap_put_ptr(&mi->procs, local_name, exp->proc);
                    if (is_glob)
                    {
                        mod_set_glob_bit(&mi->glob_origins, local_name, ns_bit);
                    }
                }
                else if (existing != exp->proc)
                {
                    if (!is_glob)
                    {
                        if (prev_is_glob)
                        {
                            strmap_put_ptr(&mi->procs, local_name, exp->proc);
                            mod_clear_glob_bit(
                                &mi->glob_origins,
                                local_name,
                                ns_bit
                            );
                            mod_clear_glob_bit(
                                &mi->glob_ambiguous,
                                local_name,
                                ns_bit
                            );
                        }
                        else
                        {
                            emit_import_conflict_diag(
                                "procedure",
                                local_name,
                                import_span
                            );
                        }
                    }
                    else if (prev_is_glob)
                    {
                        mod_set_glob_bit(
                            &mi->glob_ambiguous,
                            local_name,
                            ns_bit
                        );
                    }
                }
                else if (!is_glob && prev_is_glob)
                {
                    mod_clear_glob_bit(&mi->glob_origins, local_name, ns_bit);
                    mod_clear_glob_bit(&mi->glob_ambiguous, local_name, ns_bit);
                }
                break;
            }

        case EXP_GLOBAL:
            {
                void *existing = scope_lookup_local(&mi->scope, local_name);
                if (existing == nullptr)
                {
                    strmap_put_ptr(
                        &mi->scope.symbols,
                        local_name,
                        exp->global->sym
                    );
                    if (is_glob)
                    {
                        mod_set_glob_bit(&mi->glob_origins, local_name, ns_bit);
                    }
                }
                else if (existing != exp->global->sym)
                {
                    if (!is_glob)
                    {
                        if (prev_is_glob)
                        {
                            strmap_put_ptr(
                                &mi->scope.symbols,
                                local_name,
                                exp->global->sym
                            );
                            mod_clear_glob_bit(
                                &mi->glob_origins,
                                local_name,
                                ns_bit
                            );
                            mod_clear_glob_bit(
                                &mi->glob_ambiguous,
                                local_name,
                                ns_bit
                            );
                        }
                        else
                        {
                            emit_import_conflict_diag(
                                "symbol",
                                local_name,
                                import_span
                            );
                        }
                    }
                    else if (prev_is_glob)
                    {
                        mod_set_glob_bit(
                            &mi->glob_ambiguous,
                            local_name,
                            ns_bit
                        );
                    }
                }
                else if (!is_glob && prev_is_glob)
                {
                    mod_clear_glob_bit(&mi->glob_origins, local_name, ns_bit);
                    mod_clear_glob_bit(&mi->glob_ambiguous, local_name, ns_bit);
                }
                break;
            }

        case EXP_NAMESPACE:
            {
                void *existing = strmap_get_ptr(&mi->namespaces, local_name);
                if (existing == nullptr)
                {
                    strmap_put_ptr(&mi->namespaces, local_name, exp->ns_mod);
                    if (is_glob)
                    {
                        mod_set_glob_bit(&mi->glob_origins, local_name, ns_bit);
                    }
                }
                else if (existing != exp->ns_mod)
                {
                    if (!is_glob)
                    {
                        if (prev_is_glob)
                        {
                            strmap_put_ptr(
                                &mi->namespaces,
                                local_name,
                                exp->ns_mod
                            );
                            mod_clear_glob_bit(
                                &mi->glob_origins,
                                local_name,
                                ns_bit
                            );
                            mod_clear_glob_bit(
                                &mi->glob_ambiguous,
                                local_name,
                                ns_bit
                            );
                        }
                        else
                        {
                            emit_import_conflict_diag(
                                "module namespace",
                                local_name,
                                import_span
                            );
                        }
                    }
                    else if (prev_is_glob)
                    {
                        mod_set_glob_bit(
                            &mi->glob_ambiguous,
                            local_name,
                            ns_bit
                        );
                    }
                }
                else if (!is_glob && prev_is_glob)
                {
                    mod_clear_glob_bit(&mi->glob_origins, local_name, ns_bit);
                    mod_clear_glob_bit(&mi->glob_ambiguous, local_name, ns_bit);
                }
                break;
            }
    }

    if (reexport_vis != VIS_PRIVATE)
    {
        ExportEntry *prev_exp =
            (ExportEntry *)strmap_get_ptr(&mi->exports, local_name);
        if (!is_glob && prev_exp != nullptr && prev_exp->is_glob_export)
        {
            // Explicit re-export always supersedes any prior wildcard re-export
            prev_exp = nullptr;
        }
        if (prev_exp != nullptr && !export_same_target(prev_exp, exp))
        {
            if (!is_glob)
            {
                if (!prev_exp->is_glob_export)
                {
                    emit_import_conflict_diag(
                        "re-export",
                        local_name,
                        import_span
                    );
                    return;
                }
                // Explicit re-export shadows a prior wildcard re-export
                prev_exp = nullptr;
            }
            else
            {
                if (prev_exp->is_glob_export)
                {
                    prev_exp->is_ambiguous = true;
                }
                return;
            }
        }
        if (prev_exp == nullptr)
        {
            Visibility eff_vis = reexport_vis;
            if (reexport_vis > exp->vis)
            {
                if (!is_glob)
                {
                    char title_buf[512] = {};
                    (void)snprintf(
                        title_buf,
                        sizeof(title_buf),
                        "cannot re-export '" STR_FMT
                        "' with broader visibility",
                        STR_ARG(local_name)
                    );
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .title       = title_buf,
                        .primary     = import_span,
                        .primary_msg = "re-export visibility exceeds original "
                                       "declaration visibility",
                        .secondary   = exp->span,
                        .secondary_msg = "symbol originally exported here",
                    };
                    diag_emit(&d);
                }
                eff_vis = exp->vis;
            }
            ExportEntry *re    = arena_push(ctx->arena, ExportEntry);
            *re                = *exp;
            re->vis            = eff_vis;
            re->source_mod     = mi;
            re->span           = import_span;
            re->is_glob_export = is_glob;
            re->is_ambiguous   = exp->is_ambiguous;
            strmap_put_ptr(&mi->exports, local_name, re);
        }
    }
}

static void bind_module_imports(SemaCtx *ctx, ModInfo *mi)
{
    ctx->cur_mod = mi;

    for (const ImportDecl *imp = mi->mod->ast.imports; imp != nullptr;
         imp                   = imp->next)
    {
        ModInfo *target = find_mod_info(ctx, imp->target);
        if (target == nullptr)
        {
            continue;
        }

        switch (imp->kind)
        {
            case IMP_NAMESPACE:
                {
                    ModInfo *prev_ns =
                        (ModInfo *)strmap_get_ptr(&mi->namespaces, imp->alias);
                    if (prev_ns != nullptr && prev_ns != target)
                    {
                        if (mod_has_glob_bit(
                                &mi->glob_origins,
                                imp->alias,
                                GLOB_NS_NAMESPACE
                            ))
                        {
                            mod_clear_glob_bit(
                                &mi->glob_origins,
                                imp->alias,
                                GLOB_NS_NAMESPACE
                            );
                            mod_clear_glob_bit(
                                &mi->glob_ambiguous,
                                imp->alias,
                                GLOB_NS_NAMESPACE
                            );
                        }
                        else
                        {
                            emit_import_conflict_diag(
                                "module namespace",
                                imp->alias,
                                imp->span
                            );
                        }
                    }
                    strmap_put_ptr(&mi->namespaces, imp->alias, target);
                    if (g_lsp_index != nullptr)
                    {
                        lsp_record_import(
                            imp->vis,
                            imp->alias,
                            mi->mod->canon_path,
                            target->mod->canon_path,
                            target->mod->ast.doc
                        );
                        lsp_record_module_ref(
                            imp->alias,
                            imp->span,
                            target->mod->canon_path,
                            target->mod->ast.doc
                        );
                    }

                    if (imp->vis != VIS_PRIVATE)
                    {
                        ExportEntry *prev_exp = (ExportEntry *)
                            strmap_get_ptr(&mi->exports, imp->alias);
                        if (prev_exp != nullptr &&
                            !(prev_exp->kind == EXP_NAMESPACE &&
                              prev_exp->ns_mod == target))
                        {
                            emit_import_conflict_diag(
                                "re-export",
                                imp->alias,
                                imp->span
                            );
                        }
                        else if (prev_exp == nullptr)
                        {
                            ExportEntry *re =
                                arena_push(ctx->arena, ExportEntry);
                            *re = (ExportEntry){
                                .kind       = EXP_NAMESPACE,
                                .vis        = imp->vis,
                                .source_mod = mi,
                                .span       = imp->span,
                                .ns_mod     = target,
                            };
                            strmap_put_ptr(&mi->exports, imp->alias, re);
                        }
                    }
                    break;
                }

            case IMP_SELECTIVE:
                {
                    for (const ImportItem *it = imp->items; it != nullptr;
                         it                   = it->next)
                    {
                        if (str_eq_cstr(it->name, "self"))
                        {
                            Str ns_alias =
                                str_eq_cstr(it->alias, "self")
                                    ? sema_last_dot_segment(imp->path)
                                    : it->alias;
                            ExportEntry self_exp = {
                                .kind       = EXP_NAMESPACE,
                                .vis        = VIS_PUB,
                                .source_mod = target,
                                .span       = it->span,
                                .ns_mod     = target,
                            };
                            bind_imported_export(
                                ctx,
                                mi,
                                ns_alias,
                                &self_exp,
                                imp->vis,
                                it->span,
                                false
                            );
                            if (g_lsp_index != nullptr)
                            {
                                lsp_record_import(
                                    imp->vis,
                                    ns_alias,
                                    mi->mod->canon_path,
                                    target->mod->canon_path,
                                    target->mod->ast.doc
                                );
                                lsp_record_module_ref(
                                    ns_alias,
                                    it->span,
                                    target->mod->canon_path,
                                    target->mod->ast.doc
                                );
                            }
                            continue;
                        }
                        ExportEntry *exp =
                            lookup_mod_export(ctx, target, it->name, it->span);
                        bind_imported_export(
                            ctx,
                            mi,
                            it->alias,
                            exp,
                            imp->vis,
                            it->span,
                            false
                        );
                        if (g_lsp_index != nullptr)
                        {
                            if (exp->kind == EXP_NAMESPACE)
                            {
                                lsp_record_import(
                                    imp->vis,
                                    it->alias,
                                    mi->mod->canon_path,
                                    exp->ns_mod->mod->canon_path,
                                    exp->ns_mod->mod->ast.doc
                                );
                            }
                            else
                            {
                                lsp_record_import_ext(
                                    IMP_SELECTIVE,
                                    imp->vis,
                                    it->alias,
                                    it->name,
                                    mi->mod->canon_path,
                                    target->mod->canon_path,
                                    STR_EMPTY
                                );
                            }
                            Span use_sp =
                                span_make(it->name.ptr, (u32)it->name.len);
                            switch (exp->kind)
                            {
                                case EXP_TYPE:
                                    {
                                        StrBuilder hsb =
                                            sb_init(g_lsp_index->arena);
                                        sb_append_cstr(&hsb, "type ");
                                        sb_append_str(
                                            &hsb,
                                            exp->type_entry->name
                                        );
                                        (void)lsp_mark_pkg(
                                            lsp_record_typed(
                                                lsp_kind_for_type_entry(
                                                    exp->type_entry,
                                                    exp->type_entry->resolved
                                                ),
                                                false,
                                                exp->vis != VIS_PRIVATE,
                                                exp->type_entry->name,
                                                STR_EMPTY,
                                                nullptr,
                                                use_sp,
                                                span_make(
                                                    exp->type_entry->name.ptr,
                                                    (
                                                        u32
                                                    )exp->type_entry->name.len
                                                ),
                                                sb_as_str(&hsb),
                                                exp->type_entry->kind ==
                                                        TY_DECL_STRUCT
                                                    ? exp->type_entry
                                                          ->struct_decl->doc
                                                : exp->type_entry->kind ==
                                                        TY_DECL_ENUM
                                                    ? exp->type_entry->enum_decl
                                                          ->doc
                                                    : exp->type_entry
                                                          ->alias_decl->doc
                                            ),
                                            exp->vis
                                        );
                                        break;
                                    }
                                case EXP_PROC:
                                    {
                                        StrBuilder hsb =
                                            sb_init(g_lsp_index->arena);
                                        sb_append_cstr(&hsb, "proc ");
                                        sb_append_str(&hsb, exp->proc->name);
                                        (void)lsp_mark_pkg(
                                            lsp_record_typed(
                                                LSP_SYM_PROC,
                                                false,
                                                exp->vis != VIS_PRIVATE,
                                                exp->proc->name,
                                                STR_EMPTY,
                                                nullptr,
                                                use_sp,
                                                span_make(
                                                    exp->proc->name.ptr,
                                                    (u32)exp->proc->name.len
                                                ),
                                                sb_as_str(&hsb),
                                                exp->proc->doc
                                            ),
                                            exp->vis
                                        );
                                        break;
                                    }
                                case EXP_GLOBAL:
                                    {
                                        StrBuilder hsb =
                                            sb_init(g_lsp_index->arena);
                                        sb_append_cstr(
                                            &hsb,
                                            exp->global->decl->is_const
                                                ? "const "
                                                : "mut "
                                        );
                                        sb_append_str(
                                            &hsb,
                                            exp->global->decl->name
                                        );
                                        (void)lsp_mark_pkg(
                                            lsp_record_typed(
                                                LSP_SYM_GLOBAL,
                                                false,
                                                exp->vis != VIS_PRIVATE,
                                                exp->global->decl->name,
                                                STR_EMPTY,
                                                nullptr,
                                                use_sp,
                                                span_make(
                                                    exp->global->decl->name.ptr,
                                                    (
                                                        u32
                                                    )exp->global->decl->name.len
                                                ),
                                                sb_as_str(&hsb),
                                                exp->global->decl->doc
                                            ),
                                            exp->vis
                                        );
                                        break;
                                    }
                                case EXP_NAMESPACE:
                                    lsp_record_module_ref(
                                        it->name,
                                        use_sp,
                                        exp->ns_mod->mod->canon_path,
                                        exp->ns_mod->mod->ast.doc
                                    );
                                    break;
                            }
                        }
                    }
                    break;
                }

            case IMP_GLOB:
                {
                    if (g_lsp_index != nullptr)
                    {
                        lsp_record_import_ext(
                            IMP_GLOB,
                            imp->vis,
                            STR_EMPTY,
                            STR_EMPTY,
                            mi->mod->canon_path,
                            target->mod->canon_path,
                            target->mod->ast.doc
                        );
                        lsp_record_module_ref(
                            imp->path,
                            imp->span,
                            target->mod->canon_path,
                            target->mod->ast.doc
                        );
                    }
                    for (usize i = 0; i < target->exports.cap; i++)
                    {
                        if (!target->exports.slots[i].occupied)
                        {
                            continue;
                        }
                        Str          sym_name = target->exports.slots[i].key;
                        ExportEntry *exp =
                            (ExportEntry *)target->exports.slots[i].val;
                        if (!is_vis_allowed(mi, exp->source_mod, exp->vis))
                        {
                            continue;
                        }
                        bind_imported_export(
                            ctx,
                            mi,
                            sym_name,
                            exp,
                            imp->vis,
                            imp->span,
                            true
                        );
                    }
                    break;
                }
        }
    }
}

static void
lsp_collect_gen_type_params(Arena *arena, GenEnv *env, const TypeExpr *te)
{
    if (te == nullptr)
    {
        return;
    }
    switch (te->kind)
    {
        case TYE_GENERIC_PARAM:
            if (gen_env_lookup(env, te->name) == nullptr)
            {
                GenBind *b = arena_push(arena, GenBind);
                *b         = (GenBind){
                            .next     = env->binds,
                            .name     = te->name,
                            .is_const = false,
                            .ty       = &ty_error,
                };
                env->binds = b;
            }
            return;
        case TYE_GENERIC_INST:
            for (const TypeArg *a = te->type_args; a != nullptr; a = a->next)
            {
                lsp_collect_gen_type_params(arena, env, a->type_expr);
            }
            return;
        case TYE_PTR:
        case TYE_MPTR:
        case TYE_REF:
        case TYE_ARRAY:
        case TYE_SLICE:
            lsp_collect_gen_type_params(arena, env, te->inner);
            return;
        case TYE_ERR_UNION:
            lsp_collect_gen_type_params(arena, env, te->err_type);
            lsp_collect_gen_type_params(arena, env, te->inner);
            return;
        case TYE_FN:
            for (const Param *p = te->params; p != nullptr; p = p->next)
            {
                lsp_collect_gen_type_params(arena, env, p->type_expr);
            }
            lsp_collect_gen_type_params(arena, env, te->inner);
            return;
        case TYE_NAME:
            return;
    }
}

static void lsp_index_generic_proc(SemaCtx *ctx, ModInfo *mi, Proc *tmpl)
{
    if (g_lsp_index == nullptr || tmpl == nullptr || tmpl->body == nullptr)
    {
        return;
    }

    SemaSavedState saved;
    sema_save_state(ctx, &saved);
    GenEnv *saved_env = ctx->gen_env;
    diag_suppress_begin();

    jmp_buf renv;
    bool    pushed = diag_recover_push(&renv);
    if (!pushed || setjmp(renv) == 0)
    {
        GenEnv env = {};
        for (const GenericParam *gp = tmpl->owner_gen_params; gp != nullptr;
             gp                     = gp->next)
        {
            if (gen_env_lookup(&env, gp->name) == nullptr)
            {
                GenBind *b = arena_push(ctx->arena, GenBind);
                *b         = (GenBind){
                            .next      = env.binds,
                            .name      = gp->name,
                            .is_const  = gp->is_const,
                            .ty        = gp->is_const ? &ty_i64 : &ty_error,
                            .const_val = gp->is_const ? 1 : 0,
                };
                env.binds = b;
            }
        }
        for (const Param *p = tmpl->params; p != nullptr; p = p->next)
        {
            if (p->is_const_param)
            {
                if (gen_env_lookup(&env, p->name) == nullptr)
                {
                    GenBind *b = arena_push(ctx->arena, GenBind);
                    *b         = (GenBind){
                                .next      = env.binds,
                                .name      = p->name,
                                .is_const  = true,
                                .ty        = &ty_i64,
                                .const_val = 1,
                    };
                    env.binds = b;
                }
            }
            else if (p->is_type_param)
            {
                if (gen_env_lookup(&env, p->name) == nullptr)
                {
                    GenBind *b = arena_push(ctx->arena, GenBind);
                    *b         = (GenBind){
                                .next     = env.binds,
                                .name     = p->name,
                                .is_const = false,
                                .ty       = &ty_error,
                    };
                    env.binds = b;
                }
            }
            else if (p->is_pack)
            {
                Type **dummy_tys = arena_push_array(ctx->arena, Type *, 1);
                Str   *dummy_nms = arena_push_array(ctx->arena, Str, 1);
                dummy_tys[0]     = &ty_error;
                dummy_nms[0]     = STR_LIT("__tnc_pack_0");
                Str pty_name     = (p->type_expr != nullptr &&
                                p->type_expr->kind == TYE_GENERIC_PARAM)
                                       ? p->type_expr->name
                                       : p->name;
                gen_env_add_pack(
                    ctx->arena,
                    &env,
                    pty_name,
                    p->name,
                    dummy_tys,
                    dummy_nms,
                    1
                );
            }
            else
            {
                lsp_collect_gen_type_params(ctx->arena, &env, p->type_expr);
            }
        }
        lsp_collect_gen_type_params(ctx->arena, &env, tmpl->ret_type_expr);

        ctx->cur_mod = mi;
        ctx->gen_env = &env;

        bool  has_pack       = false;
        Param phead          = {};
        Param *volatile pcur = &phead;
        for (const Param *volatile p = tmpl->params; p != nullptr; p = p->next)
        {
            if (p->is_type_param || p->is_const_param)
            {
                continue;
            }
            if (p->is_pack)
            {
                has_pack  = true;
                Param *np = arena_push(ctx->arena, Param);
                *np       = *p;
                np->next  = nullptr;
                np->ty    = &ty_error;
                pcur = pcur->next = np;
                continue;
            }
            Param *np = arena_push(ctx->arena, Param);
            *np       = *p;
            np->next  = nullptr;
            np->ty    = &ty_error;
            if (p->type_expr != nullptr)
            {
                SemaSavedState psaved;
                sema_save_state(ctx, &psaved);
                jmp_buf prenv;
                bool    ppushed = diag_recover_push(&prenv);
                if (!ppushed || setjmp(prenv) == 0)
                {
                    np->ty = resolve_type_expr(
                        ctx,
                        p->type_expr,
                        "unknown parameter type",
                        false
                    );
                    if (ppushed)
                    {
                        diag_recover_pop();
                    }
                }
                else
                {
                    sema_restore_state(ctx, &psaved);
                    reset_visiting_type_entries(ctx);
                    np->ty = &ty_error;
                }
            }
            pcur = pcur->next = np;
        }

        Type *ret_ty = &ty_void;
        if (tmpl->ret_type_expr != nullptr)
        {
            SemaSavedState rsaved;
            sema_save_state(ctx, &rsaved);
            jmp_buf rrenv;
            bool    rpushed = diag_recover_push(&rrenv);
            if (!rpushed || setjmp(rrenv) == 0)
            {
                ret_ty = resolve_type_expr(
                    ctx,
                    tmpl->ret_type_expr,
                    "unknown return type",
                    true
                );
                if (rpushed)
                {
                    diag_recover_pop();
                }
            }
            else
            {
                sema_restore_state(ctx, &rsaved);
                reset_visiting_type_entries(ctx);
                ret_ty = &ty_error;
            }
        }

        Proc *inst        = arena_push(ctx->arena, Proc);
        *inst             = *tmpl;
        inst->next        = nullptr;
        inst->is_generic  = false;
        inst->is_exported = false;
        inst->params      = phead.next;
        inst->ret_ty      = ret_ty;
        inst->body        = clone_node(ctx->arena, tmpl->body);

        if (!has_pack)
        {
            analyze_proc(ctx, mi, inst);
        }

        if (pushed)
        {
            diag_recover_pop();
        }
    }
    else
    {
        sema_restore_state(ctx, &saved);
        reset_visiting_type_entries(ctx);
        reset_visiting_globals(ctx);
    }

    ctx->cur_mod = saved.cur_mod;
    ctx->gen_env = saved_env;
    diag_suppress_end();
}

Program sema_analyze_modules(Arena *arena, Module *first_mod)
{
    SemaCtx ctx = {
        .arena                 = arena,
        .cur_mod               = nullptr,
        .mods_head             = nullptr,
        .mods_tail             = nullptr,
        .cur_proc              = nullptr,
        .loop_depth            = 0,
        .resolved_structs_head = nullptr,
        .resolved_structs_tail = nullptr,
        .resolved_head         = nullptr,
        .resolved_tail         = nullptr,
    };

    ctx.mod_by_ptr    = u64map_init(arena);
    ctx.mod_by_id     = u64map_init(arena);
    ctx.type_to_entry = u64map_init(arena);
    ctx.mono_types    = strmap_init(arena);
    ctx.mono_aliases  = strmap_init(arena);
    ctx.mono_procs    = strmap_init(arena);

    // Build ModInfo list (in post-order: dependencies before dependents).
    for (Module *m = first_mod; m != nullptr; m = m->next)
    {
        ModInfo *mi = arena_push(arena, ModInfo);
        *mi         = (ModInfo){
                    .next           = nullptr,
                    .mod            = m,
                    .scope          = scope_create(arena, nullptr),
                    .types          = strmap_init(arena),
                    .procs          = strmap_init(arena),
                    .namespaces     = strmap_init(arena),
                    .c_namespaces   = strmap_init(arena),
                    .exports        = strmap_init(arena),
                    .glob_origins   = strmap_init(arena),
                    .glob_ambiguous = strmap_init(arena),
        };
        (void)u64map_put_ptr(&ctx.mod_by_ptr, (u64)(uptr)m, mi);
        (void)u64map_put_ptr(&ctx.mod_by_id, (u64)m->id, mi);
        if (ctx.mods_tail == nullptr)
        {
            ctx.mods_head = mi;
            ctx.mods_tail = mi;
        }
        else
        {
            ctx.mods_tail->next = mi;
            ctx.mods_tail       = mi;
        }
    }

    // Pass 0a: register all local types, globals, and procedure shells per
    // module.
    for (ModInfo *mi = ctx.mods_head; mi != nullptr; mi = mi->next)
    {
        ctx.cur_mod  = mi;
        Program *prg = &mi->mod->ast;

        for (TypeAliasDecl *td = prg->aliases; td != nullptr; td = td->next)
        {
            validate_tags(td->tags, TAG_TARGET_OTHER, false);
            TypeEntry *e = arena_push(arena, TypeEntry);
            *e           = (TypeEntry){
                          .kind       = TY_DECL_ALIAS,
                          .vis        = td->vis,
                          .owner      = mi,
                          .name       = td->name,
                          .span       = td->span,
                          .alias_decl = td,
            };
            register_type_entry(&ctx, mi, e);
        }

        for (EnumDecl *ed = prg->enums; ed != nullptr; ed = ed->next)
        {
            validate_tags(ed->tags, TAG_TARGET_OTHER, false);
            ed->ty               = ty_make_enum(arena, ed->name, &ty_i32);
            ed->ty->owner_mod_id = mi->mod->id;
            ed->ty->owner_pkg    = mi->mod->pkg;
            ed->ty->c_name       = arena_push_cstr(
                arena,
                make_mangled_name(arena, mi->mod->id, ed->name)
            );
            TypeEntry *e = arena_push(arena, TypeEntry);
            *e           = (TypeEntry){
                          .kind      = TY_DECL_ENUM,
                          .vis       = ed->vis,
                          .owner     = mi,
                          .name      = ed->name,
                          .span      = ed->span,
                          .resolved  = ed->ty,
                          .enum_decl = ed,
            };
            register_type_entry(&ctx, mi, e);
            (void)u64map_put_ptr(&ctx.type_to_entry, (u64)(uptr)ed->ty, e);
        }

        for (ExternImport *ei = prg->extern_imports; ei != nullptr;
             ei               = ei->next)
        {
            strmap_put_ptr(&mi->c_namespaces, ei->ns_name, (void *)1);
        }

        for (StructDecl *sd = prg->structs; sd != nullptr; sd = sd->next)
        {
            validate_tags(sd->tags, TAG_TARGET_STRUCT, false);
            sd->ty               = sd->is_union ? ty_make_union(arena, sd->name)
                                                : ty_make_struct(arena, sd->name);
            sd->ty->owner_mod_id = mi->mod->id;
            sd->ty->owner_pkg    = mi->mod->pkg;
            sd->ty->is_opaque    = sd->is_opaque;
            for (const Tag *t = sd->tags; t != nullptr; t = t->next)
            {
                if (t->kind == TAG_ALIGN)
                {
                    sd->ty->align_override = (usize)t->int_val;
                }
                else if (t->kind == TAG_C_STRUCT)
                {
                    sd->ty->is_c_struct = true;
                }
            }
            if (sd->ty->is_c_struct || sd->is_header_extern)
            {
                sd->ty->c_name = arena_push_cstr(arena, sd->name);
            }
            else
            {
                sd->ty->c_name = arena_push_cstr(
                    arena,
                    make_mangled_name(arena, mi->mod->id, sd->name)
                );
            }

            TypeEntry *e = arena_push(arena, TypeEntry);
            *e           = (TypeEntry){
                          .kind        = TY_DECL_STRUCT,
                          .vis         = sd->vis,
                          .owner       = mi,
                          .name        = sd->name,
                          .span        = sd->span,
                          .resolved    = sd->ty,
                          .struct_decl = sd,
            };
            register_type_entry(&ctx, mi, e);
            (void)u64map_put_ptr(&ctx.type_to_entry, (u64)(uptr)sd->ty, e);
        }

        mi->global_entries = register_globals(&ctx, mi, prg->globals);

        for (Proc *fn = prg->procs; fn != nullptr; fn = fn->next)
        {
            register_proc_shell(&ctx, mi, fn);
        }
    }

    // Pass 0b: bind imports and re-exports in post-order.
    for (ModInfo *volatile mi = ctx.mods_head; mi != nullptr; mi = mi->next)
    {
        SemaSavedState saved;
        sema_save_state(&ctx, &saved);
        jmp_buf renv;
        bool    pushed = diag_recover_push(&renv);
        if (!pushed || setjmp(renv) == 0)
        {
            bind_module_imports(&ctx, mi);
            if (pushed)
            {
                diag_recover_pop();
            }
        }
        else
        {
            sema_restore_state(&ctx, &saved);
        }
    }

    // Pass 0c: resolve type aliases, enum variants, struct fields, and proc
    // signatures.
    for (ModInfo *volatile mi = ctx.mods_head; mi != nullptr; mi = mi->next)
    {
        if (tinoc_is_cancelled())
        {
            break;
        }
        ctx.cur_mod  = mi;
        Program *prg = &mi->mod->ast;

        for (TypeAliasDecl *volatile td = prg->aliases; td != nullptr;
             td                         = td->next)
        {
            if (td->gen_params != nullptr)
            {
                if (g_lsp_index != nullptr)
                {
                    TypeEntry *e =
                        (TypeEntry *)strmap_get_ptr(&mi->types, td->name);
                    Span asp = span_make(td->name.ptr, (u32)td->name.len);
                    (void)lsp_mark_pkg(
                        lsp_record_typed(
                            LSP_SYM_ALIAS,
                            true,
                            td->vis != VIS_PRIVATE,
                            td->name,
                            STR_EMPTY,
                            nullptr,
                            asp,
                            asp,
                            lsp_fmt_generic_type_entry_hover(
                                g_lsp_index->arena,
                                e
                            ),
                            td->doc
                        ),
                        td->vis
                    );
                    lsp_record_gen_params(td->gen_params);
                    lsp_record_type_expr_gen_params(td->target);
                }
                continue;
            }

            SemaSavedState saved;
            sema_save_state(&ctx, &saved);
            jmp_buf renv;
            bool    pushed = diag_recover_push(&renv);
            if (!pushed || setjmp(renv) == 0)
            {
                TypeEntry *e =
                    (TypeEntry *)strmap_get_ptr(&mi->types, td->name);
                Type *ty = resolve_type_entry(&ctx, e, td->span);

                if (g_lsp_index != nullptr)
                {
                    Span asp = span_make(td->name.ptr, (u32)td->name.len);
                    lsp_mark_pkg(
                        lsp_record_typed(
                            LSP_SYM_ALIAS,
                            true,
                            td->vis != VIS_PRIVATE,
                            td->name,
                            STR_EMPTY,
                            ty_name(ty),
                            asp,
                            asp,
                            lsp_fmt_type_hover(g_lsp_index->arena, ty, e),
                            td->doc
                        ),
                        td->vis
                    );
                }
                if (pushed)
                {
                    diag_recover_pop();
                }
            }
            else
            {
                sema_restore_state(&ctx, &saved);
                reset_visiting_type_entries(&ctx);
                TypeEntry *e =
                    (TypeEntry *)strmap_get_ptr(&mi->types, td->name);
                if (e != nullptr)
                {
                    e->state = RES_RESOLVED;
                    if (e->resolved == nullptr)
                    {
                        e->resolved = &ty_error;
                    }
                }
            }
        }

        for (EnumDecl *volatile ed = prg->enums; ed != nullptr; ed = ed->next)
        {
            if (ed->gen_params != nullptr)
            {
                if (g_lsp_index != nullptr)
                {
                    TypeEntry *e =
                        (TypeEntry *)strmap_get_ptr(&mi->types, ed->name);
                    bool      is_pub = ed->vis != VIS_PRIVATE;
                    Span      esp = span_make(ed->name.ptr, (u32)ed->name.len);
                    LspEntry *ee  = lsp_mark_pkg(
                        lsp_record_full(
                            LSP_SYM_ENUM,
                            true,
                            is_pub,
                            ed->name,
                            STR_EMPTY,
                            esp,
                            esp,
                            lsp_fmt_generic_type_entry_hover(
                                g_lsp_index->arena,
                                e
                            ),
                            ed->doc
                        ),
                        ed->vis
                    );
                    lsp_set_decl_end(ee, lsp_find_brace_block_end(ed->span));
                    lsp_record_gen_params(ed->gen_params);
                    for (const VariantDecl *vd = ed->variants; vd != nullptr;
                         vd                    = vd->next)
                    {
                        StrBuilder hsb = sb_init(g_lsp_index->arena);
                        sb_append_str(&hsb, ed->name);
                        sb_append_char(&hsb, '.');
                        sb_append_str(&hsb, vd->name);
                        Span vsp = span_make(vd->name.ptr, (u32)vd->name.len);
                        (void)lsp_mark_pkg(
                            lsp_record_full(
                                LSP_SYM_ENUM_VARIANT,
                                true,
                                is_pub,
                                vd->name,
                                ed->name,
                                vsp,
                                vsp,
                                sb_as_str(&hsb),
                                vd->doc
                            ),
                            ed->vis
                        );
                    }
                }
                continue;
            }
            SemaSavedState saved;
            sema_save_state(&ctx, &saved);
            jmp_buf renv;
            bool    pushed = diag_recover_push(&renv);
            if (!pushed || setjmp(renv) == 0)
            {
                resolve_enum_decl(&ctx, mi, ed);
                if (pushed)
                {
                    diag_recover_pop();
                }
            }
            else
            {
                sema_restore_state(&ctx, &saved);
                reset_visiting_type_entries(&ctx);
            }
        }

        for (StructDecl *volatile sd = prg->structs; sd != nullptr;
             sd                      = sd->next)
        {
            if (sd->gen_params != nullptr)
            {
                if (g_lsp_index != nullptr)
                {
                    TypeEntry *e =
                        (TypeEntry *)strmap_get_ptr(&mi->types, sd->name);
                    Span      ssp = span_make(sd->name.ptr, (u32)sd->name.len);
                    LspEntry *se  = lsp_mark_pkg(
                        lsp_record_full(
                            sd->is_union ? LSP_SYM_UNION : LSP_SYM_STRUCT,
                            true,
                            sd->vis != VIS_PRIVATE,
                            sd->name,
                            STR_EMPTY,
                            ssp,
                            ssp,
                            lsp_fmt_generic_type_entry_hover(
                                g_lsp_index->arena,
                                e
                            ),
                            sd->doc
                        ),
                        sd->vis
                    );
                    lsp_set_decl_end(se, lsp_find_brace_block_end(sd->span));
                    lsp_record_gen_params(sd->gen_params);
                    for (const FieldDecl *fd = sd->fields; fd != nullptr;
                         fd                  = fd->next)
                    {
                        StrBuilder tsb = sb_init(g_lsp_index->arena);
                        lsp_sb_append_type_expr(&tsb, fd->type_expr);
                        Str        fty_str = sb_as_str(&tsb);
                        StrBuilder hsb     = sb_init(g_lsp_index->arena);
                        sb_append_cstr(&hsb, "(field) ");
                        sb_append_str(&hsb, sd->name);
                        sb_append_char(&hsb, '.');
                        sb_append_str(&hsb, fd->name);
                        sb_append_cstr(&hsb, ": ");
                        sb_append_str(&hsb, fty_str);
                        Span fsp = span_make(fd->name.ptr, (u32)fd->name.len);
                        (void)lsp_mark_pkg(
                            lsp_record_typed(
                                LSP_SYM_FIELD,
                                true,
                                fd->vis != VIS_PRIVATE,
                                fd->name,
                                sd->name,
                                arena_push_cstr(g_lsp_index->arena, fty_str),
                                fsp,
                                fsp,
                                sb_as_str(&hsb),
                                fd->doc
                            ),
                            fd->vis
                        );
                        lsp_record_type_expr_gen_params(fd->type_expr);
                    }
                }
                continue;
            }
            SemaSavedState saved;
            sema_save_state(&ctx, &saved);
            jmp_buf renv;
            bool    pushed = diag_recover_push(&renv);
            if (!pushed || setjmp(renv) == 0)
            {
                resolve_struct_fields(&ctx, mi, sd);
                if (pushed)
                {
                    diag_recover_pop();
                }
            }
            else
            {
                sema_restore_state(&ctx, &saved);
                reset_visiting_type_entries(&ctx);
            }
        }

        for (Proc *volatile fn = prg->procs; fn != nullptr; fn = fn->next)
        {
            if (fn->is_generic)
            {
                if (g_lsp_index != nullptr)
                {
                    Span       fsp = span_make(fn->name.ptr, (u32)fn->name.len);
                    StrBuilder rsb = sb_init(g_lsp_index->arena);
                    lsp_sb_append_type_expr(&rsb, fn->ret_type_expr);
                    LspEntry *pe = lsp_mark_assoc(
                        lsp_mark_pkg(
                            lsp_record_typed(
                                LSP_SYM_PROC,
                                true,
                                fn->vis != VIS_PRIVATE,
                                fn->name,
                                fn->is_assoc ? fn->owner_name : STR_EMPTY,
                                arena_push_cstr(
                                    g_lsp_index->arena,
                                    sb_as_str(&rsb)
                                ),
                                fsp,
                                fsp,
                                lsp_fmt_generic_proc_hover(
                                    g_lsp_index->arena,
                                    fn
                                ),
                                fn->doc
                            ),
                            fn->vis
                        ),
                        fn
                    );
                    Span full_sp =
                        (fn->body != nullptr && fn->body->span.loc != nullptr &&
                         fn->body->span.len > 0)
                            ? span_join(fn->span, fn->body->span)
                            : lsp_find_brace_block_end(fn->span);
                    lsp_set_decl_end(pe, full_sp);
                    if (fn->is_assoc && fn->recv_kind == RECV_NONE &&
                        fn->owner_span.len > 0)
                    {
                        TypeEntry *ote = (TypeEntry *)
                            strmap_get_ptr(&mi->types, fn->owner_name);
                        if (ote != nullptr)
                        {
                            lsp_record_owner_type_ref(
                                ote,
                                ote->resolved,
                                fn->owner_span
                            );
                        }
                    }
                    for (const GenericParam *gp = fn->owner_gen_params;
                         gp != nullptr;
                         gp = gp->next)
                    {
                        StrBuilder hsb = sb_init(g_lsp_index->arena);
                        sb_append_cstr(
                            &hsb,
                            gp->is_const ? "(const generic) $"
                                         : "(type param) $"
                        );
                        sb_append_str(&hsb, gp->name);
                        Span psp = span_make(gp->name.ptr, (u32)gp->name.len);
                        (void)lsp_record_typed(
                            LSP_SYM_TYPE_PARAM,
                            true,
                            false,
                            gp->name,
                            STR_EMPTY,
                            nullptr,
                            psp,
                            psp,
                            sb_as_str(&hsb),
                            STR_EMPTY
                        );
                    }
                    for (const Param *p = fn->params; p != nullptr; p = p->next)
                    {
                        if (p->is_type_param || p->is_const_param)
                        {
                            StrBuilder hsb = sb_init(g_lsp_index->arena);
                            sb_append_cstr(
                                &hsb,
                                p->is_const_param ? "(const generic) $"
                                                  : "(type param) $"
                            );
                            sb_append_str(&hsb, p->name);
                            Span psp = span_make(p->name.ptr, (u32)p->name.len);
                            (void)lsp_record_typed(
                                LSP_SYM_TYPE_PARAM,
                                true,
                                false,
                                p->name,
                                STR_EMPTY,
                                nullptr,
                                psp,
                                psp,
                                sb_as_str(&hsb),
                                STR_EMPTY
                            );
                        }
                        else
                        {
                            lsp_record_type_expr_gen_params(p->type_expr);
                        }
                    }
                    lsp_record_type_expr_gen_params(fn->ret_type_expr);
                }
                continue;
            }

            SemaSavedState saved;
            sema_save_state(&ctx, &saved);
            jmp_buf renv;
            bool    pushed = diag_recover_push(&renv);
            if (!pushed || setjmp(renv) == 0)
            {
                resolve_proc_sig(&ctx, mi, fn);
                if (pushed)
                {
                    diag_recover_pop();
                }
            }
            else
            {
                sema_restore_state(&ctx, &saved);
                reset_visiting_type_entries(&ctx);
                if (fn->ret_ty == nullptr)
                {
                    fn->ret_ty = &ty_error;
                }
                for (Param *p = fn->params; p != nullptr; p = p->next)
                {
                    if (p->ty == nullptr)
                    {
                        p->ty = &ty_error;
                    }
                }
            }
        }
    }

    // Pass 0d: snapshot & topologically sort all concrete & monomorphized
    // structs across all modules.
    usize total_structs = 0;
    for (ModInfo *mi = ctx.mods_head; mi != nullptr; mi = mi->next)
    {
        for (StructDecl *sd = mi->mod->ast.structs; sd != nullptr;
             sd             = sd->next)
        {
            if (sd->gen_params == nullptr)
            {
                total_structs++;
            }
        }
    }
    for (const TypeEntryNode *tn = ctx.pending_mono_structs; tn != nullptr;
         tn                      = tn->next)
    {
        total_structs++;
    }

    if (total_structs > 0)
    {
        TypeEntry **entries =
            arena_push_array(arena, TypeEntry *, total_structs);
        usize idx = 0;
        for (ModInfo *mi = ctx.mods_head; mi != nullptr; mi = mi->next)
        {
            for (StructDecl *sd = mi->mod->ast.structs; sd != nullptr;
                 sd             = sd->next)
            {
                if (sd->gen_params == nullptr)
                {
                    entries[idx++] =
                        (TypeEntry *)strmap_get_ptr(&mi->types, sd->name);
                }
            }
        }
        for (const TypeEntryNode *tn = ctx.pending_mono_structs; tn != nullptr;
             tn                      = tn->next)
        {
            entries[idx++] = tn->entry;
        }
        for (volatile usize i = 0; i < total_structs; i++)
        {
            SemaSavedState saved;
            sema_save_state(&ctx, &saved);
            jmp_buf renv;
            bool    pushed = diag_recover_push(&renv);
            if (!pushed || setjmp(renv) == 0)
            {
                topo_sort_struct(&ctx, entries[i], entries[i]->span);
                if (pushed)
                {
                    diag_recover_pop();
                }
            }
            else
            {
                sema_restore_state(&ctx, &saved);
                reset_visiting_type_entries(&ctx);
                entries[i]->state = RES_RESOLVED;
            }
        }
    }
    ctx.pending_mono_structs = nullptr;
    ctx.pass0d_done          = true;

    if (g_lsp_index != nullptr)
    {
        lsp_populate_struct_layouts(&ctx);
    }

    // Pass 1: resolve all globals across all modules with cycle detection and
    // topological sorting.
    for (ModInfo *volatile mi = ctx.mods_head; mi != nullptr; mi = mi->next)
    {
        if (tinoc_is_cancelled())
        {
            break;
        }
        for (GlobalEntry *volatile e = mi->global_entries; e != nullptr;
             e                       = e->next)
        {
            if (tinoc_is_cancelled())
            {
                break;
            }
            SemaSavedState saved;
            sema_save_state(&ctx, &saved);
            jmp_buf renv;
            bool    pushed = diag_recover_push(&renv);
            if (!pushed || setjmp(renv) == 0)
            {
                resolve_global(&ctx, e, e->decl->span);
                if (pushed)
                {
                    diag_recover_pop();
                }
            }
            else
            {
                sema_restore_state(&ctx, &saved);
                reset_visiting_globals(&ctx);
                reset_visiting_type_entries(&ctx);
                e->state = RES_RESOLVED;
                if (e->sym->ty == nullptr)
                {
                    e->sym->ty = &ty_error;
                }
            }
        }
    }

    // Pass 2: analyze procedure bodies.
    // In LSP mode on large graphs (or stdlib deps), skip dependency bodies and
    // analyze only the entry module's bodies (preamble model).
    usize total_mods = 0;
    for (const ModInfo *m_cnt = ctx.mods_head; m_cnt != nullptr;
         m_cnt                = m_cnt->next)
    {
        total_mods++;
    }
    bool lsp_skip_deps = g_lsp_index != nullptr &&
                         g_lsp_index->max_dep_body_mods > 0 &&
                         total_mods > (usize)g_lsp_index->max_dep_body_mods;

    for (ModInfo *volatile mi = ctx.mods_head; mi != nullptr; mi = mi->next)
    {
        if (tinoc_is_cancelled())
        {
            break;
        }
        if (g_lsp_index != nullptr && mi != ctx.mods_tail)
        {
            if (mi->mod->pkg == PKG_STD || lsp_skip_deps)
            {
                continue;
            }
        }
        for (Proc *volatile fn = mi->mod->ast.procs; fn != nullptr;
             fn                = fn->next)
        {
            if (tinoc_is_cancelled())
            {
                break;
            }
            if (fn->is_extern)
            {
                continue;
            }
            if (fn->is_generic)
            {
                if (g_lsp_index != nullptr && fn->body != nullptr)
                {
                    lsp_index_generic_proc(&ctx, mi, fn);
                }
                continue;
            }
            SemaSavedState saved;
            sema_save_state(&ctx, &saved);
            jmp_buf renv;
            bool    pushed = diag_recover_push(&renv);
            if (!pushed || setjmp(renv) == 0)
            {
                analyze_proc(&ctx, mi, fn);
                if (pushed)
                {
                    diag_recover_pop();
                }
            }
            else
            {
                sema_restore_state(&ctx, &saved);
                reset_visiting_type_entries(&ctx);
                reset_visiting_globals(&ctx);
            }
        }
    }

    // Pass 3: assemble unified Program for C23 codegen.
    ExternHeader   ehhead = {};
    ExternHeader  *ehcur  = &ehhead;
    TypeAliasDecl  ahead  = {};
    TypeAliasDecl *acur   = &ahead;
    EnumDecl       ehead  = {};
    EnumDecl      *ecur   = &ehead;
    Proc           phead  = {};
    Proc          *pcur   = &phead;

    for (ModInfo *mi = ctx.mods_head; mi != nullptr; mi = mi->next)
    {
        Program *prg = &mi->mod->ast;

        for (ExternHeader *eh = prg->extern_headers; eh != nullptr;)
        {
            ExternHeader *next = eh->next;
            eh->next           = nullptr;
            ehcur = ehcur->next = eh;
            eh                  = next;
        }
        for (TypeAliasDecl *td = prg->aliases; td != nullptr;)
        {
            TypeAliasDecl *next = td->next;
            td->next            = nullptr;
            acur = acur->next = td;
            td                = next;
        }
        for (EnumDecl *ed = prg->enums; ed != nullptr;)
        {
            EnumDecl *next = ed->next;
            ed->next       = nullptr;
            if (ed->gen_params == nullptr)
            {
                ecur = ecur->next = ed;
            }
            ed = next;
        }
        bool is_entry = (mi == ctx.mods_tail);
        bool is_std   = (mi->mod->pkg == PKG_STD);
        for (Proc *fn = prg->procs; fn != nullptr;)
        {
            Proc *next       = fn->next;
            fn->is_entry_mod = is_entry;
            fn->is_std_mod   = is_std;
            fn->next         = nullptr;
            if (!fn->is_generic)
            {
                pcur = pcur->next = fn;
            }
            fn = next;
        }
    }

    // Append monomorphized enums & procedures
    for (EnumDecl *ed = ctx.mono_enums_head; ed != nullptr;)
    {
        EnumDecl *next = ed->next;
        ed->next       = nullptr;
        ecur = ecur->next = ed;
        ed                = next;
    }
    for (Proc *fn = ctx.mono_procs_head; fn != nullptr;)
    {
        Proc *next = fn->next;
        fn->next   = nullptr;
        pcur = pcur->next = fn;
        fn                = next;
    }

    if (g_lsp_index != nullptr)
    {
        g_lsp_scope_lo      = 0;
        g_lsp_scope_hi      = 0;
        g_lsp_proc_scope_lo = 0;
        g_lsp_proc_scope_hi = 0;
        lsp_index_finalize(g_lsp_index);
    }

    return (Program){
        .extern_headers = ehhead.next,
        .aliases        = ahead.next,
        .enums          = ehead.next,
        .structs        = ctx.resolved_structs_head,
        .anon_types     = ctx.anon_types_head,
        .anon_count     = ctx.next_anon_id,
        .globals        = ctx.resolved_head,
        .procs          = phead.next,
    };
}

void sema_analyze(Arena *arena, Program *prog)
{
    Module *single = arena_push(arena, Module);
    *single        = (Module){
               .id   = 1,
               .pkg  = PKG_USER,
               .path = STR_LIT("<input>"),
               .ast  = *prog,
    };
    *prog = sema_analyze_modules(arena, single);
}
