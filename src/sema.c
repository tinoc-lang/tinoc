#ifndef TINOC_UNITY_BUILD
#include "diag.h"
#include "map.h"
#include "sema.h"
#include "str.h"
#include "type.h"
#endif

#include <stdio.h>
#include <string.h>

// === symbol table ===

typedef struct Symbol Symbol;

struct Symbol
{
    Str   name;
    Type *ty;
    bool  is_mut;
    bool  is_const;
    Span  span;
};

typedef struct
{
    Arena *arena;
    StrMap symbols; // name -> Symbol*
} Scope;

static Scope scope_create(Arena *arena)
{
    return (Scope){
        .arena   = arena,
        .symbols = strmap_init(arena),
    };
}

static bool scope_define(Scope *scope, Symbol *sym)
{
    if (strmap_has(&scope->symbols, sym->name))
    {
        return false;
    }

    strmap_put_ptr(&scope->symbols, sym->name, sym);
    return true;
}

static Symbol *scope_lookup(Scope *scope, Str name)
{
    return (Symbol *)strmap_get_ptr(&scope->symbols, name);
}

// === type checking helpers ===

// static bool types_compatible(const Type *expected, const Type *actual)
// {
//     if (expected == nullptr || actual == nullptr)
//     {
//         return false;
//     }

//     if (ty_eq(expected, actual))
//     {
//         return true;
//     }

//     // Allow integer literal (i64) to initialize smaller integer types
//     // when the value fits. This is handled specially in check_init.
//     return false;
// }

static bool int_fits_in_type(i64 val, const Type *ty)
{
    if (ty == nullptr)
    {
        return false;
    }

    switch (ty->kind)
    {
        case TY_I32:
            return val >= I32_MIN_VAL && val <= I32_MAX_VAL;
        case TY_U32:
            return val >= 0 && val <= (i64)U32_MAX_VAL;
        case TY_I64:
            return true;
        case TY_U64:
            return val >= 0;
        case TY_CHAR:
            return val >= 0 && val <= 255;
        default:
            return false;
    }
}

static Type *infer_literal_type(const Node *node)
{
    switch (node->kind)
    {
        case ND_NUM:
            return &ty_i64;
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

// === analysis ===

static Type *analyze_expr(Scope *scope, Node *node);

static void analyze_stmt(Scope *scope, Node *node);

static Type *analyze_expr(Scope *scope, Node *node)
{
    if (node == nullptr)
    {
        return &ty_error;
    }

    switch (node->kind)
    {
        case ND_NUM:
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

                node->ty = sym->ty;
                return node->ty;
            }

        case ND_NEG:
        case ND_NOT:
        case ND_BITNOT:
            {
                Type *inner = analyze_expr(scope, node->lhs);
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
                else
                {
                    if (!ty_is_integer(inner))
                    {
                        Diag d = {
                            .stage   = DIAG_TYPE,
                            .primary = node->span,
                            .primary_msg =
                                "unary operator requires integer operand",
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
        case ND_MOD:
        case ND_SHL:
        case ND_SHR:
        case ND_BITAND:
        case ND_BITXOR:
        case ND_BITOR:
            {
                Type *lhs = analyze_expr(scope, node->lhs);
                Type *rhs = analyze_expr(scope, node->rhs);

                if (!ty_is_integer(lhs) || !ty_is_integer(rhs))
                {
                    Diag d = {
                        .stage       = DIAG_TYPE,
                        .primary     = node->span,
                        .primary_msg = "arithmetic/bitwise operator requires "
                                       "integer operands",
                        .found       = ty_name(lhs),
                    };
                    diag_emit(&d);
                }

                // Simple promotion: prefer the wider / signed type for now
                node->ty =
                    (lhs->kind == TY_I64 || rhs->kind == TY_I64)   ? &ty_i64
                    : (lhs->kind == TY_U64 || rhs->kind == TY_U64) ? &ty_u64
                                                                   : &ty_i32;
                return node->ty;
            }

        case ND_EQ:
        case ND_NE:
        case ND_LT:
        case ND_LE:
        case ND_GT:
        case ND_GE:
            {
                Type *lhs = analyze_expr(scope, node->lhs);
                Type *rhs = analyze_expr(scope, node->rhs);

                if (!ty_eq(lhs, rhs) &&
                    !(ty_is_integer(lhs) && ty_is_integer(rhs)))
                {
                    Diag d = {
                        .stage   = DIAG_TYPE,
                        .primary = node->span,
                        .primary_msg =
                            "comparison operands must have compatible types",
                        .found    = ty_name(lhs),
                        .expected = ty_name(rhs),
                    };
                    diag_emit(&d);
                }

                node->ty = &ty_bool;
                return node->ty;
            }

        case ND_LOGAND:
        case ND_LOGOR:
            {
                Type *lhs = analyze_expr(scope, node->lhs);
                Type *rhs = analyze_expr(scope, node->rhs);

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

static void check_init_type(Span span, Type *expected, Node *init)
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

    // Special case: integer literal can initialize a smaller integer type
    // if the value fits.
    if (init->kind == ND_NUM && ty_is_integer(expected) &&
        int_fits_in_type(init->val, expected))
    {
        return;
    }

    // Char literal into integer types is also fine if it fits
    if (init->kind == ND_CHAR && ty_is_integer(expected) &&
        int_fits_in_type(init->val, expected))
    {
        return;
    }

    Diag d = {
        .stage       = DIAG_TYPE,
        .primary     = span,
        .primary_msg = "type mismatch in initializer",
        .found       = ty_name(actual),
        .expected    = ty_name(expected),
    };
    diag_emit(&d);
}

static void analyze_stmt(Scope *scope, Node *node)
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
                    ty = ty_from_name(node->annot_type);
                    if (ty == nullptr)
                    {
                        char  found_buf[64] = {};
                        usize copy_len =
                            node->annot_type.len < sizeof(found_buf) - 1
                                ? node->annot_type.len
                                : sizeof(found_buf) - 1;
                        if (node->annot_type.ptr != nullptr && copy_len > 0)
                        {
                            memcpy(found_buf, node->annot_type.ptr, copy_len);
                        }

                        Diag d = {
                            .stage       = DIAG_TYPE,
                            .primary     = node->span,
                            .primary_msg = "unknown type name",
                            .found       = found_buf,
                            .expected =
                                "i32, i64, u32, u64, bool, char, str, c_int",
                        };
                        diag_emit(&d);
                    }
                }

                if (node->init != nullptr)
                {
                    Type *init_ty = analyze_expr(scope, node->init);
                    if (ty == nullptr)
                    {
                        // Infer from initializer
                        ty = init_ty;
                        // Prefer i32 for small integer literals when no
                        // annotation
                        if (node->init->kind == ND_NUM &&
                            int_fits_in_type(node->init->val, &ty_i32))
                        {
                            ty = &ty_i32;
                        }
                    }
                    else
                    {
                        check_init_type(node->span, ty, node->init);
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

                if (!scope_define(scope, sym))
                {
                    Diag d = {
                        .stage       = DIAG_SEMA,
                        .primary     = node->span,
                        .primary_msg = "redeclaration of variable",
                        .expected    = "a unique name in this scope",
                    };
                    diag_emit(&d);
                }
                break;
            }

        case ND_ASSIGN:
            {
                if (node->lhs == nullptr || node->lhs->kind != ND_IDENT)
                {
                    diag_fatal(
                        DIAG_SEMA,
                        "internal: assignment target is not an identifier"
                    );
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
                        .stage       = DIAG_SEMA,
                        .primary     = node->lhs->span,
                        .primary_msg = "cannot assign to immutable variable",
                        .note = "use 'mut' to declare a mutable variable",
                    };
                    diag_emit(&d);
                }

                analyze_expr(scope, node->rhs);
                check_init_type(node->span, sym->ty, node->rhs);

                node->ty = sym->ty;
                break;
            }

        case ND_RETURN:
            {
                if (node->lhs != nullptr)
                {
                    analyze_expr(scope, node->lhs);
                }
                break;
            }

        case ND_EXPR_STMT:
            {
                if (node->lhs != nullptr)
                {
                    analyze_expr(scope, node->lhs);
                }
                break;
            }

        case ND_BLOCK:
            {
                for (Node *s = node->body; s != nullptr; s = s->next)
                {
                    analyze_stmt(scope, s);
                }
                break;
            }

        default:
            break;
    }
}

static void analyze_proc(Arena *arena, Proc *fn)
{
    // Resolve return type
    if (fn->ret_type.len == 0)
    {
        fn->ret_ty = &ty_void;
    }
    else
    {
        fn->ret_ty = ty_from_name(fn->ret_type);
        if (fn->ret_ty == nullptr)
        {
            char  found_buf[64] = {};
            usize copy_len      = fn->ret_type.len < sizeof(found_buf) - 1
                                      ? fn->ret_type.len
                                      : sizeof(found_buf) - 1;
            if (fn->ret_type.ptr != nullptr && copy_len > 0)
            {
                memcpy(found_buf, fn->ret_type.ptr, copy_len);
            }

            Diag d = {
                .stage       = DIAG_TYPE,
                .primary     = fn->span,
                .primary_msg = "unknown return type",
                .found       = found_buf,
                .expected    = "void, i32, i64, c_int, bool, ...",
            };
            diag_emit(&d);
        }
    }

    Scope scope = scope_create(arena);

    if (fn->body != nullptr)
    {
        analyze_stmt(&scope, fn->body);
    }

    // TODO: check that all return paths match ret_ty (basic check for now)
    // A full control-flow analysis can be added later.
}

void sema_analyze(Arena *arena, Proc *procs)
{
    for (Proc *fn = procs; fn != nullptr; fn = fn->next)
    {
        analyze_proc(arena, fn);
    }
}
