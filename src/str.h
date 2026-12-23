// str.h — Non-owning string slices (`Str`), FNV-1a hashing, arena-backed
// `StrBuilder`, and `StrPool` string interning.

#pragma once

#include "arena.h"
#include "types.h"
#include <ctype.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// === constants & format helpers ===

constexpr usize SB_INITIAL_CAP       = 64;
constexpr u64   STR_FNV_OFFSET_BASIS = 14695981039346656037ULL;
constexpr u64   STR_FNV_PRIME        = 1099511628211ULL;

NODISCARD static inline int str_arg_len(Str s)
{
    if (s.ptr == nullptr || s.len == 0)
    {
        return 0;
    }
    return s.len > (usize)INT_MAX ? INT_MAX : (int)s.len;
}

NODISCARD static inline const char *str_arg_ptr(Str s)
{
    return s.ptr != nullptr ? s.ptr : "";
}

#define STR_FMT    "%.*s"
#define STR_ARG(s) str_arg_len(s), str_arg_ptr(s)

// === str construction & slicing ===

NODISCARD static inline Str str_from_cstr(const char *cstr)
{
    if (cstr == nullptr)
    {
        return STR_EMPTY;
    }

    return (Str){ .ptr = cstr, .len = strlen(cstr) };
}

NODISCARD static inline Str str_from_parts(const char *ptr, usize len)
{
    if (ptr == nullptr || len == 0)
    {
        return STR_EMPTY;
    }

    return (Str){ .ptr = ptr, .len = len };
}

NODISCARD static inline Str str_sub(Str s, usize start, usize end)
{
    usize clamped_start = MIN(start, s.len);
    usize clamped_end   = MIN(end, s.len);
    if (clamped_start >= clamped_end)
    {
        return STR_EMPTY;
    }

    return (Str){
        .ptr = s.ptr + clamped_start,
        .len = clamped_end - clamped_start,
    };
}

NODISCARD static inline Str str_slice(Str s, usize offset)
{
    return str_sub(s, offset, s.len);
}

NODISCARD static inline Str str_take(Str s, usize count)
{
    return str_sub(s, 0, count);
}

NODISCARD static inline Str str_drop(Str s, usize count)
{
    return str_sub(s, count, s.len);
}

NODISCARD static inline Str str_trim_left(Str s)
{
    usize i = 0;
    while (i < s.len && isspace((unsigned char)s.ptr[i]))
    {
        i++;
    }

    return str_slice(s, i);
}

NODISCARD static inline Str str_trim_right(Str s)
{
    usize len = s.len;
    while (len > 0 && isspace((unsigned char)s.ptr[len - 1]))
    {
        len--;
    }

    return str_take(s, len);
}

NODISCARD static inline Str str_trim(Str s)
{
    return str_trim_right(str_trim_left(s));
}

// === str comparison, search & hashing ===

NODISCARD static inline bool str_is_empty(Str s)
{
    return s.len == 0;
}

NODISCARD static inline bool str_eq(Str a, Str b)
{
    if (a.len != b.len)
    {
        return false;
    }

    if (a.len == 0)
    {
        return true;
    }

    if (a.ptr == nullptr || b.ptr == nullptr)
    {
        return false;
    }

    return memcmp(a.ptr, b.ptr, a.len) == 0;
}

NODISCARD static inline bool str_eq_cstr(Str a, const char *b)
{
    return str_eq(a, str_from_cstr(b));
}

NODISCARD static inline bool str_starts_with(Str s, Str prefix)
{
    if (prefix.len > s.len)
    {
        return false;
    }

    if (prefix.len == 0)
    {
        return true;
    }

    return memcmp(s.ptr, prefix.ptr, prefix.len) == 0;
}

NODISCARD static inline bool str_ends_with(Str s, Str suffix)
{
    if (suffix.len > s.len)
    {
        return false;
    }

    if (suffix.len == 0)
    {
        return true;
    }

    return memcmp(s.ptr + (s.len - suffix.len), suffix.ptr, suffix.len) == 0;
}

NODISCARD static inline isize str_find_char(Str s, char ch)
{
    for (usize i = 0; i < s.len; i++)
    {
        if (s.ptr[i] == ch)
        {
            return (isize)i;
        }
    }

    return -1;
}

NODISCARD static inline isize str_find_str(Str s, Str needle)
{
    if (needle.len == 0)
    {
        return 0;
    }

    if (needle.len > s.len)
    {
        return -1;
    }

    usize limit = s.len - needle.len;
    for (usize i = 0; i <= limit; i++)
    {
        if (memcmp(s.ptr + i, needle.ptr, needle.len) == 0)
        {
            return (isize)i;
        }
    }

    return -1;
}

NODISCARD static inline u64 str_hash(Str s)
{
    u64 hash = STR_FNV_OFFSET_BASIS;
    for (usize i = 0; i < s.len; i++)
    {
        hash ^= (u8)s.ptr[i];
        hash *= STR_FNV_PRIME;
    }

    return hash;
}

// === dynamic string builder ===

typedef struct
{
    Arena *arena;
    char  *items;
    usize  len;
    usize  cap;
} StrBuilder;

NODISCARD static inline StrBuilder sb_init(Arena *arena)
{
    return (StrBuilder){
        .arena = arena,
        .items = nullptr,
        .len   = 0,
        .cap   = 0,
    };
}

static inline void sb_reserve(StrBuilder *sb, usize min_cap)
{
    if (min_cap <= sb->cap)
    {
        return;
    }

    usize new_cap = sb->cap == 0 ? SB_INITIAL_CAP : sb->cap;
    while (new_cap < min_cap)
    {
        if (new_cap > USIZE_MAX_VAL / 2)
        {
            (void)fprintf(stderr, "StrBuilder error: capacity overflow\n");
            abort();
        }
        new_cap *= 2;
    }

    if (sb->arena != nullptr)
    {
        sb->items = (char *)arena_realloc_aligned(
            sb->arena,
            sb->items,
            sb->cap,
            new_cap,
            alignof(char)
        );
    }
    else
    {
        char *new_ptr = (char *)realloc(sb->items, new_cap);
        if (new_ptr == nullptr)
        {
            (void)fprintf(
                stderr,
                "StrBuilder OOM: failed to reallocate %zu bytes\n",
                new_cap
            );
            abort();
        }
        if (new_cap > sb->cap)
        {
            memset(new_ptr + sb->cap, 0, new_cap - sb->cap);
        }
        sb->items = new_ptr;
    }

    sb->cap = new_cap;
}

static inline void sb_clear(StrBuilder *sb)
{
    sb->len = 0;
    if (sb->items != nullptr && sb->cap > 0)
    {
        sb->items[0] = '\0';
    }
}

static inline void sb_free(StrBuilder *sb)
{
    if (sb->arena == nullptr)
    {
        free(sb->items);
    }

    *sb = (StrBuilder){};
}

static inline void sb_append_char(StrBuilder *sb, char ch)
{
    if (sb->len > USIZE_MAX_VAL - 2)
    {
        (void)fprintf(stderr, "StrBuilder error: length overflow\n");
        abort();
    }

    sb_reserve(sb, sb->len + 2);
    sb->items[sb->len++] = ch;
    sb->items[sb->len]   = '\0';
}

static inline void sb_append_bytes(StrBuilder *sb, const char *ptr, usize len)
{
    if (ptr == nullptr || len == 0)
    {
        return;
    }
    if (len > USIZE_MAX_VAL - 1 || sb->len > USIZE_MAX_VAL - 1 - len)
    {
        (void)fprintf(stderr, "StrBuilder error: length overflow\n");
        abort();
    }

    bool  self_ref = false;
    usize self_off = 0;
    if (sb->items != nullptr && sb->cap > 0)
    {
        uptr p_addr = (uptr)ptr;
        uptr buf_lo = (uptr)sb->items;
        uptr buf_hi = buf_lo + sb->cap;
        if (p_addr >= buf_lo && p_addr < buf_hi)
        {
            self_ref = true;
            self_off = (usize)(p_addr - buf_lo);
        }
    }

    sb_reserve(sb, sb->len + len + 1);
    if (self_ref)
    {
        ptr = sb->items + self_off;
    }
    memmove(sb->items + sb->len, ptr, len);
    sb->len += len;
    sb->items[sb->len] = '\0';
}

static inline void sb_append_str(StrBuilder *sb, Str s)
{
    sb_append_bytes(sb, s.ptr, s.len);
}

static inline void sb_append_cstr(StrBuilder *sb, const char *cstr)
{
    if (cstr != nullptr)
    {
        sb_append_bytes(sb, cstr, strlen(cstr));
    }
}

[[gnu::format(printf, 2, 3)]]
static inline void sb_append_fmt(StrBuilder *sb, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);

    va_list args_copy;
    va_copy(args_copy, args);
    int needed = vsnprintf(nullptr, 0, fmt, args_copy);
    va_end(args_copy);

    if (needed < 0)
    {
        va_end(args);
        (void)fprintf(stderr, "StrBuilder error: vsnprintf failed\n");
        abort();
    }

    usize add_len = (usize)needed;
    if (add_len == 0)
    {
        va_end(args);
        return;
    }
    if (add_len > USIZE_MAX_VAL - 1 || sb->len > USIZE_MAX_VAL - 1 - add_len)
    {
        va_end(args);
        (void)fprintf(stderr, "StrBuilder error: length overflow\n");
        abort();
    }

    char  stack_buf[256];
    char *tmp = stack_buf;
    if (add_len + 1 > sizeof(stack_buf))
    {
        tmp = (char *)malloc(add_len + 1);
        if (tmp == nullptr)
        {
            va_end(args);
            (void)fprintf(stderr, "StrBuilder error: out of memory\n");
            abort();
        }
    }

    int written = vsnprintf(tmp, add_len + 1, fmt, args);
    va_end(args);
    if (written < 0)
    {
        if (tmp != stack_buf)
        {
            free(tmp);
        }
        (void)fprintf(stderr, "StrBuilder error: vsnprintf failed\n");
        abort();
    }

    usize copy_len = (usize)written < add_len ? (usize)written : add_len;
    sb_append_bytes(sb, tmp, copy_len);
    if (tmp != stack_buf)
    {
        free(tmp);
    }
}

NODISCARD static inline bool str_is_c_ident(Str s)
{
    if (s.len == 0 || s.ptr == nullptr)
    {
        return false;
    }
    unsigned char c0 = (unsigned char)s.ptr[0];
    if (!((c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z') || c0 == '_'))
    {
        return false;
    }
    for (usize i = 1; i < s.len; i++)
    {
        unsigned char c = (unsigned char)s.ptr[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_'))
        {
            return false;
        }
    }
    return true;
}

NODISCARD static inline bool str_is_safe_extern_header(Str s, bool is_system)
{
    if (s.len == 0 || s.ptr == nullptr)
    {
        return false;
    }
    if (!is_system && s.ptr[0] == '/')
    {
        return false;
    }
    for (usize i = 0; i < s.len; i++)
    {
        unsigned char c = (unsigned char)s.ptr[i];
        if (c < 0x20U || c == 0x7FU || c == '"' || c == '\'' || c == '>' ||
            c == '\\' || c == '#')
        {
            return false;
        }
        if (is_system && c == '<')
        {
            return false;
        }
        if (c == '/' && i + 1 < s.len)
        {
            char next = s.ptr[i + 1];
            if (next == '*' || next == '/')
            {
                return false;
            }
        }
        if (c == '*' && i + 1 < s.len && s.ptr[i + 1] == '/')
        {
            return false;
        }
        // Reject '..' path traversal segments in non-system headers
        if (!is_system && c == '.' && i + 1 < s.len && s.ptr[i + 1] == '.')
        {
            bool at_start = (i == 0 || s.ptr[i - 1] == '/');
            bool at_end   = (i + 2 == s.len || s.ptr[i + 2] == '/');
            if (at_start && at_end)
            {
                return false;
            }
        }
    }
    if (is_system)
    {
        // Also reject '..' path traversal segments in system headers
        for (usize i = 0; i + 1 < s.len; i++)
        {
            if (s.ptr[i] == '.' && s.ptr[i + 1] == '.')
            {
                bool at_start = (i == 0 || s.ptr[i - 1] == '/');
                bool at_end   = (i + 2 == s.len || s.ptr[i + 2] == '/');
                if (at_start && at_end)
                {
                    return false;
                }
            }
        }
    }
    return true;
}

static inline void sb_append_indent(StrBuilder *sb, u32 level)
{
    if ((usize)level > USIZE_MAX_VAL / 4)
    {
        (void)fprintf(stderr, "StrBuilder error: length overflow\n");
        abort();
    }

    usize spaces = (usize)level * 4;
    if (spaces == 0)
    {
        return;
    }
    if (spaces > USIZE_MAX_VAL - 1 || sb->len > USIZE_MAX_VAL - 1 - spaces)
    {
        (void)fprintf(stderr, "StrBuilder error: length overflow\n");
        abort();
    }

    sb_reserve(sb, sb->len + spaces + 1);
    memset(sb->items + sb->len, ' ', spaces);
    sb->len += spaces;
    sb->items[sb->len] = '\0';
}

static inline void sb_append_escaped_cstr(StrBuilder *sb, Str s)
{
    sb_append_char(sb, '"');
    for (usize i = 0; i < s.len; i++)
    {
        unsigned char c = (unsigned char)s.ptr[i];
        switch (c)
        {
            case '"':
                {
                    sb_append_cstr(sb, "\\\"");
                    break;
                }
            case '\\':
                {
                    sb_append_cstr(sb, "\\\\");
                    break;
                }
            case '\n':
                {
                    sb_append_cstr(sb, "\\n");
                    break;
                }
            case '\r':
                {
                    sb_append_cstr(sb, "\\r");
                    break;
                }
            case '\t':
                {
                    sb_append_cstr(sb, "\\t");
                    break;
                }
            case '?':
                {
                    sb_append_cstr(sb, "\\?");
                    break;
                }
            default:
                {
                    if (c < 0x20 || c >= 0x7F)
                    {
                        sb_append_fmt(sb, "\\%03o", (unsigned int)c);
                    }
                    else
                    {
                        sb_append_char(sb, (char)c);
                    }
                    break;
                }
        }
    }
    sb_append_char(sb, '"');
}

// === strbuilder views & copies ===

NODISCARD static inline Str sb_as_str(const StrBuilder *sb)
{
    if (sb->len == 0 || sb->items == nullptr)
    {
        return STR_EMPTY;
    }

    return (Str){ .ptr = sb->items, .len = sb->len };
}

NODISCARD static inline const char *sb_as_cstr(const StrBuilder *sb)
{
    return sb->items != nullptr ? sb->items : "";
}

NODISCARD static inline Str sb_to_str(const StrBuilder *sb, Arena *arena)
{
    return arena_push_str(arena, sb_as_str(sb));
}

NODISCARD static inline char *sb_to_cstr(const StrBuilder *sb, Arena *arena)
{
    return arena_push_cstr(arena, sb_as_str(sb));
}
