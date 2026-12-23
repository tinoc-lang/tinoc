// vec.h — Arena-backed dynamic array (`Vec(T)`) macro and common vector
// typedefs (`ByteVec`, `U32Vec`, `StrVec`, etc.).

#pragma once

#include "arena.h"
#include "types.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// === constants & type constructors ===

constexpr usize VEC_INITIAL_CAP = 8;

#define Vec(T) \
    struct \
    { \
        T    *items; \
        usize len; \
        usize cap; \
    }

typedef Vec(u8) ByteVec;
typedef Vec(u32) U32Vec;
typedef Vec(i32) I32Vec;
typedef Vec(usize) UsizeVec;
typedef Vec(Str) StrVec;

// === internal growth helper ===

NODISCARD static inline void *vec_grow_impl(
    Arena *arena,
    void  *old_ptr,
    usize  old_cap,
    usize  new_cap,
    usize  elem_size,
    usize  elem_align
)
{
    if (elem_size > 0 && new_cap > USIZE_MAX_VAL / elem_size)
    {
        (void)fprintf(stderr, "Vec error: capacity overflow\n");
        abort();
    }

    usize old_bytes = old_cap * elem_size;
    usize new_bytes = new_cap * elem_size;

    if (arena != nullptr)
    {
        return arena_realloc_aligned(
            arena,
            old_ptr,
            old_bytes,
            new_bytes,
            elem_align
        );
    }

    if (elem_align > alignof(max_align_t))
    {
        (void)fprintf(
            stderr,
            "Vec error: over-aligned heap element (%zu > %zu)\n",
            elem_align,
            alignof(max_align_t)
        );
        abort();
    }

    if (new_bytes == 0)
    {
        free(old_ptr);
        return nullptr;
    }

    void *new_ptr = realloc(old_ptr, new_bytes);
    if (new_ptr == nullptr)
    {
        (void)fprintf(
            stderr,
            "Vec OOM: failed to reallocate %zu bytes\n",
            new_bytes
        );
        abort();
    }

    if (new_bytes > old_bytes)
    {
        memset((byte *)new_ptr + old_bytes, 0, new_bytes - old_bytes);
    }

    return new_ptr;
}

// === queries ===

#define vec_is_empty(v) ((v).len == 0)
#define vec_bytes(v)    ((v).len * sizeof(*(v).items))
#define vec_last(v)     ((v).items[(v).len - 1])
#define vec_last_ptr(v) ((v).len > 0 ? &(v).items[(v).len - 1] : nullptr)

// === capacity & lifecycle ===

#define vec_reserve(v_ptr, arena, min_cap) \
    do \
    { \
        typeof(v_ptr) vec_res_v_   = (v_ptr); \
        usize         vec_res_min_ = (usize)(min_cap); \
        if (vec_res_min_ > vec_res_v_->cap) \
        { \
            usize vec_res_cap_ = \
                vec_res_v_->cap == 0 ? VEC_INITIAL_CAP : vec_res_v_->cap; \
            while (vec_res_cap_ < vec_res_min_) \
            { \
                if (vec_res_cap_ > USIZE_MAX_VAL / 2) \
                { \
                    (void)fprintf(stderr, "Vec error: capacity overflow\n"); \
                    abort(); \
                } \
                vec_res_cap_ *= 2; \
            } \
            vec_res_v_->items = (typeof(vec_res_v_->items))vec_grow_impl( \
                (arena), \
                vec_res_v_->items, \
                vec_res_v_->cap, \
                vec_res_cap_, \
                sizeof(*vec_res_v_->items), \
                alignof(typeof_unqual(*vec_res_v_->items)) \
            ); \
            vec_res_v_->cap = vec_res_cap_; \
        } \
    } while (0)

#define vec_resize(v_ptr, arena, new_len) \
    do \
    { \
        typeof(v_ptr) vec_rsz_v_   = (v_ptr); \
        usize         vec_rsz_old_ = vec_rsz_v_->len; \
        usize         vec_rsz_len_ = (usize)(new_len); \
        vec_reserve(vec_rsz_v_, (arena), vec_rsz_len_); \
        if (vec_rsz_len_ > vec_rsz_old_) \
        { \
            memset( \
                vec_rsz_v_->items + vec_rsz_old_, \
                0, \
                (vec_rsz_len_ - vec_rsz_old_) * sizeof(*vec_rsz_v_->items) \
            ); \
        } \
        vec_rsz_v_->len = vec_rsz_len_; \
    } while (0)

#define vec_clear(v_ptr) \
    do \
    { \
        (v_ptr)->len = 0; \
    } while (0)

#define vec_free(v_ptr, arena) \
    do \
    { \
        typeof(v_ptr) vec_free_v_ = (v_ptr); \
        if ((arena) == nullptr) \
        { \
            free(vec_free_v_->items); \
        } \
        *vec_free_v_ = (typeof_unqual(*vec_free_v_)){}; \
    } while (0)

// === insertion & removal ===

#define vec_push(v_ptr, arena, val) \
    do \
    { \
        typeof(v_ptr) vec_push_v_                        = (v_ptr); \
        typeof_unqual(*vec_push_v_->items) vec_push_val_ = (val); \
        if (vec_push_v_->len >= vec_push_v_->cap) \
        { \
            if (vec_push_v_->cap > USIZE_MAX_VAL / 2) \
            { \
                (void)fprintf(stderr, "Vec error: capacity overflow\n"); \
                abort(); \
            } \
            usize vec_push_cap_ = vec_push_v_->cap == 0 \
                                      ? VEC_INITIAL_CAP \
                                      : vec_push_v_->cap * 2; \
            vec_push_v_->items  = (typeof(vec_push_v_->items))vec_grow_impl( \
                (arena), \
                vec_push_v_->items, \
                vec_push_v_->cap, \
                vec_push_cap_, \
                sizeof(*vec_push_v_->items), \
                alignof(typeof_unqual(*vec_push_v_->items)) \
            ); \
            vec_push_v_->cap = vec_push_cap_; \
        } \
        vec_push_v_->items[vec_push_v_->len++] = vec_push_val_; \
    } while (0)

#define vec_extend(v_ptr, arena, src_ptr, count) \
    do \
    { \
        typeof(v_ptr) vec_ext_v_   = (v_ptr); \
        const void   *vec_ext_src_ = (src_ptr); \
        usize         vec_ext_cnt_ = (usize)(count); \
        if (vec_ext_cnt_ > 0 && vec_ext_src_ != nullptr) \
        { \
            if (vec_ext_cnt_ > USIZE_MAX_VAL - vec_ext_v_->len) \
            { \
                (void)fprintf(stderr, "Vec error: capacity overflow\n"); \
                abort(); \
            } \
            bool  vec_ext_self_ = false; \
            usize vec_ext_off_  = 0; \
            if (vec_ext_v_->items != nullptr && vec_ext_v_->cap > 0) \
            { \
                uptr vec_ext_p_  = (uptr)vec_ext_src_; \
                uptr vec_ext_lo_ = (uptr)vec_ext_v_->items; \
                uptr vec_ext_hi_ = \
                    vec_ext_lo_ + \
                    vec_ext_v_->cap * sizeof(*vec_ext_v_->items); \
                if (vec_ext_p_ >= vec_ext_lo_ && vec_ext_p_ < vec_ext_hi_) \
                { \
                    vec_ext_self_ = true; \
                    vec_ext_off_  = (usize)(vec_ext_p_ - vec_ext_lo_); \
                } \
            } \
            vec_reserve(vec_ext_v_, (arena), vec_ext_v_->len + vec_ext_cnt_); \
            if (vec_ext_self_) \
            { \
                vec_ext_src_ = (const byte *)vec_ext_v_->items + vec_ext_off_; \
            } \
            memmove( \
                vec_ext_v_->items + vec_ext_v_->len, \
                vec_ext_src_, \
                vec_ext_cnt_ * sizeof(*vec_ext_v_->items) \
            ); \
            vec_ext_v_->len += vec_ext_cnt_; \
        } \
    } while (0)

#define vec_pop(v_ptr) \
    do \
    { \
        typeof(v_ptr) vec_pop_v_ = (v_ptr); \
        if (vec_pop_v_->len > 0) \
        { \
            vec_pop_v_->len--; \
        } \
    } while (0)

#define vec_swap_remove(v_ptr, idx) \
    do \
    { \
        typeof(v_ptr) vec_swp_v_   = (v_ptr); \
        usize         vec_swp_idx_ = (usize)(idx); \
        if (vec_swp_idx_ < vec_swp_v_->len) \
        { \
            vec_swp_v_->len--; \
            if (vec_swp_idx_ != vec_swp_v_->len) \
            { \
                vec_swp_v_->items[vec_swp_idx_] = \
                    vec_swp_v_->items[vec_swp_v_->len]; \
            } \
        } \
    } while (0)

#define vec_ordered_remove(v_ptr, idx) \
    do \
    { \
        typeof(v_ptr) vec_ord_v_   = (v_ptr); \
        usize         vec_ord_idx_ = (usize)(idx); \
        if (vec_ord_idx_ < vec_ord_v_->len) \
        { \
            usize vec_ord_rem_ = vec_ord_v_->len - vec_ord_idx_ - 1; \
            if (vec_ord_rem_ > 0) \
            { \
                memmove( \
                    vec_ord_v_->items + vec_ord_idx_, \
                    vec_ord_v_->items + vec_ord_idx_ + 1, \
                    vec_ord_rem_ * sizeof(*vec_ord_v_->items) \
                ); \
            } \
            vec_ord_v_->len--; \
        } \
    } while (0)
