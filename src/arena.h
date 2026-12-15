// arena.h — Bump-pointer arena allocator with growing chunks and scratch
// checkpoints. Almost all compiler AST, type, and string memory lives here.

#pragma once

#include "types.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// === constants & types ===

constexpr usize ARENA_DEFAULT_ALIGN  = alignof(max_align_t);
constexpr usize ARENA_DEFAULT_CHUNK  = 64ULL * 1024ULL;
constexpr usize ARENA_MAX_GROW_CHUNK = 64ULL * 1024ULL * 1024ULL;

typedef struct ArenaChunk ArenaChunk;

struct ArenaChunk
{
    ArenaChunk *next;
    byte       *buf;
    usize       cap;
    usize       offset;
    usize       prev_offset;
};

typedef struct
{
    ArenaChunk *first;
    ArenaChunk *cur;
    usize       chunk_size;
    bool        owning;
    ArenaChunk  inline_chunk; // Used only when owning == false (arena_init)
} Arena;

typedef struct
{
    Arena      *arena;
    ArenaChunk *chunk; // nullptr when owning == false or arena was empty
    usize       offset;
    usize       prev_offset;
} ArenaTemp;

// === internal chunk helpers ===

NODISCARD static inline ArenaChunk *arena_chunk_alloc(usize cap)
{
    usize hdr_size = align_up(sizeof(ArenaChunk), ARENA_DEFAULT_ALIGN);
    if (cap > USIZE_MAX_VAL - hdr_size)
    {
        (
            void
        )fprintf(stderr, "Arena error: chunk size overflow (%zu bytes)\n", cap);
        abort();
    }

    byte *raw = (byte *)malloc(hdr_size + cap);
    if (raw == nullptr)
    {
        (void)fprintf(
            stderr,
            "Arena OOM: system malloc failed for %zu bytes\n",
            hdr_size + cap
        );
        abort();
    }

    ArenaChunk *c  = (ArenaChunk *)raw;
    c->next        = nullptr;
    c->buf         = raw + hdr_size;
    c->cap         = cap;
    c->offset      = 0;
    c->prev_offset = 0;
    return c;
}

static inline ArenaChunk *arena_active_chunk(Arena *arena)
{
    return arena->owning ? arena->cur : &arena->inline_chunk;
}

static inline const ArenaChunk *arena_active_chunk_const(const Arena *arena)
{
    return arena->owning ? arena->cur : &arena->inline_chunk;
}

static inline ArenaChunk *
arena_acquire_chunk(Arena *arena, usize size, usize align)
{
    usize needed = size;
    if (align > ARENA_DEFAULT_ALIGN)
    {
        if (needed > USIZE_MAX_VAL - align)
        {
            (void)fprintf(stderr, "Arena error: allocation size overflow\n");
            abort();
        }
        needed += align;
    }

    // Try reusing already-allocated subsequent chunks (after arena_reset /
    // arena_temp_end) before calling malloc().
    if (arena->cur != nullptr)
    {
        for (ArenaChunk *it = arena->cur->next; it != nullptr; it = it->next)
        {
            uptr base    = (uptr)it->buf;
            uptr aligned = align_up(base, align);
            if (aligned >= base)
            {
                usize pad = (usize)(aligned - base);
                if (size <= it->cap && pad <= it->cap - size)
                {
                    it->offset      = 0;
                    it->prev_offset = 0;
                    arena->cur      = it;
                    return it;
                }
            }
        }
    }

    usize base_cap =
        arena->chunk_size > 0 ? arena->chunk_size : ARENA_DEFAULT_CHUNK;
    usize next_cap = base_cap;
    if (arena->cur != nullptr)
    {
        usize doubled = arena->cur->cap <= ARENA_MAX_GROW_CHUNK / 2
                            ? arena->cur->cap * 2
                            : ARENA_MAX_GROW_CHUNK;
        if (doubled > next_cap)
        {
            next_cap = doubled;
        }
        if (next_cap < ARENA_DEFAULT_CHUNK)
        {
            next_cap = ARENA_DEFAULT_CHUNK;
        }
    }
    if (needed > next_cap)
    {
        next_cap = needed;
    }

    ArenaChunk *nc = arena_chunk_alloc(next_cap);
    if (arena->first == nullptr)
    {
        arena->first = nc;
        arena->cur   = nc;
    }
    else if (arena->cur == nullptr)
    {
        nc->next     = arena->first;
        arena->first = nc;
        arena->cur   = nc;
    }
    else
    {
        nc->next         = arena->cur->next;
        arena->cur->next = nc;
        arena->cur       = nc;
    }
    return nc;
}

// === lifecycle ===

static inline void arena_init(Arena *arena, byte *backing_buf, usize cap)
{
    *arena = (Arena){
        .first        = nullptr,
        .cur          = nullptr,
        .chunk_size   = cap,
        .owning       = false,
        .inline_chunk = {
            .next        = nullptr,
            .buf         = backing_buf,
            .cap         = cap,
            .offset      = 0,
            .prev_offset = 0,
        },
    };
}

NODISCARD static inline Arena arena_create(usize initial_cap)
{
    return (Arena){
        .first      = nullptr,
        .cur        = nullptr,
        .chunk_size = initial_cap > 0 ? initial_cap : ARENA_DEFAULT_CHUNK,
        .owning     = true,
    };
}

static inline void arena_destroy(Arena *arena)
{
    if (arena == nullptr)
    {
        return;
    }

    if (arena->owning)
    {
        ArenaChunk *c = arena->first;
        while (c != nullptr)
        {
            ArenaChunk *next = c->next;
            free(c);
            c = next;
        }
    }

    *arena = (Arena){};
}

static inline void arena_reset(Arena *arena)
{
    if (arena->owning)
    {
        arena->cur = arena->first;
        for (ArenaChunk *c = arena->first; c != nullptr; c = c->next)
        {
            c->offset      = 0;
            c->prev_offset = 0;
        }
    }
    else
    {
        arena->inline_chunk.offset      = 0;
        arena->inline_chunk.prev_offset = 0;
    }
}

// Resets the arena and frees any overflow chunks beyond the first chunk.
static inline void arena_trim(Arena *arena)
{
    arena_reset(arena);
    if (arena->owning && arena->first != nullptr)
    {
        ArenaChunk *c      = arena->first->next;
        arena->first->next = nullptr;
        while (c != nullptr)
        {
            ArenaChunk *next = c->next;
            free(c);
            c = next;
        }
    }
}

// === allocation ===

NODISCARD static inline void *
arena_alloc_aligned_uninit(Arena *arena, usize size, usize align)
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
        return nullptr;
    }

    ArenaChunk *c = arena_active_chunk(arena);
    if (c == nullptr)
    {
        c = arena_acquire_chunk(arena, size, align);
    }

    if (c->buf == nullptr)
    {
        (void)fprintf(
            stderr,
            "Arena OOM: null backing buffer (requested %zu bytes)\n",
            size
        );
        abort();
    }

    uptr  base         = (uptr)c->buf + c->offset;
    uptr  aligned_addr = align_up(base, align);
    bool  fits         = aligned_addr >= base;
    usize aligned      = fits ? (usize)(aligned_addr - (uptr)c->buf) : 0;

    if (!fits || size > c->cap || aligned > c->cap - size)
    {
        if (!arena->owning)
        {
            (void)fprintf(
                stderr,
                "Arena OOM: fixed buffer exhausted (requested %zu bytes, cap "
                "%zu, used %zu)\n",
                size,
                c->cap,
                c->offset
            );
            abort();
        }

        c            = arena_acquire_chunk(arena, size, align);
        base         = (uptr)c->buf;
        aligned_addr = align_up(base, align);
        if (aligned_addr < base)
        {
            (void)fprintf(stderr, "Arena error: alignment overflow\n");
            abort();
        }
        aligned = (usize)(aligned_addr - (uptr)c->buf);
    }

    void *ptr      = c->buf + aligned;
    c->prev_offset = aligned;
    c->offset      = aligned + size;
    return ptr;
}

NODISCARD static inline void *
arena_alloc_aligned(Arena *arena, usize size, usize align)
{
    void *ptr = arena_alloc_aligned_uninit(arena, size, align);
    if (ptr != nullptr && size > 0)
    {
        memset(ptr, 0, size);
    }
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

NODISCARD static inline void *arena_alloc_uninit(Arena *arena, usize size)
{
    return arena_alloc_aligned_uninit(arena, size, ARENA_DEFAULT_ALIGN);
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
    if (!is_power_of_two(align))
    {
        (void)fprintf(
            stderr,
            "Arena error: alignment %zu is not a power of two\n",
            align
        );
        abort();
    }

    if (new_size == 0)
    {
        ArenaChunk *c         = arena_active_chunk(arena);
        byte       *old_bytes = (byte *)old_ptr;
        if (old_ptr != nullptr && c != nullptr && c->buf != nullptr &&
            old_bytes == c->buf + c->prev_offset)
        {
            c->offset = c->prev_offset;
        }
        return nullptr;
    }

    if (old_ptr == nullptr || old_size == 0)
    {
        return arena_alloc_aligned(arena, new_size, align);
    }

    ArenaChunk *c         = arena_active_chunk(arena);
    byte       *old_bytes = (byte *)old_ptr;
    if (c != nullptr && c->buf != nullptr &&
        old_bytes == c->buf + c->prev_offset &&
        ((uptr)old_bytes & (align - 1)) == 0)
    {
        usize base = c->prev_offset;
        if (new_size <= c->cap && base <= c->cap - new_size)
        {
            if (new_size > old_size)
            {
                memset(old_bytes + old_size, 0, new_size - old_size);
            }
            c->offset = base + new_size;
            return old_ptr;
        }
    }

    void *new_ptr  = arena_alloc_aligned_uninit(arena, new_size, align);
    usize copy_len = MIN(old_size, new_size);
    if (copy_len > 0)
    {
        memcpy(new_ptr, old_ptr, copy_len);
    }
    if (new_size > old_size)
    {
        memset((byte *)new_ptr + old_size, 0, new_size - old_size);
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

    char *dst = (char *)arena_alloc_aligned_uninit(arena, s.len, alignof(char));
    memcpy(dst, s.ptr, s.len);

    return (Str){ .ptr = dst, .len = s.len };
}

NODISCARD static inline char *arena_push_cstr(Arena *arena, Str s)
{
    if (s.ptr == nullptr)
    {
        s.len = 0;
    }
    if (s.len == USIZE_MAX_VAL)
    {
        (void)fprintf(stderr, "Arena error: cstr length overflow\n");
        abort();
    }

    char *dst =
        (char *)arena_alloc_aligned_uninit(arena, s.len + 1, alignof(char));
    if (s.len > 0)
    {
        memcpy(dst, s.ptr, s.len);
    }
    dst[s.len] = '\0';

    return dst;
}

// === queries & temp savepoints ===

NODISCARD static inline usize arena_remaining(const Arena *arena)
{
    const ArenaChunk *c = arena_active_chunk_const(arena);
    return c != nullptr ? (c->cap - c->offset) : 0;
}

NODISCARD static inline usize arena_used(const Arena *arena)
{
    if (!arena->owning)
    {
        return arena->inline_chunk.offset;
    }
    usize total = 0;
    for (const ArenaChunk *c = arena->first; c != nullptr; c = c->next)
    {
        total += c->offset;
        if (c == arena->cur)
        {
            break;
        }
    }
    return total;
}

NODISCARD static inline usize arena_total_cap(const Arena *arena)
{
    if (!arena->owning)
    {
        return arena->inline_chunk.cap;
    }
    usize total = 0;
    for (const ArenaChunk *c = arena->first; c != nullptr; c = c->next)
    {
        total += c->cap;
    }
    return total;
}

NODISCARD static inline ArenaTemp arena_temp_begin(Arena *arena)
{
    if (arena->owning)
    {
        return (ArenaTemp){
            .arena       = arena,
            .chunk       = arena->cur,
            .offset      = arena->cur != nullptr ? arena->cur->offset : 0,
            .prev_offset = arena->cur != nullptr ? arena->cur->prev_offset : 0,
        };
    }

    return (ArenaTemp){
        .arena       = arena,
        .chunk       = nullptr,
        .offset      = arena->inline_chunk.offset,
        .prev_offset = arena->inline_chunk.prev_offset,
    };
}

static inline void arena_temp_end(ArenaTemp temp)
{
    if (temp.arena->owning)
    {
        if (temp.chunk != nullptr)
        {
            temp.arena->cur         = temp.chunk;
            temp.chunk->offset      = temp.offset;
            temp.chunk->prev_offset = temp.prev_offset;
            for (ArenaChunk *c = temp.chunk->next; c != nullptr; c = c->next)
            {
                c->offset      = 0;
                c->prev_offset = 0;
            }
        }
        else
        {
            temp.arena->cur = temp.arena->first;
            for (ArenaChunk *c = temp.arena->first; c != nullptr; c = c->next)
            {
                c->offset      = 0;
                c->prev_offset = 0;
            }
        }
    }
    else
    {
        temp.arena->inline_chunk.offset      = temp.offset;
        temp.arena->inline_chunk.prev_offset = temp.prev_offset;
    }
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
