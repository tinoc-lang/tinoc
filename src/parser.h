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
    ND_ADDR,   // &x, &mut x, &raw x, &raw mut x

    // Literals
    ND_NUM,   // Integer literal
    ND_FLOAT, // Floating-point literal
    ND_CHAR,  // Character literal
    ND_STR,   // String literal
    ND_BOOL,  // Boolean literal (true / false)
    ND_NULL,  // nullptr

    // Postfix & builtins
    ND_FIELD,     // expr.ident
    ND_CALL,      // expr(arg1, arg2, ...)
    ND_BUILTIN,   // @prelude(...)
    ND_DEREF_PTR, // expr.*
    ND_DEREF_REF, // expr.&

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
    ND_LOOP,      // loop { ... }
    ND_FOR,       // for init; cond; step { ... }
    ND_FOR_RANGE, // for lo..hi -> cap { ... } / for lo..=hi -> cap { ... }
    ND_SWITCH,    // switch expr { arms... }
    ND_CASE,      // val1, val2 => stmt / else => stmt
    ND_BREAK,     // break;
    ND_CONTINUE,  // continue;
} NodeKind;

typedef enum
{
    ASSIGN_PLAIN = 0, // =
    ASSIGN_DEREF,     // .= (write-through for *mut T / &mut T)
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
    TYE_NAME = 0, // Primitive or named type (e.g. i32, str, void)
    TYE_PTR,      // *T or *mut T
    TYE_REF,      // &T or &mut T
} TypeExprKind;

typedef struct TypeExpr TypeExpr;

struct TypeExpr
{
    TypeExprKind kind;
    bool         is_mut; // true for *mut T / &mut T
    Str          name;   // For TYE_NAME
    TypeExpr    *inner;  // For TYE_PTR / TYE_REF
    Span         span;
};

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
    Node       *cond; // Condition for ND_IF / ND_WHILE / ND_FOR; scrutinee for
                      // ND_SWITCH
    Node *step; // Step clause for 3-clause ND_FOR (ND_ASSIGN or ND_EXPR_STMT)
    Node *then_branch; // Then block for ND_IF
    Node *else_branch; // Optional else block or chained ND_IF

    i64       val;       // Value if kind == ND_NUM or ND_CHAR
    double    fval;      // Value if kind == ND_FLOAT
    Str       str;       // Value if kind == ND_STR
    Str       name;      // Identifier / field / range capture name
    TypeExpr *type_expr; // Explicit type annotation or builtin type argument

    bool bool_val;     // Value if kind == ND_BOOL
    bool is_mut;       // true for `mut` declarations and `&mut`/`&raw mut`
    bool is_const;     // true for `const` declarations
    bool is_raw;       // true for `&raw` / `&raw mut` in ND_ADDR
    bool is_inclusive; // true for `..=` in ND_FOR_RANGE
    bool is_default;   // true for `else =>` arm in ND_CASE
    bool has_break; // true if any `break;` targets this loop (filled by sema)

    u32 break_label_id; // Non-zero when `break;` exits loop across a `switch`
                        // (filled by sema)

    Type *ty;        // Resolved type (filled by semantic analysis)
    Type *target_ty; // Explicit type argument (filled by sema for builtins)
    Span  span;      // Source span for diagnostics
    Span annot_span; // Source span of explicit type annotation or range capture
};

typedef struct Param Param;

struct Param
{
    Param    *next;
    Str       name;
    TypeExpr *type_expr;
    Type     *ty;
    Span      span;
};

typedef struct Proc Proc;

struct Proc
{
    Proc     *next;          // Next procedure in translation unit
    Str       name;          // Procedure name
    Param    *params;        // Parameter list
    TypeExpr *ret_type_expr; // Return type AST (nullptr if omitted -> void)
    Type     *ret_ty;        // Resolved return type (filled by sema)
    Node     *body;          // ND_BLOCK body
    Span      span;          // Source span of the procedure
};

typedef struct
{
    Node *globals; // Top-level `const` and `mut` declarations (ND_VAR_DECL)
    Proc *procs;   // Top-level procedure definitions
} Program;

// Parses a token stream into a Program (globals + procedures) in `arena`.
Program parse(Arena *arena, Token *tok);
