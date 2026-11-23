#ifndef TINOC_UNITY_BUILD
#include "diag.h"
#include "map.h"
#include "sema.h"
#include "str.h"
#include "type.h"
#endif

#include <stdint.h>
#include <stdio.h>
#include <string.h>

// === symbol table & analysis context ===

typedef enum
{
    RES_UNVISITED = 0,
    RES_VISITING,
    RES_RESOLVED,
} ResolveState;

typedef struct GlobalEntry GlobalEntry;
typedef struct Symbol      Symbol;

struct Symbol
{
    Str          name;
    Type        *ty;
    bool         is_mut;
    bool         is_const;
    Span         span;
    GlobalEntry *global_entry; // Non-null for top-level globals
};

struct GlobalEntry
{
    GlobalEntry
           *next; // Original registration list (safe to iterate during DFS)
    Node   *decl; // ND_VAR_DECL AST node
    Symbol *sym;  // Bound symbol in global_scope
    ResolveState state; // 3-state DFS marker for cycle detection
};

typedef struct Scope Scope;

struct Scope
{
    Scope *parent;
    Arena *arena;
    StrMap symbols; // name -> Symbol*
};

typedef struct
{
    Arena *arena;
    Scope *global_scope; // Root scope holding all top-level globals
    StrMap procs;        // name -> Proc*
    Proc
        *cur_proc; // Procedure currently being analyzed (nullptr at file scope)
    u32  loop_depth;     // Active enclosing loop count for break/continue
    Node *resolved_head; // Topologically sorted globals head
    Node *resolved_tail; // Topologically sorted globals tail
} SemaCtx;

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
// unary minus `is_neg` fits cleanly within target integer type `ty`.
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

// Returns true if `node` is `ND_FLOAT`, `ND_POS(ND_FLOAT)`, or
// `ND_NEG(ND_FLOAT)`.
static bool is_float_literal(const Node *node)
{
    if (node == nullptr)
    {
        return false;
    }
    return node->kind == ND_FLOAT ||
           ((node->kind == ND_NEG || node->kind == ND_POS) &&
            node->lhs != nullptr && node->lhs->kind == ND_FLOAT);
}

// Sets the resolved type on a literal (and its inner node if wrapped in
// ND_POS/ND_NEG) so codegen emits matching C suffixes (e.g. `-2.5f`, `-42LL`).
static void set_literal_type(Node *node, Type *ty)
{
    node->ty = ty;
    if ((node->kind == ND_NEG || node->kind == ND_POS) && node->lhs != nullptr)
    {
        node->lhs->ty = ty;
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
    u64  lmag = 0;
    bool lneg = false;
    u64  rmag = 0;
    bool rneg = false;

    bool lhs_is_int   = as_int_literal(lhs_node, &lmag, &lneg);
    bool rhs_is_int   = as_int_literal(rhs_node, &rmag, &rneg);
    bool lhs_is_float = is_float_literal(lhs_node);
    bool rhs_is_float = is_float_literal(rhs_node);

    bool lhs_adopts =
        (lhs_is_int && !rhs_is_int && int_lit_fits_in_type(lmag, lneg, *rhs)) ||
        (lhs_is_float && !rhs_is_float && ty_is_float(*rhs));
    bool rhs_adopts =
        (rhs_is_int && !lhs_is_int && int_lit_fits_in_type(rmag, rneg, *lhs)) ||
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
            return 5;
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
        case ND_FLOAT:
        case ND_CHAR:
        case ND_STR:
        case ND_BOOL:
        case ND_NULL:
            return true;

        case ND_IDENT:
            {
                Symbol *sym = scope_lookup(scope, node->name);
                if (sym == nullptr || !sym->is_const)
                {
                    return false;
                }
                if (sym->ty != nullptr &&
                    (sym->ty->kind == TY_STR || sym->ty->kind == TY_CSTR))
                {
                    return false;
                }
                return true;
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
                case BLT_BIT_CAST:
                case BLT_ASSERT:
                    return false;
            }
            return false;

        default:
            return false;
    }
}

static void check_div_by_zero(const Node *node)
{
    u64  rmag = 0;
    bool rneg = false;
    bool is_zero =
        (as_int_literal(node->rhs, &rmag, &rneg) && rmag == 0) ||
        (node->rhs->kind == ND_FLOAT && node->rhs->fval == 0.0) ||
        (node->rhs->kind == ND_NEG && node->rhs->lhs != nullptr &&
         node->rhs->lhs->kind == ND_FLOAT && node->rhs->lhs->fval == 0.0);

    if (is_zero)
    {
        Diag d = {
            .stage   = DIAG_SEMA,
            .primary = node->rhs->span,
            .primary_msg =
                node->kind == ND_MOD ? "modulo by zero" : "division by zero",
        };
        diag_emit(&d);
    }
}

// Resolves a type name from source. When `allow_void` is false, `void` is
// rejected (variables and parameters cannot have void type).
static Type *
resolve_type_name(Str name, Span span, const char *msg, bool allow_void)
{
    Type *ty = ty_from_name(name);
    if (ty == nullptr)
    {
        char  found_buf[64] = {};
        usize copy_len =
            name.len < sizeof(found_buf) - 1 ? name.len : sizeof(found_buf) - 1;
        if (name.ptr != nullptr && copy_len > 0)
        {
            memcpy(found_buf, name.ptr, copy_len);
        }

        Diag d = {
            .stage       = DIAG_TYPE,
            .primary     = span,
            .primary_msg = msg,
            .found       = found_buf,
            .expected    = allow_void ? "void, bool, char, i8..i64, isize, "
                                        "u8..u64, usize, f32, f64, str, c_str"
                                      : "bool, char, i8..i64, isize, u8..u64, "
                                        "usize, f32, f64, str, c_str",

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

    if (ty_eq(expected, actual))
    {
        return;
    }

    u64  mag    = 0;
    bool is_neg = false;
    if (as_int_literal(init, &mag, &is_neg) && ty_is_integer(expected) &&
        int_lit_fits_in_type(mag, is_neg, expected))
    {
        set_literal_type(init, expected);
        return;
    }

    if (is_float_literal(init) && ty_is_float(expected))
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

    Diag d = {
        .stage         = DIAG_TYPE,
        .primary       = span,
        .primary_msg   = msg,
        .secondary     = sec_span,
        .secondary_msg = sec_msg,
        .found         = ty_name(actual),
        .expected      = ty_name(expected),
    };
    diag_emit(&d);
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

        default:
            return false;
    }
}

// === expression & statement analysis ===

static void  resolve_global(SemaCtx *ctx, GlobalEntry *entry, Span ref_span);
static Type *analyze_expr(SemaCtx *ctx, Scope *scope, Node *node);
static void  analyze_stmt(SemaCtx *ctx, Scope *scope, Node *node);
static void
check_condition(SemaCtx *ctx, Scope *scope, Node *cond, const char *stmt_name);

static Type *analyze_builtin(SemaCtx *ctx, Scope *scope, Node *node)
{
    switch (node->builtin)
    {
        case BLT_SIZE_OF:
        case BLT_ALIGN_OF:
            {
                node->target_ty = resolve_type_name(
                    node->annot_type,
                    node->span,
                    "unknown type name",
                    false
                );
                node->ty = &ty_usize;
                return node->ty;
            }

        case BLT_CAST:
            {
                Type *dst = resolve_type_name(
                    node->annot_type,
                    node->span,
                    "unknown cast target type",
                    false
                );
                Type *src = analyze_expr(ctx, scope, node->args);

                bool ok = (src->kind != TY_VOID) &&
                          (ty_eq(src, dst) ||
                           (ty_is_numeric(src) && ty_is_numeric(dst)) ||
                           (src->kind == TY_BOOL && ty_is_integer(dst)) ||
                           (ty_is_integer(src) && dst->kind == TY_BOOL));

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
                Type *dst = resolve_type_name(
                    node->annot_type,
                    node->span,
                    "unknown bit_cast target type",
                    false
                );
                Type *src = analyze_expr(ctx, scope, node->args);

                if (!ty_is_scalar(src) || !ty_is_scalar(dst))
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "@bit_cast requires scalar numeric or "
                                       "bool types",
                        .found =
                            !ty_is_scalar(src) ? ty_name(src) : ty_name(dst),
                    };
                    diag_emit(&d);
                }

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
    }

    node->ty = &ty_error;
    return node->ty;
}

static Type *analyze_expr(SemaCtx *ctx, Scope *scope, Node *node)
{
    if (node == nullptr)
    {
        return &ty_error;
    }

    switch (node->kind)
    {
        case ND_NUM:
        case ND_FLOAT:
        case ND_CHAR:
        case ND_STR:
        case ND_BOOL:
        case ND_NULL:
            {
                node->ty = infer_literal_type(node);
                return node->ty;
            }

        case ND_IDENT:
            {
                Symbol *sym = scope_lookup(scope, node->name);
                if (sym == nullptr)
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->span,
                        .primary_msg = "undeclared identifier",
                        .expected    = "a previously declared variable",
                    };
                    diag_emit(&d);
                }

                if (sym->global_entry != nullptr &&
                    sym->global_entry->state != RES_RESOLVED)
                {
                    resolve_global(ctx, sym->global_entry, node->span);
                }

                node->ty = sym->ty;
                return node->ty;
            }

        case ND_FIELD:
            {
                Type *obj_ty = analyze_expr(ctx, scope, node->lhs);

                if (obj_ty->kind == TY_STR)
                {
                    if (str_eq_cstr(node->name, "len"))
                    {
                        node->ty = &ty_usize;
                        return node->ty;
                    }

                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "unknown field on 'str'",
                        .expected    = "'len'",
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

        case ND_CALL:
            {
                if (node->lhs == nullptr || node->lhs->kind != ND_IDENT)
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->span,
                        .primary_msg = "call target must be a procedure name",
                    };
                    diag_emit(&d);
                }

                Proc *callee =
                    (Proc *)strmap_get_ptr(&ctx->procs, node->lhs->name);
                if (callee == nullptr)
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->lhs->span,
                        .primary_msg = "call to undeclared procedure",
                    };
                    diag_emit(&d);
                }

                Param *p = callee->params;
                Node  *a = node->args;

                while (p != nullptr && a != nullptr)
                {
                    analyze_expr(ctx, scope, a);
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

                if (p != nullptr || a != nullptr)
                {
                    Diag d = {
                        .stage   = DIAG_SEMA,
                        .primary = node->span,
                        .primary_msg =
                            "wrong number of arguments in procedure call",
                        .secondary     = callee->span,
                        .secondary_msg = "procedure defined here",
                    };
                    diag_emit(&d);
                }

                node->ty = callee->ret_ty;
                return node->ty;
            }

        case ND_BUILTIN:
            return analyze_builtin(ctx, scope, node);

        case ND_POS:
            {
                Type *inner = analyze_expr(ctx, scope, node->lhs);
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

        case ND_NEG:
        case ND_NOT:
        case ND_BITNOT:
            {
                Type *inner = analyze_expr(ctx, scope, node->lhs);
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

        case ND_ADD:
        case ND_SUB:
        case ND_MUL:
        case ND_DIV:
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
                        .primary_msg = "arithmetic operator requires matching "
                                       "integer or float operands",
                        .found       = ty_name(lhs),
                        .expected    = ty_name(rhs),
                    };
                    diag_emit(&d);
                }

                if (node->kind == ND_DIV)
                {
                    check_div_by_zero(node);
                }

                adopt_numeric_literal_type(node->lhs, &lhs, node->rhs, &rhs);

                if (both_float)
                {
                    node->ty = (lhs->kind == TY_F64 || rhs->kind == TY_F64)
                                   ? &ty_f64
                                   : &ty_f32;
                }
                else
                {
                    node->ty = promote_int_type(lhs, rhs);
                }
                return node->ty;
            }

        case ND_SHL:
        case ND_SHR:
            {
                Type *lhs = analyze_expr(ctx, scope, node->lhs);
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

                node->ty = lhs;
                return node->ty;
            }

        case ND_MOD:
        case ND_BITAND:
        case ND_BITXOR:
        case ND_BITOR:
            {
                Type *lhs = analyze_expr(ctx, scope, node->lhs);
                Type *rhs = analyze_expr(ctx, scope, node->rhs);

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

                if (node->kind == ND_MOD)
                {
                    check_div_by_zero(node);
                }

                adopt_numeric_literal_type(node->lhs, &lhs, node->rhs, &rhs);
                node->ty = promote_int_type(lhs, rhs);
                return node->ty;
            }

        case ND_EQ:
        case ND_NE:
            {
                Type *lhs = analyze_expr(ctx, scope, node->lhs);
                Type *rhs = analyze_expr(ctx, scope, node->rhs);

                if (lhs->kind == TY_VOID || rhs->kind == TY_VOID)
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "cannot compare 'void' values",
                    };
                    diag_emit(&d);
                }

                bool both_int   = ty_is_integer(lhs) && ty_is_integer(rhs);
                bool both_float = ty_is_float(lhs) && ty_is_float(rhs);
                bool cstr_null =
                    (lhs->kind == TY_CSTR && rhs->kind == TY_NULL) ||
                    (lhs->kind == TY_NULL && rhs->kind == TY_CSTR);

                if (both_int || both_float)
                {
                    adopt_numeric_literal_type(
                        node->lhs,
                        &lhs,
                        node->rhs,
                        &rhs
                    );
                }
                else if (!ty_eq(lhs, rhs) && !cstr_null)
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

                node->ty = &ty_bool;
                return node->ty;
            }

        case ND_LOGAND:
        case ND_LOGOR:
            {
                Type *lhs = analyze_expr(ctx, scope, node->lhs);
                Type *rhs = analyze_expr(ctx, scope, node->rhs);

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
    for (Node *s = block->body; s != nullptr; s = s->next)
    {
        analyze_stmt(ctx, scope, s);
    }
}

static void analyze_stmt(SemaCtx *ctx, Scope *scope, Node *node)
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

                if (node->annot_type.len > 0)
                {
                    ty = resolve_type_name(
                        node->annot_type,
                        node->span,
                        "unknown type name",
                        false
                    );
                }

                if (node->init != nullptr)
                {
                    Type *init_ty = analyze_expr(ctx, scope, node->init);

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

                node->ty = ty;

                Symbol *sym = arena_push(scope->arena, Symbol);
                *sym        = (Symbol){
                           .name     = node->name,
                           .ty       = ty,
                           .is_mut   = node->is_mut,
                           .is_const = node->is_const,
                           .span     = node->span,
                };

                Proc *proc_clash =
                    (Proc *)strmap_get_ptr(&ctx->procs, node->name);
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
                break;
            }

        case ND_ASSIGN:
            {
                if (node->lhs == nullptr || node->lhs->kind != ND_IDENT)
                {
                    Diag d = {
                        .stage = DIAG_SEMA,
                        .primary =
                            node->lhs != nullptr ? node->lhs->span : node->span,
                        .primary_msg = "expression is not assignable",
                        .expected    = "a mutable variable",
                    };
                    diag_emit(&d);
                }

                Symbol *sym = scope_lookup(scope, node->lhs->name);
                if (sym == nullptr)
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->lhs->span,
                        .primary_msg = "assignment to undeclared identifier",
                    };
                    diag_emit(&d);
                }

                if (!sym->is_mut)
                {
                    Diag d = {
                        .stage         = DIAG_SEMA,
                        .primary       = node->lhs->span,
                        .primary_msg   = "cannot assign to immutable variable",
                        .secondary     = sym->span,
                        .secondary_msg = "declared immutable here",
                        .note = "use 'mut' to declare a mutable variable",
                    };
                    diag_emit(&d);
                }

                node->lhs->ty = sym->ty;
                Type *rhs_ty  = analyze_expr(ctx, scope, node->rhs);

                switch (node->assign_op)
                {
                    case ASSIGN_PLAIN:
                        check_init_type(
                            node->rhs->span,
                            sym->span,
                            "variable declared here",
                            sym->ty,
                            node->rhs,
                            "type mismatch in assignment"
                        );
                        break;

                    case ASSIGN_ADD:
                    case ASSIGN_SUB:
                    case ASSIGN_MUL:
                    case ASSIGN_DIV:
                        if (!ty_is_numeric(sym->ty))
                        {
                            Diag d = {
                                .stage       = DIAG_TYPE,
                                .primary     = node->span,
                                .primary_msg = "arithmetic compound assignment "
                                               "requires a numeric target",
                                .found       = ty_name(sym->ty),
                                .expected    = "integer or float type",
                            };
                            diag_emit(&d);
                        }
                        check_init_type(
                            node->rhs->span,
                            sym->span,
                            "variable declared here",
                            sym->ty,
                            node->rhs,
                            "type mismatch in compound assignment"
                        );
                        break;

                    case ASSIGN_MOD:
                    case ASSIGN_BITAND:
                    case ASSIGN_BITXOR:
                    case ASSIGN_BITOR:
                        if (!ty_is_integer(sym->ty))
                        {
                            Diag d = {
                                .stage       = DIAG_TYPE,
                                .primary     = node->span,
                                .primary_msg = "modulo/bitwise compound "
                                               "assignment requires an integer "
                                               "target",
                                .found       = ty_name(sym->ty),
                                .expected    = "integer type",
                            };
                            diag_emit(&d);
                        }
                        check_init_type(
                            node->rhs->span,
                            sym->span,
                            "variable declared here",
                            sym->ty,
                            node->rhs,
                            "type mismatch in compound assignment"
                        );
                        break;

                    case ASSIGN_SHL:
                    case ASSIGN_SHR:
                        if (!ty_is_integer(sym->ty) || !ty_is_integer(rhs_ty))
                        {
                            Diag d = {
                                .stage       = DIAG_TYPE,
                                .primary     = node->span,
                                .primary_msg = "shift compound assignment "
                                               "requires integer operands",
                                .found       = !ty_is_integer(sym->ty)
                                                   ? ty_name(sym->ty)
                                                   : ty_name(rhs_ty),
                                .expected    = "integer type",
                            };
                            diag_emit(&d);
                        }
                        break;
                }

                node->ty = sym->ty;
                break;
            }

        case ND_RETURN:
            {
                Type *ret_ty = ctx->cur_proc->ret_ty;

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
                    analyze_expr(ctx, scope, node->lhs);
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
                }
                break;
            }

        case ND_EXPR_STMT:
            {
                if (node->lhs != nullptr)
                {
                    analyze_expr(ctx, scope, node->lhs);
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
                analyze_stmt(ctx, scope, node->then_branch);
                if (node->else_branch != nullptr)
                {
                    analyze_stmt(ctx, scope, node->else_branch);
                }
                break;
            }

        case ND_WHILE:
            {
                check_condition(ctx, scope, node->cond, "while");
                ctx->loop_depth++;
                analyze_stmt(ctx, scope, node->body);
                ctx->loop_depth--;
                break;
            }

        case ND_BREAK:
        case ND_CONTINUE:
            {
                if (ctx->loop_depth == 0)
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->span,
                        .primary_msg = node->kind == ND_BREAK
                                           ? "'break' outside of loop"
                                           : "'continue' outside of loop",
                    };
                    diag_emit(&d);
                }
                break;
            }

        default:
            break;
    }
}

// Resolves a single top-level global via 3-state DFS, detecting cycles and
// appending each resolved declaration in post-order for valid C emission.
static void resolve_global(SemaCtx *ctx, GlobalEntry *entry, Span ref_span)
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

    entry->state = RES_VISITING;

    Node *decl = entry->decl;
    Type *ty   = nullptr;

    if (decl->annot_type.len > 0)
    {
        ty = resolve_type_name(
            decl->annot_type,
            decl->span,
            "unknown type name",
            false
        );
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

    Type *init_ty = analyze_expr(ctx, ctx->global_scope, decl->init);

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

    if (!is_const_expr(ctx->global_scope, decl->init))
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

    decl->ty       = ty;
    entry->sym->ty = ty;
    entry->state   = RES_RESOLVED;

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

// Pass 1a: registers all top-level globals in global_scope before resolution.
static GlobalEntry *register_globals(SemaCtx *ctx, Node *globals)
{
    GlobalEntry  head = {};
    GlobalEntry *cur  = &head;

    for (Node *decl = globals; decl != nullptr; decl = decl->next)
    {
        Symbol *sym = arena_push(ctx->arena, Symbol);
        *sym        = (Symbol){
                   .name         = decl->name,
                   .ty           = nullptr,
                   .is_mut       = decl->is_mut,
                   .is_const     = decl->is_const,
                   .span         = decl->span,
                   .global_entry = nullptr,
        };

        scope_define_or_error(ctx->global_scope, sym);

        GlobalEntry *entry = arena_push(ctx->arena, GlobalEntry);
        *entry             = (GlobalEntry){
                        .next  = nullptr,
                        .decl  = decl,
                        .sym   = sym,
                        .state = RES_UNVISITED,
        };

        sym->global_entry = entry;
        cur = cur->next = entry;
    }

    return head.next;
}

// Pass 1b: registers every procedure signature so calls work regardless of
// order.
static void register_proc(SemaCtx *ctx, Proc *fn)
{
    Symbol *global_clash = scope_lookup_local(ctx->global_scope, fn->name);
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

    Proc *existing = (Proc *)strmap_get_ptr(&ctx->procs, fn->name);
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

    if (str_eq_cstr(fn->name, "main") && fn->params != nullptr)
    {
        Diag d = {
            .stage       = DIAG_SEMA,
            .primary     = fn->params->span,
            .primary_msg = "'main' cannot take parameters yet",
            .fix_text    = "proc main(): c_int",
        };
        diag_emit(&d);
    }

    if (fn->ret_type.len == 0)
    {
        fn->ret_ty = &ty_void;
    }
    else
    {
        fn->ret_ty = resolve_type_name(
            fn->ret_type,
            fn->span,
            "unknown return type",
            true
        );
    }

    for (Param *p = fn->params; p != nullptr; p = p->next)
    {
        p->ty = resolve_type_name(
            p->type_name,
            p->span,
            "unknown parameter type",
            false
        );
    }

    strmap_put_ptr(&ctx->procs, fn->name, fn);
}

// Pass 3: binds parameters and type-checks the procedure body.
static void analyze_proc(SemaCtx *ctx, Proc *fn)
{
    ctx->cur_proc   = fn;
    ctx->loop_depth = 0;

    Scope scope = scope_create(ctx->arena, ctx->global_scope);

    for (Param *p = fn->params; p != nullptr; p = p->next)
    {
        Proc *proc_clash = (Proc *)strmap_get_ptr(&ctx->procs, p->name);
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
                   .ty           = p->ty,
                   .is_mut       = false,
                   .is_const     = false,
                   .span         = p->span,
                   .global_entry = nullptr,
        };
        scope_define_or_error(&scope, sym);
    }

    if (fn->body != nullptr)
    {
        analyze_block_stmts(ctx, &scope, fn->body);
    }

    if (fn->ret_ty->kind != TY_VOID && !stmt_always_returns(fn->body))
    {
        Diag d = {
            .stage       = DIAG_SEMA,
            .primary     = fn->span,
            .primary_msg = "not all control paths return a value",
            .expected    = ty_name(fn->ret_ty),
        };
        diag_emit(&d);
    }
}

void sema_analyze(Arena *arena, Program *prog)
{
    Scope global_scope = scope_create(arena, nullptr);

    SemaCtx ctx = {
        .arena         = arena,
        .global_scope  = &global_scope,
        .procs         = strmap_init(arena),
        .cur_proc      = nullptr,
        .loop_depth    = 0,
        .resolved_head = nullptr,
        .resolved_tail = nullptr,
    };

    // Pass 1: register all top-level globals and procedures.
    GlobalEntry *entries = register_globals(&ctx, prog->globals);
    for (Proc *fn = prog->procs; fn != nullptr; fn = fn->next)
    {
        register_proc(&ctx, fn);
    }

    // Pass 2: resolve globals with cycle detection and topological sorting.
    for (GlobalEntry *e = entries; e != nullptr; e = e->next)
    {
        resolve_global(&ctx, e, e->decl->span);
    }
    prog->globals = ctx.resolved_head;

    // Pass 3: analyze all procedure bodies with globals in scope.
    for (Proc *fn = prog->procs; fn != nullptr; fn = fn->next)
    {
        analyze_proc(&ctx, fn);
    }
}
