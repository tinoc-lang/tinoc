#pragma once

#include "arena.h"
#include "lexer.h"
#include "types.h"

typedef enum
{
    // Arithmetic & bitwise
    ND_ADD,    // +
    ND_SUB,    // -
    ND_MUL,    // *
    ND_DIV,    // /
    ND_MOD,    // %
    ND_SHL,    // <<
    ND_SHR,    // >>
    ND_BITAND, // &
    ND_BITXOR, // ^
    ND_BITOR,  // |

    // Comparisons & logical
    ND_EQ,     // ==
    ND_NE,     // !=
    ND_LT,     // <
    ND_LE,     // <=
    ND_GT,     // >
    ND_GE,     // >=
    ND_LOGAND, // and
    ND_LOGOR,  // or

    // Unary
    ND_NEG,    // -x
    ND_NOT,    // !x
    ND_BITNOT, // ~x

    // Literals
    ND_NUM,  // Integer literal
    ND_CHAR, // Character literal
    ND_STR,  // String literal
    ND_BOOL, // Boolean literal (true / false)
    ND_NULL, // nullptr

    // Statements
    ND_RETURN,    // return stmt
    ND_EXPR_STMT, // Expression stmt
    ND_BLOCK,     // { ... }
} NodeKind;

typedef struct Node Node;

struct Node
{
    NodeKind kind;     // Node kind
    Node    *next;     // Next statement in block
    Node    *lhs;      // Left-hand side
    Node    *rhs;      // Right-hand side
    Node    *body;     // Statement list if kind == ND_BLOCK
    i64      val;      // Value if kind == ND_NUM or ND_CHAR
    Str      str;      // Value if kind == ND_STR
    bool     bool_val; // Value if kind == ND_BOOL
};

typedef struct Proc Proc;

struct Proc
{
    Proc *next;     // Next procedure in translation unit
    Str   name;     // Procedure name
    Str   ret_type; // Return type name
    Node *body;     // ND_BLOCK body
};

// Parses a token stream into a list of procedures allocated in `arena`.
Proc *parse(Arena *arena, Token *tok);
