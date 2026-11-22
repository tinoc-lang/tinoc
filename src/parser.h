#pragma once

#include "arena.h"
#include "lexer.h"
#include "type.h"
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

    // Names & storage
    ND_IDENT,    // Variable / identifier reference
    ND_VAR_DECL, // let / mut / const declaration
    ND_ASSIGN,   // Assignment statement (for now)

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
    Node    *lhs;      // Left-hand side (or target for assign)
    Node    *rhs;      // Right-hand side
    Node    *body;     // Statement list if kind == ND_BLOCK
    Node    *init;     // Initializer expression for ND_VAR_DECL

    i64  val;          // Value if kind == ND_NUM or ND_CHAR
    Str  str;          // Value if kind == ND_STR
    Str  name;         // Identifier name (ND_IDENT / ND_VAR_DECL)
    Str  annot_type;   // Explicit type annotation (empty if inferred)

    bool bool_val;     // Value if kind == ND_BOOL
    bool is_mut;       // true for `mut` declarations
    bool is_const;     // true for `const` declarations

    Type *ty;          // Resolved type (filled by semantic analysis)
    Span  span;        // Source span for diagnostics
};

typedef struct Proc Proc;

struct Proc
{
    Proc *next;     // Next procedure in translation unit
    Str   name;     // Procedure name
    Str   ret_type; // Return type name (as written)
    Type *ret_ty;   // Resolved return type (filled by sema)
    Node *body;     // ND_BLOCK body
    Span  span;     // Source span of the procedure
};

// Parses a token stream into a list of procedures allocated in `arena`.
Proc *parse(Arena *arena, Token *tok);
