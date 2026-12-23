// type.c — Primitive type singletons, type constructors, compatibility
// checks, formatting, and C ABI size/alignment layout calculation.

#ifndef TINOC_UNITY_BUILD
#include "type.h"
#include "str.h"
#endif

#include <stdarg.h>

// === singleton definitions ===

Type ty_void    = { .kind = TY_VOID };
Type ty_bool    = { .kind = TY_BOOL };
Type ty_char    = { .kind = TY_CHAR };
Type ty_i8      = { .kind = TY_I8 };
Type ty_i16     = { .kind = TY_I16 };
Type ty_i32     = { .kind = TY_I32 };
Type ty_i64     = { .kind = TY_I64 };
Type ty_isize   = { .kind = TY_ISIZE };
Type ty_u8      = { .kind = TY_U8 };
Type ty_u16     = { .kind = TY_U16 };
Type ty_u32     = { .kind = TY_U32 };
Type ty_u64     = { .kind = TY_U64 };
Type ty_usize   = { .kind = TY_USIZE };
Type ty_f32     = { .kind = TY_F32 };
Type ty_f64     = { .kind = TY_F64 };
Type ty_str     = { .kind = TY_STR };
Type ty_cstr    = { .kind = TY_CSTR };
Type ty_null    = { .kind = TY_NULL };
Type ty_va_list = { .kind = TY_VA_LIST };
Type ty_c_raw   = { .kind = TY_C_RAW };
Type ty_error   = { .kind = TY_ERROR };

enum
{
    TY_LAYOUT_MEMO_CAP = 256,
};

typedef struct
{
    const Type *ty;
    usize       size;
    usize       align;
} TyLayoutMemoEntry;

typedef struct
{
    TyLayoutMemoEntry entries[TY_LAYOUT_MEMO_CAP];
    usize             count;
} TyLayoutMemo;

static bool ty_memo_lookup(
    const TyLayoutMemo *memo,
    const Type         *ty,
    usize              *out_size,
    usize              *out_align
)
{
    if (memo == nullptr || memo->count == 0)
    {
        return false;
    }
    usize mask = TY_LAYOUT_MEMO_CAP - 1;
    usize idx  = ((((uptr)ty >> 4) ^ ((uptr)ty >> 11)) & mask);
    for (usize i = 0; i < TY_LAYOUT_MEMO_CAP; i++)
    {
        const TyLayoutMemoEntry *e = &memo->entries[(idx + i) & mask];
        if (e->ty == nullptr)
        {
            return false;
        }
        if (e->ty == ty)
        {
            *out_size  = e->size;
            *out_align = e->align;
            return true;
        }
    }
    return false;
}

static void ty_memo_store(
    TyLayoutMemo *memo,
    const Type   *ty,
    usize         size,
    usize         align
)
{
    if (memo == nullptr)
    {
        return;
    }
    usize mask = TY_LAYOUT_MEMO_CAP - 1;
    usize idx  = ((((uptr)ty >> 4) ^ ((uptr)ty >> 11)) & mask);
    for (usize i = 0; i < TY_LAYOUT_MEMO_CAP; i++)
    {
        TyLayoutMemoEntry *e = &memo->entries[(idx + i) & mask];
        if (e->ty == ty)
        {
            e->size  = size;
            e->align = align;
            return;
        }
        if (e->ty == nullptr)
        {
            e->ty    = ty;
            e->size  = size;
            e->align = align;
            memo->count++;
            return;
        }
    }
}

static bool checked_align_up(usize value, usize align, usize *out)
{
    if (align == 0 || !is_power_of_two(align))
    {
        return false;
    }
    usize mask = align - 1;
    if (value > USIZE_MAX_VAL - mask)
    {
        return false;
    }
    *out = (value + mask) & ~mask;
    return true;
}

static usize ty_align_impl(const Type *ty, u32 depth, TyLayoutMemo *memo);
static usize ty_size_impl(const Type *ty, u32 depth, TyLayoutMemo *memo);

static bool ty_compute_record_layout(
    const Type   *ty,
    u32           depth,
    TyLayoutMemo *memo,
    usize        *out_size,
    usize        *out_align
)
{
    if (ty == nullptr || ty->is_opaque || !ty->fields_resolved ||
        depth >= TY_MAX_DEPTH)
    {
        return false;
    }
    if (ty_memo_lookup(memo, ty, out_size, out_align))
    {
        return true;
    }
    if (ty->layout_cached)
    {
        *out_size  = ty->cached_size;
        *out_align = ty->cached_align;
        return true;
    }

    usize max_a = 1;
    for (const StructField *sf = ty->fields; sf != nullptr; sf = sf->next)
    {
        usize fa = ty_align_impl(sf->ty, depth + 1, memo);
        if (fa == 0)
        {
            return false;
        }
        if (fa > max_a)
        {
            max_a = fa;
        }
    }
    if (ty->align_override > max_a)
    {
        max_a = ty->align_override;
    }

    usize res = 0;
    if (ty->kind == TY_STRUCT)
    {
        if (ty->fields == nullptr)
        {
            if (!checked_align_up(1, max_a, &res))
            {
                return false;
            }
        }
        else
        {
            usize offset = 0;
            for (const StructField *sf = ty->fields; sf != nullptr;
                 sf                    = sf->next)
            {
                usize fa = ty_align_impl(sf->ty, depth + 1, memo);
                usize fs = ty_size_impl(sf->ty, depth + 1, memo);
                if (fa == 0 || fs == 0)
                {
                    return false;
                }
                usize aligned = 0;
                if (!checked_align_up(offset, fa, &aligned) ||
                    aligned > USIZE_MAX_VAL - fs)
                {
                    return false;
                }
                offset = aligned + fs;
            }
            if (!checked_align_up(offset, max_a, &res))
            {
                return false;
            }
        }
    }
    else
    {
        usize max_sz = 1;
        for (const StructField *sf = ty->fields; sf != nullptr; sf = sf->next)
        {
            usize fs = ty_size_impl(sf->ty, depth + 1, memo);
            if (fs == 0)
            {
                return false;
            }
            if (fs > max_sz)
            {
                max_sz = fs;
            }
        }
        if (!checked_align_up(max_sz, max_a, &res))
        {
            return false;
        }
    }

    if (res == 0 || max_a == 0)
    {
        return false;
    }

    ty_memo_store(memo, ty, res, max_a);
    *out_size  = res;
    *out_align = max_a;
    return true;
}

static usize ty_size_impl(const Type *ty, u32 depth, TyLayoutMemo *memo)
{
    if (ty == nullptr || depth >= TY_MAX_DEPTH)
    {
        return 0;
    }

    switch (ty->kind)
    {
        case TY_BOOL:
            return sizeof(bool);
        case TY_CHAR:
            return sizeof(char);
        case TY_I8:
        case TY_U8:
            return 1;
        case TY_I16:
        case TY_U16:
            return 2;
        case TY_I32:
        case TY_U32:
        case TY_F32:
            return 4;
        case TY_I64:
        case TY_U64:
        case TY_F64:
            return 8;
        case TY_ISIZE:
            return sizeof(isize);
        case TY_USIZE:
            return sizeof(usize);
        case TY_CSTR:
        case TY_PTR:
        case TY_MPTR:
        case TY_REF:
        case TY_FN:
            return sizeof(void *);
        case TY_ENUM:
            return ty_size_impl(ty->base, depth + 1, memo);
        case TY_ERR_UNION:
            {
                if (ty->base == nullptr || ty->base->kind == TY_VOID)
                {
                    return ty_size_impl(ty->err_ty, depth + 1, memo);
                }
                usize a_err = ty_align_impl(ty->err_ty, depth + 1, memo);
                usize a_ok  = ty_align_impl(ty->base, depth + 1, memo);
                if (a_err == 0 || a_ok == 0)
                {
                    return 0;
                }
                usize u_align = a_err > a_ok ? a_err : a_ok;
                usize s_err   = ty_size_impl(ty->err_ty, depth + 1, memo);
                usize s_ok    = ty_size_impl(ty->base, depth + 1, memo);
                if (s_err == 0 || s_ok == 0)
                {
                    return 0;
                }
                usize u_size = s_err > s_ok ? s_err : s_ok;
                usize off    = 0;
                if (!checked_align_up(1, u_align, &off) ||
                    off > USIZE_MAX_VAL - u_size)
                {
                    return 0;
                }
                usize total = off + u_size;
                usize res   = 0;
                return checked_align_up(total, u_align, &res) ? res : 0;
            }

        case TY_ARRAY:
            {
                usize elem_sz = ty_size_impl(ty->base, depth + 1, memo);
                if (elem_sz == 0 || ty->array_len == 0)
                {
                    return 0;
                }
                if (elem_sz > USIZE_MAX_VAL / ty->array_len)
                {
                    return 0;
                }
                return elem_sz * ty->array_len;
            }
        case TY_STR:
        case TY_SLICE:
            return sizeof(void *) + sizeof(usize);
        case TY_VA_LIST:
            return sizeof(va_list);
        case TY_STRUCT:
        case TY_UNION:
            {
                usize sz = 0;
                usize al = 0;
                return ty_compute_record_layout(ty, depth, memo, &sz, &al) ? sz
                                                                           : 0;
            }
        default:
            return 0;
    }
}

static usize ty_align_impl(const Type *ty, u32 depth, TyLayoutMemo *memo)
{
    if (ty == nullptr || depth >= TY_MAX_DEPTH)
    {
        return 0;
    }

    switch (ty->kind)
    {
        case TY_BOOL:
            return alignof(bool);
        case TY_CHAR:
            return alignof(char);
        case TY_I8:
        case TY_U8:
            return 1;
        case TY_I16:
        case TY_U16:
            return 2;
        case TY_I32:
        case TY_U32:
        case TY_F32:
            return 4;
        case TY_I64:
            return alignof(i64);
        case TY_U64:
            return alignof(u64);
        case TY_F64:
            return alignof(f64);
        case TY_ISIZE:
            return alignof(isize);
        case TY_USIZE:
            return alignof(usize);
        case TY_CSTR:
        case TY_PTR:
        case TY_MPTR:
        case TY_REF:
        case TY_FN:
            return alignof(void *);
        case TY_STR:
        case TY_SLICE:
            return alignof(void *) > alignof(usize) ? alignof(void *)
                                                    : alignof(usize);
        case TY_VA_LIST:
            return alignof(va_list);
        case TY_ENUM:
            return ty_align_impl(ty->base, depth + 1, memo);
        case TY_ERR_UNION:
            {
                if (ty->base == nullptr || ty->base->kind == TY_VOID)
                {
                    return ty_align_impl(ty->err_ty, depth + 1, memo);
                }
                usize a_err = ty_align_impl(ty->err_ty, depth + 1, memo);
                usize a_ok  = ty_align_impl(ty->base, depth + 1, memo);
                if (a_err == 0 || a_ok == 0)
                {
                    return 0;
                }
                return a_err > a_ok ? a_err : a_ok;
            }

        case TY_ARRAY:
            return ty_align_impl(ty->base, depth + 1, memo);
        case TY_STRUCT:
        case TY_UNION:
            {
                usize sz = 0;
                usize al = 0;
                return ty_compute_record_layout(ty, depth, memo, &sz, &al) ? al
                                                                           : 0;
            }
        default:
            return 0;
    }
}

usize ty_size(const Type *ty)
{
    TyLayoutMemo memo = {};
    return ty_size_impl(ty, 0, &memo);
}

usize ty_align(const Type *ty)
{
    TyLayoutMemo memo = {};
    return ty_align_impl(ty, 0, &memo);
}

Type *ty_from_kind(TypeKind kind)
{
    switch (kind)
    {
        case TY_VOID:
            return &ty_void;
        case TY_BOOL:
            return &ty_bool;
        case TY_CHAR:
            return &ty_char;
        case TY_I8:
            return &ty_i8;
        case TY_I16:
            return &ty_i16;
        case TY_I32:
            return &ty_i32;
        case TY_I64:
            return &ty_i64;
        case TY_ISIZE:
            return &ty_isize;
        case TY_U8:
            return &ty_u8;
        case TY_U16:
            return &ty_u16;
        case TY_U32:
            return &ty_u32;
        case TY_U64:
            return &ty_u64;
        case TY_USIZE:
            return &ty_usize;
        case TY_F32:
            return &ty_f32;
        case TY_F64:
            return &ty_f64;
        case TY_STR:
            return &ty_str;
        case TY_CSTR:
            return &ty_cstr;
        case TY_NULL:
            return &ty_null;
        case TY_VA_LIST:
            return &ty_va_list;
        default:
            return nullptr;
    }
}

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
        case TY_I8:
            return "i8";
        case TY_I16:
            return "i16";
        case TY_I32:
            return "i32";
        case TY_I64:
            return "i64";
        case TY_ISIZE:
            return "isize";
        case TY_U8:
            return "u8";
        case TY_U16:
            return "u16";
        case TY_U32:
            return "u32";
        case TY_U64:
            return "u64";
        case TY_USIZE:
            return "usize";
        case TY_F32:
            return "f32";
        case TY_F64:
            return "f64";
        case TY_STR:
            return "str";
        case TY_CSTR:
            return "c_str";
        case TY_NULL:
            return "nullptr";
        case TY_VA_LIST:
            return "va_list";
        case TY_PTR:
        case TY_MPTR:
        case TY_REF:
        case TY_ARRAY:
        case TY_SLICE:
        case TY_STRUCT:
        case TY_UNION:
        case TY_ENUM:
        case TY_FN:
            return ty->name != nullptr ? ty->name : "<type>";
        case TY_ERR_UNION:
            return ty->name != nullptr ? ty->name : "<err_union>";
        case TY_C_RAW:
            return "<c_expr>";

        case TY_ERROR:
            return "<error>";
        default:
            return "<unknown>";
    }
}

static Type *
ty_make_indirection(Arena *arena, TypeKind kind, Type *base, bool is_mut)
{
    StrBuilder sb = sb_init(arena);
    if (kind == TY_MPTR)
    {
        sb_append_cstr(&sb, "[*]");
    }
    else
    {
        sb_append_char(&sb, kind == TY_PTR ? '*' : '&');
    }
    if (is_mut)
    {
        sb_append_cstr(&sb, "mut ");
    }
    sb_append_cstr(&sb, ty_name(base));
    const char *name = sb_to_cstr(&sb, arena);

    Type *ty   = arena_push(arena, Type);
    ty->kind   = kind;
    ty->is_mut = is_mut;
    ty->base   = base;
    ty->name   = name;
    return ty;
}

Type *ty_make_ptr(Arena *arena, Type *base, bool is_mut)
{
    return ty_make_indirection(arena, TY_PTR, base, is_mut);
}

Type *ty_make_mptr(Arena *arena, Type *base, bool is_mut)
{
    return ty_make_indirection(arena, TY_MPTR, base, is_mut);
}

Type *ty_make_ref(Arena *arena, Type *base, bool is_mut)
{
    return ty_make_indirection(arena, TY_REF, base, is_mut);
}

static const char *copy_str_cstr(Arena *arena, Str name)
{
    StrBuilder sb = sb_init(arena);
    sb_append_str(&sb, name);
    return sb_to_cstr(&sb, arena);
}

Type *ty_make_struct(Arena *arena, Str name)
{
    Type *ty = arena_push(arena, Type);
    ty->kind = TY_STRUCT;
    ty->name = copy_str_cstr(arena, name);
    return ty;
}

Type *ty_make_union(Arena *arena, Str name)
{
    Type *ty = arena_push(arena, Type);
    ty->kind = TY_UNION;
    ty->name = copy_str_cstr(arena, name);
    return ty;
}

Type *ty_make_fn(
    Arena    *arena,
    TypeList *params,
    Type     *ret,
    bool      is_variadic,
    u32       type_id
)
{
    StrBuilder nb = sb_init(arena);
    sb_append_cstr(&nb, "proc(");
    for (const TypeList *p = params; p != nullptr; p = p->next)
    {
        if (p != params)
        {
            sb_append_cstr(&nb, ", ");
        }
        sb_append_cstr(&nb, ty_name(p->ty));
    }
    if (is_variadic)
    {
        if (params != nullptr)
        {
            sb_append_cstr(&nb, ", ");
        }
        sb_append_cstr(&nb, "...");
    }
    sb_append_cstr(&nb, "): ");
    sb_append_cstr(&nb, ty_name(ret));

    StrBuilder cb = sb_init(arena);
    sb_append_fmt(&cb, "tnc_fn_%u", type_id);

    Type *ty        = arena_push(arena, Type);
    ty->kind        = TY_FN;
    ty->params      = params;
    ty->base        = ret;
    ty->is_variadic = is_variadic;
    ty->type_id     = type_id;
    ty->name        = sb_to_cstr(&nb, arena);
    ty->c_name      = sb_to_cstr(&cb, arena);
    return ty;
}

Type *ty_make_enum(Arena *arena, Str name, Type *backing)
{
    Type *ty = arena_push(arena, Type);
    ty->kind = TY_ENUM;
    ty->base = backing;
    ty->name = copy_str_cstr(arena, name);
    return ty;
}

typedef struct
{
    const Type *items[512];
    usize       len;
    bool        overflow;
} TyRefVisited;

static bool ty_ref_visited_has_or_add(TyRefVisited *vis, const Type *ty)
{
    for (usize i = 0; i < vis->len; i++)
    {
        if (vis->items[i] == ty)
        {
            return true;
        }
    }
    if (vis->len < sizeof(vis->items) / sizeof(vis->items[0]))
    {
        vis->items[vis->len++] = ty;
    }
    else
    {
        vis->overflow = true;
    }
    return false;
}

static bool ty_has_ref_impl(const Type *ty, u32 depth, TyRefVisited *vis)
{
    if (ty == nullptr || depth >= TY_MAX_DEPTH)
    {
        return false;
    }

    switch (ty->kind)
    {
        case TY_REF:
            return true;
        case TY_ARRAY:
        case TY_ERR_UNION:
            return ty_has_ref_impl(ty->base, depth + 1, vis);
        case TY_STRUCT:
        case TY_UNION:
            if (ty->has_ref)
            {
                return true;
            }
            if (ty_ref_visited_has_or_add(vis, ty) || vis->overflow)
            {
                return false;
            }
            for (const StructField *sf = ty->fields; sf != nullptr;
                 sf                    = sf->next)
            {
                if (ty_has_ref_impl(sf->ty, depth + 1, vis))
                {
                    return true;
                }
            }
            return false;
        default:
            return false;
    }
}

bool ty_has_ref(const Type *ty)
{
    TyRefVisited vis = {};
    return ty_has_ref_impl(ty, 0, &vis);
}

Type *ty_make_array(Arena *arena, Type *elem, usize len, u32 type_id)
{
    StrBuilder nb = sb_init(arena);
    sb_append_fmt(&nb, "[%zu]%s", len, ty_name(elem));

    StrBuilder cb = sb_init(arena);
    sb_append_fmt(&cb, "tnc_arr_%u", type_id);

    Type *ty      = arena_push(arena, Type);
    ty->kind      = TY_ARRAY;
    ty->base      = elem;
    ty->array_len = len;
    ty->type_id   = type_id;
    ty->has_ref   = ty_has_ref(elem);
    ty->name      = sb_to_cstr(&nb, arena);
    ty->c_name    = sb_to_cstr(&cb, arena);
    return ty;
}

Type *ty_make_slice(Arena *arena, Type *elem, bool is_mut, u32 type_id)
{
    StrBuilder nb = sb_init(arena);
    sb_append_cstr(&nb, is_mut ? "[]mut " : "[]");
    sb_append_cstr(&nb, ty_name(elem));

    StrBuilder cb = sb_init(arena);
    sb_append_fmt(&cb, "tnc_slice_%u", type_id);

    Type *ty    = arena_push(arena, Type);
    ty->kind    = TY_SLICE;
    ty->is_mut  = is_mut;
    ty->base    = elem;
    ty->type_id = type_id;
    ty->name    = sb_to_cstr(&nb, arena);
    ty->c_name  = sb_to_cstr(&cb, arena);
    return ty;
}

Type *ty_make_err_union(Arena *arena, Type *err_ty, Type *ok_ty, u32 type_id)
{
    StrBuilder nb = sb_init(arena);
    sb_append_cstr(&nb, ty_name(err_ty));
    sb_append_char(&nb, '!');
    sb_append_cstr(&nb, ty_name(ok_ty));

    StrBuilder cb = sb_init(arena);
    sb_append_fmt(&cb, "tnc_res_%u", type_id);

    Type *ty    = arena_push(arena, Type);
    ty->kind    = TY_ERR_UNION;
    ty->err_ty  = err_ty;
    ty->base    = ok_ty;
    ty->type_id = type_id;
    ty->has_ref = ty_has_ref(ok_ty);
    ty->name    = sb_to_cstr(&nb, arena);
    ty->c_name  = sb_to_cstr(&cb, arena);
    return ty;
}

const StructField *ty_find_field(const Type *ty, Str name)
{
    if (ty == nullptr || (ty->kind != TY_STRUCT && ty->kind != TY_UNION))
    {
        return nullptr;
    }

    for (const StructField *f = ty->fields; f != nullptr; f = f->next)
    {
        if (str_eq(f->name, name))
        {
            return f;
        }
    }
    return nullptr;
}

const EnumVariant *ty_find_variant(const Type *ty, Str name)
{
    if (ty == nullptr || ty->kind != TY_ENUM)
    {
        return nullptr;
    }
    for (const EnumVariant *v = ty->variants; v != nullptr; v = v->next)
    {
        if (str_eq(v->name, name))
        {
            return v;
        }
    }
    return nullptr;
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
    if (str_eq_cstr(name, "char") || str_eq_cstr(name, "c_char"))
    {
        return &ty_char;
    }
    if (str_eq_cstr(name, "i8"))
    {
        return &ty_i8;
    }
    if (str_eq_cstr(name, "i16") || str_eq_cstr(name, "c_short"))
    {
        return &ty_i16;
    }
    if (str_eq_cstr(name, "i32") || str_eq_cstr(name, "c_int"))
    {
        return &ty_i32;
    }
    if (str_eq_cstr(name, "i64"))
    {
        return &ty_i64;
    }
    if (str_eq_cstr(name, "isize") || str_eq_cstr(name, "c_long"))
    {
        return &ty_isize;
    }
    if (str_eq_cstr(name, "u8"))
    {
        return &ty_u8;
    }
    if (str_eq_cstr(name, "u16") || str_eq_cstr(name, "c_ushort"))
    {
        return &ty_u16;
    }
    if (str_eq_cstr(name, "u32") || str_eq_cstr(name, "c_uint"))
    {
        return &ty_u32;
    }
    if (str_eq_cstr(name, "u64"))
    {
        return &ty_u64;
    }
    if (str_eq_cstr(name, "usize") || str_eq_cstr(name, "c_ulong"))
    {
        return &ty_usize;
    }
    if (str_eq_cstr(name, "f32"))
    {
        return &ty_f32;
    }
    if (str_eq_cstr(name, "f64"))
    {
        return &ty_f64;
    }
    if (str_eq_cstr(name, "str"))
    {
        return &ty_str;
    }
    if (str_eq_cstr(name, "c_str"))
    {
        return &ty_cstr;
    }
    if (str_eq_cstr(name, "va_list"))
    {
        return &ty_va_list;
    }

    return nullptr;
}

static void ty_mangle_into(StrBuilder *sb, const Type *ty, u32 depth)
{
    if (ty == nullptr)
    {
        sb_append_cstr(sb, "null");
        return;
    }
    if (depth >= TY_MAX_DEPTH)
    {
        sb_append_cstr(sb, "err");
        return;
    }

    switch (ty->kind)
    {
        case TY_VOID:
            sb_append_cstr(sb, "void");
            return;
        case TY_BOOL:
            sb_append_cstr(sb, "bool");
            return;
        case TY_CHAR:
            sb_append_cstr(sb, "char");
            return;
        case TY_I8:
            sb_append_cstr(sb, "i8");
            return;
        case TY_I16:
            sb_append_cstr(sb, "i16");
            return;
        case TY_I32:
            sb_append_cstr(sb, "i32");
            return;
        case TY_I64:
            sb_append_cstr(sb, "i64");
            return;
        case TY_ISIZE:
            sb_append_cstr(sb, "isize");
            return;
        case TY_U8:
            sb_append_cstr(sb, "u8");
            return;
        case TY_U16:
            sb_append_cstr(sb, "u16");
            return;
        case TY_U32:
            sb_append_cstr(sb, "u32");
            return;
        case TY_U64:
            sb_append_cstr(sb, "u64");
            return;
        case TY_USIZE:
            sb_append_cstr(sb, "usize");
            return;
        case TY_F32:
            sb_append_cstr(sb, "f32");
            return;
        case TY_F64:
            sb_append_cstr(sb, "f64");
            return;
        case TY_STR:
            sb_append_cstr(sb, "str");
            return;
        case TY_CSTR:
            sb_append_cstr(sb, "cstr");
            return;
        case TY_VA_LIST:
            sb_append_cstr(sb, "valist");
            return;
        case TY_PTR:
            sb_append_cstr(sb, ty->is_mut ? "pm_" : "p_");
            ty_mangle_into(sb, ty->base, depth + 1);
            return;
        case TY_MPTR:
            sb_append_cstr(sb, ty->is_mut ? "mpm_" : "mp_");
            ty_mangle_into(sb, ty->base, depth + 1);
            return;
        case TY_REF:
            sb_append_cstr(sb, ty->is_mut ? "rm_" : "r_");
            ty_mangle_into(sb, ty->base, depth + 1);
            return;
        case TY_ARRAY:
            sb_append_fmt(sb, "a%zu_", ty->array_len);
            ty_mangle_into(sb, ty->base, depth + 1);
            return;
        case TY_SLICE:
            sb_append_cstr(sb, ty->is_mut ? "sm_" : "s_");
            ty_mangle_into(sb, ty->base, depth + 1);
            return;
        case TY_ERR_UNION:
            {
                StrBuilder eb = sb_init(sb->arena);
                ty_mangle_into(&eb, ty->err_ty, depth + 1);
                Str es = sb_as_str(&eb);

                StrBuilder ob = sb_init(sb->arena);
                ty_mangle_into(&ob, ty->base, depth + 1);
                Str os = sb_as_str(&ob);

                sb_append_fmt(sb, "eu_%zu_", es.len);
                sb_append_str(sb, es);
                sb_append_fmt(sb, "_%zu_", os.len);
                sb_append_str(sb, os);
                sb_free(&eb);
                sb_free(&ob);
                return;
            }
        case TY_FN:
            sb_append_fmt(sb, "fn_%u", ty->type_id);
            return;
        case TY_STRUCT:
        case TY_UNION:
        case TY_ENUM:
            if (ty->c_name != nullptr)
            {
                sb_append_cstr(sb, ty->c_name);
            }
            else if (ty->name != nullptr)
            {
                for (const char *p = ty->name; *p != '\0'; p++)
                {
                    char c  = *p;
                    bool ok = (c >= 'a' && c <= 'z') ||
                              (c >= 'A' && c <= 'Z') ||
                              (c >= '0' && c <= '9') || c == '_';
                    sb_append_char(sb, (char)(ok ? c : '_'));
                }
            }
            else
            {
                sb_append_cstr(sb, "anon");
            }
            return;
        default:
            sb_append_cstr(sb, "err");
            return;
    }
}

Str ty_mangle(Arena *arena, const Type *ty)
{
    StrBuilder sb = sb_init(arena);
    ty_mangle_into(&sb, ty, 0);
    return sb_to_str(&sb, arena);
}
