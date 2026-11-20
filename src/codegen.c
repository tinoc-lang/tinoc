#ifndef TINOC_UNITY_BUILD
#include "codegen.h"
#include "diag.h"
#include "lexer.h"
#include "str.h"
#endif

static Str map_c_type(Str tinoc_type)
{
    if (str_eq_cstr(tinoc_type, "c_int") || str_eq_cstr(tinoc_type, "i32"))
    {
        return STR_LIT("int");
    }

    if (str_eq_cstr(tinoc_type, "i64"))
    {
        return STR_LIT("long long");
    }

    if (str_eq_cstr(tinoc_type, "u8"))
    {
        return STR_LIT("unsigned char");
    }

    if (str_eq_cstr(tinoc_type, "u32"))
    {
        return STR_LIT("unsigned int");
    }

    if (str_eq_cstr(tinoc_type, "u64"))
    {
        return STR_LIT("unsigned long long");
    }

    if (str_eq_cstr(tinoc_type, "bool"))
    {
        return STR_LIT("_Bool");
    }

    return tinoc_type;
}

static void gen_char_lit(StrBuilder *sb, u8 ch)
{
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

static void gen_expr(StrBuilder *sb, const Node *node)
{
    switch (node->kind)
    {
        case ND_NUM:
            {
                if (node->val >= 0 && node->val <= 2147483647LL)
                {
                    sb_append_fmt(sb, "%lld", (long long)node->val);
                }
                else
                {
                    sb_append_fmt(sb, "%lldLL", (long long)node->val);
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
                sb_append_escaped_cstr(sb, node->str);
                return;
            }
        case ND_BOOL:
            {
                sb_append_cstr(sb, node->bool_val ? "true" : "false");
                return;
            }
        case ND_NULL:
            {
                sb_append_cstr(sb, "nullptr");
                return;
            }
        case ND_NEG:
            {
                sb_append_cstr(sb, "(-");
                gen_expr(sb, node->lhs);
                sb_append_char(sb, ')');
                return;
            }
        case ND_NOT:
            {
                sb_append_cstr(sb, "(!");
                gen_expr(sb, node->lhs);
                sb_append_char(sb, ')');
                return;
            }
        case ND_BITNOT:
            {
                sb_append_cstr(sb, "(~");
                gen_expr(sb, node->lhs);
                sb_append_char(sb, ')');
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
        case ND_EQ:
        case ND_NE:
        case ND_LOGAND:
        case ND_LOGOR:
            {
                const char *op = binary_op_str(node->kind);
                sb_append_char(sb, '(');
                gen_expr(sb, node->lhs);
                sb_append_cstr(sb, op);
                gen_expr(sb, node->rhs);
                sb_append_char(sb, ')');
                return;
            }
        case ND_RETURN:
        case ND_EXPR_STMT:
        case ND_BLOCK:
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

static void gen_stmt(StrBuilder *sb, const Node *node, u32 indent)
{
    switch (node->kind)
    {
        case ND_RETURN:
            {
                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "return ");
                gen_expr(sb, node->lhs);
                sb_append_cstr(sb, ";\n");
                return;
            }
        case ND_EXPR_STMT:
            {
                sb_append_indent(sb, indent);
                gen_expr(sb, node->lhs);
                sb_append_cstr(sb, ";\n");
                return;
            }
        case ND_BLOCK:
            {
                for (const Node *s = node->body; s != nullptr; s = s->next)
                {
                    gen_stmt(sb, s, indent);
                }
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

static void gen_proc(StrBuilder *sb, const Proc *fn)
{
    Str c_ret = str_eq_cstr(fn->name, "main") ? STR_LIT("int")
                                              : map_c_type(fn->ret_type);

    sb_append_str(sb, c_ret);
    sb_append_char(sb, ' ');
    sb_append_str(sb, fn->name);
    sb_append_cstr(sb, "(void)\n{\n");
    gen_stmt(sb, fn->body, 1);
    sb_append_cstr(sb, "}\n");
}

Str codegen(Arena *arena, const Proc *procs)
{
    StrBuilder sb = sb_init(arena);

    for (const Proc *fn = procs; fn != nullptr; fn = fn->next)
    {
        if (fn != procs)
        {
            sb_append_char(&sb, '\n');
        }
        gen_proc(&sb, fn);
    }

    return sb_as_str(&sb);
}
