#pragma once

#include "arena.h"
#include "str.h"
#include "types.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// === constants & hash helpers ===

constexpr usize MAP_INITIAL_CAP = 16;

NODISCARD static inline u64 u64_hash(u64 x)
{
    x ^= x >> 30;
    x *= 0xBF58476D1CE4E5B9ULL;
    x ^= x >> 27;
    x *= 0x94D049BB133111EBULL;
    x ^= x >> 31;
    return x;
}

// === string-keyed open-addressing map ===

typedef struct
{
    Str  key;
    u64  val;
    u64  hash;
    bool occupied;
} StrMapEntry;

typedef struct
{
    Arena       *arena;
    StrMapEntry *slots;
    usize        len;
    usize        cap;
} StrMap;

NODISCARD static inline StrMap strmap_init(Arena *arena)
{
    return (StrMap){
        .arena = arena,
        .slots = nullptr,
        .len   = 0,
        .cap   = 0,
    };
}

static inline void strmap_grow(StrMap *map)
{
    usize new_cap = map->cap == 0 ? MAP_INITIAL_CAP : map->cap * 2;
    if (map->cap > USIZE_MAX_VAL / 2)
    {
        (void)fprintf(stderr, "StrMap error: capacity overflow\n");
        abort();
    }

    StrMapEntry *new_slots = nullptr;
    if (map->arena != nullptr)
    {
        new_slots = arena_push_array(map->arena, StrMapEntry, new_cap);
    }
    else
    {
        new_slots = (StrMapEntry *)calloc(new_cap, sizeof(StrMapEntry));
        if (new_slots == nullptr)
        {
            (void)fprintf(
                stderr,
                "StrMap OOM: failed to allocate %zu slots\n",
                new_cap
            );
            abort();
        }
    }

    usize mask = new_cap - 1;
    for (usize i = 0; i < map->cap; i++)
    {
        if (!map->slots[i].occupied)
        {
            continue;
        }

        usize idx = (usize)(map->slots[i].hash & mask);
        while (new_slots[idx].occupied)
        {
            idx = (idx + 1) & mask;
        }
        new_slots[idx] = map->slots[i];
    }

    if (map->arena == nullptr)
    {
        free(map->slots);
    }

    map->slots = new_slots;
    map->cap   = new_cap;
}

// Inserts or updates `key`. Returns true if newly inserted, false if updated.
static inline bool strmap_put(StrMap *map, Str key, u64 val)
{
    if ((map->len + 1) * 4 > map->cap * 3)
    {
        strmap_grow(map);
    }

    u64   h    = str_hash(key);
    usize mask = map->cap - 1;
    usize idx  = (usize)(h & mask);

    while (map->slots[idx].occupied)
    {
        if (map->slots[idx].hash == h && str_eq(map->slots[idx].key, key))
        {
            map->slots[idx].val = val;
            return false;
        }
        idx = (idx + 1) & mask;
    }

    map->slots[idx] = (StrMapEntry){
        .key      = key,
        .val      = val,
        .hash     = h,
        .occupied = true,
    };
    map->len++;
    return true;
}

NODISCARD static inline const StrMapEntry *
strmap_get_entry(const StrMap *map, Str key)
{
    if (map->cap == 0 || map->len == 0)
    {
        return nullptr;
    }

    u64   h    = str_hash(key);
    usize mask = map->cap - 1;
    usize idx  = (usize)(h & mask);

    while (map->slots[idx].occupied)
    {
        if (map->slots[idx].hash == h && str_eq(map->slots[idx].key, key))
        {
            return &map->slots[idx];
        }
        idx = (idx + 1) & mask;
    }

    return nullptr;
}

NODISCARD static inline bool
strmap_get(const StrMap *map, Str key, u64 *out_val)
{
    const StrMapEntry *entry = strmap_get_entry(map, key);
    if (entry == nullptr)
    {
        return false;
    }

    if (out_val != nullptr)
    {
        *out_val = entry->val;
    }
    return true;
}

NODISCARD static inline bool strmap_has(const StrMap *map, Str key)
{
    return strmap_get_entry(map, key) != nullptr;
}

static inline bool strmap_remove(StrMap *map, Str key)
{
    if (map->cap == 0 || map->len == 0)
    {
        return false;
    }

    u64   h    = str_hash(key);
    usize mask = map->cap - 1;
    usize idx  = (usize)(h & mask);

    while (map->slots[idx].occupied)
    {
        if (map->slots[idx].hash == h && str_eq(map->slots[idx].key, key))
        {
            map->slots[idx] = (StrMapEntry){};
            map->len--;

            usize hole = idx;
            usize j    = (hole + 1) & mask;
            while (map->slots[j].occupied)
            {
                usize ideal     = (usize)(map->slots[j].hash & mask);
                usize dist_hole = (hole - ideal) & mask;
                usize dist_j    = (j - ideal) & mask;
                if (dist_hole < dist_j)
                {
                    map->slots[hole] = map->slots[j];
                    map->slots[j]    = (StrMapEntry){};
                    hole             = j;
                }
                j = (j + 1) & mask;
            }
            return true;
        }
        idx = (idx + 1) & mask;
    }

    return false;
}

static inline void strmap_clear(StrMap *map)
{
    if (map->slots != nullptr && map->cap > 0)
    {
        memset(map->slots, 0, map->cap * sizeof(StrMapEntry));
    }
    map->len = 0;
}

static inline void strmap_free(StrMap *map)
{
    if (map->arena == nullptr)
    {
        free(map->slots);
    }
    *map = (StrMap){};
}

// === typed convenience wrappers for StrMap ===

static inline bool strmap_put_u32(StrMap *map, Str key, u32 val)
{
    return strmap_put(map, key, (u64)val);
}

NODISCARD static inline bool
strmap_get_u32(const StrMap *map, Str key, u32 *out_val)
{
    u64 raw = 0;
    if (!strmap_get(map, key, &raw))
    {
        return false;
    }

    if (out_val != nullptr)
    {
        *out_val = (u32)raw;
    }
    return true;
}

static inline bool strmap_put_ptr(StrMap *map, Str key, const void *ptr)
{
    return strmap_put(map, key, (u64)(uptr)ptr);
}

NODISCARD static inline void *strmap_get_ptr(const StrMap *map, Str key)
{
    u64 raw = 0;
    if (!strmap_get(map, key, &raw))
    {
        return nullptr;
    }

    return (void *)(uptr)raw;
}

// === integer-keyed open-addressing map ===

typedef struct
{
    u64  key;
    u64  val;
    bool occupied;
} U64MapEntry;

typedef struct
{
    Arena       *arena;
    U64MapEntry *slots;
    usize        len;
    usize        cap;
} U64Map;

NODISCARD static inline U64Map u64map_init(Arena *arena)
{
    return (U64Map){
        .arena = arena,
        .slots = nullptr,
        .len   = 0,
        .cap   = 0,
    };
}

static inline void u64map_grow(U64Map *map)
{
    usize new_cap = map->cap == 0 ? MAP_INITIAL_CAP : map->cap * 2;
    if (map->cap > USIZE_MAX_VAL / 2)
    {
        (void)fprintf(stderr, "U64Map error: capacity overflow\n");
        abort();
    }

    U64MapEntry *new_slots = nullptr;
    if (map->arena != nullptr)
    {
        new_slots = arena_push_array(map->arena, U64MapEntry, new_cap);
    }
    else
    {
        new_slots = (U64MapEntry *)calloc(new_cap, sizeof(U64MapEntry));
        if (new_slots == nullptr)
        {
            (void)fprintf(
                stderr,
                "U64Map OOM: failed to allocate %zu slots\n",
                new_cap
            );
            abort();
        }
    }

    usize mask = new_cap - 1;
    for (usize i = 0; i < map->cap; i++)
    {
        if (!map->slots[i].occupied)
        {
            continue;
        }

        usize idx = (usize)(u64_hash(map->slots[i].key) & mask);
        while (new_slots[idx].occupied)
        {
            idx = (idx + 1) & mask;
        }
        new_slots[idx] = map->slots[i];
    }

    if (map->arena == nullptr)
    {
        free(map->slots);
    }

    map->slots = new_slots;
    map->cap   = new_cap;
}

static inline bool u64map_put(U64Map *map, u64 key, u64 val)
{
    if ((map->len + 1) * 4 > map->cap * 3)
    {
        u64map_grow(map);
    }

    usize mask = map->cap - 1;
    usize idx  = (usize)(u64_hash(key) & mask);

    while (map->slots[idx].occupied)
    {
        if (map->slots[idx].key == key)
        {
            map->slots[idx].val = val;
            return false;
        }
        idx = (idx + 1) & mask;
    }

    map->slots[idx] = (U64MapEntry){
        .key      = key,
        .val      = val,
        .occupied = true,
    };
    map->len++;
    return true;
}

NODISCARD static inline bool
u64map_get(const U64Map *map, u64 key, u64 *out_val)
{
    if (map->cap == 0 || map->len == 0)
    {
        return false;
    }

    usize mask = map->cap - 1;
    usize idx  = (usize)(u64_hash(key) & mask);

    while (map->slots[idx].occupied)
    {
        if (map->slots[idx].key == key)
        {
            if (out_val != nullptr)
            {
                *out_val = map->slots[idx].val;
            }
            return true;
        }
        idx = (idx + 1) & mask;
    }

    return false;
}

NODISCARD static inline bool u64map_has(const U64Map *map, u64 key)
{
    return u64map_get(map, key, nullptr);
}

static inline bool u64map_remove(U64Map *map, u64 key)
{
    if (map->cap == 0 || map->len == 0)
    {
        return false;
    }

    usize mask = map->cap - 1;
    usize idx  = (usize)(u64_hash(key) & mask);

    while (map->slots[idx].occupied)
    {
        if (map->slots[idx].key == key)
        {
            map->slots[idx] = (U64MapEntry){};
            map->len--;

            usize hole = idx;
            usize j    = (hole + 1) & mask;
            while (map->slots[j].occupied)
            {
                usize ideal     = (usize)(u64_hash(map->slots[j].key) & mask);
                usize dist_hole = (hole - ideal) & mask;
                usize dist_j    = (j - ideal) & mask;
                if (dist_hole < dist_j)
                {
                    map->slots[hole] = map->slots[j];
                    map->slots[j]    = (U64MapEntry){};
                    hole             = j;
                }
                j = (j + 1) & mask;
            }
            return true;
        }
        idx = (idx + 1) & mask;
    }

    return false;
}

static inline void u64map_clear(U64Map *map)
{
    if (map->slots != nullptr && map->cap > 0)
    {
        memset(map->slots, 0, map->cap * sizeof(U64MapEntry));
    }
    map->len = 0;
}

static inline void u64map_free(U64Map *map)
{
    if (map->arena == nullptr)
    {
        free(map->slots);
    }
    *map = (U64Map){};
}

// === string interner ===

typedef struct
{
    Arena *arena;
    StrMap map;
} StrPool;

NODISCARD static inline StrPool strpool_init(Arena *arena)
{
    return (StrPool){
        .arena = arena,
        .map   = strmap_init(arena),
    };
}

NODISCARD static inline Str strpool_intern(StrPool *pool, Str s)
{
    if (s.len == 0 || s.ptr == nullptr)
    {
        return STR_EMPTY;
    }

    const StrMapEntry *existing = strmap_get_entry(&pool->map, s);
    if (existing != nullptr)
    {
        return existing->key;
    }

    Str canonical = arena_push_str(pool->arena, s);
    u32 id        = (u32)pool->map.len;
    (void)strmap_put_u32(&pool->map, canonical, id);
    return canonical;
}

NODISCARD static inline Str strpool_intern_cstr(StrPool *pool, const char *cstr)
{
    return strpool_intern(pool, str_from_cstr(cstr));
}
