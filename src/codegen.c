#ifndef TINOC_UNITY_BUILD
#include "codegen.h"
#include "lexer.h"
#include "str.h"
#endif

static void gen_expr(StrBuilder *sb, const Node *node)
{
    switch (node->kind)
    {
        case ND_NUM:
            {
                sb_append_fmt(sb, "%d", node->val);
                return;
            }
        case ND_ADD:
            {
                sb_append_char(sb, '(');
                gen_expr(sb, node->lhs);
                sb_append_cstr(sb, " + ");
                gen_expr(sb, node->rhs);
                sb_append_char(sb, ')');
                return;
            }
        case ND_SUB:
            {
                sb_append_char(sb, '(');
                gen_expr(sb, node->lhs);
                sb_append_cstr(sb, " - ");
                gen_expr(sb, node->rhs);
                sb_append_char(sb, ')');
                return;
            }
        case ND_MUL:
            {
                sb_append_char(sb, '(');
                gen_expr(sb, node->lhs);
                sb_append_cstr(sb, " * ");
                gen_expr(sb, node->rhs);
                sb_append_char(sb, ')');
                return;
            }
        case ND_DIV:
            {
                sb_append_char(sb, '(');
                gen_expr(sb, node->lhs);
                sb_append_cstr(sb, " / ");
                gen_expr(sb, node->rhs);
                sb_append_char(sb, ')');
                return;
            }
    }

    error("invalid AST node kind: %d", (int)node->kind);
}

Str codegen(Arena *arena, const Node *root)
{
    StrBuilder sb = sb_init(arena);

    sb_append_cstr(&sb, "int main(void)\n");
    sb_append_cstr(&sb, "{\n");
    sb_append_indent(&sb, 1);
    sb_append_cstr(&sb, "int result = ");
    gen_expr(&sb, root);
    sb_append_cstr(&sb, ";\n");
    sb_append_indent(&sb, 1);
    sb_append_cstr(&sb, "return result;\n");
    sb_append_cstr(&sb, "}\n");

    return sb_as_str(&sb);
}
