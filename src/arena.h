#pragma once

#include "types.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// === constants & types ===

constexpr usize ARENA_DEFAULT_ALIGN = alignof(max_align_t);

typedef struct
{
    byte *buf;
    usize cap;
    usize offset;
    usize prev_offset;
} Arena;

typedef struct
{
    Arena *arena;
    usize  offset;
    usize  prev_offset;
} ArenaTemp;

// === lifecycle ===

static inline void arena_init(Arena *arena, byte *backing_buf, usize cap)
{
    arena->buf         = backing_buf;
    arena->cap         = cap;
    arena->offset      = 0;
    arena->prev_offset = 0;
}

NODISCARD static inline Arena arena_create(usize cap)
{
    byte *buf = nullptr;
    if (cap > 0)
    {
        buf = (byte *)malloc(cap);
        if (buf == nullptr)
        {
            (void)fprintf(
                stderr,
                "Arena error: failed to allocate %zu bytes\n",
                cap
            );
            abort();
        }
    }

    return (Arena){
        .buf         = buf,
        .cap         = cap,
        .offset      = 0,
        .prev_offset = 0,
    };
}

static inline void arena_destroy(Arena *arena)
{
    if (arena == nullptr)
    {
        return;
    }

    free(arena->buf);
    *arena = (Arena){};
}

static inline void arena_reset(Arena *arena)
{
    arena->offset      = 0;
    arena->prev_offset = 0;
}

// === allocation ===

NODISCARD static inline void *
arena_alloc_aligned(Arena *arena, usize size, usize align)
{
    if (!is_power_of_two(align))
    {
        (void)fprintf(
            stderr,
            "Arena error: alignment %zu is not a power of two\n",
            align
        );
        abort();
    }

    if (size == 0)
    {
        return arena->buf != nullptr ? (void *)(arena->buf + arena->offset)
                                     : nullptr;
    }

    if (arena->buf == nullptr)
    {
        (void)fprintf(
            stderr,
            "Arena OOM: null backing buffer (requested %zu bytes)\n",
            size
        );
        abort();
    }

    uptr base         = (uptr)arena->buf + arena->offset;
    uptr aligned_addr = align_up(base, align);
    if (aligned_addr < base)
    {
        (void)fprintf(stderr, "Arena error: alignment overflow\n");
        abort();
    }

    usize aligned = (usize)(aligned_addr - (uptr)arena->buf);
    if (size > arena->cap || aligned > arena->cap - size)
    {
        (void)fprintf(
            stderr,
            "Arena OOM: requested %zu bytes (cap %zu, used %zu)\n",
            size,
            arena->cap,
            aligned
        );
        abort();
    }

    void *ptr          = arena->buf + aligned;
    arena->prev_offset = aligned;
    arena->offset      = aligned + size;

    memset(ptr, 0, size);
    return ptr;
}

NODISCARD static inline void *arena_alloc_array_aligned(
    Arena *arena,
    usize  elem_size,
    usize  count,
    usize  align
)
{
    if (elem_size > 0 && count > USIZE_MAX_VAL / elem_size)
    {
        (void)fprintf(
            stderr,
            "Arena error: array allocation overflow (%zu * %zu)\n",
            count,
            elem_size
        );
        abort();
    }
    return arena_alloc_aligned(arena, elem_size * count, align);
}

NODISCARD static inline void *arena_alloc(Arena *arena, usize size)
{
    return arena_alloc_aligned(arena, size, ARENA_DEFAULT_ALIGN);
}

NODISCARD static inline void *arena_realloc_aligned(
    Arena *arena,
    void  *old_ptr,
    usize  old_size,
    usize  new_size,
    usize  align
)
{
    if (old_ptr == nullptr || old_size == 0)
    {
        return arena_alloc_aligned(arena, new_size, align);
    }

    byte *old_bytes = (byte *)old_ptr;
    if (old_bytes == arena->buf + arena->prev_offset &&
        ((uptr)old_bytes & (align - 1)) == 0)
    {
        usize base = arena->prev_offset;
        if (new_size > arena->cap || base > arena->cap - new_size)
        {
            (void)fprintf(
                stderr,
                "Arena OOM on realloc: requested %zu bytes (cap %zu)\n",
                new_size,
                arena->cap
            );
            abort();
        }

        if (new_size > old_size)
        {
            memset(old_bytes + old_size, 0, new_size - old_size);
        }

        arena->offset = base + new_size;
        return old_ptr;
    }

    void *new_ptr  = arena_alloc_aligned(arena, new_size, align);
    usize copy_len = MIN(old_size, new_size);
    if (copy_len > 0)
    {
        memcpy(new_ptr, old_ptr, copy_len);
    }

    return new_ptr;
}

// === string helpers ===

NODISCARD static inline Str arena_push_str(Arena *arena, Str s)
{
    if (s.len == 0 || s.ptr == nullptr)
    {
        return STR_EMPTY;
    }

    char *dst = (char *)arena_alloc_aligned(arena, s.len, alignof(char));
    memcpy(dst, s.ptr, s.len);

    return (Str){ .ptr = dst, .len = s.len };
}

NODISCARD static inline char *arena_push_cstr(Arena *arena, Str s)
{
    char *dst = (char *)arena_alloc_aligned(arena, s.len + 1, alignof(char));
    if (s.len > 0 && s.ptr != nullptr)
    {
        memcpy(dst, s.ptr, s.len);
    }
    dst[s.len] = '\0';

    return dst;
}

// === queries & temp savepoints ===

NODISCARD static inline usize arena_remaining(const Arena *arena)
{
    return arena->cap - arena->offset;
}

NODISCARD static inline ArenaTemp arena_temp_begin(Arena *arena)
{
    return (ArenaTemp){
        .arena       = arena,
        .offset      = arena->offset,
        .prev_offset = arena->prev_offset,
    };
}

static inline void arena_temp_end(ArenaTemp temp)
{
    temp.arena->offset      = temp.offset;
    temp.arena->prev_offset = temp.prev_offset;
}

// === typed push macros ===

#define arena_push(arena, Type) \
    ((Type *)arena_alloc_aligned((arena), sizeof(Type), alignof(Type)))

#define arena_push_array(arena, Type, count) \
    ((Type *)arena_alloc_array_aligned( \
        (arena), \
        sizeof(Type), \
        (usize)(count), \
        alignof(Type) \
    ))
