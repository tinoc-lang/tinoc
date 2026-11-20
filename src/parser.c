#ifndef TINOC_UNITY_BUILD
#include "parser.h"
#include "str.h"
#endif

static Node *compound_stmt(Arena *arena, Token **rest, Token *tok);
static Node *stmt(Arena *arena, Token **rest, Token *tok);
static Node *expr(Arena *arena, Token **rest, Token *tok);
static Node *log_or(Arena *arena, Token **rest, Token *tok);
static Node *log_and(Arena *arena, Token **rest, Token *tok);
static Node *equality(Arena *arena, Token **rest, Token *tok);
static Node *relational(Arena *arena, Token **rest, Token *tok);
static Node *bit_or(Arena *arena, Token **rest, Token *tok);
static Node *bit_xor(Arena *arena, Token **rest, Token *tok);
static Node *bit_and(Arena *arena, Token **rest, Token *tok);
static Node *shift(Arena *arena, Token **rest, Token *tok);
static Node *add(Arena *arena, Token **rest, Token *tok);
static Node *mul(Arena *arena, Token **rest, Token *tok);
static Node *unary(Arena *arena, Token **rest, Token *tok);
static Node *primary(Arena *arena, Token **rest, Token *tok);

static Node *new_node(Arena *arena, NodeKind kind)
{
    Node *node = arena_push_array(arena, Node, 1);
    node->kind = kind;
    return node;
}

static Node *new_unary(Arena *arena, NodeKind kind, Node *lhs)
{
    Node *node = new_node(arena, kind);
    node->lhs  = lhs;
    return node;
}

static Node *new_binary(Arena *arena, NodeKind kind, Node *lhs, Node *rhs)
{
    Node *node = new_node(arena, kind);
    node->lhs  = lhs;
    node->rhs  = rhs;
    return node;
}

static Node *new_num(Arena *arena, i64 val)
{
    Node *node = new_node(arena, ND_NUM);
    node->val  = val;
    return node;
}

static Node *new_char(Arena *arena, i64 val)
{
    Node *node = new_node(arena, ND_CHAR);
    node->val  = val;
    return node;
}

static Node *new_str(Arena *arena, Str s)
{
    Node *node = new_node(arena, ND_STR);
    node->str  = s;
    return node;
}

static Node *new_bool(Arena *arena, bool val)
{
    Node *node     = new_node(arena, ND_BOOL);
    node->bool_val = val;
    return node;
}

static Str tok_str(const Token *tok)
{
    return (Str){ .ptr = tok->loc, .len = (usize)tok->len };
}

static Str consume_ident(Token **rest, Token *tok)
{
    if (tok->kind != TK_IDENT)
    {
        error_tok(
            tok,
            "expected an identifier, got '%.*s'",
            tok->len,
            tok->loc
        );
    }

    Str name = tok_str(tok);
    *rest    = tok->next;
    return name;
}

// compound_stmt = "{" stmt* "}"
static Node *compound_stmt(Arena *arena, Token **rest, Token *tok)
{
    tok = skip(tok, "{");

    Node  head = {};
    Node *cur  = &head;

    while (!equal(tok, "}"))
    {
        if (tok->kind == TK_EOF)
        {
            error_tok(tok, "expected '}' before end of file");
        }
        cur = cur->next = stmt(arena, &tok, tok);
    }

    Node *node = new_node(arena, ND_BLOCK);
    node->body = head.next;
    *rest      = tok->next;
    return node;
}

// stmt = "return" expr ";" | expr ";"
static Node *stmt(Arena *arena, Token **rest, Token *tok)
{
    if (equal(tok, "return"))
    {
        Node *node = new_node(arena, ND_RETURN);
        node->lhs  = expr(arena, &tok, tok->next);
        *rest      = skip(tok, ";");
        return node;
    }

    Node *node = new_unary(arena, ND_EXPR_STMT, expr(arena, &tok, tok));
    *rest      = skip(tok, ";");
    return node;
}

// expr = log_or
static Node *expr(Arena *arena, Token **rest, Token *tok)
{
    return log_or(arena, rest, tok);
}

// log_or = log_and ("or" log_and)*
static Node *log_or(Arena *arena, Token **rest, Token *tok)
{
    Node *node = log_and(arena, &tok, tok);

    for (;;)
    {
        if (equal(tok, "or"))
        {
            node = new_binary(
                arena,
                ND_LOGOR,
                node,
                log_and(arena, &tok, tok->next)
            );
            continue;
        }

        *rest = tok;
        return node;
    }
}

// log_and = equality ("and" equality)*
static Node *log_and(Arena *arena, Token **rest, Token *tok)
{
    Node *node = equality(arena, &tok, tok);

    for (;;)
    {
        if (equal(tok, "and"))
        {
            node = new_binary(
                arena,
                ND_LOGAND,
                node,
                equality(arena, &tok, tok->next)
            );
            continue;
        }

        *rest = tok;
        return node;
    }
}

// equality = relational ("==" relational | "!=" relational)*
static Node *equality(Arena *arena, Token **rest, Token *tok)
{
    Node *node = relational(arena, &tok, tok);

    for (;;)
    {
        if (equal(tok, "=="))
        {
            node = new_binary(
                arena,
                ND_EQ,
                node,
                relational(arena, &tok, tok->next)
            );
            continue;
        }

        if (equal(tok, "!="))
        {
            node = new_binary(
                arena,
                ND_NE,
                node,
                relational(arena, &tok, tok->next)
            );
            continue;
        }

        *rest = tok;
        return node;
    }
}

// relational = bit_or ("<" bit_or | "<=" bit_or | ">" bit_or | ">=" bit_or)*
static Node *relational(Arena *arena, Token **rest, Token *tok)
{
    Node *node = bit_or(arena, &tok, tok);

    for (;;)
    {
        if (equal(tok, "<"))
        {
            node =
                new_binary(arena, ND_LT, node, bit_or(arena, &tok, tok->next));
            continue;
        }

        if (equal(tok, "<="))
        {
            node =
                new_binary(arena, ND_LE, node, bit_or(arena, &tok, tok->next));
            continue;
        }

        if (equal(tok, ">"))
        {
            node =
                new_binary(arena, ND_GT, node, bit_or(arena, &tok, tok->next));
            continue;
        }

        if (equal(tok, ">="))
        {
            node =
                new_binary(arena, ND_GE, node, bit_or(arena, &tok, tok->next));
            continue;
        }

        *rest = tok;
        return node;
    }
}

// bit_or = bit_xor ("|" bit_xor)*
static Node *bit_or(Arena *arena, Token **rest, Token *tok)
{
    Node *node = bit_xor(arena, &tok, tok);

    for (;;)
    {
        if (equal(tok, "|"))
        {
            node = new_binary(
                arena,
                ND_BITOR,
                node,
                bit_xor(arena, &tok, tok->next)
            );
            continue;
        }

        *rest = tok;
        return node;
    }
}

// bit_xor = bit_and ("^" bit_and)*
static Node *bit_xor(Arena *arena, Token **rest, Token *tok)
{
    Node *node = bit_and(arena, &tok, tok);

    for (;;)
    {
        if (equal(tok, "^"))
        {
            node = new_binary(
                arena,
                ND_BITXOR,
                node,
                bit_and(arena, &tok, tok->next)
            );
            continue;
        }

        *rest = tok;
        return node;
    }
}

// bit_and = shift ("&" shift)*
static Node *bit_and(Arena *arena, Token **rest, Token *tok)
{
    Node *node = shift(arena, &tok, tok);

    for (;;)
    {
        if (equal(tok, "&"))
        {
            node = new_binary(
                arena,
                ND_BITAND,
                node,
                shift(arena, &tok, tok->next)
            );
            continue;
        }

        *rest = tok;
        return node;
    }
}

// shift = add ("<<" add | ">>" add)*
static Node *shift(Arena *arena, Token **rest, Token *tok)
{
    Node *node = add(arena, &tok, tok);

    for (;;)
    {
        if (equal(tok, "<<"))
        {
            node = new_binary(arena, ND_SHL, node, add(arena, &tok, tok->next));
            continue;
        }

        if (equal(tok, ">>"))
        {
            node = new_binary(arena, ND_SHR, node, add(arena, &tok, tok->next));
            continue;
        }

        *rest = tok;
        return node;
    }
}

// add = mul ("+" mul | "-" mul)*
static Node *add(Arena *arena, Token **rest, Token *tok)
{
    Node *node = mul(arena, &tok, tok);

    for (;;)
    {
        if (equal(tok, "+"))
        {
            node = new_binary(arena, ND_ADD, node, mul(arena, &tok, tok->next));
            continue;
        }

        if (equal(tok, "-"))
        {
            node = new_binary(arena, ND_SUB, node, mul(arena, &tok, tok->next));
            continue;
        }

        *rest = tok;
        return node;
    }
}

// mul = unary ("*" unary | "/" unary | "%" unary)*
static Node *mul(Arena *arena, Token **rest, Token *tok)
{
    Node *node = unary(arena, &tok, tok);

    for (;;)
    {
        if (equal(tok, "*"))
        {
            node =
                new_binary(arena, ND_MUL, node, unary(arena, &tok, tok->next));
            continue;
        }

        if (equal(tok, "/"))
        {
            node =
                new_binary(arena, ND_DIV, node, unary(arena, &tok, tok->next));
            continue;
        }

        if (equal(tok, "%"))
        {
            node =
                new_binary(arena, ND_MOD, node, unary(arena, &tok, tok->next));
            continue;
        }

        *rest = tok;
        return node;
    }
}

// unary = ("+" | "-" | "!" | "~") unary | primary
static Node *unary(Arena *arena, Token **rest, Token *tok)
{
    if (equal(tok, "+"))
    {
        return unary(arena, rest, tok->next);
    }

    if (equal(tok, "-"))
    {
        return new_unary(arena, ND_NEG, unary(arena, rest, tok->next));
    }

    if (equal(tok, "!"))
    {
        return new_unary(arena, ND_NOT, unary(arena, rest, tok->next));
    }

    if (equal(tok, "~"))
    {
        return new_unary(arena, ND_BITNOT, unary(arena, rest, tok->next));
    }

    return primary(arena, rest, tok);
}

// primary = "(" expr ")" | num | char | str | "true" | "false" | "nullptr"
static Node *primary(Arena *arena, Token **rest, Token *tok)
{
    if (equal(tok, "("))
    {
        Node *node = expr(arena, &tok, tok->next);
        *rest      = skip(tok, ")");
        return node;
    }

    if (tok->kind == TK_NUM)
    {
        Node *node = new_num(arena, tok->val);
        *rest      = tok->next;
        return node;
    }

    if (tok->kind == TK_CHAR)
    {
        Node *node = new_char(arena, tok->val);
        *rest      = tok->next;
        return node;
    }

    if (tok->kind == TK_STR)
    {
        Node *node = new_str(arena, tok->str);
        *rest      = tok->next;
        return node;
    }

    if (equal(tok, "true"))
    {
        Node *node = new_bool(arena, true);
        *rest      = tok->next;
        return node;
    }

    if (equal(tok, "false"))
    {
        Node *node = new_bool(arena, false);
        *rest      = tok->next;
        return node;
    }

    if (equal(tok, "nullptr"))
    {
        Node *node = new_node(arena, ND_NULL);
        *rest      = tok->next;
        return node;
    }

    error_tok(tok, "expected an expression");
}

// proc_def = "proc" ident "(" ")" (":" ident)? compound_stmt
static Proc *proc_def(Arena *arena, Token **rest, Token *tok)
{
    Token *proc_tok = tok;
    tok             = skip(tok, "proc");

    Proc *fn = arena_push_array(arena, Proc, 1);
    fn->name = consume_ident(&tok, tok);

    tok = skip(tok, "(");
    tok = skip(tok, ")");

    Token *ret_tok = proc_tok;
    if (equal(tok, ":"))
    {
        tok          = tok->next;
        ret_tok      = tok;
        fn->ret_type = consume_ident(&tok, tok);
    }
    else
    {
        fn->ret_type = STR_LIT("void");
    }

    if (str_eq_cstr(fn->name, "main") && !str_eq_cstr(fn->ret_type, "c_int") &&
        !str_eq_cstr(fn->ret_type, "i32"))
    {
        error_tok(ret_tok, "'main' must return 'c_int' or 'i32' in p1");
    }

    fn->body = compound_stmt(arena, &tok, tok);
    *rest    = tok;
    return fn;
}

Proc *parse(Arena *arena, Token *tok)
{
    Proc  head = {};
    Proc *cur  = &head;

    while (tok->kind != TK_EOF)
    {
        cur = cur->next = proc_def(arena, &tok, tok);
    }

    return head.next;
}
