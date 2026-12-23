// type.h — Tinoc type representation (`Type`), primitive singletons,
// compound types (arrays, slices, pointers, structs, enums, error unions),
// and ABI size/alignment helpers.

#pragma once

#include "arena.h"
#include "types.h"

// === primitive & built-in type kinds ===

typedef enum
{
    TY_VOID = 0,
    TY_BOOL,
    TY_CHAR,

    // Signed integers
    TY_I8,
    TY_I16,
    TY_I32,
    TY_I64,
    TY_ISIZE,

    // Unsigned integers
    TY_U8,
    TY_U16,
    TY_U32,
    TY_U64,
    TY_USIZE,

    // Floating-point
    TY_F32,
    TY_F64,

    // Strings & null
    TY_STR,  // Immutable UTF-8 view: { const uint8_t *ptr; size_t len; }
    TY_CSTR, // Null-terminated C string: const char *
    TY_NULL, // nullptr literal

    // Compound & user-defined types
    TY_PTR,       // Raw nullable pointer: *T or *mut T
    TY_MPTR,      // C multi-pointer: [*]T or [*]mut T
    TY_REF,       // Non-null reference: &T or &mut T
    TY_ARRAY,     // Fixed-size value array: [N]T
    TY_SLICE,     // Fat pointer slice: []T or []mut T
    TY_STRUCT,    // User-defined value struct (or opaque C struct)
    TY_UNION,     // C-ABI union
    TY_ENUM,      // User-defined integer-backed enum
    TY_ERR_UNION, // Error union: E!T or E!void (err_ty = E, base = T)
    TY_FN,        // Non-capturing C function pointer: proc(...): R
    TY_VA_LIST,   // C23 <stdarg.h> va_list
    TY_C_RAW,     // Untyped C expression from `extern import`

    TY_ERROR, // Error recovery
    TY_COUNT,
} TypeKind;

typedef enum
{
    VIS_PRIVATE = 0, // Module-private (default)
    VIS_PKG,         // Package-visible (`pkg`)
    VIS_PUB,         // Public (`pub`)
} Visibility;

// Unique package ID per compilation unit:
//   0 = root user package, 1 = stdlib (`-std=`), 2+ = each distinct dependency.
typedef u32 PackageId;
#define PKG_USER     ((PackageId)0)
#define PKG_STD      ((PackageId)1)
#define PKG_DEP_BASE ((PackageId)2)

typedef struct Type        Type;
typedef struct StructField StructField;
typedef struct EnumVariant EnumVariant;

struct StructField
{
    StructField *next;
    Visibility   vis;
    Str          name;
    Type        *ty;
};

struct EnumVariant
{
    EnumVariant *next;
    Str          name;
    i64          val;
};

struct Type
{
    TypeKind  kind;
    bool      is_mut;  // true for *mut T, [*]mut T, &mut T, []mut T
    bool      has_ref; // true if TY_STRUCT/TY_ARRAY transitively contains &T
    bool      is_c_struct;      // true if TY_STRUCT/TY_UNION has #c_struct
    bool      is_opaque;        // true for opaque `struct FILE;`
    bool      is_variadic;      // true for variadic TY_FN
    bool      is_error;         // true for `enum E : error`
    usize     array_len;        // Element count for TY_ARRAY
    usize     align_override;   // Explicit #align N for TY_STRUCT/TY_UNION
    usize     cached_size;      // Memoized ty_size() for TY_STRUCT/TY_UNION
    usize     cached_align;     // Memoized ty_align() for TY_STRUCT/TY_UNION
    bool      layout_cached;    // true once cached_size/cached_align are valid
    bool      fields_resolved;  // true once struct/union fields are resolved
    bool      fields_resolving; // cycle guard during on-demand field resolution
    u32       type_id;          // Canonical ID for interned array/slice/fn
    u32       owner_mod_id;     // Defining module ID for nominal types
    PackageId owner_pkg;        // Defining package for nominal types
    Type *base; // Pointee/elem, backing int (TY_ENUM), ok type (TY_ERR_UNION),
                // or return (TY_FN)
    Type            *err_ty;     // Error enum type E for TY_ERR_UNION
    Type            *ro_pair;    // Non-null on []mut T when downgraded to []T
    const char      *name;       // Cached printable Tinoc name
    const char      *c_name;     // Canonical C23 typedef/tag name
    StructField     *fields;     // Field list for TY_STRUCT / TY_UNION
    EnumVariant     *variants;   // Variant list for TY_ENUM
    struct TypeList *params;     // Parameter types for TY_FN
    const void      *gen_origin; // Generic template TypeEntry* (if mono)
    Type           **gen_type_args;    // Bound concrete type args (if mono)
    i64             *gen_const_args;   // Bound concrete const args (if mono)
    bool            *gen_arg_is_const; // Per-arg kind flags (if mono)
    usize            gen_arg_count;    // Number of bound generic args
};

typedef struct TypeList TypeList;

struct TypeList
{
    TypeList *next;
    Type     *ty;
};

// === singleton types (immutable, process-wide) ===

extern Type ty_void;
extern Type ty_bool;
extern Type ty_char;
extern Type ty_i8;
extern Type ty_i16;
extern Type ty_i32;
extern Type ty_i64;
extern Type ty_isize;
extern Type ty_u8;
extern Type ty_u16;
extern Type ty_u32;
extern Type ty_u64;
extern Type ty_usize;
extern Type ty_f32;
extern Type ty_f64;
extern Type ty_str;
extern Type ty_cstr;
extern Type ty_null;
extern Type ty_va_list;
extern Type ty_c_raw;
extern Type ty_error;

// === classification helpers ===

NODISCARD static inline bool ty_is_integer(const Type *ty)
{
    if (ty == nullptr)
    {
        return false;
    }

    switch (ty->kind)
    {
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
            return true;
        default:
            return false;
    }
}

NODISCARD static inline bool ty_is_float(const Type *ty)
{
    if (ty == nullptr)
    {
        return false;
    }

    return ty->kind == TY_F32 || ty->kind == TY_F64;
}

NODISCARD static inline bool ty_is_numeric(const Type *ty)
{
    return ty_is_integer(ty) || ty_is_float(ty);
}

NODISCARD static inline bool ty_is_signed(const Type *ty)
{
    if (ty == nullptr)
    {
        return false;
    }

    switch (ty->kind)
    {
        case TY_I8:
        case TY_I16:
        case TY_I32:
        case TY_I64:
        case TY_ISIZE:
            return true;
        default:
            return false;
    }
}

NODISCARD static inline bool ty_is_unsigned(const Type *ty)
{
    if (ty == nullptr)
    {
        return false;
    }

    switch (ty->kind)
    {
        case TY_CHAR:
        case TY_U8:
        case TY_U16:
        case TY_U32:
        case TY_U64:
        case TY_USIZE:
            return true;
        default:
            return false;
    }
}

NODISCARD static inline bool ty_is_ptr(const Type *ty)
{
    return ty != nullptr && ty->kind == TY_PTR;
}

NODISCARD static inline bool ty_is_mptr(const Type *ty)
{
    return ty != nullptr && ty->kind == TY_MPTR;
}

NODISCARD static inline bool ty_is_any_ptr(const Type *ty)
{
    return ty_is_ptr(ty) || ty_is_mptr(ty);
}

NODISCARD static inline bool ty_is_ref(const Type *ty)
{
    return ty != nullptr && ty->kind == TY_REF;
}

NODISCARD static inline bool ty_is_ptr_or_ref(const Type *ty)
{
    return ty_is_ptr(ty) || ty_is_mptr(ty) || ty_is_ref(ty);
}

NODISCARD static inline bool ty_is_struct(const Type *ty)
{
    return ty != nullptr && ty->kind == TY_STRUCT;
}

NODISCARD static inline bool ty_is_union(const Type *ty)
{
    return ty != nullptr && ty->kind == TY_UNION;
}

NODISCARD static inline bool ty_is_enum(const Type *ty)
{
    return ty != nullptr && ty->kind == TY_ENUM;
}

NODISCARD static inline bool ty_is_error_enum(const Type *ty)
{
    return ty != nullptr && ty->kind == TY_ENUM && ty->is_error;
}

NODISCARD static inline bool ty_is_err_union(const Type *ty)
{
    return ty != nullptr && ty->kind == TY_ERR_UNION;
}

NODISCARD static inline bool ty_is_fn(const Type *ty)
{
    return ty != nullptr && ty->kind == TY_FN;
}

NODISCARD static inline bool ty_is_array(const Type *ty)
{
    return ty != nullptr && ty->kind == TY_ARRAY;
}

NODISCARD static inline bool ty_is_slice(const Type *ty)
{
    return ty != nullptr && ty->kind == TY_SLICE;
}

enum
{
    TY_MAX_DEPTH = 128,
};

NODISCARD static inline bool
ty_eq_depth(const Type *a, const Type *b, u32 depth)
{
    if (a == nullptr || b == nullptr || depth >= TY_MAX_DEPTH)
    {
        return false;
    }
    if (a->kind != b->kind)
    {
        return false;
    }
    if (a->kind == TY_STRUCT || a->kind == TY_UNION || a->kind == TY_ENUM)
    {
        return a == b;
    }
    if (a->kind == TY_PTR || a->kind == TY_MPTR || a->kind == TY_REF ||
        a->kind == TY_SLICE)
    {
        return a->is_mut == b->is_mut &&
               ty_eq_depth(a->base, b->base, depth + 1);
    }
    if (a->kind == TY_ARRAY)
    {
        return a->array_len == b->array_len &&
               ty_eq_depth(a->base, b->base, depth + 1);
    }
    if (a->kind == TY_ERR_UNION)
    {
        return ty_eq_depth(a->err_ty, b->err_ty, depth + 1) &&
               ty_eq_depth(a->base, b->base, depth + 1);
    }
    if (a->kind == TY_FN)
    {
        if (a->is_variadic != b->is_variadic ||
            !ty_eq_depth(a->base, b->base, depth + 1))
        {
            return false;
        }
        const TypeList *pa = a->params;
        const TypeList *pb = b->params;
        while (pa != nullptr && pb != nullptr)
        {
            if (!ty_eq_depth(pa->ty, pb->ty, depth + 1))
            {
                return false;
            }
            pa = pa->next;
            pb = pb->next;
        }
        return pa == nullptr && pb == nullptr;
    }
    return true;
}

NODISCARD static inline bool ty_eq(const Type *a, const Type *b)
{
    return ty_eq_depth(a, b, 0);
}

NODISCARD static inline bool ty_is_scalar(const Type *ty)
{
    return ty != nullptr && (ty_is_numeric(ty) || ty->kind == TY_BOOL);
}

NODISCARD usize       ty_size(const Type *ty);
NODISCARD bool        ty_has_ref(const Type *ty);
NODISCARD usize       ty_align(const Type *ty);
NODISCARD Type       *ty_from_kind(TypeKind kind);
NODISCARD const char *ty_name(const Type *ty);

// Constructs a raw pointer type (`*T` or `*mut T`) in `arena`.
NODISCARD Type *ty_make_ptr(Arena *arena, Type *base, bool is_mut);

// Constructs a multi-pointer type (`[*]T` or `[*]mut T`) in `arena`.
NODISCARD Type *ty_make_mptr(Arena *arena, Type *base, bool is_mut);

// Constructs a non-null reference type (`&T` or `&mut T`) in `arena`.
NODISCARD Type *ty_make_ref(Arena *arena, Type *base, bool is_mut);

// Constructs a nominal struct type shell in `arena` (fields populated by sema).
NODISCARD Type *ty_make_struct(Arena *arena, Str name);

// Constructs a nominal union type shell in `arena` (fields populated by sema).
NODISCARD Type *ty_make_union(Arena *arena, Str name);

// Constructs a function pointer type (`proc(...): R`) with canonical C typedef.
NODISCARD Type *ty_make_fn(
    Arena    *arena,
    TypeList *params,
    Type     *ret,
    bool      is_variadic,
    u32       type_id
);

// Constructs a nominal enum type with backing integer type in `arena`.
NODISCARD Type *ty_make_enum(Arena *arena, Str name, Type *backing);

// Constructs a fixed-size array type (`[N]T`) with canonical C typedef name.
NODISCARD Type *ty_make_array(Arena *arena, Type *elem, usize len, u32 type_id);

// Constructs a slice type (`[]T` or `[]mut T`) with canonical C typedef name.
NODISCARD Type *
ty_make_slice(Arena *arena, Type *elem, bool is_mut, u32 type_id);

// Constructs an error union type (`E!T` or `E!void`) with canonical C typedef
// name.
NODISCARD Type *
ty_make_err_union(Arena *arena, Type *err_ty, Type *ok_ty, u32 type_id);

// Looks up a field on a TY_STRUCT type, returning nullptr if not found.
NODISCARD const StructField *ty_find_field(const Type *ty, Str name);

// Looks up a variant on a TY_ENUM type, returning nullptr if not found.
NODISCARD const EnumVariant *ty_find_variant(const Type *ty, Str name);

// Resolves a Tinoc type name (e.g. "i32", "f64", "str", "c_str") to a Type*.
// Returns nullptr if unknown.
NODISCARD Type *ty_from_name(Str name);

// Produces a deterministic C-identifier-safe mangled suffix for `ty`.
NODISCARD Str ty_mangle(Arena *arena, const Type *ty);
