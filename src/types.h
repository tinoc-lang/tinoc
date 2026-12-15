// types.h — Core C23 primitive type aliases, limits, slices (`Str`),
// compiler version (`TINOC_VERSION`), and helper macros used everywhere.

#pragma once

#define TINOC_VERSION "beta-v1.0-p1"

#include <float.h>
#include <stddef.h>
#include <stdint.h>

#if !defined(__STDC_VERSION__) || __STDC_VERSION__ < 202311L
#error "Tinoc requires a C23 compiler (-std=c23)"
#endif

// === primitive types ===

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

typedef int8_t  i8;
typedef int16_t i16;
typedef int32_t i32;
typedef int64_t i64;

typedef float  f32;
typedef double f64;

typedef size_t    usize;
typedef ptrdiff_t isize;
typedef uintptr_t uptr;
typedef intptr_t  iptr;

typedef u8  byte;
typedef u8  b8;
typedef u32 b32;
typedef u32 rune;

static_assert(sizeof(u8) == 1 && sizeof(i8) == 1);
static_assert(sizeof(u16) == 2 && sizeof(i16) == 2);
static_assert(sizeof(u32) == 4 && sizeof(i32) == 4);
static_assert(sizeof(u64) == 8 && sizeof(i64) == 8);
static_assert(sizeof(f32) == 4 && sizeof(f64) == 8);
static_assert(sizeof(usize) == sizeof(void *));
static_assert(sizeof(isize) == sizeof(void *));
static_assert(sizeof(uptr) == sizeof(void *));

// === numeric limits & sentinels ===

constexpr u8    U8_MAX_VAL    = UINT8_MAX;
constexpr u16   U16_MAX_VAL   = UINT16_MAX;
constexpr u32   U32_MAX_VAL   = UINT32_MAX;
constexpr u64   U64_MAX_VAL   = UINT64_MAX;
constexpr usize USIZE_MAX_VAL = SIZE_MAX;

constexpr i8    I8_MIN_VAL    = INT8_MIN;
constexpr i8    I8_MAX_VAL    = INT8_MAX;
constexpr i16   I16_MIN_VAL   = INT16_MIN;
constexpr i16   I16_MAX_VAL   = INT16_MAX;
constexpr i32   I32_MIN_VAL   = INT32_MIN;
constexpr i32   I32_MAX_VAL   = INT32_MAX;
constexpr i64   I64_MIN_VAL   = INT64_MIN;
constexpr i64   I64_MAX_VAL   = INT64_MAX;
constexpr isize ISIZE_MIN_VAL = PTRDIFF_MIN;
constexpr isize ISIZE_MAX_VAL = PTRDIFF_MAX;

constexpr f32 F32_MIN_VAL = FLT_MIN;
constexpr f32 F32_MAX_VAL = FLT_MAX;
constexpr f32 F32_EPSILON = FLT_EPSILON;
constexpr f64 F64_MIN_VAL = DBL_MIN;
constexpr f64 F64_MAX_VAL = DBL_MAX;
constexpr f64 F64_EPSILON = DBL_EPSILON;

constexpr u32   INVALID_U32   = UINT32_MAX;
constexpr u64   INVALID_U64   = UINT64_MAX;
constexpr usize INVALID_INDEX = SIZE_MAX;

// === c23 attributes ===

#define NODISCARD    [[nodiscard]]
#define MAYBE_UNUSED [[maybe_unused]]
#define FALLTHROUGH  [[fallthrough]]
#define NORETURN     [[noreturn]]

// === basic slices ===

typedef struct
{
    const char *ptr;
    usize       len;
} Str;

typedef struct
{
    char *ptr;
    usize len;
} MutStr;

#define STR_LIT(lit) ((Str){ .ptr = (lit), .len = sizeof(lit) - 1 })
#define STR_EMPTY    ((Str){ .ptr = nullptr, .len = 0 })

// === memory & alignment ===

NODISCARD static inline usize kb(usize n)
{
    return n * 1024ULL;
}

NODISCARD static inline usize mb(usize n)
{
    return n * 1024ULL * 1024ULL;
}

NODISCARD static inline usize gb(usize n)
{
    return n * 1024ULL * 1024ULL * 1024ULL;
}

NODISCARD static inline bool is_power_of_two(usize x)
{
    return x != 0 && (x & (x - 1)) == 0;
}

NODISCARD static inline usize align_up(usize value, usize align)
{
    if (align == 0)
    {
        return value;
    }
    return (value + (align - 1)) & ~(align - 1);
}

NODISCARD static inline usize align_down(usize value, usize align)
{
    if (align == 0)
    {
        return value;
    }
    return value & ~(align - 1);
}

NODISCARD static inline void *align_ptr_up(void *ptr, usize align)
{
    return (void *)align_up((uptr)ptr, align);
}

// === type-safe math & utilities ===

#define ARRAY_LEN(arr) (sizeof(arr) / sizeof((arr)[0]))
#define UNUSED(x)      ((void)(x))

#define SWAP(a, b) \
    do \
    { \
        typeof(a) tinoc_swap_tmp_ = (a); \
        (a)                       = (b); \
        (b)                       = tinoc_swap_tmp_; \
    } while (0)

#define CONTAINER_OF(ptr, Type, member) \
    ((Type *)((byte *)(ptr) - offsetof(Type, member)))

static inline int min_i(int a, int b)
{
    return a < b ? a : b;
}

static inline unsigned int min_u(unsigned int a, unsigned int b)
{
    return a < b ? a : b;
}

static inline long min_l(long a, long b)
{
    return a < b ? a : b;
}

static inline unsigned long min_ul(unsigned long a, unsigned long b)
{
    return a < b ? a : b;
}

static inline long long min_ll(long long a, long long b)
{
    return a < b ? a : b;
}

static inline unsigned long long
min_ull(unsigned long long a, unsigned long long b)
{
    return a < b ? a : b;
}

static inline float min_f32(float a, float b)
{
    return a < b ? a : b;
}

static inline double min_f64(double a, double b)
{
    return a < b ? a : b;
}

static inline int max_i(int a, int b)
{
    return a > b ? a : b;
}

static inline unsigned int max_u(unsigned int a, unsigned int b)
{
    return a > b ? a : b;
}

static inline long max_l(long a, long b)
{
    return a > b ? a : b;
}

static inline unsigned long max_ul(unsigned long a, unsigned long b)
{
    return a > b ? a : b;
}

static inline long long max_ll(long long a, long long b)
{
    return a > b ? a : b;
}

static inline unsigned long long
max_ull(unsigned long long a, unsigned long long b)
{
    return a > b ? a : b;
}

static inline float max_f32(float a, float b)
{
    return a > b ? a : b;
}

static inline double max_f64(double a, double b)
{
    return a > b ? a : b;
}

static inline long long min_su(long long a, unsigned long long b)
{
    if (a < 0)
    {
        return a;
    }
    return (unsigned long long)a < b ? a : (long long)b;
}

static inline long long min_us(unsigned long long a, long long b)
{
    return min_su(b, a);
}

static inline unsigned long long max_su(long long a, unsigned long long b)
{
    if (a < 0)
    {
        return b;
    }
    return (unsigned long long)a > b ? (unsigned long long)a : b;
}

static inline unsigned long long max_us(unsigned long long a, long long b)
{
    return max_su(b, a);
}

#define TINOC_MIN_SAME(a, b) \
    _Generic((a) + (b), \
        int: min_i, \
        unsigned int: min_u, \
        long: min_l, \
        unsigned long: min_ul, \
        long long: min_ll, \
        unsigned long long: min_ull, \
        float: min_f32, \
        double: min_f64)

#define TINOC_MAX_SAME(a, b) \
    _Generic((a) + (b), \
        int: max_i, \
        unsigned int: max_u, \
        long: max_l, \
        unsigned long: max_ul, \
        long long: max_ll, \
        unsigned long long: max_ull, \
        float: max_f32, \
        double: max_f64)

#define MIN(a, b) \
    _Generic((a) + 0, \
        int: _Generic((b) + 0, \
            unsigned int: min_su, \
            unsigned long: min_su, \
            unsigned long long: min_su, \
            default: TINOC_MIN_SAME((a), (b))), \
        long: _Generic((b) + 0, \
            unsigned int: min_su, \
            unsigned long: min_su, \
            unsigned long long: min_su, \
            default: TINOC_MIN_SAME((a), (b))), \
        long long: _Generic((b) + 0, \
            unsigned int: min_su, \
            unsigned long: min_su, \
            unsigned long long: min_su, \
            default: TINOC_MIN_SAME((a), (b))), \
        unsigned int: _Generic((b) + 0, \
            int: min_us, \
            long: min_us, \
            long long: min_us, \
            default: TINOC_MIN_SAME((a), (b))), \
        unsigned long: _Generic((b) + 0, \
            int: min_us, \
            long: min_us, \
            long long: min_us, \
            default: TINOC_MIN_SAME((a), (b))), \
        unsigned long long: _Generic((b) + 0, \
            int: min_us, \
            long: min_us, \
            long long: min_us, \
            default: TINOC_MIN_SAME((a), (b))), \
        default: TINOC_MIN_SAME((a), (b)))((a), (b))

#define MAX(a, b) \
    _Generic((a) + 0, \
        int: _Generic((b) + 0, \
            unsigned int: max_su, \
            unsigned long: max_su, \
            unsigned long long: max_su, \
            default: TINOC_MAX_SAME((a), (b))), \
        long: _Generic((b) + 0, \
            unsigned int: max_su, \
            unsigned long: max_su, \
            unsigned long long: max_su, \
            default: TINOC_MAX_SAME((a), (b))), \
        long long: _Generic((b) + 0, \
            unsigned int: max_su, \
            unsigned long: max_su, \
            unsigned long long: max_su, \
            default: TINOC_MAX_SAME((a), (b))), \
        unsigned int: _Generic((b) + 0, \
            int: max_us, \
            long: max_us, \
            long long: max_us, \
            default: TINOC_MAX_SAME((a), (b))), \
        unsigned long: _Generic((b) + 0, \
            int: max_us, \
            long: max_us, \
            long long: max_us, \
            default: TINOC_MAX_SAME((a), (b))), \
        unsigned long long: _Generic((b) + 0, \
            int: max_us, \
            long: max_us, \
            long long: max_us, \
            default: TINOC_MAX_SAME((a), (b))), \
        default: TINOC_MAX_SAME((a), (b)))((a), (b))

#define CLAMP(val, lo, hi) MIN(MAX((val), (lo)), (hi))
