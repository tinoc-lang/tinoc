#pragma once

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
    TY_STR,   // Immutable UTF-8 view: { const uint8_t *ptr; size_t len; }
    TY_CSTR,  // Null-terminated C string: const char *
    TY_NULL,  // nullptr literal
    TY_ERROR, // Error recovery
    TY_COUNT,
} TypeKind;

typedef struct Type Type;

struct Type
{
    TypeKind kind;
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

NODISCARD static inline bool ty_eq(const Type *a, const Type *b)
{
    if (a == nullptr || b == nullptr)
    {
        return false;
    }
    return a->kind == b->kind;
}

NODISCARD static inline bool ty_is_scalar(const Type *ty)
{
    return ty != nullptr && (ty_is_numeric(ty) || ty->kind == TY_BOOL);
}

NODISCARD usize       ty_size(const Type *ty);
NODISCARD Type       *ty_from_kind(TypeKind kind);
NODISCARD const char *ty_name(const Type *ty);

// Resolves a Tinoc type name (e.g. "i32", "f64", "str", "c_str") to a Type*.
// Returns nullptr if unknown.
NODISCARD Type *ty_from_name(Str name);
