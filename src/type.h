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
    TY_PTR,    // Raw nullable pointer: *T or *mut T
    TY_REF,    // Non-null reference: &T or &mut T
    TY_STRUCT, // User-defined value struct
    TY_ENUM,   // User-defined integer-backed enum

    TY_ERROR, // Error recovery
    TY_COUNT,
} TypeKind;

typedef struct Type        Type;
typedef struct StructField StructField;
typedef struct EnumVariant EnumVariant;

struct StructField
{
    StructField *next;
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
    TypeKind kind;
    bool     is_mut;  // true for *mut T / &mut T
    bool     has_ref; // true if TY_STRUCT (transitively) contains a &T field
    Type    *base; // Pointee/referent (TY_PTR/TY_REF) or backing int (TY_ENUM)
    const char  *name;     // Cached printable name for compound/user types
    StructField *fields;   // Field list for TY_STRUCT
    EnumVariant *variants; // Variant list for TY_ENUM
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

NODISCARD static inline bool ty_is_ref(const Type *ty)
{
    return ty != nullptr && ty->kind == TY_REF;
}

NODISCARD static inline bool ty_is_ptr_or_ref(const Type *ty)
{
    return ty_is_ptr(ty) || ty_is_ref(ty);
}

NODISCARD static inline bool ty_is_struct(const Type *ty)
{
    return ty != nullptr && ty->kind == TY_STRUCT;
}

NODISCARD static inline bool ty_is_enum(const Type *ty)
{
    return ty != nullptr && ty->kind == TY_ENUM;
}

NODISCARD static inline bool ty_eq(const Type *a, const Type *b)
{
    if (a == nullptr || b == nullptr)
    {
        return false;
    }
    if (a->kind != b->kind)
    {
        return false;
    }
    if (a->kind == TY_STRUCT || a->kind == TY_ENUM)
    {
        return a == b;
    }
    if (a->kind == TY_PTR || a->kind == TY_REF)
    {
        return a->is_mut == b->is_mut && ty_eq(a->base, b->base);
    }
    return true;
}

NODISCARD static inline bool ty_is_scalar(const Type *ty)
{
    return ty != nullptr && (ty_is_numeric(ty) || ty->kind == TY_BOOL);
}

NODISCARD usize       ty_size(const Type *ty);
NODISCARD Type       *ty_from_kind(TypeKind kind);
NODISCARD const char *ty_name(const Type *ty);

// Constructs a raw pointer type (`*T` or `*mut T`) in `arena`.
NODISCARD Type *ty_make_ptr(Arena *arena, Type *base, bool is_mut);

// Constructs a non-null reference type (`&T` or `&mut T`) in `arena`.
NODISCARD Type *ty_make_ref(Arena *arena, Type *base, bool is_mut);

// Constructs a nominal struct type shell in `arena` (fields populated by sema).
NODISCARD Type *ty_make_struct(Arena *arena, Str name);

// Constructs a nominal enum type with backing integer type in `arena`.
NODISCARD Type *ty_make_enum(Arena *arena, Str name, Type *backing);

// Looks up a field on a TY_STRUCT type, returning nullptr if not found.
NODISCARD const StructField *ty_find_field(const Type *ty, Str name);

// Looks up a variant on a TY_ENUM type, returning nullptr if not found.
NODISCARD const EnumVariant *ty_find_variant(const Type *ty, Str name);

// Resolves a Tinoc type name (e.g. "i32", "f64", "str", "c_str") to a Type*.
// Returns nullptr if unknown.
NODISCARD Type *ty_from_name(Str name);
