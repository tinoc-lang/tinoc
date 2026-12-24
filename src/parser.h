// parser.h — AST node kinds (`NodeKind`), `Node`, `Proc`, `Module`,
// `Program`, and parser entry points.

#pragma once

#include "arena.h"
#include "lexer.h"
#include "type.h"
#include "types.h"

typedef enum
{
    // Arithmetic & bitwise
    ND_ADD,        // +
    ND_STR_CONCAT, // ++ (compile-time string concatenation)
    ND_SUB,        // -
    ND_MUL,        // *
    ND_DIV,        // /
    ND_MOD,        // %
    ND_SHL,        // <<
    ND_SHR,        // >>
    ND_BITAND,     // &
    ND_BITXOR,     // ^
    ND_BITOR,      // |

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
    ND_NUM,        // Integer literal
    ND_FLOAT,      // Floating-point literal
    ND_CHAR,       // Character literal
    ND_STR,        // String literal
    ND_BOOL,       // Boolean literal (true / false)
    ND_NULL,       // nullptr
    ND_STRUCT_LIT, // TypeName { .f = e, ... } or .{ .f = e, ... }
    ND_FIELD_INIT, // .f = expr inside ND_STRUCT_LIT
    ND_ENUM_LIT,   // .Variant (contextual) or resolved EnumName.Variant
    ND_ARRAY_LIT,  // [e1, e2, ...]

    // Postfix & builtins
    ND_FIELD,       // expr.ident
    ND_CALL,        // expr(arg1, arg2, ...)
    ND_PACK_SPREAD, // ...args inside ND_CALL arguments
    ND_BUILTIN,     // @prelude(...)
    ND_DEREF_PTR,   // expr.*
    ND_DEREF_REF,   // expr.&
    ND_INDEX,       // expr[idx]
    ND_SLICE,       // expr[lo..hi], expr[..hi], expr[lo..], expr[..]

    // Names & storage
    ND_IDENT,       // Variable / identifier reference
    ND_GENERIC_VAL, // Compile-time generic value reference (`$N`)
    ND_TYPE_ARG,    // Explicit type argument in a generic call (`*mut Node`)
    ND_VAR_DECL,    // let / mut / const declaration
    ND_ASSIGN,      // Assignment statement

    // Statements & control flow
    ND_RETURN,    // return expr? ;
    ND_EXPR_STMT, // Expression stmt
    ND_BLOCK,     // { ... }
    ND_IF,        // if cond { ... } else ...
    ND_WHEN,      // when const_cond { ... } else when ... else ...
    ND_WHEN_FOR,  // when for iter -> item[, idx] { ... }
    ND_WHILE,     // while cond { ... }
    ND_LOOP,      // loop { ... }
    ND_FOR,       // for init; cond; step { ... }
    ND_FOR_RANGE, // for lo..hi -> cap { ... } / for lo..=hi -> cap { ... }
    ND_FOR_EACH,  // for arr_or_slice -> cap { ... }
    ND_SWITCH,    // switch expr { arms... }
    ND_CASE,      // val1, val2 => stmt / else => stmt
    ND_BREAK,     // break;
    ND_CONTINUE,  // continue;
    ND_DEFER,     // defer stmt; | defer { ... }
    ND_ERRDEFER,  // errdefer [-> e] stmt; | errdefer [-> e] { ... }
    ND_TRY,       // try expr
    ND_CATCH,     // expr catch [-> e] (fallback_expr | { ... })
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
    TYE_NAME = 0,      // Primitive or named type (e.g. i32, str, void)
    TYE_PTR,           // *T or *mut T
    TYE_MPTR,          // [*]T or [*]mut T
    TYE_REF,           // &T or &mut T
    TYE_ARRAY,         // [N]T
    TYE_SLICE,         // []T or []mut T
    TYE_ERR_UNION,     // E!T or E!void
    TYE_FN,            // proc(a: T, ...): R
    TYE_GENERIC_PARAM, // $T
    TYE_GENERIC_INST,  // Vec(i32), RingBuf(u8, 1024)
} TypeExprKind;

typedef struct GenericParam GenericParam;
typedef struct Module       Module;
typedef struct Node         Node;
typedef struct Param        Param;
typedef struct Proc         Proc;
typedef struct TypeArg      TypeArg;
typedef struct TypeExpr     TypeExpr;

struct GenericParam
{
    GenericParam *next;
    Str           name;      // Parameter name without leading '$'
    bool          is_const;  // true for `$N: Type`, false for `$T`
    TypeExpr     *type_expr; // Const type annotation (nullptr for type params)
    TypeExpr     *default_type; // Optional default type (`$T = i32`)
    Node *default_expr; // Optional default const expr (`$N: usize = 64`)
    Span  span;
};

struct TypeArg
{
    TypeArg  *next;
    TypeExpr *type_expr; // Non-null if parsed as type expression
    Node     *expr;      // Non-null if parsed as const value expression
    Span      span;
};

struct TypeExpr
{
    TypeExprKind kind;
    bool         is_mut;      // true for *mut T, [*]mut T, &mut T, []mut T
    bool         is_variadic; // true for variadic TYE_FN
    Str          mod_name;    // Optional namespace qualifier (`vec.Vec2`)
    Str          name; // For TYE_NAME / TYE_GENERIC_PARAM / TYE_GENERIC_INST
    Node        *len_expr; // Compile-time length expression for TYE_ARRAY
    TypeExpr    *err_type; // Error enum type E for TYE_ERR_UNION
    TypeExpr
            *inner; // Pointee/elem, ok type (TYE_ERR_UNION), or return (TYE_FN)
    Param   *params;    // Parameter list for TYE_FN
    TypeArg *type_args; // Generic arguments for TYE_GENERIC_INST
    Span     span;
};

typedef enum
{
    BLT_CAST = 0,         // @cast(T, expr)
    BLT_BIT_CAST,         // @bit_cast(T, expr)
    BLT_SIZE_OF,          // @size_of(T)
    BLT_ALIGN_OF,         // @align_of(T)
    BLT_MIN,              // @min(a, b)
    BLT_MAX,              // @max(a, b)
    BLT_CLAMP,            // @clamp(x, lo, hi)
    BLT_ABS,              // @abs(x)
    BLT_ASSERT,           // @assert(cond)
    BLT_ASSERT_EQ,        // @assert_eq(a, b)
    BLT_ERROR_NAME,       // @error_name(err_val) -> str
    BLT_VA_START,         // @va_start(&mut ap)
    BLT_VA_ARG,           // @va_arg(T, &mut ap) -> T
    BLT_VA_END,           // @va_end(&mut ap)
    BLT_VA_COPY,          // @va_copy(&mut dst, &mut src)
    BLT_COMPILE_ERROR,    // @compile_error("msg")
    BLT_IS_INT,           // @is_int(T) -> bool
    BLT_IS_FLOAT,         // @is_float(T) -> bool
    BLT_IS_SIGNED,        // @is_signed(T) -> bool
    BLT_IS_UNSIGNED,      // @is_unsigned(T) -> bool
    BLT_IS_BOOL,          // @is_bool(T) -> bool
    BLT_IS_POINTER,       // @is_pointer(T) -> bool
    BLT_IS_REF,           // @is_ref(T) -> bool
    BLT_IS_SLICE,         // @is_slice(T) -> bool
    BLT_IS_ARRAY,         // @is_array(T) -> bool
    BLT_IS_STRUCT,        // @is_struct(T) -> bool
    BLT_IS_UNION,         // @is_union(T) -> bool
    BLT_IS_ENUM,          // @is_enum(T) -> bool
    BLT_IS_FN,            // @is_fn(T) -> bool
    BLT_IS_VOID,          // @is_void(T) -> bool
    BLT_HAS_FIELD,        // @has_field(T, "field") -> bool
    BLT_HAS_DECL,         // @has_decl(T, "name") -> bool
    BLT_OFFSET_OF,        // @offset_of(T, "field") -> usize
    BLT_TYPE_OF,          // @type_of(expr) -> str
    BLT_COMPILE_WARN,     // @compile_warn("msg") -> void
    BLT_TYPE_NAME,        // @type_name(T) -> str
    BLT_FIELDS_OF,        // @fields_of(T) (compile-time struct field list)
    BLT_FIELD,            // @field(expr, name) (compile-time field access)
    BLT_ENUM_NAME,        // @enum_name(val) -> str
    BLT_HAS_FEATURE,      // @has_feature("name") -> bool
    BLT_TARGET_OS,        // @target_os() -> str
    BLT_TARGET_ARCH,      // @target_arch() -> str
    BLT_TARGET_PTR_WIDTH, // @target_pointer_width() -> usize
    BLT_TARGET_ENDIAN,    // @target_endian() -> str
    BLT_BUILD_PROFILE,    // @build_profile() -> str
} BuiltinKind;

// === Tags / Attributes ===
typedef enum
{
    TAG_LINK = 0, // #link "lib"
    TAG_CNAME,    // #cname "symbol"
    TAG_C_STRUCT, // #c_struct
    TAG_ALIGN,    // #align N
    TAG_EXPORT,   // #export or #export "symbol"
    TAG_TEST,     // #test or #test "label"
} TagKind;

typedef struct Tag Tag;

struct Tag
{
    Tag    *next;
    TagKind kind;
    Str     str_val; // For #link, #cname, #export
    u64     int_val; // For #align
    Span    span;
};

struct Node
{
    Tag        *tags;      // Tags on variable declarations
    Visibility  vis;       // Visibility for top-level globals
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

    i64       val;      // Value if kind == ND_NUM or ND_CHAR
    double    fval;     // Value if kind == ND_FLOAT
    Str       str;      // Value if kind == ND_STR
    Str       doc;      // Optional `///` doc comment (top-level globals)
    Str       name;     // Identifier / field / range capture name
    Str       idx_name; // Optional index capture name for ND_WHEN_FOR
    Str       c_name; // Custom C symbol from #cname / #export (filled by sema)
    TypeExpr *type_expr;      // Explicit type annotation or builtin type arg
    GenericParam *gen_params; // Optional `($T)` for generic `const` concepts

    bool bool_val;         // Value if kind == ND_BOOL
    bool is_mut;           // true for `mut` declarations and `&mut`/`&raw mut`
    bool is_const;         // true for `const` declarations
    bool is_extern;        // true for `extern` global declaration
    bool is_header_extern; // true if declared inside `extern <hdr> { ... }`
    bool is_raw;           // true for `&raw` / `&raw mut` in ND_ADDR
    bool is_rvalue_temp;   // true for synthetic ND_ADDR hoisting rvalue for &T
                           // receiver
    bool is_inclusive;     // true for `..=` in ND_FOR_RANGE
    bool is_default;       // true for `else =>` arm in ND_CASE
    bool is_exhaustive; // true if ND_SWITCH covers all cases (filled by sema)
    bool has_break; // true if any `break;` targets this loop (filled by sema)

    u32 break_label_id; // Non-zero when `break;` exits loop across a `switch`
                        // (filled by sema)

    Proc *callee;    // Resolved callee for ND_CALL (filled by sema)
    Type *ty;        // Resolved type (filled by semantic analysis)
    Type *target_ty; // Explicit type argument (filled by sema for builtins)
    Type *coerce_ty; // Target type for implicit []mut T -> []T downgrade
    Span  span;      // Source span for diagnostics
    Span annot_span; // Source span of explicit type annotation or range capture
    Span idx_span;   // Source span of optional index capture in ND_WHEN_FOR
};

struct Param
{
    Param    *next;
    Str       name;
    TypeExpr *type_expr;
    Type     *ty;
    bool      is_type_param;  // true for bare `$T` parameter
    bool      is_const_param; // true for `$N: Type` parameter
    bool      is_pack;        // true for `args: ...$Args` pack parameter
    Span      span;
};

typedef enum
{
    RECV_NONE = 0, // Free proc or associated proc (no receiver)
    RECV_VAL,      // (self: T)
    RECV_REF,      // (self: &T)
    RECV_MUT_REF,  // (self: &mut T)
    RECV_PTR,      // (self: *T)
    RECV_MUT_PTR,  // (self: *mut T)
} ReceiverKind;

struct Proc
{
    Proc      *next;           // Next procedure in translation unit
    Tag       *tags;           // Attribute tags (#export, #cname, ...)
    Visibility vis;            // Module visibility
    bool       is_exported;    // true if #export / #cname / main
    bool       is_test;        // true if #test
    bool       is_entry_mod;   // true if defined in the entry module
    bool       is_std_mod;     // true if defined in a std module (PKG_STD)
    bool       is_live;        // true if reachable (set by liveness pass)
    bool       is_generic;     // true if proc has any `$T` / `$N` generic param
    bool       is_variadic;    // true if parameter list ends with `...`
    bool       has_pack_param; // true if parameter list has `args: ...$Args`
    bool       is_extern;      // true if `extern proc`
    bool       is_header_extern; // true if inside `extern <hdr> { ... }`
    bool is_assoc; // true for associated (`Type.f`) & receiver (`(s: T) f`)
                   // procs
    ReceiverKind recv_kind;    // Receiver mode (RECV_NONE if free/associated)
    u32          owner_mod_id; // Defining module ID (for cross-module mono)
    Str          owner_name;   // Owner nominal type name (when is_assoc)
    Span         owner_span;   // Source span of owner type name
    GenericParam
             *owner_gen_params; // Optional `($T, $N: usize)` on `Type($T).foo`
    Str       doc;              // Optional `///` doc comment
    Str       name;             // Procedure name
    Str       test_name;        // Custom label from `#test "..."` (or `name`)
    Str       c_name;           // Emitted C symbol name (filled by sema)
    Param    *params;           // Parameter list
    TypeExpr *ret_type_expr;    // Return type AST (nullptr if omitted -> void)
    Type     *ret_ty;           // Resolved return type (filled by sema)
    Node     *where_clauses;    // Optional `where expr1, expr2` constraints
    Node     *body;             // ND_BLOCK body (nullptr for extern)
    Span      span;             // Source span of the procedure
};

typedef struct FieldDecl FieldDecl;

struct FieldDecl
{
    FieldDecl *next;
    Visibility vis;
    Str        doc;
    Str        name;
    TypeExpr  *type_expr;
    Span       span;
};

typedef struct StructDecl StructDecl;

struct StructDecl
{
    StructDecl   *next;
    Tag          *tags; // #c_struct, #align, ...
    Visibility    vis;
    bool          is_union;         // true for `union Name { ... }`
    bool          is_opaque;        // true for `struct Name;`
    bool          is_header_extern; // true if inside `extern <hdr> { ... }`
    Str           doc;
    Str           name;
    GenericParam *gen_params;    // Optional `($T, $N: usize)` generic params
    Node         *where_clauses; // Optional `where expr1, expr2` constraints
    FieldDecl    *fields;
    Type         *ty; // Resolved TY_STRUCT / TY_UNION (filled by sema)
    Span          span;
};

typedef struct VariantDecl VariantDecl;

struct VariantDecl
{
    VariantDecl *next;
    Str          doc;
    Str          name;
    Node        *init; // Optional explicit integer value expression
    Span         span;
};

typedef struct EnumDecl EnumDecl;

struct EnumDecl
{
    EnumDecl     *next;
    Tag          *tags;
    Visibility    vis;
    bool          is_error; // true for `enum Name : error { ... }`
    Str           doc;
    Str           name;
    GenericParam *gen_params; // Optional `($T)` generic params
    TypeExpr *backing_type;   // Optional explicit integer type (nullptr -> i32)
    Node     *where_clauses;  // Optional `where expr1, expr2` constraints
    VariantDecl *variants;
    Type        *ty; // Resolved TY_ENUM (filled by sema)
    Span         span;
};

typedef struct TypeAliasDecl TypeAliasDecl;

struct TypeAliasDecl
{
    TypeAliasDecl *next;
    Tag           *tags;
    Visibility     vis;
    Str            doc;
    Str            name;
    GenericParam  *gen_params;    // Optional `($T)` generic params
    Node          *where_clauses; // Optional `where expr1, expr2` constraints
    TypeExpr      *target;
    Span           span;
};

typedef enum
{
    IMP_NAMESPACE = 0, // import a.b; | import a.b as c;
    IMP_SELECTIVE,     // import a.b : X, y as z;
    IMP_GLOB,          // import a.b.*;
} ImportKind;

typedef struct ImportItem ImportItem;

struct ImportItem
{
    ImportItem *next;
    Str         name;  // Original symbol name in target module
    Str         alias; // Local name (same as `name` if no `as`)
    Span        span;
};

typedef struct ImportDecl ImportDecl;

struct ImportDecl
{
    ImportDecl *next;
    ImportKind  kind;
    Visibility  vis;       // VIS_PRIVATE, VIS_PKG, or VIS_PUB (re-export)
    u32         rel_depth; // 0 = root/std, 1 = `.`, 2 = `..`, ...
    Str         path;      // Dot-separated segments (e.g. "math.vec")
    Str         alias;     // Namespace binding name for IMP_NAMESPACE
    ImportItem *items;     // Selective items for IMP_SELECTIVE
    Module     *target;    // Resolved Module* (filled by module loader)
    Span        span;
};

typedef struct ExternHeader ExternHeader;

struct ExternHeader
{
    ExternHeader *next;
    Tag          *tags;         // #link tags attached to extern block
    Str           path;         // e.g. "stdio.h" or "native_gfx.h"
    bool          is_system;    // true for <...>, false for "..."
    bool          is_entry_mod; // true if declared in entry module
    bool          is_live;      // true if referenced by live code
    Span          span;
};

typedef struct ExternImport ExternImport;

struct ExternImport
{
    ExternImport *next;
    Visibility    vis;
    Str           ns_name; // Namespace identifier (e.g. `c`)
    Span          span;
};

typedef struct
{
    Str            doc; // Optional `//!` top-level/module doc comment
    ExternHeader  *extern_headers; // #include headers from extern blocks
    ExternImport  *extern_imports; // `extern import c { ... }` namespaces
    ImportDecl    *imports;        // Top-level import declarations
    TypeAliasDecl *aliases;        // Top-level `type Name = ...;` declarations
    EnumDecl      *enums;          // Top-level `enum Name { ... }` declarations
    StructDecl
             *structs; // Top-level `struct Name { ... }` (topo-sorted by sema)
    TypeList *anon_types; // Interned TY_ARRAY & TY_SLICE types (filled by sema)
    u32       anon_count; // Total interned anon type count (filled by sema)
    Node     *globals; // Top-level `const` and `mut` declarations (ND_VAR_DECL)
    Proc     *procs;   // Top-level procedure definitions
} Program;

struct Module
{
    Module     *next;
    u32         id;         // 1-based unique module ID
    PackageId   pkg;        // PKG_USER, PKG_STD, or PKG_DEP_BASE+
    const char *pkg_root;   // Package root directory for `import pkg.*`
    Str         path;       // Display path
    Str         canon_path; // Canonical path key
    Program     ast;        // Parsed declarations for this module
};

// Parses a token stream into a Program (globals + procedures) in `arena`.
Program parse(Arena *arena, Token *tok);
