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
    ND_POS,    // +x
    ND_NEG,    // -x
    ND_NOT,    // !x
    ND_BITNOT, // ~x

    // Literals
    ND_NUM,   // Integer literal
    ND_FLOAT, // Floating-point literal
    ND_CHAR,  // Character literal
    ND_STR,   // String literal
    ND_BOOL,  // Boolean literal (true / false)
    ND_NULL,  // nullptr

    // Postfix & builtins
    ND_FIELD,   // expr.ident
    ND_CALL,    // expr(arg1, arg2, ...)
    ND_BUILTIN, // @prelude(...)

    // Names & storage
    ND_IDENT,    // Variable / identifier reference
    ND_VAR_DECL, // let / mut / const declaration
    ND_ASSIGN,   // Assignment statement

    // Statements & control flow
    ND_RETURN,    // return expr? ;
    ND_EXPR_STMT, // Expression stmt
    ND_BLOCK,     // { ... }
    ND_IF,        // if cond { ... } else ...
    ND_WHILE,     // while cond { ... }
    ND_BREAK,     // break;
    ND_CONTINUE,  // continue;
} NodeKind;

typedef enum
{
    ASSIGN_PLAIN = 0, // =
    ASSIGN_ADD,       // +=
    ASSIGN_SUB,       // -=
    ASSIGN_MUL,       // *=
    ASSIGN_DIV,       // /=
    ASSIGN_MOD,       // %=
    ASSIGN_SHL,       // <<=
    ASSIGN_SHR,       // >>=
    ASSIGN_BITAND,    // &=
    ASSIGN_BITXOR,    // ^=
    ASSIGN_BITOR,     // |=
} AssignOp;

typedef enum
{
    BLT_CAST = 0, // @cast(T, expr)
    BLT_BIT_CAST, // @bit_cast(T, expr)
    BLT_SIZE_OF,  // @size_of(T)
    BLT_ALIGN_OF, // @align_of(T)
    BLT_MIN,      // @min(a, b)
    BLT_MAX,      // @max(a, b)
    BLT_CLAMP,    // @clamp(x, lo, hi)
    BLT_ABS,      // @abs(x)
    BLT_ASSERT,   // @assert(cond)
} BuiltinKind;

typedef struct Node Node;

struct Node
{
    NodeKind    kind;      // Node kind
    AssignOp    assign_op; // Operator kind for ND_ASSIGN
    BuiltinKind builtin;   // Builtin kind for ND_BUILTIN
    Node       *next;      // Next statement in block or next arg in call
    Node       *lhs;       // Left-hand side / target / callee / object
    Node       *rhs;       // Right-hand side
    Node       *body;      // Statement list (ND_BLOCK) or loop body (ND_WHILE)
    Node       *init;      // Initializer expression for ND_VAR_DECL
    Node       *args;      // Argument list for ND_CALL
    Node       *cond;      // Condition expression for ND_IF / ND_WHILE
    Node       *then_branch; // Then block for ND_IF
    Node       *else_branch; // Optional else block or chained ND_IF

    i64    val;  // Value if kind == ND_NUM or ND_CHAR
    double fval; // Value if kind == ND_FLOAT
    Str    str;  // Value if kind == ND_STR
    Str    name; // Identifier / field name (ND_IDENT, ND_VAR_DECL, ND_FIELD)
    Str    annot_type; // Explicit type annotation (empty if inferred)

    bool bool_val; // Value if kind == ND_BOOL
    bool is_mut;   // true for `mut` declarations
    bool is_const; // true for `const` declarations

    Type *ty;         // Resolved type (filled by semantic analysis)
    Type *target_ty;  // Explicit type argument (filled by sema for builtins)
    Span  span;       // Source span for diagnostics
    Span  annot_span; // Source span of explicit type annotation (if any)
};

typedef struct Param Param;

struct Param
{
    Param *next;
    Str    name;
    Str    type_name;
    Type  *ty;
    Span   span;
};

typedef struct Proc Proc;

struct Proc
{
    Proc  *next;     // Next procedure in translation unit
    Str    name;     // Procedure name
    Param *params;   // Parameter list
    Str    ret_type; // Return type name (as written)
    Type  *ret_ty;   // Resolved return type (filled by sema)
    Node  *body;     // ND_BLOCK body
    Span   span;     // Source span of the procedure
};

typedef struct
{
    Node *globals; // Top-level `const` and `mut` declarations (ND_VAR_DECL)
    Proc *procs;   // Top-level procedure definitions
} Program;

// Parses a token stream into a Program (globals + procedures) in `arena`.
Program parse(Arena *arena, Token *tok);
