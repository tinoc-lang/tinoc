// codegen.c — Emits C11/C23 source code from the typed Tinoc AST,
// including `defer`/`errdefer` lowering, error unions, and `#test` runners.

#ifndef TINOC_UNITY_BUILD
#include "codegen.h"
#include "diag.h"
#include "lexer.h"
#include "map.h"
#include "str.h"
#include "type.h"
#include "vec.h"
#endif

#include <math.h>
#include <stdio.h>
#include <string.h>

enum
{
    MAX_CG_DEPTH = 512,
};

static bool is_c_keyword(Str name)
{
    static const char *const C_RESERVED[] = {
        "alignas",
        "alignof",
        "auto",
        "bool",
        "break",
        "case",
        "char",
        "const",
        "constexpr",
        "continue",
        "default",
        "do",
        "double",
        "else",
        "enum",
        "extern",
        "false",
        "float",
        "for",
        "goto",
        "if",
        "inline",
        "int",
        "long",
        "nullptr",
        "register",
        "restrict",
        "return",
        "short",
        "signed",
        "sizeof",
        "static",
        "static_assert",
        "struct",
        "switch",
        "thread_local",
        "true",
        "typedef",
        "typeof",
        "typeof_unqual",
        "union",
        "unsigned",
        "void",
        "volatile",
        "while",
        "str_t",
        "size_t",
        "ptrdiff_t",
        "int8_t",
        "int16_t",
        "int32_t",
        "int64_t",
        "uint8_t",
        "uint16_t",
        "uint32_t",
        "uint64_t",
        "FILE",
        "NULL",
        "stdin",
        "stdout",
        "stderr",
        "fprintf",
        "printf",
        "abort",
        "exit",
        "memcmp",
        "memcpy",
        "memset",
        "strlen",
        "va_list",
        "_Alignas",
        "_Alignof",
        "_Atomic",
        "_BitInt",
        "_Bool",
        "_Complex",
        "_Generic",
        "_Imaginary",
        "_Noreturn",
        "_Static_assert",
        "_Thread_local",
        "asm",
        "jmp_buf",
        "setjmp",
        "longjmp",
        "TNC_UNUSED",
        "errno",
        "NAN",
        "INFINITY",
        "timespec",
        "SIZE_MAX",
        "INT8_MIN",
        "INT16_MIN",
        "INT32_MIN",
        "INT64_MIN",
        "PTRDIFF_MIN",
        "EOF",
        "BUFSIZ",
        "FOPEN_MAX",
        "FILENAME_MAX",
        "L_tmpnam",
        "SEEK_SET",
        "SEEK_CUR",
        "SEEK_END",
        "EXIT_SUCCESS",
        "EXIT_FAILURE",
        "RAND_MAX",
        "MB_CUR_MAX",
        "INT8_MAX",
        "INT16_MAX",
        "INT32_MAX",
        "INT64_MAX",
        "UINT8_MAX",
        "UINT16_MAX",
        "UINT32_MAX",
        "UINT64_MAX",
        "PTRDIFF_MAX",
        "INTPTR_MIN",
        "INTPTR_MAX",
        "UINTPTR_MAX",
        "INTMAX_MIN",
        "INTMAX_MAX",
        "UINTMAX_MAX",
        "HUGE_VAL",
        "HUGE_VALF",
        "HUGE_VALL",
        "FP_NAN",
        "FP_INFINITE",
        "FP_ZERO",
        "FP_SUBNORMAL",
        "FP_NORMAL",
        "CLOCKS_PER_SEC",
        "CLOCK_MONOTONIC",
        "CLOCK_REALTIME",
        "time_t",
        "clock_t",
        "clock",
        "time",
        "clock_gettime",
        "puts",
        "fputs",
        "putchar",
        "getchar",
        "snprintf",
        "vsnprintf",
        "sprintf",
        "fopen",
        "fclose",
        "fread",
        "fwrite",
        "fflush",
        "remove",
        "rename",
        "malloc",
        "calloc",
        "realloc",
        "free",
        "abs",
        "labs",
        "llabs",
        "div",
        "ldiv",
        "lldiv",
        "atoi",
        "atol",
        "strtol",
        "strtoul",
        "strtod",
        "qsort",
        "bsearch",
        "getenv",
        "system",
        "memmove",
        "memchr",
        "strcmp",
        "strncmp",
        "strcpy",
        "strncpy",
        "strcat",
        "strncat",
        "strchr",
        "strrchr",
        "strstr",
        "strerror",
        "isnan",
        "isinf",
        "isfinite",
        "signbit",
        "fabs",
        "fabsf",
        "sqrt",
        "sqrtf",
        "floor",
        "ceil",
        "round",
        "trunc",
        "fmod",
        "pow",
        "sin",
        "cos",
        "tan",
        "log",
        "exp",
        "va_start",
        "va_arg",
        "va_end",
        "va_copy",
        "offsetof",
        "max_align_t",
        "wchar_t",
        "unix",
        "linux",
    };

    if ((name.len >= 6 && memcmp(name.ptr, "tinoc_", 6) == 0) ||
        (name.len >= 5 && memcmp(name.ptr, "_tnc_", 5) == 0) ||
        (name.len >= 7 && memcmp(name.ptr, "tnc_kw_", 7) == 0))
    {
        return true;
    }

    for (usize i = 0; i < sizeof(C_RESERVED) / sizeof(C_RESERVED[0]); i++)
    {
        if (str_eq_cstr(name, C_RESERVED[i]))
        {
            return true;
        }
    }
    return false;
}

static void gen_ident(StrBuilder *sb, Str name)
{
    if (is_c_keyword(name))
    {
        sb_append_cstr(sb, "tnc_kw_");
    }
    sb_append_str(sb, name);
}

static const Tag *find_tag(const Tag *tags, TagKind kind)
{
    for (const Tag *t = tags; t != nullptr; t = t->next)
    {
        if (t->kind == kind)
        {
            return t;
        }
    }
    return nullptr;
}

static void gen_export_name(StrBuilder *sb, const Proc *fn)
{
    if (fn->c_name.len > 0)
    {
        if (!str_is_c_ident(fn->c_name))
        {
            diag_fatal(
                DIAG_CODEGEN,
                "invalid C identifier in '#cname' or '#export'"
            );
        }
        sb_append_str(sb, fn->c_name);
        return;
    }
    if (fn->is_extern || fn->is_exported)
    {
        sb_append_str(sb, fn->name);
        return;
    }
    gen_ident(sb, fn->name);
}

static Str map_c_type_from_ty(const Type *ty)
{
    if (ty == nullptr)
    {
        return STR_LIT("int");
    }

    switch (ty->kind)
    {
        case TY_VOID:
            return STR_LIT("void");
        case TY_BOOL:
            return STR_LIT("bool");
        case TY_CHAR:
            return STR_LIT("char");
        case TY_I8:
            return STR_LIT("int8_t");
        case TY_I16:
            return STR_LIT("int16_t");
        case TY_I32:
            return STR_LIT("int32_t");
        case TY_I64:
            return STR_LIT("int64_t");
        case TY_ISIZE:
            return STR_LIT("ptrdiff_t");
        case TY_U8:
            return STR_LIT("uint8_t");
        case TY_U16:
            return STR_LIT("uint16_t");
        case TY_U32:
            return STR_LIT("uint32_t");
        case TY_U64:
            return STR_LIT("uint64_t");
        case TY_USIZE:
            return STR_LIT("size_t");
        case TY_F32:
            return STR_LIT("float");
        case TY_F64:
            return STR_LIT("double");
        case TY_STR:
            return STR_LIT("str_t");
        case TY_CSTR:
            return STR_LIT("const char *");
        case TY_NULL:
            return STR_LIT("void *");
        case TY_VA_LIST:
            return STR_LIT("va_list");
        default:
            return STR_LIT("int");
    }
}

// Emits a C23 type declarator using east-const (`T const *`) so arbitrary
// pointer/reference nesting (`**mut i32`, `*c_str`, etc.) is unambiguous.
static void gen_c_type_d(StrBuilder *sb, const Type *ty, u32 depth)
{
    if (depth > MAX_CG_DEPTH)
    {
        diag_fatal(DIAG_CODEGEN, "nesting depth limit exceeded");
    }
    if (ty == nullptr)
    {
        sb_append_cstr(sb, "int");
        return;
    }

    if (ty->kind == TY_PTR || ty->kind == TY_MPTR || ty->kind == TY_REF)
    {
        gen_c_type_d(sb, ty->base, depth + 1);
        sb_append_cstr(sb, ty->is_mut ? " *" : " const *");
        return;
    }

    if (ty->kind == TY_ARRAY || ty->kind == TY_SLICE || ty->kind == TY_FN ||
        ty->kind == TY_ERR_UNION)
    {
        if (ty->c_name == nullptr)
        {
            diag_fatal(DIAG_CODEGEN, "missing C name for compound type");
        }
        sb_append_cstr(sb, ty->c_name);
        return;
    }

    if (ty->kind == TY_STRUCT || ty->kind == TY_UNION || ty->kind == TY_ENUM)
    {
        if (ty->is_c_struct)
        {
            sb_append_cstr(sb, ty->kind == TY_UNION ? "union " : "struct ");
        }
        const char *cname = ty->c_name != nullptr ? ty->c_name : ty->name;
        if (cname == nullptr)
        {
            diag_fatal(DIAG_CODEGEN, "missing name for composite/enum type");
        }
        Str nm = { .ptr = cname, .len = strlen(cname) };
        if (ty->c_name != nullptr)
        {
            sb_append_str(sb, nm);
        }
        else
        {
            gen_ident(sb, nm);
        }
        return;
    }

    sb_append_str(sb, map_c_type_from_ty(ty));
}

static void gen_c_type(StrBuilder *sb, const Type *ty)
{
    gen_c_type_d(sb, ty, 0);
}

static void gen_char_lit(StrBuilder *sb, u8 ch)
{
    if (ch >= 0x80)
    {
        sb_append_fmt(sb, "((char)0x%02x)", (unsigned int)ch);
        return;
    }
    sb_append_char(sb, '\'');
    switch (ch)
    {
        case '\'':
            {
                sb_append_cstr(sb, "\\'");
                break;
            }
        case '\\':
            {
                sb_append_cstr(sb, "\\\\");
                break;
            }
        case '\n':
            {
                sb_append_cstr(sb, "\\n");
                break;
            }
        case '\r':
            {
                sb_append_cstr(sb, "\\r");
                break;
            }
        case '\t':
            {
                sb_append_cstr(sb, "\\t");
                break;
            }
        case '\0':
            {
                sb_append_cstr(sb, "\\0");
                break;
            }
        default:
            {
                if (ch < 0x20 || ch >= 0x7F)
                {
                    sb_append_fmt(sb, "\\x%02x", (unsigned int)ch);
                }
                else
                {
                    sb_append_char(sb, (char)ch);
                }
                break;
            }
    }
    sb_append_char(sb, '\'');
}

static const char *binary_op_str(NodeKind kind)
{
    switch (kind)
    {
        case ND_ADD:
            return " + ";
        case ND_SUB:
            return " - ";
        case ND_MUL:
            return " * ";
        case ND_DIV:
            return " / ";
        case ND_MOD:
            return " % ";
        case ND_SHL:
            return " << ";
        case ND_SHR:
            return " >> ";
        case ND_BITAND:
            return " & ";
        case ND_BITXOR:
            return " ^ ";
        case ND_BITOR:
            return " | ";
        case ND_LT:
            return " < ";
        case ND_LE:
            return " <= ";
        case ND_GT:
            return " > ";
        case ND_GE:
            return " >= ";
        case ND_EQ:
            return " == ";
        case ND_NE:
            return " != ";
        case ND_LOGAND:
            return " && ";
        case ND_LOGOR:
            return " || ";
        default:
            return nullptr;
    }
}

static const char *assign_op_str(AssignOp op)
{
    switch (op)
    {
        case ASSIGN_PLAIN:
            return " = ";
        case ASSIGN_ADD:
            return " += ";
        case ASSIGN_SUB:
            return " -= ";
        case ASSIGN_MUL:
            return " *= ";
        case ASSIGN_DIV:
            return " /= ";
        case ASSIGN_MOD:
            return " %= ";
        case ASSIGN_SHL:
            return " <<= ";
        case ASSIGN_SHR:
            return " >>= ";
        case ASSIGN_BITAND:
            return " &= ";
        case ASSIGN_BITXOR:
            return " ^= ";
        case ASSIGN_BITOR:
            return " |= ";
    }
    return " = ";
}

static void
gen_expr_opt(StrBuilder *sb, const Node *node, bool parens, bool in_const);

static void gen_expr(StrBuilder *sb, const Node *node)
{
    gen_expr_opt(sb, node, true, false);
}

static void gen_expr_top(StrBuilder *sb, const Node *node)
{
    gen_expr_opt(sb, node, false, false);
}

static const Proc *codegen_cur_proc(void);
static bool        try_eval_const_int(
           const Node *node,
           i64        *out_val,
           bool       *out_unsigned,
           u32         depth
       );
static bool try_eval_const_float(const Node *node, double *out_val, u32 depth);
static const Node *const_resolve_init(const Node *node, u32 depth);
static i64         trunc_const_int_for_ty(const Type *ty, i64 val);
static void gen_const_int_literal(StrBuilder *sb, const Type *ty, i64 val);

static void gen_const_float_literal(StrBuilder *sb, const Type *ty, double val)
{
    sb_append_cstr(sb, "((");
    gen_c_type(sb, ty);
    sb_append_cstr(sb, ")");
    if (isnan(val))
    {
        sb_append_cstr(sb, "NAN");
    }
    else if (isinf(val))
    {
        sb_append_cstr(sb, signbit(val) ? "(-INFINITY)" : "INFINITY");
    }
    else if (ty != nullptr && ty->kind == TY_F32)
    {
        sb_append_fmt(sb, "%.9a", (double)(float)val);
    }
    else
    {
        sb_append_fmt(sb, "%.17a", val);
    }
    sb_append_char(sb, ')');
}

static void
gen_builtin_expr(StrBuilder *sb, const Node *node, bool parens, bool in_const)
{
    switch (node->builtin)
    {
        case BLT_CAST:
            {
                if (node->args == nullptr || node->args->ty == nullptr ||
                    node->target_ty == nullptr)
                {
                    diag_fatal(
                        DIAG_CODEGEN,
                        "missing argument or type in '@cast'"
                    );
                }
                if (ty_eq(node->args->ty, node->target_ty))
                {
                    gen_expr_opt(sb, node->args, parens, in_const);
                    return;
                }
                if ((node->args->ty->kind == TY_SLICE &&
                     node->target_ty->kind == TY_STR) ||
                    (node->args->ty->kind == TY_STR &&
                     node->target_ty->kind == TY_SLICE))
                {
                    const Node *arg = node->args;
                    if (in_const)
                    {
                        const Node *resolved = const_resolve_init(arg, 0);
                        if (resolved != nullptr && resolved->kind == ND_STR)
                        {
                            const char *ptr_cast =
                                (node->target_ty->kind == TY_SLICE &&
                                 node->target_ty->is_mut)
                                    ? "(uint8_t *)"
                                    : "(const uint8_t *)";
                            sb_append_fmt(sb, "{ .ptr = %s", ptr_cast);
                            sb_append_escaped_cstr(sb, resolved->str);
                            sb_append_fmt(
                                sb,
                                ", .len = %zuULL }",
                                (size_t)resolved->str.len
                            );
                            return;
                        }
                    }
                    sb_append_cstr(sb, "((union { ");
                    gen_c_type(sb, arg->ty);
                    sb_append_cstr(sb, " s; ");
                    gen_c_type(sb, node->target_ty);
                    sb_append_cstr(sb, " d; }){ .s = ");
                    gen_expr_opt(sb, arg, false, in_const);
                    sb_append_cstr(sb, " }).d");
                    return;
                }
                if (parens)
                {
                    sb_append_char(sb, '(');
                }
                sb_append_char(sb, '(');
                gen_c_type(sb, node->target_ty);
                sb_append_cstr(sb, ")(");
                gen_expr_opt(sb, node->args, false, in_const);
                sb_append_char(sb, ')');
                if (parens)
                {
                    sb_append_char(sb, ')');
                }
                return;
            }
        case BLT_BIT_CAST:
            {
                const Node *arg = node->args;
                if (arg == nullptr || node->target_ty == nullptr)
                {
                    diag_fatal(
                        DIAG_CODEGEN,
                        "missing argument or type in '@bit_cast'"
                    );
                }
                const Type *src_ty = arg->ty;
                const Type *dst_ty = node->target_ty;
                if (in_const && src_ty != nullptr && dst_ty != nullptr)
                {
                    bool src_int = ty_is_integer(src_ty) ||
                                   src_ty->kind == TY_BOOL ||
                                   src_ty->kind == TY_ENUM;
                    bool dst_int = ty_is_integer(dst_ty) ||
                                   dst_ty->kind == TY_BOOL ||
                                   dst_ty->kind == TY_ENUM;
                    if (src_int && dst_int)
                    {
                        i64  iv  = 0;
                        bool isu = false;
                        if (try_eval_const_int(arg, &iv, &isu, 0))
                        {
                            gen_const_int_literal(
                                sb,
                                dst_ty,
                                trunc_const_int_for_ty(dst_ty, iv)
                            );
                            return;
                        }
                        sb_append_cstr(sb, "((");
                        gen_c_type(sb, dst_ty);
                        sb_append_cstr(sb, ")(");
                        gen_c_type(sb, src_ty);
                        sb_append_cstr(sb, ")(");
                        gen_expr_opt(sb, arg, false, true);
                        sb_append_cstr(sb, "))");
                        return;
                    }
                    if (ty_is_float(src_ty) && dst_int)
                    {
                        double fv = 0.0;
                        if (try_eval_const_float(arg, &fv, 0))
                        {
                            i64 bits = 0;
                            if (src_ty->kind == TY_F32)
                            {
                                float f = (float)fv;
                                u32   u = 0;
                                memcpy(&u, &f, sizeof(u));
                                bits = (i64)(u64)u;
                            }
                            else
                            {
                                u64 u = 0;
                                memcpy(&u, &fv, sizeof(u));
                                bits = (i64)u;
                            }
                            gen_const_int_literal(
                                sb,
                                dst_ty,
                                trunc_const_int_for_ty(dst_ty, bits)
                            );
                            return;
                        }
                    }
                    if (src_int && ty_is_float(dst_ty))
                    {
                        i64  iv  = 0;
                        bool isu = false;
                        if (try_eval_const_int(arg, &iv, &isu, 0))
                        {
                            double fv = 0.0;
                            if (dst_ty->kind == TY_F32)
                            {
                                u32   u = (u32)(u64)iv;
                                float f = 0.0f;
                                memcpy(&f, &u, sizeof(f));
                                fv = (double)f;
                            }
                            else
                            {
                                u64 u = (u64)iv;
                                memcpy(&fv, &u, sizeof(fv));
                            }
                            gen_const_float_literal(sb, dst_ty, fv);
                            return;
                        }
                    }
                    if ((ty_is_ptr(src_ty) || src_int) &&
                        (ty_is_ptr(dst_ty) || dst_int))
                    {
                        sb_append_cstr(sb, "((");
                        gen_c_type(sb, dst_ty);
                        sb_append_cstr(sb, ")(");
                        gen_expr_opt(sb, arg, false, true);
                        sb_append_cstr(sb, "))");
                        return;
                    }
                }
                sb_append_cstr(sb, "((union { ");
                gen_c_type(sb, arg->ty);
                sb_append_cstr(sb, " s; ");
                gen_c_type(sb, node->target_ty);
                sb_append_cstr(sb, " d; }){ .s = ");
                gen_expr_opt(sb, arg, false, in_const);
                sb_append_cstr(sb, " }).d");
                return;
            }
        case BLT_SIZE_OF:
            {
                sb_append_cstr(sb, "sizeof(");
                gen_c_type(sb, node->target_ty);
                sb_append_char(sb, ')');
                return;
            }
        case BLT_ALIGN_OF:
            {
                sb_append_cstr(sb, "_Alignof(");
                gen_c_type(sb, node->target_ty);
                sb_append_char(sb, ')');
                return;
            }

        case BLT_MIN:
        case BLT_MAX:
            {
                const Node *a = node->args;
                const Node *b = a != nullptr ? a->next : nullptr;
                if (a == nullptr || b == nullptr)
                {
                    diag_fatal(
                        DIAG_CODEGEN,
                        "missing argument in '@min'/'@max'"
                    );
                }
                if (in_const)
                {
                    const char *cmp = node->builtin == BLT_MIN ? " < " : " > ";
                    sb_append_char(sb, '(');
                    gen_expr_opt(sb, a, true, true);
                    sb_append_cstr(sb, cmp);
                    gen_expr_opt(sb, b, true, true);
                    sb_append_cstr(sb, " ? ");
                    gen_expr_opt(sb, a, true, true);
                    sb_append_cstr(sb, " : ");
                    gen_expr_opt(sb, b, true, true);
                    sb_append_char(sb, ')');
                }
                else
                {
                    sb_append_fmt(
                        sb,
                        "tinoc_%s_%s(",
                        node->builtin == BLT_MIN ? "min" : "max",
                        ty_name(node->ty)
                    );
                    gen_expr_top(sb, a);
                    sb_append_cstr(sb, ", ");
                    gen_expr_top(sb, b);
                    sb_append_char(sb, ')');
                }
                return;
            }
        case BLT_CLAMP:
            {
                const Node *x  = node->args;
                const Node *lo = x != nullptr ? x->next : nullptr;
                const Node *hi = lo != nullptr ? lo->next : nullptr;
                if (x == nullptr || lo == nullptr || hi == nullptr)
                {
                    diag_fatal(DIAG_CODEGEN, "missing argument in '@clamp'");
                }
                if (in_const)
                {
                    sb_append_char(sb, '(');
                    gen_expr_opt(sb, x, true, true);
                    sb_append_cstr(sb, " < ");
                    gen_expr_opt(sb, lo, true, true);
                    sb_append_cstr(sb, " ? ");
                    gen_expr_opt(sb, lo, true, true);
                    sb_append_cstr(sb, " : (");
                    gen_expr_opt(sb, x, true, true);
                    sb_append_cstr(sb, " > ");
                    gen_expr_opt(sb, hi, true, true);
                    sb_append_cstr(sb, " ? ");
                    gen_expr_opt(sb, hi, true, true);
                    sb_append_cstr(sb, " : ");
                    gen_expr_opt(sb, x, true, true);
                    sb_append_cstr(sb, "))");
                }
                else
                {
                    sb_append_fmt(sb, "tinoc_clamp_%s(", ty_name(node->ty));
                    gen_expr_top(sb, x);
                    sb_append_cstr(sb, ", ");
                    gen_expr_top(sb, lo);
                    sb_append_cstr(sb, ", ");
                    gen_expr_top(sb, hi);
                    sb_append_char(sb, ')');
                }
                return;
            }
        case BLT_ABS:
            {
                const Node *x = node->args;
                if (x == nullptr)
                {
                    diag_fatal(DIAG_CODEGEN, "missing argument in '@abs'");
                }
                if (in_const)
                {
                    Str c_ty = map_c_type_from_ty(node->ty);
                    Str u_ty = STR_EMPTY;
                    if (node->ty != nullptr)
                    {
                        switch (node->ty->kind)
                        {
                            case TY_I8:
                            case TY_I16:
                            case TY_I32:
                                u_ty = STR_LIT("uint32_t");
                                break;
                            case TY_I64:
                                u_ty = STR_LIT("uint64_t");
                                break;
                            case TY_ISIZE:
                                u_ty = STR_LIT("size_t");
                                break;
                            default:
                                break;
                        }
                    }
                    if (u_ty.len > 0)
                    {
                        sb_append_cstr(sb, "((");
                        sb_append_str(sb, c_ty);
                        sb_append_cstr(sb, ")(");
                        gen_expr_opt(sb, x, true, true);
                        sb_append_cstr(sb, " < (");
                        sb_append_str(sb, c_ty);
                        sb_append_cstr(sb, ")0 ? (");
                        sb_append_str(sb, c_ty);
                        sb_append_cstr(sb, ")((");
                        sb_append_str(sb, u_ty);
                        sb_append_cstr(sb, ")0 - (");
                        sb_append_str(sb, u_ty);
                        sb_append_cstr(sb, ")(");
                        gen_expr_opt(sb, x, true, true);
                        sb_append_cstr(sb, ")) : ");
                        gen_expr_opt(sb, x, true, true);
                        sb_append_cstr(sb, "))");
                    }
                    else if (node->ty != nullptr && ty_is_unsigned(node->ty))
                    {
                        sb_append_cstr(sb, "((");
                        sb_append_str(sb, c_ty);
                        sb_append_cstr(sb, ")(");
                        gen_expr_opt(sb, x, true, true);
                        sb_append_cstr(sb, "))");
                    }
                    else
                    {
                        sb_append_cstr(sb, "((");
                        sb_append_str(sb, c_ty);
                        sb_append_cstr(sb, ")(");
                        gen_expr_opt(sb, x, true, true);
                        sb_append_cstr(sb, " < (");
                        sb_append_str(sb, c_ty);
                        sb_append_cstr(sb, ")0 ? -");
                        gen_expr_opt(sb, x, true, true);
                        sb_append_cstr(sb, " : ");
                        gen_expr_opt(sb, x, true, true);
                        sb_append_cstr(sb, "))");
                    }
                }
                else
                {
                    sb_append_fmt(sb, "tinoc_abs_%s(", ty_name(node->ty));
                    gen_expr_top(sb, x);
                    sb_append_char(sb, ')');
                }
                return;
            }
        case BLT_ASSERT:
            {
                const Node *cond = node->args;
                if (cond == nullptr)
                {
                    diag_fatal(DIAG_CODEGEN, "missing argument in '@assert'");
                }
                Str expr_s =
                    cond->span.loc != nullptr
                        ? str_from_parts(cond->span.loc, cond->span.len)
                        : STR_LIT("assertion");
                SpanLoc    loc = diag_locate_span(node->span);
                StrBuilder msg = sb_init(sb->arena);
                if (loc.ok)
                {
                    sb_append_fmt(&msg, "line %u: ", loc.line + 1);
                }
                sb_append_str(&msg, expr_s);
                sb_append_cstr(sb, "tinoc_assert(");
                gen_expr_top(sb, cond);
                sb_append_cstr(sb, ", ");
                sb_append_escaped_cstr(sb, sb_as_str(&msg));
                sb_append_char(sb, ')');
                return;
            }
        case BLT_ASSERT_EQ:
            {
                const Node *a = node->args;
                const Node *b = a != nullptr ? a->next : nullptr;
                if (a == nullptr || b == nullptr)
                {
                    diag_fatal(
                        DIAG_CODEGEN,
                        "missing argument in '@assert_eq'"
                    );
                }
                Str expr_s =
                    node->span.loc != nullptr
                        ? str_from_parts(node->span.loc, node->span.len)
                        : STR_LIT("@assert_eq");
                SpanLoc    loc = diag_locate_span(node->span);
                StrBuilder msg = sb_init(sb->arena);
                if (loc.ok)
                {
                    sb_append_fmt(&msg, "line %u: ", loc.line + 1);
                }
                sb_append_str(&msg, expr_s);
                sb_append_cstr(sb, "tinoc_assert(");
                if (a->ty != nullptr && a->ty->kind == TY_STR)
                {
                    sb_append_cstr(sb, "tinoc_str_eq(");
                    gen_expr_top(sb, a);
                    sb_append_cstr(sb, ", ");
                    gen_expr_top(sb, b);
                    sb_append_char(sb, ')');
                }
                else
                {
                    sb_append_char(sb, '(');
                    gen_expr(sb, a);
                    sb_append_cstr(sb, " == ");
                    gen_expr(sb, b);
                    sb_append_char(sb, ')');
                }
                sb_append_cstr(sb, ", ");
                sb_append_escaped_cstr(sb, sb_as_str(&msg));
                sb_append_char(sb, ')');
                return;
            }

        case BLT_FIELDS_OF:
        case BLT_FIELD:
            diag_fatal(
                DIAG_CODEGEN,
                "internal: compile-time reflection builtin reached codegen"
            );
            return;
        case BLT_ENUM_NAME:
            {
                if (node->args == nullptr || node->args->ty == nullptr)
                {
                    diag_fatal(
                        DIAG_CODEGEN,
                        "missing argument or type in '@enum_name'"
                    );
                }
                const Type *ety = node->args->ty;
                const char *cname =
                    ety->c_name != nullptr ? ety->c_name : ety->name;
                if (cname == nullptr)
                {
                    diag_fatal(
                        DIAG_CODEGEN,
                        "missing enum name in '@enum_name'"
                    );
                }
                sb_append_fmt(sb, "tinoc_enum_name_%s(", cname);
                gen_expr_top(sb, node->args);
                sb_append_char(sb, ')');
                return;
            }
        case BLT_ERROR_NAME:
            {
                if (node->args == nullptr || node->args->ty == nullptr)
                {
                    diag_fatal(
                        DIAG_CODEGEN,
                        "missing argument or type in '@error_name'"
                    );
                }
                const Type *ety = node->args->ty;
                const char *cname =
                    ety->c_name != nullptr ? ety->c_name : ety->name;
                if (cname == nullptr)
                {
                    diag_fatal(
                        DIAG_CODEGEN,
                        "missing error name in '@error_name'"
                    );
                }
                sb_append_fmt(sb, "tinoc_err_name_%s(", cname);
                gen_expr_top(sb, node->args);
                sb_append_char(sb, ')');
                return;
            }
        case BLT_VA_START:
            {
                if (node->args == nullptr)
                {
                    diag_fatal(DIAG_CODEGEN, "missing argument in '@va_start'");
                }
                const Proc  *cur_fn = codegen_cur_proc();
                const Param *last_p = nullptr;
                if (cur_fn != nullptr)
                {
                    for (const Param *p = cur_fn->params; p != nullptr;
                         p              = p->next)
                    {
                        last_p = p;
                    }
                }
                sb_append_cstr(sb, "va_start(*(");
                gen_expr_top(sb, node->args);
                sb_append_char(sb, ')');
                if (last_p != nullptr)
                {
                    sb_append_cstr(sb, ", ");
                    gen_ident(sb, last_p->name);
                }
                else if (cur_fn != nullptr && cur_fn->is_variadic)
                {
                    sb_append_cstr(sb, " TNC_VA0_START_COMMA");
                }
                sb_append_char(sb, ')');
                return;
            }
        case BLT_VA_ARG:
            {
                if (node->args == nullptr || node->target_ty == nullptr)
                {
                    diag_fatal(
                        DIAG_CODEGEN,
                        "missing argument or type in '@va_arg'"
                    );
                }
                sb_append_cstr(sb, "va_arg(*(");
                gen_expr_top(sb, node->args);
                sb_append_cstr(sb, "), ");
                gen_c_type(sb, node->target_ty);
                sb_append_char(sb, ')');
                return;
            }
        case BLT_VA_END:
            {
                if (node->args == nullptr)
                {
                    diag_fatal(DIAG_CODEGEN, "missing argument in '@va_end'");
                }
                sb_append_cstr(sb, "va_end(*(");
                gen_expr_top(sb, node->args);
                sb_append_cstr(sb, "))");
                return;
            }
        case BLT_VA_COPY:
            {
                if (node->args == nullptr || node->args->next == nullptr)
                {
                    diag_fatal(DIAG_CODEGEN, "missing argument in '@va_copy'");
                }
                sb_append_cstr(sb, "va_copy(*(");
                gen_expr_top(sb, node->args);
                sb_append_cstr(sb, "), *(");
                gen_expr_top(sb, node->args->next);
                sb_append_cstr(sb, "))");
                return;
            }
        case BLT_COMPILE_ERROR:
        case BLT_COMPILE_WARN:
        case BLT_IS_FN:
        case BLT_IS_VOID:
        case BLT_HAS_DECL:
        case BLT_OFFSET_OF:
        case BLT_TYPE_OF:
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
        case BLT_HAS_FIELD:
        case BLT_TYPE_NAME:
        case BLT_HAS_FEATURE:
        case BLT_TARGET_OS:
        case BLT_TARGET_ARCH:
        case BLT_TARGET_PTR_WIDTH:
        case BLT_TARGET_ENDIAN:
        case BLT_BUILD_PROFILE:
            return;
    }
}

typedef struct HoistEntry
{
    const Node *node;
    u32         id;
    bool        is_try;
    bool        is_void;
    bool        is_sc;
    bool        is_rtmp;
    bool        is_val_tmp;
} HoistEntry;

typedef struct
{
    Str         key;
    const Type *ty;
    const Node *init;
    bool        has_int_val;
    i64         int_val;
    bool        is_unsigned;
} ConstBinding;

static Vec(ConstBinding) g_const_bindings = {};

static void const_map_reset(void)
{
    vec_free(&g_const_bindings, nullptr);
}

static const ConstBinding *const_map_lookup(Str key)
{
    for (usize i = g_const_bindings.len; i > 0; i--)
    {
        if (str_eq(g_const_bindings.items[i - 1].key, key))
        {
            return &g_const_bindings.items[i - 1];
        }
    }
    return nullptr;
}

static const Node *const_resolve_init(const Node *node, u32 depth)
{
    if (node == nullptr || depth > 32)
    {
        return node;
    }
    if (node->kind == ND_IDENT)
    {
        Str key = node->c_name.len > 0 ? node->c_name : node->name;
        const ConstBinding *cb = const_map_lookup(key);
        if (cb != nullptr && cb->init != nullptr)
        {
            return const_resolve_init(cb->init, depth + 1);
        }
    }
    return node;
}

static bool try_eval_const_float(const Node *node, double *out_val, u32 depth)
{
    if (node == nullptr || depth > 32)
    {
        return false;
    }
    switch (node->kind)
    {
        case ND_FLOAT:
            *out_val = node->fval;
            return true;
        case ND_POS:
            return try_eval_const_float(node->lhs, out_val, depth + 1);
        case ND_NEG:
            {
                double v = 0.0;
                if (!try_eval_const_float(node->lhs, &v, depth + 1))
                {
                    return false;
                }
                *out_val = -v;
                return true;
            }
        case ND_IDENT:
            {
                Str key = node->c_name.len > 0 ? node->c_name : node->name;
                const ConstBinding *cb = const_map_lookup(key);
                if (cb != nullptr && cb->init != nullptr)
                {
                    return try_eval_const_float(cb->init, out_val, depth + 1);
                }
                return false;
            }
        case ND_BUILTIN:
            {
                if (node->builtin == BLT_CAST && node->args != nullptr)
                {
                    if (node->args->ty != nullptr &&
                        ty_is_float(node->args->ty))
                    {
                        double v = 0.0;
                        if (!try_eval_const_float(node->args, &v, depth + 1))
                        {
                            return false;
                        }
                        *out_val =
                            (node->ty != nullptr && node->ty->kind == TY_F32)
                                ? (double)(float)v
                                : v;
                        return true;
                    }
                    i64  iv  = 0;
                    bool isu = false;
                    if (try_eval_const_int(node->args, &iv, &isu, depth + 1))
                    {
                        double v = isu ? (double)(u64)iv : (double)iv;
                        *out_val =
                            (node->ty != nullptr && node->ty->kind == TY_F32)
                                ? (double)(float)v
                                : v;
                        return true;
                    }
                }
                return false;
            }
        default:
            return false;
    }
}

static u32 const_int_bit_width(const Type *ty)
{
    if (ty == nullptr)
    {
        return 64;
    }
    switch (ty->kind)
    {
        case TY_BOOL:
        case TY_CHAR:
        case TY_I8:
        case TY_U8:
            return 8;
        case TY_I16:
        case TY_U16:
            return 16;
        case TY_I32:
        case TY_U32:
            return 32;
        case TY_ISIZE:
        case TY_USIZE:
            return (u32)(sizeof(size_t) * 8U);
        default:
            return 64;
    }
}

static void gen_const_int_literal(StrBuilder *sb, const Type *ty, i64 val)
{
    const Type *base_ty =
        (ty != nullptr && ty->kind == TY_ENUM && ty->base != nullptr) ? ty->base
                                                                      : ty;
    sb_append_cstr(sb, "((");
    gen_c_type(sb, ty);
    sb_append_cstr(sb, ")");
    if (base_ty != nullptr && ty_is_unsigned(base_ty))
    {
        sb_append_fmt(sb, "%lluULL)", (unsigned long long)(u64)val);
    }
    else if (val == INT64_MIN)
    {
        sb_append_cstr(sb, "(-9223372036854775807LL - 1))");
    }
    else
    {
        sb_append_fmt(sb, "%lldLL)", (long long)val);
    }
}

static i64 trunc_const_int_for_ty(const Type *ty, i64 val)
{
    if (ty == nullptr)
    {
        return val;
    }
    if (ty->kind == TY_ENUM && ty->base != nullptr)
    {
        ty = ty->base;
    }
    u64 u = (u64)val;
    switch (ty->kind)
    {
        case TY_BOOL:
            return u != 0 ? 1 : 0;
        case TY_CHAR:
        case TY_U8:
            return (i64)(u & 0xFFULL);
        case TY_I8:
            return (i64)(i8)(u8)(u & 0xFFULL);
        case TY_U16:
            return (i64)(u & 0xFFFFULL);
        case TY_I16:
            return (i64)(i16)(u16)(u & 0xFFFFULL);
        case TY_U32:
            return (i64)(u & 0xFFFFFFFFULL);
        case TY_I32:
            return (i64)(i32)(u32)(u & 0xFFFFFFFFULL);
        case TY_I64:
        case TY_ISIZE:
        case TY_U64:
        case TY_USIZE:
        default:
            return val;
    }
}

static bool try_eval_const_int(
    const Node *node,
    i64        *out_val,
    bool       *out_unsigned,
    u32         depth
)
{
    if (node == nullptr || depth > 64)
    {
        return false;
    }

    switch (node->kind)
    {
        case ND_NUM:
        case ND_GENERIC_VAL:
        case ND_CHAR:
            *out_val      = node->val;
            *out_unsigned = node->ty != nullptr && ty_is_unsigned(node->ty);
            return true;
        case ND_BOOL:
            *out_val      = node->bool_val ? 1 : 0;
            *out_unsigned = false;
            return true;
        case ND_IDENT:
            {
                Str key = node->c_name.len > 0 ? node->c_name : node->name;
                const ConstBinding *cb = const_map_lookup(key);
                if (cb != nullptr && cb->has_int_val)
                {
                    *out_val      = cb->int_val;
                    *out_unsigned = cb->is_unsigned;
                    return true;
                }
                return false;
            }
        case ND_POS:
            return try_eval_const_int(
                node->lhs,
                out_val,
                out_unsigned,
                depth + 1
            );
        case ND_NEG:
            {
                i64  v = 0;
                bool u = false;
                if (!try_eval_const_int(node->lhs, &v, &u, depth + 1))
                {
                    return false;
                }
                *out_val =
                    trunc_const_int_for_ty(node->ty, (i64)(0ULL - (u64)v));
                *out_unsigned = node->ty != nullptr && ty_is_unsigned(node->ty);
                return true;
            }
        case ND_BITNOT:
            {
                i64  v = 0;
                bool u = false;
                if (!try_eval_const_int(node->lhs, &v, &u, depth + 1))
                {
                    return false;
                }
                *out_val = trunc_const_int_for_ty(node->ty, (i64)(~(u64)v));
                *out_unsigned = node->ty != nullptr && ty_is_unsigned(node->ty);
                return true;
            }
        case ND_NOT:
            {
                i64  v = 0;
                bool u = false;
                if (!try_eval_const_int(node->lhs, &v, &u, depth + 1))
                {
                    return false;
                }
                *out_val      = (v == 0) ? 1 : 0;
                *out_unsigned = false;
                return true;
            }
        case ND_BUILTIN:
            {
                if ((node->builtin == BLT_CAST ||
                     node->builtin == BLT_BIT_CAST) &&
                    node->args != nullptr && node->ty != nullptr &&
                    (ty_is_integer(node->ty) || node->ty->kind == TY_BOOL))
                {
                    if (node->builtin == BLT_BIT_CAST &&
                        node->args->ty != nullptr &&
                        ty_is_float(node->args->ty))
                    {
                        double fv = 0.0;
                        if (!try_eval_const_float(node->args, &fv, depth + 1))
                        {
                            return false;
                        }
                        i64 bits = 0;
                        if (node->args->ty->kind == TY_F32)
                        {
                            float f = (float)fv;
                            u32   u = 0;
                            memcpy(&u, &f, sizeof(u));
                            bits = (i64)(u64)u;
                        }
                        else
                        {
                            u64 u = 0;
                            memcpy(&u, &fv, sizeof(u));
                            bits = (i64)u;
                        }
                        *out_val      = trunc_const_int_for_ty(node->ty, bits);
                        *out_unsigned = ty_is_unsigned(node->ty);
                        return true;
                    }
                    i64  v = 0;
                    bool u = false;
                    if (!try_eval_const_int(node->args, &v, &u, depth + 1))
                    {
                        return false;
                    }
                    *out_val      = trunc_const_int_for_ty(node->ty, v);
                    *out_unsigned = ty_is_unsigned(node->ty);
                    return true;
                }
                return false;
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
        case ND_LT:
        case ND_LE:
        case ND_GT:
        case ND_GE:
        case ND_LOGAND:
        case ND_LOGOR:
            {
                if (node->lhs == nullptr || node->rhs == nullptr)
                {
                    return false;
                }
                if (node->lhs->ty != nullptr && ty_is_float(node->lhs->ty))
                {
                    return false;
                }
                i64  lv = 0;
                i64  rv = 0;
                bool lu = false;
                bool ru = false;
                if (!try_eval_const_int(node->lhs, &lv, &lu, depth + 1))
                {
                    return false;
                }
                if (node->kind == ND_LOGAND && lv == 0)
                {
                    *out_val = 0;
                    *out_unsigned =
                        node->ty != nullptr && ty_is_unsigned(node->ty);
                    return true;
                }
                if (node->kind == ND_LOGOR && lv != 0)
                {
                    *out_val = 1;
                    *out_unsigned =
                        node->ty != nullptr && ty_is_unsigned(node->ty);
                    return true;
                }
                if (!try_eval_const_int(node->rhs, &rv, &ru, depth + 1))
                {
                    return false;
                }
                bool is_shift = (node->kind == ND_SHL || node->kind == ND_SHR);
                bool is_u = (node->ty != nullptr && ty_is_unsigned(node->ty)) ||
                            (node->lhs->ty != nullptr &&
                             ty_is_unsigned(node->lhs->ty)) ||
                            lu ||
                            (!is_shift && ((node->rhs->ty != nullptr &&
                                            ty_is_unsigned(node->rhs->ty)) ||
                                           ru));
                u64 l   = (u64)lv;
                u64 r   = (u64)rv;
                i64 res = 0;
                switch (node->kind)
                {
                    case ND_ADD:
                        res = (i64)(l + r);
                        break;
                    case ND_SUB:
                        res = (i64)(l - r);
                        break;
                    case ND_MUL:
                        res = (i64)(l * r);
                        break;
                    case ND_DIV:
                        if (rv == 0)
                        {
                            return false;
                        }
                        if (is_u)
                        {
                            res = (i64)(l / r);
                        }
                        else
                        {
                            if (lv == INT64_MIN && rv == -1)
                            {
                                return false;
                            }
                            res = lv / rv;
                        }
                        break;
                    case ND_MOD:
                        if (rv == 0)
                        {
                            return false;
                        }
                        if (is_u)
                        {
                            res = (i64)(l % r);
                        }
                        else
                        {
                            if (lv == INT64_MIN && rv == -1)
                            {
                                return false;
                            }
                            res = lv % rv;
                        }
                        break;
                    case ND_SHL:
                        {
                            u32 w = const_int_bit_width(node->ty);
                            if ((!ru && rv < 0) || r >= (u64)w)
                            {
                                return false;
                            }
                            res = (i64)(l << (unsigned)r);
                            break;
                        }
                    case ND_SHR:
                        {
                            u32 w = const_int_bit_width(node->ty);
                            if ((!ru && rv < 0) || r >= (u64)w)
                            {
                                return false;
                            }
                            if (is_u)
                            {
                                u64 masked =
                                    (w < 64) ? (l & ((1ULL << w) - 1ULL)) : l;
                                res = (i64)(masked >> (unsigned)r);
                            }
                            else if (lv < 0 && r > 0)
                            {
                                res = (i64)(~((~(u64)lv) >> (unsigned)r));
                            }
                            else
                            {
                                res = (i64)((u64)lv >> (unsigned)r);
                            }
                            break;
                        }
                    case ND_BITAND:
                        res = (i64)(l & r);
                        break;
                    case ND_BITXOR:
                        res = (i64)(l ^ r);
                        break;
                    case ND_BITOR:
                        res = (i64)(l | r);
                        break;
                    case ND_EQ:
                        res = (l == r) ? 1 : 0;
                        break;
                    case ND_NE:
                        res = (l != r) ? 1 : 0;
                        break;
                    case ND_LT:
                        res = (is_u ? (l < r) : (lv < rv)) ? 1 : 0;
                        break;
                    case ND_LE:
                        res = (is_u ? (l <= r) : (lv <= rv)) ? 1 : 0;
                        break;
                    case ND_GT:
                        res = (is_u ? (l > r) : (lv > rv)) ? 1 : 0;
                        break;
                    case ND_GE:
                        res = (is_u ? (l >= r) : (lv >= rv)) ? 1 : 0;
                        break;
                    case ND_LOGAND:
                        res = (lv != 0 && rv != 0) ? 1 : 0;
                        break;
                    case ND_LOGOR:
                        res = (lv != 0 || rv != 0) ? 1 : 0;
                        break;
                    default:
                        return false;
                }
                *out_val      = trunc_const_int_for_ty(node->ty, res);
                *out_unsigned = node->ty != nullptr && ty_is_unsigned(node->ty);
                return true;
            }
        default:
            return false;
    }
}

static bool node_is_const_zero(const Node *node, u32 depth)
{
    if (node == nullptr || depth > 32)
    {
        return false;
    }
    switch (node->kind)
    {
        case ND_NUM:
        case ND_GENERIC_VAL:
        case ND_CHAR:
            return node->val == 0;
        case ND_FLOAT:
            return node->fval == 0.0 && !signbit(node->fval);
        case ND_BOOL:
            return !node->bool_val;
        case ND_NULL:
            return true;
        case ND_STRUCT_LIT:
            return node->args == nullptr;
        case ND_ARRAY_LIT:
            if (node->args == nullptr)
            {
                return true;
            }
            if (node->rhs != nullptr)
            {
                return node_is_const_zero(node->args, depth + 1);
            }
            return false;
        case ND_BUILTIN:
            if (node->builtin == BLT_CAST && node->args != nullptr)
            {
                return node_is_const_zero(node->args, depth + 1);
            }
            return false;
        case ND_IDENT:
            {
                Str key = node->c_name.len > 0 ? node->c_name : node->name;
                const ConstBinding *cb = const_map_lookup(key);
                if (cb != nullptr)
                {
                    if (cb->has_int_val)
                    {
                        return cb->int_val == 0;
                    }
                    return node_is_const_zero(cb->init, depth + 1);
                }
                return false;
            }
        default:
            return false;
    }
}

static void const_map_push(Str key, const Type *ty, const Node *init)
{
    if (key.len == 0 || ty == nullptr || init == nullptr)
    {
        return;
    }
    bool has_iv = false;
    i64  iv     = 0;
    bool isu    = false;
    if (ty_is_integer(ty) || ty->kind == TY_BOOL)
    {
        if (try_eval_const_int(init, &iv, &isu, 0))
        {
            has_iv = true;
            iv     = trunc_const_int_for_ty(ty, iv);
            isu    = ty_is_unsigned(ty);
        }
    }
    ConstBinding cb = {
        .key         = key,
        .ty          = ty,
        .init        = init,
        .has_int_val = has_iv,
        .int_val     = iv,
        .is_unsigned = isu,
    };
    vec_push(&g_const_bindings, nullptr, cb);
}

static const HoistEntry *hoist_lookup(const Node *node);
static void              gen_local_ident(StrBuilder *sb, Str name);

static bool is_array_lvalue_d(const Node *node, u32 depth)
{
    if (depth > MAX_CG_DEPTH)
    {
        diag_fatal(DIAG_CODEGEN, "nesting depth limit exceeded");
    }
    if (node == nullptr)
    {
        return false;
    }
    switch (node->kind)
    {
        case ND_IDENT:
        case ND_DEREF_PTR:
        case ND_DEREF_REF:
            return true;
        case ND_INDEX:
            if (node->lhs != nullptr && node->lhs->ty != nullptr &&
                node->lhs->ty->kind == TY_ARRAY)
            {
                return is_array_lvalue_d(node->lhs, depth + 1);
            }
            return true;
        case ND_FIELD:
            if (node->lhs != nullptr && node->lhs->ty != nullptr &&
                (node->lhs->ty->kind == TY_PTR ||
                 node->lhs->ty->kind == TY_REF))
            {
                return true;
            }
            return is_array_lvalue_d(node->lhs, depth + 1);
        default:
            return false;
    }
}

static bool is_array_lvalue(const Node *node)
{
    return is_array_lvalue_d(node, 0);
}

static u32 g_expr_depth = 0;

static void
gen_expr_raw(StrBuilder *sb, const Node *node, bool parens, bool in_const);

static void
gen_expr_opt(StrBuilder *sb, const Node *node, bool parens, bool in_const)
{
    if (++g_expr_depth > MAX_CG_DEPTH)
    {
        diag_fatal(DIAG_CODEGEN, "nesting depth limit exceeded");
    }
    if (node->coerce_ty != nullptr && node->coerce_ty->kind == TY_SLICE &&
        node->ty != nullptr && node->ty->kind == TY_SLICE)
    {
        sb_append_fmt(sb, "tinoc_ro_%s(", node->ty->c_name);
        gen_expr_raw(sb, node, false, in_const);
        sb_append_char(sb, ')');
        g_expr_depth--;
        return;
    }

    gen_expr_raw(sb, node, parens, in_const);
    g_expr_depth--;
}

static void
gen_expr_raw_impl(StrBuilder *sb, const Node *node, bool parens, bool in_const)
{
    if (!in_const)
    {
        const HoistEntry *vhe = hoist_lookup(node);
        if (vhe != nullptr && vhe->is_val_tmp)
        {
            sb_append_fmt(sb, "_tnc_ev_%u", vhe->id);
            return;
        }
    }
    switch (node->kind)
    {
        case ND_NUM:
        case ND_GENERIC_VAL:
            {
                if (node->ty != nullptr)
                {
                    if (node->ty->kind == TY_U8 || node->ty->kind == TY_U16 ||
                        node->ty->kind == TY_U32)
                    {
                        sb_append_fmt(
                            sb,
                            "%lluU",
                            (unsigned long long)(u64)node->val
                        );
                        return;
                    }
                    if (node->ty->kind == TY_U64 || node->ty->kind == TY_USIZE)
                    {
                        sb_append_fmt(
                            sb,
                            "%lluULL",
                            (unsigned long long)(u64)node->val
                        );
                        return;
                    }
                    if (node->ty->kind == TY_I64 || node->ty->kind == TY_ISIZE)
                    {
                        if (node->val == INT64_MIN)
                        {
                            sb_append_cstr(sb, "(-9223372036854775807LL - 1)");
                        }
                        else
                        {
                            sb_append_fmt(sb, "%lldLL", (long long)node->val);
                        }
                        return;
                    }
                }

                if (node->val == INT64_MIN)
                {
                    sb_append_cstr(sb, "(-9223372036854775807LL - 1)");
                }
                else if (node->val >= 0 && node->val <= 2147483647LL)
                {
                    sb_append_fmt(sb, "%lld", (long long)node->val);
                }
                else
                {
                    sb_append_fmt(sb, "%lldLL", (long long)node->val);
                }
                return;
            }
        case ND_FLOAT:
            {
                bool is_f32 = node->ty != nullptr && node->ty->kind == TY_F32;
                if (isnan(node->fval))
                {
                    sb_append_cstr(
                        sb,
                        is_f32 ? "((float)NAN)" : "((double)NAN)"
                    );
                    return;
                }
                if (isinf(node->fval))
                {
                    if (signbit(node->fval))
                    {
                        sb_append_cstr(
                            sb,
                            is_f32 ? "(-(float)INFINITY)"
                                   : "(-(double)INFINITY)"
                        );
                    }
                    else
                    {
                        sb_append_cstr(
                            sb,
                            is_f32 ? "((float)INFINITY)" : "((double)INFINITY)"
                        );
                    }
                    return;
                }
                char buf[64] = {};
                (void)snprintf(buf, sizeof(buf), "%.17g", node->fval);
                sb_append_cstr(sb, buf);
                if (strchr(buf, '.') == nullptr &&
                    strchr(buf, 'e') == nullptr && strchr(buf, 'E') == nullptr)
                {
                    sb_append_cstr(sb, ".0");
                }
                if (is_f32)
                {
                    sb_append_char(sb, 'f');
                }
                return;
            }
        case ND_CHAR:
            {
                gen_char_lit(sb, (u8)node->val);
                return;
            }
        case ND_STR:
            {
                if (node->ty != nullptr && node->ty->kind == TY_CSTR)
                {
                    sb_append_escaped_cstr(sb, node->str);
                    return;
                }
                if (!in_const)
                {
                    sb_append_cstr(sb, "(str_t)");
                }
                sb_append_cstr(sb, "{ .ptr = (const uint8_t *)");
                sb_append_escaped_cstr(sb, node->str);
                sb_append_fmt(sb, ", .len = %zu }", (size_t)node->str.len);
                return;
            }

        case ND_BOOL:
            {
                sb_append_cstr(sb, node->bool_val ? "true" : "false");
                return;
            }
        case ND_NULL:
            {
                sb_append_cstr(sb, "NULL");
                return;
            }

        case ND_ENUM_LIT:
            {
                if (node->ty->c_name != nullptr)
                {
                    sb_append_cstr(sb, node->ty->c_name);
                }
                else
                {
                    gen_ident(sb, str_from_cstr(node->ty->name));
                }
                sb_append_char(sb, '_');
                sb_append_str(sb, node->name);
                return;
            }
        case ND_STRUCT_LIT:
            {
                if (!in_const)
                {
                    sb_append_char(sb, '(');
                    gen_c_type(sb, node->ty);
                    sb_append_char(sb, ')');
                }
                sb_append_char(sb, '{');
                if (node->args == nullptr)
                {
                    sb_append_char(sb, '0');
                }
                else
                {
                    sb_append_char(sb, ' ');
                    for (const Node *fi = node->args; fi != nullptr;
                         fi             = fi->next)
                    {
                        if (fi != node->args)
                        {
                            sb_append_cstr(sb, ", ");
                        }
                        sb_append_char(sb, '.');
                        gen_ident(sb, fi->name);
                        sb_append_cstr(sb, " = ");
                        gen_expr_opt(sb, fi->lhs, false, in_const);
                    }
                    sb_append_char(sb, ' ');
                }
                sb_append_char(sb, '}');
                return;
            }
        case ND_ARRAY_LIT:
            {
                if (node->args == nullptr)
                {
                    if (!in_const)
                    {
                        sb_append_char(sb, '(');
                        gen_c_type(sb, node->ty);
                        sb_append_char(sb, ')');
                    }
                    if (node->ty != nullptr && node->ty->kind == TY_SLICE)
                    {
                        sb_append_cstr(sb, "{ .ptr = NULL, .len = 0 }");
                    }
                    else
                    {
                        sb_append_cstr(sb, "{0}");
                    }
                    return;
                }

                if (node->rhs != nullptr)
                {
                    if (node->ty == nullptr)
                    {
                        diag_fatal(
                            DIAG_CODEGEN,
                            "missing type for array repeat literal"
                        );
                    }
                    if (!in_const)
                    {
                        sb_append_fmt(sb, "tinoc_fill_%s(", node->ty->c_name);
                        gen_expr_opt(sb, node->args, false, false);
                        sb_append_char(sb, ')');
                        return;
                    }
                    if (node_is_const_zero(node->args, 0))
                    {
                        sb_append_cstr(sb, "{0}");
                        return;
                    }
                    if (node->ty->array_len > 65536)
                    {
                        diag_fatal(
                            DIAG_CODEGEN,
                            "constant array repeat length %zu exceeds limit "
                            "(65536)",
                            (size_t)node->ty->array_len
                        );
                    }
                    sb_append_cstr(sb, "{ .data = { ");
                    for (usize i = 0; i < node->ty->array_len; i++)
                    {
                        if (i > 0)
                        {
                            sb_append_cstr(sb, ", ");
                        }
                        gen_expr_opt(sb, node->args, false, true);
                    }
                    sb_append_cstr(sb, " } }");
                    return;
                }

                if (!in_const)
                {
                    sb_append_char(sb, '(');
                    gen_c_type(sb, node->ty);
                    sb_append_char(sb, ')');
                }
                sb_append_cstr(sb, "{ .data = { ");
                for (const Node *el = node->args; el != nullptr; el = el->next)
                {
                    if (el != node->args)
                    {
                        sb_append_cstr(sb, ", ");
                    }
                    gen_expr_opt(sb, el, false, in_const);
                }
                sb_append_cstr(sb, " } }");
                return;
            }

        case ND_INDEX:
            {
                const Type *lhs_ty = node->lhs->ty;
                bool        idx_s =
                    node->rhs->ty != nullptr && ty_is_signed(node->rhs->ty);
                if (lhs_ty != nullptr && lhs_ty->kind == TY_ARRAY)
                {
                    gen_expr(sb, node->lhs);
                    if (!in_const)
                    {
                        sb_append_cstr(
                            sb,
                            idx_s ? ".data[tinoc_idx_s((int64_t)("
                                  : ".data[tinoc_idx_u((uint64_t)("
                        );
                        gen_expr_top(sb, node->rhs);
                        sb_append_fmt(
                            sb,
                            "), %zuULL)]",
                            (size_t)lhs_ty->array_len
                        );
                    }
                    else
                    {
                        sb_append_cstr(sb, ".data[");
                        gen_expr_top(sb, node->rhs);
                        sb_append_char(sb, ']');
                    }
                    return;
                }
                if (lhs_ty != nullptr &&
                    (lhs_ty->kind == TY_MPTR || lhs_ty->kind == TY_CSTR))
                {
                    gen_expr(sb, node->lhs);
                    sb_append_char(sb, '[');
                    gen_expr_top(sb, node->rhs);
                    sb_append_char(sb, ']');
                    return;
                }
                if (!in_const && lhs_ty != nullptr && lhs_ty->kind == TY_STR)
                {
                    sb_append_cstr(
                        sb,
                        idx_s ? "(*tinoc_str_at_s(" : "(*tinoc_str_at_u("
                    );
                    gen_expr_top(sb, node->lhs);
                    sb_append_cstr(
                        sb,
                        idx_s ? ", (int64_t)(" : ", (uint64_t)("
                    );
                    gen_expr_top(sb, node->rhs);
                    sb_append_cstr(sb, ")))");
                    return;
                }
                if (!in_const && lhs_ty != nullptr && lhs_ty->kind == TY_SLICE)
                {
                    sb_append_fmt(
                        sb,
                        idx_s ? "(*tinoc_at_s_%s(" : "(*tinoc_at_u_%s(",
                        lhs_ty->c_name
                    );
                    gen_expr_top(sb, node->lhs);
                    sb_append_cstr(
                        sb,
                        idx_s ? ", (int64_t)(" : ", (uint64_t)("
                    );
                    gen_expr_top(sb, node->rhs);
                    sb_append_cstr(sb, ")))");
                    return;
                }

                gen_expr(sb, node->lhs);
                sb_append_cstr(sb, ".ptr[");
                gen_expr_top(sb, node->rhs);
                sb_append_char(sb, ']');
                return;
            }
        case ND_SLICE:
            {
                const Type *lhs_ty = node->lhs->ty;
                const Type *dst_ty = node->ty;
                bool        lo_s   = node->init != nullptr &&
                            node->init->ty != nullptr &&
                            ty_is_signed(node->init->ty);
                bool hi_s = node->rhs != nullptr && node->rhs->ty != nullptr &&
                            ty_is_signed(node->rhs->ty);

                if (lhs_ty->kind == TY_STR)
                {
                    if (node->rhs != nullptr)
                    {
                        sb_append_cstr(sb, "tinoc_str_slice(");
                        gen_expr_top(sb, node->lhs);
                        sb_append_cstr(sb, ", ");
                        if (node->init != nullptr)
                        {
                            sb_append_cstr(
                                sb,
                                lo_s ? "tinoc_bound_s((int64_t)("
                                     : "tinoc_bound_u((uint64_t)("
                            );
                            gen_expr_top(sb, node->init);
                            sb_append_cstr(sb, "))");
                        }
                        else
                        {
                            sb_append_cstr(sb, "0ULL");
                        }
                        sb_append_cstr(
                            sb,
                            hi_s ? ", tinoc_bound_s((int64_t)("
                                 : ", tinoc_bound_u((uint64_t)("
                        );
                        gen_expr_top(sb, node->rhs);
                        sb_append_cstr(sb, ")))");
                        return;
                    }

                    sb_append_cstr(sb, "tinoc_str_tail(");
                    gen_expr_top(sb, node->lhs);
                    sb_append_cstr(sb, ", ");
                    if (node->init != nullptr)
                    {
                        sb_append_cstr(
                            sb,
                            lo_s ? "tinoc_bound_s((int64_t)("
                                 : "tinoc_bound_u((uint64_t)("
                        );
                        gen_expr_top(sb, node->init);
                        sb_append_cstr(sb, "))");
                    }
                    else
                    {
                        sb_append_cstr(sb, "0ULL");
                    }
                    sb_append_char(sb, ')');
                    return;
                }

                if (lhs_ty->kind == TY_ARRAY)
                {
                    const HoistEntry *he = hoist_lookup(node);
                    sb_append_fmt(sb, "tinoc_mk_%s(", dst_ty->c_name);
                    if (he != nullptr && he->is_rtmp)
                    {
                        sb_append_fmt(sb, "_tnc_rtmp_%u", he->id);
                    }
                    else if (!is_array_lvalue(node->lhs))
                    {
                        sb_append_cstr(sb, "((");
                        gen_c_type(sb, lhs_ty);
                        sb_append_cstr(sb, "[1]){ ");
                        gen_expr_top(sb, node->lhs);
                        sb_append_cstr(sb, " })[0]");
                    }
                    else
                    {
                        gen_expr(sb, node->lhs);
                    }
                    sb_append_fmt(
                        sb,
                        ".data, %zuULL, ",
                        (size_t)lhs_ty->array_len
                    );
                    if (node->init != nullptr)
                    {
                        sb_append_cstr(
                            sb,
                            lo_s ? "tinoc_bound_s((int64_t)("
                                 : "tinoc_bound_u((uint64_t)("
                        );
                        gen_expr_top(sb, node->init);
                        sb_append_cstr(sb, "))");
                    }
                    else
                    {
                        sb_append_cstr(sb, "0ULL");
                    }
                    sb_append_cstr(sb, ", ");
                    if (node->rhs != nullptr)
                    {
                        sb_append_cstr(
                            sb,
                            hi_s ? "tinoc_bound_s((int64_t)("
                                 : "tinoc_bound_u((uint64_t)("
                        );
                        gen_expr_top(sb, node->rhs);
                        sb_append_cstr(sb, "))");
                    }
                    else
                    {
                        sb_append_fmt(sb, "%zuULL", (size_t)lhs_ty->array_len);
                    }
                    sb_append_char(sb, ')');
                    return;
                }

                if (lhs_ty->kind == TY_MPTR)
                {
                    if (node->rhs == nullptr)
                    {
                        diag_fatal(
                            DIAG_CODEGEN,
                            "unbounded slice on multipointer requires upper "
                            "bound"
                        );
                    }
                    sb_append_fmt(sb, "tinoc_mk_%s(", dst_ty->c_name);
                    gen_expr(sb, node->lhs);
                    sb_append_cstr(sb, ", ((size_t)-1), ");
                    if (node->init != nullptr)
                    {
                        sb_append_cstr(
                            sb,
                            lo_s ? "tinoc_bound_s((int64_t)("
                                 : "tinoc_bound_u((uint64_t)("
                        );
                        gen_expr_top(sb, node->init);
                        sb_append_cstr(sb, "))");
                    }
                    else
                    {
                        sb_append_cstr(sb, "0ULL");
                    }
                    sb_append_cstr(
                        sb,
                        hi_s ? ", tinoc_bound_s((int64_t)("
                             : ", tinoc_bound_u((uint64_t)("
                    );
                    gen_expr_top(sb, node->rhs);
                    sb_append_cstr(sb, ")))");
                    return;
                }

                // Sub-slicing a slice (`s[lo..hi]` or `s[lo..]`)
                if (node->rhs != nullptr)
                {
                    sb_append_fmt(sb, "tinoc_slice_%s(", dst_ty->c_name);
                    if (!dst_ty->is_mut && lhs_ty->is_mut)
                    {
                        sb_append_fmt(sb, "tinoc_ro_%s(", lhs_ty->c_name);
                        gen_expr_top(sb, node->lhs);
                        sb_append_char(sb, ')');
                    }
                    else
                    {
                        gen_expr_top(sb, node->lhs);
                    }
                    sb_append_cstr(sb, ", ");
                    if (node->init != nullptr)
                    {
                        sb_append_cstr(
                            sb,
                            lo_s ? "tinoc_bound_s((int64_t)("
                                 : "tinoc_bound_u((uint64_t)("
                        );
                        gen_expr_top(sb, node->init);
                        sb_append_cstr(sb, "))");
                    }
                    else
                    {
                        sb_append_cstr(sb, "0ULL");
                    }
                    sb_append_cstr(
                        sb,
                        hi_s ? ", tinoc_bound_s((int64_t)("
                             : ", tinoc_bound_u((uint64_t)("
                    );
                    gen_expr_top(sb, node->rhs);
                    sb_append_cstr(sb, ")))");
                    return;
                }

                sb_append_fmt(sb, "tinoc_tail_%s(", dst_ty->c_name);
                if (!dst_ty->is_mut && lhs_ty->is_mut)
                {
                    sb_append_fmt(sb, "tinoc_ro_%s(", lhs_ty->c_name);
                    gen_expr_top(sb, node->lhs);
                    sb_append_char(sb, ')');
                }
                else
                {
                    gen_expr_top(sb, node->lhs);
                }
                sb_append_cstr(sb, ", ");
                if (node->init != nullptr)
                {
                    sb_append_cstr(
                        sb,
                        lo_s ? "tinoc_bound_s((int64_t)("
                             : "tinoc_bound_u((uint64_t)("
                    );
                    gen_expr_top(sb, node->init);
                    sb_append_cstr(sb, "))");
                }
                else
                {
                    sb_append_cstr(sb, "0ULL");
                }
                sb_append_char(sb, ')');
                return;
            }
        case ND_IDENT:
            {
                if (in_const)
                {
                    Str key = node->c_name.len > 0 ? node->c_name : node->name;
                    const ConstBinding *cb = const_map_lookup(key);
                    if (cb != nullptr && cb->init != nullptr)
                    {
                        if (cb->has_int_val)
                        {
                            sb_append_cstr(sb, "((");
                            gen_c_type(sb, cb->ty);
                            sb_append_cstr(sb, ")");
                            if (cb->is_unsigned)
                            {
                                sb_append_fmt(
                                    sb,
                                    "%lluULL)",
                                    (unsigned long long)(u64)cb->int_val
                                );
                            }
                            else if (cb->int_val == INT64_MIN)
                            {
                                sb_append_cstr(
                                    sb,
                                    "(-9223372036854775807LL - 1))"
                                );
                            }
                            else
                            {
                                sb_append_fmt(
                                    sb,
                                    "%lldLL)",
                                    (long long)cb->int_val
                                );
                            }
                            return;
                        }
                        sb_append_cstr(sb, "((");
                        gen_c_type(sb, cb->ty);
                        sb_append_cstr(sb, ")(");
                        gen_expr_opt(sb, cb->init, false, true);
                        sb_append_cstr(sb, "))");
                        return;
                    }
                }
                if (node->c_name.len > 0)
                {
                    sb_append_str(sb, node->c_name);
                }
                else
                {
                    gen_local_ident(sb, node->name);
                }
                return;
            }

        case ND_POS:
            {
                if (parens)
                {
                    sb_append_char(sb, '(');
                }
                sb_append_char(sb, '+');
                gen_expr_opt(sb, node->lhs, true, in_const);
                if (parens)
                {
                    sb_append_char(sb, ')');
                }
                return;
            }
        case ND_NEG:
            {
                if (node->lhs->kind == ND_NUM)
                {
                    u64 mag = (u64)node->lhs->val;
                    if (mag == 9223372036854775808ULL)
                    {
                        sb_append_cstr(sb, "(-9223372036854775807LL - 1)");
                        return;
                    }
                    if (mag == 2147483648ULL && node->ty != nullptr &&
                        node->ty->kind == TY_I32)
                    {
                        sb_append_cstr(sb, "(-2147483647 - 1)");
                        return;
                    }
                }
                if (in_const && node->ty != nullptr && ty_is_integer(node->ty))
                {
                    i64  iv  = 0;
                    bool isu = false;
                    if (try_eval_const_int(node, &iv, &isu, 0))
                    {
                        gen_const_int_literal(sb, node->ty, iv);
                        return;
                    }
                    if (ty_is_signed(node->ty))
                    {
                        sb_append_cstr(sb, "((");
                        gen_c_type(sb, node->ty);
                        sb_append_cstr(sb, ")(0ULL - (uint64_t)(");
                        gen_expr_opt(sb, node->lhs, false, true);
                        sb_append_cstr(sb, ")))");
                        return;
                    }
                }
                if (!in_const && node->ty != nullptr && ty_is_signed(node->ty))
                {
                    sb_append_fmt(sb, "tinoc_neg_%s(", ty_name(node->ty));
                    gen_expr_opt(sb, node->lhs, false, false);
                    sb_append_char(sb, ')');
                    return;
                }
                if (parens)
                {
                    sb_append_char(sb, '(');
                }
                sb_append_char(sb, '-');
                gen_expr_opt(sb, node->lhs, true, in_const);
                if (parens)
                {
                    sb_append_char(sb, ')');
                }
                return;
            }
        case ND_NOT:
            {
                if (parens)
                {
                    sb_append_char(sb, '(');
                }
                sb_append_char(sb, '!');
                gen_expr_opt(sb, node->lhs, true, in_const);
                if (parens)
                {
                    sb_append_char(sb, ')');
                }
                return;
            }
        case ND_BITNOT:
            {
                if (parens)
                {
                    sb_append_char(sb, '(');
                }
                if (node->ty != nullptr && ty_is_integer(node->ty))
                {
                    sb_append_cstr(sb, "((");
                    gen_c_type(sb, node->ty);
                    sb_append_cstr(sb, ")(~");
                    gen_expr_opt(sb, node->lhs, true, in_const);
                    sb_append_cstr(sb, "))");
                }
                else
                {
                    sb_append_char(sb, '~');
                    gen_expr_opt(sb, node->lhs, true, in_const);
                }
                if (parens)
                {
                    sb_append_char(sb, ')');
                }
                return;
            }
        case ND_ADDR:
            {
                if (node->is_rvalue_temp)
                {
                    const HoistEntry *he = hoist_lookup(node);
                    if (he != nullptr && he->is_rtmp)
                    {
                        sb_append_fmt(sb, "(&_tnc_rtmp_%u)", he->id);
                        return;
                    }
                }
                if (parens)
                {
                    sb_append_char(sb, '(');
                }
                sb_append_char(sb, '&');
                gen_expr_opt(sb, node->lhs, true, false);
                if (parens)
                {
                    sb_append_char(sb, ')');
                }
                return;
            }
        case ND_DEREF_PTR:
        case ND_DEREF_REF:
            {
                if (parens)
                {
                    sb_append_char(sb, '(');
                }
                sb_append_char(sb, '*');
                gen_expr_opt(sb, node->lhs, true, in_const);
                if (parens)
                {
                    sb_append_char(sb, ')');
                }
                return;
            }

        case ND_EQ:
        case ND_NE:
            {
                if (node->lhs->ty != nullptr && node->lhs->ty->kind == TY_STR)
                {
                    if (node->kind == ND_NE)
                    {
                        if (parens)
                        {
                            sb_append_char(sb, '(');
                        }
                        sb_append_char(sb, '!');
                    }
                    sb_append_cstr(sb, "tinoc_str_eq(");
                    gen_expr_top(sb, node->lhs);
                    sb_append_cstr(sb, ", ");
                    gen_expr_top(sb, node->rhs);
                    sb_append_char(sb, ')');
                    if (node->kind == ND_NE && parens)
                    {
                        sb_append_char(sb, ')');
                    }
                    return;
                }
                const char *op = binary_op_str(node->kind);
                if (parens)
                {
                    sb_append_char(sb, '(');
                }
                gen_expr_opt(sb, node->lhs, true, in_const);
                sb_append_cstr(sb, op);
                gen_expr_opt(sb, node->rhs, true, in_const);
                if (parens)
                {
                    sb_append_char(sb, ')');
                }
                return;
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
        case ND_LT:
        case ND_LE:
        case ND_GT:
        case ND_GE:
        case ND_LOGAND:
        case ND_LOGOR:
            {
                if (node->kind == ND_LOGAND || node->kind == ND_LOGOR)
                {
                    const HoistEntry *he = hoist_lookup(node);
                    if (he != nullptr && he->is_sc)
                    {
                        sb_append_fmt(sb, "_tnc_sc_%u", he->id);
                        return;
                    }
                }
                if (in_const && node->ty != nullptr &&
                    ty_is_integer(node->ty) && node->lhs->ty != nullptr &&
                    ty_is_integer(node->lhs->ty) && node->rhs->ty != nullptr &&
                    ty_is_integer(node->rhs->ty))
                {
                    i64  iv  = 0;
                    bool isu = false;
                    if (try_eval_const_int(node, &iv, &isu, 0))
                    {
                        gen_const_int_literal(sb, node->ty, iv);
                        return;
                    }
                    if (ty_is_signed(node->ty) &&
                        (node->kind == ND_ADD || node->kind == ND_SUB ||
                         node->kind == ND_MUL || node->kind == ND_SHL))
                    {
                        const char *uop = binary_op_str(node->kind);
                        sb_append_cstr(sb, "((");
                        gen_c_type(sb, node->ty);
                        sb_append_cstr(sb, ")((uint64_t)(");
                        gen_expr_opt(sb, node->lhs, false, true);
                        sb_append_cstr(sb, ")");
                        sb_append_cstr(sb, uop);
                        sb_append_cstr(
                            sb,
                            node->kind == ND_SHL ? "(unsigned)(" : "(uint64_t)("
                        );
                        gen_expr_opt(sb, node->rhs, false, true);
                        sb_append_cstr(sb, ")))");
                        return;
                    }
                }
                if (!in_const && node->ty != nullptr &&
                    ty_is_integer(node->ty) && node->lhs->ty != nullptr &&
                    ty_is_integer(node->lhs->ty) && node->rhs->ty != nullptr &&
                    ty_is_integer(node->rhs->ty))
                {
                    const char *fn_prefix = nullptr;
                    bool        is_shift  = false;
                    switch (node->kind)
                    {
                        case ND_ADD:
                            fn_prefix = "tinoc_add_";
                            break;
                        case ND_SUB:
                            fn_prefix = "tinoc_sub_";
                            break;
                        case ND_MUL:
                            fn_prefix = "tinoc_mul_";
                            break;
                        case ND_DIV:
                            fn_prefix = "tinoc_div_";
                            break;
                        case ND_MOD:
                            fn_prefix = "tinoc_mod_";
                            break;
                        case ND_SHL:
                            fn_prefix = "tinoc_shl_";
                            is_shift  = true;
                            break;
                        case ND_SHR:
                            fn_prefix = "tinoc_shr_";
                            is_shift  = true;
                            break;
                        default:
                            break;
                    }
                    if (fn_prefix != nullptr)
                    {
                        sb_append_fmt(
                            sb,
                            "%s%s(",
                            fn_prefix,
                            ty_name(node->ty)
                        );
                        gen_expr_opt(sb, node->lhs, false, false);
                        sb_append_cstr(sb, is_shift ? ", (uint64_t)(" : ", ");
                        gen_expr_opt(sb, node->rhs, false, false);
                        sb_append_cstr(sb, is_shift ? "))" : ")");
                        return;
                    }
                }
                const char *op = binary_op_str(node->kind);
                if (parens)
                {
                    sb_append_char(sb, '(');
                }
                gen_expr_opt(sb, node->lhs, true, in_const);
                sb_append_cstr(sb, op);
                gen_expr_opt(sb, node->rhs, true, in_const);
                if (parens)
                {
                    sb_append_char(sb, ')');
                }
                return;
            }
        case ND_FIELD:
            {
                if (node->lhs->ty != nullptr && node->lhs->ty->kind == TY_ARRAY)
                {
                    if (str_eq_cstr(node->name, "len"))
                    {
                        if (!in_const && node->lhs->kind != ND_IDENT)
                        {
                            sb_append_cstr(sb, "((void)(");
                            gen_expr_top(sb, node->lhs);
                            sb_append_fmt(
                                sb,
                                "), %zuULL)",
                                (size_t)node->lhs->ty->array_len
                            );
                        }
                        else
                        {
                            sb_append_fmt(
                                sb,
                                "%zuULL",
                                (size_t)node->lhs->ty->array_len
                            );
                        }
                        return;
                    }
                    if (str_eq_cstr(node->name, "ptr"))
                    {
                        const HoistEntry *he = hoist_lookup(node);
                        if (he != nullptr && he->is_rtmp)
                        {
                            sb_append_fmt(sb, "_tnc_rtmp_%u.data", he->id);
                        }
                        else if (!is_array_lvalue(node->lhs))
                        {
                            sb_append_cstr(sb, "((");
                            gen_c_type(sb, node->lhs->ty);
                            sb_append_cstr(sb, "[1]){ ");
                            gen_expr_top(sb, node->lhs);
                            sb_append_cstr(sb, " })[0].data");
                        }
                        else
                        {
                            gen_expr(sb, node->lhs);
                            sb_append_cstr(sb, ".data");
                        }
                        return;
                    }
                }
                gen_expr(sb, node->lhs);
                sb_append_char(sb, '.');
                gen_ident(sb, node->name);
                return;
            }
        case ND_CALL:
            {
                if (node->callee != nullptr)
                {
                    gen_export_name(sb, node->callee);
                }
                else
                {
                    gen_expr(sb, node->lhs);
                }
                sb_append_char(sb, '(');
                bool need_va_anchor = false;
                bool va0_fn_ptr     = false;
                if (node->callee != nullptr)
                {
                    if (node->callee->is_variadic &&
                        node->callee->params == nullptr)
                    {
                        va0_fn_ptr = true;
                    }
                }
                else if (node->lhs != nullptr && node->lhs->ty != nullptr &&
                         node->lhs->ty->kind == TY_FN)
                {
                    va0_fn_ptr = node->lhs->ty->is_variadic &&
                                 node->lhs->ty->params == nullptr;
                }
                if (va0_fn_ptr)
                {
                    sb_append_cstr(
                        sb,
                        node->args != nullptr ? "TNC_VA0_ARG_COMMA "
                                              : "TNC_VA0_ARG"
                    );
                }
                else if (need_va_anchor)
                {
                    sb_append_cstr(sb, "0");
                }
                for (const Node *a = node->args; a != nullptr; a = a->next)
                {
                    if (need_va_anchor || a != node->args)
                    {
                        sb_append_cstr(sb, ", ");
                    }
                    gen_expr_top(sb, a);
                }
                sb_append_char(sb, ')');
                return;
            }
        case ND_BUILTIN:
            {
                gen_builtin_expr(sb, node, parens, in_const);
                return;
            }

        case ND_TRY:
            {
                const HoistEntry *he = hoist_lookup(node);
                if (he == nullptr)
                {
                    diag_fatal(DIAG_CODEGEN, "unhoisted try expression");
                }
                if (!he->is_void)
                {
                    sb_append_fmt(sb, "_tnc_try_%u.ok", he->id);
                }
                return;
            }

        case ND_CATCH:
            {
                const HoistEntry *he = hoist_lookup(node);
                if (he == nullptr)
                {
                    diag_fatal(DIAG_CODEGEN, "unhoisted catch expression");
                }
                if (!he->is_void)
                {
                    sb_append_fmt(sb, "_tnc_cat_%u", he->id);
                }
                return;
            }

        case ND_STR_CONCAT:
        case ND_TYPE_ARG:
        case ND_FIELD_INIT:
        case ND_VAR_DECL:
        case ND_ASSIGN:
        case ND_RETURN:
        case ND_EXPR_STMT:
        case ND_BLOCK:
        case ND_IF:
        case ND_WHEN:
        case ND_WHEN_FOR:
        case ND_PACK_SPREAD:
        case ND_WHILE:
        case ND_LOOP:
        case ND_FOR:
        case ND_FOR_RANGE:
        case ND_FOR_EACH:
        case ND_SWITCH:
        case ND_CASE:
        case ND_BREAK:
        case ND_CONTINUE:
        case ND_DEFER:
        case ND_ERRDEFER:
            {
                break;
            }
    }

    diag_fatal(
        DIAG_CODEGEN,
        "invalid expression node kind: %d",
        (int)node->kind
    );
}

static void
gen_expr_raw(StrBuilder *sb, const Node *node, bool parens, bool in_const)
{
    if (++g_expr_depth > MAX_CG_DEPTH)
    {
        diag_fatal(DIAG_CODEGEN, "nesting depth limit exceeded");
    }
    gen_expr_raw_impl(sb, node, parens, in_const);
    g_expr_depth--;
}

static bool type_supports_c23_constexpr(const Type *ty)
{
    if (ty == nullptr)
    {
        return false;
    }

    switch (ty->kind)
    {
        case TY_BOOL:
        case TY_CHAR:
        case TY_I8:
        case TY_I16:
        case TY_I32:
        case TY_I64:
        case TY_ISIZE:
        case TY_U8:
        case TY_U16:
        case TY_U32:
        case TY_U64:
        case TY_USIZE:
        case TY_F32:
        case TY_F64:
        case TY_NULL:
        case TY_ENUM:
            return true;
        default:
            return false;
    }
}

static void gen_var_decl_head_ex(
    StrBuilder *sb,
    const Type *ty,
    Str         name,
    bool        is_const,
    bool        is_mut,
    bool        raw_name,
    u32         local_suffix
)
{
    gen_c_type(sb, ty);
    if ((is_const || !is_mut) && (ty == nullptr || ty->kind != TY_VA_LIST))
    {
        sb_append_cstr(sb, " const ");
    }
    else
    {
        sb_append_char(sb, ' ');
    }
    if (raw_name)
    {
        if (!str_is_c_ident(name))
        {
            diag_fatal(
                DIAG_CODEGEN,
                "invalid C identifier in '#cname' or '#export'"
            );
        }
        sb_append_str(sb, name);
    }
    else
    {
        gen_ident(sb, name);
        if (local_suffix > 0)
        {
            sb_append_fmt(sb, "_tnc_s%u", local_suffix);
        }
    }
}

static void gen_var_decl_head(
    StrBuilder *sb,
    const Type *ty,
    Str         name,
    bool        is_const,
    bool        is_mut,
    bool        raw_name
)
{
    gen_var_decl_head_ex(sb, ty, name, is_const, is_mut, raw_name, 0);
}

// === defer & errdefer scope stack + try/catch C23 hoisting ===

enum
{
    MAX_DEFER_SCOPES   = 96,
    MAX_DEFERS_PER_BLK = 128,
};

typedef struct
{
    Str name;
    u32 suffix;
} LocalBinding;

typedef struct
{
    const Node *body;
    bool        is_errdefer;
    Str         err_capture;
    usize       local_len;
} DeferItem;

typedef struct
{
    DeferItem items[MAX_DEFERS_PER_BLK];
    u32       count;
    bool      is_loop;
} DeferScope;

typedef struct
{
    const Proc *cur_proc;
    DeferScope  scopes[MAX_DEFER_SCOPES];
    u32         depth;
    bool        next_is_loop;
    bool        in_defer;
    u32         local_id;
    Vec(HoistEntry) hoists;
    Vec(LocalBinding) locals;
} DeferCtx;

static DeferCtx g_defer        = {};
static bool     g_test_mode    = false;
static bool     g_modular_mode = false;
static u32      g_stmt_depth   = 0;

static const Proc *codegen_cur_proc(void)
{
    return g_defer.cur_proc;
}

static void defer_reset(const Proc *fn)
{
    g_defer.cur_proc     = fn;
    g_defer.depth        = 0;
    g_defer.next_is_loop = false;
    g_defer.in_defer     = false;
    g_defer.local_id     = 0;
    g_defer.hoists.len   = 0;
    g_defer.locals.len   = 0;
}

static void defer_free_hoists(void)
{
    vec_free(&g_defer.hoists, nullptr);
    vec_free(&g_defer.locals, nullptr);
}

static bool defer_has_any_from(u32 min_scope, bool include_errdefer);

static bool local_name_exists(Str name)
{
    for (usize i = g_defer.locals.len; i > 0; i--)
    {
        if (str_eq(g_defer.locals.items[i - 1].name, name))
        {
            return true;
        }
    }
    return false;
}

static u32 local_next_suffix(Str name)
{
    if (local_name_exists(name) || defer_has_any_from(0, true))
    {
        return ++g_defer.local_id;
    }
    return 0;
}

static void local_push(Str name, u32 suffix)
{
    LocalBinding lb = { .name = name, .suffix = suffix };
    vec_push(&g_defer.locals, nullptr, lb);
}

static void gen_local_ident(StrBuilder *sb, Str name)
{
    for (usize i = g_defer.locals.len; i > 0; i--)
    {
        if (str_eq(g_defer.locals.items[i - 1].name, name))
        {
            u32 suf = g_defer.locals.items[i - 1].suffix;
            gen_ident(sb, name);
            if (suf > 0)
            {
                sb_append_fmt(sb, "_tnc_s%u", suf);
            }
            return;
        }
    }
    gen_ident(sb, name);
}

static void defer_push_scope(void)
{
    if (g_defer.depth >= MAX_DEFER_SCOPES)
    {
        diag_fatal(DIAG_CODEGEN, "defer scope nesting limit exceeded");
    }
    DeferScope *s        = &g_defer.scopes[g_defer.depth++];
    s->count             = 0;
    s->is_loop           = g_defer.next_is_loop;
    g_defer.next_is_loop = false;
}

static void defer_pop_scope(void)
{
    if (g_defer.depth > 0)
    {
        g_defer.depth--;
    }
}

static void defer_register(const Node *body, bool is_errdefer, Str err_capture)
{
    if (g_defer.depth == 0)
    {
        return;
    }
    DeferScope *s = &g_defer.scopes[g_defer.depth - 1];
    if (s->count >= MAX_DEFERS_PER_BLK)
    {
        diag_fatal(DIAG_CODEGEN, "too many defer statements in one block");
    }
    s->items[s->count++] = (DeferItem){
        .body        = body,
        .is_errdefer = is_errdefer,
        .err_capture = err_capture,
        .local_len   = g_defer.locals.len,
    };
}

static bool defer_has_any_from(u32 min_scope, bool include_errdefer)
{
    for (u32 i = g_defer.depth; i > min_scope; i--)
    {
        const DeferScope *sc = &g_defer.scopes[i - 1];
        for (u32 j = 0; j < sc->count; j++)
        {
            if (include_errdefer || !sc->items[j].is_errdefer)
            {
                return true;
            }
        }
    }
    return false;
}

static u32 defer_innermost_loop_scope(void)
{
    for (u32 i = g_defer.depth; i > 0; i--)
    {
        if (g_defer.scopes[i - 1].is_loop)
        {
            return i - 1;
        }
    }
    return g_defer.depth;
}

static const HoistEntry *hoist_lookup(const Node *node)
{
    for (usize i = g_defer.hoists.len; i > 0; i--)
    {
        if (g_defer.hoists.items[i - 1].node == node)
        {
            return &g_defer.hoists.items[i - 1];
        }
    }
    return nullptr;
}

static void hoist_record(const Node *node, u32 id, bool is_try, bool is_void)
{
    HoistEntry entry = {
        .node    = node,
        .id      = id,
        .is_try  = is_try,
        .is_void = is_void,
        .is_sc   = false,
    };
    vec_push(&g_defer.hoists, nullptr, entry);
}

static void hoist_record_sc(const Node *node, u32 id)
{
    HoistEntry entry = {
        .node    = node,
        .id      = id,
        .is_try  = false,
        .is_void = false,
        .is_sc   = true,
    };
    vec_push(&g_defer.hoists, nullptr, entry);
}

static void hoist_record_rtmp(const Node *node, u32 id)
{
    HoistEntry entry = {
        .node    = node,
        .id      = id,
        .is_try  = false,
        .is_void = false,
        .is_sc   = false,
        .is_rtmp = true,
    };
    vec_push(&g_defer.hoists, nullptr, entry);
}

static void hoist_record_val_tmp(const Node *node, u32 id)
{
    HoistEntry entry = {
        .node       = node,
        .id         = id,
        .is_try     = false,
        .is_void    = false,
        .is_sc      = false,
        .is_rtmp    = false,
        .is_val_tmp = true,
    };
    vec_push(&g_defer.hoists, nullptr, entry);
}

static bool expr_has_hoist_d(const Node *n, u32 depth)
{
    if (n == nullptr || depth > MAX_CG_DEPTH)
    {
        return false;
    }
    if (n->kind == ND_TRY || n->kind == ND_CATCH)
    {
        return true;
    }
    if (expr_has_hoist_d(n->lhs, depth + 1) ||
        expr_has_hoist_d(n->rhs, depth + 1) ||
        expr_has_hoist_d(n->cond, depth + 1) ||
        expr_has_hoist_d(n->init, depth + 1))
    {
        return true;
    }
    for (const Node *a = n->args; a != nullptr; a = a->next)
    {
        if (expr_has_hoist_d(a, depth + 1))
        {
            return true;
        }
    }
    return false;
}

static bool expr_may_have_side_effects_d(const Node *n, u32 depth)
{
    if (n == nullptr || depth > MAX_CG_DEPTH)
    {
        return false;
    }
    switch (n->kind)
    {
        case ND_CALL:
        case ND_TRY:
        case ND_CATCH:
        case ND_ASSIGN:
        case ND_IDENT:
        case ND_FIELD:
        case ND_INDEX:
        case ND_DEREF_PTR:
        case ND_DEREF_REF:
            return true;
        case ND_BUILTIN:
            if (n->builtin == BLT_ASSERT || n->builtin == BLT_ASSERT_EQ ||
                n->builtin == BLT_VA_ARG || n->builtin == BLT_VA_START ||
                n->builtin == BLT_VA_END || n->builtin == BLT_VA_COPY)
            {
                return true;
            }
            break;
        default:
            break;
    }
    if (expr_may_have_side_effects_d(n->lhs, depth + 1) ||
        expr_may_have_side_effects_d(n->rhs, depth + 1) ||
        expr_may_have_side_effects_d(n->cond, depth + 1) ||
        expr_may_have_side_effects_d(n->init, depth + 1))
    {
        return true;
    }
    for (const Node *a = n->args; a != nullptr; a = a->next)
    {
        if (expr_may_have_side_effects_d(a, depth + 1))
        {
            return true;
        }
    }
    return false;
}

static void gen_stmt(StrBuilder *sb, const Node *node, u32 indent, u32 *tmp_id);

static void defer_emit_range(
    StrBuilder *sb,
    u32         min_scope,
    int         err_mode,
    const char *err_cond,
    const char *err_expr_cstr,
    u32         indent,
    u32        *tmp_id
);

static void emit_defer_item(
    StrBuilder      *sb,
    const DeferItem *it,
    const char      *err_expr_cstr,
    u32              indent,
    u32             *tmp_id
)
{
    // Restore lexical local bindings visible when this defer was registered,
    // preserving the caller's tail entries so inner locals are unaffected.
    usize saved_len  = g_defer.locals.len;
    usize snap_len   = it->local_len <= saved_len ? it->local_len : saved_len;
    usize tail_count = saved_len - snap_len;
    LocalBinding *tail_copy = nullptr;
    if (tail_count > 0)
    {
        tail_copy = (LocalBinding *)malloc(tail_count * sizeof(LocalBinding));
        if (tail_copy == nullptr)
        {
            diag_fatal(DIAG_CODEGEN, "out of memory saving local bindings");
        }
        memcpy(
            tail_copy,
            g_defer.locals.items + snap_len,
            tail_count * sizeof(LocalBinding)
        );
    }
    g_defer.locals.len = snap_len;

    bool prev_in_defer   = g_defer.in_defer;
    bool prev_next_loop  = g_defer.next_is_loop;
    g_defer.in_defer     = true;
    g_defer.next_is_loop = false;
    defer_push_scope();
    u32 body_indent = indent;

    if (it->is_errdefer && it->err_capture.len > 0 &&
        !str_eq_cstr(it->err_capture, "_"))
    {
        u32 cap_suf = local_next_suffix(it->err_capture);
        sb_append_indent(sb, indent);
        sb_append_cstr(sb, "{\n");
        sb_append_indent(sb, indent + 1);
        gen_c_type(sb, g_defer.cur_proc->ret_ty->err_ty);
        sb_append_cstr(sb, " const ");
        gen_ident(sb, it->err_capture);
        if (cap_suf > 0)
        {
            sb_append_fmt(sb, "_tnc_s%u", cap_suf);
        }
        sb_append_fmt(sb, " = %s;\n", err_expr_cstr);
        local_push(it->err_capture, cap_suf);
        body_indent = indent + 1;
        gen_stmt(sb, it->body, body_indent, tmp_id);
        if (g_defer.depth > 0 && g_defer.scopes[g_defer.depth - 1].count > 0)
        {
            defer_emit_range(
                sb,
                g_defer.depth - 1,
                0,
                nullptr,
                nullptr,
                body_indent,
                tmp_id
            );
        }
        sb_append_indent(sb, indent);
        sb_append_cstr(sb, "}\n");
    }
    else
    {
        gen_stmt(sb, it->body, body_indent, tmp_id);
        if (g_defer.depth > 0 && g_defer.scopes[g_defer.depth - 1].count > 0)
        {
            defer_emit_range(
                sb,
                g_defer.depth - 1,
                0,
                nullptr,
                nullptr,
                body_indent,
                tmp_id
            );
        }
    }

    defer_pop_scope();
    g_defer.next_is_loop = prev_next_loop;
    g_defer.in_defer     = prev_in_defer;

    g_defer.locals.len = snap_len;
    if (tail_count > 0)
    {
        for (usize i = 0; i < tail_count; i++)
        {
            vec_push(&g_defer.locals, nullptr, tail_copy[i]);
        }
        free(tail_copy);
    }
}

// `err_mode`: 0 = normal exit (defer only), 1 = known error (defer + errdefer),
//             2 = dynamic E!T return (defer always, errdefer guarded by
//             `err_cond`)
static void defer_emit_range(
    StrBuilder *sb,
    u32         min_scope,
    int         err_mode,
    const char *err_cond,
    const char *err_expr_cstr,
    u32         indent,
    u32        *tmp_id
)
{
    for (u32 s = g_defer.depth; s > min_scope; s--)
    {
        const DeferScope *sc = &g_defer.scopes[s - 1];
        for (u32 i = sc->count; i > 0; i--)
        {
            const DeferItem *it = &sc->items[i - 1];
            if (!it->is_errdefer)
            {
                emit_defer_item(sb, it, nullptr, indent, tmp_id);
            }
            else if (err_mode == 1)
            {
                emit_defer_item(sb, it, err_expr_cstr, indent, tmp_id);
            }
            else if (err_mode == 2)
            {
                sb_append_indent(sb, indent);
                sb_append_fmt(sb, "if (%s)\n", err_cond);
                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "{\n");
                emit_defer_item(sb, it, err_expr_cstr, indent + 1, tmp_id);
                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "}\n");
            }
        }
    }
}

static void gen_stmt(StrBuilder *sb, const Node *node, u32 indent, u32 *tmp_id);

static bool expr_may_assert_d(const Node *node, u32 depth)
{
    if (depth > MAX_CG_DEPTH)
    {
        diag_fatal(DIAG_CODEGEN, "nesting depth limit exceeded");
    }
    if (node == nullptr)
    {
        return false;
    }
    if (node->kind == ND_CALL)
    {
        return true;
    }
    if (node->kind == ND_BUILTIN &&
        (node->builtin == BLT_ASSERT || node->builtin == BLT_ASSERT_EQ))
    {
        return true;
    }
    if (expr_may_assert_d(node->lhs, depth + 1) ||
        expr_may_assert_d(node->rhs, depth + 1) ||
        expr_may_assert_d(node->cond, depth + 1) ||
        expr_may_assert_d(node->init, depth + 1) ||
        expr_may_assert_d(node->step, depth + 1) ||
        expr_may_assert_d(node->then_branch, depth + 1) ||
        expr_may_assert_d(node->else_branch, depth + 1))
    {
        return true;
    }
    for (const Node *a = node->args; a != nullptr; a = a->next)
    {
        if (expr_may_assert_d(a, depth + 1))
        {
            return true;
        }
    }
    for (const Node *s = node->body; s != nullptr; s = s->next)
    {
        if (expr_may_assert_d(s, depth + 1))
        {
            return true;
        }
    }
    return false;
}

static bool expr_may_assert(const Node *node)
{
    return expr_may_assert_d(node, 0);
}

static void emit_test_fail_unwind(StrBuilder *sb, u32 indent, u32 *tmp_id)
{
    const Proc *fn = g_defer.cur_proc;
    if (fn == nullptr)
    {
        return;
    }
    sb_append_indent(sb, indent);
    sb_append_cstr(sb, "if (g_tnc_test_fail != NULL)\n");
    sb_append_indent(sb, indent);
    sb_append_cstr(sb, "{\n");
    if (defer_has_any_from(0, false))
    {
        defer_emit_range(sb, 0, 0, nullptr, nullptr, indent + 1, tmp_id);
    }
    sb_append_indent(sb, indent + 1);
    if (fn->ret_ty == nullptr || fn->ret_ty->kind == TY_VOID)
    {
        sb_append_cstr(sb, "return;\n");
    }
    else if (ty_is_err_union(fn->ret_ty) && fn->ret_ty->base->kind == TY_VOID)
    {
        sb_append_fmt(sb, "return (%s)0;\n", fn->ret_ty->c_name);
    }
    else
    {
        sb_append_cstr(sb, "return (");
        gen_c_type(sb, fn->ret_ty);
        sb_append_cstr(sb, "){0};\n");
    }
    sb_append_indent(sb, indent);
    sb_append_cstr(sb, "}\n");
}

static void
gen_block_body(StrBuilder *sb, const Node *block, u32 indent, u32 *tmp_id)
{
    if (++g_stmt_depth > MAX_CG_DEPTH)
    {
        diag_fatal(DIAG_CODEGEN, "nesting depth limit exceeded");
    }
    usize saved_consts = g_const_bindings.len;
    usize saved_locals = g_defer.locals.len;
    defer_push_scope();
    const Node *last = nullptr;
    for (const Node *s = block->body; s != nullptr; s = s->next)
    {
        gen_stmt(sb, s, indent, tmp_id);
        if (g_test_mode && !g_defer.in_defer && s->kind != ND_RETURN &&
            s->kind != ND_BREAK && s->kind != ND_CONTINUE &&
            s->kind != ND_DEFER && s->kind != ND_ERRDEFER && expr_may_assert(s))
        {
            emit_test_fail_unwind(sb, indent, tmp_id);
        }
        last = s;
    }

    bool terminated =
        last != nullptr && (last->kind == ND_RETURN || last->kind == ND_BREAK ||
                            last->kind == ND_CONTINUE);
    if (!terminated && g_defer.depth > 0)
    {
        defer_emit_range(
            sb,
            g_defer.depth - 1,
            0,
            nullptr,
            nullptr,
            indent,
            tmp_id
        );
    }

    defer_pop_scope();
    g_defer.locals.len   = saved_locals;
    g_const_bindings.len = saved_consts;
    g_stmt_depth--;
}

static void
gen_var_decl_inline(StrBuilder *sb, const Node *node, bool is_global)
{
    bool has_cname = node->c_name.len > 0;
    Str  bind_key  = has_cname ? node->c_name : node->name;
    bool track_loc = !is_global && !has_cname && bind_key.len > 0;
    u32  loc_suf   = track_loc ? local_next_suffix(bind_key) : 0;
    gen_var_decl_head_ex(
        sb,
        node->ty,
        bind_key,
        node->is_const,
        node->is_mut,
        has_cname,
        loc_suf
    );

    sb_append_cstr(sb, " = ");
    if (node->ty != nullptr && node->ty->kind == TY_VA_LIST &&
        (node->init == nullptr ||
         (node->init->kind == ND_STRUCT_LIT && node->init->args == nullptr)))
    {
        sb_append_cstr(sb, "{0}");
        if (track_loc)
        {
            local_push(bind_key, loc_suf);
        }
        return;
    }
    if (node->init != nullptr)
    {
        if (node->ty != nullptr && node->ty->kind == TY_STR &&
            node->init->kind == ND_STR)
        {
            sb_append_cstr(sb, "{ .ptr = (const uint8_t *)");
            sb_append_escaped_cstr(sb, node->init->str);
            sb_append_fmt(sb, ", .len = %zu }", (size_t)node->init->str.len);
        }
        else
        {
            bool use_const =
                is_global ||
                (node->is_const && type_supports_c23_constexpr(node->ty));
            gen_expr_opt(sb, node->init, false, use_const);
        }
        if (node->is_const && type_supports_c23_constexpr(node->ty))
        {
            const_map_push(bind_key, node->ty, node->init);
        }
    }
    else
    {
        sb_append_cstr(sb, "{0}");
    }
    if (track_loc)
    {
        local_push(bind_key, loc_suf);
    }
}

static void gen_var_decl(StrBuilder *sb, const Node *node, u32 indent)
{
    if (indent == 0 && node->is_header_extern)
    {
        return;
    }
    sb_append_indent(sb, indent);
    if (indent == 0 && node->is_extern)
    {
        sb_append_cstr(sb, "extern ");
        bool has_cname = node->c_name.len > 0;
        gen_var_decl_head(
            sb,
            node->ty,
            has_cname ? node->c_name : node->name,
            false,
            node->is_mut,
            true
        );
        sb_append_cstr(sb, ";\n");
        return;
    }
    if (indent == 0 && find_tag(node->tags, TAG_EXPORT) == nullptr &&
        find_tag(node->tags, TAG_CNAME) == nullptr)
    {
        sb_append_cstr(sb, "static ");
    }
    gen_var_decl_inline(sb, node, indent == 0);
    sb_append_cstr(sb, ";\n");
}

static void gen_assign_inline(StrBuilder *sb, const Node *node)
{
    if (node->lhs != nullptr && node->rhs != nullptr &&
        node->lhs->ty != nullptr && ty_is_integer(node->lhs->ty) &&
        node->rhs->ty != nullptr && ty_is_integer(node->rhs->ty))
    {
        const char *fn_prefix = nullptr;
        bool        is_shift  = false;
        switch (node->assign_op)
        {
            case ASSIGN_ADD:
                fn_prefix = "tinoc_add_assign_";
                break;
            case ASSIGN_SUB:
                fn_prefix = "tinoc_sub_assign_";
                break;
            case ASSIGN_MUL:
                fn_prefix = "tinoc_mul_assign_";
                break;
            case ASSIGN_DIV:
                fn_prefix = "tinoc_div_assign_";
                break;
            case ASSIGN_MOD:
                fn_prefix = "tinoc_mod_assign_";
                break;
            case ASSIGN_SHL:
                fn_prefix = "tinoc_shl_assign_";
                is_shift  = true;
                break;
            case ASSIGN_SHR:
                fn_prefix = "tinoc_shr_assign_";
                is_shift  = true;
                break;
            default:
                break;
        }
        if (fn_prefix != nullptr)
        {
            sb_append_fmt(sb, "%s%s(&(", fn_prefix, ty_name(node->lhs->ty));
            gen_expr_top(sb, node->lhs);
            sb_append_cstr(sb, is_shift ? "), (uint64_t)(" : "), ");
            gen_expr_top(sb, node->rhs);
            sb_append_cstr(sb, is_shift ? "))" : ")");
            return;
        }
    }
    gen_expr_top(sb, node->lhs);
    sb_append_cstr(sb, assign_op_str(node->assign_op));
    gen_expr_top(sb, node->rhs);
}

// Emits an inline `for` header clause (ND_VAR_DECL, ND_ASSIGN, or
// ND_EXPR_STMT).
static void gen_for_clause(StrBuilder *sb, const Node *node)
{
    if (node == nullptr)
    {
        return;
    }

    switch (node->kind)
    {
        case ND_VAR_DECL:
            gen_var_decl_inline(sb, node, false);
            break;
        case ND_ASSIGN:
            gen_assign_inline(sb, node);
            break;
        case ND_EXPR_STMT:
            gen_expr_top(sb, node->lhs);
            break;
        default:
            diag_fatal(
                DIAG_CODEGEN,
                "invalid for-clause node kind: %d",
                (int)node->kind
            );
    }
}

static void gen_break_label(StrBuilder *sb, u32 label_id, u32 indent)
{
    if (label_id != 0)
    {
        sb_append_indent(sb, indent);
        sb_append_fmt(sb, "tinoc_brk_%u:;\n", label_id);
    }
}

static void
gen_return_value(StrBuilder *sb, const Type *ret_ty, const Node *expr)
{
    if (ty_is_err_union(ret_ty))
    {
        if (expr != nullptr && ty_eq(expr->ty, ret_ty))
        {
            gen_expr_top(sb, expr);
            return;
        }

        if (ret_ty->base->kind == TY_VOID)
        {
            if (expr == nullptr)
            {
                sb_append_fmt(sb, "(%s)0", ret_ty->c_name);
            }
            else
            {
                gen_expr_top(sb, expr);
            }
            return;
        }
        bool is_err = ty_eq(expr->ty, ret_ty->err_ty);
        sb_append_fmt(
            sb,
            "(%s){ .is_err = %s, .%s = ",
            ret_ty->c_name,
            is_err ? "true" : "false",
            is_err ? "err" : "ok"
        );
        gen_expr_top(sb, expr);
        sb_append_cstr(sb, " }");
        return;
    }

    gen_expr_top(sb, expr);
}

static bool expr_has_try_or_catch_d(const Node *node, u32 depth)
{
    if (depth > MAX_CG_DEPTH)
    {
        diag_fatal(DIAG_CODEGEN, "nesting depth limit exceeded");
    }
    if (node == nullptr)
    {
        return false;
    }
    if (node->kind == ND_TRY || node->kind == ND_CATCH ||
        (node->kind == ND_ADDR && node->is_rvalue_temp) ||
        (node->kind == ND_SLICE && node->lhs != nullptr &&
         node->lhs->ty != nullptr && node->lhs->ty->kind == TY_ARRAY &&
         !is_array_lvalue(node->lhs)) ||
        (node->kind == ND_FIELD && node->lhs != nullptr &&
         node->lhs->ty != nullptr && node->lhs->ty->kind == TY_ARRAY &&
         str_eq_cstr(node->name, "ptr") && !is_array_lvalue(node->lhs)))
    {
        return true;
    }
    if (expr_has_try_or_catch_d(node->lhs, depth + 1) ||
        expr_has_try_or_catch_d(node->rhs, depth + 1) ||
        expr_has_try_or_catch_d(node->cond, depth + 1) ||
        expr_has_try_or_catch_d(node->init, depth + 1))
    {
        return true;
    }

    for (const Node *a = node->args; a != nullptr; a = a->next)
    {
        if (expr_has_try_or_catch_d(a, depth + 1))
        {
            return true;
        }
    }
    return false;
}

static bool expr_has_try_or_catch(const Node *node)
{
    return expr_has_try_or_catch_d(node, 0);
}

static void gen_hoist_expr_d(
    StrBuilder *sb,
    const Node *node,
    u32         indent,
    u32        *tmp_id,
    u32         depth
)
{
    if (depth > MAX_CG_DEPTH)
    {
        diag_fatal(DIAG_CODEGEN, "nesting depth limit exceeded");
    }
    if (node == nullptr || !expr_has_try_or_catch(node))
    {
        return;
    }

    if (node->kind == ND_TRY)
    {
        gen_hoist_expr_d(sb, node->lhs, indent, tmp_id, depth + 1);
        if (g_test_mode && !g_defer.in_defer && expr_may_assert(node->lhs))
        {
            emit_test_fail_unwind(sb, indent, tmp_id);
        }

        const Type *eu_ty   = node->lhs->ty;
        const Type *ret_ty  = g_defer.cur_proc->ret_ty;
        bool        in_void = eu_ty->base->kind == TY_VOID;
        bool        rt_void = ret_ty->base->kind == TY_VOID;
        u32         id      = ++(*tmp_id);

        sb_append_indent(sb, indent);
        gen_c_type(sb, eu_ty);
        sb_append_fmt(sb, " _tnc_try_%u = ", id);
        gen_expr_top(sb, node->lhs);
        sb_append_cstr(sb, ";\n");
        if (g_test_mode && !g_defer.in_defer && expr_may_assert(node->lhs))
        {
            emit_test_fail_unwind(sb, indent, tmp_id);
        }

        char err_expr[64] = {};
        if (in_void)
        {
            (void)snprintf(err_expr, sizeof(err_expr), "_tnc_try_%u", id);
            sb_append_indent(sb, indent);
            sb_append_fmt(sb, "if (_tnc_try_%u != 0)\n", id);
        }
        else
        {
            (void)snprintf(err_expr, sizeof(err_expr), "_tnc_try_%u.err", id);
            sb_append_indent(sb, indent);
            sb_append_fmt(sb, "if (_tnc_try_%u.is_err)\n", id);
        }

        sb_append_indent(sb, indent);
        sb_append_cstr(sb, "{\n");
        defer_emit_range(sb, 0, 1, nullptr, err_expr, indent + 1, tmp_id);
        sb_append_indent(sb, indent + 1);
        if (rt_void)
        {
            sb_append_fmt(sb, "return (%s)%s;\n", ret_ty->c_name, err_expr);
        }
        else
        {
            sb_append_fmt(
                sb,
                "return (%s){ .is_err = true, .err = %s };\n",
                ret_ty->c_name,
                err_expr
            );
        }
        sb_append_indent(sb, indent);
        sb_append_cstr(sb, "}\n");

        hoist_record(node, id, true, in_void);
        return;
    }

    if (node->kind == ND_CATCH)
    {
        gen_hoist_expr_d(sb, node->lhs, indent, tmp_id, depth + 1);
        if (g_test_mode && !g_defer.in_defer && expr_may_assert(node->lhs))
        {
            emit_test_fail_unwind(sb, indent, tmp_id);
        }

        const Type *eu_ty   = node->lhs->ty;
        bool        in_void = eu_ty->base->kind == TY_VOID;
        u32         id      = ++(*tmp_id);

        sb_append_indent(sb, indent);
        gen_c_type(sb, eu_ty);
        sb_append_fmt(sb, " _tnc_res_%u = ", id);
        gen_expr_top(sb, node->lhs);
        sb_append_cstr(sb, ";\n");
        if (g_test_mode && !g_defer.in_defer && expr_may_assert(node->lhs))
        {
            emit_test_fail_unwind(sb, indent, tmp_id);
        }

        if (!in_void)
        {
            sb_append_indent(sb, indent);
            gen_c_type(sb, eu_ty->base);
            sb_append_fmt(sb, " _tnc_cat_%u;\n", id);
        }

        sb_append_indent(sb, indent);
        if (in_void)
        {
            sb_append_fmt(sb, "if (_tnc_res_%u != 0)\n", id);
        }
        else
        {
            sb_append_fmt(sb, "if (_tnc_res_%u.is_err)\n", id);
        }
        sb_append_indent(sb, indent);
        sb_append_cstr(sb, "{\n");

        usize saved_catch_locals = g_defer.locals.len;
        if (node->name.len > 0 && !str_eq_cstr(node->name, "_"))
        {
            u32 cap_suf = local_next_suffix(node->name);
            sb_append_indent(sb, indent + 1);
            gen_c_type(sb, eu_ty->err_ty);
            sb_append_cstr(sb, " const ");
            gen_ident(sb, node->name);
            if (cap_suf > 0)
            {
                sb_append_fmt(sb, "_tnc_s%u", cap_suf);
            }
            sb_append_fmt(
                sb,
                in_void ? " = _tnc_res_%u;\n" : " = _tnc_res_%u.err;\n",
                id
            );
            local_push(node->name, cap_suf);
        }

        if (node->rhs->kind == ND_BLOCK)
        {
            gen_block_body(sb, node->rhs, indent + 1, tmp_id);
        }
        else if (in_void)
        {
            gen_hoist_expr_d(sb, node->rhs, indent + 1, tmp_id, depth + 1);
            if (g_test_mode && !g_defer.in_defer && expr_may_assert(node->rhs))
            {
                emit_test_fail_unwind(sb, indent + 1, tmp_id);
            }
            sb_append_indent(sb, indent + 1);
            gen_expr_top(sb, node->rhs);
            sb_append_cstr(sb, ";\n");
        }
        else
        {
            gen_hoist_expr_d(sb, node->rhs, indent + 1, tmp_id, depth + 1);
            if (g_test_mode && !g_defer.in_defer && expr_may_assert(node->rhs))
            {
                emit_test_fail_unwind(sb, indent + 1, tmp_id);
            }
            sb_append_indent(sb, indent + 1);
            sb_append_fmt(sb, "_tnc_cat_%u = ", id);
            gen_expr_top(sb, node->rhs);
            sb_append_cstr(sb, ";\n");
        }

        g_defer.locals.len = saved_catch_locals;
        sb_append_indent(sb, indent);
        sb_append_cstr(sb, "}\n");

        if (!in_void)
        {
            sb_append_indent(sb, indent);
            sb_append_cstr(sb, "else\n");
            sb_append_indent(sb, indent);
            sb_append_cstr(sb, "{\n");
            sb_append_indent(sb, indent + 1);
            sb_append_fmt(sb, "_tnc_cat_%u = _tnc_res_%u.ok;\n", id, id);
            sb_append_indent(sb, indent);
            sb_append_cstr(sb, "}\n");
        }

        hoist_record(node, id, false, in_void);
        return;
    }

    if ((node->kind == ND_LOGAND || node->kind == ND_LOGOR) &&
        expr_has_try_or_catch(node->rhs))
    {
        gen_hoist_expr_d(sb, node->lhs, indent, tmp_id, depth + 1);
        u32 id = ++(*tmp_id);

        sb_append_indent(sb, indent);
        sb_append_fmt(sb, "bool _tnc_sc_%u = ", id);
        gen_expr_top(sb, node->lhs);
        sb_append_cstr(sb, ";\n");

        sb_append_indent(sb, indent);
        if (node->kind == ND_LOGAND)
        {
            sb_append_fmt(sb, "if (_tnc_sc_%u)\n", id);
        }
        else
        {
            sb_append_fmt(sb, "if (!_tnc_sc_%u)\n", id);
        }
        sb_append_indent(sb, indent);
        sb_append_cstr(sb, "{\n");
        gen_hoist_expr_d(sb, node->rhs, indent + 1, tmp_id, depth + 1);
        sb_append_indent(sb, indent + 1);
        sb_append_fmt(sb, "_tnc_sc_%u = ", id);
        gen_expr_top(sb, node->rhs);
        sb_append_cstr(sb, ";\n");
        sb_append_indent(sb, indent);
        sb_append_cstr(sb, "}\n");

        hoist_record_sc(node, id);
        return;
    }

    if (node->kind == ND_ADDR && node->is_rvalue_temp)
    {
        gen_hoist_expr_d(sb, node->lhs, indent, tmp_id, depth + 1);
        u32 id = ++(*tmp_id);
        sb_append_indent(sb, indent);
        gen_c_type(sb, node->lhs->ty);
        sb_append_fmt(sb, " const _tnc_rtmp_%u = ", id);
        gen_expr_top(sb, node->lhs);
        sb_append_cstr(sb, ";\n");
        hoist_record_rtmp(node, id);
        return;
    }

    if (node->kind == ND_SLICE)
    {
        gen_hoist_expr_d(sb, node->lhs, indent, tmp_id, depth + 1);
        if (node->lhs != nullptr && node->lhs->ty != nullptr &&
            node->lhs->ty->kind == TY_ARRAY && !is_array_lvalue(node->lhs))
        {
            u32 id = ++(*tmp_id);
            sb_append_indent(sb, indent);
            gen_c_type(sb, node->lhs->ty);
            sb_append_fmt(
                sb,
                (node->ty != nullptr && node->ty->is_mut)
                    ? " _tnc_rtmp_%u = "
                    : " const _tnc_rtmp_%u = ",
                id
            );
            gen_expr_top(sb, node->lhs);
            sb_append_cstr(sb, ";\n");
            hoist_record_rtmp(node, id);
        }
        gen_hoist_expr_d(sb, node->init, indent, tmp_id, depth + 1);
        gen_hoist_expr_d(sb, node->rhs, indent, tmp_id, depth + 1);
        return;
    }

    if (node->kind == ND_FIELD && node->lhs != nullptr &&
        node->lhs->ty != nullptr && node->lhs->ty->kind == TY_ARRAY &&
        str_eq_cstr(node->name, "ptr") && !is_array_lvalue(node->lhs))
    {
        gen_hoist_expr_d(sb, node->lhs, indent, tmp_id, depth + 1);
        u32 id = ++(*tmp_id);
        sb_append_indent(sb, indent);
        gen_c_type(sb, node->lhs->ty);
        sb_append_fmt(
            sb,
            (node->ty != nullptr && node->ty->is_mut)
                ? " _tnc_rtmp_%u = "
                : " const _tnc_rtmp_%u = ",
            id
        );
        gen_expr_top(sb, node->lhs);
        sb_append_cstr(sb, ";\n");
        hoist_record_rtmp(node, id);
        return;
    }

    if (node->lhs != nullptr && node->rhs != nullptr &&
        node->kind != ND_ASSIGN && node->kind != ND_LOGAND &&
        node->kind != ND_LOGOR && expr_has_hoist_d(node->rhs, 0) &&
        node->lhs->ty != nullptr && node->lhs->ty->kind != TY_VOID &&
        node->lhs->ty->kind != TY_ARRAY &&
        expr_may_have_side_effects_d(node->lhs, 0))
    {
        gen_hoist_expr_d(sb, node->lhs, indent, tmp_id, depth + 1);
        u32 id = ++(*tmp_id);
        sb_append_indent(sb, indent);
        gen_c_type(sb, node->lhs->ty);
        sb_append_fmt(sb, " const _tnc_ev_%u = ", id);
        gen_expr_top(sb, node->lhs);
        sb_append_cstr(sb, ";\n");
        hoist_record_val_tmp(node->lhs, id);
        gen_hoist_expr_d(sb, node->rhs, indent, tmp_id, depth + 1);
    }
    else
    {
        gen_hoist_expr_d(sb, node->lhs, indent, tmp_id, depth + 1);
        gen_hoist_expr_d(sb, node->rhs, indent, tmp_id, depth + 1);
    }
    gen_hoist_expr_d(sb, node->cond, indent, tmp_id, depth + 1);
    gen_hoist_expr_d(sb, node->init, indent, tmp_id, depth + 1);
    for (const Node *a = node->args; a != nullptr; a = a->next)
    {
        bool later_hoist = false;
        for (const Node *b = a->next; b != nullptr; b = b->next)
        {
            if (expr_has_hoist_d(b, 0))
            {
                later_hoist = true;
                break;
            }
        }
        gen_hoist_expr_d(sb, a, indent, tmp_id, depth + 1);
        if (later_hoist && a->ty != nullptr && a->ty->kind != TY_VOID &&
            a->ty->kind != TY_ARRAY && expr_may_have_side_effects_d(a, 0))
        {
            u32 id = ++(*tmp_id);
            sb_append_indent(sb, indent);
            gen_c_type(sb, a->ty);
            sb_append_fmt(sb, " const _tnc_ev_%u = ", id);
            gen_expr_top(sb, a);
            sb_append_cstr(sb, ";\n");
            hoist_record_val_tmp(a, id);
        }
    }
}

static void
gen_hoist_expr(StrBuilder *sb, const Node *node, u32 indent, u32 *tmp_id)
{
    gen_hoist_expr_d(sb, node, indent, tmp_id, 0);
}

static void
gen_stmt_impl(StrBuilder *sb, const Node *node, u32 indent, u32 *tmp_id)
{
    switch (node->kind)
    {
        case ND_VAR_DECL:
            {
                gen_hoist_expr(sb, node->init, indent, tmp_id);
                gen_var_decl(sb, node, indent);
                return;
            }
        case ND_ASSIGN:
            {
                const char *fn_prefix = nullptr;
                bool        is_shift  = false;
                if (node->lhs->ty != nullptr && ty_is_integer(node->lhs->ty))
                {
                    switch (node->assign_op)
                    {
                        case ASSIGN_ADD:
                            fn_prefix = "tinoc_add_assign_";
                            break;
                        case ASSIGN_SUB:
                            fn_prefix = "tinoc_sub_assign_";
                            break;
                        case ASSIGN_MUL:
                            fn_prefix = "tinoc_mul_assign_";
                            break;
                        case ASSIGN_DIV:
                            fn_prefix = "tinoc_div_assign_";
                            break;
                        case ASSIGN_MOD:
                            fn_prefix = "tinoc_mod_assign_";
                            break;
                        case ASSIGN_SHL:
                            fn_prefix = "tinoc_shl_assign_";
                            is_shift  = true;
                            break;
                        case ASSIGN_SHR:
                            fn_prefix = "tinoc_shr_assign_";
                            is_shift  = true;
                            break;
                        default:
                            break;
                    }
                }
                if (fn_prefix != nullptr)
                {
                    gen_hoist_expr(sb, node->lhs, indent, tmp_id);
                    u32 id = ++(*tmp_id);
                    sb_append_indent(sb, indent);
                    gen_c_type(sb, node->lhs->ty);
                    sb_append_fmt(sb, " * const _tnc_lhs_%u = &(", id);
                    gen_expr_top(sb, node->lhs);
                    sb_append_cstr(sb, ");\n");
                    gen_hoist_expr(sb, node->rhs, indent, tmp_id);
                    sb_append_indent(sb, indent);
                    sb_append_fmt(
                        sb,
                        "%s%s(_tnc_lhs_%u, %s",
                        fn_prefix,
                        ty_name(node->lhs->ty),
                        id,
                        is_shift ? "(uint64_t)(" : ""
                    );
                    gen_expr_top(sb, node->rhs);
                    sb_append_cstr(sb, is_shift ? "));\n" : ");\n");
                    return;
                }
                gen_hoist_expr(sb, node->lhs, indent, tmp_id);
                gen_hoist_expr(sb, node->rhs, indent, tmp_id);
                sb_append_indent(sb, indent);
                gen_assign_inline(sb, node);
                sb_append_cstr(sb, ";\n");
                return;
            }
        case ND_RETURN:
            {
                const Type *ret_ty = g_defer.cur_proc->ret_ty;
                gen_hoist_expr(sb, node->lhs, indent, tmp_id);

                bool is_eu     = ty_is_err_union(ret_ty);
                bool known_err = is_eu && node->lhs != nullptr &&
                                 ty_eq(node->lhs->ty, ret_ty->err_ty);
                bool dynamic_eu = is_eu && node->lhs != nullptr &&
                                  ty_eq(node->lhs->ty, ret_ty);
                bool need_errdef = known_err || dynamic_eu;

                if (!g_defer.in_defer && defer_has_any_from(0, need_errdef))
                {
                    if (node->lhs != nullptr)
                    {
                        u32 id = ++(*tmp_id);
                        sb_append_indent(sb, indent);
                        gen_c_type(sb, ret_ty);
                        sb_append_fmt(sb, " _tnc_ret_%u = ", id);
                        gen_return_value(sb, ret_ty, node->lhs);
                        sb_append_cstr(sb, ";\n");

                        char err_cond[64] = {};
                        char err_expr[64] = {};
                        int  err_mode = known_err ? 1 : (dynamic_eu ? 2 : 0);
                        if (is_eu)
                        {
                            if (ret_ty->base->kind == TY_VOID)
                            {
                                (void)snprintf(
                                    err_cond,
                                    sizeof(err_cond),
                                    "_tnc_ret_%u != 0",
                                    id
                                );
                                (void)snprintf(
                                    err_expr,
                                    sizeof(err_expr),
                                    "_tnc_ret_%u",
                                    id
                                );
                            }
                            else
                            {
                                (void)snprintf(
                                    err_cond,
                                    sizeof(err_cond),
                                    "_tnc_ret_%u.is_err",
                                    id
                                );
                                (void)snprintf(
                                    err_expr,
                                    sizeof(err_expr),
                                    "_tnc_ret_%u.err",
                                    id
                                );
                            }
                        }
                        defer_emit_range(
                            sb,
                            0,
                            err_mode,
                            err_cond,
                            err_expr,
                            indent,
                            tmp_id
                        );
                        sb_append_indent(sb, indent);
                        sb_append_fmt(sb, "return _tnc_ret_%u;\n", id);
                    }
                    else
                    {
                        defer_emit_range(
                            sb,
                            0,
                            0,
                            nullptr,
                            nullptr,
                            indent,
                            tmp_id
                        );
                        sb_append_indent(sb, indent);
                        if (is_eu)
                        {
                            sb_append_fmt(
                                sb,
                                "return (%s)0;\n",
                                ret_ty->c_name
                            );
                        }
                        else
                        {
                            sb_append_cstr(sb, "return;\n");
                        }
                    }
                    return;
                }

                sb_append_indent(sb, indent);
                if (node->lhs != nullptr)
                {
                    sb_append_cstr(sb, "return ");
                    gen_return_value(sb, ret_ty, node->lhs);
                    sb_append_cstr(sb, ";\n");
                }
                else if (is_eu)
                {
                    sb_append_fmt(sb, "return (%s)0;\n", ret_ty->c_name);
                }
                else
                {
                    sb_append_cstr(sb, "return;\n");
                }
                return;
            }
        case ND_EXPR_STMT:
            {
                if (node->lhs != nullptr)
                {
                    gen_hoist_expr(sb, node->lhs, indent, tmp_id);
                    if (node->lhs->kind == ND_TRY ||
                        node->lhs->kind == ND_CATCH)
                    {
                        return;
                    }
                    sb_append_indent(sb, indent);
                    gen_expr_top(sb, node->lhs);
                    sb_append_cstr(sb, ";\n");
                }
                return;
            }
        case ND_BLOCK:
            {
                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "{\n");
                gen_block_body(sb, node, indent + 1, tmp_id);
                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "}\n");
                return;
            }
        case ND_IF:
            {
                gen_hoist_expr(sb, node->cond, indent, tmp_id);
                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "if (");
                gen_expr_top(sb, node->cond);
                sb_append_cstr(sb, ")\n");
                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "{\n");
                gen_block_body(sb, node->then_branch, indent + 1, tmp_id);
                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "}\n");

                const Node *cur_else = node->else_branch;
                while (cur_else != nullptr)
                {
                    if (cur_else->kind == ND_IF &&
                        expr_has_try_or_catch(cur_else->cond))
                    {
                        sb_append_indent(sb, indent);
                        sb_append_cstr(sb, "else\n");
                        sb_append_indent(sb, indent);
                        sb_append_cstr(sb, "{\n");
                        gen_stmt(sb, cur_else, indent + 1, tmp_id);
                        sb_append_indent(sb, indent);
                        sb_append_cstr(sb, "}\n");
                        break;
                    }
                    if (cur_else->kind == ND_IF)
                    {
                        sb_append_indent(sb, indent);
                        sb_append_cstr(sb, "else if (");
                        gen_expr_top(sb, cur_else->cond);
                        sb_append_cstr(sb, ")\n");
                        sb_append_indent(sb, indent);
                        sb_append_cstr(sb, "{\n");
                        gen_block_body(
                            sb,
                            cur_else->then_branch,
                            indent + 1,
                            tmp_id
                        );
                        sb_append_indent(sb, indent);
                        sb_append_cstr(sb, "}\n");
                        cur_else = cur_else->else_branch;
                    }
                    else
                    {
                        sb_append_indent(sb, indent);
                        sb_append_cstr(sb, "else\n");
                        sb_append_indent(sb, indent);
                        sb_append_cstr(sb, "{\n");
                        gen_block_body(sb, cur_else, indent + 1, tmp_id);
                        sb_append_indent(sb, indent);
                        sb_append_cstr(sb, "}\n");
                        break;
                    }
                }
                return;
            }
        case ND_WHEN:
            {
                if (node->then_branch != nullptr)
                {
                    gen_stmt(sb, node->then_branch, indent, tmp_id);
                }
                return;
            }
        case ND_WHILE:
            {
                if (expr_has_try_or_catch(node->cond))
                {
                    sb_append_indent(sb, indent);
                    sb_append_cstr(sb, "for (;;)\n");
                    sb_append_indent(sb, indent);
                    sb_append_cstr(sb, "{\n");
                    gen_hoist_expr(sb, node->cond, indent + 1, tmp_id);
                    sb_append_indent(sb, indent + 1);
                    sb_append_cstr(sb, "if (!(");
                    gen_expr_top(sb, node->cond);
                    sb_append_cstr(sb, ")) break;\n");
                    g_defer.next_is_loop = true;
                    gen_block_body(sb, node->body, indent + 1, tmp_id);
                    sb_append_indent(sb, indent);
                    sb_append_cstr(sb, "}\n");
                    gen_break_label(sb, node->break_label_id, indent);
                    return;
                }
                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "while (");
                gen_expr_top(sb, node->cond);
                sb_append_cstr(sb, ")\n");
                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "{\n");
                g_defer.next_is_loop = true;
                gen_block_body(sb, node->body, indent + 1, tmp_id);
                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "}\n");
                gen_break_label(sb, node->break_label_id, indent);
                return;
            }

        case ND_LOOP:
            {
                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "for (;;)\n");
                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "{\n");
                g_defer.next_is_loop = true;
                gen_block_body(sb, node->body, indent + 1, tmp_id);
                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "}\n");
                gen_break_label(sb, node->break_label_id, indent);
                return;
            }
        case ND_FOR:
            {
                if (expr_has_try_or_catch(node->init) ||
                    expr_has_try_or_catch(node->cond) ||
                    expr_has_try_or_catch(node->step))
                {
                    usize saved_consts = g_const_bindings.len;
                    usize saved_locals = g_defer.locals.len;
                    sb_append_indent(sb, indent);
                    sb_append_cstr(sb, "{\n");
                    if (node->init != nullptr)
                    {
                        gen_stmt(sb, node->init, indent + 1, tmp_id);
                    }
                    u32 first_id = 0;
                    if (node->step != nullptr)
                    {
                        first_id = ++(*tmp_id);
                        sb_append_indent(sb, indent + 1);
                        sb_append_fmt(
                            sb,
                            "bool _tnc_first_%u = true;\n",
                            first_id
                        );
                    }
                    sb_append_indent(sb, indent + 1);
                    sb_append_cstr(sb, "for (;;)\n");
                    sb_append_indent(sb, indent + 1);
                    sb_append_cstr(sb, "{\n");
                    if (node->step != nullptr)
                    {
                        sb_append_indent(sb, indent + 2);
                        sb_append_fmt(sb, "if (!_tnc_first_%u)\n", first_id);
                        sb_append_indent(sb, indent + 2);
                        sb_append_cstr(sb, "{\n");
                        gen_stmt(sb, node->step, indent + 3, tmp_id);
                        sb_append_indent(sb, indent + 2);
                        sb_append_cstr(sb, "}\n");
                        sb_append_indent(sb, indent + 2);
                        sb_append_fmt(sb, "_tnc_first_%u = false;\n", first_id);
                    }
                    if (node->cond != nullptr)
                    {
                        gen_hoist_expr(sb, node->cond, indent + 2, tmp_id);
                        sb_append_indent(sb, indent + 2);
                        sb_append_cstr(sb, "if (!(");
                        gen_expr_top(sb, node->cond);
                        sb_append_cstr(sb, ")) break;\n");
                    }
                    g_defer.next_is_loop = true;
                    gen_block_body(sb, node->body, indent + 2, tmp_id);
                    sb_append_indent(sb, indent + 1);
                    sb_append_cstr(sb, "}\n");
                    sb_append_indent(sb, indent);
                    sb_append_cstr(sb, "}\n");
                    g_defer.locals.len   = saved_locals;
                    g_const_bindings.len = saved_consts;
                    gen_break_label(sb, node->break_label_id, indent);
                    return;
                }
                usize saved_consts = g_const_bindings.len;
                usize saved_locals = g_defer.locals.len;
                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "for (");
                gen_for_clause(sb, node->init);
                sb_append_cstr(sb, ";");
                if (node->cond != nullptr)
                {
                    sb_append_char(sb, ' ');
                    gen_expr_top(sb, node->cond);
                }
                sb_append_cstr(sb, ";");
                if (node->step != nullptr)
                {
                    sb_append_char(sb, ' ');
                    gen_for_clause(sb, node->step);
                }
                sb_append_cstr(sb, ")\n");
                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "{\n");
                g_defer.next_is_loop = true;
                gen_block_body(sb, node->body, indent + 1, tmp_id);
                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "}\n");
                g_defer.locals.len   = saved_locals;
                g_const_bindings.len = saved_consts;
                gen_break_label(sb, node->break_label_id, indent);
                return;
            }
        case ND_FOR_RANGE:
            {
                u32  id   = ++(*tmp_id);
                Str  c_ty = map_c_type_from_ty(node->ty);
                bool bind = !str_eq_cstr(node->name, "_");

                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "{\n");

                gen_hoist_expr(sb, node->lhs, indent + 1, tmp_id);
                gen_hoist_expr(sb, node->rhs, indent + 1, tmp_id);

                sb_append_indent(sb, indent + 1);
                sb_append_fmt(
                    sb,
                    "const " STR_FMT " _tnc_lo_%u = ",
                    STR_ARG(c_ty),
                    id
                );
                gen_expr_top(sb, node->lhs);
                sb_append_cstr(sb, ";\n");

                sb_append_indent(sb, indent + 1);
                sb_append_fmt(
                    sb,
                    "const " STR_FMT " _tnc_hi_%u = ",
                    STR_ARG(c_ty),
                    id
                );
                gen_expr_top(sb, node->rhs);
                sb_append_cstr(sb, ";\n");

                if (node->is_inclusive)
                {
                    // Safe at type max (e.g. u8 0..=255, i32 INT32_MAX) and
                    // across `continue;` without wraparound or signed overflow.
                    sb_append_indent(sb, indent + 1);
                    sb_append_fmt(
                        sb,
                        "bool _tnc_run_%u = (_tnc_lo_%u <= _tnc_hi_%u);\n",
                        id,
                        id,
                        id
                    );

                    sb_append_indent(sb, indent + 1);
                    sb_append_fmt(
                        sb,
                        "for (" STR_FMT
                        " _tnc_it_%u = _tnc_lo_%u; _tnc_run_%u; "
                        "_tnc_run_%u = (_tnc_it_%u < _tnc_hi_%u), "
                        "_tnc_it_%u = _tnc_run_%u ? (" STR_FMT
                        ")(_tnc_it_%u + 1) : _tnc_it_%u)\n",
                        STR_ARG(c_ty),
                        id,
                        id,
                        id,
                        id,
                        id,
                        id,
                        id,
                        id,
                        STR_ARG(c_ty),
                        id,
                        id
                    );
                }
                else
                {
                    sb_append_indent(sb, indent + 1);
                    sb_append_fmt(
                        sb,
                        "for (" STR_FMT
                        " _tnc_it_%u = _tnc_lo_%u; _tnc_it_%u < _tnc_hi_%u; "
                        "_tnc_it_%u++)\n",
                        STR_ARG(c_ty),
                        id,
                        id,
                        id,
                        id,
                        id
                    );
                }

                sb_append_indent(sb, indent + 1);
                sb_append_cstr(sb, "{\n");

                usize saved_range_locals = g_defer.locals.len;
                if (bind)
                {
                    u32 it_suf = local_next_suffix(node->name);
                    sb_append_indent(sb, indent + 2);
                    sb_append_fmt(sb, "const " STR_FMT " ", STR_ARG(c_ty));
                    gen_ident(sb, node->name);
                    if (it_suf > 0)
                    {
                        sb_append_fmt(sb, "_tnc_s%u", it_suf);
                    }
                    sb_append_fmt(sb, " = _tnc_it_%u;\n", id);
                    local_push(node->name, it_suf);
                }

                g_defer.next_is_loop = true;
                gen_block_body(sb, node->body, indent + 2, tmp_id);
                g_defer.locals.len = saved_range_locals;

                sb_append_indent(sb, indent + 1);
                sb_append_cstr(sb, "}\n");

                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "}\n");
                gen_break_label(sb, node->break_label_id, indent);
                return;
            }
        case ND_FOR_EACH:
            {
                u32         id     = ++(*tmp_id);
                const Type *col_ty = node->lhs->ty;
                bool        bind   = !str_eq_cstr(node->name, "_");

                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "{\n");

                gen_hoist_expr(sb, node->lhs, indent + 1, tmp_id);

                bool arr_by_ptr =
                    (col_ty->kind == TY_ARRAY) && is_array_lvalue(node->lhs);
                sb_append_indent(sb, indent + 1);
                gen_c_type(sb, col_ty);
                if (arr_by_ptr)
                {
                    sb_append_fmt(sb, " const * const _tnc_col_%u = &(", id);
                    gen_expr_top(sb, node->lhs);
                    sb_append_cstr(sb, ");\n");
                }
                else
                {
                    sb_append_fmt(sb, " const _tnc_col_%u = ", id);
                    gen_expr_top(sb, node->lhs);
                    sb_append_cstr(sb, ";\n");
                }

                sb_append_indent(sb, indent + 1);
                if (col_ty->kind == TY_ARRAY)
                {
                    sb_append_fmt(
                        sb,
                        "for (size_t _tnc_it_%u = 0; _tnc_it_%u < %zuULL; "
                        "_tnc_it_%u++)\n",
                        id,
                        id,
                        (size_t)col_ty->array_len,
                        id
                    );
                }
                else
                {
                    sb_append_fmt(
                        sb,
                        "for (size_t _tnc_it_%u = 0; _tnc_it_%u < "
                        "_tnc_col_%u.len; _tnc_it_%u++)\n",
                        id,
                        id,
                        id,
                        id
                    );
                }

                sb_append_indent(sb, indent + 1);
                sb_append_cstr(sb, "{\n");

                usize saved_each_locals = g_defer.locals.len;
                if (bind)
                {
                    u32 it_suf = local_next_suffix(node->name);
                    sb_append_indent(sb, indent + 2);
                    gen_c_type(sb, node->ty);
                    sb_append_cstr(sb, " const ");
                    gen_ident(sb, node->name);
                    if (it_suf > 0)
                    {
                        sb_append_fmt(sb, "_tnc_s%u", it_suf);
                    }
                    if (col_ty->kind == TY_ARRAY)
                    {
                        sb_append_fmt(
                            sb,
                            arr_by_ptr ? " = _tnc_col_%u->data[_tnc_it_%u];\n"
                                       : " = _tnc_col_%u.data[_tnc_it_%u];\n",
                            id,
                            id
                        );
                    }
                    else
                    {
                        sb_append_fmt(
                            sb,
                            " = _tnc_col_%u.ptr[_tnc_it_%u];\n",
                            id,
                            id
                        );
                    }
                    local_push(node->name, it_suf);
                }

                g_defer.next_is_loop = true;
                gen_block_body(sb, node->body, indent + 2, tmp_id);
                g_defer.locals.len = saved_each_locals;

                sb_append_indent(sb, indent + 1);
                sb_append_cstr(sb, "}\n");

                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "}\n");
                gen_break_label(sb, node->break_label_id, indent);
                return;
            }
        case ND_SWITCH:
            {
                bool is_bool = node->ty != nullptr && node->ty->kind == TY_BOOL;
                bool is_enum = node->ty != nullptr && node->ty->kind == TY_ENUM;
                bool has_default = false;

                gen_hoist_expr(sb, node->cond, indent, tmp_id);
                sb_append_indent(sb, indent);
                sb_append_cstr(sb, is_bool ? "switch ((int)(" : "switch (");
                gen_expr_top(sb, node->cond);
                sb_append_cstr(sb, is_bool ? "))\n" : ")\n");
                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "{\n");

                for (const Node *arm = node->body; arm != nullptr;
                     arm             = arm->next)
                {
                    if (arm->is_default)
                    {
                        has_default = true;
                        sb_append_indent(sb, indent + 1);
                        sb_append_cstr(sb, "default:\n");
                    }
                    else
                    {
                        for (const Node *v = arm->args; v != nullptr;
                             v             = v->next)
                        {
                            sb_append_indent(sb, indent + 1);
                            sb_append_cstr(sb, "case ");
                            gen_expr_opt(sb, v, false, true);
                            sb_append_cstr(sb, ":\n");
                        }
                    }

                    sb_append_indent(sb, indent + 1);
                    sb_append_cstr(sb, "{\n");
                    if (arm->body->kind == ND_BLOCK)
                    {
                        gen_block_body(sb, arm->body, indent + 2, tmp_id);
                    }
                    else
                    {
                        usize saved_consts = g_const_bindings.len;
                        usize saved_locals = g_defer.locals.len;
                        defer_push_scope();
                        gen_stmt(sb, arm->body, indent + 2, tmp_id);
                        bool terminated = arm->body->kind == ND_RETURN ||
                                          arm->body->kind == ND_BREAK ||
                                          arm->body->kind == ND_CONTINUE;
                        if (!terminated && g_defer.depth > 0)
                        {
                            defer_emit_range(
                                sb,
                                g_defer.depth - 1,
                                0,
                                nullptr,
                                nullptr,
                                indent + 2,
                                tmp_id
                            );
                        }
                        defer_pop_scope();
                        g_defer.locals.len   = saved_locals;
                        g_const_bindings.len = saved_consts;
                    }
                    sb_append_indent(sb, indent + 2);
                    sb_append_cstr(sb, "break;\n");
                    sb_append_indent(sb, indent + 1);
                    sb_append_cstr(sb, "}\n");
                }

                if (!has_default && (is_bool || is_enum))
                {
                    sb_append_indent(sb, indent + 1);
                    sb_append_cstr(sb, "default:\n");
                    sb_append_indent(sb, indent + 2);
                    sb_append_cstr(sb, "abort();\n");
                }

                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "}\n");
                return;
            }
        case ND_BREAK:
            {
                u32 loop_scope = defer_innermost_loop_scope();
                if (!g_defer.in_defer && loop_scope < g_defer.depth)
                {
                    defer_emit_range(
                        sb,
                        loop_scope,
                        0,
                        nullptr,
                        nullptr,
                        indent,
                        tmp_id
                    );
                }
                sb_append_indent(sb, indent);
                if (node->break_label_id != 0)
                {
                    sb_append_fmt(
                        sb,
                        "goto tinoc_brk_%u;\n",
                        node->break_label_id
                    );
                }
                else
                {
                    sb_append_cstr(sb, "break;\n");
                }
                return;
            }
        case ND_CONTINUE:
            {
                u32 loop_scope = defer_innermost_loop_scope();
                if (!g_defer.in_defer && loop_scope < g_defer.depth)
                {
                    defer_emit_range(
                        sb,
                        loop_scope,
                        0,
                        nullptr,
                        nullptr,
                        indent,
                        tmp_id
                    );
                }
                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "continue;\n");
                return;
            }
        case ND_DEFER:
            {
                defer_register(node->body, false, STR_EMPTY);
                return;
            }
        case ND_ERRDEFER:
            {
                defer_register(node->body, true, node->name);
                return;
            }

        default:
            {
                break;
            }
    }

    diag_fatal(
        DIAG_CODEGEN,
        "invalid statement node kind: %d",
        (int)node->kind
    );
}

static void gen_stmt(StrBuilder *sb, const Node *node, u32 indent, u32 *tmp_id)
{
    if (++g_stmt_depth > MAX_CG_DEPTH)
    {
        diag_fatal(DIAG_CODEGEN, "nesting depth limit exceeded");
    }
    gen_stmt_impl(sb, node, indent, tmp_id);
    g_stmt_depth--;
}

static void gen_proc_sig(StrBuilder *sb, const Proc *fn)
{
    if (!fn->is_assoc && str_eq_cstr(fn->name, "main") && fn->params != nullptr)
    {
        sb_append_cstr(sb, "int main(int _tnc_argc, char **_tnc_argv)");
        return;
    }

    if (fn->is_extern)
    {
        sb_append_cstr(sb, "extern ");
    }
    else if (fn->is_exported)
    {
        sb_append_cstr(sb, "TNC_EXPORT ");
    }
    else if (fn->is_assoc || !str_eq_cstr(fn->name, "main"))
    {
        sb_append_cstr(
            sb,
            g_modular_mode ? "TNC_INTERNAL " : "TNC_UNUSED static "
        );
    }

    if (!fn->is_assoc && str_eq_cstr(fn->name, "main"))
    {
        sb_append_cstr(sb, "int");
    }
    else
    {
        gen_c_type(sb, fn->ret_ty);
    }

    sb_append_char(sb, ' ');
    gen_export_name(sb, fn);
    sb_append_char(sb, '(');

    if (fn->params == nullptr && !fn->is_variadic)
    {
        sb_append_cstr(sb, "void");
    }
    else
    {
        for (const Param *p = fn->params; p != nullptr; p = p->next)
        {
            if (p != fn->params)
            {
                sb_append_cstr(sb, ", ");
            }
            gen_var_decl_head(sb, p->ty, p->name, false, true, false);
        }
        if (fn->is_variadic)
        {
            if (fn->params != nullptr)
            {
                sb_append_cstr(sb, ", ...");
            }
            else
            {
                sb_append_cstr(sb, "TNC_VA0_PARAM");
            }
        }
    }

    sb_append_char(sb, ')');
}

static void gen_proc(StrBuilder *sb, const Proc *fn)
{
    u32   tmp_id       = 0;
    usize saved_consts = g_const_bindings.len;
    defer_reset(fn);
    for (const Param *p = fn->params; p != nullptr; p = p->next)
    {
        if (p->name.len > 0)
        {
            local_push(p->name, 0);
        }
    }
    gen_proc_sig(sb, fn);
    sb_append_cstr(sb, "\n{\n");
    if (!fn->is_assoc && str_eq_cstr(fn->name, "main") && fn->params != nullptr)
    {
        const Param *p0 = fn->params;
        const Param *p1 = p0->next;
        sb_append_cstr(sb, "    int32_t const ");
        gen_ident(sb, p0->name);
        sb_append_cstr(sb, " = (int32_t)_tnc_argc;\n");
        if (p1 != nullptr)
        {
            sb_append_cstr(sb, "    const char * const * const ");
            gen_ident(sb, p1->name);
            sb_append_cstr(sb, " = (const char * const *)_tnc_argv;\n");
        }
    }
    else
    {

        for (const Param *p = fn->params; p != nullptr; p = p->next)
        {
            sb_append_cstr(sb, "    (void)");
            gen_ident(sb, p->name);
            sb_append_cstr(sb, ";\n");
        }
    }
    gen_block_body(sb, fn->body, 1, &tmp_id);
    if (ty_is_err_union(fn->ret_ty) && fn->ret_ty->base->kind == TY_VOID)
    {
        const Node *last = nullptr;
        for (const Node *s = fn->body->body; s != nullptr; s = s->next)
        {
            last = s;
        }
        if (last == nullptr || last->kind != ND_RETURN)
        {
            sb_append_fmt(sb, "    return (%s)0;\n", fn->ret_ty->c_name);
        }
    }

    sb_append_cstr(sb, "}\n");
    g_const_bindings.len = saved_consts;
}

enum
{
    HLP_MIN        = 1U << 0,
    HLP_MAX        = 1U << 1,
    HLP_CLAMP      = 1U << 2,
    HLP_ABS        = 1U << 3,
    HLP_NEG        = 1U << 4,
    HLP_ADD        = 1U << 5,
    HLP_SUB        = 1U << 6,
    HLP_MUL        = 1U << 7,
    HLP_DIV        = 1U << 8,
    HLP_MOD        = 1U << 9,
    HLP_SHL        = 1U << 10,
    HLP_SHR        = 1U << 11,
    HLP_ADD_ASSIGN = 1U << 12,
    HLP_SUB_ASSIGN = 1U << 13,
    HLP_MUL_ASSIGN = 1U << 14,
    HLP_DIV_ASSIGN = 1U << 15,
    HLP_MOD_ASSIGN = 1U << 16,
    HLP_SHL_ASSIGN = 1U << 17,
    HLP_SHR_ASSIGN = 1U << 18,
};

typedef struct
{
    u32   math_mask[TY_COUNT];
    bool  need_assert;
    bool  need_stdarg;
    bool  need_math;
    bool *arr_needs_fill;
    u32   anon_count;
} RuntimeNeeds;

static bool type_uses_va_list_d(const Type *ty, u32 depth)
{
    if (depth > MAX_CG_DEPTH)
    {
        diag_fatal(DIAG_CODEGEN, "nesting depth limit exceeded");
    }
    if (ty == nullptr)
    {
        return false;
    }
    if (ty->kind == TY_VA_LIST)
    {
        return true;
    }
    if (ty->kind == TY_PTR || ty->kind == TY_MPTR || ty->kind == TY_REF ||
        ty->kind == TY_ARRAY || ty->kind == TY_SLICE ||
        ty->kind == TY_ERR_UNION)
    {
        return type_uses_va_list_d(ty->base, depth + 1);
    }
    if (ty->kind == TY_FN)
    {
        if (type_uses_va_list_d(ty->base, depth + 1))
        {
            return true;
        }
        for (const TypeList *p = ty->params; p != nullptr; p = p->next)
        {
            if (type_uses_va_list_d(p->ty, depth + 1))
            {
                return true;
            }
        }
    }
    return false;
}

static bool type_uses_va_list(const Type *ty)
{
    return type_uses_va_list_d(ty, 0);
}

static void scan_runtime_needs_d(
    const Node   *node,
    RuntimeNeeds *needs,
    bool          in_const,
    u32           depth
)
{
    if (depth > MAX_CG_DEPTH)
    {
        diag_fatal(DIAG_CODEGEN, "nesting depth limit exceeded");
    }
    if (node == nullptr)
    {
        return;
    }

    if (node->kind == ND_FLOAT && (isnan(node->fval) || isinf(node->fval)))
    {
        needs->need_math = true;
    }
    if (node->kind == ND_BUILTIN && node->builtin == BLT_BIT_CAST &&
        node->ty != nullptr &&
        (node->ty->kind == TY_F32 || node->ty->kind == TY_F64))
    {
        needs->need_math = true;
    }

    if (node->kind == ND_ARRAY_LIT && node->rhs != nullptr && !in_const &&
        needs->arr_needs_fill != nullptr && node->ty != nullptr &&
        node->ty->kind == TY_ARRAY && node->ty->type_id > 0 &&
        node->ty->type_id <= needs->anon_count)
    {
        needs->arr_needs_fill[node->ty->type_id] = true;
    }

    if (!in_const && node->kind == ND_NEG && node->ty != nullptr &&
        ty_is_signed(node->ty))
    {
        needs->math_mask[node->ty->kind] |= HLP_NEG;
    }

    if (!in_const && node->ty != nullptr && ty_is_integer(node->ty) &&
        node->lhs != nullptr && node->lhs->ty != nullptr &&
        ty_is_integer(node->lhs->ty) && node->rhs != nullptr &&
        node->rhs->ty != nullptr && ty_is_integer(node->rhs->ty))
    {
        switch (node->kind)
        {
            case ND_ADD:
                needs->math_mask[node->ty->kind] |= HLP_ADD;
                break;
            case ND_SUB:
                needs->math_mask[node->ty->kind] |= HLP_SUB;
                break;
            case ND_MUL:
                needs->math_mask[node->ty->kind] |= HLP_MUL;
                break;
            case ND_DIV:
                needs->math_mask[node->ty->kind] |= HLP_DIV;
                break;
            case ND_MOD:
                needs->math_mask[node->ty->kind] |= HLP_MOD;
                break;
            case ND_SHL:
                needs->math_mask[node->ty->kind] |= HLP_SHL;
                break;
            case ND_SHR:
                needs->math_mask[node->ty->kind] |= HLP_SHR;
                break;
            default:
                break;
        }
    }

    if (!in_const && node->kind == ND_ASSIGN && node->lhs != nullptr &&
        node->rhs != nullptr && node->lhs->ty != nullptr &&
        ty_is_integer(node->lhs->ty) && node->rhs->ty != nullptr &&
        ty_is_integer(node->rhs->ty))
    {
        TypeKind k = node->lhs->ty->kind;
        switch (node->assign_op)
        {
            case ASSIGN_ADD:
                needs->math_mask[k] |= HLP_ADD | HLP_ADD_ASSIGN;
                break;
            case ASSIGN_SUB:
                needs->math_mask[k] |= HLP_SUB | HLP_SUB_ASSIGN;
                break;
            case ASSIGN_MUL:
                needs->math_mask[k] |= HLP_MUL | HLP_MUL_ASSIGN;
                break;
            case ASSIGN_DIV:
                needs->math_mask[k] |= HLP_DIV | HLP_DIV_ASSIGN;
                break;
            case ASSIGN_MOD:
                needs->math_mask[k] |= HLP_MOD | HLP_MOD_ASSIGN;
                break;
            case ASSIGN_SHL:
                needs->math_mask[k] |= HLP_SHL | HLP_SHL_ASSIGN;
                break;
            case ASSIGN_SHR:
                needs->math_mask[k] |= HLP_SHR | HLP_SHR_ASSIGN;
                break;
            default:
                break;
        }
    }

    if (node->kind == ND_VAR_DECL)
    {
        if (type_uses_va_list(node->ty))
        {
            needs->need_stdarg = true;
        }
        bool use_const = in_const || (node->is_const &&
                                      type_supports_c23_constexpr(node->ty));
        scan_runtime_needs_d(node->init, needs, use_const, depth + 1);
        return;
    }

    if (node->kind == ND_CASE)
    {
        for (const Node *a = node->args; a != nullptr; a = a->next)
        {
            scan_runtime_needs_d(a, needs, true, depth + 1);
        }
        scan_runtime_needs_d(node->body, needs, in_const, depth + 1);
        return;
    }

    if (node->kind == ND_BUILTIN && !in_const && node->ty != nullptr)
    {
        switch (node->builtin)
        {
            case BLT_MIN:
                needs->math_mask[node->ty->kind] |= HLP_MIN;
                break;
            case BLT_MAX:
                needs->math_mask[node->ty->kind] |= HLP_MAX;
                break;
            case BLT_CLAMP:
                needs->math_mask[node->ty->kind] |= HLP_CLAMP;
                break;
            case BLT_ABS:
                needs->math_mask[node->ty->kind] |= HLP_ABS;
                break;
            case BLT_ASSERT:
            case BLT_ASSERT_EQ:
                needs->need_assert = true;
                break;
            case BLT_VA_START:
            case BLT_VA_ARG:
            case BLT_VA_END:
            case BLT_VA_COPY:
                needs->need_stdarg = true;
                break;
            default:
                break;
        }
    }

    if (node->kind == ND_WHEN)
    {
        scan_runtime_needs_d(node->then_branch, needs, in_const, depth + 1);
        return;
    }

    scan_runtime_needs_d(node->init, needs, in_const, depth + 1);
    scan_runtime_needs_d(node->step, needs, in_const, depth + 1);
    scan_runtime_needs_d(node->lhs, needs, in_const, depth + 1);
    scan_runtime_needs_d(node->rhs, needs, in_const, depth + 1);
    scan_runtime_needs_d(node->cond, needs, in_const, depth + 1);
    scan_runtime_needs_d(node->then_branch, needs, in_const, depth + 1);
    scan_runtime_needs_d(node->else_branch, needs, in_const, depth + 1);

    for (const Node *a = node->args; a != nullptr; a = a->next)
    {
        scan_runtime_needs_d(a, needs, in_const, depth + 1);
    }
    for (const Node *s = node->body; s != nullptr; s = s->next)
    {
        scan_runtime_needs_d(s, needs, in_const, depth + 1);
    }
}

static void
scan_runtime_needs(const Node *node, RuntimeNeeds *needs, bool in_const)
{
    scan_runtime_needs_d(node, needs, in_const, 0);
}

static void
emit_runtime_helpers(StrBuilder *sb, const RuntimeNeeds *needs, bool test_mode)
{
    if (test_mode)
    {
        if (g_modular_mode)
        {
            sb_append_cstr(
                sb,
                "extern TNC_INTERNAL bool        g_tnc_test_active;\n"
                "extern TNC_INTERNAL const char *g_tnc_test_fail;\n\n"
            );
        }
        else
        {
            sb_append_cstr(
                sb,
                "static bool        g_tnc_test_active = false;\n"
                "static const char *g_tnc_test_fail   = NULL;\n\n"
            );
        }
        sb_append_cstr(
            sb,
            "TNC_UNUSED static inline void tinoc_assert(bool cond, const char "
            "*msg)\n"
            "{\n"
            "    if (!cond)\n"
            "    {\n"
            "        if (g_tnc_test_active)\n"
            "        {\n"
            "            if (g_tnc_test_fail == NULL)\n"
            "            {\n"
            "                g_tnc_test_fail = msg;\n"
            "            }\n"
            "            return;\n"
            "        }\n"
            "        (void)fprintf(stderr, \"assertion failed: %s\\n\", msg);\n"
            "        abort();\n"
            "    }\n"
            "}\n\n"
        );
    }
    else if (needs->need_assert)
    {
        sb_append_cstr(
            sb,
            "TNC_UNUSED static inline void tinoc_assert(bool cond, const char "
            "*msg)\n"
            "{\n"
            "    if (!cond)\n"
            "    {\n"
            "        (void)fprintf(stderr, \"assertion failed: %s\\n\", msg);\n"
            "        abort();\n"
            "    }\n"
            "}\n\n"
        );
    }

    for (usize k = 0; k < (usize)TY_COUNT; k++)
    {
        u32 mask = needs->math_mask[k];
        if (mask == 0)
        {
            continue;
        }

        const Type *ty   = ty_from_kind((TypeKind)k);
        const char *tnm  = ty_name(ty);
        Str         c_ty = map_c_type_from_ty(ty);

        if ((mask & HLP_MIN) != 0)
        {
            sb_append_fmt(
                sb,
                "static inline " STR_FMT " tinoc_min_%s(" STR_FMT " a, " STR_FMT
                " b) { return a < b ? a : b; }\n",
                STR_ARG(c_ty),
                tnm,
                STR_ARG(c_ty),
                STR_ARG(c_ty)
            );
        }
        if ((mask & HLP_MAX) != 0)
        {
            sb_append_fmt(
                sb,
                "static inline " STR_FMT " tinoc_max_%s(" STR_FMT " a, " STR_FMT
                " b) { return a > b ? a : b; }\n",
                STR_ARG(c_ty),
                tnm,
                STR_ARG(c_ty),
                STR_ARG(c_ty)
            );
        }
        if ((mask & HLP_CLAMP) != 0)
        {
            sb_append_fmt(
                sb,
                "static inline " STR_FMT " tinoc_clamp_%s(" STR_FMT
                " x, " STR_FMT " lo, " STR_FMT
                " hi) { return x < lo ? lo : (x > hi ? hi : x); }\n",
                STR_ARG(c_ty),
                tnm,
                STR_ARG(c_ty),
                STR_ARG(c_ty),
                STR_ARG(c_ty)
            );
        }
        if ((mask & HLP_ABS) != 0)
        {
            Str u_ty = STR_EMPTY;
            switch ((TypeKind)k)
            {
                case TY_I8:
                case TY_I16:
                case TY_I32:
                    u_ty = STR_LIT("uint32_t");
                    break;
                case TY_I64:
                    u_ty = STR_LIT("uint64_t");
                    break;
                case TY_ISIZE:
                    u_ty = STR_LIT("size_t");
                    break;
                default:
                    break;
            }
            if (u_ty.len > 0)
            {
                sb_append_fmt(
                    sb,
                    "static inline " STR_FMT " tinoc_abs_%s(" STR_FMT
                    " x) { return x < (" STR_FMT ")0 ? (" STR_FMT ")((" STR_FMT
                    ")0 - (" STR_FMT ")x) : x; }\n",
                    STR_ARG(c_ty),
                    tnm,
                    STR_ARG(c_ty),
                    STR_ARG(c_ty),
                    STR_ARG(c_ty),
                    STR_ARG(u_ty),
                    STR_ARG(u_ty)
                );
            }
            else if (ty_is_unsigned(ty))
            {
                sb_append_fmt(
                    sb,
                    "static inline " STR_FMT " tinoc_abs_%s(" STR_FMT
                    " x) { return x; }\n",
                    STR_ARG(c_ty),
                    tnm,
                    STR_ARG(c_ty)
                );
            }
            else if ((TypeKind)k == TY_F32)
            {
                sb_append_cstr(
                    sb,
                    "static inline float tinoc_abs_f32(float x) "
                    "{ return x < 0.0f ? -x : (x == 0.0f ? 0.0f : x); }\n"
                );
            }
            else
            {
                sb_append_cstr(
                    sb,
                    "static inline double tinoc_abs_f64(double x) "
                    "{ return x < 0.0 ? -x : (x == 0.0 ? 0.0 : x); }\n"
                );
            }
        }

        if (ty_is_integer(ty))
        {
            const char *ut_str  = "uint32_t";
            const char *wu_str  = "uint32_t";
            const char *min_str = "((int32_t)(-2147483647 - 1))";
            const char *w_str   = "32U";
            bool        is_sig  = ty_is_signed(ty);
            switch ((TypeKind)k)
            {
                case TY_CHAR:
                    ut_str = "unsigned char";
                    wu_str = "uint32_t";
                    w_str  = "8U";
                    break;
                case TY_I8:
                    ut_str  = "uint8_t";
                    wu_str  = "uint32_t";
                    min_str = "((int8_t)-128)";
                    w_str   = "8U";
                    break;
                case TY_I16:
                    ut_str  = "uint16_t";
                    wu_str  = "uint32_t";
                    min_str = "((int16_t)-32768)";
                    w_str   = "16U";
                    break;
                case TY_I32:
                    ut_str  = "uint32_t";
                    wu_str  = "uint32_t";
                    min_str = "((int32_t)(-2147483647 - 1))";
                    w_str   = "32U";
                    break;
                case TY_I64:
                    ut_str  = "uint64_t";
                    wu_str  = "uint64_t";
                    min_str = "((int64_t)(-9223372036854775807LL - 1))";
                    w_str   = "64U";
                    break;
                case TY_ISIZE:
                    ut_str  = "size_t";
                    wu_str  = "size_t";
                    min_str = "(-(ptrdiff_t)(((size_t)-1) >> 1) - 1)";
                    w_str   = "(sizeof(ptrdiff_t) * 8U)";
                    break;
                case TY_U8:
                    ut_str = "uint8_t";
                    wu_str = "uint32_t";
                    w_str  = "8U";
                    break;
                case TY_U16:
                    ut_str = "uint16_t";
                    wu_str = "uint32_t";
                    w_str  = "16U";
                    break;
                case TY_U32:
                    ut_str = "uint32_t";
                    wu_str = "uint32_t";
                    w_str  = "32U";
                    break;
                case TY_U64:
                    ut_str = "uint64_t";
                    wu_str = "uint64_t";
                    w_str  = "64U";
                    break;
                case TY_USIZE:
                    ut_str = "size_t";
                    wu_str = "size_t";
                    w_str  = "(sizeof(size_t) * 8U)";
                    break;
                default:
                    break;
            }

            if ((mask & HLP_NEG) != 0 && is_sig)
            {
                sb_append_fmt(
                    sb,
                    "TNC_UNUSED static inline " STR_FMT " tinoc_neg_%s(" STR_FMT
                    " x) { return (" STR_FMT ")((%s)0 - (%s)(%s)x); }\n",
                    STR_ARG(c_ty),
                    tnm,
                    STR_ARG(c_ty),
                    STR_ARG(c_ty),
                    wu_str,
                    wu_str,
                    ut_str
                );
            }
            if ((mask & HLP_ADD) != 0)
            {
                sb_append_fmt(
                    sb,
                    "TNC_UNUSED static inline " STR_FMT " tinoc_add_%s(" STR_FMT
                    " a, " STR_FMT " b) { return (" STR_FMT
                    ")((%s)(%s)a + (%s)(%s)b); }\n",
                    STR_ARG(c_ty),
                    tnm,
                    STR_ARG(c_ty),
                    STR_ARG(c_ty),
                    STR_ARG(c_ty),
                    wu_str,
                    ut_str,
                    wu_str,
                    ut_str
                );
            }
            if ((mask & HLP_SUB) != 0)
            {
                sb_append_fmt(
                    sb,
                    "TNC_UNUSED static inline " STR_FMT " tinoc_sub_%s(" STR_FMT
                    " a, " STR_FMT " b) { return (" STR_FMT
                    ")((%s)(%s)a - (%s)(%s)b); }\n",
                    STR_ARG(c_ty),
                    tnm,
                    STR_ARG(c_ty),
                    STR_ARG(c_ty),
                    STR_ARG(c_ty),
                    wu_str,
                    ut_str,
                    wu_str,
                    ut_str
                );
            }
            if ((mask & HLP_MUL) != 0)
            {
                sb_append_fmt(
                    sb,
                    "TNC_UNUSED static inline " STR_FMT " tinoc_mul_%s(" STR_FMT
                    " a, " STR_FMT " b) { return (" STR_FMT
                    ")((%s)(%s)a * (%s)(%s)b); }\n",
                    STR_ARG(c_ty),
                    tnm,
                    STR_ARG(c_ty),
                    STR_ARG(c_ty),
                    STR_ARG(c_ty),
                    wu_str,
                    ut_str,
                    wu_str,
                    ut_str
                );
            }
            if ((mask & HLP_DIV) != 0)
            {
                if (is_sig)
                {
                    sb_append_fmt(
                        sb,
                        "TNC_UNUSED static inline " STR_FMT
                        " tinoc_div_%s(" STR_FMT " a, " STR_FMT " b) {\n"
                        "#ifndef TINOC_RELEASE\n"
                        "    if (b == 0) tinoc_trap(\"division by zero\");\n"
                        "    if (a == %s && b == -1) tinoc_trap(\"signed "
                        "division overflow\");\n"
                        "#else\n"
                        "    if (b == 0) return 0;\n"
                        "    if (a == %s && b == -1) return %s;\n"
                        "#endif\n"
                        "    return (" STR_FMT ")(a / b);\n}\n",
                        STR_ARG(c_ty),
                        tnm,
                        STR_ARG(c_ty),
                        STR_ARG(c_ty),
                        min_str,
                        min_str,
                        min_str,
                        STR_ARG(c_ty)
                    );
                }
                else
                {
                    sb_append_fmt(
                        sb,
                        "TNC_UNUSED static inline " STR_FMT
                        " tinoc_div_%s(" STR_FMT " a, " STR_FMT " b) {\n"
                        "#ifndef TINOC_RELEASE\n"
                        "    if (b == 0) tinoc_trap(\"division by zero\");\n"
                        "#else\n"
                        "    if (b == 0) return 0;\n"
                        "#endif\n"
                        "    return (" STR_FMT ")(a / b);\n}\n",
                        STR_ARG(c_ty),
                        tnm,
                        STR_ARG(c_ty),
                        STR_ARG(c_ty),
                        STR_ARG(c_ty)
                    );
                }
            }
            if ((mask & HLP_MOD) != 0)
            {
                if (is_sig)
                {
                    sb_append_fmt(
                        sb,
                        "TNC_UNUSED static inline " STR_FMT
                        " tinoc_mod_%s(" STR_FMT " a, " STR_FMT " b) {\n"
                        "#ifndef TINOC_RELEASE\n"
                        "    if (b == 0) tinoc_trap(\"modulo by zero\");\n"
                        "    if (a == %s && b == -1) tinoc_trap(\"signed "
                        "modulo overflow\");\n"
                        "#else\n"
                        "    if (b == 0) return 0;\n"
                        "    if (a == %s && b == -1) return 0;\n"
                        "#endif\n"
                        "    return (" STR_FMT ")(a %% b);\n}\n",
                        STR_ARG(c_ty),
                        tnm,
                        STR_ARG(c_ty),
                        STR_ARG(c_ty),
                        min_str,
                        min_str,
                        STR_ARG(c_ty)
                    );
                }
                else
                {
                    sb_append_fmt(
                        sb,
                        "TNC_UNUSED static inline " STR_FMT
                        " tinoc_mod_%s(" STR_FMT " a, " STR_FMT " b) {\n"
                        "#ifndef TINOC_RELEASE\n"
                        "    if (b == 0) tinoc_trap(\"modulo by zero\");\n"
                        "#else\n"
                        "    if (b == 0) return 0;\n"
                        "#endif\n"
                        "    return (" STR_FMT ")(a %% b);\n}\n",
                        STR_ARG(c_ty),
                        tnm,
                        STR_ARG(c_ty),
                        STR_ARG(c_ty),
                        STR_ARG(c_ty)
                    );
                }
            }
            if ((mask & HLP_SHL) != 0)
            {
                sb_append_fmt(
                    sb,
                    "TNC_UNUSED static inline " STR_FMT " tinoc_shl_%s(" STR_FMT
                    " a, uint64_t b) {\n"
                    "#ifndef TINOC_RELEASE\n"
                    "    if (b >= (uint64_t)%s) tinoc_trap(\"shift count out "
                    "of bounds\");\n"
                    "#else\n"
                    "    b &= (uint64_t)(%s - 1U);\n"
                    "#endif\n"
                    "    return (" STR_FMT ")((%s)(%s)a << (unsigned)b);\n}\n",
                    STR_ARG(c_ty),
                    tnm,
                    STR_ARG(c_ty),
                    w_str,
                    w_str,
                    STR_ARG(c_ty),
                    wu_str,
                    ut_str
                );
            }
            if ((mask & HLP_SHR) != 0)
            {
                if (is_sig)
                {
                    sb_append_fmt(
                        sb,
                        "TNC_UNUSED static inline " STR_FMT
                        " tinoc_shr_%s(" STR_FMT " a, uint64_t b) {\n"
                        "#ifndef TINOC_RELEASE\n"
                        "    if (b >= (uint64_t)%s) tinoc_trap(\"shift count "
                        "out of bounds\");\n"
                        "#else\n"
                        "    b &= (uint64_t)(%s - 1U);\n"
                        "#endif\n"
                        "    %s u = (%s)a;\n"
                        "    return (a < 0) ? (" STR_FMT
                        ")(~((~u) >> (unsigned)b)) : (" STR_FMT
                        ")(u >> (unsigned)b);\n}\n",
                        STR_ARG(c_ty),
                        tnm,
                        STR_ARG(c_ty),
                        w_str,
                        w_str,
                        wu_str,
                        wu_str,
                        STR_ARG(c_ty),
                        STR_ARG(c_ty)
                    );
                }
                else
                {
                    sb_append_fmt(
                        sb,
                        "TNC_UNUSED static inline " STR_FMT
                        " tinoc_shr_%s(" STR_FMT " a, uint64_t b) {\n"
                        "#ifndef TINOC_RELEASE\n"
                        "    if (b >= (uint64_t)%s) tinoc_trap(\"shift count "
                        "out of bounds\");\n"
                        "#else\n"
                        "    b &= (uint64_t)(%s - 1U);\n"
                        "#endif\n"
                        "    return (" STR_FMT
                        ")((%s)(%s)a >> (unsigned)b);\n}\n",
                        STR_ARG(c_ty),
                        tnm,
                        STR_ARG(c_ty),
                        w_str,
                        w_str,
                        STR_ARG(c_ty),
                        wu_str,
                        ut_str
                    );
                }
            }
            if ((mask & HLP_ADD_ASSIGN) != 0)
            {
                sb_append_fmt(
                    sb,
                    "TNC_UNUSED static inline void tinoc_add_assign_%s(" STR_FMT
                    " *a, " STR_FMT " b) { *a = tinoc_add_%s(*a, b); }\n",
                    tnm,
                    STR_ARG(c_ty),
                    STR_ARG(c_ty),
                    tnm
                );
            }
            if ((mask & HLP_SUB_ASSIGN) != 0)
            {
                sb_append_fmt(
                    sb,
                    "TNC_UNUSED static inline void tinoc_sub_assign_%s(" STR_FMT
                    " *a, " STR_FMT " b) { *a = tinoc_sub_%s(*a, b); }\n",
                    tnm,
                    STR_ARG(c_ty),
                    STR_ARG(c_ty),
                    tnm
                );
            }
            if ((mask & HLP_MUL_ASSIGN) != 0)
            {
                sb_append_fmt(
                    sb,
                    "TNC_UNUSED static inline void tinoc_mul_assign_%s(" STR_FMT
                    " *a, " STR_FMT " b) { *a = tinoc_mul_%s(*a, b); }\n",
                    tnm,
                    STR_ARG(c_ty),
                    STR_ARG(c_ty),
                    tnm
                );
            }
            if ((mask & HLP_DIV_ASSIGN) != 0)
            {
                sb_append_fmt(
                    sb,
                    "TNC_UNUSED static inline void tinoc_div_assign_%s(" STR_FMT
                    " *a, " STR_FMT " b) { *a = tinoc_div_%s(*a, b); }\n",
                    tnm,
                    STR_ARG(c_ty),
                    STR_ARG(c_ty),
                    tnm
                );
            }
            if ((mask & HLP_MOD_ASSIGN) != 0)
            {
                sb_append_fmt(
                    sb,
                    "TNC_UNUSED static inline void tinoc_mod_assign_%s(" STR_FMT
                    " *a, " STR_FMT " b) { *a = tinoc_mod_%s(*a, b); }\n",
                    tnm,
                    STR_ARG(c_ty),
                    STR_ARG(c_ty),
                    tnm
                );
            }
            if ((mask & HLP_SHL_ASSIGN) != 0)
            {
                sb_append_fmt(
                    sb,
                    "TNC_UNUSED static inline void tinoc_shl_assign_%s(" STR_FMT
                    " *a, uint64_t b) { *a = tinoc_shl_%s(*a, b); }\n",
                    tnm,
                    STR_ARG(c_ty),
                    tnm
                );
            }
            if ((mask & HLP_SHR_ASSIGN) != 0)
            {
                sb_append_fmt(
                    sb,
                    "TNC_UNUSED static inline void tinoc_shr_assign_%s(" STR_FMT
                    " *a, uint64_t b) { *a = tinoc_shr_%s(*a, b); }\n",
                    tnm,
                    STR_ARG(c_ty),
                    tnm
                );
            }
        }
    }
}

typedef struct
{
    const StructDecl **sdecls;
    usize              scount;
    u8                *struct_state;
    u8                *anon_state;
    u32                anon_count;
} TypeEmitCtx;

static void emit_type_def_if_needed_d(
    StrBuilder  *sb,
    const Type  *ty,
    TypeEmitCtx *ctx,
    u32          depth
)
{
    if (depth > MAX_CG_DEPTH)
    {
        diag_fatal(DIAG_CODEGEN, "nesting depth limit exceeded");
    }
    if (ty == nullptr)
    {
        return;
    }

    if (ty->kind == TY_ARRAY)
    {
        if (ty->type_id == 0 || ty->type_id > ctx->anon_count ||
            ctx->anon_state[ty->type_id] != 0)
        {
            return;
        }
        if (ty->array_len == 0)
        {
            diag_fatal(
                DIAG_CODEGEN,
                "zero-length array types are not supported in C"
            );
        }
        ctx->anon_state[ty->type_id] = 1;
        emit_type_def_if_needed_d(sb, ty->base, ctx, depth + 1);
        sb_append_fmt(sb, "struct %s { ", ty->c_name);
        gen_c_type(sb, ty->base);
        sb_append_fmt(sb, " data[%zu]; };\n", (size_t)ty->array_len);
        ctx->anon_state[ty->type_id] = 2;
        return;
    }

    if (ty->kind == TY_ERR_UNION)
    {
        if (ty->base == nullptr || ty->base->kind == TY_VOID ||
            ty->type_id == 0 || ty->type_id > ctx->anon_count ||
            ctx->anon_state[ty->type_id] != 0)
        {
            return;
        }
        ctx->anon_state[ty->type_id] = 1;
        emit_type_def_if_needed_d(sb, ty->base, ctx, depth + 1);
        sb_append_fmt(sb, "struct %s { bool is_err; union { ", ty->c_name);
        gen_c_type(sb, ty->base);
        sb_append_cstr(sb, " ok; ");
        gen_c_type(sb, ty->err_ty);
        sb_append_cstr(sb, " err; }; };\n");
        ctx->anon_state[ty->type_id] = 2;
        return;
    }

    if (ty->kind == TY_STRUCT || ty->kind == TY_UNION)
    {
        usize idx = ctx->scount;
        for (usize i = 0; i < ctx->scount; i++)
        {
            if (ctx->sdecls[i]->ty == ty)
            {
                idx = i;
                break;
            }
        }
        if (idx >= ctx->scount || ctx->struct_state[idx] != 0)
        {
            return;
        }
        const StructDecl *sd = ctx->sdecls[idx];
        if (sd->is_header_extern || sd->ty == nullptr || sd->is_opaque ||
            sd->ty->is_opaque)
        {
            ctx->struct_state[idx] = 2;
            return;
        }
        ctx->struct_state[idx] = 1;

        for (const StructField *sf = sd->ty->fields; sf != nullptr;
             sf                    = sf->next)
        {
            emit_type_def_if_needed_d(sb, sf->ty, ctx, depth + 1);
        }

        const Tag *align_tag = find_tag(sd->tags, TAG_ALIGN);
        sb_append_cstr(sb, sd->is_union ? "union " : "struct ");
        if (sd->ty->c_name != nullptr)
        {
            sb_append_cstr(sb, sd->ty->c_name);
        }
        else
        {
            gen_ident(sb, sd->name);
        }
        sb_append_cstr(sb, "\n{\n");
        if (sd->ty->fields == nullptr)
        {
            sb_append_cstr(sb, "    ");
            if (align_tag != nullptr && align_tag->int_val > 1)
            {
                sb_append_fmt(
                    sb,
                    "_Alignas(%llu) ",
                    (unsigned long long)align_tag->int_val
                );
            }
            sb_append_cstr(sb, "uint8_t _tnc_empty;\n");
        }
        else
        {
            for (const StructField *sf = sd->ty->fields; sf != nullptr;
                 sf                    = sf->next)
            {
                sb_append_cstr(sb, "    ");
                if (sf == sd->ty->fields && align_tag != nullptr &&
                    align_tag->int_val > 1)
                {
                    sb_append_fmt(
                        sb,
                        "_Alignas((%lluULL) > _Alignof(",
                        (unsigned long long)align_tag->int_val
                    );
                    gen_c_type(sb, sf->ty);
                    sb_append_fmt(
                        sb,
                        ") ? (%lluULL) : _Alignof(",
                        (unsigned long long)align_tag->int_val
                    );
                    gen_c_type(sb, sf->ty);
                    sb_append_cstr(sb, ")) ");
                }

                gen_c_type(sb, sf->ty);
                sb_append_char(sb, ' ');
                gen_ident(sb, sf->name);
                sb_append_cstr(sb, ";\n");
            }
        }
        sb_append_cstr(sb, "};\n\n");
        ctx->struct_state[idx] = 2;
        return;
    }
}

static void
emit_type_def_if_needed(StrBuilder *sb, const Type *ty, TypeEmitCtx *ctx)
{
    emit_type_def_if_needed_d(sb, ty, ctx, 0);
}

static void
emit_test_harness_json(StrBuilder *sb, const Program *prog, CodegenOpts opts)
{
    sb_append_cstr(
        sb,
        "\nstatic double tnc_test_now_ms(void)\n"
        "{\n"
        "#if defined(CLOCK_MONOTONIC)\n"
        "    struct timespec ts;\n"
        "    (void)clock_gettime(CLOCK_MONOTONIC, &ts);\n"
        "    return ((double)ts.tv_sec * 1000.0) + ((double)ts.tv_nsec / "
        "1000000.0);\n"
        "#else\n"
        "    return ((double)clock() * 1000.0) / (double)CLOCKS_PER_SEC;\n"
        "#endif\n"
        "}\n\n"
        "typedef struct { char *data; size_t len; size_t cap; bool oom; } "
        "TncJBuf;\n\n"
        "static void tnc_jbuf_reserve(TncJBuf *b, size_t extra)\n"
        "{\n"
        "    if (b->oom) return;\n"
        "    if (extra > SIZE_MAX - b->len - 1) { b->oom = true; return; }\n"
        "    size_t need = b->len + extra + 1;\n"
        "    if (need <= b->cap) return;\n"
        "    size_t ncap = b->cap == 0 ? 1024 : b->cap;\n"
        "    while (ncap < need)\n"
        "    {\n"
        "        if (ncap > SIZE_MAX / 2) { ncap = need; break; }\n"
        "        ncap *= 2;\n"
        "    }\n"
        "    char *nd = (char *)realloc(b->data, ncap);\n"
        "    if (nd == NULL) { b->oom = true; return; }\n"
        "    b->data = nd;\n"
        "    b->cap  = ncap;\n"
        "}\n\n"
        "static void tnc_jbuf_bytes(TncJBuf *b, const char *s, size_t n)\n"
        "{\n"
        "    if (b->oom || s == NULL || n == 0) return;\n"
        "    tnc_jbuf_reserve(b, n);\n"
        "    if (b->oom || b->data == NULL || b->len + n + 1 > b->cap) { "
        "b->oom = true; return; }\n"
        "    memcpy(b->data + b->len, s, n);\n"
        "    b->len += n;\n"
        "    b->data[b->len] = '\\0';\n"
        "}\n\n"
        "static void tnc_jbuf_cstr(TncJBuf *b, const char *s)\n"
        "{\n"
        "    if (s != NULL) tnc_jbuf_bytes(b, s, strlen(s));\n"
        "}\n\n"
        "static void tnc_jbuf_json_body_n(TncJBuf *b, const char *s, size_t "
        "n)\n"
        "{\n"
        "    if (s != NULL)\n"
        "    {\n"
        "        const unsigned char *p = (const unsigned char *)s;\n"
        "        size_t i = 0;\n"
        "        while (i < n)\n"
        "        {\n"
        "            unsigned char ch = p[i];\n"
        "            if (ch == '\"') { tnc_jbuf_cstr(b, \"\\\\\\\"\"); i++; }\n"
        "            else if (ch == '\\\\') { tnc_jbuf_cstr(b, \"\\\\\\\\\"); "
        "i++; }\n"
        "            else if (ch == '\\b') { tnc_jbuf_cstr(b, \"\\\\b\"); i++; "
        "}\n"
        "            else if (ch == '\\f') { tnc_jbuf_cstr(b, \"\\\\f\"); i++; "
        "}\n"
        "            else if (ch == '\\n') { tnc_jbuf_cstr(b, \"\\\\n\"); i++; "
        "}\n"
        "            else if (ch == '\\r') { tnc_jbuf_cstr(b, \"\\\\r\"); i++; "
        "}\n"
        "            else if (ch == '\\t') { tnc_jbuf_cstr(b, \"\\\\t\"); i++; "
        "}\n"
        "            else if (ch < 0x20u || ch == 0x7Fu)\n"
        "            {\n"
        "                char u[8];\n"
        "                (void)snprintf(u, sizeof(u), \"\\\\u%04x\", "
        "(unsigned)ch);\n"
        "                tnc_jbuf_cstr(b, u);\n"
        "                i++;\n"
        "            }\n"
        "            else if (ch < 0x80u)\n"
        "            {\n"
        "                char c = (char)ch;\n"
        "                tnc_jbuf_bytes(b, &c, 1);\n"
        "                i++;\n"
        "            }\n"
        "            else\n"
        "            {\n"
        "                size_t sl = 0;\n"
        "                if ((ch & 0xE0u) == 0xC0u && i + 1 < n && ch >= 0xC2u "
        "&& (p[i+1] & 0xC0u) == 0x80u) sl = 2;\n"
        "                else if ((ch & 0xF0u) == 0xE0u && i + 2 < n && "
        "(p[i+1] & 0xC0u) == 0x80u && (p[i+2] & 0xC0u) == 0x80u && !(ch == "
        "0xE0u && p[i+1] < 0xA0u) && !(ch == 0xEDu && p[i+1] >= 0xA0u)) sl = "
        "3;\n"
        "                else if ((ch & 0xF8u) == 0xF0u && i + 3 < n && ch <= "
        "0xF4u && (p[i+1] & 0xC0u) == 0x80u && (p[i+2] & 0xC0u) == 0x80u && "
        "(p[i+3] & 0xC0u) == 0x80u && !(ch == 0xF0u && p[i+1] < 0x90u) && !(ch "
        "== 0xF4u && p[i+1] >= 0x90u)) sl = 4;\n"
        "                if (sl > 0) { tnc_jbuf_bytes(b, (const char *)(p + "
        "i), sl); i += sl; }\n"
        "                else { char u[8]; (void)snprintf(u, sizeof(u), "
        "\"\\\\u%04x\", (unsigned)ch); tnc_jbuf_cstr(b, u); i++; }\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "}\n\n"
        "static void tnc_jbuf_json_str_n(TncJBuf *b, const char *s, size_t n)\n"
        "{\n"
        "    tnc_jbuf_bytes(b, \"\\\"\", 1);\n"
        "    tnc_jbuf_json_body_n(b, s, n);\n"
        "    tnc_jbuf_bytes(b, \"\\\"\", 1);\n"
        "}\n\n"
        "static void tnc_jbuf_json_str(TncJBuf *b, const char *s)\n"
        "{\n"
        "    tnc_jbuf_json_str_n(b, s, s != NULL ? strlen(s) : 0);\n"
        "}\n\n"
        "int main(int argc, char **argv)\n"
        "{\n"
        "    FILE *tnc_jout = stdout;\n"
        "#ifndef _WIN32\n"
        "    int tnc_saved_stdout = dup(STDOUT_FILENO);\n"
        "    if (tnc_saved_stdout >= 0)\n"
        "    {\n"
        "        (void)fflush(stdout);\n"
        "        (void)dup2(STDERR_FILENO, STDOUT_FILENO);\n"
        "        FILE *jf = fdopen(tnc_saved_stdout, \"w\");\n"
        "        if (jf != NULL)\n"
        "        {\n"
        "            tnc_jout = jf;\n"
        "        }\n"
        "        else\n"
        "        {\n"
        "            (void)dup2(tnc_saved_stdout, STDOUT_FILENO);\n"
        "            (void)close(tnc_saved_stdout);\n"
        "        }\n"
        "    }\n"
        "#endif\n"
        "    const char *filter = "
    );
    if (opts.test_filter.len > 0)
    {
        sb_append_escaped_cstr(sb, opts.test_filter);
    }
    else
    {
        sb_append_cstr(sb, "NULL");
    }
    sb_append_cstr(
        sb,
        ";\n"
        "    for (int i = 1; i < argc; i++)\n"
        "    {\n"
        "        if (strcmp(argv[i], \"--filter\") == 0 && i + 1 < argc)\n"
        "        {\n"
        "            filter = argv[++i];\n"
        "        }\n"
        "        else if (strncmp(argv[i], \"--filter=\", 9) == 0)\n"
        "        {\n"
        "            filter = argv[i] + 9;\n"
        "        }\n"
        "    }\n\n"
        "    TncJBuf jb = {0};\n"
        "    size_t passed = 0;\n"
        "    size_t failed = 0;\n"
        "    size_t cases_emitted = 0;\n"
        "    double suite_t0 = tnc_test_now_ms();\n\n"
    );

    if (!opts.test_json_suite_only)
    {
        sb_append_cstr(sb, "    tnc_jbuf_cstr(&jb, \"{\\\"version\\\":\");\n");
        sb_append_cstr(sb, "    tnc_jbuf_json_str(&jb, ");
        sb_append_escaped_cstr(sb, str_from_cstr(TINOC_VERSION));
        sb_append_cstr(
            sb,
            ");\n    tnc_jbuf_cstr(&jb, "
            "\",\\\"command\\\":\\\"test\\\",\\\"suite\\\":\");\n"
        );
    }
    else
    {
        sb_append_cstr(sb, "    tnc_jbuf_cstr(&jb, \"{\\\"suite\\\":\");\n");
    }
    sb_append_cstr(sb, "    tnc_jbuf_json_str(&jb, ");
    if (opts.test_suite_name.len > 0)
    {
        sb_append_escaped_cstr(sb, opts.test_suite_name);
    }
    else
    {
        sb_append_cstr(sb, "\"<test>\"");
    }
    sb_append_cstr(sb, ");\n    tnc_jbuf_cstr(&jb, \",\\\"cases\\\":[\");\n\n");

    usize idx = 0;
    for (const Proc *fn = prog->procs; fn != nullptr; fn = fn->next)
    {
        if (!fn->is_test || fn->is_extern)
        {
            continue;
        }
        bool selected = fn->is_entry_mod ||
                        (opts.test_all_mods && !fn->is_std_mod) ||
                        (opts.test_include_std && fn->is_std_mod);
        if (!selected)
        {
            continue;
        }

        Str label = fn->test_name.len > 0 ? fn->test_name : fn->name;
        sb_append_cstr(sb, "    if (filter == NULL || strstr(");
        sb_append_escaped_cstr(sb, label);
        sb_append_cstr(sb, ", filter) != NULL)\n    {\n");
        sb_append_cstr(
            sb,
            "        g_tnc_test_fail   = NULL;\n"
            "        g_tnc_test_active = true;\n"
            "        double t0 = tnc_test_now_ms();\n"
        );

        bool is_eu   = ty_is_err_union(fn->ret_ty);
        bool eu_void = is_eu && (fn->ret_ty->base == nullptr ||
                                 fn->ret_ty->base->kind == TY_VOID);
        if (is_eu)
        {
            sb_append_fmt(sb, "        %s err_%zu = ", fn->ret_ty->c_name, idx);
            gen_export_name(sb, fn);
            sb_append_cstr(sb, "();\n");
        }
        else
        {
            sb_append_cstr(sb, "        ");
            gen_export_name(sb, fn);
            sb_append_cstr(sb, "();\n");
        }

        sb_append_cstr(
            sb,
            "        double dt = tnc_test_now_ms() - t0;\n"
            "        g_tnc_test_active = false;\n"
            "        (void)fflush(stdout);\n"
            "        (void)fflush(stderr);\n"
        );

        if (is_eu)
        {
            sb_append_fmt(
                sb,
                eu_void
                    ? "        if (g_tnc_test_fail == NULL && err_%zu == 0)\n"
                    : "        if (g_tnc_test_fail == NULL && "
                      "!err_%zu.is_err)\n",
                idx
            );
        }
        else
        {
            sb_append_cstr(sb, "        if (g_tnc_test_fail == NULL)\n");
        }

        sb_append_cstr(sb, "        {\n            passed++;\n");
        if (!opts.test_only_fail)
        {
            sb_append_cstr(
                sb,
                "            if (cases_emitted++ > 0) tnc_jbuf_cstr(&jb, "
                "\",\");\n"
                "            tnc_jbuf_cstr(&jb, \"{\\\"name\\\":\");\n"
                "            tnc_jbuf_json_str(&jb, "
            );
            sb_append_escaped_cstr(sb, label);
            sb_append_cstr(
                sb,
                ");\n"
                "            { char dbuf[64]; (void)snprintf(dbuf, "
                "sizeof(dbuf), "
                "\",\\\"ok\\\":true,\\\"duration_ms\\\":%.2f}\", dt); "
                "tnc_jbuf_cstr(&jb, dbuf); }\n"
            );
        }
        sb_append_cstr(
            sb,
            "        }\n        else\n        {\n"
            "            failed++;\n"
            "            if (cases_emitted++ > 0) tnc_jbuf_cstr(&jb, \",\");\n"
            "            tnc_jbuf_cstr(&jb, \"{\\\"name\\\":\");\n"
            "            tnc_jbuf_json_str(&jb, "
        );
        sb_append_escaped_cstr(sb, label);
        sb_append_cstr(
            sb,
            ");\n"
            "            { char dbuf[64]; (void)snprintf(dbuf, sizeof(dbuf), "
            "\",\\\"ok\\\":false,\\\"duration_ms\\\":%.2f,\\\"error\\\":\", "
            "dt); "
            "tnc_jbuf_cstr(&jb, dbuf); }\n"
            "            if (g_tnc_test_fail != NULL)\n"
            "            {\n"
            "                tnc_jbuf_cstr(&jb, \"\\\"assertion failed: \");\n"
            "                tnc_jbuf_json_body_n(&jb, g_tnc_test_fail, "
            "strlen(g_tnc_test_fail));\n"
            "                tnc_jbuf_bytes(&jb, \"\\\"\", 1);\n"
            "            }\n"
        );
        if (is_eu && fn->ret_ty->err_ty != nullptr)
        {
            const Type *ety = fn->ret_ty->err_ty;
            const char *cname =
                ety->c_name != nullptr ? ety->c_name : ety->name;
            const char *ename = ety->name != nullptr ? ety->name : "error";
            sb_append_fmt(
                sb,
                eu_void
                    ? "            else if (err_%zu != 0)\n"
                      "            {\n"
                      "                str_t en = tinoc_err_name_%s(err_%zu);\n"
                    : "            else if (err_%zu.is_err)\n"
                      "            {\n"
                      "                str_t en = "
                      "tinoc_err_name_%s(err_%zu.err);\n",
                idx,
                cname,
                idx
            );
            sb_append_cstr(
                sb,
                "                tnc_jbuf_cstr(&jb, \"\\\"returned error: "
                "\");\n"
                "                tnc_jbuf_json_body_n(&jb, "
            );
            sb_append_escaped_cstr(sb, str_from_cstr(ename));
            sb_append_cstr(sb, ", strlen(");
            sb_append_escaped_cstr(sb, str_from_cstr(ename));
            sb_append_cstr(
                sb,
                "));\n"
                "                tnc_jbuf_bytes(&jb, \".\", 1);\n"
                "                tnc_jbuf_json_body_n(&jb, (const char "
                "*)en.ptr, en.len);\n"
                "                tnc_jbuf_bytes(&jb, \"\\\"\", 1);\n"
                "            }\n"
            );
        }
        sb_append_cstr(
            sb,
            "            else\n"
            "            {\n"
            "                tnc_jbuf_json_str(&jb, \"test failed\");\n"
            "            }\n"
            "            tnc_jbuf_cstr(&jb, \"}\");\n"
            "        }\n    }\n"
        );
        idx++;
    }

    sb_append_cstr(
        sb,
        "\n    double suite_ms = tnc_test_now_ms() - suite_t0;\n"
        "    size_t total = (size_t)passed + (size_t)failed;\n"
        "    { char fbuf[256]; (void)snprintf(fbuf, sizeof(fbuf), "
        "\"],\\\"passed\\\":%zu,\\\"failed\\\":%zu,\\\"total\\\":%zu,"
        "\\\"duration_ms\\\":%.2f,\\\"ok\\\":%s}"
    );
    if (!opts.test_json_suite_only)
    {
        sb_append_cstr(sb, "\\n");
    }
    sb_append_cstr(
        sb,
        "\", (size_t)passed, (size_t)failed, total, suite_ms, "
        "failed == 0 ? \"true\" : \"false\"); tnc_jbuf_cstr(&jb, fbuf); }\n"
        "    bool write_ok = !jb.oom;\n"
        "    if (write_ok && jb.data != NULL && jb.len > 0)\n"
        "    {\n"
        "        if (fwrite(jb.data, 1, jb.len, tnc_jout) != jb.len) write_ok "
        "= false;\n"
        "    }\n"
        "    if (fflush(tnc_jout) != 0 || ferror(tnc_jout)) write_ok = false;\n"
        "    free(jb.data);\n"
        "#ifndef _WIN32\n"
        "    if (tnc_jout != stdout)\n"
        "    {\n"
        "        (void)fflush(stdout);\n"
        "        (void)dup2(fileno(tnc_jout), STDOUT_FILENO);\n"
        "        (void)fclose(tnc_jout);\n"
        "    }\n"
        "#endif\n"
        "    return (write_ok && failed == 0) ? 0 : 1;\n"
        "}\n"
    );
}

static void
emit_test_harness(StrBuilder *sb, const Program *prog, CodegenOpts opts)
{
    if (opts.test_json)
    {
        emit_test_harness_json(sb, prog, opts);
        return;
    }
    const char *bold  = opts.use_color ? "\\033[1m" : "";
    const char *dim   = opts.use_color ? "\\033[2m" : "";
    const char *red   = opts.use_color ? "\\033[31m" : "";
    const char *green = opts.use_color ? "\\033[32m" : "";
    const char *cyan  = opts.use_color ? "\\033[36m" : "";
    const char *reset = opts.use_color ? "\\033[0m" : "";

    sb_append_cstr(
        sb,
        "\nstatic double tnc_test_now_ms(void)\n"
        "{\n"
        "#if defined(CLOCK_MONOTONIC)\n"
        "    struct timespec ts;\n"
        "    (void)clock_gettime(CLOCK_MONOTONIC, &ts);\n"
        "    return ((double)ts.tv_sec * 1000.0) + ((double)ts.tv_nsec / "
        "1000000.0);\n"
        "#else\n"
        "    return ((double)clock() * 1000.0) / (double)CLOCKS_PER_SEC;\n"
        "#endif\n"
        "}\n\n"
        "int main(int argc, char **argv)\n"
        "{\n"
        "    const char *filter = "
    );
    if (opts.test_filter.len > 0)
    {
        sb_append_escaped_cstr(sb, opts.test_filter);
    }
    else
    {
        sb_append_cstr(sb, "NULL");
    }
    sb_append_cstr(
        sb,
        ";\n"
        "    for (int i = 1; i < argc; i++)\n"
        "    {\n"
        "        if (strcmp(argv[i], \"--filter\") == 0 && i + 1 < argc)\n"
        "        {\n"
        "            filter = argv[++i];\n"
        "        }\n"
        "        else if (strncmp(argv[i], \"--filter=\", 9) == 0)\n"
        "        {\n"
        "            filter = argv[i] + 9;\n"
        "        }\n"
        "    }\n\n"
        "    volatile size_t passed = 0;\n"
        "    volatile size_t failed = 0;\n"
        "    volatile double suite_t0 = tnc_test_now_ms();\n\n"
    );

    sb_append_cstr(sb, "    (void)fprintf(stderr, \"");
    sb_append_cstr(sb, bold);
    sb_append_cstr(sb, cyan);
    sb_append_cstr(sb, "tinoc[TEST]");
    sb_append_cstr(sb, reset);
    sb_append_cstr(sb, bold);
    sb_append_cstr(sb, ": %s");
    sb_append_cstr(sb, reset);
    sb_append_cstr(sb, "\\n\", ");
    if (opts.test_suite_name.len > 0)
    {
        sb_append_escaped_cstr(sb, opts.test_suite_name);
    }
    else
    {
        sb_append_cstr(sb, "\"<test>\"");
    }
    sb_append_cstr(sb, ");\n");

    usize idx = 0;
    for (const Proc *fn = prog->procs; fn != nullptr; fn = fn->next)
    {
        if (!fn->is_test || fn->is_extern)
        {
            continue;
        }
        bool selected = fn->is_entry_mod ||
                        (opts.test_all_mods && !fn->is_std_mod) ||
                        (opts.test_include_std && fn->is_std_mod);
        if (!selected)
        {
            continue;
        }

        Str label = fn->test_name.len > 0 ? fn->test_name : fn->name;
        sb_append_fmt(sb, "    if (filter == NULL || strstr(");
        sb_append_escaped_cstr(sb, label);
        sb_append_cstr(sb, ", filter) != NULL)\n    {\n");
        sb_append_cstr(
            sb,
            "        g_tnc_test_fail   = NULL;\n"
            "        g_tnc_test_active = true;\n"
            "        double t0 = tnc_test_now_ms();\n"
        );

        bool is_eu   = ty_is_err_union(fn->ret_ty);
        bool eu_void = is_eu && (fn->ret_ty->base == nullptr ||
                                 fn->ret_ty->base->kind == TY_VOID);
        if (is_eu)
        {
            sb_append_fmt(sb, "        %s err_%zu = ", fn->ret_ty->c_name, idx);
            gen_export_name(sb, fn);
            sb_append_cstr(sb, "();\n");
        }
        else
        {
            sb_append_cstr(sb, "        ");
            gen_export_name(sb, fn);
            sb_append_cstr(sb, "();\n");
        }

        sb_append_cstr(
            sb,
            "        double dt = tnc_test_now_ms() - t0;\n"
            "        g_tnc_test_active = false;\n"
            "        (void)fflush(stdout);\n"
        );

        if (is_eu)
        {
            sb_append_fmt(
                sb,
                eu_void
                    ? "        if (g_tnc_test_fail == NULL && err_%zu == 0)\n"
                    : "        if (g_tnc_test_fail == NULL && "
                      "!err_%zu.is_err)\n",
                idx
            );
        }
        else
        {
            sb_append_cstr(sb, "        if (g_tnc_test_fail == NULL)\n");
        }

        sb_append_cstr(sb, "        {\n            passed++;\n");
        if (!opts.test_only_fail)
        {
            sb_append_cstr(sb, "            (void)fprintf(stderr, \"  ");
            sb_append_cstr(sb, dim);
            sb_append_cstr(sb, "├─");
            sb_append_cstr(sb, reset);
            sb_append_cstr(sb, " ");
            sb_append_cstr(sb, green);
            sb_append_cstr(sb, "✓");
            sb_append_cstr(sb, reset);
            sb_append_cstr(sb, " %-36s ");
            sb_append_cstr(sb, dim);
            sb_append_cstr(sb, "%6.2f ms");
            sb_append_cstr(sb, reset);
            sb_append_cstr(sb, "\\n\", ");
            sb_append_escaped_cstr(sb, label);
            sb_append_cstr(sb, ", dt);\n");
        }
        sb_append_cstr(sb, "        }\n        else\n        {\n");
        sb_append_cstr(sb, "            failed++;\n");
        sb_append_cstr(sb, "            (void)fprintf(stderr, \"  ");
        sb_append_cstr(sb, dim);
        sb_append_cstr(sb, "├─");
        sb_append_cstr(sb, reset);
        sb_append_cstr(sb, " ");
        sb_append_cstr(sb, bold);
        sb_append_cstr(sb, red);
        sb_append_cstr(sb, "✗");
        sb_append_cstr(sb, reset);
        sb_append_cstr(sb, " %-36s ");
        sb_append_cstr(sb, dim);
        sb_append_cstr(sb, "%6.2f ms");
        sb_append_cstr(sb, reset);
        sb_append_cstr(sb, "\\n\", ");
        sb_append_escaped_cstr(sb, label);
        sb_append_cstr(sb, ", dt);\n");
        sb_append_cstr(
            sb,
            "            if (g_tnc_test_fail != NULL)\n"
            "            {\n"
            "                (void)fprintf(stderr, \"  "
        );
        sb_append_cstr(sb, dim);
        sb_append_cstr(sb, "│");
        sb_append_cstr(sb, reset);
        sb_append_cstr(sb, "    ");
        sb_append_cstr(sb, red);
        sb_append_cstr(sb, "assertion failed:");
        sb_append_cstr(sb, reset);
        sb_append_cstr(sb, " %s\\n\", g_tnc_test_fail);\n            }\n");

        if (is_eu && fn->ret_ty->err_ty != nullptr)
        {
            const Type *ety = fn->ret_ty->err_ty;
            const char *cname =
                ety->c_name != nullptr ? ety->c_name : ety->name;
            const char *ename = ety->name != nullptr ? ety->name : "error";
            sb_append_fmt(
                sb,
                eu_void
                    ? "            else if (err_%zu != 0)\n"
                      "            {\n"
                      "                str_t en = tinoc_err_name_%s(err_%zu);\n"
                      "                (void)fprintf(stderr, \"  "
                    : "            else if (err_%zu.is_err)\n"
                      "            {\n"
                      "                str_t en = "
                      "tinoc_err_name_%s(err_%zu.err);\n"
                      "                (void)fprintf(stderr, \"  ",
                idx,
                cname,
                idx
            );
            sb_append_cstr(sb, dim);
            sb_append_cstr(sb, "│");
            sb_append_cstr(sb, reset);
            sb_append_cstr(sb, "    ");
            sb_append_cstr(sb, red);
            sb_append_cstr(sb, "returned error:");
            sb_append_cstr(sb, reset);
            sb_append_cstr(sb, " %s.%.*s\\n\", ");
            sb_append_escaped_cstr(sb, str_from_cstr(ename));
            sb_append_cstr(
                sb,
                ", (int)en.len, (const char *)en.ptr);\n"
                "            }\n"
            );
        }

        sb_append_cstr(sb, "        }\n    }\n");
        idx++;
    }

    sb_append_cstr(
        sb,
        "\n    double suite_ms = tnc_test_now_ms() - suite_t0;\n"
        "    size_t total = passed + failed;\n"
        "    if (failed == 0)\n"
        "    {\n"
        "        (void)fprintf(stderr, \"  "
    );
    sb_append_cstr(sb, dim);
    sb_append_cstr(sb, "╰─");
    sb_append_cstr(sb, reset);
    sb_append_cstr(sb, " ");
    sb_append_cstr(sb, bold);
    sb_append_cstr(sb, green);
    sb_append_cstr(sb, "ok");
    sb_append_cstr(sb, reset);
    sb_append_cstr(sb, "  %zu/%zu passed ");
    sb_append_cstr(sb, dim);
    sb_append_cstr(sb, "(%.2f ms)");
    sb_append_cstr(sb, reset);
    sb_append_cstr(
        sb,
        "\\n\", (size_t)passed, total, suite_ms);\n"
        "        return 0;\n"
        "    }\n"
        "    (void)fprintf(stderr, \"  "
    );
    sb_append_cstr(sb, dim);
    sb_append_cstr(sb, "╰─");
    sb_append_cstr(sb, reset);
    sb_append_cstr(sb, " ");
    sb_append_cstr(sb, bold);
    sb_append_cstr(sb, red);
    sb_append_cstr(sb, "failed");
    sb_append_cstr(sb, reset);
    sb_append_cstr(sb, "  %zu/%zu passed, %zu failed ");
    sb_append_cstr(sb, dim);
    sb_append_cstr(sb, "(%.2f ms)");
    sb_append_cstr(sb, reset);
    sb_append_cstr(
        sb,
        "\\n\", (size_t)passed, total, (size_t)failed, suite_ms);\n"
        "    return 1;\n"
        "}\n"
    );
}

typedef struct
{
    StrMap by_cname;
    Proc **queue;
    usize  q_len;
    usize  q_cap;
    Arena *arena;
} LiveCtx;

static void live_mark_proc(LiveCtx *lc, Proc *fn)
{
    if (fn == nullptr || fn->is_live)
    {
        return;
    }
    fn->is_live = true;
    if (lc->q_len >= lc->q_cap)
    {
        usize  new_cap = lc->q_cap == 0 ? 64 : lc->q_cap * 2;
        Proc **new_q   = arena_push_array(lc->arena, Proc *, new_cap);
        for (usize i = 0; i < lc->q_len; i++)
        {
            new_q[i] = lc->queue[i];
        }
        lc->queue = new_q;
        lc->q_cap = new_cap;
    }
    lc->queue[lc->q_len++] = fn;
}

static void live_walk_node_d(LiveCtx *lc, const Node *n, u32 depth)
{
    if (depth > MAX_CG_DEPTH)
    {
        diag_fatal(DIAG_CODEGEN, "nesting depth limit exceeded");
    }
    for (; n != nullptr; n = n->next)
    {
        if (n->callee != nullptr)
        {
            live_mark_proc(lc, n->callee);
        }
        if (n->kind == ND_IDENT || n->kind == ND_CALL || n->kind == ND_FIELD)
        {
            u64 raw = 0;
            if (n->c_name.len > 0)
            {
                if (strmap_get(&lc->by_cname, n->c_name, &raw) && raw != 0)
                {
                    live_mark_proc(lc, (Proc *)(uintptr_t)raw);
                }
            }
            else if (n->name.len > 0 &&
                     ((n->ty != nullptr && n->ty->kind == TY_FN) ||
                      (n->kind == ND_CALL && n->callee == nullptr)))
            {
                if (strmap_get(&lc->by_cname, n->name, &raw) && raw != 0)
                {
                    live_mark_proc(lc, (Proc *)(uintptr_t)raw);
                }
            }
        }
        if (n->lhs != nullptr)
        {
            live_walk_node_d(lc, n->lhs, depth + 1);
        }
        if (n->rhs != nullptr)
        {
            live_walk_node_d(lc, n->rhs, depth + 1);
        }
        if (n->body != nullptr)
        {
            live_walk_node_d(lc, n->body, depth + 1);
        }
        if (n->init != nullptr)
        {
            live_walk_node_d(lc, n->init, depth + 1);
        }
        if (n->args != nullptr)
        {
            live_walk_node_d(lc, n->args, depth + 1);
        }
        if (n->cond != nullptr)
        {
            live_walk_node_d(lc, n->cond, depth + 1);
        }
        if (n->step != nullptr)
        {
            live_walk_node_d(lc, n->step, depth + 1);
        }
        if (n->then_branch != nullptr)
        {
            live_walk_node_d(lc, n->then_branch, depth + 1);
        }
        if (n->else_branch != nullptr)
        {
            live_walk_node_d(lc, n->else_branch, depth + 1);
        }
    }
}

static void live_walk_node(LiveCtx *lc, const Node *n)
{
    live_walk_node_d(lc, n, 0);
}

void mark_live_program(Arena *arena, Program *prog, CodegenOpts opts)
{
    if (prog == nullptr)
    {
        return;
    }

    LiveCtx lc = {
        .by_cname = strmap_init(arena),
        .arena    = arena,
    };

    for (Proc *fn = prog->procs; fn != nullptr; fn = fn->next)
    {
        fn->is_live  = false;
        Str key      = fn->c_name.len > 0 ? fn->c_name : fn->name;
        u64 existing = 0;
        if (key.len == 0)
        {
            continue;
        }
        if (!strmap_get(&lc.by_cname, key, &existing))
        {
            strmap_put(&lc.by_cname, key, (u64)(uintptr_t)fn);
        }
        else if (!fn->is_extern)
        {
            const Proc *prev = (const Proc *)(uintptr_t)existing;
            if (prev != nullptr && prev->is_extern)
            {
                strmap_put(&lc.by_cname, key, (u64)(uintptr_t)fn);
            }
        }
    }

    // Seed roots from entry points and exports
    for (Proc *fn = prog->procs; fn != nullptr; fn = fn->next)
    {
        if (opts.test_mode)
        {
            bool selected = fn->is_entry_mod ||
                            (opts.test_all_mods && !fn->is_std_mod) ||
                            (opts.test_include_std && fn->is_std_mod);
            if (fn->is_test && !fn->is_extern && selected)
            {
                live_mark_proc(&lc, fn);
            }
            if (!fn->is_extern && fn->is_exported)
            {
                live_mark_proc(&lc, fn);
            }
        }
        else if (opts.lib_mode)
        {
            if (!fn->is_extern && fn->is_exported)
            {
                live_mark_proc(&lc, fn);
            }
        }
        else
        {
            if ((!fn->is_assoc && str_eq_cstr(fn->name, "main")) ||
                (!fn->is_extern && fn->is_exported))
            {
                live_mark_proc(&lc, fn);
            }
        }
    }

    // Walk top-level global initializers (e.g., function pointer tables)
    for (const Node *g = prog->globals; g != nullptr; g = g->next)
    {
        if (g->init != nullptr)
        {
            live_walk_node(&lc, g->init);
        }
    }

    // Fallback: if a library has no main / #export / #test roots, keep all
    // non-test procs
    if (lc.q_len == 0)
    {
        for (Proc *fn = prog->procs; fn != nullptr; fn = fn->next)
        {
            if (!opts.test_mode && fn->is_test)
            {
                continue;
            }
            fn->is_live = true;
        }
        return;
    }

    // BFS transitive closure over reachable procedure bodies
    for (usize i = 0; i < lc.q_len; i++)
    {
        Proc *fn = lc.queue[i];
        if (fn->body != nullptr)
        {
            live_walk_node(&lc, fn->body);
        }
    }
}

Str codegen(Arena *arena, const Program *prog)
{
    return codegen_with_opts(arena, prog, (CodegenOpts){});
}

static void emit_program_preamble(
    Arena         *arena,
    StrBuilder    *sb_out,
    const Program *prog,
    CodegenOpts    opts,
    bool           has_live_info
)
{
    RuntimeNeeds needs = { .anon_count = prog->anon_count };
    if (prog->anon_count > 0)
    {
        needs.arr_needs_fill =
            arena_push_array(arena, bool, (usize)prog->anon_count + 1);
    }

    for (const Proc *fn = prog->procs; fn != nullptr; fn = fn->next)
    {
        if (has_live_info && !fn->is_live)
        {
            continue;
        }
        if (!opts.test_mode && fn->is_test)
        {
            continue;
        }
        if (fn->is_variadic || type_uses_va_list(fn->ret_ty))
        {
            needs.need_stdarg = true;
        }
        for (const Param *p = fn->params; p != nullptr; p = p->next)
        {
            if (type_uses_va_list(p->ty))
            {
                needs.need_stdarg = true;
            }
        }
        scan_runtime_needs(fn->body, &needs, false);
    }
    for (const Node *g = prog->globals; g != nullptr; g = g->next)
    {
        if (type_uses_va_list(g->ty))
        {
            needs.need_stdarg = true;
        }
        scan_runtime_needs(g, &needs, true);
    }
    for (const StructDecl *sd = prog->structs; sd != nullptr; sd = sd->next)
    {
        if (sd->ty == nullptr)
        {
            continue;
        }
        for (const StructField *sf = sd->ty->fields; sf != nullptr;
             sf                    = sf->next)
        {
            if (type_uses_va_list(sf->ty))
            {
                needs.need_stdarg = true;
            }
        }
    }
    for (const TypeList *tl = prog->anon_types; tl != nullptr; tl = tl->next)
    {
        if (type_uses_va_list(tl->ty))
        {
            needs.need_stdarg = true;
        }
    }

    StrBuilder sb = *sb_out;
    if (prog->extern_headers != nullptr || opts.test_mode)
    {
        sb_append_cstr(
            &sb,
            "#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)\n"
            "#define _DARWIN_C_SOURCE 1\n"
            "#endif\n"
            "#if !defined(_WIN32) && !defined(_XOPEN_SOURCE) && "
            "!defined(_GNU_SOURCE)\n"
            "#define _XOPEN_SOURCE 700\n"
            "#endif\n"
        );
    }
    if (needs.need_stdarg)
    {
        sb_append_cstr(&sb, "#include <stdarg.h>\n");
    }
    if (needs.need_math)
    {
        sb_append_cstr(&sb, "#include <math.h>\n");
    }
    sb_append_cstr(&sb, "#include <stdbool.h>\n");
    sb_append_cstr(&sb, "#include <stddef.h>\n");
    sb_append_cstr(&sb, "#include <stdint.h>\n");
    sb_append_cstr(&sb, "#include <stdio.h>\n");
    sb_append_cstr(&sb, "#include <stdlib.h>\n");
    sb_append_cstr(&sb, "#include <string.h>\n");
    sb_append_cstr(
        &sb,
        "#ifdef __TINYC__\n"
        "#ifndef __builtin_bswap16\n"
        "static inline uint16_t __builtin_bswap16(uint16_t x) { return "
        "(uint16_t)((x >> 8) | (x << 8)); }\n"
        "#endif\n"
        "#ifndef __builtin_bswap32\n"
        "static inline uint32_t __builtin_bswap32(uint32_t x) { return ((x & "
        "0x000000FFu) << 24) | ((x & 0x0000FF00u) << 8) | ((x & 0x00FF0000u) "
        ">> 8) | ((x & 0xFF000000u) >> 24); }\n"
        "#endif\n"
        "#ifndef __builtin_bswap64\n"
        "static inline uint64_t __builtin_bswap64(uint64_t x) { return ((x & "
        "0x00000000000000FFull) << 56) | ((x & 0x000000000000FF00ull) << 40) | "
        "((x & 0x0000000000FF0000ull) << 24) | ((x & 0x00000000FF000000ull) << "
        "8) | ((x & 0x000000FF00000000ull) >> 8) | ((x & "
        "0x0000FF0000000000ull) >> 24) | ((x & 0x00FF000000000000ull) >> 40) | "
        "((x & 0xFF00000000000000ull) >> 56); }\n"
        "#endif\n"
        "#endif\n"
    );
    if (opts.test_mode)
    {
        sb_append_cstr(&sb, "#include <time.h>\n");
        if (opts.test_json)
        {
            sb_append_cstr(
                &sb,
                "#ifndef _WIN32\n"
                "#include <unistd.h>\n"
                "#endif\n"
            );
        }
    }
    for (const ExternHeader *eh = prog->extern_headers; eh != nullptr;
         eh                     = eh->next)
    {
        bool dup = false;
        for (const ExternHeader *prev = prog->extern_headers; prev != eh;
             prev                     = prev->next)
        {
            if (prev->is_system == eh->is_system &&
                str_eq(prev->path, eh->path))
            {
                dup = true;
                break;
            }
        }
        if (dup)
        {
            continue;
        }
        if (!str_is_safe_extern_header(eh->path, eh->is_system))
        {
            diag_fatal(
                DIAG_CODEGEN,
                "invalid character or path traversal in extern header path"
            );
        }
        if (eh->is_system)
        {
            sb_append_cstr(
                &sb,
                "#if !defined(__has_include) || __has_include(<"
            );
            sb_append_str(&sb, eh->path);
            sb_append_cstr(&sb, ">)\n#include <");
            sb_append_str(&sb, eh->path);
            sb_append_cstr(&sb, ">\n#endif\n");
        }
        else
        {
            sb_append_cstr(&sb, "#include \"");
            sb_append_str(&sb, eh->path);
            sb_append_cstr(&sb, "\"\n");
        }
    }
    sb_append_char(&sb, '\n');
    sb_append_cstr(
        &sb,
        "#if defined(__GNUC__) || defined(__clang__) || defined(__TINYC__)\n"
        "#define TNC_UNUSED __attribute__((unused))\n"
        "#else\n"
        "#define TNC_UNUSED\n"
        "#endif\n"
        "#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 202311L\n"
        "#define TNC_VA0_PARAM ...\n"
        "#define TNC_VA0_ARG\n"
        "#define TNC_VA0_ARG_COMMA\n"
        "#define TNC_VA0_START_COMMA\n"
        "#else\n"
        "#define TNC_VA0_PARAM int TNC_UNUSED _tnc_va0_unused, ...\n"
        "#define TNC_VA0_ARG 0\n"
        "#define TNC_VA0_ARG_COMMA 0,\n"
        "#define TNC_VA0_START_COMMA , _tnc_va0_unused\n"
        "#endif\n"
        "#if defined(_WIN32)\n"
        "#define TNC_EXPORT __declspec(dllexport)\n"
        "#elif defined(__GNUC__) || defined(__clang__)\n"
        "#define TNC_EXPORT __attribute__((visibility(\"default\")))\n"
        "#else\n"
        "#define TNC_EXPORT\n"
        "#endif\n"
        "#if defined(__GNUC__) || defined(__clang__)\n"
        "#define TNC_INTERNAL __attribute__((visibility(\"hidden\")))\n"
        "#else\n"
        "#define TNC_INTERNAL\n"
        "#endif\n\n"
    );
    sb_append_cstr(&sb, "typedef struct {\n");
    sb_append_cstr(&sb, "    const uint8_t *ptr;\n");
    sb_append_cstr(&sb, "    size_t len;\n");
    sb_append_cstr(&sb, "} str_t;\n\n");
    sb_append_cstr(
        &sb,
        "TNC_UNUSED static inline bool tinoc_str_eq(str_t a, str_t b)\n"
    );
    sb_append_cstr(&sb, "{\n");
    sb_append_cstr(
        &sb,
        "    return a.len == b.len && (a.len == 0 || memcmp(a.ptr, b.ptr, "
        "a.len) == 0);\n"
    );
    sb_append_cstr(&sb, "}\n");
    sb_append_cstr(
        &sb,
        "TNC_UNUSED static inline void tinoc_trap(const char *msg)\n"
        "{\n"
        "    (void)fprintf(stderr, \"tinoc runtime error: %s\\n\", msg);\n"
        "    abort();\n"
        "}\n"
        "TNC_UNUSED static inline size_t tinoc_idx_s(int64_t idx, size_t len)\n"
        "{\n"
        "#ifndef TINOC_RELEASE\n"
        "    if (idx < 0 || (uint64_t)idx >= (uint64_t)len) tinoc_trap(\"index "
        "out of bounds\");\n"
        "#else\n"
        "    (void)len;\n"
        "#endif\n"
        "    return (size_t)idx;\n"
        "}\n"
        "TNC_UNUSED static inline size_t tinoc_idx_u(uint64_t idx, size_t "
        "len)\n"
        "{\n"
        "#ifndef TINOC_RELEASE\n"
        "    if (idx >= (uint64_t)len) tinoc_trap(\"index out of bounds\");\n"
        "#else\n"
        "    (void)len;\n"
        "#endif\n"
        "    return (size_t)idx;\n"
        "}\n"
        "TNC_UNUSED static inline size_t tinoc_bound_s(int64_t v)\n"
        "{\n"
        "#ifndef TINOC_RELEASE\n"
        "    if (v < 0) tinoc_trap(\"negative slice bound\");\n"
        "    if ((uint64_t)v > (uint64_t)((size_t)-1))\n"
        "        tinoc_trap(\"slice bound overflow\");\n"
        "#else\n"
        "    if (v < 0) return 0;\n"
        "    if ((uint64_t)v > (uint64_t)((size_t)-1)) return ((size_t)-1);\n"
        "#endif\n"
        "    return (size_t)v;\n"
        "}\n"
        "TNC_UNUSED static inline size_t tinoc_bound_u(uint64_t v)\n"
        "{\n"
        "#ifndef TINOC_RELEASE\n"
        "    if (v > (uint64_t)((size_t)-1))\n"
        "        tinoc_trap(\"slice bound overflow\");\n"
        "#else\n"
        "    if (v > (uint64_t)((size_t)-1)) return ((size_t)-1);\n"
        "#endif\n"
        "    return (size_t)v;\n"
        "}\n"
        "TNC_UNUSED static inline const uint8_t *tinoc_str_at_s(str_t s, "
        "int64_t idx)\n"
        "{ return s.ptr + tinoc_idx_s(idx, s.len); }\n"
        "TNC_UNUSED static inline const uint8_t *tinoc_str_at_u(str_t s, "
        "uint64_t idx)\n"
        "{ return s.ptr + tinoc_idx_u(idx, s.len); }\n"
        "TNC_UNUSED static inline str_t tinoc_str_slice("
        "str_t s, size_t lo, size_t hi)\n"
        "{\n"
        "#ifndef TINOC_RELEASE\n"
        "    if (lo > hi || hi > s.len) tinoc_trap(\"slice out of bounds\");\n"
        "#else\n"
        "    if (hi > s.len) hi = s.len;\n"
        "    if (lo > hi) lo = hi;\n"
        "#endif\n"
        "    return (str_t){ .ptr = lo ? s.ptr + lo : s.ptr, .len = hi - lo "
        "};\n"
        "}\n"
        "TNC_UNUSED static inline str_t tinoc_str_tail("
        "str_t s, size_t lo)\n"
        "{\n"
        "#ifndef TINOC_RELEASE\n"
        "    if (lo > s.len) tinoc_trap(\"slice out of bounds\");\n"
        "#else\n"
        "    if (lo > s.len) lo = s.len;\n"
        "#endif\n"
        "    return (str_t){ .ptr = lo ? s.ptr + lo : s.ptr, .len = s.len - lo "
        "};\n"
        "}\n\n"
    );

    emit_runtime_helpers(&sb, &needs, opts.test_mode);
    if (needs.need_assert || opts.test_mode)
    {
        // already ends with blank line
    }
    else
    {
        for (usize k = 0; k < (usize)TY_COUNT; k++)
        {
            if (needs.math_mask[k] != 0)
            {
                sb_append_char(&sb, '\n');
                break;
            }
        }
    }

    // User-defined enums (portable C11 fixed-width typedef + typed macros)
    if (prog->enums != nullptr)
    {
        for (const EnumDecl *ed = prog->enums; ed != nullptr; ed = ed->next)
        {
            if (ed->ty == nullptr || ed->ty->base == nullptr)
            {
                continue;
            }
            const char *ecname = ed->ty->c_name;
            sb_append_cstr(&sb, "typedef ");
            gen_c_type(&sb, ed->ty->base);
            sb_append_char(&sb, ' ');
            if (ecname != nullptr)
            {
                sb_append_cstr(&sb, ecname);
            }
            else
            {
                gen_ident(&sb, ed->name);
            }
            sb_append_cstr(&sb, ";\n");

            bool fits_c11_int = true;
            for (const EnumVariant *v = ed->ty->variants; v != nullptr;
                 v                    = v->next)
            {
                if (ty_is_unsigned(ed->ty->base))
                {
                    if ((u64)v->val > (u64)INT32_MAX)
                    {
                        fits_c11_int = false;
                        break;
                    }
                }
                else if (v->val < (i64)INT32_MIN || v->val > (i64)INT32_MAX)
                {
                    fits_c11_int = false;
                    break;
                }
            }

            if (ed->ty->variants != nullptr)
            {
                if (fits_c11_int)
                {
                    sb_append_cstr(&sb, "enum {\n");
                    for (const EnumVariant *v = ed->ty->variants; v != nullptr;
                         v                    = v->next)
                    {
                        sb_append_cstr(&sb, "    ");
                        if (ecname != nullptr)
                        {
                            sb_append_cstr(&sb, ecname);
                        }
                        else
                        {
                            gen_ident(&sb, ed->name);
                        }
                        sb_append_char(&sb, '_');
                        sb_append_str(&sb, v->name);
                        if (v->val == (i64)INT32_MIN)
                        {
                            sb_append_cstr(&sb, " = (-2147483647 - 1),\n");
                        }
                        else
                        {
                            sb_append_fmt(&sb, " = %lld,\n", (long long)v->val);
                        }
                    }
                    sb_append_cstr(&sb, "};\n");
                }
                else
                {
                    sb_append_cstr(
                        &sb,
                        "#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= "
                        "202311L\nenum : "
                    );
                    if (ecname != nullptr)
                    {
                        sb_append_cstr(&sb, ecname);
                    }
                    else
                    {
                        gen_ident(&sb, ed->name);
                    }
                    sb_append_cstr(&sb, " {\n");
                    for (const EnumVariant *v = ed->ty->variants; v != nullptr;
                         v                    = v->next)
                    {
                        sb_append_cstr(&sb, "    ");
                        if (ecname != nullptr)
                        {
                            sb_append_cstr(&sb, ecname);
                        }
                        else
                        {
                            gen_ident(&sb, ed->name);
                        }
                        sb_append_char(&sb, '_');
                        sb_append_str(&sb, v->name);
                        if (ty_is_unsigned(ed->ty->base))
                        {
                            sb_append_fmt(
                                &sb,
                                " = %lluULL,\n",
                                (unsigned long long)(u64)v->val
                            );
                        }
                        else if (v->val == INT64_MIN)
                        {
                            sb_append_cstr(
                                &sb,
                                " = (-9223372036854775807LL - 1),\n"
                            );
                        }
                        else
                        {
                            sb_append_fmt(
                                &sb,
                                " = %lldLL,\n",
                                (long long)v->val
                            );
                        }
                    }
                    sb_append_cstr(&sb, "};\n#else\n");
                    for (const EnumVariant *v = ed->ty->variants; v != nullptr;
                         v                    = v->next)
                    {
                        sb_append_cstr(&sb, "#define ");
                        if (ecname != nullptr)
                        {
                            sb_append_cstr(&sb, ecname);
                        }
                        else
                        {
                            gen_ident(&sb, ed->name);
                        }
                        sb_append_char(&sb, '_');
                        sb_append_str(&sb, v->name);
                        sb_append_cstr(&sb, " ((");
                        if (ecname != nullptr)
                        {
                            sb_append_cstr(&sb, ecname);
                        }
                        else
                        {
                            gen_ident(&sb, ed->name);
                        }
                        sb_append_char(&sb, ')');
                        if (ty_is_unsigned(ed->ty->base))
                        {
                            sb_append_fmt(
                                &sb,
                                "%lluULL)\n",
                                (unsigned long long)(u64)v->val
                            );
                        }
                        else if (v->val == INT64_MIN)
                        {
                            sb_append_cstr(
                                &sb,
                                "(-9223372036854775807LL - 1))\n"
                            );
                        }
                        else
                        {
                            sb_append_fmt(&sb, "%lldLL)\n", (long long)v->val);
                        }
                    }
                    sb_append_cstr(&sb, "#endif\n");
                }
            }
            sb_append_char(&sb, '\n');
        }
    }

    // Forward declarations for all structs (enables self-referential pointers
    // and slice typedefs referencing struct pointers).
    if (prog->structs != nullptr)
    {
        bool emitted_fwd = false;
        for (const StructDecl *sd = prog->structs; sd != nullptr; sd = sd->next)
        {
            if (sd->is_header_extern || sd->ty == nullptr)
            {
                continue;
            }
            emitted_fwd        = true;
            const char *kw     = sd->is_union ? "union " : "struct ";
            const char *scname = sd->ty->c_name;
            if (sd->ty->is_c_struct)
            {
                sb_append_cstr(&sb, kw);
                if (scname != nullptr)
                {
                    sb_append_cstr(&sb, scname);
                }
                else
                {
                    gen_ident(&sb, sd->name);
                }
                sb_append_cstr(&sb, ";\n");
            }
            else
            {
                sb_append_cstr(&sb, "typedef ");
                sb_append_cstr(&sb, kw);
                if (scname != nullptr)
                {
                    sb_append_cstr(&sb, scname);
                    sb_append_char(&sb, ' ');
                    sb_append_cstr(&sb, scname);
                }
                else
                {
                    gen_ident(&sb, sd->name);
                    sb_append_char(&sb, ' ');
                    gen_ident(&sb, sd->name);
                }
                sb_append_cstr(&sb, ";\n");
            }
        }
        if (emitted_fwd)
        {
            sb_append_char(&sb, '\n');
        }
    }

    // Forward declarations for error unions, arrays, and slices (enables
    // `proc([]u8)`, `[][4]i32`, `*[4]i32`, `proc(): E!T`, and `[]E!T`)
    bool has_anon_fwd = false;
    for (const TypeList *tl = prog->anon_types; tl != nullptr; tl = tl->next)
    {
        const Type *t = tl->ty;
        if (t->kind == TY_ERR_UNION)
        {
            has_anon_fwd = true;
            if (t->base == nullptr || t->base->kind == TY_VOID)
            {
                sb_append_cstr(&sb, "typedef ");
                gen_c_type(&sb, t->err_ty);
                sb_append_fmt(&sb, " %s;\n", t->c_name);
            }
            else
            {
                sb_append_fmt(
                    &sb,
                    "typedef struct %s %s;\n",
                    t->c_name,
                    t->c_name
                );
            }
        }
        else if (t->kind == TY_ARRAY || t->kind == TY_SLICE)
        {
            has_anon_fwd = true;
            sb_append_fmt(&sb, "typedef struct %s %s;\n", t->c_name, t->c_name);
        }
    }
    if (has_anon_fwd)
    {
        sb_append_char(&sb, '\n');
    }

    // Function pointer typedefs (`typedef ret (*tnc_fn_N)(params...);`)
    bool has_fns = false;
    for (const TypeList *tl = prog->anon_types; tl != nullptr; tl = tl->next)
    {
        const Type *t = tl->ty;
        if (t->kind != TY_FN)
        {
            continue;
        }
        has_fns = true;
        sb_append_cstr(&sb, "typedef ");
        gen_c_type(&sb, t->base);
        sb_append_fmt(&sb, " (*%s)(", t->c_name);
        if (t->params == nullptr && !t->is_variadic)
        {
            sb_append_cstr(&sb, "void");
        }
        else
        {
            for (const TypeList *p = t->params; p != nullptr; p = p->next)
            {
                if (p != t->params)
                {
                    sb_append_cstr(&sb, ", ");
                }
                gen_c_type(&sb, p->ty);
            }
            if (t->is_variadic)
            {
                if (t->params != nullptr)
                {
                    sb_append_cstr(&sb, ", ...");
                }
                else
                {
                    sb_append_cstr(&sb, "TNC_VA0_PARAM");
                }
            }
        }
        sb_append_cstr(&sb, ");\n");
    }
    if (has_fns)
    {
        sb_append_char(&sb, '\n');
    }

    // Slice struct definitions (only need forward declarations of element type)
    bool has_slices = false;
    for (const TypeList *tl = prog->anon_types; tl != nullptr; tl = tl->next)
    {
        const Type *t = tl->ty;
        if (t->kind != TY_SLICE)
        {
            continue;
        }
        has_slices = true;
        sb_append_fmt(&sb, "struct %s { ", t->c_name);
        gen_c_type(&sb, t->base);
        sb_append_cstr(
            &sb,
            t->is_mut ? " *ptr; size_t len; };\n"
                      : " const *ptr; size_t len; };\n"
        );
    }
    if (has_slices)
    {
        sb_append_char(&sb, '\n');
    }

    // Complete definitions for structs, arrays, and error unions in dependency
    // order (so e.g. `struct Foo { r: Err!i32; }`, `Err!Foo`, `[4]Foo`,
    // `struct Bar { a: [4]i32; }` all compile with no errors).
    usize scount = 0;
    for (const StructDecl *sd = prog->structs; sd != nullptr; sd = sd->next)
    {
        scount++;
    }
    TypeEmitCtx emit_ctx = {
        .sdecls = scount > 0
                      ? arena_push_array(arena, const StructDecl *, scount)
                      : nullptr,
        .scount = scount,
        .struct_state =
            scount > 0 ? arena_push_array(arena, u8, scount) : nullptr,
        .anon_state =
            prog->anon_count > 0
                ? arena_push_array(arena, u8, (usize)prog->anon_count + 1)
                : nullptr,
        .anon_count = prog->anon_count,
    };
    {
        usize si = 0;
        for (const StructDecl *sd = prog->structs; sd != nullptr; sd = sd->next)
        {
            emit_ctx.sdecls[si++] = sd;
        }
    }
    for (usize i = 0; i < scount; i++)
    {
        emit_type_def_if_needed(&sb, emit_ctx.sdecls[i]->ty, &emit_ctx);
    }
    bool has_extra_anon = false;
    for (const TypeList *tl = prog->anon_types; tl != nullptr; tl = tl->next)
    {
        const Type *t = tl->ty;
        if ((t->kind == TY_ARRAY ||
             (t->kind == TY_ERR_UNION && t->base != nullptr &&
              t->base->kind != TY_VOID)) &&
            t->type_id > 0 && t->type_id <= prog->anon_count &&
            emit_ctx.anon_state[t->type_id] == 0)
        {
            emit_type_def_if_needed(&sb, t, &emit_ctx);
            has_extra_anon = true;
        }
    }
    if (has_extra_anon)
    {
        sb_append_char(&sb, '\n');
    }

    // Slice helpers (emitted after complete element definitions so pointer
    // arithmetic `ptr + lo` always operates on complete types)
    if (has_slices)
    {
        for (const TypeList *tl = prog->anon_types; tl != nullptr;
             tl                 = tl->next)
        {
            const Type *t = tl->ty;
            if (t->kind != TY_SLICE)
            {
                continue;
            }
            sb_append_fmt(
                &sb,
                "TNC_UNUSED static inline %s tinoc_mk_%s(",
                t->c_name,
                t->c_name
            );
            gen_c_type(&sb, t->base);
            sb_append_fmt(
                &sb,
                "%sptr, size_t len, size_t lo, size_t hi) {\n"
                "#ifndef TINOC_RELEASE\n"
                "    if (lo > hi || hi > len) tinoc_trap(\"slice out of "
                "bounds\");\n"
                "#else\n"
                "    if (hi > len) hi = len;\n"
                "    if (lo > hi) lo = hi;\n"
                "#endif\n"
                "    return (%s){ .ptr = lo ? ptr + lo : ptr, .len = hi - lo "
                "};\n"
                "}\n",
                t->is_mut ? " *" : " const *",
                t->c_name
            );
            sb_append_fmt(
                &sb,
                "TNC_UNUSED static inline %s tinoc_slice_%s(%s s, size_t lo, "
                "size_t hi) {\n"
                "#ifndef TINOC_RELEASE\n"
                "    if (lo > hi || hi > s.len) tinoc_trap(\"slice out of "
                "bounds\");\n"
                "#else\n"
                "    if (hi > s.len) hi = s.len;\n"
                "    if (lo > hi) lo = hi;\n"
                "#endif\n"
                "    return (%s){ .ptr = lo ? s.ptr + lo : s.ptr, "
                ".len = hi - lo };\n"
                "}\n",
                t->c_name,
                t->c_name,
                t->c_name,
                t->c_name
            );
            sb_append_fmt(
                &sb,
                "TNC_UNUSED static inline %s tinoc_tail_%s(%s s, size_t lo) {\n"
                "#ifndef TINOC_RELEASE\n"
                "    if (lo > s.len) tinoc_trap(\"slice out of bounds\");\n"
                "#else\n"
                "    if (lo > s.len) lo = s.len;\n"
                "#endif\n"
                "    return (%s){ .ptr = lo ? s.ptr + lo : s.ptr, "
                ".len = s.len - lo };\n"
                "}\n",
                t->c_name,
                t->c_name,
                t->c_name,
                t->c_name
            );
            sb_append_cstr(&sb, "TNC_UNUSED static inline ");
            gen_c_type(&sb, t->base);
            sb_append_fmt(
                &sb,
                "%stinoc_at_s_%s(%s s, int64_t idx) "
                "{ return s.ptr + tinoc_idx_s(idx, s.len); }\n",
                t->is_mut ? " *" : " const *",
                t->c_name,
                t->c_name
            );
            sb_append_cstr(&sb, "TNC_UNUSED static inline ");
            gen_c_type(&sb, t->base);
            sb_append_fmt(
                &sb,
                "%stinoc_at_u_%s(%s s, uint64_t idx) "
                "{ return s.ptr + tinoc_idx_u(idx, s.len); }\n",
                t->is_mut ? " *" : " const *",
                t->c_name,
                t->c_name
            );
            if (t->ro_pair != nullptr)
            {
                sb_append_fmt(
                    &sb,
                    "TNC_UNUSED static inline %s tinoc_ro_%s(%s s) "
                    "{ return (%s){ .ptr = s.ptr, .len = s.len }; }\n",
                    t->ro_pair->c_name,
                    t->c_name,
                    t->c_name,
                    t->ro_pair->c_name
                );
            }
        }
        sb_append_char(&sb, '\n');
    }

    // Array repeat helpers (`[val; N]`)
    if (needs.arr_needs_fill != nullptr)
    {
        bool has_fills = false;
        for (const TypeList *tl = prog->anon_types; tl != nullptr;
             tl                 = tl->next)
        {
            const Type *t = tl->ty;
            if (t->kind != TY_ARRAY || t->type_id == 0 ||
                t->type_id > prog->anon_count ||
                !needs.arr_needs_fill[t->type_id])
            {
                continue;
            }
            has_fills = true;
            sb_append_fmt(
                &sb,
                "TNC_UNUSED static inline %s tinoc_fill_%s(",
                t->c_name,
                t->c_name
            );

            gen_c_type(&sb, t->base);
            sb_append_fmt(
                &sb,
                " v) { %s a; for (size_t i = 0; i < %zuULL; i++) a.data[i] = "
                "v; return a; }\n",
                t->c_name,
                (size_t)t->array_len
            );
        }
        if (has_fills)
        {
            sb_append_char(&sb, '\n');
        }
    }

    // Enum name helpers (`@enum_name(e)` for all enums, `@error_name(e)` for
    // error enums)
    for (const EnumDecl *ed = prog->enums; ed != nullptr; ed = ed->next)
    {
        if (ed->ty == nullptr)
        {
            continue;
        }
        const char *cname =
            ed->ty->c_name != nullptr ? ed->ty->c_name : ed->ty->name;
        bool is_u = ed->ty->base != nullptr && ty_is_unsigned(ed->ty->base);
        sb_append_fmt(
            &sb,
            "TNC_UNUSED static inline str_t tinoc_enum_name_%s(",
            cname
        );
        gen_c_type(&sb, ed->ty);
        sb_append_cstr(&sb, " e)\n{\n    switch (e)\n    {\n");

        for (const EnumVariant *v = ed->ty->variants; v != nullptr; v = v->next)
        {
            bool dup = false;
            for (const EnumVariant *prev = ed->ty->variants; prev != v;
                 prev                    = prev->next)
            {
                if (prev->val == v->val)
                {
                    dup = true;
                    break;
                }
            }
            if (dup)
            {
                continue;
            }
            if (is_u)
            {
                sb_append_fmt(
                    &sb,
                    "        case %lluULL: return (str_t){ .ptr = (const "
                    "uint8_t *)\"" STR_FMT "\", .len = %zu };\n",
                    (unsigned long long)(u64)v->val,
                    STR_ARG(v->name),
                    (size_t)v->name.len
                );
            }
            else if (v->val == INT64_MIN)
            {
                sb_append_fmt(
                    &sb,
                    "        case (-9223372036854775807LL - 1LL): return "
                    "(str_t){ .ptr = (const uint8_t *)\"" STR_FMT
                    "\", .len = %zu };\n",
                    STR_ARG(v->name),
                    (size_t)v->name.len
                );
            }
            else
            {
                sb_append_fmt(
                    &sb,
                    "        case %lldLL: return (str_t){ .ptr = (const "
                    "uint8_t *)\"" STR_FMT "\", .len = %zu };\n",
                    (long long)v->val,
                    STR_ARG(v->name),
                    (size_t)v->name.len
                );
            }
        }
        sb_append_cstr(
            &sb,
            "        default: return (str_t){ .ptr = (const uint8_t "
            "*)\"Unknown\", .len = 7 };\n"
            "    }\n}\n\n"
        );

        if (ed->ty->is_error)
        {
            sb_append_fmt(
                &sb,
                "TNC_UNUSED static inline str_t tinoc_err_name_%s(",
                cname
            );
            gen_c_type(&sb, ed->ty);
            sb_append_fmt(
                &sb,
                " e)\n{\n    return tinoc_enum_name_%s(e);\n}\n\n",
                cname
            );
        }
    }

    *sb_out = sb;
}

static bool prog_has_live_info(const Program *prog)
{
    for (const Proc *fn = prog->procs; fn != nullptr; fn = fn->next)
    {
        if (fn->is_live)
        {
            return true;
        }
    }
    return false;
}

static bool is_runtime_global(const Node *g)
{
    if (g->is_header_extern || g->is_extern)
    {
        return false;
    }
    bool is_exp = find_tag(g->tags, TAG_EXPORT) != nullptr ||
                  find_tag(g->tags, TAG_CNAME) != nullptr;
    if (!is_exp && g->is_const && type_supports_c23_constexpr(g->ty))
    {
        return false;
    }
    return true;
}

Str codegen_with_opts(Arena *arena, const Program *prog, CodegenOpts opts)
{
    const_map_reset();
    g_test_mode        = opts.test_mode;
    g_modular_mode     = false;
    bool has_live_info = prog_has_live_info(prog);

    StrBuilder sb = sb_init(arena);
    emit_program_preamble(arena, &sb, prog, opts, has_live_info);

    // Top-level globals (already topologically sorted by sema)
    if (prog->globals != nullptr)
    {
        for (const Node *g = prog->globals; g != nullptr; g = g->next)
        {
            gen_var_decl(&sb, g, 0);
        }
        sb_append_char(&sb, '\n');
    }

    // Forward declarations for non-main procedures (skip header-backed externs)
    bool has_protos = false;
    for (const Proc *fn = prog->procs; fn != nullptr; fn = fn->next)
    {
        if (has_live_info && !fn->is_live)
        {
            continue;
        }
        if (!opts.test_mode && fn->is_test)
        {
            continue;
        }
        if ((fn->is_assoc || !str_eq_cstr(fn->name, "main")) &&
            !fn->is_header_extern)
        {
            gen_proc_sig(&sb, fn);
            sb_append_cstr(&sb, ";\n");
            has_protos = true;
        }
    }
    if (has_protos)
    {
        sb_append_char(&sb, '\n');
    }

    bool first_body = true;
    for (const Proc *fn = prog->procs; fn != nullptr; fn = fn->next)
    {
        if (has_live_info && !fn->is_live)
        {
            continue;
        }
        if (fn->is_extern)
        {
            continue;
        }
        if (!opts.test_mode && fn->is_test)
        {
            continue;
        }
        if ((opts.test_mode || opts.lib_mode) && !fn->is_assoc &&
            str_eq_cstr(fn->name, "main"))
        {
            continue;
        }
        if (!first_body)
        {
            sb_append_char(&sb, '\n');
        }
        first_body = false;
        gen_proc(&sb, fn);
    }

    if (opts.test_mode)
    {
        emit_test_harness(&sb, prog, opts);
    }

    g_test_mode = false;
    defer_free_hoists();
    const_map_reset();
    return sb_as_str(&sb);
}

// === C11 Header Export (`--emit-header`) ===

typedef struct
{
    bool           need_stdarg;
    bool           need_str;
    u8            *anon_used; // indexed by Type.type_id (1..anon_count)
    usize          anon_cap;
    const Program *prog;
    u8            *struct_used;
    usize          struct_count;
    u8            *enum_used;
    usize          enum_count;
} HeaderDeps;

static void header_mark_type_d(HeaderDeps *hd, const Type *ty, u32 depth)
{
    if (depth > MAX_CG_DEPTH)
    {
        diag_fatal(DIAG_CODEGEN, "nesting depth limit exceeded");
    }
    if (ty == nullptr)
    {
        return;
    }
    switch (ty->kind)
    {
        case TY_STR:
            hd->need_str = true;
            return;
        case TY_VA_LIST:
            hd->need_stdarg = true;
            return;
        case TY_PTR:
        case TY_REF:
        case TY_MPTR:
            header_mark_type_d(hd, ty->base, depth + 1);
            return;
        case TY_SLICE:
        case TY_ARRAY:
            if (ty->type_id > 0 && ty->type_id <= hd->anon_cap)
            {
                if (hd->anon_used[ty->type_id])
                {
                    return;
                }
                hd->anon_used[ty->type_id] = 1;
            }
            header_mark_type_d(hd, ty->base, depth + 1);
            return;
        case TY_ERR_UNION:
            if (ty->type_id > 0 && ty->type_id <= hd->anon_cap)
            {
                if (hd->anon_used[ty->type_id])
                {
                    return;
                }
                hd->anon_used[ty->type_id] = 1;
            }
            header_mark_type_d(hd, ty->base, depth + 1);
            header_mark_type_d(hd, ty->err_ty, depth + 1);
            return;
        case TY_FN:
            if (ty->type_id > 0 && ty->type_id <= hd->anon_cap)
            {
                if (hd->anon_used[ty->type_id])
                {
                    return;
                }
                hd->anon_used[ty->type_id] = 1;
            }
            if (ty->is_variadic)
            {
                hd->need_stdarg = true;
            }
            header_mark_type_d(hd, ty->base, depth + 1);
            for (const TypeList *tp = ty->params; tp != nullptr; tp = tp->next)
            {
                header_mark_type_d(hd, tp->ty, depth + 1);
            }
            return;
        case TY_STRUCT:
        case TY_UNION:
            {
                usize idx = 0;
                for (const StructDecl *sd = hd->prog->structs; sd != nullptr;
                     sd                   = sd->next, idx++)
                {
                    if (sd->ty == ty)
                    {
                        if (idx < hd->struct_count && !hd->struct_used[idx])
                        {
                            hd->struct_used[idx] = 1;
                            for (const StructField *sf = ty->fields;
                                 sf != nullptr;
                                 sf = sf->next)
                            {
                                header_mark_type_d(hd, sf->ty, depth + 1);
                            }
                        }
                        return;
                    }
                }
                return;
            }
        case TY_ENUM:
            {
                usize idx = 0;
                for (const EnumDecl *ed = hd->prog->enums; ed != nullptr;
                     ed                 = ed->next, idx++)
                {
                    if (ed->ty == ty)
                    {
                        if (idx < hd->enum_count && !hd->enum_used[idx])
                        {
                            hd->enum_used[idx] = 1;
                            if (ed->ty != nullptr && ed->ty->base != nullptr)
                            {
                                header_mark_type_d(hd, ed->ty->base, depth + 1);
                            }
                        }
                        return;
                    }
                }
                return;
            }
        default:
            return;
    }
}

static void header_mark_type(HeaderDeps *hd, const Type *ty)
{
    header_mark_type_d(hd, ty, 0);
}

typedef struct
{
    const StructDecl **sdecls;
    usize              scount;
    const u8          *struct_used;
    u8                *struct_state;
    const u8          *anon_used;
    u8                *anon_state;
    usize              anon_cap;
} HeaderEmitCtx;

static void header_emit_fn_typedef(
    StrBuilder    *sb,
    const Type    *ty,
    HeaderEmitCtx *ctx,
    u32            depth
)
{
    if (depth > MAX_CG_DEPTH)
    {
        diag_fatal(DIAG_CODEGEN, "nesting depth limit exceeded");
    }
    if (ty == nullptr || ty->kind != TY_FN || ty->type_id == 0 ||
        ty->type_id > ctx->anon_cap || !ctx->anon_used[ty->type_id] ||
        ctx->anon_state[ty->type_id] != 0)
    {
        return;
    }
    ctx->anon_state[ty->type_id] = 1;
    header_emit_fn_typedef(sb, ty->base, ctx, depth + 1);
    for (const TypeList *p = ty->params; p != nullptr; p = p->next)
    {
        header_emit_fn_typedef(sb, p->ty, ctx, depth + 1);
    }
    sb_append_cstr(sb, "typedef ");
    gen_c_type(sb, ty->base);
    sb_append_fmt(sb, " (*%s)(", ty->c_name);
    if (ty->params == nullptr && !ty->is_variadic)
    {
        sb_append_cstr(sb, "void");
    }
    else
    {
        for (const TypeList *p = ty->params; p != nullptr; p = p->next)
        {
            if (p != ty->params)
            {
                sb_append_cstr(sb, ", ");
            }
            gen_c_type(sb, p->ty);
        }
        if (ty->is_variadic)
        {
            if (ty->params != nullptr)
            {
                sb_append_cstr(sb, ", ...");
            }
            else
            {
                sb_append_cstr(sb, "TNC_VA0_PARAM");
            }
        }
    }
    sb_append_cstr(sb, ");\n");
    ctx->anon_state[ty->type_id] = 2;
}

static void header_emit_type_def(
    StrBuilder    *sb,
    const Type    *ty,
    HeaderEmitCtx *ctx,
    u32            depth
)
{
    if (depth > MAX_CG_DEPTH)
    {
        diag_fatal(DIAG_CODEGEN, "nesting depth limit exceeded");
    }
    if (ty == nullptr)
    {
        return;
    }

    if (ty->kind == TY_ARRAY)
    {
        if (ty->type_id == 0 || ty->type_id > ctx->anon_cap ||
            !ctx->anon_used[ty->type_id] || ctx->anon_state[ty->type_id] != 0)
        {
            return;
        }
        if (ty->array_len == 0)
        {
            diag_fatal(
                DIAG_CODEGEN,
                "zero-length array types are not supported in C"
            );
        }
        ctx->anon_state[ty->type_id] = 1;
        header_emit_type_def(sb, ty->base, ctx, depth + 1);
        sb_append_fmt(sb, "struct %s {\n    ", ty->c_name);
        gen_c_type(sb, ty->base);
        sb_append_fmt(sb, " data[%zu];\n};\n\n", (size_t)ty->array_len);
        ctx->anon_state[ty->type_id] = 2;
        return;
    }

    if (ty->kind == TY_ERR_UNION)
    {
        if (ty->base == nullptr || ty->base->kind == TY_VOID ||
            ty->type_id == 0 || ty->type_id > ctx->anon_cap ||
            !ctx->anon_used[ty->type_id] || ctx->anon_state[ty->type_id] != 0)
        {
            return;
        }
        ctx->anon_state[ty->type_id] = 1;
        header_emit_type_def(sb, ty->base, ctx, depth + 1);
        header_emit_type_def(sb, ty->err_ty, ctx, depth + 1);
        sb_append_fmt(
            sb,
            "struct %s {\n    bool is_err;\n    union {\n        ",
            ty->c_name
        );
        gen_c_type(sb, ty->base);
        sb_append_cstr(sb, " ok;\n        ");
        gen_c_type(sb, ty->err_ty);
        sb_append_cstr(sb, " err;\n    };\n};\n\n");
        ctx->anon_state[ty->type_id] = 2;
        return;
    }

    if (ty->kind == TY_STRUCT || ty->kind == TY_UNION)
    {
        usize idx = ctx->scount;
        for (usize i = 0; i < ctx->scount; i++)
        {
            if (ctx->sdecls[i]->ty == ty)
            {
                idx = i;
                break;
            }
        }
        if (idx >= ctx->scount || !ctx->struct_used[idx] ||
            ctx->struct_state[idx] != 0)
        {
            return;
        }
        const StructDecl *sd = ctx->sdecls[idx];
        if (sd->is_header_extern || sd->ty == nullptr || sd->is_opaque ||
            sd->ty->is_opaque)
        {
            ctx->struct_state[idx] = 2;
            return;
        }
        ctx->struct_state[idx] = 1;

        for (const StructField *sf = sd->ty->fields; sf != nullptr;
             sf                    = sf->next)
        {
            header_emit_type_def(sb, sf->ty, ctx, depth + 1);
        }

        const char *kw        = sd->is_union ? "union " : "struct ";
        const char *scname    = sd->ty->c_name;
        const Tag  *align_tag = find_tag(sd->tags, TAG_ALIGN);
        sb_append_cstr(sb, kw);
        if (scname != nullptr)
        {
            sb_append_cstr(sb, scname);
        }
        else
        {
            gen_ident(sb, sd->name);
        }
        sb_append_cstr(sb, " {\n");
        if (sd->ty->fields == nullptr)
        {
            sb_append_cstr(sb, "    ");
            if (align_tag != nullptr && align_tag->int_val > 1)
            {
                sb_append_fmt(
                    sb,
                    "_Alignas(%llu) ",
                    (unsigned long long)align_tag->int_val
                );
            }
            sb_append_cstr(sb, "uint8_t _tnc_empty;\n");
        }
        else
        {
            bool first_field = true;
            for (const StructField *sf = sd->ty->fields; sf != nullptr;
                 sf                    = sf->next)
            {
                sb_append_cstr(sb, "    ");
                if (first_field && align_tag != nullptr &&
                    align_tag->int_val > 1)
                {
                    sb_append_fmt(
                        sb,
                        "_Alignas((%lluULL) > _Alignof(",
                        (unsigned long long)align_tag->int_val
                    );
                    gen_c_type(sb, sf->ty);
                    sb_append_fmt(
                        sb,
                        ") ? (%lluULL) : _Alignof(",
                        (unsigned long long)align_tag->int_val
                    );
                    gen_c_type(sb, sf->ty);
                    sb_append_cstr(sb, ")) ");
                }
                first_field = false;
                gen_var_decl_head(sb, sf->ty, sf->name, false, true, false);
                sb_append_cstr(sb, ";\n");
            }
        }
        sb_append_cstr(sb, "};\n");
        if (scname != nullptr && !sd->ty->is_c_struct &&
            !str_eq_cstr(sd->name, scname))
        {
            sb_append_cstr(sb, "typedef ");
            sb_append_cstr(sb, scname);
            sb_append_char(sb, ' ');
            gen_ident(sb, sd->name);
            sb_append_cstr(sb, ";\n");
        }
        sb_append_char(sb, '\n');
        ctx->struct_state[idx] = 2;
        return;
    }
}

static void header_emit_proc_proto(StrBuilder *sb, const Proc *fn)
{
    gen_c_type(sb, fn->ret_ty);
    sb_append_char(sb, ' ');
    gen_export_name(sb, fn);
    sb_append_char(sb, '(');
    if (fn->params == nullptr && !fn->is_variadic)
    {
        sb_append_cstr(sb, "void");
    }
    else
    {
        for (const Param *p = fn->params; p != nullptr; p = p->next)
        {
            if (p != fn->params)
            {
                sb_append_cstr(sb, ", ");
            }
            gen_var_decl_head(sb, p->ty, p->name, false, false, false);
        }
        if (fn->is_variadic)
        {
            if (fn->params != nullptr)
            {
                sb_append_cstr(sb, ", ...");
            }
            else
            {
                sb_append_cstr(sb, "TNC_VA0_PARAM");
            }
        }
    }
    sb_append_cstr(sb, ");\n");
}

Str codegen_emit_header(Arena *arena, const Program *prog, Str guard_name)
{
    usize struct_count = 0;
    for (const StructDecl *sd = prog->structs; sd != nullptr; sd = sd->next)
    {
        struct_count++;
    }
    usize enum_count = 0;
    for (const EnumDecl *ed = prog->enums; ed != nullptr; ed = ed->next)
    {
        enum_count++;
    }

    HeaderDeps hd = {
        .anon_cap     = prog->anon_count,
        .anon_used    = prog->anon_count > 0
                            ? arena_push_array(arena, u8, prog->anon_count + 1)
                            : nullptr,
        .prog         = prog,
        .struct_count = struct_count,
        .struct_used  = struct_count > 0
                            ? arena_push_array(arena, u8, struct_count)
                            : nullptr,
        .enum_count   = enum_count,
        .enum_used =
            enum_count > 0 ? arena_push_array(arena, u8, enum_count) : nullptr,
    };

    for (const Proc *fn = prog->procs; fn != nullptr; fn = fn->next)
    {
        if (fn->is_extern || !fn->is_exported ||
            (!fn->is_assoc && str_eq_cstr(fn->name, "main")))
        {
            continue;
        }
        if (fn->is_variadic)
        {
            hd.need_stdarg = true;
        }
        header_mark_type(&hd, fn->ret_ty);
        for (const Param *p = fn->params; p != nullptr; p = p->next)
        {
            header_mark_type(&hd, p->ty);
        }
    }

    // Build sanitized uppercase include guard: TINOC_<GUARD>_H
    StrBuilder gb = sb_init(arena);
    sb_append_cstr(&gb, "TINOC_");
    if (guard_name.len == 0)
    {
        sb_append_cstr(&gb, "LIB");
    }
    else
    {
        for (usize i = 0; i < guard_name.len; i++)
        {
            char c = guard_name.ptr[i];
            if (c >= 'a' && c <= 'z')
            {
                sb_append_char(&gb, (char)(c - 'a' + 'A'));
            }
            else if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
            {
                sb_append_char(&gb, c);
            }
            else
            {
                sb_append_char(&gb, '_');
            }
        }
    }
    sb_append_cstr(&gb, "_H");
    Str guard = sb_as_str(&gb);

    StrBuilder sb = sb_init(arena);
    sb_append_cstr(
        &sb,
        "/* Auto-generated by tinoc --emit-header. Do not edit. */\n"
    );
    sb_append_cstr(&sb, "#ifndef ");
    sb_append_str(&sb, guard);
    sb_append_cstr(&sb, "\n#define ");
    sb_append_str(&sb, guard);
    sb_append_cstr(&sb, "\n\n");
    if (hd.need_stdarg)
    {
        sb_append_cstr(&sb, "#include <stdarg.h>\n");
    }
    sb_append_cstr(&sb, "#include <stdbool.h>\n");
    sb_append_cstr(&sb, "#include <stddef.h>\n");
    sb_append_cstr(&sb, "#include <stdint.h>\n\n");
    sb_append_cstr(
        &sb,
        "#ifndef TNC_VA0_PARAM\n"
        "#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 202311L\n"
        "#define TNC_VA0_PARAM ...\n"
        "#else\n"
        "#define TNC_VA0_PARAM int _tnc_va0_unused, ...\n"
        "#endif\n"
        "#endif\n\n"
        "#ifdef __cplusplus\nextern \"C\" {\n#endif\n\n"
    );

    if (hd.need_str)
    {
        sb_append_cstr(
            &sb,
            "#ifndef TNC_STR_T_DEFINED\n"
            "#define TNC_STR_T_DEFINED\n"
            "typedef struct {\n"
            "    const uint8_t *ptr;\n"
            "    size_t len;\n"
            "} str_t;\n"
            "#endif\n\n"
        );
    }

    // Emit referenced enums
    {
        usize idx = 0;
        for (const EnumDecl *ed = prog->enums; ed != nullptr;
             ed                 = ed->next, idx++)
        {
            if (ed->ty == nullptr || ed->ty->base == nullptr ||
                !hd.enum_used[idx])
            {
                continue;
            }
            const char *ecname = ed->ty->c_name;
            sb_append_cstr(&sb, "typedef ");
            gen_c_type(&sb, ed->ty->base);
            sb_append_char(&sb, ' ');
            if (ecname != nullptr)
            {
                sb_append_cstr(&sb, ecname);
            }
            else
            {
                gen_ident(&sb, ed->name);
            }
            sb_append_cstr(&sb, ";\n");
            for (const EnumVariant *v = ed->ty->variants; v != nullptr;
                 v                    = v->next)
            {
                sb_append_cstr(&sb, "#define ");
                if (ecname != nullptr)
                {
                    sb_append_cstr(&sb, ecname);
                }
                else
                {
                    gen_ident(&sb, ed->name);
                }
                sb_append_char(&sb, '_');
                sb_append_str(&sb, v->name);
                sb_append_cstr(&sb, " ((");
                if (ecname != nullptr)
                {
                    sb_append_cstr(&sb, ecname);
                }
                else
                {
                    gen_ident(&sb, ed->name);
                }
                sb_append_char(&sb, ')');
                if (ty_is_unsigned(ed->ty->base))
                {
                    sb_append_fmt(
                        &sb,
                        "%lluULL)\n",
                        (unsigned long long)(u64)v->val
                    );
                }
                else if (v->val == INT64_MIN)
                {
                    sb_append_cstr(&sb, "(-9223372036854775807LL - 1))\n");
                }
                else
                {
                    sb_append_fmt(&sb, "%lldLL)\n", (long long)v->val);
                }
            }
            if (ecname != nullptr && !str_eq_cstr(ed->name, ecname))
            {
                sb_append_cstr(&sb, "typedef ");
                sb_append_cstr(&sb, ecname);
                sb_append_char(&sb, ' ');
                gen_ident(&sb, ed->name);
                sb_append_cstr(&sb, ";\n");
                for (const EnumVariant *v = ed->ty->variants; v != nullptr;
                     v                    = v->next)
                {
                    sb_append_cstr(&sb, "#define ");
                    gen_ident(&sb, ed->name);
                    sb_append_char(&sb, '_');
                    sb_append_str(&sb, v->name);
                    sb_append_char(&sb, ' ');
                    sb_append_cstr(&sb, ecname);
                    sb_append_char(&sb, '_');
                    sb_append_str(&sb, v->name);
                    sb_append_char(&sb, '\n');
                }
            }
            sb_append_char(&sb, '\n');
        }
    }

    // Forward declarations for referenced structs/unions
    {
        usize idx = 0;
        for (const StructDecl *sd = prog->structs; sd != nullptr;
             sd                   = sd->next, idx++)
        {
            if (sd->is_header_extern || sd->ty == nullptr ||
                !hd.struct_used[idx])
            {
                continue;
            }
            const char *kw     = sd->is_union ? "union " : "struct ";
            const char *scname = sd->ty->c_name;
            if (sd->ty->is_c_struct)
            {
                sb_append_cstr(&sb, kw);
                if (scname != nullptr)
                {
                    sb_append_cstr(&sb, scname);
                }
                else
                {
                    gen_ident(&sb, sd->name);
                }
                sb_append_cstr(&sb, ";\n");
            }
            else
            {
                sb_append_cstr(&sb, "typedef ");
                sb_append_cstr(&sb, kw);
                if (scname != nullptr)
                {
                    sb_append_cstr(&sb, scname);
                    sb_append_char(&sb, ' ');
                    sb_append_cstr(&sb, scname);
                }
                else
                {
                    gen_ident(&sb, sd->name);
                    sb_append_char(&sb, ' ');
                    gen_ident(&sb, sd->name);
                }
                sb_append_cstr(&sb, ";\n");
            }
        }
    }

    // Forward declarations for referenced error unions, arrays, and slices
    bool has_anon_fwd = false;
    for (const TypeList *tl = prog->anon_types; tl != nullptr; tl = tl->next)
    {
        const Type *t = tl->ty;
        if (t == nullptr || t->type_id == 0 || t->type_id > hd.anon_cap ||
            !hd.anon_used[t->type_id])
        {
            continue;
        }
        if (t->kind == TY_ERR_UNION)
        {
            has_anon_fwd = true;
            if (t->base == nullptr || t->base->kind == TY_VOID)
            {
                sb_append_cstr(&sb, "typedef ");
                gen_c_type(&sb, t->err_ty);
                sb_append_fmt(&sb, " %s;\n", t->c_name);
            }
            else
            {
                sb_append_fmt(
                    &sb,
                    "typedef struct %s %s;\n",
                    t->c_name,
                    t->c_name
                );
            }
        }
        else if (t->kind == TY_ARRAY || t->kind == TY_SLICE)
        {
            has_anon_fwd = true;
            sb_append_fmt(&sb, "typedef struct %s %s;\n", t->c_name, t->c_name);
        }
    }
    if (has_anon_fwd)
    {
        sb_append_char(&sb, '\n');
    }

    HeaderEmitCtx emit_ctx = {
        .sdecls =
            struct_count > 0
                ? arena_push_array(arena, const StructDecl *, struct_count)
                : nullptr,
        .scount       = struct_count,
        .struct_used  = hd.struct_used,
        .struct_state = struct_count > 0
                            ? arena_push_array(arena, u8, struct_count)
                            : nullptr,
        .anon_used    = hd.anon_used,
        .anon_state   = hd.anon_cap > 0
                            ? arena_push_array(arena, u8, hd.anon_cap + 1)
                            : nullptr,
        .anon_cap     = hd.anon_cap,
    };
    {
        usize si = 0;
        for (const StructDecl *sd = prog->structs; sd != nullptr; sd = sd->next)
        {
            emit_ctx.sdecls[si++] = sd;
        }
    }

    // Emit referenced function pointer typedefs (DFS for nested fn pointers)
    bool has_fns = false;
    for (const TypeList *tl = prog->anon_types; tl != nullptr; tl = tl->next)
    {
        const Type *t = tl->ty;
        if (t == nullptr || t->kind != TY_FN || t->type_id == 0 ||
            t->type_id > hd.anon_cap || !hd.anon_used[t->type_id] ||
            emit_ctx.anon_state[t->type_id] != 0)
        {
            continue;
        }
        has_fns = true;
        header_emit_fn_typedef(&sb, t, &emit_ctx, 0);
    }
    if (has_fns)
    {
        sb_append_char(&sb, '\n');
    }

    // Emit referenced slice definitions before struct bodies (slices only hold
    // ptrs)
    for (const TypeList *tl = prog->anon_types; tl != nullptr; tl = tl->next)
    {
        const Type *t = tl->ty;
        if (t == nullptr || t->type_id == 0 || t->type_id > hd.anon_cap ||
            !hd.anon_used[t->type_id] || t->kind != TY_SLICE)
        {
            continue;
        }
        sb_append_fmt(&sb, "struct %s {\n    ", t->c_name);
        gen_c_type(&sb, t->base);
        sb_append_cstr(
            &sb,
            t->is_mut ? " *ptr;\n    size_t len;\n};\n\n"
                      : " const *ptr;\n    size_t len;\n};\n\n"
        );
    }

    // Emit definitions for referenced structs/unions, arrays, and error unions
    // in topological dependency order so nested by-value types compile in C.
    for (usize i = 0; i < struct_count; i++)
    {
        if (hd.struct_used[i])
        {
            header_emit_type_def(&sb, emit_ctx.sdecls[i]->ty, &emit_ctx, 0);
        }
    }
    for (const TypeList *tl = prog->anon_types; tl != nullptr; tl = tl->next)
    {
        const Type *t = tl->ty;
        if (t == nullptr || t->type_id == 0 || t->type_id > hd.anon_cap ||
            !hd.anon_used[t->type_id] || emit_ctx.anon_state[t->type_id] != 0)
        {
            continue;
        }
        if (t->kind == TY_ARRAY ||
            (t->kind == TY_ERR_UNION && t->base != nullptr &&
             t->base->kind != TY_VOID))
        {
            header_emit_type_def(&sb, t, &emit_ctx, 0);
        }
    }

    // Emit all `#export` procedure prototypes
    for (const Proc *fn = prog->procs; fn != nullptr; fn = fn->next)
    {
        if (fn->is_extern || !fn->is_exported ||
            (!fn->is_assoc && str_eq_cstr(fn->name, "main")))
        {
            continue;
        }
        header_emit_proc_proto(&sb, fn);
    }

    sb_append_cstr(&sb, "\n#ifdef __cplusplus\n}\n#endif\n\n#endif /* ");
    sb_append_str(&sb, guard);
    sb_append_cstr(&sb, " */\n");
    return sb_as_str(&sb);
}

// === Modular Per-Module C11/C23 Codegen (Phase 2) ===

CodegenModularResult
codegen_modular(Arena *arena, const Program *prog, CodegenOpts opts)
{
    const_map_reset();
    g_test_mode        = opts.test_mode;
    g_modular_mode     = true;
    bool has_live_info = prog_has_live_info(prog);

    // 1. Emit shared internal header `_tnc_common.h`
    StrBuilder hsb = sb_init(arena);
    sb_append_cstr(&hsb, "#ifndef TNC_COMMON_H\n#define TNC_COMMON_H\n\n");
    emit_program_preamble(arena, &hsb, prog, opts, has_live_info);

    // Top-level globals in header:
    //   - extern globals: `extern ...;`
    //   - non-exported compile-time constexpr consts: `static const ... = ...;`
    //     (pushes const_map)
    //   - runtime and exported globals: `extern TNC_INTERNAL/TNC_EXPORT ...;`
    //     (defined in mod_globals.c)
    bool has_runtime_globals = false;
    if (prog->globals != nullptr)
    {
        for (const Node *g = prog->globals; g != nullptr; g = g->next)
        {
            if (g->is_header_extern)
            {
                continue;
            }
            bool is_exp = find_tag(g->tags, TAG_EXPORT) != nullptr ||
                          find_tag(g->tags, TAG_CNAME) != nullptr;
            if (g->is_extern)
            {
                gen_var_decl(&hsb, g, 0);
            }
            else if (!is_exp && g->is_const &&
                     type_supports_c23_constexpr(g->ty))
            {
                sb_append_cstr(&hsb, "static ");
                gen_var_decl_inline(&hsb, g, true);
                sb_append_cstr(&hsb, ";\n");
            }
            else
            {
                has_runtime_globals = true;
                sb_append_cstr(
                    &hsb,
                    is_exp ? "extern TNC_EXPORT " : "extern TNC_INTERNAL "
                );
                bool has_cname = g->c_name.len > 0;
                gen_var_decl_head(
                    &hsb,
                    g->ty,
                    has_cname ? g->c_name : g->name,
                    false,
                    g->is_mut,
                    has_cname
                );
                sb_append_cstr(&hsb, ";\n");
            }
        }
        sb_append_char(&hsb, '\n');
    }

    // Forward declarations for all live non-main procedures
    bool has_protos = false;
    for (const Proc *fn = prog->procs; fn != nullptr; fn = fn->next)
    {
        if (has_live_info && !fn->is_live)
        {
            continue;
        }
        if (!opts.test_mode && fn->is_test)
        {
            continue;
        }
        if ((fn->is_assoc || !str_eq_cstr(fn->name, "main")) &&
            !fn->is_header_extern)
        {
            gen_proc_sig(&hsb, fn);
            sb_append_cstr(&hsb, ";\n");
            has_protos = true;
        }
    }
    if (has_protos)
    {
        sb_append_char(&hsb, '\n');
    }
    sb_append_cstr(&hsb, "#endif /* TNC_COMMON_H */\n");
    Str common_h = sb_as_str(&hsb);

    // 2. Collect distinct owner_mod_id values among live non-extern procs
    usize mod_cap   = 16;
    u32  *mod_ids   = arena_push_array(arena, u32, mod_cap);
    usize mod_count = 0;

    for (const Proc *fn = prog->procs; fn != nullptr; fn = fn->next)
    {
        if (has_live_info && !fn->is_live)
        {
            continue;
        }
        if (fn->is_extern)
        {
            continue;
        }
        if (!opts.test_mode && fn->is_test)
        {
            continue;
        }
        if ((opts.test_mode || opts.lib_mode) && !fn->is_assoc &&
            str_eq_cstr(fn->name, "main"))
        {
            continue;
        }
        bool seen = false;
        for (usize i = 0; i < mod_count; i++)
        {
            if (mod_ids[i] == fn->owner_mod_id)
            {
                seen = true;
                break;
            }
        }
        if (!seen)
        {
            if (mod_count >= mod_cap)
            {
                usize new_cap = mod_cap * 2;
                u32  *next    = arena_push_array(arena, u32, new_cap);
                memcpy(next, mod_ids, mod_count * sizeof(u32));
                mod_ids = next;
                mod_cap = new_cap;
            }
            mod_ids[mod_count++] = fn->owner_mod_id;
        }
    }

    usize total_units =
        mod_count + (has_runtime_globals ? 1 : 0) + (opts.test_mode ? 1 : 0);
    CodegenUnit *units = total_units > 0
                             ? arena_push_array(arena, CodegenUnit, total_units)
                             : nullptr;
    usize        ui    = 0;

    // 3. Emit optional globals unit (`mod_globals.c`)
    if (has_runtime_globals)
    {
        StrBuilder gsb = sb_init(arena);
        sb_append_cstr(&gsb, "#include \"_tnc_common.h\"\n\n");
        for (const Node *g = prog->globals; g != nullptr; g = g->next)
        {
            if (!is_runtime_global(g))
            {
                continue;
            }
            bool is_exp = find_tag(g->tags, TAG_EXPORT) != nullptr ||
                          find_tag(g->tags, TAG_CNAME) != nullptr;
            sb_append_cstr(&gsb, is_exp ? "TNC_EXPORT " : "TNC_INTERNAL ");
            gen_var_decl_inline(&gsb, g, true);
            sb_append_cstr(&gsb, ";\n");
        }
        units[ui++] = (CodegenUnit){
            .mod_id = UINT32_MAX,
            .name   = STR_LIT("mod_globals"),
            .c_src  = sb_as_str(&gsb),
        };
    }

    // 4. Emit one .c unit per live module
    for (usize i = 0; i < mod_count; i++)
    {
        u32        mid = mod_ids[i];
        StrBuilder msb = sb_init(arena);
        sb_append_cstr(&msb, "#include \"_tnc_common.h\"\n\n");
        bool first_body = true;
        for (const Proc *fn = prog->procs; fn != nullptr; fn = fn->next)
        {
            if (has_live_info && !fn->is_live)
            {
                continue;
            }
            if (fn->is_extern)
            {
                continue;
            }
            if (!opts.test_mode && fn->is_test)
            {
                continue;
            }
            if ((opts.test_mode || opts.lib_mode) && !fn->is_assoc &&
                str_eq_cstr(fn->name, "main"))
            {
                continue;
            }
            if (fn->owner_mod_id != mid)
            {
                continue;
            }
            if (!first_body)
            {
                sb_append_char(&msb, '\n');
            }
            first_body = false;
            gen_proc(&msb, fn);
        }

        StrBuilder nb = sb_init(arena);
        sb_append_fmt(&nb, "mod_%u", (unsigned int)mid);
        units[ui++] = (CodegenUnit){
            .mod_id = mid,
            .name   = sb_as_str(&nb),
            .c_src  = sb_as_str(&msb),
        };
    }

    // 5. Emit dedicated test runner unit in modular test mode
    if (opts.test_mode)
    {
        StrBuilder tsb = sb_init(arena);
        sb_append_cstr(
            &tsb,
            "#include \"_tnc_common.h\"\n\n"
            "TNC_INTERNAL bool        g_tnc_test_active = false;\n"
            "TNC_INTERNAL const char *g_tnc_test_fail   = NULL;\n"
        );
        emit_test_harness(&tsb, prog, opts);
        units[ui++] = (CodegenUnit){
            .mod_id = UINT32_MAX - 1,
            .name   = STR_LIT("mod_test_main"),
            .c_src  = sb_as_str(&tsb),
        };
    }

    g_modular_mode = false;
    g_test_mode    = false;
    defer_free_hoists();
    const_map_reset();

    return (CodegenModularResult){
        .common_h   = common_h,
        .units      = units,
        .unit_count = ui,
    };
}
