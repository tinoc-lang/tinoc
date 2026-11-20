#ifndef TINOC_UNITY_BUILD
#include "parser.h"
#endif

static Node *expr(Arena *arena, Token **rest, Token *tok);
static Node *mul(Arena *arena, Token **rest, Token *tok);
static Node *primary(Arena *arena, Token **rest, Token *tok);

static Node *new_node(Arena *arena, NodeKind kind)
{
    Node *node = arena_push_array(arena, Node, 1);
    node->kind = kind;
    return node;
}

static Node *new_binary(Arena *arena, NodeKind kind, Node *lhs, Node *rhs)
{
    Node *node = new_node(arena, kind);
    node->lhs  = lhs;
    node->rhs  = rhs;
    return node;
}

static Node *new_num(Arena *arena, int val)
{
    Node *node = new_node(arena, ND_NUM);
    node->val  = val;
    return node;
}

// expr = mul ("+" mul | "-" mul)*
static Node *expr(Arena *arena, Token **rest, Token *tok)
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

// mul = primary ("*" primary | "/" primary)*
static Node *mul(Arena *arena, Token **rest, Token *tok)
{
    Node *node = primary(arena, &tok, tok);

    for (;;)
    {
        if (equal(tok, "*"))
        {
            node = new_binary(
                arena,
                ND_MUL,
                node,
                primary(arena, &tok, tok->next)
            );
            continue;
        }

        if (equal(tok, "/"))
        {
            node = new_binary(
                arena,
                ND_DIV,
                node,
                primary(arena, &tok, tok->next)
            );
            continue;
        }

        *rest = tok;
        return node;
    }
}

// primary = "(" expr ")" | num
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

    error_tok(tok, "expected an expression");
}

Node *parse(Arena *arena, Token *tok)
{
    Node *node = expr(arena, &tok, tok);
    if (tok->kind != TK_EOF)
    {
        error_tok(tok, "extra token '%.*s'", tok->len, tok->loc);
    }
    return node;
}
