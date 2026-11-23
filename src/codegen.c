#ifndef TINOC_UNITY_BUILD
#include "codegen.h"
#include "diag.h"
#include "lexer.h"
#include "str.h"
#include "type.h"
#endif

#include <stdio.h>
#include <string.h>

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
        default:
            return STR_LIT("int");
    }
}

static Str map_c_type(Str tinoc_type)
{
    Type *ty = ty_from_name(tinoc_type);
    if (ty != nullptr)
    {
        return map_c_type_from_ty(ty);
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

static void gen_expr_opt(StrBuilder *sb, const Node *node, bool parens);

static void gen_expr(StrBuilder *sb, const Node *node)
{
    gen_expr_opt(sb, node, true);
}

static void gen_expr_top(StrBuilder *sb, const Node *node)
{
    gen_expr_opt(sb, node, false);
}

static void gen_expr_opt(StrBuilder *sb, const Node *node, bool parens)
{
    switch (node->kind)
    {
        case ND_NUM:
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
                        sb_append_fmt(sb, "%lldLL", (long long)node->val);
                        return;
                    }
                }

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
        case ND_FLOAT:
            {
                char buf[64] = {};
                (void)snprintf(buf, sizeof(buf), "%.17g", node->fval);
                sb_append_cstr(sb, buf);
                if (strchr(buf, '.') == nullptr &&
                    strchr(buf, 'e') == nullptr && strchr(buf, 'E') == nullptr)
                {
                    sb_append_cstr(sb, ".0");
                }
                if (node->ty != nullptr && node->ty->kind == TY_F32)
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
                sb_append_cstr(sb, "(str_t){ .ptr = (const uint8_t *)");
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
                sb_append_cstr(sb, "nullptr");
                return;
            }
        case ND_IDENT:
            {
                sb_append_str(sb, node->name);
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
                if (parens)
                {
                    sb_append_char(sb, '(');
                }
                sb_append_char(sb, '-');
                gen_expr(sb, node->lhs);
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
                gen_expr(sb, node->lhs);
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
                sb_append_char(sb, '~');
                gen_expr(sb, node->lhs);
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
                gen_expr(sb, node->lhs);
                sb_append_cstr(sb, op);
                gen_expr(sb, node->rhs);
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
                const char *op = binary_op_str(node->kind);
                if (parens)
                {
                    sb_append_char(sb, '(');
                }
                gen_expr(sb, node->lhs);
                sb_append_cstr(sb, op);
                gen_expr(sb, node->rhs);
                if (parens)
                {
                    sb_append_char(sb, ')');
                }
                return;
            }
        case ND_FIELD:
            {
                gen_expr(sb, node->lhs);
                sb_append_char(sb, '.');
                sb_append_str(sb, node->name);
                return;
            }
        case ND_CALL:
            {
                gen_expr(sb, node->lhs);
                sb_append_char(sb, '(');
                for (const Node *a = node->args; a != nullptr; a = a->next)
                {
                    if (a != node->args)
                    {
                        sb_append_cstr(sb, ", ");
                    }
                    gen_expr_top(sb, a);
                }
                sb_append_char(sb, ')');
                return;
            }
        case ND_VAR_DECL:
        case ND_ASSIGN:
        case ND_RETURN:
        case ND_EXPR_STMT:
        case ND_BLOCK:
        case ND_IF:
        case ND_WHILE:
        case ND_BREAK:
        case ND_CONTINUE:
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
            return true;
        default:
            return false;
    }
}

static void gen_var_decl_head(
    StrBuilder *sb,
    const Type *ty,
    Str         name,
    bool        is_const,
    bool        is_mut
)
{
    bool is_ptr = ty != nullptr && (ty->kind == TY_NULL || ty->kind == TY_CSTR);

    Str c_ty = map_c_type_from_ty(ty);

    if (is_const && type_supports_c23_constexpr(ty))
    {
        sb_append_cstr(sb, "constexpr ");
        sb_append_str(sb, c_ty);
        if (!is_ptr)
        {
            sb_append_char(sb, ' ');
        }
        sb_append_str(sb, name);
        return;
    }

    bool emit_const = is_const || !is_mut;
    if (is_ptr)
    {
        sb_append_str(sb, c_ty);
        if (emit_const)
        {
            sb_append_cstr(sb, "const ");
        }
        sb_append_str(sb, name);
    }
    else
    {
        if (emit_const)
        {
            sb_append_cstr(sb, "const ");
        }
        sb_append_str(sb, c_ty);
        sb_append_char(sb, ' ');
        sb_append_str(sb, name);
    }
}

static void gen_stmt(StrBuilder *sb, const Node *node, u32 indent);

static void gen_block_body(StrBuilder *sb, const Node *block, u32 indent)
{
    for (const Node *s = block->body; s != nullptr; s = s->next)
    {
        gen_stmt(sb, s, indent);
    }
}

static void gen_var_decl(StrBuilder *sb, const Node *node, u32 indent)
{
    sb_append_indent(sb, indent);
    gen_var_decl_head(sb, node->ty, node->name, node->is_const, node->is_mut);
    sb_append_cstr(sb, " = ");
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
            gen_expr_top(sb, node->init);
        }
    }
    else
    {
        sb_append_cstr(sb, "{0}");
    }
    sb_append_cstr(sb, ";\n");
}

static void gen_stmt(StrBuilder *sb, const Node *node, u32 indent)
{
    switch (node->kind)
    {
        case ND_VAR_DECL:
            {
                gen_var_decl(sb, node, indent);
                return;
            }
        case ND_ASSIGN:
            {
                sb_append_indent(sb, indent);
                gen_expr_top(sb, node->lhs);
                sb_append_cstr(sb, assign_op_str(node->assign_op));
                gen_expr_top(sb, node->rhs);
                sb_append_cstr(sb, ";\n");
                return;
            }
        case ND_RETURN:
            {
                sb_append_indent(sb, indent);
                if (node->lhs != nullptr)
                {
                    sb_append_cstr(sb, "return ");
                    gen_expr_top(sb, node->lhs);
                    sb_append_cstr(sb, ";\n");
                }
                else
                {
                    sb_append_cstr(sb, "return;\n");
                }
                return;
            }
        case ND_EXPR_STMT:
            {
                sb_append_indent(sb, indent);
                gen_expr_top(sb, node->lhs);
                sb_append_cstr(sb, ";\n");
                return;
            }
        case ND_BLOCK:
            {
                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "{\n");
                gen_block_body(sb, node, indent + 1);
                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "}\n");
                return;
            }
        case ND_IF:
            {
                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "if (");
                gen_expr_top(sb, node->cond);
                sb_append_cstr(sb, ")\n");
                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "{\n");
                gen_block_body(sb, node->then_branch, indent + 1);
                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "}\n");

                const Node *cur_else = node->else_branch;
                while (cur_else != nullptr)
                {
                    if (cur_else->kind == ND_IF)
                    {
                        sb_append_indent(sb, indent);
                        sb_append_cstr(sb, "else if (");
                        gen_expr_top(sb, cur_else->cond);
                        sb_append_cstr(sb, ")\n");
                        sb_append_indent(sb, indent);
                        sb_append_cstr(sb, "{\n");
                        gen_block_body(sb, cur_else->then_branch, indent + 1);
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
                        gen_block_body(sb, cur_else, indent + 1);
                        sb_append_indent(sb, indent);
                        sb_append_cstr(sb, "}\n");
                        break;
                    }
                }
                return;
            }
        case ND_WHILE:
            {
                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "while (");
                gen_expr_top(sb, node->cond);
                sb_append_cstr(sb, ")\n");
                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "{\n");
                gen_block_body(sb, node->body, indent + 1);
                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "}\n");
                return;
            }
        case ND_BREAK:
            {
                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "break;\n");
                return;
            }
        case ND_CONTINUE:
            {
                sb_append_indent(sb, indent);
                sb_append_cstr(sb, "continue;\n");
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

static void gen_proc_sig(StrBuilder *sb, const Proc *fn)
{
    Str c_ret;
    if (str_eq_cstr(fn->name, "main"))
    {
        c_ret = STR_LIT("int");
    }
    else if (fn->ret_ty != nullptr)
    {
        c_ret = map_c_type_from_ty(fn->ret_ty);
    }
    else
    {
        c_ret = map_c_type(fn->ret_type);
    }

    sb_append_str(sb, c_ret);
    sb_append_char(sb, ' ');
    sb_append_str(sb, fn->name);
    sb_append_char(sb, '(');

    if (fn->params == nullptr)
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
            gen_var_decl_head(sb, p->ty, p->name, false, false);
        }
    }

    sb_append_char(sb, ')');
}

static void gen_proc(StrBuilder *sb, const Proc *fn)
{
    gen_proc_sig(sb, fn);
    sb_append_cstr(sb, "\n{\n");
    gen_block_body(sb, fn->body, 1);
    sb_append_cstr(sb, "}\n");
}

Str codegen(Arena *arena, const Program *prog)
{
    StrBuilder sb = sb_init(arena);
    sb_append_cstr(&sb, "#include <stdbool.h>\n");
    sb_append_cstr(&sb, "#include <stddef.h>\n");
    sb_append_cstr(&sb, "#include <stdint.h>\n");
    sb_append_cstr(&sb, "#include <string.h>\n\n");
    sb_append_cstr(&sb, "typedef struct {\n");
    sb_append_cstr(&sb, "    const uint8_t *ptr;\n");
    sb_append_cstr(&sb, "    size_t len;\n");
    sb_append_cstr(&sb, "} str_t;\n\n");
    sb_append_cstr(
        &sb,
        "[[maybe_unused]] static inline bool tinoc_str_eq(str_t a, str_t b)\n"
    );

    sb_append_cstr(&sb, "{\n");
    sb_append_cstr(
        &sb,
        "    return a.len == b.len && (a.len == 0 || memcmp(a.ptr, b.ptr, "
        "a.len) == 0);\n"
    );
    sb_append_cstr(&sb, "}\n\n");

    // Top-level globals (already topologically sorted by sema)
    if (prog->globals != nullptr)
    {
        for (const Node *g = prog->globals; g != nullptr; g = g->next)
        {
            gen_var_decl(&sb, g, 0);
        }
        sb_append_char(&sb, '\n');
    }

    // Forward declarations for non-main procedures
    bool has_protos = false;
    for (const Proc *fn = prog->procs; fn != nullptr; fn = fn->next)
    {
        if (!str_eq_cstr(fn->name, "main"))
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

    for (const Proc *fn = prog->procs; fn != nullptr; fn = fn->next)
    {
        if (fn != prog->procs)
        {
            sb_append_char(&sb, '\n');
        }
        gen_proc(&sb, fn);
    }

    return sb_as_str(&sb);
}
