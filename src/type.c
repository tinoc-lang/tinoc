#ifndef TINOC_UNITY_BUILD
#include "str.h"
#include "type.h"
#endif

#include <string.h>

// === singleton definitions ===

Type ty_void  = { .kind = TY_VOID };
Type ty_bool  = { .kind = TY_BOOL };
Type ty_char  = { .kind = TY_CHAR };
Type ty_i32   = { .kind = TY_I32 };
Type ty_i64   = { .kind = TY_I64 };
Type ty_u32   = { .kind = TY_U32 };
Type ty_u64   = { .kind = TY_U64 };
Type ty_usize = { .kind = TY_USIZE };
Type ty_str   = { .kind = TY_STR };
Type ty_null  = { .kind = TY_NULL };
Type ty_error = { .kind = TY_ERROR };

const char *ty_name(const Type *ty)
{
    if (ty == nullptr)
    {
        return "<null>";
    }

    switch (ty->kind)
    {
        case TY_VOID:
            return "void";
        case TY_BOOL:
            return "bool";
        case TY_CHAR:
            return "char";
        case TY_I32:
            return "i32";
        case TY_I64:
            return "i64";
        case TY_U32:
            return "u32";
        case TY_U64:
            return "u64";
        case TY_USIZE:
            return "usize";
        case TY_STR:
            return "str";
        case TY_NULL:
            return "nullptr";
        case TY_ERROR:
            return "<error>";
        default:
            return "<unknown>";
    }
}

Type *ty_from_name(Str name)
{
    if (str_eq_cstr(name, "void"))
    {
        return &ty_void;
    }
    if (str_eq_cstr(name, "bool"))
    {
        return &ty_bool;
    }
    if (str_eq_cstr(name, "char"))
    {
        return &ty_char;
    }
    if (str_eq_cstr(name, "i32") || str_eq_cstr(name, "c_int"))
    {
        return &ty_i32;
    }
    if (str_eq_cstr(name, "i64"))
    {
        return &ty_i64;
    }
    if (str_eq_cstr(name, "u32"))
    {
        return &ty_u32;
    }
    if (str_eq_cstr(name, "u64"))
    {
        return &ty_u64;
    }
    if (str_eq_cstr(name, "usize"))
    {
        return &ty_usize;
    }
    if (str_eq_cstr(name, "str"))
    {
        return &ty_str;
    }

    return nullptr;
}
