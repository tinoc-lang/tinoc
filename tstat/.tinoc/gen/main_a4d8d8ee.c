#if !defined(_WIN32) && !defined(_XOPEN_SOURCE) && !defined(_GNU_SOURCE)
#define _XOPEN_SOURCE 700
#endif
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdio.h>
#include <math.h>
#include <time.h>

#if defined(__GNUC__) || defined(__clang__) || defined(__TINYC__)
#define TNC_UNUSED __attribute__((unused))
#else
#define TNC_UNUSED
#endif

typedef struct {
    const uint8_t *ptr;
    size_t len;
} str_t;

TNC_UNUSED static inline bool tinoc_str_eq(str_t a, str_t b)
{
    return a.len == b.len && (a.len == 0 || memcmp(a.ptr, b.ptr, a.len) == 0);
}
TNC_UNUSED static inline void tinoc_trap(const char *msg)
{
    (void)fprintf(stderr, "tinoc runtime error: %s\n", msg);
    abort();
}
TNC_UNUSED static inline size_t tinoc_idx_s(int64_t idx, size_t len)
{
#ifndef TINOC_RELEASE
    if (idx < 0 || (uint64_t)idx >= (uint64_t)len) tinoc_trap("index out of bounds");
#else
    (void)len;
#endif
    return (size_t)idx;
}
TNC_UNUSED static inline size_t tinoc_idx_u(uint64_t idx, size_t len)
{
#ifndef TINOC_RELEASE
    if (idx >= (uint64_t)len) tinoc_trap("index out of bounds");
#else
    (void)len;
#endif
    return (size_t)idx;
}
TNC_UNUSED static inline size_t tinoc_bound_s(int64_t v)
{
#ifndef TINOC_RELEASE
    if (v < 0) tinoc_trap("negative slice bound");
#else
    if (v < 0) return 0;
#endif
    return (size_t)v;
}
TNC_UNUSED static inline const uint8_t *tinoc_str_at_s(str_t s, int64_t idx)
{ return s.ptr + tinoc_idx_s(idx, s.len); }
TNC_UNUSED static inline const uint8_t *tinoc_str_at_u(str_t s, uint64_t idx)
{ return s.ptr + tinoc_idx_u(idx, s.len); }
TNC_UNUSED static inline str_t tinoc_str_slice(str_t s, size_t lo, size_t hi)
{
    if (hi > s.len) hi = s.len;
    if (lo > hi) lo = hi;
    return (str_t){ .ptr = lo ? s.ptr + lo : s.ptr, .len = hi - lo };
}
TNC_UNUSED static inline str_t tinoc_str_tail(str_t s, size_t lo)
{
    if (lo > s.len) lo = s.len;
    return (str_t){ .ptr = lo ? s.ptr + lo : s.ptr, .len = s.len - lo };
}

static inline void tinoc_assert(bool cond, const char *msg)
{
    if (!cond)
    {
        (void)fprintf(stderr, "assertion failed: %s\n", msg);
        abort();
    }
}

TNC_UNUSED static inline int32_t tinoc_neg_i32(int32_t x) { return (int32_t)((uint32_t)0 - (uint32_t)(uint32_t)x); }
TNC_UNUSED static inline uint8_t tinoc_add_u8(uint8_t a, uint8_t b) { return (uint8_t)((uint32_t)(uint8_t)a + (uint32_t)(uint8_t)b); }
TNC_UNUSED static inline uint8_t tinoc_sub_u8(uint8_t a, uint8_t b) { return (uint8_t)((uint32_t)(uint8_t)a - (uint32_t)(uint8_t)b); }
TNC_UNUSED static inline uint64_t tinoc_add_u64(uint64_t a, uint64_t b) { return (uint64_t)((uint64_t)(uint64_t)a + (uint64_t)(uint64_t)b); }
TNC_UNUSED static inline uint64_t tinoc_mul_u64(uint64_t a, uint64_t b) { return (uint64_t)((uint64_t)(uint64_t)a * (uint64_t)(uint64_t)b); }
TNC_UNUSED static inline uint64_t tinoc_div_u64(uint64_t a, uint64_t b) {
#ifndef TINOC_RELEASE
    if (b == 0) tinoc_trap("division by zero");
#else
    if (b == 0) return 0;
#endif
    return (uint64_t)(a / b);
}
TNC_UNUSED static inline uint64_t tinoc_mod_u64(uint64_t a, uint64_t b) {
#ifndef TINOC_RELEASE
    if (b == 0) tinoc_trap("modulo by zero");
#else
    if (b == 0) return 0;
#endif
    return (uint64_t)(a % b);
}
TNC_UNUSED static inline void tinoc_mul_assign_u64(uint64_t *a, uint64_t b) { *a = tinoc_mul_u64(*a, b); }
TNC_UNUSED static inline size_t tinoc_add_usize(size_t a, size_t b) { return (size_t)((size_t)(size_t)a + (size_t)(size_t)b); }
TNC_UNUSED static inline size_t tinoc_sub_usize(size_t a, size_t b) { return (size_t)((size_t)(size_t)a - (size_t)(size_t)b); }
TNC_UNUSED static inline size_t tinoc_mul_usize(size_t a, size_t b) { return (size_t)((size_t)(size_t)a * (size_t)(size_t)b); }
typedef int32_t tnc_m4__MemErr;
#define tnc_m4__MemErr_OutOfMemory ((tnc_m4__MemErr)1LL)
#define tnc_m4__MemErr_InvalidAlign ((tnc_m4__MemErr)2LL)
#define tnc_m4__MemErr_Overflow ((tnc_m4__MemErr)3LL)
#define tnc_m4__MemErr_BufferTooSmall ((tnc_m4__MemErr)4LL)

typedef int32_t tnc_m9__Utf8Err;
#define tnc_m9__Utf8Err_Empty ((tnc_m9__Utf8Err)1LL)
#define tnc_m9__Utf8Err_InvalidByte ((tnc_m9__Utf8Err)2LL)
#define tnc_m9__Utf8Err_Truncated ((tnc_m9__Utf8Err)3LL)
#define tnc_m9__Utf8Err_Overlong ((tnc_m9__Utf8Err)4LL)
#define tnc_m9__Utf8Err_InvalidCodepoint ((tnc_m9__Utf8Err)5LL)
#define tnc_m9__Utf8Err_BufferTooSmall ((tnc_m9__Utf8Err)6LL)

typedef int32_t tnc_m8__ParseErr;
#define tnc_m8__ParseErr_Empty ((tnc_m8__ParseErr)1LL)
#define tnc_m8__ParseErr_InvalidDigit ((tnc_m8__ParseErr)2LL)
#define tnc_m8__ParseErr_Overflow ((tnc_m8__ParseErr)3LL)

typedef int32_t tnc_m11__Color;
#define tnc_m11__Color_Red ((tnc_m11__Color)0LL)
#define tnc_m11__Color_Green ((tnc_m11__Color)1LL)
#define tnc_m11__Color_Blue ((tnc_m11__Color)2LL)

typedef int32_t tnc_m10__TokenKind;
#define tnc_m10__TokenKind_Ident ((tnc_m10__TokenKind)0LL)
#define tnc_m10__TokenKind_Number ((tnc_m10__TokenKind)1LL)
#define tnc_m10__TokenKind_Plus ((tnc_m10__TokenKind)2LL)

typedef int32_t tnc_m12__ColorTag;
#define tnc_m12__ColorTag_Red ((tnc_m12__ColorTag)0LL)
#define tnc_m12__ColorTag_Green ((tnc_m12__ColorTag)1LL)
#define tnc_m12__ColorTag_Blue ((tnc_m12__ColorTag)2LL)

typedef int32_t tnc_m15__MathErr;
#define tnc_m15__MathErr_Overflow ((tnc_m15__MathErr)1LL)
#define tnc_m15__MathErr_Underflow ((tnc_m15__MathErr)2LL)
#define tnc_m15__MathErr_DivisionByZero ((tnc_m15__MathErr)3LL)

typedef int32_t tnc_m18__Color;
#define tnc_m18__Color_Default ((tnc_m18__Color)0LL)
#define tnc_m18__Color_Black ((tnc_m18__Color)1LL)
#define tnc_m18__Color_Red ((tnc_m18__Color)2LL)
#define tnc_m18__Color_Green ((tnc_m18__Color)3LL)
#define tnc_m18__Color_Yellow ((tnc_m18__Color)4LL)
#define tnc_m18__Color_Blue ((tnc_m18__Color)5LL)
#define tnc_m18__Color_Magenta ((tnc_m18__Color)6LL)
#define tnc_m18__Color_Cyan ((tnc_m18__Color)7LL)
#define tnc_m18__Color_White ((tnc_m18__Color)8LL)
#define tnc_m18__Color_BrightBlack ((tnc_m18__Color)9LL)
#define tnc_m18__Color_BrightRed ((tnc_m18__Color)10LL)
#define tnc_m18__Color_BrightGreen ((tnc_m18__Color)11LL)
#define tnc_m18__Color_BrightYellow ((tnc_m18__Color)12LL)
#define tnc_m18__Color_BrightBlue ((tnc_m18__Color)13LL)
#define tnc_m18__Color_BrightMagenta ((tnc_m18__Color)14LL)
#define tnc_m18__Color_BrightCyan ((tnc_m18__Color)15LL)
#define tnc_m18__Color_BrightWhite ((tnc_m18__Color)16LL)

typedef int32_t tnc_m20__SampleKind;
#define tnc_m20__SampleKind_Alpha ((tnc_m20__SampleKind)0LL)
#define tnc_m20__SampleKind_Beta ((tnc_m20__SampleKind)1LL)

typedef int32_t tnc_m23__Level;
#define tnc_m23__Level_Info ((tnc_m23__Level)0LL)
#define tnc_m23__Level_Warn ((tnc_m23__Level)1LL)
#define tnc_m23__Level_Err ((tnc_m23__Level)2LL)

typedef int32_t tnc_m23__SampleErr;
#define tnc_m23__SampleErr_NotFound ((tnc_m23__SampleErr)1LL)
#define tnc_m23__SampleErr_Timeout ((tnc_m23__SampleErr)2LL)

typedef int32_t tnc_m24__IoErr;
#define tnc_m24__IoErr_ReadFailed ((tnc_m24__IoErr)1LL)
#define tnc_m24__IoErr_WriteFailed ((tnc_m24__IoErr)2LL)
#define tnc_m24__IoErr_InvalidFd ((tnc_m24__IoErr)3LL)

typedef int32_t tnc_m24__IoTestMode;
#define tnc_m24__IoTestMode_Fast ((tnc_m24__IoTestMode)0LL)
#define tnc_m24__IoTestMode_Safe ((tnc_m24__IoTestMode)1LL)

typedef int32_t tnc_m25__FsErr;
#define tnc_m25__FsErr_OpenFailed ((tnc_m25__FsErr)1LL)
#define tnc_m25__FsErr_ReadFailed ((tnc_m25__FsErr)2LL)
#define tnc_m25__FsErr_WriteFailed ((tnc_m25__FsErr)3LL)
#define tnc_m25__FsErr_SeekFailed ((tnc_m25__FsErr)4LL)
#define tnc_m25__FsErr_RemoveFailed ((tnc_m25__FsErr)5LL)
#define tnc_m25__FsErr_RenameFailed ((tnc_m25__FsErr)6LL)
#define tnc_m25__FsErr_MkdirFailed ((tnc_m25__FsErr)7LL)
#define tnc_m25__FsErr_RmdirFailed ((tnc_m25__FsErr)8LL)
#define tnc_m25__FsErr_StatFailed ((tnc_m25__FsErr)9LL)
#define tnc_m25__FsErr_Closed ((tnc_m25__FsErr)10LL)

typedef int32_t tnc_m26__OsErr;
#define tnc_m26__OsErr_EnvFailed ((tnc_m26__OsErr)1LL)
#define tnc_m26__OsErr_GetCwdFailed ((tnc_m26__OsErr)2LL)
#define tnc_m26__OsErr_ChdirFailed ((tnc_m26__OsErr)3LL)
#define tnc_m26__OsErr_SpawnFailed ((tnc_m26__OsErr)4LL)

typedef int32_t tnc_m27__CliErr;
#define tnc_m27__CliErr_MissingFile ((tnc_m27__CliErr)1LL)
#define tnc_m27__CliErr_MissingValue ((tnc_m27__CliErr)2LL)
#define tnc_m27__CliErr_InvalidNumber ((tnc_m27__CliErr)3LL)
#define tnc_m27__CliErr_UnknownFlag ((tnc_m27__CliErr)4LL)

typedef struct tnc_m4__Arena tnc_m4__Arena;
typedef struct tnc_m4__ArenaTemp tnc_m4__ArenaTemp;
typedef struct tnc_m4__Allocator tnc_m4__Allocator;
typedef struct tnc_m4__FixedBufferAllocator tnc_m4__FixedBufferAllocator;
typedef struct tnc_m4__PoolNode tnc_m4__PoolNode;
typedef struct tnc_m4__PoolAllocator tnc_m4__PoolAllocator;
typedef struct tnc_m4__TrackingAllocator tnc_m4__TrackingAllocator;
typedef struct tnc_m6__Point tnc_m6__Point;
typedef struct tnc_m9__DecodedChar tnc_m9__DecodedChar;
typedef struct tnc_m9__CodepointIter tnc_m9__CodepointIter;
typedef struct tnc_m8__SplitIter tnc_m8__SplitIter;
typedef struct tnc_m8__SplitByteIter tnc_m8__SplitByteIter;
typedef struct tnc_m8__LineIter tnc_m8__LineIter;
typedef struct tnc_m7__String tnc_m7__String;
typedef struct tnc_m11__Hasher tnc_m11__Hasher;
typedef struct tnc_m14__BitSet tnc_m14__BitSet;
typedef struct tnc_m10__HashMap__str__u32 tnc_m10__HashMap__str__u32;
typedef struct tnc_m6__Vec__str tnc_m6__Vec__str;
typedef struct tnc_m16__StrPool tnc_m16__StrPool;
typedef struct tnc_m17__Rng tnc_m17__Rng;
typedef struct tnc_m18__TermSize tnc_m18__TermSize;
typedef struct tnc_m19__Duration tnc_m19__Duration;
typedef struct tnc_m19__Instant tnc_m19__Instant;
typedef struct tnc_m19__Stopwatch tnc_m19__Stopwatch;
typedef struct tnc_m22__PathExtSplit tnc_m22__PathExtSplit;
typedef struct tnc_m23__Vec2 tnc_m23__Vec2;
typedef struct tnc_m23__UserRec tnc_m23__UserRec;
typedef struct tnc_m24__IoTestPoint tnc_m24__IoTestPoint;
typedef struct tnc_m25__File tnc_m25__File;
typedef struct tnc_m26__CmdResult tnc_m26__CmdResult;
typedef struct tnc_m27__CliConfig tnc_m27__CliConfig;
typedef struct tnc_m28__MatchLine tnc_m28__MatchLine;
typedef struct tnc_m29__FileStats tnc_m29__FileStats;
typedef struct tnc_m29__WordCount tnc_m29__WordCount;
typedef struct tnc_m6__Vec__tnc_m29__WordCount tnc_m6__Vec__tnc_m29__WordCount;
typedef struct tnc_m6__Vec__tnc_m28__MatchLine tnc_m6__Vec__tnc_m28__MatchLine;
typedef struct tnc_m6__Vec__u8 tnc_m6__Vec__u8;
typedef struct tnc_m3__Option__tnc_m7__String tnc_m3__Option__tnc_m7__String;
typedef struct tnc_m3__Option__u32 tnc_m3__Option__u32;
typedef struct tnc_m10__MapSlot__str__u32 tnc_m10__MapSlot__str__u32;
typedef struct tnc_m3__Option__u8 tnc_m3__Option__u8;
typedef struct tnc_m3__Option__usize tnc_m3__Option__usize;
typedef struct tnc_m3__Option__str tnc_m3__Option__str;
typedef struct tnc_m3__Option__i32 tnc_m3__Option__i32;
typedef struct tnc_m3__Option__bool tnc_m3__Option__bool;
typedef struct tnc_m3__Option__u64 tnc_m3__Option__u64;
typedef struct tnc_m3__Option__f64 tnc_m3__Option__f64;
typedef struct tnc_m3__Option__tnc_m3__Option__i32 tnc_m3__Option__tnc_m3__Option__i32;
typedef struct tnc_m3__Option__char tnc_m3__Option__char;
typedef struct tnc_m6__Vec__i32 tnc_m6__Vec__i32;
typedef struct tnc_m6__Vec__tnc_m6__Point tnc_m6__Vec__tnc_m6__Point;
typedef struct tnc_m6__Vec__i64 tnc_m6__Vec__i64;
typedef struct tnc_m10__HashMap__str__i32 tnc_m10__HashMap__str__i32;
typedef struct tnc_m10__MapSlot__str__i32 tnc_m10__MapSlot__str__i32;
typedef struct tnc_m10__HashMap__i32__i32 tnc_m10__HashMap__i32__i32;
typedef struct tnc_m10__MapSlot__i32__i32 tnc_m10__MapSlot__i32__i32;
typedef struct tnc_m10__HashMap__i64__i64 tnc_m10__HashMap__i64__i64;
typedef struct tnc_m10__MapSlot__i64__i64 tnc_m10__MapSlot__i64__i64;
typedef struct tnc_m3__Option__i64 tnc_m3__Option__i64;
typedef struct tnc_m10__HashMap__u64__str tnc_m10__HashMap__u64__str;
typedef struct tnc_m10__MapSlot__u64__str tnc_m10__MapSlot__u64__str;
typedef struct tnc_m10__HashMap__tnc_m10__TokenKind__i32 tnc_m10__HashMap__tnc_m10__TokenKind__i32;
typedef struct tnc_m10__MapSlot__tnc_m10__TokenKind__i32 tnc_m10__MapSlot__tnc_m10__TokenKind__i32;
typedef struct tnc_m10__HashMap__bool__i32 tnc_m10__HashMap__bool__i32;
typedef struct tnc_m10__MapSlot__bool__i32 tnc_m10__MapSlot__bool__i32;
typedef struct tnc_m10__HashMap__char__i32 tnc_m10__HashMap__char__i32;
typedef struct tnc_m10__MapSlot__char__i32 tnc_m10__MapSlot__char__i32;
typedef struct tnc_m10__HashMapIter__i32__i32 tnc_m10__HashMapIter__i32__i32;
typedef struct tnc_m10__MapEntry__i32__i32 tnc_m10__MapEntry__i32__i32;
typedef struct tnc_m3__Option__tnc_m10__MapEntry__i32__i32 tnc_m3__Option__tnc_m10__MapEntry__i32__i32;
typedef struct tnc_m10__HashMap__str__str tnc_m10__HashMap__str__str;
typedef struct tnc_m10__MapSlot__str__str tnc_m10__MapSlot__str__str;
typedef struct tnc_m10__HashMap__p_i32__i32 tnc_m10__HashMap__p_i32__i32;
typedef struct tnc_m10__MapSlot__p_i32__i32 tnc_m10__MapSlot__p_i32__i32;
typedef struct tnc_m10__HashMap__i32__u8 tnc_m10__HashMap__i32__u8;
typedef struct tnc_m12__HashSet__i32 tnc_m12__HashSet__i32;
typedef struct tnc_m10__MapSlot__i32__u8 tnc_m10__MapSlot__i32__u8;
typedef struct tnc_m10__HashMap__str__u8 tnc_m10__HashMap__str__u8;
typedef struct tnc_m12__HashSet__str tnc_m12__HashSet__str;
typedef struct tnc_m10__MapSlot__str__u8 tnc_m10__MapSlot__str__u8;
typedef struct tnc_m10__HashMapIter__i32__u8 tnc_m10__HashMapIter__i32__u8;
typedef struct tnc_m12__HashSetIter__i32 tnc_m12__HashSetIter__i32;
typedef struct tnc_m10__MapEntry__i32__u8 tnc_m10__MapEntry__i32__u8;
typedef struct tnc_m3__Option__tnc_m10__MapEntry__i32__u8 tnc_m3__Option__tnc_m10__MapEntry__i32__u8;
typedef struct tnc_m10__HashMap__tnc_m12__ColorTag__u8 tnc_m10__HashMap__tnc_m12__ColorTag__u8;
typedef struct tnc_m12__HashSet__tnc_m12__ColorTag tnc_m12__HashSet__tnc_m12__ColorTag;
typedef struct tnc_m10__MapSlot__tnc_m12__ColorTag__u8 tnc_m10__MapSlot__tnc_m12__ColorTag__u8;
typedef struct tnc_m10__HashMap__char__u8 tnc_m10__HashMap__char__u8;
typedef struct tnc_m12__HashSet__char tnc_m12__HashSet__char;
typedef struct tnc_m10__MapSlot__char__u8 tnc_m10__MapSlot__char__u8;
typedef struct tnc_m10__HashMap__bool__u8 tnc_m10__HashMap__bool__u8;
typedef struct tnc_m12__HashSet__bool tnc_m12__HashSet__bool;
typedef struct tnc_m10__MapSlot__bool__u8 tnc_m10__MapSlot__bool__u8;
typedef struct tnc_m10__HashMapIter__str__u8 tnc_m10__HashMapIter__str__u8;
typedef struct tnc_m12__HashSetIter__str tnc_m12__HashSetIter__str;
typedef struct tnc_m10__MapEntry__str__u8 tnc_m10__MapEntry__str__u8;
typedef struct tnc_m3__Option__tnc_m10__MapEntry__str__u8 tnc_m3__Option__tnc_m10__MapEntry__str__u8;
typedef struct tnc_m10__HashMap__u64__u8 tnc_m10__HashMap__u64__u8;
typedef struct tnc_m12__HashSet__u64 tnc_m12__HashSet__u64;
typedef struct tnc_m10__MapSlot__u64__u8 tnc_m10__MapSlot__u64__u8;
typedef struct tnc_m10__HashMap__i64__u8 tnc_m10__HashMap__i64__u8;
typedef struct tnc_m12__HashSet__i64 tnc_m12__HashSet__i64;
typedef struct tnc_m10__MapSlot__i64__u8 tnc_m10__MapSlot__i64__u8;
typedef struct tnc_m13__Deque__i32 tnc_m13__Deque__i32;
typedef struct tnc_m13__Deque__str tnc_m13__Deque__str;
typedef struct tnc_m13__Deque__u64 tnc_m13__Deque__u64;
typedef struct tnc_m13__Deque__bool tnc_m13__Deque__bool;
typedef struct tnc_m10__HashMap__u32__i32 tnc_m10__HashMap__u32__i32;
typedef struct tnc_m10__MapSlot__u32__i32 tnc_m10__MapSlot__u32__i32;
typedef struct tnc_m13__Deque__usize tnc_m13__Deque__usize;
typedef struct tnc_m6__Vec__tnc_m7__String tnc_m6__Vec__tnc_m7__String;
typedef struct tnc_m10__HashMap__str__i64 tnc_m10__HashMap__str__i64;
typedef struct tnc_m10__MapSlot__str__i64 tnc_m10__MapSlot__str__i64;
typedef struct tnc_m6__Vec__usize tnc_m6__Vec__usize;
typedef struct tnc_m13__Deque__u32 tnc_m13__Deque__u32;
typedef struct tnc_m10__HashMap__i32__str tnc_m10__HashMap__i32__str;
typedef struct tnc_m10__MapSlot__i32__str tnc_m10__MapSlot__i32__str;
typedef struct tnc_m6__Vec__u32 tnc_m6__Vec__u32;
typedef struct tnc_m10__HashMap__str__usize tnc_m10__HashMap__str__usize;
typedef struct tnc_m10__MapSlot__str__usize tnc_m10__MapSlot__str__usize;
typedef struct tnc_m10__HashMapIter__str__usize tnc_m10__HashMapIter__str__usize;
typedef struct tnc_m10__MapEntry__str__usize tnc_m10__MapEntry__str__usize;
typedef struct tnc_m3__Option__tnc_m10__MapEntry__str__usize tnc_m3__Option__tnc_m10__MapEntry__str__usize;

typedef struct tnc_slice_4 tnc_slice_4;
typedef struct tnc_slice_5 tnc_slice_5;
typedef struct tnc_res_6 tnc_res_6;
typedef struct tnc_res_7 tnc_res_7;
typedef struct tnc_res_8 tnc_res_8;
typedef struct tnc_res_9 tnc_res_9;
typedef struct tnc_res_10 tnc_res_10;
typedef struct tnc_res_11 tnc_res_11;
typedef struct tnc_res_12 tnc_res_12;
typedef struct tnc_res_13 tnc_res_13;
typedef struct tnc_res_14 tnc_res_14;
typedef struct tnc_slice_15 tnc_slice_15;
typedef struct tnc_res_16 tnc_res_16;
typedef struct tnc_res_17 tnc_res_17;
typedef struct tnc_arr_18 tnc_arr_18;
typedef tnc_m24__IoErr tnc_res_19;
typedef struct tnc_res_20 tnc_res_20;
typedef struct tnc_res_21 tnc_res_21;
typedef struct tnc_res_22 tnc_res_22;
typedef struct tnc_arr_23 tnc_arr_23;
typedef struct tnc_res_24 tnc_res_24;
typedef tnc_m25__FsErr tnc_res_25;
typedef struct tnc_res_26 tnc_res_26;
typedef struct tnc_res_27 tnc_res_27;
typedef struct tnc_res_28 tnc_res_28;
typedef struct tnc_res_29 tnc_res_29;
typedef tnc_m26__OsErr tnc_res_30;
typedef struct tnc_res_31 tnc_res_31;
typedef struct tnc_res_32 tnc_res_32;
typedef struct tnc_res_33 tnc_res_33;
typedef struct tnc_res_34 tnc_res_34;
typedef struct tnc_arr_38 tnc_arr_38;
typedef struct tnc_arr_39 tnc_arr_39;
typedef struct tnc_arr_40 tnc_arr_40;
typedef struct tnc_arr_41 tnc_arr_41;
typedef struct tnc_arr_42 tnc_arr_42;
typedef struct tnc_arr_43 tnc_arr_43;
typedef struct tnc_arr_44 tnc_arr_44;
typedef struct tnc_arr_45 tnc_arr_45;
typedef struct tnc_arr_46 tnc_arr_46;
typedef struct tnc_slice_47 tnc_slice_47;
typedef struct tnc_slice_48 tnc_slice_48;
typedef struct tnc_arr_49 tnc_arr_49;
typedef struct tnc_slice_50 tnc_slice_50;
typedef struct tnc_res_51 tnc_res_51;
typedef struct tnc_arr_52 tnc_arr_52;
typedef struct tnc_res_53 tnc_res_53;
typedef struct tnc_arr_54 tnc_arr_54;
typedef struct tnc_arr_55 tnc_arr_55;
typedef struct tnc_arr_56 tnc_arr_56;
typedef struct tnc_arr_57 tnc_arr_57;
typedef struct tnc_arr_58 tnc_arr_58;
typedef struct tnc_arr_59 tnc_arr_59;
typedef struct tnc_arr_60 tnc_arr_60;
typedef struct tnc_arr_61 tnc_arr_61;
typedef struct tnc_arr_62 tnc_arr_62;
typedef struct tnc_arr_63 tnc_arr_63;
typedef struct tnc_arr_64 tnc_arr_64;
typedef struct tnc_arr_65 tnc_arr_65;
typedef struct tnc_arr_66 tnc_arr_66;
typedef struct tnc_slice_67 tnc_slice_67;
typedef struct tnc_arr_68 tnc_arr_68;
typedef struct tnc_arr_69 tnc_arr_69;
typedef struct tnc_arr_70 tnc_arr_70;
typedef struct tnc_arr_71 tnc_arr_71;
typedef struct tnc_arr_72 tnc_arr_72;
typedef struct tnc_arr_73 tnc_arr_73;
typedef struct tnc_slice_74 tnc_slice_74;
typedef struct tnc_slice_75 tnc_slice_75;
typedef struct tnc_arr_77 tnc_arr_77;
typedef struct tnc_arr_78 tnc_arr_78;
typedef struct tnc_arr_79 tnc_arr_79;
typedef struct tnc_arr_80 tnc_arr_80;
typedef struct tnc_arr_81 tnc_arr_81;
typedef struct tnc_arr_82 tnc_arr_82;

typedef void * (*tnc_fn_1)(void *, size_t, size_t);
typedef void * (*tnc_fn_2)(void *, void *, size_t, size_t, size_t);
typedef void (*tnc_fn_3)(void *, void *, size_t, size_t);
typedef int32_t (*tnc_fn_35)(int32_t);
typedef uint64_t (*tnc_fn_36)(int32_t);
typedef bool (*tnc_fn_37)(int32_t);
typedef int32_t (*tnc_fn_76)(int32_t, int32_t);

struct tnc_slice_4 { uint8_t *ptr; size_t len; };
struct tnc_slice_5 { uint8_t const *ptr; size_t len; };
struct tnc_slice_15 { str_t const *ptr; size_t len; };
struct tnc_slice_47 { int32_t *ptr; size_t len; };
struct tnc_slice_48 { uint64_t *ptr; size_t len; };
struct tnc_slice_50 { int32_t const *ptr; size_t len; };
struct tnc_slice_67 { str_t *ptr; size_t len; };
struct tnc_slice_74 { double *ptr; size_t len; };
struct tnc_slice_75 { double const *ptr; size_t len; };

struct tnc_m4__Arena
{
    uint8_t * base;
    size_t cap;
    size_t offset;
    size_t last_offset;
    bool owns_backing;
};

struct tnc_m4__ArenaTemp
{
    tnc_m4__Arena * arena;
    size_t saved_offset;
    size_t saved_last_offset;
};

struct tnc_m4__Allocator
{
    void * ctx;
    tnc_fn_1 alloc_fn;
    tnc_fn_2 realloc_fn;
    tnc_fn_3 free_fn;
};

struct tnc_m4__FixedBufferAllocator
{
    tnc_slice_4 buf;
    size_t offset;
    size_t last_offset;
};

struct tnc_m4__PoolNode
{
    tnc_m4__PoolNode * next;
};

struct tnc_m4__PoolAllocator
{
    tnc_slice_4 buf;
    size_t stride;
    size_t total;
    size_t used;
    tnc_m4__PoolNode * free_head;
};

struct tnc_m4__TrackingAllocator
{
    tnc_m4__Allocator parent;
    size_t alloc_count;
    size_t free_count;
    size_t realloc_count;
    size_t live_bytes;
    size_t peak_bytes;
    size_t total_bytes;
};

struct tnc_m6__Point
{
    int32_t x;
    int32_t y;
};

struct tnc_m9__DecodedChar
{
    uint32_t cp;
    size_t len;
};

struct tnc_m9__CodepointIter
{
    str_t rest;
};

struct tnc_m8__SplitIter
{
    str_t src;
    str_t sep;
    size_t pos;
    bool done;
};

struct tnc_m8__SplitByteIter
{
    str_t src;
    uint8_t sep;
    size_t pos;
    bool done;
};

struct tnc_m8__LineIter
{
    str_t src;
    size_t pos;
};

struct tnc_m7__String
{
    uint8_t * data;
    size_t count;
    size_t capacity;
    tnc_m4__Allocator alloc;
};

struct tnc_m11__Hasher
{
    uint64_t state;
};

struct tnc_m14__BitSet
{
    uint64_t * words;
    size_t word_count;
};

struct tnc_m10__HashMap__str__u32
{
    tnc_m10__MapSlot__str__u32 * slots;
    size_t capacity;
    size_t count;
    size_t tombstones;
};

struct tnc_m6__Vec__str
{
    str_t * data;
    size_t count;
    size_t capacity;
    tnc_m4__Allocator alloc;
};

struct tnc_m16__StrPool
{
    tnc_m4__Arena arena;
    tnc_m10__HashMap__str__u32 index;
    tnc_m6__Vec__str strings;
};

struct tnc_arr_18 { uint64_t data[4]; };
struct tnc_m17__Rng
{
    tnc_arr_18 s;
};

struct tnc_m18__TermSize
{
    int32_t cols;
    int32_t rows;
};

struct tnc_m19__Duration
{
    int64_t ns;
};

struct tnc_m19__Instant
{
    int64_t sec;
    int64_t nsec;
};

struct tnc_m19__Stopwatch
{
    tnc_m19__Instant start;
    int64_t accumulated_ns;
    bool running;
};

struct tnc_m22__PathExtSplit
{
    str_t stem;
    str_t ext;
};

struct tnc_m23__Vec2
{
    int32_t x;
    int32_t y;
};

struct tnc_m23__UserRec
{
    str_t name;
    tnc_m23__Vec2 pos;
    tnc_m23__Level level;
};

struct tnc_m24__IoTestPoint
{
    int32_t x;
    int32_t y;
};

struct tnc_m25__File
{
    void * handle;
};

struct tnc_m26__CmdResult
{
    int32_t exit_code;
    tnc_m7__String tnc_kw_stdout;
};

struct tnc_m27__CliConfig
{
    str_t path;
    str_t match_query;
    bool has_match;
    size_t top_n;
    bool show_help;
};

struct tnc_m28__MatchLine
{
    size_t line_no;
    str_t text;
};

struct tnc_m29__FileStats
{
    size_t lines;
    size_t words;
    size_t bytes;
    size_t non_empty_lines;
};

struct tnc_m29__WordCount
{
    str_t word;
    size_t count;
};

struct tnc_m6__Vec__tnc_m29__WordCount
{
    tnc_m29__WordCount * data;
    size_t count;
    size_t capacity;
    tnc_m4__Allocator alloc;
};

struct tnc_m6__Vec__tnc_m28__MatchLine
{
    tnc_m28__MatchLine * data;
    size_t count;
    size_t capacity;
    tnc_m4__Allocator alloc;
};

struct tnc_m6__Vec__u8
{
    uint8_t * data;
    size_t count;
    size_t capacity;
    tnc_m4__Allocator alloc;
};

struct tnc_m3__Option__tnc_m7__String
{
    bool has_val;
    tnc_m7__String val;
};

struct tnc_m3__Option__u32
{
    bool has_val;
    uint32_t val;
};

struct tnc_m10__MapSlot__str__u32
{
    uint8_t state;
    str_t key;
    uint32_t val;
};

struct tnc_m3__Option__u8
{
    bool has_val;
    uint8_t val;
};

struct tnc_m3__Option__usize
{
    bool has_val;
    size_t val;
};

struct tnc_m3__Option__str
{
    bool has_val;
    str_t val;
};

struct tnc_m3__Option__i32
{
    bool has_val;
    int32_t val;
};

struct tnc_m3__Option__bool
{
    bool has_val;
    bool val;
};

struct tnc_m3__Option__u64
{
    bool has_val;
    uint64_t val;
};

struct tnc_m3__Option__f64
{
    bool has_val;
    double val;
};

struct tnc_m3__Option__tnc_m3__Option__i32
{
    bool has_val;
    tnc_m3__Option__i32 val;
};

struct tnc_m3__Option__char
{
    bool has_val;
    unsigned char val;
};

struct tnc_m6__Vec__i32
{
    int32_t * data;
    size_t count;
    size_t capacity;
    tnc_m4__Allocator alloc;
};

struct tnc_m6__Vec__tnc_m6__Point
{
    tnc_m6__Point * data;
    size_t count;
    size_t capacity;
    tnc_m4__Allocator alloc;
};

struct tnc_m6__Vec__i64
{
    int64_t * data;
    size_t count;
    size_t capacity;
    tnc_m4__Allocator alloc;
};

struct tnc_m10__HashMap__str__i32
{
    tnc_m10__MapSlot__str__i32 * slots;
    size_t capacity;
    size_t count;
    size_t tombstones;
};

struct tnc_m10__MapSlot__str__i32
{
    uint8_t state;
    str_t key;
    int32_t val;
};

struct tnc_m10__HashMap__i32__i32
{
    tnc_m10__MapSlot__i32__i32 * slots;
    size_t capacity;
    size_t count;
    size_t tombstones;
};

struct tnc_m10__MapSlot__i32__i32
{
    uint8_t state;
    int32_t key;
    int32_t val;
};

struct tnc_m10__HashMap__i64__i64
{
    tnc_m10__MapSlot__i64__i64 * slots;
    size_t capacity;
    size_t count;
    size_t tombstones;
};

struct tnc_m10__MapSlot__i64__i64
{
    uint8_t state;
    int64_t key;
    int64_t val;
};

struct tnc_m3__Option__i64
{
    bool has_val;
    int64_t val;
};

struct tnc_m10__HashMap__u64__str
{
    tnc_m10__MapSlot__u64__str * slots;
    size_t capacity;
    size_t count;
    size_t tombstones;
};

struct tnc_m10__MapSlot__u64__str
{
    uint8_t state;
    uint64_t key;
    str_t val;
};

struct tnc_m10__HashMap__tnc_m10__TokenKind__i32
{
    tnc_m10__MapSlot__tnc_m10__TokenKind__i32 * slots;
    size_t capacity;
    size_t count;
    size_t tombstones;
};

struct tnc_m10__MapSlot__tnc_m10__TokenKind__i32
{
    uint8_t state;
    tnc_m10__TokenKind key;
    int32_t val;
};

struct tnc_m10__HashMap__bool__i32
{
    tnc_m10__MapSlot__bool__i32 * slots;
    size_t capacity;
    size_t count;
    size_t tombstones;
};

struct tnc_m10__MapSlot__bool__i32
{
    uint8_t state;
    bool key;
    int32_t val;
};

struct tnc_m10__HashMap__char__i32
{
    tnc_m10__MapSlot__char__i32 * slots;
    size_t capacity;
    size_t count;
    size_t tombstones;
};

struct tnc_m10__MapSlot__char__i32
{
    uint8_t state;
    unsigned char key;
    int32_t val;
};

struct tnc_m10__HashMapIter__i32__i32
{
    tnc_m10__MapSlot__i32__i32 * slots;
    size_t capacity;
    size_t idx;
};

struct tnc_m10__MapEntry__i32__i32
{
    int32_t key;
    int32_t val;
};

struct tnc_m3__Option__tnc_m10__MapEntry__i32__i32
{
    bool has_val;
    tnc_m10__MapEntry__i32__i32 val;
};

struct tnc_m10__HashMap__str__str
{
    tnc_m10__MapSlot__str__str * slots;
    size_t capacity;
    size_t count;
    size_t tombstones;
};

struct tnc_m10__MapSlot__str__str
{
    uint8_t state;
    str_t key;
    str_t val;
};

struct tnc_m10__HashMap__p_i32__i32
{
    tnc_m10__MapSlot__p_i32__i32 * slots;
    size_t capacity;
    size_t count;
    size_t tombstones;
};

struct tnc_m10__MapSlot__p_i32__i32
{
    uint8_t state;
    int32_t const * key;
    int32_t val;
};

struct tnc_m10__HashMap__i32__u8
{
    tnc_m10__MapSlot__i32__u8 * slots;
    size_t capacity;
    size_t count;
    size_t tombstones;
};

struct tnc_m12__HashSet__i32
{
    tnc_m10__HashMap__i32__u8 inner;
};

struct tnc_m10__MapSlot__i32__u8
{
    uint8_t state;
    int32_t key;
    uint8_t val;
};

struct tnc_m10__HashMap__str__u8
{
    tnc_m10__MapSlot__str__u8 * slots;
    size_t capacity;
    size_t count;
    size_t tombstones;
};

struct tnc_m12__HashSet__str
{
    tnc_m10__HashMap__str__u8 inner;
};

struct tnc_m10__MapSlot__str__u8
{
    uint8_t state;
    str_t key;
    uint8_t val;
};

struct tnc_m10__HashMapIter__i32__u8
{
    tnc_m10__MapSlot__i32__u8 * slots;
    size_t capacity;
    size_t idx;
};

struct tnc_m12__HashSetIter__i32
{
    tnc_m10__HashMapIter__i32__u8 inner;
};

struct tnc_m10__MapEntry__i32__u8
{
    int32_t key;
    uint8_t val;
};

struct tnc_m3__Option__tnc_m10__MapEntry__i32__u8
{
    bool has_val;
    tnc_m10__MapEntry__i32__u8 val;
};

struct tnc_m10__HashMap__tnc_m12__ColorTag__u8
{
    tnc_m10__MapSlot__tnc_m12__ColorTag__u8 * slots;
    size_t capacity;
    size_t count;
    size_t tombstones;
};

struct tnc_m12__HashSet__tnc_m12__ColorTag
{
    tnc_m10__HashMap__tnc_m12__ColorTag__u8 inner;
};

struct tnc_m10__MapSlot__tnc_m12__ColorTag__u8
{
    uint8_t state;
    tnc_m12__ColorTag key;
    uint8_t val;
};

struct tnc_m10__HashMap__char__u8
{
    tnc_m10__MapSlot__char__u8 * slots;
    size_t capacity;
    size_t count;
    size_t tombstones;
};

struct tnc_m12__HashSet__char
{
    tnc_m10__HashMap__char__u8 inner;
};

struct tnc_m10__MapSlot__char__u8
{
    uint8_t state;
    unsigned char key;
    uint8_t val;
};

struct tnc_m10__HashMap__bool__u8
{
    tnc_m10__MapSlot__bool__u8 * slots;
    size_t capacity;
    size_t count;
    size_t tombstones;
};

struct tnc_m12__HashSet__bool
{
    tnc_m10__HashMap__bool__u8 inner;
};

struct tnc_m10__MapSlot__bool__u8
{
    uint8_t state;
    bool key;
    uint8_t val;
};

struct tnc_m10__HashMapIter__str__u8
{
    tnc_m10__MapSlot__str__u8 * slots;
    size_t capacity;
    size_t idx;
};

struct tnc_m12__HashSetIter__str
{
    tnc_m10__HashMapIter__str__u8 inner;
};

struct tnc_m10__MapEntry__str__u8
{
    str_t key;
    uint8_t val;
};

struct tnc_m3__Option__tnc_m10__MapEntry__str__u8
{
    bool has_val;
    tnc_m10__MapEntry__str__u8 val;
};

struct tnc_m10__HashMap__u64__u8
{
    tnc_m10__MapSlot__u64__u8 * slots;
    size_t capacity;
    size_t count;
    size_t tombstones;
};

struct tnc_m12__HashSet__u64
{
    tnc_m10__HashMap__u64__u8 inner;
};

struct tnc_m10__MapSlot__u64__u8
{
    uint8_t state;
    uint64_t key;
    uint8_t val;
};

struct tnc_m10__HashMap__i64__u8
{
    tnc_m10__MapSlot__i64__u8 * slots;
    size_t capacity;
    size_t count;
    size_t tombstones;
};

struct tnc_m12__HashSet__i64
{
    tnc_m10__HashMap__i64__u8 inner;
};

struct tnc_m10__MapSlot__i64__u8
{
    uint8_t state;
    int64_t key;
    uint8_t val;
};

struct tnc_m13__Deque__i32
{
    int32_t * data;
    size_t head;
    size_t count;
    size_t capacity;
};

struct tnc_m13__Deque__str
{
    str_t * data;
    size_t head;
    size_t count;
    size_t capacity;
};

struct tnc_m13__Deque__u64
{
    uint64_t * data;
    size_t head;
    size_t count;
    size_t capacity;
};

struct tnc_m13__Deque__bool
{
    bool * data;
    size_t head;
    size_t count;
    size_t capacity;
};

struct tnc_m10__HashMap__u32__i32
{
    tnc_m10__MapSlot__u32__i32 * slots;
    size_t capacity;
    size_t count;
    size_t tombstones;
};

struct tnc_m10__MapSlot__u32__i32
{
    uint8_t state;
    uint32_t key;
    int32_t val;
};

struct tnc_m13__Deque__usize
{
    size_t * data;
    size_t head;
    size_t count;
    size_t capacity;
};

struct tnc_m6__Vec__tnc_m7__String
{
    tnc_m7__String * data;
    size_t count;
    size_t capacity;
    tnc_m4__Allocator alloc;
};

struct tnc_m10__HashMap__str__i64
{
    tnc_m10__MapSlot__str__i64 * slots;
    size_t capacity;
    size_t count;
    size_t tombstones;
};

struct tnc_m10__MapSlot__str__i64
{
    uint8_t state;
    str_t key;
    int64_t val;
};

struct tnc_m6__Vec__usize
{
    size_t * data;
    size_t count;
    size_t capacity;
    tnc_m4__Allocator alloc;
};

struct tnc_m13__Deque__u32
{
    uint32_t * data;
    size_t head;
    size_t count;
    size_t capacity;
};

struct tnc_m10__HashMap__i32__str
{
    tnc_m10__MapSlot__i32__str * slots;
    size_t capacity;
    size_t count;
    size_t tombstones;
};

struct tnc_m10__MapSlot__i32__str
{
    uint8_t state;
    int32_t key;
    str_t val;
};

struct tnc_m6__Vec__u32
{
    uint32_t * data;
    size_t count;
    size_t capacity;
    tnc_m4__Allocator alloc;
};

struct tnc_m10__HashMap__str__usize
{
    tnc_m10__MapSlot__str__usize * slots;
    size_t capacity;
    size_t count;
    size_t tombstones;
};

struct tnc_m10__MapSlot__str__usize
{
    uint8_t state;
    str_t key;
    size_t val;
};

struct tnc_m10__HashMapIter__str__usize
{
    tnc_m10__MapSlot__str__usize * slots;
    size_t capacity;
    size_t idx;
};

struct tnc_m10__MapEntry__str__usize
{
    str_t key;
    size_t val;
};

struct tnc_m3__Option__tnc_m10__MapEntry__str__usize
{
    bool has_val;
    tnc_m10__MapEntry__str__usize val;
};

struct tnc_res_6 { bool is_err; union { tnc_m4__Arena ok; tnc_m4__MemErr err; }; };
struct tnc_res_7 { bool is_err; union { void * ok; tnc_m4__MemErr err; }; };
struct tnc_res_8 { bool is_err; union { tnc_slice_4 ok; tnc_m4__MemErr err; }; };
struct tnc_res_9 { bool is_err; union { size_t ok; tnc_m9__Utf8Err err; }; };
struct tnc_res_10 { bool is_err; union { tnc_m9__DecodedChar ok; tnc_m9__Utf8Err err; }; };
struct tnc_res_11 { bool is_err; union { uint64_t ok; tnc_m8__ParseErr err; }; };
struct tnc_res_12 { bool is_err; union { int64_t ok; tnc_m8__ParseErr err; }; };
struct tnc_res_13 { bool is_err; union { double ok; tnc_m8__ParseErr err; }; };
struct tnc_res_14 { bool is_err; union { bool ok; tnc_m8__ParseErr err; }; };
struct tnc_res_16 { bool is_err; union { int64_t ok; tnc_m15__MathErr err; }; };
struct tnc_res_17 { bool is_err; union { uint64_t ok; tnc_m15__MathErr err; }; };
struct tnc_res_20 { bool is_err; union { size_t ok; tnc_m24__IoErr err; }; };
struct tnc_res_21 { bool is_err; union { tnc_m7__String ok; tnc_m24__IoErr err; }; };
struct tnc_res_22 { bool is_err; union { tnc_m3__Option__tnc_m7__String ok; tnc_m24__IoErr err; }; };
struct tnc_arr_23 { int32_t data[2]; };
struct tnc_res_24 { bool is_err; union { tnc_m25__File ok; tnc_m25__FsErr err; }; };
struct tnc_res_26 { bool is_err; union { size_t ok; tnc_m25__FsErr err; }; };
struct tnc_res_27 { bool is_err; union { tnc_m7__String ok; tnc_m25__FsErr err; }; };
struct tnc_res_28 { bool is_err; union { str_t ok; tnc_m25__FsErr err; }; };
struct tnc_res_29 { bool is_err; union { tnc_m6__Vec__u8 ok; tnc_m25__FsErr err; }; };
struct tnc_res_31 { bool is_err; union { tnc_m7__String ok; tnc_m26__OsErr err; }; };
struct tnc_res_32 { bool is_err; union { tnc_m26__CmdResult ok; tnc_m26__OsErr err; }; };
struct tnc_res_33 { bool is_err; union { size_t ok; tnc_m27__CliErr err; }; };
struct tnc_res_34 { bool is_err; union { tnc_m27__CliConfig ok; tnc_m27__CliErr err; }; };
struct tnc_arr_38 { uint8_t data[4]; };
struct tnc_arr_39 { uint8_t data[2]; };
struct tnc_arr_40 { uint8_t data[6]; };
struct tnc_arr_41 { uint8_t data[3]; };
struct tnc_arr_42 { uint8_t data[5]; };
struct tnc_arr_43 { uint8_t data[128]; };
struct tnc_arr_44 { uint8_t data[64]; };
struct tnc_arr_45 { uint8_t data[32]; };
struct tnc_arr_46 { uint8_t data[256]; };
struct tnc_arr_49 { int32_t data[4]; };
struct tnc_res_51 { bool is_err; union { tnc_slice_47 ok; tnc_m4__MemErr err; }; };
struct tnc_arr_52 { uint8_t data[16]; };
struct tnc_res_53 { bool is_err; union { int64_t * ok; tnc_m4__MemErr err; }; };
struct tnc_arr_54 { int32_t data[3]; };
struct tnc_arr_55 { int32_t data[1]; };
struct tnc_arr_56 { uint8_t data[512]; };
struct tnc_arr_57 { uint8_t data[1]; };
struct tnc_arr_58 { uint8_t data[8]; };
struct tnc_arr_59 { str_t data[3]; };
struct tnc_arr_60 { uint8_t data[24]; };
struct tnc_arr_61 { str_t data[10]; };
struct tnc_arr_62 { int32_t data[6]; };
struct tnc_arr_63 { str_t data[5]; };
struct tnc_arr_64 { uint8_t data[11]; };
struct tnc_arr_65 { int32_t data[8]; };
struct tnc_arr_66 { str_t data[4]; };
struct tnc_arr_68 { bool data[6]; };
struct tnc_arr_69 { str_t data[2]; };
struct tnc_arr_70 { int32_t data[5]; };
struct tnc_arr_71 { int32_t data[24]; };
struct tnc_arr_72 { int32_t data[20]; };
struct tnc_arr_73 { double data[4]; };
struct tnc_arr_77 { double data[3]; };
struct tnc_arr_78 { int32_t data[7]; };
struct tnc_arr_79 { tnc_m23__Vec2 data[2]; };
struct tnc_arr_80 { uint8_t data[1024]; };
struct tnc_arr_81 { uint8_t data[4096]; };
struct tnc_arr_82 { uint8_t const * data[3]; };

TNC_UNUSED static inline tnc_slice_4 tinoc_mk_tnc_slice_4(uint8_t *ptr, size_t len, size_t lo, size_t hi) {
    if (hi > len) hi = len;
    if (lo > hi) lo = hi;
    return (tnc_slice_4){ .ptr = lo ? ptr + lo : ptr, .len = hi - lo };
}
TNC_UNUSED static inline tnc_slice_4 tinoc_slice_tnc_slice_4(tnc_slice_4 s, size_t lo, size_t hi) {
    if (hi > s.len) hi = s.len;
    if (lo > hi) lo = hi;
    return (tnc_slice_4){ .ptr = lo ? s.ptr + lo : s.ptr, .len = hi - lo };
}
TNC_UNUSED static inline tnc_slice_4 tinoc_tail_tnc_slice_4(tnc_slice_4 s, size_t lo) {
    if (lo > s.len) lo = s.len;
    return (tnc_slice_4){ .ptr = lo ? s.ptr + lo : s.ptr, .len = s.len - lo };
}
TNC_UNUSED static inline uint8_t *tinoc_at_s_tnc_slice_4(tnc_slice_4 s, int64_t idx) { return s.ptr + tinoc_idx_s(idx, s.len); }
TNC_UNUSED static inline uint8_t *tinoc_at_u_tnc_slice_4(tnc_slice_4 s, uint64_t idx) { return s.ptr + tinoc_idx_u(idx, s.len); }
TNC_UNUSED static inline tnc_slice_5 tinoc_mk_tnc_slice_5(uint8_t const *ptr, size_t len, size_t lo, size_t hi) {
    if (hi > len) hi = len;
    if (lo > hi) lo = hi;
    return (tnc_slice_5){ .ptr = lo ? ptr + lo : ptr, .len = hi - lo };
}
TNC_UNUSED static inline tnc_slice_5 tinoc_slice_tnc_slice_5(tnc_slice_5 s, size_t lo, size_t hi) {
    if (hi > s.len) hi = s.len;
    if (lo > hi) lo = hi;
    return (tnc_slice_5){ .ptr = lo ? s.ptr + lo : s.ptr, .len = hi - lo };
}
TNC_UNUSED static inline tnc_slice_5 tinoc_tail_tnc_slice_5(tnc_slice_5 s, size_t lo) {
    if (lo > s.len) lo = s.len;
    return (tnc_slice_5){ .ptr = lo ? s.ptr + lo : s.ptr, .len = s.len - lo };
}
TNC_UNUSED static inline uint8_t const *tinoc_at_s_tnc_slice_5(tnc_slice_5 s, int64_t idx) { return s.ptr + tinoc_idx_s(idx, s.len); }
TNC_UNUSED static inline uint8_t const *tinoc_at_u_tnc_slice_5(tnc_slice_5 s, uint64_t idx) { return s.ptr + tinoc_idx_u(idx, s.len); }
TNC_UNUSED static inline tnc_slice_15 tinoc_mk_tnc_slice_15(str_t const *ptr, size_t len, size_t lo, size_t hi) {
    if (hi > len) hi = len;
    if (lo > hi) lo = hi;
    return (tnc_slice_15){ .ptr = lo ? ptr + lo : ptr, .len = hi - lo };
}
TNC_UNUSED static inline tnc_slice_15 tinoc_slice_tnc_slice_15(tnc_slice_15 s, size_t lo, size_t hi) {
    if (hi > s.len) hi = s.len;
    if (lo > hi) lo = hi;
    return (tnc_slice_15){ .ptr = lo ? s.ptr + lo : s.ptr, .len = hi - lo };
}
TNC_UNUSED static inline tnc_slice_15 tinoc_tail_tnc_slice_15(tnc_slice_15 s, size_t lo) {
    if (lo > s.len) lo = s.len;
    return (tnc_slice_15){ .ptr = lo ? s.ptr + lo : s.ptr, .len = s.len - lo };
}
TNC_UNUSED static inline str_t const *tinoc_at_s_tnc_slice_15(tnc_slice_15 s, int64_t idx) { return s.ptr + tinoc_idx_s(idx, s.len); }
TNC_UNUSED static inline str_t const *tinoc_at_u_tnc_slice_15(tnc_slice_15 s, uint64_t idx) { return s.ptr + tinoc_idx_u(idx, s.len); }
TNC_UNUSED static inline tnc_slice_47 tinoc_mk_tnc_slice_47(int32_t *ptr, size_t len, size_t lo, size_t hi) {
    if (hi > len) hi = len;
    if (lo > hi) lo = hi;
    return (tnc_slice_47){ .ptr = lo ? ptr + lo : ptr, .len = hi - lo };
}
TNC_UNUSED static inline tnc_slice_47 tinoc_slice_tnc_slice_47(tnc_slice_47 s, size_t lo, size_t hi) {
    if (hi > s.len) hi = s.len;
    if (lo > hi) lo = hi;
    return (tnc_slice_47){ .ptr = lo ? s.ptr + lo : s.ptr, .len = hi - lo };
}
TNC_UNUSED static inline tnc_slice_47 tinoc_tail_tnc_slice_47(tnc_slice_47 s, size_t lo) {
    if (lo > s.len) lo = s.len;
    return (tnc_slice_47){ .ptr = lo ? s.ptr + lo : s.ptr, .len = s.len - lo };
}
TNC_UNUSED static inline int32_t *tinoc_at_s_tnc_slice_47(tnc_slice_47 s, int64_t idx) { return s.ptr + tinoc_idx_s(idx, s.len); }
TNC_UNUSED static inline int32_t *tinoc_at_u_tnc_slice_47(tnc_slice_47 s, uint64_t idx) { return s.ptr + tinoc_idx_u(idx, s.len); }
TNC_UNUSED static inline tnc_slice_50 tinoc_ro_tnc_slice_47(tnc_slice_47 s) { return (tnc_slice_50){ .ptr = s.ptr, .len = s.len }; }
TNC_UNUSED static inline tnc_slice_48 tinoc_mk_tnc_slice_48(uint64_t *ptr, size_t len, size_t lo, size_t hi) {
    if (hi > len) hi = len;
    if (lo > hi) lo = hi;
    return (tnc_slice_48){ .ptr = lo ? ptr + lo : ptr, .len = hi - lo };
}
TNC_UNUSED static inline tnc_slice_48 tinoc_slice_tnc_slice_48(tnc_slice_48 s, size_t lo, size_t hi) {
    if (hi > s.len) hi = s.len;
    if (lo > hi) lo = hi;
    return (tnc_slice_48){ .ptr = lo ? s.ptr + lo : s.ptr, .len = hi - lo };
}
TNC_UNUSED static inline tnc_slice_48 tinoc_tail_tnc_slice_48(tnc_slice_48 s, size_t lo) {
    if (lo > s.len) lo = s.len;
    return (tnc_slice_48){ .ptr = lo ? s.ptr + lo : s.ptr, .len = s.len - lo };
}
TNC_UNUSED static inline uint64_t *tinoc_at_s_tnc_slice_48(tnc_slice_48 s, int64_t idx) { return s.ptr + tinoc_idx_s(idx, s.len); }
TNC_UNUSED static inline uint64_t *tinoc_at_u_tnc_slice_48(tnc_slice_48 s, uint64_t idx) { return s.ptr + tinoc_idx_u(idx, s.len); }
TNC_UNUSED static inline tnc_slice_50 tinoc_mk_tnc_slice_50(int32_t const *ptr, size_t len, size_t lo, size_t hi) {
    if (hi > len) hi = len;
    if (lo > hi) lo = hi;
    return (tnc_slice_50){ .ptr = lo ? ptr + lo : ptr, .len = hi - lo };
}
TNC_UNUSED static inline tnc_slice_50 tinoc_slice_tnc_slice_50(tnc_slice_50 s, size_t lo, size_t hi) {
    if (hi > s.len) hi = s.len;
    if (lo > hi) lo = hi;
    return (tnc_slice_50){ .ptr = lo ? s.ptr + lo : s.ptr, .len = hi - lo };
}
TNC_UNUSED static inline tnc_slice_50 tinoc_tail_tnc_slice_50(tnc_slice_50 s, size_t lo) {
    if (lo > s.len) lo = s.len;
    return (tnc_slice_50){ .ptr = lo ? s.ptr + lo : s.ptr, .len = s.len - lo };
}
TNC_UNUSED static inline int32_t const *tinoc_at_s_tnc_slice_50(tnc_slice_50 s, int64_t idx) { return s.ptr + tinoc_idx_s(idx, s.len); }
TNC_UNUSED static inline int32_t const *tinoc_at_u_tnc_slice_50(tnc_slice_50 s, uint64_t idx) { return s.ptr + tinoc_idx_u(idx, s.len); }
TNC_UNUSED static inline tnc_slice_67 tinoc_mk_tnc_slice_67(str_t *ptr, size_t len, size_t lo, size_t hi) {
    if (hi > len) hi = len;
    if (lo > hi) lo = hi;
    return (tnc_slice_67){ .ptr = lo ? ptr + lo : ptr, .len = hi - lo };
}
TNC_UNUSED static inline tnc_slice_67 tinoc_slice_tnc_slice_67(tnc_slice_67 s, size_t lo, size_t hi) {
    if (hi > s.len) hi = s.len;
    if (lo > hi) lo = hi;
    return (tnc_slice_67){ .ptr = lo ? s.ptr + lo : s.ptr, .len = hi - lo };
}
TNC_UNUSED static inline tnc_slice_67 tinoc_tail_tnc_slice_67(tnc_slice_67 s, size_t lo) {
    if (lo > s.len) lo = s.len;
    return (tnc_slice_67){ .ptr = lo ? s.ptr + lo : s.ptr, .len = s.len - lo };
}
TNC_UNUSED static inline str_t *tinoc_at_s_tnc_slice_67(tnc_slice_67 s, int64_t idx) { return s.ptr + tinoc_idx_s(idx, s.len); }
TNC_UNUSED static inline str_t *tinoc_at_u_tnc_slice_67(tnc_slice_67 s, uint64_t idx) { return s.ptr + tinoc_idx_u(idx, s.len); }
TNC_UNUSED static inline tnc_slice_15 tinoc_ro_tnc_slice_67(tnc_slice_67 s) { return (tnc_slice_15){ .ptr = s.ptr, .len = s.len }; }
TNC_UNUSED static inline tnc_slice_74 tinoc_mk_tnc_slice_74(double *ptr, size_t len, size_t lo, size_t hi) {
    if (hi > len) hi = len;
    if (lo > hi) lo = hi;
    return (tnc_slice_74){ .ptr = lo ? ptr + lo : ptr, .len = hi - lo };
}
TNC_UNUSED static inline tnc_slice_74 tinoc_slice_tnc_slice_74(tnc_slice_74 s, size_t lo, size_t hi) {
    if (hi > s.len) hi = s.len;
    if (lo > hi) lo = hi;
    return (tnc_slice_74){ .ptr = lo ? s.ptr + lo : s.ptr, .len = hi - lo };
}
TNC_UNUSED static inline tnc_slice_74 tinoc_tail_tnc_slice_74(tnc_slice_74 s, size_t lo) {
    if (lo > s.len) lo = s.len;
    return (tnc_slice_74){ .ptr = lo ? s.ptr + lo : s.ptr, .len = s.len - lo };
}
TNC_UNUSED static inline double *tinoc_at_s_tnc_slice_74(tnc_slice_74 s, int64_t idx) { return s.ptr + tinoc_idx_s(idx, s.len); }
TNC_UNUSED static inline double *tinoc_at_u_tnc_slice_74(tnc_slice_74 s, uint64_t idx) { return s.ptr + tinoc_idx_u(idx, s.len); }
TNC_UNUSED static inline tnc_slice_75 tinoc_mk_tnc_slice_75(double const *ptr, size_t len, size_t lo, size_t hi) {
    if (hi > len) hi = len;
    if (lo > hi) lo = hi;
    return (tnc_slice_75){ .ptr = lo ? ptr + lo : ptr, .len = hi - lo };
}
TNC_UNUSED static inline tnc_slice_75 tinoc_slice_tnc_slice_75(tnc_slice_75 s, size_t lo, size_t hi) {
    if (hi > s.len) hi = s.len;
    if (lo > hi) lo = hi;
    return (tnc_slice_75){ .ptr = lo ? s.ptr + lo : s.ptr, .len = hi - lo };
}
TNC_UNUSED static inline tnc_slice_75 tinoc_tail_tnc_slice_75(tnc_slice_75 s, size_t lo) {
    if (lo > s.len) lo = s.len;
    return (tnc_slice_75){ .ptr = lo ? s.ptr + lo : s.ptr, .len = s.len - lo };
}
TNC_UNUSED static inline double const *tinoc_at_s_tnc_slice_75(tnc_slice_75 s, int64_t idx) { return s.ptr + tinoc_idx_s(idx, s.len); }
TNC_UNUSED static inline double const *tinoc_at_u_tnc_slice_75(tnc_slice_75 s, uint64_t idx) { return s.ptr + tinoc_idx_u(idx, s.len); }

TNC_UNUSED static inline tnc_arr_81 tinoc_fill_tnc_arr_81(uint8_t v) { tnc_arr_81 a; for (size_t i = 0; i < 4096ULL; i++) a.data[i] = v; return a; }

TNC_UNUSED static inline str_t tinoc_enum_name_tnc_m4__MemErr(tnc_m4__MemErr e)
{
    switch (e)
    {
        case 1LL: return (str_t){ .ptr = (const uint8_t *)"OutOfMemory", .len = 11 };
        case 2LL: return (str_t){ .ptr = (const uint8_t *)"InvalidAlign", .len = 12 };
        case 3LL: return (str_t){ .ptr = (const uint8_t *)"Overflow", .len = 8 };
        case 4LL: return (str_t){ .ptr = (const uint8_t *)"BufferTooSmall", .len = 14 };
        default: return (str_t){ .ptr = (const uint8_t *)"Unknown", .len = 7 };
    }
}

TNC_UNUSED static inline str_t tinoc_err_name_tnc_m4__MemErr(tnc_m4__MemErr e)
{
    return tinoc_enum_name_tnc_m4__MemErr(e);
}

TNC_UNUSED static inline str_t tinoc_enum_name_tnc_m9__Utf8Err(tnc_m9__Utf8Err e)
{
    switch (e)
    {
        case 1LL: return (str_t){ .ptr = (const uint8_t *)"Empty", .len = 5 };
        case 2LL: return (str_t){ .ptr = (const uint8_t *)"InvalidByte", .len = 11 };
        case 3LL: return (str_t){ .ptr = (const uint8_t *)"Truncated", .len = 9 };
        case 4LL: return (str_t){ .ptr = (const uint8_t *)"Overlong", .len = 8 };
        case 5LL: return (str_t){ .ptr = (const uint8_t *)"InvalidCodepoint", .len = 16 };
        case 6LL: return (str_t){ .ptr = (const uint8_t *)"BufferTooSmall", .len = 14 };
        default: return (str_t){ .ptr = (const uint8_t *)"Unknown", .len = 7 };
    }
}

TNC_UNUSED static inline str_t tinoc_err_name_tnc_m9__Utf8Err(tnc_m9__Utf8Err e)
{
    return tinoc_enum_name_tnc_m9__Utf8Err(e);
}

TNC_UNUSED static inline str_t tinoc_enum_name_tnc_m8__ParseErr(tnc_m8__ParseErr e)
{
    switch (e)
    {
        case 1LL: return (str_t){ .ptr = (const uint8_t *)"Empty", .len = 5 };
        case 2LL: return (str_t){ .ptr = (const uint8_t *)"InvalidDigit", .len = 12 };
        case 3LL: return (str_t){ .ptr = (const uint8_t *)"Overflow", .len = 8 };
        default: return (str_t){ .ptr = (const uint8_t *)"Unknown", .len = 7 };
    }
}

TNC_UNUSED static inline str_t tinoc_err_name_tnc_m8__ParseErr(tnc_m8__ParseErr e)
{
    return tinoc_enum_name_tnc_m8__ParseErr(e);
}

TNC_UNUSED static inline str_t tinoc_enum_name_tnc_m11__Color(tnc_m11__Color e)
{
    switch (e)
    {
        case 0LL: return (str_t){ .ptr = (const uint8_t *)"Red", .len = 3 };
        case 1LL: return (str_t){ .ptr = (const uint8_t *)"Green", .len = 5 };
        case 2LL: return (str_t){ .ptr = (const uint8_t *)"Blue", .len = 4 };
        default: return (str_t){ .ptr = (const uint8_t *)"Unknown", .len = 7 };
    }
}

TNC_UNUSED static inline str_t tinoc_enum_name_tnc_m10__TokenKind(tnc_m10__TokenKind e)
{
    switch (e)
    {
        case 0LL: return (str_t){ .ptr = (const uint8_t *)"Ident", .len = 5 };
        case 1LL: return (str_t){ .ptr = (const uint8_t *)"Number", .len = 6 };
        case 2LL: return (str_t){ .ptr = (const uint8_t *)"Plus", .len = 4 };
        default: return (str_t){ .ptr = (const uint8_t *)"Unknown", .len = 7 };
    }
}

TNC_UNUSED static inline str_t tinoc_enum_name_tnc_m12__ColorTag(tnc_m12__ColorTag e)
{
    switch (e)
    {
        case 0LL: return (str_t){ .ptr = (const uint8_t *)"Red", .len = 3 };
        case 1LL: return (str_t){ .ptr = (const uint8_t *)"Green", .len = 5 };
        case 2LL: return (str_t){ .ptr = (const uint8_t *)"Blue", .len = 4 };
        default: return (str_t){ .ptr = (const uint8_t *)"Unknown", .len = 7 };
    }
}

TNC_UNUSED static inline str_t tinoc_enum_name_tnc_m15__MathErr(tnc_m15__MathErr e)
{
    switch (e)
    {
        case 1LL: return (str_t){ .ptr = (const uint8_t *)"Overflow", .len = 8 };
        case 2LL: return (str_t){ .ptr = (const uint8_t *)"Underflow", .len = 9 };
        case 3LL: return (str_t){ .ptr = (const uint8_t *)"DivisionByZero", .len = 14 };
        default: return (str_t){ .ptr = (const uint8_t *)"Unknown", .len = 7 };
    }
}

TNC_UNUSED static inline str_t tinoc_err_name_tnc_m15__MathErr(tnc_m15__MathErr e)
{
    return tinoc_enum_name_tnc_m15__MathErr(e);
}

TNC_UNUSED static inline str_t tinoc_enum_name_tnc_m18__Color(tnc_m18__Color e)
{
    switch (e)
    {
        case 0LL: return (str_t){ .ptr = (const uint8_t *)"Default", .len = 7 };
        case 1LL: return (str_t){ .ptr = (const uint8_t *)"Black", .len = 5 };
        case 2LL: return (str_t){ .ptr = (const uint8_t *)"Red", .len = 3 };
        case 3LL: return (str_t){ .ptr = (const uint8_t *)"Green", .len = 5 };
        case 4LL: return (str_t){ .ptr = (const uint8_t *)"Yellow", .len = 6 };
        case 5LL: return (str_t){ .ptr = (const uint8_t *)"Blue", .len = 4 };
        case 6LL: return (str_t){ .ptr = (const uint8_t *)"Magenta", .len = 7 };
        case 7LL: return (str_t){ .ptr = (const uint8_t *)"Cyan", .len = 4 };
        case 8LL: return (str_t){ .ptr = (const uint8_t *)"White", .len = 5 };
        case 9LL: return (str_t){ .ptr = (const uint8_t *)"BrightBlack", .len = 11 };
        case 10LL: return (str_t){ .ptr = (const uint8_t *)"BrightRed", .len = 9 };
        case 11LL: return (str_t){ .ptr = (const uint8_t *)"BrightGreen", .len = 11 };
        case 12LL: return (str_t){ .ptr = (const uint8_t *)"BrightYellow", .len = 12 };
        case 13LL: return (str_t){ .ptr = (const uint8_t *)"BrightBlue", .len = 10 };
        case 14LL: return (str_t){ .ptr = (const uint8_t *)"BrightMagenta", .len = 13 };
        case 15LL: return (str_t){ .ptr = (const uint8_t *)"BrightCyan", .len = 10 };
        case 16LL: return (str_t){ .ptr = (const uint8_t *)"BrightWhite", .len = 11 };
        default: return (str_t){ .ptr = (const uint8_t *)"Unknown", .len = 7 };
    }
}

TNC_UNUSED static inline str_t tinoc_enum_name_tnc_m20__SampleKind(tnc_m20__SampleKind e)
{
    switch (e)
    {
        case 0LL: return (str_t){ .ptr = (const uint8_t *)"Alpha", .len = 5 };
        case 1LL: return (str_t){ .ptr = (const uint8_t *)"Beta", .len = 4 };
        default: return (str_t){ .ptr = (const uint8_t *)"Unknown", .len = 7 };
    }
}

TNC_UNUSED static inline str_t tinoc_enum_name_tnc_m23__Level(tnc_m23__Level e)
{
    switch (e)
    {
        case 0LL: return (str_t){ .ptr = (const uint8_t *)"Info", .len = 4 };
        case 1LL: return (str_t){ .ptr = (const uint8_t *)"Warn", .len = 4 };
        case 2LL: return (str_t){ .ptr = (const uint8_t *)"Err", .len = 3 };
        default: return (str_t){ .ptr = (const uint8_t *)"Unknown", .len = 7 };
    }
}

TNC_UNUSED static inline str_t tinoc_enum_name_tnc_m23__SampleErr(tnc_m23__SampleErr e)
{
    switch (e)
    {
        case 1LL: return (str_t){ .ptr = (const uint8_t *)"NotFound", .len = 8 };
        case 2LL: return (str_t){ .ptr = (const uint8_t *)"Timeout", .len = 7 };
        default: return (str_t){ .ptr = (const uint8_t *)"Unknown", .len = 7 };
    }
}

TNC_UNUSED static inline str_t tinoc_err_name_tnc_m23__SampleErr(tnc_m23__SampleErr e)
{
    return tinoc_enum_name_tnc_m23__SampleErr(e);
}

TNC_UNUSED static inline str_t tinoc_enum_name_tnc_m24__IoErr(tnc_m24__IoErr e)
{
    switch (e)
    {
        case 1LL: return (str_t){ .ptr = (const uint8_t *)"ReadFailed", .len = 10 };
        case 2LL: return (str_t){ .ptr = (const uint8_t *)"WriteFailed", .len = 11 };
        case 3LL: return (str_t){ .ptr = (const uint8_t *)"InvalidFd", .len = 9 };
        default: return (str_t){ .ptr = (const uint8_t *)"Unknown", .len = 7 };
    }
}

TNC_UNUSED static inline str_t tinoc_err_name_tnc_m24__IoErr(tnc_m24__IoErr e)
{
    return tinoc_enum_name_tnc_m24__IoErr(e);
}

TNC_UNUSED static inline str_t tinoc_enum_name_tnc_m24__IoTestMode(tnc_m24__IoTestMode e)
{
    switch (e)
    {
        case 0LL: return (str_t){ .ptr = (const uint8_t *)"Fast", .len = 4 };
        case 1LL: return (str_t){ .ptr = (const uint8_t *)"Safe", .len = 4 };
        default: return (str_t){ .ptr = (const uint8_t *)"Unknown", .len = 7 };
    }
}

TNC_UNUSED static inline str_t tinoc_enum_name_tnc_m25__FsErr(tnc_m25__FsErr e)
{
    switch (e)
    {
        case 1LL: return (str_t){ .ptr = (const uint8_t *)"OpenFailed", .len = 10 };
        case 2LL: return (str_t){ .ptr = (const uint8_t *)"ReadFailed", .len = 10 };
        case 3LL: return (str_t){ .ptr = (const uint8_t *)"WriteFailed", .len = 11 };
        case 4LL: return (str_t){ .ptr = (const uint8_t *)"SeekFailed", .len = 10 };
        case 5LL: return (str_t){ .ptr = (const uint8_t *)"RemoveFailed", .len = 12 };
        case 6LL: return (str_t){ .ptr = (const uint8_t *)"RenameFailed", .len = 12 };
        case 7LL: return (str_t){ .ptr = (const uint8_t *)"MkdirFailed", .len = 11 };
        case 8LL: return (str_t){ .ptr = (const uint8_t *)"RmdirFailed", .len = 11 };
        case 9LL: return (str_t){ .ptr = (const uint8_t *)"StatFailed", .len = 10 };
        case 10LL: return (str_t){ .ptr = (const uint8_t *)"Closed", .len = 6 };
        default: return (str_t){ .ptr = (const uint8_t *)"Unknown", .len = 7 };
    }
}

TNC_UNUSED static inline str_t tinoc_err_name_tnc_m25__FsErr(tnc_m25__FsErr e)
{
    return tinoc_enum_name_tnc_m25__FsErr(e);
}

TNC_UNUSED static inline str_t tinoc_enum_name_tnc_m26__OsErr(tnc_m26__OsErr e)
{
    switch (e)
    {
        case 1LL: return (str_t){ .ptr = (const uint8_t *)"EnvFailed", .len = 9 };
        case 2LL: return (str_t){ .ptr = (const uint8_t *)"GetCwdFailed", .len = 12 };
        case 3LL: return (str_t){ .ptr = (const uint8_t *)"ChdirFailed", .len = 11 };
        case 4LL: return (str_t){ .ptr = (const uint8_t *)"SpawnFailed", .len = 11 };
        default: return (str_t){ .ptr = (const uint8_t *)"Unknown", .len = 7 };
    }
}

TNC_UNUSED static inline str_t tinoc_err_name_tnc_m26__OsErr(tnc_m26__OsErr e)
{
    return tinoc_enum_name_tnc_m26__OsErr(e);
}

TNC_UNUSED static inline str_t tinoc_enum_name_tnc_m27__CliErr(tnc_m27__CliErr e)
{
    switch (e)
    {
        case 1LL: return (str_t){ .ptr = (const uint8_t *)"MissingFile", .len = 11 };
        case 2LL: return (str_t){ .ptr = (const uint8_t *)"MissingValue", .len = 12 };
        case 3LL: return (str_t){ .ptr = (const uint8_t *)"InvalidNumber", .len = 13 };
        case 4LL: return (str_t){ .ptr = (const uint8_t *)"UnknownFlag", .len = 11 };
        default: return (str_t){ .ptr = (const uint8_t *)"Unknown", .len = 7 };
    }
}

TNC_UNUSED static inline str_t tinoc_err_name_tnc_m27__CliErr(tnc_m27__CliErr e)
{
    return tinoc_enum_name_tnc_m27__CliErr(e);
}

static size_t const tnc_m4__DEFAULT_ALIGN = 16ULL;
static size_t const tnc_m4__USIZE_MAX = ~((size_t)(0));
static uint64_t const tnc_m11__FNV_OFFSET_BASIS = 14695981039346656037ULL;
static uint64_t const tnc_m11__FNV_PRIME = 1099511628211ULL;
static uint8_t const tnc_m10__SLOT_EMPTY = 0U;
static uint8_t const tnc_m10__SLOT_OCCUPIED = 1U;
static uint8_t const tnc_m10__SLOT_TOMBSTONE = 2U;
static double const tnc_m15__PI = 3.1415926535897931;
static double const tnc_m15__TAU = 6.2831853071795862;
static double const tnc_m15__E = 2.7182818284590451;
static double const tnc_m15__SQRT2 = 1.4142135623730951;
static int8_t const tnc_m15__I8_MIN = -128;
static int8_t const tnc_m15__I8_MAX = 127;
static int16_t const tnc_m15__I16_MIN = -32768;
static int16_t const tnc_m15__I16_MAX = 32767;
static int32_t const tnc_m15__I32_MIN = (-2147483647) - 1;
static int32_t const tnc_m15__I32_MAX = 2147483647;
static int64_t const tnc_m15__I64_MIN = (-9223372036854775807LL) - 1;
static int64_t const tnc_m15__I64_MAX = 9223372036854775807LL;
static uint8_t const tnc_m15__U8_MAX = 255U;
static uint16_t const tnc_m15__U16_MAX = 65535U;
static uint32_t const tnc_m15__U32_MAX = 4294967295U;
static uint64_t const tnc_m15__U64_MAX = 18446744073709551615ULL;
static str_t const tnc_m18__RESET = { .ptr = (const uint8_t *)"\033[0m", .len = 4 };
static str_t const tnc_m18__BOLD = { .ptr = (const uint8_t *)"\033[1m", .len = 4 };
static str_t const tnc_m18__DIM = { .ptr = (const uint8_t *)"\033[2m", .len = 4 };
static str_t const tnc_m18__ITALIC = { .ptr = (const uint8_t *)"\033[3m", .len = 4 };
static str_t const tnc_m18__UNDERLINE = { .ptr = (const uint8_t *)"\033[4m", .len = 4 };
static str_t const tnc_m18__BLINK = { .ptr = (const uint8_t *)"\033[5m", .len = 4 };
static str_t const tnc_m18__REVERSE = { .ptr = (const uint8_t *)"\033[7m", .len = 4 };
static str_t const tnc_m18__STRIKE = { .ptr = (const uint8_t *)"\033[9m", .len = 4 };
static str_t const tnc_m18__BLACK = { .ptr = (const uint8_t *)"\033[30m", .len = 5 };
static str_t const tnc_m18__RED = { .ptr = (const uint8_t *)"\033[31m", .len = 5 };
static str_t const tnc_m18__GREEN = { .ptr = (const uint8_t *)"\033[32m", .len = 5 };
static str_t const tnc_m18__YELLOW = { .ptr = (const uint8_t *)"\033[33m", .len = 5 };
static str_t const tnc_m18__BLUE = { .ptr = (const uint8_t *)"\033[34m", .len = 5 };
static str_t const tnc_m18__MAGENTA = { .ptr = (const uint8_t *)"\033[35m", .len = 5 };
static str_t const tnc_m18__CYAN = { .ptr = (const uint8_t *)"\033[36m", .len = 5 };
static str_t const tnc_m18__WHITE = { .ptr = (const uint8_t *)"\033[37m", .len = 5 };
static str_t const tnc_m18__BRIGHT_BLACK = { .ptr = (const uint8_t *)"\033[90m", .len = 5 };
static str_t const tnc_m18__BRIGHT_RED = { .ptr = (const uint8_t *)"\033[91m", .len = 5 };
static str_t const tnc_m18__BRIGHT_GREEN = { .ptr = (const uint8_t *)"\033[92m", .len = 5 };
static str_t const tnc_m18__BRIGHT_YELLOW = { .ptr = (const uint8_t *)"\033[93m", .len = 5 };
static str_t const tnc_m18__BRIGHT_BLUE = { .ptr = (const uint8_t *)"\033[94m", .len = 5 };
static str_t const tnc_m18__BRIGHT_MAGENTA = { .ptr = (const uint8_t *)"\033[95m", .len = 5 };
static str_t const tnc_m18__BRIGHT_CYAN = { .ptr = (const uint8_t *)"\033[96m", .len = 5 };
static str_t const tnc_m18__BRIGHT_WHITE = { .ptr = (const uint8_t *)"\033[97m", .len = 5 };
static str_t const tnc_m18__BG_BLACK = { .ptr = (const uint8_t *)"\033[40m", .len = 5 };
static str_t const tnc_m18__BG_RED = { .ptr = (const uint8_t *)"\033[41m", .len = 5 };
static str_t const tnc_m18__BG_GREEN = { .ptr = (const uint8_t *)"\033[42m", .len = 5 };
static str_t const tnc_m18__BG_YELLOW = { .ptr = (const uint8_t *)"\033[43m", .len = 5 };
static str_t const tnc_m18__BG_BLUE = { .ptr = (const uint8_t *)"\033[44m", .len = 5 };
static str_t const tnc_m18__BG_MAGENTA = { .ptr = (const uint8_t *)"\033[45m", .len = 5 };
static str_t const tnc_m18__BG_CYAN = { .ptr = (const uint8_t *)"\033[46m", .len = 5 };
static str_t const tnc_m18__BG_WHITE = { .ptr = (const uint8_t *)"\033[47m", .len = 5 };
static str_t const tnc_m18__BG_BRIGHT_BLACK = { .ptr = (const uint8_t *)"\033[100m", .len = 6 };
static str_t const tnc_m18__BG_BRIGHT_RED = { .ptr = (const uint8_t *)"\033[101m", .len = 6 };
static str_t const tnc_m18__BG_BRIGHT_GREEN = { .ptr = (const uint8_t *)"\033[102m", .len = 6 };
static str_t const tnc_m18__BG_BRIGHT_YELLOW = { .ptr = (const uint8_t *)"\033[103m", .len = 6 };
static str_t const tnc_m18__BG_BRIGHT_BLUE = { .ptr = (const uint8_t *)"\033[104m", .len = 6 };
static str_t const tnc_m18__BG_BRIGHT_MAGENTA = { .ptr = (const uint8_t *)"\033[105m", .len = 6 };
static str_t const tnc_m18__BG_BRIGHT_CYAN = { .ptr = (const uint8_t *)"\033[106m", .len = 6 };
static str_t const tnc_m18__BG_BRIGHT_WHITE = { .ptr = (const uint8_t *)"\033[107m", .len = 6 };
static str_t const tnc_m18__CLEAR_SCREEN = { .ptr = (const uint8_t *)"\033[2J\033[H", .len = 7 };
static str_t const tnc_m18__CLEAR_LINE = { .ptr = (const uint8_t *)"\033[2K\r", .len = 5 };
static str_t const tnc_m18__CURSOR_HOME = { .ptr = (const uint8_t *)"\033[H", .len = 3 };
static str_t const tnc_m18__HIDE_CURSOR = { .ptr = (const uint8_t *)"\033[\?25l", .len = 6 };
static str_t const tnc_m18__SHOW_CURSOR = { .ptr = (const uint8_t *)"\033[\?25h", .len = 6 };
static int64_t const tnc_m19__NS_PER_US = 1000LL;
static int64_t const tnc_m19__NS_PER_MS = 1000000LL;
static int64_t const tnc_m19__NS_PER_SEC = 1000000000LL;
static int32_t const tnc_m19__CLOCK_REALTIME = 0;
static int32_t const tnc_m19__CLOCK_MONOTONIC = 1;
static uint8_t const tnc_m22__SEP = 47U;
static int32_t const tnc_m24__STDIN_FD = 0;
static int32_t const tnc_m24__STDOUT_FD = 1;
static int32_t const tnc_m24__STDERR_FD = 2;
static int32_t const tnc_m25__SEEK_SET = 0;
static int32_t const tnc_m25__SEEK_END = 2;
static int32_t const tnc_m25__F_OK = 0;
static str_t const tnc_m2__STD_VERSION = { .ptr = (const uint8_t *)"beta-v1.0-p1", .len = 12 };

TNC_UNUSED static void tnc_m4__oom_panic(str_t const msg);
TNC_UNUSED static size_t tnc_m4__kb(size_t const n);
TNC_UNUSED static bool tnc_m4__is_power_of_two(size_t const x);
TNC_UNUSED static void tnc_m4__copy(void * const dst, void const * const src, size_t const len);
TNC_UNUSED static void tnc_m4__zero(void * const dst, size_t const len);
TNC_UNUSED static tnc_res_6 tnc_a4__Arena__try_create(size_t const cap);
TNC_UNUSED static tnc_m4__Arena tnc_a4__Arena__create(size_t const cap);
TNC_UNUSED static void tnc_a4__Arena__destroy(tnc_m4__Arena * const a);
TNC_UNUSED static tnc_res_7 tnc_a4__Arena__try_alloc_uninit(tnc_m4__Arena * const a, size_t const size, size_t const align);
TNC_UNUSED static tnc_res_7 tnc_a4__Arena__try_alloc_aligned(tnc_m4__Arena * const a, size_t const size, size_t const align);
TNC_UNUSED static tnc_res_7 tnc_a4__Arena__try_realloc_aligned(tnc_m4__Arena * const a, void * const old_ptr, size_t const old_size, size_t const new_size, size_t const align);
TNC_UNUSED static void * tnc_a4__Arena__alloc_uninit(tnc_m4__Arena * const a, size_t const size, size_t const align);
TNC_UNUSED static tnc_res_7 tnc_a4__Allocator__try_alloc(tnc_m4__Allocator const a, size_t const size, size_t const align);
TNC_UNUSED static void * tnc_a4__Allocator__alloc(tnc_m4__Allocator const a, size_t const size, size_t const align);
TNC_UNUSED static tnc_res_7 tnc_a4__Allocator__try_realloc(tnc_m4__Allocator const a, void * const ptr, size_t const old_size, size_t const new_size, size_t const align);
TNC_UNUSED static void * tnc_a4__Allocator__realloc(tnc_m4__Allocator const a, void * const ptr, size_t const old_size, size_t const new_size, size_t const align);
TNC_UNUSED static void tnc_a4__Allocator__free(tnc_m4__Allocator const a, void * const ptr, size_t const old_size, size_t const align);
TNC_UNUSED static void * tnc_m4__heap_alloc_impl(void * const ctx, size_t const size, size_t const align);
TNC_UNUSED static void * tnc_m4__heap_realloc_impl(void * const ctx, void * const ptr, size_t const old_size, size_t const new_size, size_t const align);
TNC_UNUSED static void tnc_m4__heap_free_impl(void * const ctx, void * const ptr, size_t const old_size, size_t const align);
TNC_UNUSED static tnc_m4__Allocator tnc_m4__heap_allocator(void);
TNC_UNUSED static void * tnc_m4__arena_alloc_impl(void * const ctx, size_t const size, size_t const align);
TNC_UNUSED static void * tnc_m4__arena_realloc_impl(void * const ctx, void * const ptr, size_t const old_size, size_t const new_size, size_t const align);
TNC_UNUSED static void tnc_m4__arena_free_impl(void * const ctx, void * const ptr, size_t const old_size, size_t const align);
TNC_UNUSED static tnc_m4__Allocator tnc_a4__Arena__allocator(tnc_m4__Arena * const a);
TNC_UNUSED static tnc_m4__FixedBufferAllocator tnc_a4__FixedBufferAllocator__init(tnc_slice_4 const backing);
TNC_UNUSED static void * tnc_m4__fba_alloc_impl(void * const ctx, size_t const size, size_t const align);
TNC_UNUSED static void * tnc_m4__fba_realloc_impl(void * const ctx, void * const ptr, size_t const old_size, size_t const new_size, size_t const align);
TNC_UNUSED static void tnc_m4__fba_free_impl(void * const ctx, void * const ptr, size_t const old_size, size_t const align);
TNC_UNUSED static tnc_m4__Allocator tnc_a4__FixedBufferAllocator__allocator(tnc_m4__FixedBufferAllocator * const f);
TNC_UNUSED static uint8_t tnc_m9__to_lower_ascii(uint8_t const b);
TNC_UNUSED static bool tnc_m8__eq(str_t const a, str_t const b);
TNC_UNUSED static int32_t tnc_m8__cmp(str_t const a, str_t const b);
TNC_UNUSED static bool tnc_m8__eq_ignore_ascii_case(str_t const a, str_t const b);
TNC_UNUSED static str_t tnc_m8__slice_range(str_t const s, size_t const start, size_t const end);
TNC_UNUSED static bool tnc_m8__starts_with(str_t const s, str_t const prefix);
TNC_UNUSED static str_t tnc_m8__clone(tnc_m4__Arena * const a, str_t const s);
TNC_UNUSED static str_t tnc_m8__from_cstr(uint8_t const * const p);
TNC_UNUSED static tnc_m7__String tnc_a7__String__init_in(tnc_m4__Allocator const alloc);
TNC_UNUSED static tnc_m7__String tnc_a7__String__init(void);
TNC_UNUSED static tnc_m7__String tnc_a7__String__with_capacity_in(tnc_m4__Allocator const alloc, size_t const cap);
TNC_UNUSED static tnc_m7__String tnc_a7__String__with_capacity(size_t const cap);
TNC_UNUSED static tnc_m7__String tnc_a7__String__from_str_in(tnc_m4__Allocator const alloc, str_t const s);
TNC_UNUSED static tnc_m7__String tnc_a7__String__from_str(str_t const s);
TNC_UNUSED static void tnc_a7__String__deinit(tnc_m7__String * const s);
TNC_UNUSED static void tnc_a7__String__reserve(tnc_m7__String * const s, size_t const extra);
TNC_UNUSED static str_t tnc_a7__String__as_str(tnc_m7__String const * const s);
TNC_UNUSED static uint8_t const * tnc_a7__String__as_cstr(tnc_m7__String const * const s);
TNC_UNUSED static void tnc_a7__String__push_byte(tnc_m7__String * const s, uint8_t const b);
TNC_UNUSED static void tnc_a7__String__push_str(tnc_m7__String * const s, str_t const text);
TNC_UNUSED static void tnc_a7__String__push_u64(tnc_m7__String * const s, uint64_t const n);
TNC_UNUSED static uint64_t tnc_m11__fnv1a_str(str_t const s);
TNC_UNUSED static size_t tnc_m10__next_pow2_min(size_t const n);
TNC_UNUSED static size_t tnc_m23__write_until_placeholder(tnc_m7__String * const out, str_t const tmpl, size_t const start, bool * const found);
TNC_UNUSED static void tnc_m23__write_template_tail(tnc_m7__String * const out, str_t const tmpl, size_t const start);
TNC_UNUSED static tnc_res_19 tnc_m24__write_all(int32_t const fd, tnc_slice_5 const data);
TNC_UNUSED static tnc_res_19 tnc_m24__write_str(int32_t const fd, str_t const s);
TNC_UNUSED static tnc_res_24 tnc_m25__open_with_mode(str_t const path, str_t const mode);
TNC_UNUSED static tnc_res_24 tnc_a25__File__open_read(str_t const path);
TNC_UNUSED static void tnc_a25__File__close(tnc_m25__File * const f);
TNC_UNUSED static tnc_res_26 tnc_a25__File__read(tnc_m25__File * const f, tnc_slice_4 const buf);
TNC_UNUSED static tnc_res_27 tnc_m25__read_to_string(str_t const path);
TNC_UNUSED static tnc_res_28 tnc_m25__read_file(tnc_m4__Arena * const a, str_t const path);
TNC_UNUSED static tnc_m6__Vec__str tnc_m26__args(int32_t const argc, uint8_t const * const * const argv);
TNC_UNUSED static tnc_res_33 tnc_m27__parse_usize_arg(str_t const s);
TNC_UNUSED static tnc_res_34 tnc_m27__parse_args(tnc_m6__Vec__str const * const args);
TNC_UNUSED static bool tnc_m28__contains_ignore_case(str_t const haystack, str_t const needle);
TNC_UNUSED static tnc_m6__Vec__tnc_m28__MatchLine tnc_m28__find_matches(tnc_m4__Allocator const alloc, str_t const text, str_t const query);
TNC_UNUSED static tnc_m7__String tnc_m28__format_match_line(tnc_m4__Allocator const alloc, tnc_m28__MatchLine const m);
TNC_UNUSED static bool tnc_m29__is_space(uint8_t const b);
TNC_UNUSED static bool tnc_m29__is_word_byte(uint8_t const b);
TNC_UNUSED static uint8_t tnc_m29__to_lower_ascii(uint8_t const b);
TNC_UNUSED static tnc_m29__FileStats tnc_m29__analyze(str_t const text);
TNC_UNUSED static tnc_m6__Vec__tnc_m29__WordCount tnc_m29__top_words(tnc_m4__Arena * const arena, tnc_m4__Allocator const out_alloc, str_t const text, size_t const limit);
TNC_UNUSED static void tnc_m1__print_usage(void);
TNC_UNUSED static tnc_m3__Option__usize tnc_a3__Option__some__usize(size_t const val);
TNC_UNUSED static tnc_m3__Option__usize tnc_a3__Option__none__usize(void);
TNC_UNUSED static tnc_m6__Vec__str tnc_a6__Vec__init_in__str(tnc_m4__Allocator const alloc);
TNC_UNUSED static tnc_m6__Vec__str tnc_a6__Vec__init__str(void);
TNC_UNUSED static void tnc_a6__Vec__deinit__str(tnc_m6__Vec__str * const v);
TNC_UNUSED static void tnc_a6__Vec__reserve__str(tnc_m6__Vec__str * const v, size_t const extra);
TNC_UNUSED static void tnc_a6__Vec__push__str(tnc_m6__Vec__str * const v, str_t const val);
TNC_UNUSED static uint64_t tnc_m11__hash_value__str(str_t const val);
TNC_UNUSED static bool tnc_m11__key_eq__str(str_t const a, str_t const b);
TNC_UNUSED static size_t tnc_a6__Vec__len__str(tnc_m6__Vec__str const * const v);
TNC_UNUSED static str_t tnc_a6__Vec__at__str(tnc_m6__Vec__str const * const v, size_t const idx);
TNC_UNUSED static void tnc_m23__format_into__str(tnc_m7__String * const out, str_t const val);
TNC_UNUSED static void tnc_m23__format_into__usize(tnc_m7__String * const out, size_t const val);
TNC_UNUSED static void tnc_m23__formatf_into__P1_str(tnc_m7__String * const out, str_t const tmpl, str_t const __pack_0);
TNC_UNUSED static tnc_m7__String tnc_m23__format__P1_str(str_t const tmpl, str_t const __pack_0);
TNC_UNUSED static void tnc_m24__fprintlnf__P1_str(int32_t const fd, str_t const tmpl, str_t const __pack_0);
TNC_UNUSED static tnc_m6__Vec__tnc_m28__MatchLine tnc_a6__Vec__init_in__tnc_m28__MatchLine(tnc_m4__Allocator const alloc);
TNC_UNUSED static void tnc_a6__Vec__reserve__tnc_m28__MatchLine(tnc_m6__Vec__tnc_m28__MatchLine * const v, size_t const extra);
TNC_UNUSED static void tnc_a6__Vec__push__tnc_m28__MatchLine(tnc_m6__Vec__tnc_m28__MatchLine * const v, tnc_m28__MatchLine const val);
TNC_UNUSED static size_t tnc_a6__Vec__len__tnc_m28__MatchLine(tnc_m6__Vec__tnc_m28__MatchLine const * const v);
TNC_UNUSED static tnc_m28__MatchLine tnc_a6__Vec__at__tnc_m28__MatchLine(tnc_m6__Vec__tnc_m28__MatchLine const * const v, size_t const idx);
TNC_UNUSED static tnc_m6__Vec__tnc_m29__WordCount tnc_a6__Vec__init_in__tnc_m29__WordCount(tnc_m4__Allocator const alloc);
TNC_UNUSED static tnc_m10__HashMap__str__usize tnc_a10__HashMap__init__str__usize(void);
TNC_UNUSED static void tnc_a10__HashMap__deinit__str__usize(tnc_m10__HashMap__str__usize * const m);
TNC_UNUSED static tnc_m3__Option__usize tnc_a10__HashMap__get__str__usize(tnc_m10__HashMap__str__usize const * const m, str_t const key);
TNC_UNUSED static size_t tnc_a3__Option__unwrap_or__usize(tnc_m3__Option__usize const o, size_t const fallback);
TNC_UNUSED static size_t tnc_a10__HashMap__get_or__str__usize(tnc_m10__HashMap__str__usize const * const m, str_t const key, size_t const fallback);
TNC_UNUSED static void tnc_a10__HashMap__rehash__str__usize(tnc_m10__HashMap__str__usize * const m, size_t const new_cap);
TNC_UNUSED static tnc_m3__Option__usize tnc_a10__HashMap__put__str__usize(tnc_m10__HashMap__str__usize * const m, str_t const key, size_t const val);
TNC_UNUSED static tnc_m10__HashMapIter__str__usize tnc_a10__HashMap__iter__str__usize(tnc_m10__HashMap__str__usize const * const m);
TNC_UNUSED static tnc_m3__Option__tnc_m10__MapEntry__str__usize tnc_a3__Option__some__tnc_m10__MapEntry__str__usize(tnc_m10__MapEntry__str__usize const val);
TNC_UNUSED static tnc_m3__Option__tnc_m10__MapEntry__str__usize tnc_a3__Option__none__tnc_m10__MapEntry__str__usize(void);
TNC_UNUSED static tnc_m3__Option__tnc_m10__MapEntry__str__usize tnc_a10__HashMapIter__next__str__usize(tnc_m10__HashMapIter__str__usize * const it);
TNC_UNUSED static bool tnc_a3__Option__is_none__tnc_m10__MapEntry__str__usize(tnc_m3__Option__tnc_m10__MapEntry__str__usize const o);
TNC_UNUSED static tnc_m10__MapEntry__str__usize tnc_a3__Option__unwrap__tnc_m10__MapEntry__str__usize(tnc_m3__Option__tnc_m10__MapEntry__str__usize const o);
TNC_UNUSED static void tnc_a6__Vec__reserve__tnc_m29__WordCount(tnc_m6__Vec__tnc_m29__WordCount * const v, size_t const extra);
TNC_UNUSED static void tnc_a6__Vec__push__tnc_m29__WordCount(tnc_m6__Vec__tnc_m29__WordCount * const v, tnc_m29__WordCount const val);
TNC_UNUSED static size_t tnc_a6__Vec__len__tnc_m29__WordCount(tnc_m6__Vec__tnc_m29__WordCount const * const v);
TNC_UNUSED static tnc_m29__WordCount tnc_a6__Vec__at__tnc_m29__WordCount(tnc_m6__Vec__tnc_m29__WordCount const * const v, size_t const idx);
TNC_UNUSED static void tnc_a6__Vec__set__tnc_m29__WordCount(tnc_m6__Vec__tnc_m29__WordCount * const v, size_t const idx, tnc_m29__WordCount const val);
TNC_UNUSED static void tnc_a6__Vec__truncate__tnc_m29__WordCount(tnc_m6__Vec__tnc_m29__WordCount * const v, size_t const new_len);
TNC_UNUSED static void tnc_m23__format_many_into__P1_str(tnc_m7__String * const out, str_t const __pack_0);
TNC_UNUSED static void tnc_m24__fprintln__P1_str(int32_t const fd, str_t const __pack_0);
TNC_UNUSED static void tnc_m24__println__P1_str(str_t const __pack_0);
TNC_UNUSED static void tnc_m24__printlnf__P1_str(str_t const tmpl, str_t const __pack_0);
TNC_UNUSED static void tnc_m23__formatf_into__P4_usize_usize_usize_usize(tnc_m7__String * const out, str_t const tmpl, size_t const __pack_0, size_t const __pack_1, size_t const __pack_2, size_t const __pack_3);
TNC_UNUSED static tnc_m7__String tnc_m23__format__P4_usize_usize_usize_usize(str_t const tmpl, size_t const __pack_0, size_t const __pack_1, size_t const __pack_2, size_t const __pack_3);
TNC_UNUSED static void tnc_m24__fprintlnf__P4_usize_usize_usize_usize(int32_t const fd, str_t const tmpl, size_t const __pack_0, size_t const __pack_1, size_t const __pack_2, size_t const __pack_3);
TNC_UNUSED static void tnc_m24__printlnf__P4_usize_usize_usize_usize(str_t const tmpl, size_t const __pack_0, size_t const __pack_1, size_t const __pack_2, size_t const __pack_3);
TNC_UNUSED static void tnc_m23__formatf_into__P2_str_usize(tnc_m7__String * const out, str_t const tmpl, str_t const __pack_0, size_t const __pack_1);
TNC_UNUSED static tnc_m7__String tnc_m23__format__P2_str_usize(str_t const tmpl, str_t const __pack_0, size_t const __pack_1);
TNC_UNUSED static void tnc_m24__fprintlnf__P2_str_usize(int32_t const fd, str_t const tmpl, str_t const __pack_0, size_t const __pack_1);
TNC_UNUSED static void tnc_m24__printlnf__P2_str_usize(str_t const tmpl, str_t const __pack_0, size_t const __pack_1);
TNC_UNUSED static void tnc_m23__formatf_into__P1_usize(tnc_m7__String * const out, str_t const tmpl, size_t const __pack_0);
TNC_UNUSED static tnc_m7__String tnc_m23__format__P1_usize(str_t const tmpl, size_t const __pack_0);
TNC_UNUSED static void tnc_m24__fprintlnf__P1_usize(int32_t const fd, str_t const tmpl, size_t const __pack_0);
TNC_UNUSED static void tnc_m24__printlnf__P1_usize(str_t const tmpl, size_t const __pack_0);
TNC_UNUSED static void tnc_m23__formatf_into__P3_usize_str_usize(tnc_m7__String * const out, str_t const tmpl, size_t const __pack_0, str_t const __pack_1, size_t const __pack_2);
TNC_UNUSED static tnc_m7__String tnc_m23__format__P3_usize_str_usize(str_t const tmpl, size_t const __pack_0, str_t const __pack_1, size_t const __pack_2);
TNC_UNUSED static void tnc_m24__fprintlnf__P3_usize_str_usize(int32_t const fd, str_t const tmpl, size_t const __pack_0, str_t const __pack_1, size_t const __pack_2);
TNC_UNUSED static void tnc_m24__printlnf__P3_usize_str_usize(str_t const tmpl, size_t const __pack_0, str_t const __pack_1, size_t const __pack_2);

TNC_UNUSED static void tnc_m4__oom_panic(str_t const msg)
{
    (void)msg;
    write(2, (void const *)(msg.ptr), msg.len);
    abort();
}

TNC_UNUSED static size_t tnc_m4__kb(size_t const n)
{
    (void)n;
    return tinoc_mul_usize(n, 1024ULL);
}

TNC_UNUSED static bool tnc_m4__is_power_of_two(size_t const x)
{
    (void)x;
    return (x != 0ULL) && ((x & tinoc_sub_usize(x, 1ULL)) == 0ULL);
}

TNC_UNUSED static void tnc_m4__copy(void * const dst, void const * const src, size_t const len)
{
    (void)dst;
    (void)src;
    (void)len;
    if (len == 0ULL)
    {
        return;
    }
    memcpy(dst, src, len);
}

TNC_UNUSED static void tnc_m4__zero(void * const dst, size_t const len)
{
    (void)dst;
    (void)len;
    if (len == 0ULL)
    {
        return;
    }
    memset(dst, 0, len);
}

TNC_UNUSED static tnc_res_6 tnc_a4__Arena__try_create(size_t const cap)
{
    (void)cap;
    if (cap == 0ULL)
    {
        return (tnc_res_6){ .is_err = true, .err = tnc_m4__MemErr_BufferTooSmall };
    }
    void * const raw = malloc(cap);
    if (raw == NULL)
    {
        return (tnc_res_6){ .is_err = true, .err = tnc_m4__MemErr_OutOfMemory };
    }
    return (tnc_res_6){ .is_err = false, .ok = (tnc_m4__Arena){ .base = (uint8_t *)(raw), .cap = cap, .offset = 0ULL, .last_offset = 0ULL, .owns_backing = true } };
}

TNC_UNUSED static tnc_m4__Arena tnc_a4__Arena__create(size_t const cap)
{
    (void)cap;
    tnc_res_6 _tnc_res_1 = tnc_a4__Arena__try_create(cap);
    tnc_m4__Arena _tnc_cat_1;
    if (_tnc_res_1.is_err)
    {
        tnc_m4__oom_panic((str_t){ .ptr = (const uint8_t *)"std.mem: Arena.create failed\n", .len = 29 });
        return (tnc_m4__Arena){ .base = NULL, .cap = 0ULL, .offset = 0ULL, .last_offset = 0ULL, .owns_backing = false };
    }
    else
    {
        _tnc_cat_1 = _tnc_res_1.ok;
    }
    return _tnc_cat_1;
}

TNC_UNUSED static void tnc_a4__Arena__destroy(tnc_m4__Arena * const a)
{
    (void)a;
    if ((*a).owns_backing && ((*a).base != NULL))
    {
        free((void *)((*a).base));
    }
    (*a).base = NULL;
    (*a).cap = 0ULL;
    (*a).offset = 0ULL;
    (*a).last_offset = 0ULL;
    (*a).owns_backing = false;
}

TNC_UNUSED static tnc_res_7 tnc_a4__Arena__try_alloc_uninit(tnc_m4__Arena * const a, size_t const size, size_t const align)
{
    (void)a;
    (void)size;
    (void)align;
    if (!tnc_m4__is_power_of_two(align))
    {
        return (tnc_res_7){ .is_err = true, .err = tnc_m4__MemErr_InvalidAlign };
    }
    size_t const mask = tinoc_sub_usize(align, 1ULL);
    if ((*a).offset > tinoc_sub_usize(tnc_m4__USIZE_MAX, mask))
    {
        return (tnc_res_7){ .is_err = true, .err = tnc_m4__MemErr_Overflow };
    }
    size_t const aligned = tinoc_add_usize((*a).offset, mask) & (~mask);
    if (size > tinoc_sub_usize(tnc_m4__USIZE_MAX, aligned))
    {
        return (tnc_res_7){ .is_err = true, .err = tnc_m4__MemErr_Overflow };
    }
    size_t const end = tinoc_add_usize(aligned, size);
    if (end > (*a).cap)
    {
        return (tnc_res_7){ .is_err = true, .err = tnc_m4__MemErr_OutOfMemory };
    }
    (*a).last_offset = aligned;
    (*a).offset = end;
    return (tnc_res_7){ .is_err = false, .ok = (void *)(&(*a).base[aligned]) };
}

TNC_UNUSED static tnc_res_7 tnc_a4__Arena__try_alloc_aligned(tnc_m4__Arena * const a, size_t const size, size_t const align)
{
    (void)a;
    (void)size;
    (void)align;
    tnc_res_7 _tnc_try_1 = tnc_a4__Arena__try_alloc_uninit(a, size, align);
    if (_tnc_try_1.is_err)
    {
        return (tnc_res_7){ .is_err = true, .err = _tnc_try_1.err };
    }
    void * const p = _tnc_try_1.ok;
    tnc_m4__zero(p, size);
    return (tnc_res_7){ .is_err = false, .ok = p };
}

TNC_UNUSED static tnc_res_7 tnc_a4__Arena__try_realloc_aligned(tnc_m4__Arena * const a, void * const old_ptr, size_t const old_size, size_t const new_size, size_t const align)
{
    (void)a;
    (void)old_ptr;
    (void)old_size;
    (void)new_size;
    (void)align;
    if (!tnc_m4__is_power_of_two(align))
    {
        return (tnc_res_7){ .is_err = true, .err = tnc_m4__MemErr_InvalidAlign };
    }
    if (old_ptr == NULL)
    {
        return tnc_a4__Arena__try_alloc_aligned(a, new_size, align);
    }
    void * const last_ptr = (void *)(&(*a).base[(*a).last_offset]);
    if ((old_ptr == last_ptr) && (tinoc_add_usize((*a).last_offset, old_size) == (*a).offset))
    {
        if (new_size > tinoc_sub_usize(tnc_m4__USIZE_MAX, (*a).last_offset))
        {
            return (tnc_res_7){ .is_err = true, .err = tnc_m4__MemErr_Overflow };
        }
        size_t const new_end = tinoc_add_usize((*a).last_offset, new_size);
        if (new_end > (*a).cap)
        {
            return (tnc_res_7){ .is_err = true, .err = tnc_m4__MemErr_OutOfMemory };
        }
        if (new_size > old_size)
        {
            tnc_m4__zero((void *)(&(*a).base[(*a).offset]), tinoc_sub_usize(new_size, old_size));
        }
        (*a).offset = new_end;
        return (tnc_res_7){ .is_err = false, .ok = old_ptr };
    }
    tnc_res_7 _tnc_try_1 = tnc_a4__Arena__try_alloc_uninit(a, new_size, align);
    if (_tnc_try_1.is_err)
    {
        return (tnc_res_7){ .is_err = true, .err = _tnc_try_1.err };
    }
    void * const dst = _tnc_try_1.ok;
    size_t copy_len = old_size;
    if (new_size < copy_len)
    {
        copy_len = new_size;
    }
    tnc_m4__copy(dst, (void const *)(old_ptr), copy_len);
    if (new_size > old_size)
    {
        uint8_t * const tail = (uint8_t *)(dst);
        tnc_m4__zero((void *)(&tail[old_size]), tinoc_sub_usize(new_size, old_size));
    }
    return (tnc_res_7){ .is_err = false, .ok = dst };
}

TNC_UNUSED static void * tnc_a4__Arena__alloc_uninit(tnc_m4__Arena * const a, size_t const size, size_t const align)
{
    (void)a;
    (void)size;
    (void)align;
    tnc_res_7 _tnc_res_1 = tnc_a4__Arena__try_alloc_uninit(a, size, align);
    void * _tnc_cat_1;
    if (_tnc_res_1.is_err)
    {
        tnc_m4__oom_panic((str_t){ .ptr = (const uint8_t *)"std.mem: Arena.alloc_uninit out of memory\n", .len = 42 });
        return NULL;
    }
    else
    {
        _tnc_cat_1 = _tnc_res_1.ok;
    }
    return _tnc_cat_1;
}

TNC_UNUSED static tnc_res_7 tnc_a4__Allocator__try_alloc(tnc_m4__Allocator const a, size_t const size, size_t const align)
{
    (void)a;
    (void)size;
    (void)align;
    if ((align != 0ULL) && (!tnc_m4__is_power_of_two(align)))
    {
        return (tnc_res_7){ .is_err = true, .err = tnc_m4__MemErr_InvalidAlign };
    }
    size_t req_align = align;
    if (req_align == 0ULL)
    {
        req_align = tnc_m4__DEFAULT_ALIGN;
    }
    void * const p = a.alloc_fn(a.ctx, size, req_align);
    if (p == NULL)
    {
        return (tnc_res_7){ .is_err = true, .err = tnc_m4__MemErr_OutOfMemory };
    }
    return (tnc_res_7){ .is_err = false, .ok = p };
}

TNC_UNUSED static void * tnc_a4__Allocator__alloc(tnc_m4__Allocator const a, size_t const size, size_t const align)
{
    (void)a;
    (void)size;
    (void)align;
    tnc_res_7 _tnc_res_1 = tnc_a4__Allocator__try_alloc(a, size, align);
    void * _tnc_cat_1;
    if (_tnc_res_1.is_err)
    {
        tnc_m4__oom_panic((str_t){ .ptr = (const uint8_t *)"std.mem: Allocator.alloc out of memory\n", .len = 39 });
        return NULL;
    }
    else
    {
        _tnc_cat_1 = _tnc_res_1.ok;
    }
    return _tnc_cat_1;
}

TNC_UNUSED static tnc_res_7 tnc_a4__Allocator__try_realloc(tnc_m4__Allocator const a, void * const ptr, size_t const old_size, size_t const new_size, size_t const align)
{
    (void)a;
    (void)ptr;
    (void)old_size;
    (void)new_size;
    (void)align;
    if ((align != 0ULL) && (!tnc_m4__is_power_of_two(align)))
    {
        return (tnc_res_7){ .is_err = true, .err = tnc_m4__MemErr_InvalidAlign };
    }
    size_t req_align = align;
    if (req_align == 0ULL)
    {
        req_align = tnc_m4__DEFAULT_ALIGN;
    }
    void * const p = a.realloc_fn(a.ctx, ptr, old_size, new_size, req_align);
    if (p == NULL)
    {
        return (tnc_res_7){ .is_err = true, .err = tnc_m4__MemErr_OutOfMemory };
    }
    return (tnc_res_7){ .is_err = false, .ok = p };
}

TNC_UNUSED static void * tnc_a4__Allocator__realloc(tnc_m4__Allocator const a, void * const ptr, size_t const old_size, size_t const new_size, size_t const align)
{
    (void)a;
    (void)ptr;
    (void)old_size;
    (void)new_size;
    (void)align;
    tnc_res_7 _tnc_res_1 = tnc_a4__Allocator__try_realloc(a, ptr, old_size, new_size, align);
    void * _tnc_cat_1;
    if (_tnc_res_1.is_err)
    {
        tnc_m4__oom_panic((str_t){ .ptr = (const uint8_t *)"std.mem: Allocator.realloc out of memory\n", .len = 41 });
        return NULL;
    }
    else
    {
        _tnc_cat_1 = _tnc_res_1.ok;
    }
    return _tnc_cat_1;
}

TNC_UNUSED static void tnc_a4__Allocator__free(tnc_m4__Allocator const a, void * const ptr, size_t const old_size, size_t const align)
{
    (void)a;
    (void)ptr;
    (void)old_size;
    (void)align;
    if (ptr == NULL)
    {
        return;
    }
    size_t req_align = align;
    if (req_align == 0ULL)
    {
        req_align = tnc_m4__DEFAULT_ALIGN;
    }
    a.free_fn(a.ctx, ptr, old_size, req_align);
}

TNC_UNUSED static void * tnc_m4__heap_alloc_impl(void * const ctx, size_t const size, size_t const align)
{
    (void)ctx;
    (void)size;
    (void)align;
    size_t req = size;
    if (req == 0ULL)
    {
        req = 1ULL;
    }
    return malloc(req);
}

TNC_UNUSED static void * tnc_m4__heap_realloc_impl(void * const ctx, void * const ptr, size_t const old_size, size_t const new_size, size_t const align)
{
    (void)ctx;
    (void)ptr;
    (void)old_size;
    (void)new_size;
    (void)align;
    size_t req = new_size;
    if (req == 0ULL)
    {
        req = 1ULL;
    }
    return realloc(ptr, req);
}

TNC_UNUSED static void tnc_m4__heap_free_impl(void * const ctx, void * const ptr, size_t const old_size, size_t const align)
{
    (void)ctx;
    (void)ptr;
    (void)old_size;
    (void)align;
    if (ptr != NULL)
    {
        free(ptr);
    }
}

TNC_UNUSED static tnc_m4__Allocator tnc_m4__heap_allocator(void)
{
    return (tnc_m4__Allocator){ .ctx = NULL, .alloc_fn = tnc_m4__heap_alloc_impl, .realloc_fn = tnc_m4__heap_realloc_impl, .free_fn = tnc_m4__heap_free_impl };
}

TNC_UNUSED static void * tnc_m4__arena_alloc_impl(void * const ctx, size_t const size, size_t const align)
{
    (void)ctx;
    (void)size;
    (void)align;
    tnc_m4__Arena * const a = (tnc_m4__Arena *)(ctx);
    tnc_res_7 _tnc_res_1 = tnc_a4__Arena__try_alloc_uninit(&(*a), size, align);
    void * _tnc_cat_1;
    if (_tnc_res_1.is_err)
    {
        _tnc_cat_1 = NULL;
    }
    else
    {
        _tnc_cat_1 = _tnc_res_1.ok;
    }
    return _tnc_cat_1;
}

TNC_UNUSED static void * tnc_m4__arena_realloc_impl(void * const ctx, void * const ptr, size_t const old_size, size_t const new_size, size_t const align)
{
    (void)ctx;
    (void)ptr;
    (void)old_size;
    (void)new_size;
    (void)align;
    tnc_m4__Arena * const a = (tnc_m4__Arena *)(ctx);
    tnc_res_7 _tnc_res_1 = tnc_a4__Arena__try_realloc_aligned(&(*a), ptr, old_size, new_size, align);
    void * _tnc_cat_1;
    if (_tnc_res_1.is_err)
    {
        _tnc_cat_1 = NULL;
    }
    else
    {
        _tnc_cat_1 = _tnc_res_1.ok;
    }
    return _tnc_cat_1;
}

TNC_UNUSED static void tnc_m4__arena_free_impl(void * const ctx, void * const ptr, size_t const old_size, size_t const align)
{
    (void)ctx;
    (void)ptr;
    (void)old_size;
    (void)align;
}

TNC_UNUSED static tnc_m4__Allocator tnc_a4__Arena__allocator(tnc_m4__Arena * const a)
{
    (void)a;
    return (tnc_m4__Allocator){ .ctx = (void *)(a), .alloc_fn = tnc_m4__arena_alloc_impl, .realloc_fn = tnc_m4__arena_realloc_impl, .free_fn = tnc_m4__arena_free_impl };
}

TNC_UNUSED static tnc_m4__FixedBufferAllocator tnc_a4__FixedBufferAllocator__init(tnc_slice_4 const backing)
{
    (void)backing;
    return (tnc_m4__FixedBufferAllocator){ .buf = backing, .offset = 0ULL, .last_offset = 0ULL };
}

TNC_UNUSED static void * tnc_m4__fba_alloc_impl(void * const ctx, size_t const size, size_t const align)
{
    (void)ctx;
    (void)size;
    (void)align;
    tnc_m4__FixedBufferAllocator * const f = (tnc_m4__FixedBufferAllocator *)(ctx);
    if (!tnc_m4__is_power_of_two(align))
    {
        return NULL;
    }
    size_t const mask = tinoc_sub_usize(align, 1ULL);
    if ((*f).offset > tinoc_sub_usize(tnc_m4__USIZE_MAX, mask))
    {
        return NULL;
    }
    size_t const aligned = tinoc_add_usize((*f).offset, mask) & (~mask);
    if ((size > (*f).buf.len) || (aligned > tinoc_sub_usize((*f).buf.len, size)))
    {
        return NULL;
    }
    (*f).last_offset = aligned;
    (*f).offset = tinoc_add_usize(aligned, size);
    return (void *)(&(*tinoc_at_u_tnc_slice_4((*f).buf, (uint64_t)(aligned))));
}

TNC_UNUSED static void * tnc_m4__fba_realloc_impl(void * const ctx, void * const ptr, size_t const old_size, size_t const new_size, size_t const align)
{
    (void)ctx;
    (void)ptr;
    (void)old_size;
    (void)new_size;
    (void)align;
    tnc_m4__FixedBufferAllocator * const f = (tnc_m4__FixedBufferAllocator *)(ctx);
    if (ptr == NULL)
    {
        return tnc_m4__fba_alloc_impl(ctx, new_size, align);
    }
    if (new_size <= old_size)
    {
        return ptr;
    }
    void * const last_ptr = (void *)(&(*tinoc_at_u_tnc_slice_4((*f).buf, (uint64_t)((*f).last_offset))));
    if ((ptr == last_ptr) && (tinoc_add_usize((*f).last_offset, old_size) == (*f).offset))
    {
        if ((new_size <= (*f).buf.len) && ((*f).last_offset <= tinoc_sub_usize((*f).buf.len, new_size)))
        {
            (*f).offset = tinoc_add_usize((*f).last_offset, new_size);
            return ptr;
        }
        return NULL;
    }
    void * const dst = tnc_m4__fba_alloc_impl(ctx, new_size, align);
    if (dst == NULL)
    {
        return NULL;
    }
    tnc_m4__copy(dst, (void const *)(ptr), old_size);
    return dst;
}

TNC_UNUSED static void tnc_m4__fba_free_impl(void * const ctx, void * const ptr, size_t const old_size, size_t const align)
{
    (void)ctx;
    (void)ptr;
    (void)old_size;
    (void)align;
}

TNC_UNUSED static tnc_m4__Allocator tnc_a4__FixedBufferAllocator__allocator(tnc_m4__FixedBufferAllocator * const f)
{
    (void)f;
    return (tnc_m4__Allocator){ .ctx = (void *)(f), .alloc_fn = tnc_m4__fba_alloc_impl, .realloc_fn = tnc_m4__fba_realloc_impl, .free_fn = tnc_m4__fba_free_impl };
}

TNC_UNUSED static uint8_t tnc_m9__to_lower_ascii(uint8_t const b)
{
    (void)b;
    if ((b >= 'A') && (b <= 'Z'))
    {
        return tinoc_add_u8(b, 32U);
    }
    return b;
}

TNC_UNUSED static bool tnc_m8__eq(str_t const a, str_t const b)
{
    (void)a;
    (void)b;
    if (a.len != b.len)
    {
        return false;
    }
    size_t i = 0ULL;
    while (i < a.len)
    {
        if (a.ptr[i] != b.ptr[i])
        {
            return false;
        }
        i = tinoc_add_usize(i, 1ULL);
    }
    return true;
}

TNC_UNUSED static int32_t tnc_m8__cmp(str_t const a, str_t const b)
{
    (void)a;
    (void)b;
    size_t n = a.len;
    if (b.len < n)
    {
        n = b.len;
    }
    size_t i = 0ULL;
    while (i < n)
    {
        if (a.ptr[i] < b.ptr[i])
        {
            return tinoc_neg_i32(1);
        }
        if (a.ptr[i] > b.ptr[i])
        {
            return 1;
        }
        i = tinoc_add_usize(i, 1ULL);
    }
    if (a.len < b.len)
    {
        return tinoc_neg_i32(1);
    }
    if (a.len > b.len)
    {
        return 1;
    }
    return 0;
}

TNC_UNUSED static bool tnc_m8__eq_ignore_ascii_case(str_t const a, str_t const b)
{
    (void)a;
    (void)b;
    if (a.len != b.len)
    {
        return false;
    }
    size_t i = 0ULL;
    while (i < a.len)
    {
        if (tnc_m9__to_lower_ascii(a.ptr[i]) != tnc_m9__to_lower_ascii(b.ptr[i]))
        {
            return false;
        }
        i = tinoc_add_usize(i, 1ULL);
    }
    return true;
}

TNC_UNUSED static str_t tnc_m8__slice_range(str_t const s, size_t const start, size_t const end)
{
    (void)s;
    (void)start;
    (void)end;
    size_t lo = start;
    size_t hi = end;
    if (lo > s.len)
    {
        lo = s.len;
    }
    if (hi > s.len)
    {
        hi = s.len;
    }
    if (hi < lo)
    {
        hi = lo;
    }
    return tinoc_str_slice(s, (size_t)(lo), (size_t)(hi));
}

TNC_UNUSED static bool tnc_m8__starts_with(str_t const s, str_t const prefix)
{
    (void)s;
    (void)prefix;
    if (prefix.len > s.len)
    {
        return false;
    }
    return tnc_m8__eq(tinoc_str_slice(s, tinoc_bound_s((int64_t)(0)), (size_t)(prefix.len)), prefix);
}

TNC_UNUSED static str_t tnc_m8__clone(tnc_m4__Arena * const a, str_t const s)
{
    (void)a;
    (void)s;
    void * const raw = tnc_a4__Arena__alloc_uninit(a, tinoc_add_usize(s.len, 1ULL), 1ULL);
    uint8_t * const buf = (uint8_t *)(raw);
    size_t i = 0ULL;
    while (i < s.len)
    {
        buf[i] = s.ptr[i];
        i = tinoc_add_usize(i, 1ULL);
    }
    buf[s.len] = 0U;
    return ((union { tnc_slice_5 s; str_t d; }){ .s = tinoc_mk_tnc_slice_5(buf, ((size_t)-1), tinoc_bound_s((int64_t)(0)), (size_t)(s.len)) }).d;
}

TNC_UNUSED static str_t tnc_m8__from_cstr(uint8_t const * const p)
{
    (void)p;
    if (p == NULL)
    {
        return (str_t){ .ptr = (const uint8_t *)"", .len = 0 };
    }
    size_t len = 0ULL;
    while (p[len] != 0U)
    {
        len = tinoc_add_usize(len, 1ULL);
    }
    return ((union { tnc_slice_5 s; str_t d; }){ .s = tinoc_mk_tnc_slice_5(p, ((size_t)-1), tinoc_bound_s((int64_t)(0)), (size_t)(len)) }).d;
}

TNC_UNUSED static tnc_m7__String tnc_a7__String__init_in(tnc_m4__Allocator const alloc)
{
    (void)alloc;
    return (tnc_m7__String){ .data = NULL, .count = 0ULL, .capacity = 0ULL, .alloc = alloc };
}

TNC_UNUSED static tnc_m7__String tnc_a7__String__init(void)
{
    return tnc_a7__String__init_in(tnc_m4__heap_allocator());
}

TNC_UNUSED static tnc_m7__String tnc_a7__String__with_capacity_in(tnc_m4__Allocator const alloc, size_t const cap)
{
    (void)alloc;
    (void)cap;
    if (cap == 0ULL)
    {
        return tnc_a7__String__init_in(alloc);
    }
    void * const raw = tnc_a4__Allocator__alloc(alloc, tinoc_add_usize(cap, 1ULL), 1ULL);
    uint8_t * const buf = (uint8_t *)(raw);
    buf[0] = 0U;
    return (tnc_m7__String){ .data = buf, .count = 0ULL, .capacity = cap, .alloc = alloc };
}

TNC_UNUSED static tnc_m7__String tnc_a7__String__with_capacity(size_t const cap)
{
    (void)cap;
    return tnc_a7__String__with_capacity_in(tnc_m4__heap_allocator(), cap);
}

TNC_UNUSED static tnc_m7__String tnc_a7__String__from_str_in(tnc_m4__Allocator const alloc, str_t const s)
{
    (void)alloc;
    (void)s;
    tnc_m7__String out = tnc_a7__String__with_capacity_in(alloc, s.len);
    tnc_a7__String__push_str(&out, s);
    return out;
}

TNC_UNUSED static tnc_m7__String tnc_a7__String__from_str(str_t const s)
{
    (void)s;
    return tnc_a7__String__from_str_in(tnc_m4__heap_allocator(), s);
}

TNC_UNUSED static void tnc_a7__String__deinit(tnc_m7__String * const s)
{
    (void)s;
    if ((*s).data != NULL)
    {
        tnc_a4__Allocator__free((*s).alloc, (void *)((*s).data), tinoc_add_usize((*s).capacity, 1ULL), 1ULL);
    }
    (*s).data = NULL;
    (*s).count = 0ULL;
    (*s).capacity = 0ULL;
}

TNC_UNUSED static void tnc_a7__String__reserve(tnc_m7__String * const s, size_t const extra)
{
    (void)s;
    (void)extra;
    size_t const needed = tinoc_add_usize((*s).count, extra);
    if (needed <= (*s).capacity)
    {
        return;
    }
    size_t new_cap = tinoc_mul_usize((*s).capacity, 2ULL);
    if (new_cap < 16ULL)
    {
        new_cap = 16ULL;
    }
    if (new_cap < needed)
    {
        new_cap = needed;
    }
    size_t old_bytes = 0ULL;
    if ((*s).data != NULL)
    {
        old_bytes = tinoc_add_usize((*s).capacity, 1ULL);
    }
    void * const raw = tnc_a4__Allocator__realloc((*s).alloc, (void *)((*s).data), old_bytes, tinoc_add_usize(new_cap, 1ULL), 1ULL);
    (*s).data = (uint8_t *)(raw);
    (*s).data[(*s).count] = 0U;
    (*s).capacity = new_cap;
}

TNC_UNUSED static str_t tnc_a7__String__as_str(tnc_m7__String const * const s)
{
    (void)s;
    if ((*s).count == 0ULL)
    {
        return (str_t){ .ptr = (const uint8_t *)"", .len = 0 };
    }
    return ((union { tnc_slice_5 s; str_t d; }){ .s = tinoc_mk_tnc_slice_5((*s).data, ((size_t)-1), tinoc_bound_s((int64_t)(0)), (size_t)((*s).count)) }).d;
}

TNC_UNUSED static uint8_t const * tnc_a7__String__as_cstr(tnc_m7__String const * const s)
{
    (void)s;
    if ((*s).data == NULL)
    {
        return (str_t){ .ptr = (const uint8_t *)"", .len = 0 }.ptr;
    }
    return (uint8_t const *)((*s).data);
}

TNC_UNUSED static void tnc_a7__String__push_byte(tnc_m7__String * const s, uint8_t const b)
{
    (void)s;
    (void)b;
    tnc_a7__String__reserve(s, 1ULL);
    (*s).data[(*s).count] = b;
    (*s).count = tinoc_add_usize((*s).count, 1ULL);
    (*s).data[(*s).count] = 0U;
}

TNC_UNUSED static void tnc_a7__String__push_str(tnc_m7__String * const s, str_t const text)
{
    (void)s;
    (void)text;
    if (text.len == 0ULL)
    {
        return;
    }
    tnc_a7__String__reserve(s, text.len);
    size_t i = 0ULL;
    while (i < text.len)
    {
        (*s).data[tinoc_add_usize((*s).count, i)] = text.ptr[i];
        i = tinoc_add_usize(i, 1ULL);
    }
    (*s).count = tinoc_add_usize((*s).count, text.len);
    (*s).data[(*s).count] = 0U;
}

TNC_UNUSED static void tnc_a7__String__push_u64(tnc_m7__String * const s, uint64_t const n)
{
    (void)s;
    (void)n;
    if (n == 0ULL)
    {
        tnc_a7__String__push_byte(s, 48U);
        return;
    }
    tnc_arr_60 tmp = (tnc_arr_60){ .data = { 0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U } };
    size_t len = 0ULL;
    uint64_t v = n;
    while (v > 0ULL)
    {
        tmp.data[tinoc_idx_u((uint64_t)(len), 24ULL)] = (uint8_t)(tinoc_add_u64(48ULL, tinoc_mod_u64(v, 10ULL)));
        len = tinoc_add_usize(len, 1ULL);
        v = tinoc_div_u64(v, 10ULL);
    }
    tnc_a7__String__reserve(s, len);
    while (len > 0ULL)
    {
        len = tinoc_sub_usize(len, 1ULL);
        tnc_a7__String__push_byte(s, tmp.data[tinoc_idx_u((uint64_t)(len), 24ULL)]);
    }
}

TNC_UNUSED static uint64_t tnc_m11__fnv1a_str(str_t const s)
{
    (void)s;
    uint64_t h = tnc_m11__FNV_OFFSET_BASIS;
    {
        const size_t _tnc_lo_1 = 0ULL;
        const size_t _tnc_hi_1 = s.len;
        for (size_t _tnc_it_1 = _tnc_lo_1; _tnc_it_1 < _tnc_hi_1; _tnc_it_1++)
        {
            const size_t i = _tnc_it_1;
            h ^= (uint64_t)(s.ptr[i]);
            tinoc_mul_assign_u64(&(h), tnc_m11__FNV_PRIME);
        }
    }
    return h;
}

TNC_UNUSED static size_t tnc_m10__next_pow2_min(size_t const n)
{
    (void)n;
    size_t cap = 16ULL;
    while (cap < n)
    {
        cap = tinoc_mul_usize(cap, 2ULL);
    }
    return cap;
}

TNC_UNUSED static size_t tnc_m23__write_until_placeholder(tnc_m7__String * const out, str_t const tmpl, size_t const start, bool * const found)
{
    (void)out;
    (void)tmpl;
    (void)start;
    (void)found;
    size_t i = start;
    while (i < tmpl.len)
    {
        uint8_t const b = tmpl.ptr[i];
        if (b == 123U)
        {
            if ((tinoc_add_usize(i, 1ULL) < tmpl.len) && (tmpl.ptr[tinoc_add_usize(i, 1ULL)] == 123U))
            {
                tnc_a7__String__push_byte(out, 123U);
                i = tinoc_add_usize(i, 2ULL);
                continue;
            }
            if ((tinoc_add_usize(i, 1ULL) < tmpl.len) && (tmpl.ptr[tinoc_add_usize(i, 1ULL)] == 125U))
            {
                *found = true;
                return tinoc_add_usize(i, 2ULL);
            }
        }
        else if (b == 125U)
        {
            if ((tinoc_add_usize(i, 1ULL) < tmpl.len) && (tmpl.ptr[tinoc_add_usize(i, 1ULL)] == 125U))
            {
                tnc_a7__String__push_byte(out, 125U);
                i = tinoc_add_usize(i, 2ULL);
                continue;
            }
        }
        tnc_a7__String__push_byte(out, b);
        i = tinoc_add_usize(i, 1ULL);
    }
    *found = false;
    return tmpl.len;
}

TNC_UNUSED static void tnc_m23__write_template_tail(tnc_m7__String * const out, str_t const tmpl, size_t const start)
{
    (void)out;
    (void)tmpl;
    (void)start;
    size_t i = start;
    while (i < tmpl.len)
    {
        uint8_t const b = tmpl.ptr[i];
        if ((((b == 123U) || (b == 125U)) && (tinoc_add_usize(i, 1ULL) < tmpl.len)) && (tmpl.ptr[tinoc_add_usize(i, 1ULL)] == b))
        {
            tnc_a7__String__push_byte(out, b);
            i = tinoc_add_usize(i, 2ULL);
            continue;
        }
        tnc_a7__String__push_byte(out, b);
        i = tinoc_add_usize(i, 1ULL);
    }
}

TNC_UNUSED static tnc_res_19 tnc_m24__write_all(int32_t const fd, tnc_slice_5 const data)
{
    (void)fd;
    (void)data;
    if (fd < 0)
    {
        return tnc_m24__IoErr_InvalidFd;
    }
    size_t offset = 0ULL;
    while (offset < data.len)
    {
        ptrdiff_t const n = write(fd, (void const *)(&(*tinoc_at_u_tnc_slice_5(data, (uint64_t)(offset)))), tinoc_sub_usize(data.len, offset));
        if (n <= 0LL)
        {
            return tnc_m24__IoErr_WriteFailed;
        }
        offset = tinoc_add_usize(offset, (size_t)(n));
    }
    return (tnc_res_19)0;
}

TNC_UNUSED static tnc_res_19 tnc_m24__write_str(int32_t const fd, str_t const s)
{
    (void)fd;
    (void)s;
    if (s.len == 0ULL)
    {
        if (fd < 0)
        {
            return tnc_m24__IoErr_InvalidFd;
        }
        return (tnc_res_19)0;
    }
    return tnc_m24__write_all(fd, tinoc_mk_tnc_slice_5(s.ptr, ((size_t)-1), tinoc_bound_s((int64_t)(0)), (size_t)(s.len)));
}

TNC_UNUSED static tnc_res_24 tnc_m25__open_with_mode(str_t const path, str_t const mode)
{
    (void)path;
    (void)mode;
    tnc_m7__String p = tnc_a7__String__from_str(path);
    tnc_m7__String m = tnc_a7__String__from_str(mode);
    void * const fp = fopen(tnc_a7__String__as_cstr(&p), tnc_a7__String__as_cstr(&m));
    if (fp == NULL)
    {
        tnc_res_24 _tnc_ret_1 = (tnc_res_24){ .is_err = true, .err = tnc_m25__FsErr_OpenFailed };
        tnc_a7__String__deinit(&m);
        tnc_a7__String__deinit(&p);
        return _tnc_ret_1;
    }
    tnc_res_24 _tnc_ret_2 = (tnc_res_24){ .is_err = false, .ok = (tnc_m25__File){ .handle = fp } };
    tnc_a7__String__deinit(&m);
    tnc_a7__String__deinit(&p);
    return _tnc_ret_2;
}

TNC_UNUSED static tnc_res_24 tnc_a25__File__open_read(str_t const path)
{
    (void)path;
    return tnc_m25__open_with_mode(path, (str_t){ .ptr = (const uint8_t *)"rb", .len = 2 });
}

TNC_UNUSED static void tnc_a25__File__close(tnc_m25__File * const f)
{
    (void)f;
    if ((*f).handle != NULL)
    {
        fclose((*f).handle);
        (*f).handle = NULL;
    }
}

TNC_UNUSED static tnc_res_26 tnc_a25__File__read(tnc_m25__File * const f, tnc_slice_4 const buf)
{
    (void)f;
    (void)buf;
    if ((*f).handle == NULL)
    {
        return (tnc_res_26){ .is_err = true, .err = tnc_m25__FsErr_Closed };
    }
    if (buf.len == 0ULL)
    {
        return (tnc_res_26){ .is_err = false, .ok = 0ULL };
    }
    size_t const n = fread((void *)(&(*tinoc_at_s_tnc_slice_4(buf, (int64_t)(0)))), 1ULL, buf.len, (*f).handle);
    return (tnc_res_26){ .is_err = false, .ok = n };
}

TNC_UNUSED static tnc_res_27 tnc_m25__read_to_string(str_t const path)
{
    (void)path;
    tnc_res_24 _tnc_try_1 = tnc_a25__File__open_read(path);
    if (_tnc_try_1.is_err)
    {
        return (tnc_res_27){ .is_err = true, .err = _tnc_try_1.err };
    }
    tnc_m25__File f = _tnc_try_1.ok;
    tnc_m7__String out = tnc_a7__String__init();
    tnc_arr_81 chunk = tinoc_fill_tnc_arr_81(0U);
    tnc_slice_4 const slice = tinoc_mk_tnc_slice_4(chunk.data, 4096ULL, tinoc_bound_s((int64_t)(0)), tinoc_bound_s((int64_t)(4096)));
    while (true)
    {
        tnc_res_26 _tnc_try_2 = tnc_a25__File__read(&f, slice);
        if (_tnc_try_2.is_err)
        {
            tnc_a7__String__deinit(&out);
            tnc_a25__File__close(&f);
            return (tnc_res_27){ .is_err = true, .err = _tnc_try_2.err };
        }
        size_t const n = _tnc_try_2.ok;
        if (n == 0ULL)
        {
            break;
        }
        tnc_a7__String__push_str(&out, ((union { tnc_slice_5 s; str_t d; }){ .s = tinoc_mk_tnc_slice_5(chunk.data, 4096ULL, tinoc_bound_s((int64_t)(0)), (size_t)(n)) }).d);
    }
    tnc_res_27 _tnc_ret_3 = (tnc_res_27){ .is_err = false, .ok = out };
    tnc_a25__File__close(&f);
    return _tnc_ret_3;
}

TNC_UNUSED static tnc_res_28 tnc_m25__read_file(tnc_m4__Arena * const a, str_t const path)
{
    (void)a;
    (void)path;
    tnc_res_27 _tnc_try_1 = tnc_m25__read_to_string(path);
    if (_tnc_try_1.is_err)
    {
        return (tnc_res_28){ .is_err = true, .err = _tnc_try_1.err };
    }
    tnc_m7__String s = _tnc_try_1.ok;
    tnc_res_28 _tnc_ret_2 = (tnc_res_28){ .is_err = false, .ok = tnc_m8__clone(a, tnc_a7__String__as_str(&s)) };
    tnc_a7__String__deinit(&s);
    return _tnc_ret_2;
}

TNC_UNUSED static tnc_m6__Vec__str tnc_m26__args(int32_t const argc, uint8_t const * const * const argv)
{
    (void)argc;
    (void)argv;
    tnc_m6__Vec__str out = tnc_a6__Vec__init__str();
    if ((argc <= 0) || (argv == NULL))
    {
        return out;
    }
    size_t const count = (size_t)(argc);
    tnc_a6__Vec__reserve__str(&out, count);
    size_t i = 0ULL;
    while (i < count)
    {
        tnc_a6__Vec__push__str(&out, tnc_m8__from_cstr(argv[i]));
        i = tinoc_add_usize(i, 1ULL);
    }
    return out;
}

TNC_UNUSED static tnc_res_33 tnc_m27__parse_usize_arg(str_t const s)
{
    (void)s;
    if (s.len == 0ULL)
    {
        return (tnc_res_33){ .is_err = true, .err = tnc_m27__CliErr_InvalidNumber };
    }
    size_t val = 0ULL;
    size_t i = 0ULL;
    while (i < s.len)
    {
        uint8_t const ch = s.ptr[i];
        if ((ch < 48U) || (ch > 57U))
        {
            return (tnc_res_33){ .is_err = true, .err = tnc_m27__CliErr_InvalidNumber };
        }
        val = tinoc_add_usize(tinoc_mul_usize(val, 10ULL), (size_t)(tinoc_sub_u8(ch, 48U)));
        i = tinoc_add_usize(i, 1ULL);
    }
    return (tnc_res_33){ .is_err = false, .ok = val };
}

TNC_UNUSED static tnc_res_34 tnc_m27__parse_args(tnc_m6__Vec__str const * const args)
{
    (void)args;
    tnc_m27__CliConfig cfg = (tnc_m27__CliConfig){ .path = (str_t){ .ptr = (const uint8_t *)"", .len = 0 }, .match_query = (str_t){ .ptr = (const uint8_t *)"", .len = 0 }, .has_match = false, .top_n = 0ULL, .show_help = false };
    size_t i = 1ULL;
    size_t const n = tnc_a6__Vec__len__str(args);
    while (i < n)
    {
        str_t const arg = tnc_a6__Vec__at__str(args, i);
        if (tnc_m8__eq(arg, (str_t){ .ptr = (const uint8_t *)"-h", .len = 2 }) || tnc_m8__eq(arg, (str_t){ .ptr = (const uint8_t *)"--help", .len = 6 }))
        {
            cfg.show_help = true;
            return (tnc_res_34){ .is_err = false, .ok = cfg };
        }
        else if (tnc_m8__eq(arg, (str_t){ .ptr = (const uint8_t *)"--match", .len = 7 }) || tnc_m8__eq(arg, (str_t){ .ptr = (const uint8_t *)"-m", .len = 2 }))
        {
            if (tinoc_add_usize(i, 1ULL) >= n)
            {
                return (tnc_res_34){ .is_err = true, .err = tnc_m27__CliErr_MissingValue };
            }
            i = tinoc_add_usize(i, 1ULL);
            cfg.match_query = tnc_a6__Vec__at__str(args, i);
            cfg.has_match = true;
        }
        else if (tnc_m8__eq(arg, (str_t){ .ptr = (const uint8_t *)"--top", .len = 5 }) || tnc_m8__eq(arg, (str_t){ .ptr = (const uint8_t *)"-t", .len = 2 }))
        {
            if (tinoc_add_usize(i, 1ULL) >= n)
            {
                return (tnc_res_34){ .is_err = true, .err = tnc_m27__CliErr_MissingValue };
            }
            i = tinoc_add_usize(i, 1ULL);
            tnc_res_33 _tnc_try_1 = tnc_m27__parse_usize_arg(tnc_a6__Vec__at__str(args, i));
            if (_tnc_try_1.is_err)
            {
                return (tnc_res_34){ .is_err = true, .err = _tnc_try_1.err };
            }
            cfg.top_n = _tnc_try_1.ok;
        }
        else if (tnc_m8__starts_with(arg, (str_t){ .ptr = (const uint8_t *)"-", .len = 1 }))
        {
            return (tnc_res_34){ .is_err = true, .err = tnc_m27__CliErr_UnknownFlag };
        }
        else
        {
            cfg.path = arg;
        }
        i = tinoc_add_usize(i, 1ULL);
    }
    if (cfg.path.len == 0ULL)
    {
        return (tnc_res_34){ .is_err = true, .err = tnc_m27__CliErr_MissingFile };
    }
    return (tnc_res_34){ .is_err = false, .ok = cfg };
}

TNC_UNUSED static bool tnc_m28__contains_ignore_case(str_t const haystack, str_t const needle)
{
    (void)haystack;
    (void)needle;
    if (needle.len == 0ULL)
    {
        return true;
    }
    if (needle.len > haystack.len)
    {
        return false;
    }
    size_t i = 0ULL;
    size_t const max_start = tinoc_sub_usize(haystack.len, needle.len);
    while (i <= max_start)
    {
        str_t const window = tnc_m8__slice_range(haystack, i, tinoc_add_usize(i, needle.len));
        if (tnc_m8__eq_ignore_ascii_case(window, needle))
        {
            return true;
        }
        i = tinoc_add_usize(i, 1ULL);
    }
    return false;
}

TNC_UNUSED static tnc_m6__Vec__tnc_m28__MatchLine tnc_m28__find_matches(tnc_m4__Allocator const alloc, str_t const text, str_t const query)
{
    (void)alloc;
    (void)text;
    (void)query;
    tnc_m6__Vec__tnc_m28__MatchLine matches = tnc_a6__Vec__init_in__tnc_m28__MatchLine(alloc);
    if (text.len == 0ULL)
    {
        return matches;
    }
    size_t line_no = 1ULL;
    size_t line_start = 0ULL;
    size_t i = 0ULL;
    while (i <= text.len)
    {
        bool const at_end = i == text.len;
        bool const is_nl = (!at_end) && (text.ptr[i] == 10U);
        if (at_end || is_nl)
        {
            if (!(at_end && (line_start == text.len)))
            {
                size_t line_end = i;
                if ((line_end > line_start) && (text.ptr[tinoc_sub_usize(line_end, 1ULL)] == 13U))
                {
                    line_end = tinoc_sub_usize(line_end, 1ULL);
                }
                str_t const line = tnc_m8__slice_range(text, line_start, line_end);
                if (tnc_m28__contains_ignore_case(line, query))
                {
                    tnc_a6__Vec__push__tnc_m28__MatchLine(&matches, (tnc_m28__MatchLine){ .line_no = line_no, .text = line });
                }
                line_no = tinoc_add_usize(line_no, 1ULL);
            }
            line_start = tinoc_add_usize(i, 1ULL);
        }
        i = tinoc_add_usize(i, 1ULL);
    }
    return matches;
}

TNC_UNUSED static tnc_m7__String tnc_m28__format_match_line(tnc_m4__Allocator const alloc, tnc_m28__MatchLine const m)
{
    (void)alloc;
    (void)m;
    tnc_m7__String s = tnc_a7__String__init_in(alloc);
    tnc_a7__String__push_str(&s, (str_t){ .ptr = (const uint8_t *)"  ", .len = 2 });
    tnc_a7__String__push_u64(&s, (uint64_t)(m.line_no));
    tnc_a7__String__push_str(&s, (str_t){ .ptr = (const uint8_t *)" | ", .len = 3 });
    tnc_a7__String__push_str(&s, m.text);
    return s;
}

TNC_UNUSED static bool tnc_m29__is_space(uint8_t const b)
{
    (void)b;
    return (((b == 32U) || (b == 9U)) || (b == 10U)) || (b == 13U);
}

TNC_UNUSED static bool tnc_m29__is_word_byte(uint8_t const b)
{
    (void)b;
    bool const is_lower = (b >= 97U) && (b <= 122U);
    bool const is_upper = (b >= 65U) && (b <= 90U);
    bool const is_digit = (b >= 48U) && (b <= 57U);
    return ((is_lower || is_upper) || is_digit) || (b == 95U);
}

TNC_UNUSED static uint8_t tnc_m29__to_lower_ascii(uint8_t const b)
{
    (void)b;
    if ((b >= 65U) && (b <= 90U))
    {
        return tinoc_add_u8(b, 32U);
    }
    return b;
}

TNC_UNUSED static tnc_m29__FileStats tnc_m29__analyze(str_t const text)
{
    (void)text;
    tnc_m29__FileStats stats = (tnc_m29__FileStats){ .lines = 0ULL, .words = 0ULL, .bytes = text.len, .non_empty_lines = 0ULL };
    if (text.len == 0ULL)
    {
        return stats;
    }
    bool in_word = false;
    bool line_has_text = false;
    size_t i = 0ULL;
    while (i < text.len)
    {
        uint8_t const ch = text.ptr[i];
        if (ch == 10U)
        {
            stats.lines = tinoc_add_usize(stats.lines, 1ULL);
            if (line_has_text)
            {
                stats.non_empty_lines = tinoc_add_usize(stats.non_empty_lines, 1ULL);
            }
            line_has_text = false;
            in_word = false;
        }
        else if (tnc_m29__is_space(ch))
        {
            in_word = false;
        }
        else
        {
            line_has_text = true;
            if (!in_word)
            {
                stats.words = tinoc_add_usize(stats.words, 1ULL);
                in_word = true;
            }
        }
        i = tinoc_add_usize(i, 1ULL);
    }
    if (text.ptr[tinoc_sub_usize(text.len, 1ULL)] != 10U)
    {
        stats.lines = tinoc_add_usize(stats.lines, 1ULL);
        if (line_has_text)
        {
            stats.non_empty_lines = tinoc_add_usize(stats.non_empty_lines, 1ULL);
        }
    }
    return stats;
}

TNC_UNUSED static tnc_m6__Vec__tnc_m29__WordCount tnc_m29__top_words(tnc_m4__Arena * const arena, tnc_m4__Allocator const out_alloc, str_t const text, size_t const limit)
{
    (void)arena;
    (void)out_alloc;
    (void)text;
    (void)limit;
    tnc_m6__Vec__tnc_m29__WordCount out = tnc_a6__Vec__init_in__tnc_m29__WordCount(out_alloc);
    if ((limit == 0ULL) || (text.len == 0ULL))
    {
        return out;
    }
    tnc_m10__HashMap__str__usize counts = tnc_a10__HashMap__init__str__usize();
    tnc_m4__Allocator const arena_alloc = tnc_a4__Arena__allocator(arena);
    size_t i = 0ULL;
    while (i < text.len)
    {
        while ((i < text.len) && (!tnc_m29__is_word_byte(text.ptr[i])))
        {
            i = tinoc_add_usize(i, 1ULL);
        }
        size_t const start = i;
        while ((i < text.len) && tnc_m29__is_word_byte(text.ptr[i]))
        {
            i = tinoc_add_usize(i, 1ULL);
        }
        size_t const word_len = tinoc_sub_usize(i, start);
        if (word_len > 0ULL)
        {
            tnc_m7__String lower = tnc_a7__String__with_capacity_in(arena_alloc, word_len);
            size_t j = start;
            while (j < i)
            {
                tnc_a7__String__push_byte(&lower, tnc_m29__to_lower_ascii(text.ptr[j]));
                j = tinoc_add_usize(j, 1ULL);
            }
            str_t const key = tnc_a7__String__as_str(&lower);
            size_t const cur = tnc_a10__HashMap__get_or__str__usize(&counts, key, 0ULL);
            tnc_a10__HashMap__put__str__usize(&counts, key, tinoc_add_usize(cur, 1ULL));
        }
    }
    tnc_m10__HashMapIter__str__usize it = tnc_a10__HashMap__iter__str__usize(&counts);
    while (true)
    {
        tnc_m3__Option__tnc_m10__MapEntry__str__usize const next_entry = tnc_a10__HashMapIter__next__str__usize(&it);
        if (tnc_a3__Option__is_none__tnc_m10__MapEntry__str__usize(next_entry))
        {
            break;
        }
        tnc_m10__MapEntry__str__usize const e = tnc_a3__Option__unwrap__tnc_m10__MapEntry__str__usize(next_entry);
        tnc_a6__Vec__push__tnc_m29__WordCount(&out, (tnc_m29__WordCount){ .word = e.key, .count = e.val });
    }
    size_t k = 1ULL;
    while (k < tnc_a6__Vec__len__tnc_m29__WordCount(&out))
    {
        tnc_m29__WordCount const key_item = tnc_a6__Vec__at__tnc_m29__WordCount(&out, k);
        size_t pos = k;
        while (pos > 0ULL)
        {
            tnc_m29__WordCount const prev = tnc_a6__Vec__at__tnc_m29__WordCount(&out, tinoc_sub_usize(pos, 1ULL));
            bool const should_swap = (prev.count < key_item.count) || ((prev.count == key_item.count) && (tnc_m8__cmp(prev.word, key_item.word) > 0));
            if (!should_swap)
            {
                break;
            }
            tnc_a6__Vec__set__tnc_m29__WordCount(&out, pos, prev);
            pos = tinoc_sub_usize(pos, 1ULL);
        }
        tnc_a6__Vec__set__tnc_m29__WordCount(&out, pos, key_item);
        k = tinoc_add_usize(k, 1ULL);
    }
    if (tnc_a6__Vec__len__tnc_m29__WordCount(&out) > limit)
    {
        tnc_a6__Vec__truncate__tnc_m29__WordCount(&out, limit);
    }
    tnc_m6__Vec__tnc_m29__WordCount _tnc_ret_1 = out;
    tnc_a10__HashMap__deinit__str__usize(&counts);
    return _tnc_ret_1;
}

TNC_UNUSED static void tnc_m1__print_usage(void)
{
    tnc_m24__println__P1_str((str_t){ .ptr = (const uint8_t *)"tstat — fast text stats & filter tool (Tinoc)", .len = 47 });
    tnc_m24__println__P1_str((str_t){ .ptr = (const uint8_t *)"usage: tstat <file> [--match <query>] [--top <n>]", .len = 49 });
}

int main(int _tnc_argc, char **_tnc_argv)
{
    int32_t const argc = (int32_t)_tnc_argc;
    const char * const * const argv = (const char * const *)_tnc_argv;
    tnc_m6__Vec__str args = tnc_m26__args(argc, (uint8_t const * const *)(argv));
    tnc_res_34 _tnc_res_1 = tnc_m27__parse_args(&args);
    tnc_m27__CliConfig _tnc_cat_1;
    if (_tnc_res_1.is_err)
    {
        tnc_m1__print_usage();
        int32_t _tnc_ret_2 = 1;
        tnc_a6__Vec__deinit__str(&args);
        return _tnc_ret_2;
    }
    else
    {
        _tnc_cat_1 = _tnc_res_1.ok;
    }
    tnc_m27__CliConfig const cfg = _tnc_cat_1;
    if (cfg.show_help)
    {
        tnc_m1__print_usage();
        int32_t _tnc_ret_3 = 0;
        tnc_a6__Vec__deinit__str(&args);
        return _tnc_ret_3;
    }
    tnc_m4__Arena arena = tnc_a4__Arena__create(tnc_m4__kb(512ULL));
    tnc_res_28 _tnc_res_4 = tnc_m25__read_file(&arena, cfg.path);
    str_t _tnc_cat_4;
    if (_tnc_res_4.is_err)
    {
        tnc_m24__printlnf__P1_str((str_t){ .ptr = (const uint8_t *)"error: could not read '{}'", .len = 26 }, cfg.path);
        int32_t _tnc_ret_5 = 1;
        tnc_a4__Arena__destroy(&arena);
        tnc_a6__Vec__deinit__str(&args);
        return _tnc_ret_5;
    }
    else
    {
        _tnc_cat_4 = _tnc_res_4.ok;
    }
    str_t const content = _tnc_cat_4;
    tnc_m29__FileStats const s = tnc_m29__analyze(content);
    tnc_m24__printlnf__P1_str((str_t){ .ptr = (const uint8_t *)"file:  {}", .len = 9 }, cfg.path);
    tnc_m24__printlnf__P4_usize_usize_usize_usize((str_t){ .ptr = (const uint8_t *)"stats: {} lines ({} non-empty) · {} words · {} bytes", .len = 54 }, s.lines, s.non_empty_lines, s.words, s.bytes);
    if (cfg.has_match)
    {
        tnc_m6__Vec__tnc_m28__MatchLine const matches = tnc_m28__find_matches(tnc_a4__Arena__allocator(&arena), content, cfg.match_query);
        tnc_m24__printlnf__P2_str_usize((str_t){ .ptr = (const uint8_t *)"\nmatches for '{}' ({}):", .len = 23 }, cfg.match_query, tnc_a6__Vec__len__tnc_m28__MatchLine(&matches));
        size_t i = 0ULL;
        while (i < tnc_a6__Vec__len__tnc_m28__MatchLine(&matches))
        {
            tnc_arr_56 line_buf = (tnc_arr_56){0};
            tnc_m4__FixedBufferAllocator fba = tnc_a4__FixedBufferAllocator__init(tinoc_mk_tnc_slice_4(line_buf.data, 512ULL, tinoc_bound_s((int64_t)(0)), tinoc_bound_s((int64_t)(512))));
            tnc_m7__String const line_out = tnc_m28__format_match_line(tnc_a4__FixedBufferAllocator__allocator(&fba), tnc_a6__Vec__at__tnc_m28__MatchLine(&matches, i));
            tnc_m24__println__P1_str(tnc_a7__String__as_str(&line_out));
            i = tinoc_add_usize(i, 1ULL);
        }
    }
    if (cfg.top_n > 0ULL)
    {
        tnc_m6__Vec__tnc_m29__WordCount const top = tnc_m29__top_words(&arena, tnc_a4__Arena__allocator(&arena), content, cfg.top_n);
        tnc_m24__printlnf__P1_usize((str_t){ .ptr = (const uint8_t *)"\ntop {} words:", .len = 14 }, tnc_a6__Vec__len__tnc_m29__WordCount(&top));
        size_t i = 0ULL;
        while (i < tnc_a6__Vec__len__tnc_m29__WordCount(&top))
        {
            tnc_m29__WordCount const item = tnc_a6__Vec__at__tnc_m29__WordCount(&top, i);
            tnc_m24__printlnf__P3_usize_str_usize((str_t){ .ptr = (const uint8_t *)"  {}. {} ({})", .len = 13 }, tinoc_add_usize(i, 1ULL), item.word, item.count);
            i = tinoc_add_usize(i, 1ULL);
        }
    }
    int32_t _tnc_ret_6 = 0;
    tnc_a4__Arena__destroy(&arena);
    tnc_a6__Vec__deinit__str(&args);
    return _tnc_ret_6;
}

TNC_UNUSED static tnc_m3__Option__usize tnc_a3__Option__some__usize(size_t const val)
{
    (void)val;
    return (tnc_m3__Option__usize){ .has_val = true, .val = val };
}

TNC_UNUSED static tnc_m3__Option__usize tnc_a3__Option__none__usize(void)
{
    return (tnc_m3__Option__usize){ .has_val = false };
}

TNC_UNUSED static tnc_m6__Vec__str tnc_a6__Vec__init_in__str(tnc_m4__Allocator const alloc)
{
    (void)alloc;
    return (tnc_m6__Vec__str){ .data = NULL, .count = 0ULL, .capacity = 0ULL, .alloc = alloc };
}

TNC_UNUSED static tnc_m6__Vec__str tnc_a6__Vec__init__str(void)
{
    return tnc_a6__Vec__init_in__str(tnc_m4__heap_allocator());
}

TNC_UNUSED static void tnc_a6__Vec__deinit__str(tnc_m6__Vec__str * const v)
{
    (void)v;
    if ((*v).data != NULL)
    {
        tnc_a4__Allocator__free((*v).alloc, (void *)((*v).data), tinoc_mul_usize((*v).capacity, sizeof(str_t)), _Alignof(str_t));
    }
    (*v).data = NULL;
    (*v).count = 0ULL;
    (*v).capacity = 0ULL;
}

TNC_UNUSED static void tnc_a6__Vec__reserve__str(tnc_m6__Vec__str * const v, size_t const extra)
{
    (void)v;
    (void)extra;
    size_t const needed = tinoc_add_usize((*v).count, extra);
    if (needed <= (*v).capacity)
    {
        return;
    }
    size_t new_cap = tinoc_mul_usize((*v).capacity, 2ULL);
    if (new_cap < 8ULL)
    {
        new_cap = 8ULL;
    }
    if (new_cap < needed)
    {
        new_cap = needed;
    }
    size_t const elem_sz = sizeof(str_t);
    size_t const old_bytes = tinoc_mul_usize((*v).capacity, elem_sz);
    size_t const new_bytes = tinoc_mul_usize(new_cap, elem_sz);
    void * const raw = tnc_a4__Allocator__realloc((*v).alloc, (void *)((*v).data), old_bytes, new_bytes, _Alignof(str_t));
    (*v).data = (str_t *)(raw);
    (*v).capacity = new_cap;
}

TNC_UNUSED static void tnc_a6__Vec__push__str(tnc_m6__Vec__str * const v, str_t const val)
{
    (void)v;
    (void)val;
    if ((*v).count == (*v).capacity)
    {
        tnc_a6__Vec__reserve__str(v, 1ULL);
    }
    (*v).data[(*v).count] = val;
    (*v).count = tinoc_add_usize((*v).count, 1ULL);
}

TNC_UNUSED static uint64_t tnc_m11__hash_value__str(str_t const val)
{
    (void)val;
    {
        return tnc_m11__fnv1a_str(val);
    }
}

TNC_UNUSED static bool tnc_m11__key_eq__str(str_t const a, str_t const b)
{
    (void)a;
    (void)b;
    {
        if (a.len != b.len)
        {
            return false;
        }
        {
            const size_t _tnc_lo_1 = 0ULL;
            const size_t _tnc_hi_1 = a.len;
            for (size_t _tnc_it_1 = _tnc_lo_1; _tnc_it_1 < _tnc_hi_1; _tnc_it_1++)
            {
                const size_t i = _tnc_it_1;
                if (a.ptr[i] != b.ptr[i])
                {
                    return false;
                }
            }
        }
        return true;
    }
}

TNC_UNUSED static size_t tnc_a6__Vec__len__str(tnc_m6__Vec__str const * const v)
{
    (void)v;
    return (*v).count;
}

TNC_UNUSED static str_t tnc_a6__Vec__at__str(tnc_m6__Vec__str const * const v, size_t const idx)
{
    (void)v;
    (void)idx;
    tinoc_assert(idx < (*v).count, "line 189: idx < v.&.count");
    return (*v).data[idx];
}

TNC_UNUSED static void tnc_m23__format_into__str(tnc_m7__String * const out, str_t const val)
{
    (void)out;
    (void)val;
    {
        tnc_a7__String__push_str(out, val);
    }
}

TNC_UNUSED static void tnc_m23__format_into__usize(tnc_m7__String * const out, size_t const val)
{
    (void)out;
    (void)val;
    {
        tnc_a7__String__push_u64(out, (uint64_t)(val));
    }
}

TNC_UNUSED static void tnc_m23__formatf_into__P1_str(tnc_m7__String * const out, str_t const tmpl, str_t const __pack_0)
{
    (void)out;
    (void)tmpl;
    (void)__pack_0;
    size_t pos = 0ULL;
    {
        {
            bool found = false;
            pos = tnc_m23__write_until_placeholder(out, tmpl, pos, &found);
            if (found)
            {
                tnc_m23__format_into__str(out, __pack_0);
            }
        }
    }
    if (pos < tmpl.len)
    {
        tnc_m23__write_template_tail(out, tmpl, pos);
    }
}

TNC_UNUSED static tnc_m7__String tnc_m23__format__P1_str(str_t const tmpl, str_t const __pack_0)
{
    (void)tmpl;
    (void)__pack_0;
    tnc_m7__String out = tnc_a7__String__with_capacity(tinoc_add_usize(tmpl.len, tinoc_mul_usize(1ULL, 12ULL)));
    tnc_m23__formatf_into__P1_str(&out, tmpl, __pack_0);
    return out;
}

TNC_UNUSED static void tnc_m24__fprintlnf__P1_str(int32_t const fd, str_t const tmpl, str_t const __pack_0)
{
    (void)fd;
    (void)tmpl;
    (void)__pack_0;
    tnc_m7__String s = tnc_m23__format__P1_str(tmpl, __pack_0);
    tnc_a7__String__push_byte(&s, 10U);
    tnc_res_19 _tnc_res_1 = tnc_m24__write_str(fd, tnc_a7__String__as_str(&s));
    if (_tnc_res_1 != 0)
    {
    }
    tnc_a7__String__deinit(&s);
}

TNC_UNUSED static tnc_m6__Vec__tnc_m28__MatchLine tnc_a6__Vec__init_in__tnc_m28__MatchLine(tnc_m4__Allocator const alloc)
{
    (void)alloc;
    return (tnc_m6__Vec__tnc_m28__MatchLine){ .data = NULL, .count = 0ULL, .capacity = 0ULL, .alloc = alloc };
}

TNC_UNUSED static void tnc_a6__Vec__reserve__tnc_m28__MatchLine(tnc_m6__Vec__tnc_m28__MatchLine * const v, size_t const extra)
{
    (void)v;
    (void)extra;
    size_t const needed = tinoc_add_usize((*v).count, extra);
    if (needed <= (*v).capacity)
    {
        return;
    }
    size_t new_cap = tinoc_mul_usize((*v).capacity, 2ULL);
    if (new_cap < 8ULL)
    {
        new_cap = 8ULL;
    }
    if (new_cap < needed)
    {
        new_cap = needed;
    }
    size_t const elem_sz = sizeof(tnc_m28__MatchLine);
    size_t const old_bytes = tinoc_mul_usize((*v).capacity, elem_sz);
    size_t const new_bytes = tinoc_mul_usize(new_cap, elem_sz);
    void * const raw = tnc_a4__Allocator__realloc((*v).alloc, (void *)((*v).data), old_bytes, new_bytes, _Alignof(tnc_m28__MatchLine));
    (*v).data = (tnc_m28__MatchLine *)(raw);
    (*v).capacity = new_cap;
}

TNC_UNUSED static void tnc_a6__Vec__push__tnc_m28__MatchLine(tnc_m6__Vec__tnc_m28__MatchLine * const v, tnc_m28__MatchLine const val)
{
    (void)v;
    (void)val;
    if ((*v).count == (*v).capacity)
    {
        tnc_a6__Vec__reserve__tnc_m28__MatchLine(v, 1ULL);
    }
    (*v).data[(*v).count] = val;
    (*v).count = tinoc_add_usize((*v).count, 1ULL);
}

TNC_UNUSED static size_t tnc_a6__Vec__len__tnc_m28__MatchLine(tnc_m6__Vec__tnc_m28__MatchLine const * const v)
{
    (void)v;
    return (*v).count;
}

TNC_UNUSED static tnc_m28__MatchLine tnc_a6__Vec__at__tnc_m28__MatchLine(tnc_m6__Vec__tnc_m28__MatchLine const * const v, size_t const idx)
{
    (void)v;
    (void)idx;
    tinoc_assert(idx < (*v).count, "line 189: idx < v.&.count");
    return (*v).data[idx];
}

TNC_UNUSED static tnc_m6__Vec__tnc_m29__WordCount tnc_a6__Vec__init_in__tnc_m29__WordCount(tnc_m4__Allocator const alloc)
{
    (void)alloc;
    return (tnc_m6__Vec__tnc_m29__WordCount){ .data = NULL, .count = 0ULL, .capacity = 0ULL, .alloc = alloc };
}

TNC_UNUSED static tnc_m10__HashMap__str__usize tnc_a10__HashMap__init__str__usize(void)
{
    return (tnc_m10__HashMap__str__usize){ .slots = NULL, .capacity = 0ULL, .count = 0ULL, .tombstones = 0ULL };
}

TNC_UNUSED static void tnc_a10__HashMap__deinit__str__usize(tnc_m10__HashMap__str__usize * const m)
{
    (void)m;
    if ((*m).slots != NULL)
    {
        free((void *)((*m).slots));
    }
    (*m).slots = NULL;
    (*m).capacity = 0ULL;
    (*m).count = 0ULL;
    (*m).tombstones = 0ULL;
}

TNC_UNUSED static tnc_m3__Option__usize tnc_a10__HashMap__get__str__usize(tnc_m10__HashMap__str__usize const * const m, str_t const key)
{
    (void)m;
    (void)key;
    if (((*m).count == 0ULL) || ((*m).capacity == 0ULL))
    {
        return tnc_a3__Option__none__usize();
    }
    size_t const mask = tinoc_sub_usize((*m).capacity, 1ULL);
    size_t idx = ((size_t)(tnc_m11__hash_value__str(key))) & mask;
    size_t probes = 0ULL;
    while (probes < (*m).capacity)
    {
        uint8_t const st = (*m).slots[idx].state;
        if (st == tnc_m10__SLOT_EMPTY)
        {
            return tnc_a3__Option__none__usize();
        }
        if ((st == tnc_m10__SLOT_OCCUPIED) && tnc_m11__key_eq__str((*m).slots[idx].key, key))
        {
            return tnc_a3__Option__some__usize((*m).slots[idx].val);
        }
        idx = tinoc_add_usize(idx, 1ULL) & mask;
        probes = tinoc_add_usize(probes, 1ULL);
    }
    return tnc_a3__Option__none__usize();
}

TNC_UNUSED static size_t tnc_a3__Option__unwrap_or__usize(tnc_m3__Option__usize const o, size_t const fallback)
{
    (void)o;
    (void)fallback;
    if (o.has_val)
    {
        return o.val;
    }
    return fallback;
}

TNC_UNUSED static size_t tnc_a10__HashMap__get_or__str__usize(tnc_m10__HashMap__str__usize const * const m, str_t const key, size_t const fallback)
{
    (void)m;
    (void)key;
    (void)fallback;
    return tnc_a3__Option__unwrap_or__usize(tnc_a10__HashMap__get__str__usize(m, key), fallback);
}

TNC_UNUSED static void tnc_a10__HashMap__rehash__str__usize(tnc_m10__HashMap__str__usize * const m, size_t const new_cap)
{
    (void)m;
    (void)new_cap;
    void * const raw = calloc(new_cap, sizeof(tnc_m10__MapSlot__str__usize));
    tinoc_assert(raw != NULL, "line 129: raw != nullptr");
    tnc_m10__MapSlot__str__usize * const new_slots = (tnc_m10__MapSlot__str__usize *)(raw);
    size_t const mask = tinoc_sub_usize(new_cap, 1ULL);
    size_t i = 0ULL;
    while (i < (*m).capacity)
    {
        if ((*m).slots[i].state == tnc_m10__SLOT_OCCUPIED)
        {
            str_t const k = (*m).slots[i].key;
            size_t const v = (*m).slots[i].val;
            size_t idx = ((size_t)(tnc_m11__hash_value__str(k))) & mask;
            while (new_slots[idx].state == tnc_m10__SLOT_OCCUPIED)
            {
                idx = tinoc_add_usize(idx, 1ULL) & mask;
            }
            new_slots[idx].state = tnc_m10__SLOT_OCCUPIED;
            new_slots[idx].key = k;
            new_slots[idx].val = v;
        }
        i = tinoc_add_usize(i, 1ULL);
    }
    if ((*m).slots != NULL)
    {
        free((void *)((*m).slots));
    }
    (*m).slots = new_slots;
    (*m).capacity = new_cap;
    (*m).tombstones = 0ULL;
}

TNC_UNUSED static tnc_m3__Option__usize tnc_a10__HashMap__put__str__usize(tnc_m10__HashMap__str__usize * const m, str_t const key, size_t const val)
{
    (void)m;
    (void)key;
    (void)val;
    if (((*m).capacity == 0ULL) || (tinoc_mul_usize(tinoc_add_usize(tinoc_add_usize((*m).count, (*m).tombstones), 1ULL), 10ULL) > tinoc_mul_usize((*m).capacity, 7ULL)))
    {
        size_t const next_cap = tnc_m10__next_pow2_min(tinoc_mul_usize(tinoc_add_usize((*m).count, 1ULL), 2ULL));
        tnc_a10__HashMap__rehash__str__usize(m, next_cap);
    }
    size_t const mask = tinoc_sub_usize((*m).capacity, 1ULL);
    size_t idx = ((size_t)(tnc_m11__hash_value__str(key))) & mask;
    size_t first_tomb = (*m).capacity;
    while (true)
    {
        uint8_t const st = (*m).slots[idx].state;
        if (st == tnc_m10__SLOT_EMPTY)
        {
            size_t target = idx;
            if (first_tomb < (*m).capacity)
            {
                target = first_tomb;
                (*m).tombstones = tinoc_sub_usize((*m).tombstones, 1ULL);
            }
            (*m).slots[target].state = tnc_m10__SLOT_OCCUPIED;
            (*m).slots[target].key = key;
            (*m).slots[target].val = val;
            (*m).count = tinoc_add_usize((*m).count, 1ULL);
            return tnc_a3__Option__none__usize();
        }
        if (st == tnc_m10__SLOT_TOMBSTONE)
        {
            if (first_tomb == (*m).capacity)
            {
                first_tomb = idx;
            }
        }
        else if (tnc_m11__key_eq__str((*m).slots[idx].key, key))
        {
            size_t const prev = (*m).slots[idx].val;
            (*m).slots[idx].val = val;
            return tnc_a3__Option__some__usize(prev);
        }
        idx = tinoc_add_usize(idx, 1ULL) & mask;
    }
    return tnc_a3__Option__none__usize();
}

TNC_UNUSED static tnc_m10__HashMapIter__str__usize tnc_a10__HashMap__iter__str__usize(tnc_m10__HashMap__str__usize const * const m)
{
    (void)m;
    return (tnc_m10__HashMapIter__str__usize){ .slots = (*m).slots, .capacity = (*m).capacity, .idx = 0ULL };
}

TNC_UNUSED static tnc_m3__Option__tnc_m10__MapEntry__str__usize tnc_a3__Option__some__tnc_m10__MapEntry__str__usize(tnc_m10__MapEntry__str__usize const val)
{
    (void)val;
    return (tnc_m3__Option__tnc_m10__MapEntry__str__usize){ .has_val = true, .val = val };
}

TNC_UNUSED static tnc_m3__Option__tnc_m10__MapEntry__str__usize tnc_a3__Option__none__tnc_m10__MapEntry__str__usize(void)
{
    return (tnc_m3__Option__tnc_m10__MapEntry__str__usize){ .has_val = false };
}

TNC_UNUSED static tnc_m3__Option__tnc_m10__MapEntry__str__usize tnc_a10__HashMapIter__next__str__usize(tnc_m10__HashMapIter__str__usize * const it)
{
    (void)it;
    while ((*it).idx < (*it).capacity)
    {
        size_t const i = (*it).idx;
        (*it).idx = tinoc_add_usize(i, 1ULL);
        if ((*it).slots[i].state == tnc_m10__SLOT_OCCUPIED)
        {
            return tnc_a3__Option__some__tnc_m10__MapEntry__str__usize((tnc_m10__MapEntry__str__usize){ .key = (*it).slots[i].key, .val = (*it).slots[i].val });
        }
    }
    return tnc_a3__Option__none__tnc_m10__MapEntry__str__usize();
}

TNC_UNUSED static bool tnc_a3__Option__is_none__tnc_m10__MapEntry__str__usize(tnc_m3__Option__tnc_m10__MapEntry__str__usize const o)
{
    (void)o;
    return !o.has_val;
}

TNC_UNUSED static tnc_m10__MapEntry__str__usize tnc_a3__Option__unwrap__tnc_m10__MapEntry__str__usize(tnc_m3__Option__tnc_m10__MapEntry__str__usize const o)
{
    (void)o;
    tinoc_assert(o.has_val, "line 52: o.has_val");
    return o.val;
}

TNC_UNUSED static void tnc_a6__Vec__reserve__tnc_m29__WordCount(tnc_m6__Vec__tnc_m29__WordCount * const v, size_t const extra)
{
    (void)v;
    (void)extra;
    size_t const needed = tinoc_add_usize((*v).count, extra);
    if (needed <= (*v).capacity)
    {
        return;
    }
    size_t new_cap = tinoc_mul_usize((*v).capacity, 2ULL);
    if (new_cap < 8ULL)
    {
        new_cap = 8ULL;
    }
    if (new_cap < needed)
    {
        new_cap = needed;
    }
    size_t const elem_sz = sizeof(tnc_m29__WordCount);
    size_t const old_bytes = tinoc_mul_usize((*v).capacity, elem_sz);
    size_t const new_bytes = tinoc_mul_usize(new_cap, elem_sz);
    void * const raw = tnc_a4__Allocator__realloc((*v).alloc, (void *)((*v).data), old_bytes, new_bytes, _Alignof(tnc_m29__WordCount));
    (*v).data = (tnc_m29__WordCount *)(raw);
    (*v).capacity = new_cap;
}

TNC_UNUSED static void tnc_a6__Vec__push__tnc_m29__WordCount(tnc_m6__Vec__tnc_m29__WordCount * const v, tnc_m29__WordCount const val)
{
    (void)v;
    (void)val;
    if ((*v).count == (*v).capacity)
    {
        tnc_a6__Vec__reserve__tnc_m29__WordCount(v, 1ULL);
    }
    (*v).data[(*v).count] = val;
    (*v).count = tinoc_add_usize((*v).count, 1ULL);
}

TNC_UNUSED static size_t tnc_a6__Vec__len__tnc_m29__WordCount(tnc_m6__Vec__tnc_m29__WordCount const * const v)
{
    (void)v;
    return (*v).count;
}

TNC_UNUSED static tnc_m29__WordCount tnc_a6__Vec__at__tnc_m29__WordCount(tnc_m6__Vec__tnc_m29__WordCount const * const v, size_t const idx)
{
    (void)v;
    (void)idx;
    tinoc_assert(idx < (*v).count, "line 189: idx < v.&.count");
    return (*v).data[idx];
}

TNC_UNUSED static void tnc_a6__Vec__set__tnc_m29__WordCount(tnc_m6__Vec__tnc_m29__WordCount * const v, size_t const idx, tnc_m29__WordCount const val)
{
    (void)v;
    (void)idx;
    (void)val;
    tinoc_assert(idx < (*v).count, "line 195: idx < v.&.count");
    (*v).data[idx] = val;
}

TNC_UNUSED static void tnc_a6__Vec__truncate__tnc_m29__WordCount(tnc_m6__Vec__tnc_m29__WordCount * const v, size_t const new_len)
{
    (void)v;
    (void)new_len;
    if (new_len < (*v).count)
    {
        (*v).count = new_len;
    }
}

TNC_UNUSED static void tnc_m23__format_many_into__P1_str(tnc_m7__String * const out, str_t const __pack_0)
{
    (void)out;
    (void)__pack_0;
    {
        {
            tnc_m23__format_into__str(out, __pack_0);
        }
    }
}

TNC_UNUSED static void tnc_m24__fprintln__P1_str(int32_t const fd, str_t const __pack_0)
{
    (void)fd;
    (void)__pack_0;
    {
        tnc_m7__String out = tnc_a7__String__with_capacity(tinoc_add_usize(tinoc_mul_usize(1ULL, 16ULL), 1ULL));
        tnc_m23__format_many_into__P1_str(&out, __pack_0);
        tnc_a7__String__push_byte(&out, 10U);
        tnc_res_19 _tnc_res_1 = tnc_m24__write_str(fd, tnc_a7__String__as_str(&out));
        if (_tnc_res_1 != 0)
        {
        }
        tnc_a7__String__deinit(&out);
    }
}

TNC_UNUSED static void tnc_m24__println__P1_str(str_t const __pack_0)
{
    (void)__pack_0;
    tnc_m24__fprintln__P1_str(tnc_m24__STDOUT_FD, __pack_0);
}

TNC_UNUSED static void tnc_m24__printlnf__P1_str(str_t const tmpl, str_t const __pack_0)
{
    (void)tmpl;
    (void)__pack_0;
    tnc_m24__fprintlnf__P1_str(tnc_m24__STDOUT_FD, tmpl, __pack_0);
}

TNC_UNUSED static void tnc_m23__formatf_into__P4_usize_usize_usize_usize(tnc_m7__String * const out, str_t const tmpl, size_t const __pack_0, size_t const __pack_1, size_t const __pack_2, size_t const __pack_3)
{
    (void)out;
    (void)tmpl;
    (void)__pack_0;
    (void)__pack_1;
    (void)__pack_2;
    (void)__pack_3;
    size_t pos = 0ULL;
    {
        {
            bool found = false;
            pos = tnc_m23__write_until_placeholder(out, tmpl, pos, &found);
            if (found)
            {
                tnc_m23__format_into__usize(out, __pack_0);
            }
        }
        {
            bool found = false;
            pos = tnc_m23__write_until_placeholder(out, tmpl, pos, &found);
            if (found)
            {
                tnc_m23__format_into__usize(out, __pack_1);
            }
        }
        {
            bool found = false;
            pos = tnc_m23__write_until_placeholder(out, tmpl, pos, &found);
            if (found)
            {
                tnc_m23__format_into__usize(out, __pack_2);
            }
        }
        {
            bool found = false;
            pos = tnc_m23__write_until_placeholder(out, tmpl, pos, &found);
            if (found)
            {
                tnc_m23__format_into__usize(out, __pack_3);
            }
        }
    }
    if (pos < tmpl.len)
    {
        tnc_m23__write_template_tail(out, tmpl, pos);
    }
}

TNC_UNUSED static tnc_m7__String tnc_m23__format__P4_usize_usize_usize_usize(str_t const tmpl, size_t const __pack_0, size_t const __pack_1, size_t const __pack_2, size_t const __pack_3)
{
    (void)tmpl;
    (void)__pack_0;
    (void)__pack_1;
    (void)__pack_2;
    (void)__pack_3;
    tnc_m7__String out = tnc_a7__String__with_capacity(tinoc_add_usize(tmpl.len, tinoc_mul_usize(4ULL, 12ULL)));
    tnc_m23__formatf_into__P4_usize_usize_usize_usize(&out, tmpl, __pack_0, __pack_1, __pack_2, __pack_3);
    return out;
}

TNC_UNUSED static void tnc_m24__fprintlnf__P4_usize_usize_usize_usize(int32_t const fd, str_t const tmpl, size_t const __pack_0, size_t const __pack_1, size_t const __pack_2, size_t const __pack_3)
{
    (void)fd;
    (void)tmpl;
    (void)__pack_0;
    (void)__pack_1;
    (void)__pack_2;
    (void)__pack_3;
    tnc_m7__String s = tnc_m23__format__P4_usize_usize_usize_usize(tmpl, __pack_0, __pack_1, __pack_2, __pack_3);
    tnc_a7__String__push_byte(&s, 10U);
    tnc_res_19 _tnc_res_1 = tnc_m24__write_str(fd, tnc_a7__String__as_str(&s));
    if (_tnc_res_1 != 0)
    {
    }
    tnc_a7__String__deinit(&s);
}

TNC_UNUSED static void tnc_m24__printlnf__P4_usize_usize_usize_usize(str_t const tmpl, size_t const __pack_0, size_t const __pack_1, size_t const __pack_2, size_t const __pack_3)
{
    (void)tmpl;
    (void)__pack_0;
    (void)__pack_1;
    (void)__pack_2;
    (void)__pack_3;
    tnc_m24__fprintlnf__P4_usize_usize_usize_usize(tnc_m24__STDOUT_FD, tmpl, __pack_0, __pack_1, __pack_2, __pack_3);
}

TNC_UNUSED static void tnc_m23__formatf_into__P2_str_usize(tnc_m7__String * const out, str_t const tmpl, str_t const __pack_0, size_t const __pack_1)
{
    (void)out;
    (void)tmpl;
    (void)__pack_0;
    (void)__pack_1;
    size_t pos = 0ULL;
    {
        {
            bool found = false;
            pos = tnc_m23__write_until_placeholder(out, tmpl, pos, &found);
            if (found)
            {
                tnc_m23__format_into__str(out, __pack_0);
            }
        }
        {
            bool found = false;
            pos = tnc_m23__write_until_placeholder(out, tmpl, pos, &found);
            if (found)
            {
                tnc_m23__format_into__usize(out, __pack_1);
            }
        }
    }
    if (pos < tmpl.len)
    {
        tnc_m23__write_template_tail(out, tmpl, pos);
    }
}

TNC_UNUSED static tnc_m7__String tnc_m23__format__P2_str_usize(str_t const tmpl, str_t const __pack_0, size_t const __pack_1)
{
    (void)tmpl;
    (void)__pack_0;
    (void)__pack_1;
    tnc_m7__String out = tnc_a7__String__with_capacity(tinoc_add_usize(tmpl.len, tinoc_mul_usize(2ULL, 12ULL)));
    tnc_m23__formatf_into__P2_str_usize(&out, tmpl, __pack_0, __pack_1);
    return out;
}

TNC_UNUSED static void tnc_m24__fprintlnf__P2_str_usize(int32_t const fd, str_t const tmpl, str_t const __pack_0, size_t const __pack_1)
{
    (void)fd;
    (void)tmpl;
    (void)__pack_0;
    (void)__pack_1;
    tnc_m7__String s = tnc_m23__format__P2_str_usize(tmpl, __pack_0, __pack_1);
    tnc_a7__String__push_byte(&s, 10U);
    tnc_res_19 _tnc_res_1 = tnc_m24__write_str(fd, tnc_a7__String__as_str(&s));
    if (_tnc_res_1 != 0)
    {
    }
    tnc_a7__String__deinit(&s);
}

TNC_UNUSED static void tnc_m24__printlnf__P2_str_usize(str_t const tmpl, str_t const __pack_0, size_t const __pack_1)
{
    (void)tmpl;
    (void)__pack_0;
    (void)__pack_1;
    tnc_m24__fprintlnf__P2_str_usize(tnc_m24__STDOUT_FD, tmpl, __pack_0, __pack_1);
}

TNC_UNUSED static void tnc_m23__formatf_into__P1_usize(tnc_m7__String * const out, str_t const tmpl, size_t const __pack_0)
{
    (void)out;
    (void)tmpl;
    (void)__pack_0;
    size_t pos = 0ULL;
    {
        {
            bool found = false;
            pos = tnc_m23__write_until_placeholder(out, tmpl, pos, &found);
            if (found)
            {
                tnc_m23__format_into__usize(out, __pack_0);
            }
        }
    }
    if (pos < tmpl.len)
    {
        tnc_m23__write_template_tail(out, tmpl, pos);
    }
}

TNC_UNUSED static tnc_m7__String tnc_m23__format__P1_usize(str_t const tmpl, size_t const __pack_0)
{
    (void)tmpl;
    (void)__pack_0;
    tnc_m7__String out = tnc_a7__String__with_capacity(tinoc_add_usize(tmpl.len, tinoc_mul_usize(1ULL, 12ULL)));
    tnc_m23__formatf_into__P1_usize(&out, tmpl, __pack_0);
    return out;
}

TNC_UNUSED static void tnc_m24__fprintlnf__P1_usize(int32_t const fd, str_t const tmpl, size_t const __pack_0)
{
    (void)fd;
    (void)tmpl;
    (void)__pack_0;
    tnc_m7__String s = tnc_m23__format__P1_usize(tmpl, __pack_0);
    tnc_a7__String__push_byte(&s, 10U);
    tnc_res_19 _tnc_res_1 = tnc_m24__write_str(fd, tnc_a7__String__as_str(&s));
    if (_tnc_res_1 != 0)
    {
    }
    tnc_a7__String__deinit(&s);
}

TNC_UNUSED static void tnc_m24__printlnf__P1_usize(str_t const tmpl, size_t const __pack_0)
{
    (void)tmpl;
    (void)__pack_0;
    tnc_m24__fprintlnf__P1_usize(tnc_m24__STDOUT_FD, tmpl, __pack_0);
}

TNC_UNUSED static void tnc_m23__formatf_into__P3_usize_str_usize(tnc_m7__String * const out, str_t const tmpl, size_t const __pack_0, str_t const __pack_1, size_t const __pack_2)
{
    (void)out;
    (void)tmpl;
    (void)__pack_0;
    (void)__pack_1;
    (void)__pack_2;
    size_t pos = 0ULL;
    {
        {
            bool found = false;
            pos = tnc_m23__write_until_placeholder(out, tmpl, pos, &found);
            if (found)
            {
                tnc_m23__format_into__usize(out, __pack_0);
            }
        }
        {
            bool found = false;
            pos = tnc_m23__write_until_placeholder(out, tmpl, pos, &found);
            if (found)
            {
                tnc_m23__format_into__str(out, __pack_1);
            }
        }
        {
            bool found = false;
            pos = tnc_m23__write_until_placeholder(out, tmpl, pos, &found);
            if (found)
            {
                tnc_m23__format_into__usize(out, __pack_2);
            }
        }
    }
    if (pos < tmpl.len)
    {
        tnc_m23__write_template_tail(out, tmpl, pos);
    }
}

TNC_UNUSED static tnc_m7__String tnc_m23__format__P3_usize_str_usize(str_t const tmpl, size_t const __pack_0, str_t const __pack_1, size_t const __pack_2)
{
    (void)tmpl;
    (void)__pack_0;
    (void)__pack_1;
    (void)__pack_2;
    tnc_m7__String out = tnc_a7__String__with_capacity(tinoc_add_usize(tmpl.len, tinoc_mul_usize(3ULL, 12ULL)));
    tnc_m23__formatf_into__P3_usize_str_usize(&out, tmpl, __pack_0, __pack_1, __pack_2);
    return out;
}

TNC_UNUSED static void tnc_m24__fprintlnf__P3_usize_str_usize(int32_t const fd, str_t const tmpl, size_t const __pack_0, str_t const __pack_1, size_t const __pack_2)
{
    (void)fd;
    (void)tmpl;
    (void)__pack_0;
    (void)__pack_1;
    (void)__pack_2;
    tnc_m7__String s = tnc_m23__format__P3_usize_str_usize(tmpl, __pack_0, __pack_1, __pack_2);
    tnc_a7__String__push_byte(&s, 10U);
    tnc_res_19 _tnc_res_1 = tnc_m24__write_str(fd, tnc_a7__String__as_str(&s));
    if (_tnc_res_1 != 0)
    {
    }
    tnc_a7__String__deinit(&s);
}

TNC_UNUSED static void tnc_m24__printlnf__P3_usize_str_usize(str_t const tmpl, size_t const __pack_0, str_t const __pack_1, size_t const __pack_2)
{
    (void)tmpl;
    (void)__pack_0;
    (void)__pack_1;
    (void)__pack_2;
    tnc_m24__fprintlnf__P3_usize_str_usize(tnc_m24__STDOUT_FD, tmpl, __pack_0, __pack_1, __pack_2);
}
