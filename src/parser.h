#pragma once

#include "arena.h"
#include "lexer.h"

typedef enum
{
    ND_ADD, // +
    ND_SUB, // -
    ND_MUL, // *
    ND_DIV, // /
    ND_NUM, // Integer literal
} NodeKind;

typedef struct Node Node;

struct Node
{
    NodeKind kind; // Node kind
    Node    *lhs;  // Left-hand side
    Node    *rhs;  // Right-hand side
    int      val;  // Used when kind == ND_NUM
};

// Parses a token stream into an AST allocated in `arena`.
Node *parse(Arena *arena, Token *tok);
