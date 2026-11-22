#pragma once

#include "types.h"

// === type kinds ===

typedef enum
{
    TY_VOID = 0,
    TY_BOOL,
    TY_CHAR,
    TY_I32,
    TY_I64,
    TY_U32,
    TY_U64,
    TY_USIZE,
    TY_STR,   // string literal / const char*
    TY_NULL,  // nullptr (for now, limited use)
    TY_ERROR, // error recovery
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
extern Type ty_i32;
extern Type ty_i64;
extern Type ty_u32;
extern Type ty_u64;
extern Type ty_usize;
extern Type ty_str;
extern Type ty_null;
extern Type ty_error;

// === helpers ===

NODISCARD static inline bool ty_is_integer(const Type *ty)
{
    if (ty == nullptr)
    {
        return false;
    }

    switch (ty->kind)
    {
        case TY_CHAR:
        case TY_I32:
        case TY_I64:
        case TY_U32:
        case TY_U64:
        case TY_USIZE:
            return true;
        default:
            return false;
    }
}

NODISCARD static inline bool ty_is_signed(const Type *ty)
{
    if (ty == nullptr)
    {
        return false;
    }

    return ty->kind == TY_I32 || ty->kind == TY_I64 || ty->kind == TY_CHAR;
}

NODISCARD static inline bool ty_eq(const Type *a, const Type *b)
{
    if (a == nullptr || b == nullptr)
    {
        return false;
    }
    return a->kind == b->kind;
}

NODISCARD const char *ty_name(const Type *ty);

// Resolves a type name (e.g. "i32", "c_int", "str") to a Type*.
// Returns nullptr if unknown.
NODISCARD Type *ty_from_name(Str name);
