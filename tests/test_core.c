#include "arena.h"
#include "map.h"
#include "str.h"
#include "term.h"
#include "types.h"
#include "vec.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

// === minimal test harness ===

static u32 tests_run    = 0;
static u32 tests_passed = 0;

static double now_ms(void)
{
    struct timespec ts = {};
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return ((double)ts.tv_sec * 1000.0) + ((double)ts.tv_nsec / 1000000.0);
}

#define TEST_ASSERT(cond) \
    do \
    { \
        if (!(cond)) \
        { \
            bool c_ = term_has_color(STDERR_FILENO); \
            (void)fprintf( \
                stderr, \
                "\n  %s%s✗ FAIL%s %s:%d: %s\n", \
                term_code(c_, ANSI_BOLD), \
                term_code(c_, ANSI_RED), \
                term_code(c_, ANSI_RESET), \
                __FILE__, \
                __LINE__, \
                #cond \
            ); \
            exit(1); \
        } \
    } while (0)

#define RUN_TEST(fn) \
    do \
    { \
        bool   c_  = term_has_color(STDOUT_FILENO); \
        double t0_ = now_ms(); \
        tests_run++; \
        fn(); \
        double dt_ = now_ms() - t0_; \
        tests_passed++; \
        (void)printf( \
            "  %s✓%s %-26s %s%6.2f ms%s\n", \
            term_code(c_, ANSI_GREEN), \
            term_code(c_, ANSI_RESET), \
            #fn, \
            term_code(c_, ANSI_DIM), \
            dt_, \
            term_code(c_, ANSI_RESET) \
        ); \
    } while (0)

// === test fixtures ===

typedef struct
{
    u32 kind;
    u32 line;
    Str text;
} MockToken;

typedef Vec(MockToken) MockTokenVec;

typedef struct
{
    u32   id;
    usize payload;
} EmbeddedNode;

// === tests ===

static void test_types_and_math(void)
{
    TEST_ASSERT(kb(4) == 4096);
    TEST_ASSERT(mb(2) == (usize)2 * 1024 * 1024);

    TEST_ASSERT(is_power_of_two(1));
    TEST_ASSERT(is_power_of_two(64));
    TEST_ASSERT(!is_power_of_two(0));
    TEST_ASSERT(!is_power_of_two(18));

    TEST_ASSERT(align_up(13, 8) == 16);
    TEST_ASSERT(align_up(16, 8) == 16);
    TEST_ASSERT(align_down(13, 8) == 8);

    TEST_ASSERT(MIN(10, 25) == 10);
    TEST_ASSERT(MAX(10, 25) == 25);
    TEST_ASSERT(CLAMP(50, 0, 32) == 32);
    TEST_ASSERT(CLAMP(-5, 0, 32) == 0);

    u32 x = 11;
    u32 y = 99;
    SWAP(x, y);
    TEST_ASSERT(x == 99 && y == 11);

    Str lit = STR_LIT("tinoc");
    TEST_ASSERT(lit.len == 5);
    TEST_ASSERT(memcmp(lit.ptr, "tinoc", 5) == 0);

    EmbeddedNode  item      = { .id = 7, .payload = 1234 };
    usize        *field_ptr = &item.payload;
    EmbeddedNode *recovered = CONTAINER_OF(field_ptr, EmbeddedNode, payload);
    TEST_ASSERT(recovered == &item);
    TEST_ASSERT(
        // NOLINTNEXTLINE(clang-analyzer-security.ArrayBound)
        recovered->id == 7
    );
}

static void test_arena(void)
{
    Arena arena = arena_create(kb(4));
    TEST_ASSERT(arena.chunk_size == kb(4));
    TEST_ASSERT(arena_used(&arena) == 0);

    // Typed allocation is zero-initialized and properly aligned
    u64 *nums = arena_push_array(&arena, u64, 4);
    TEST_ASSERT(((uptr)nums % alignof(u64)) == 0);
    TEST_ASSERT(arena_total_cap(&arena) >= kb(4));
    for (usize i = 0; i < 4; i++)
    {
        TEST_ASSERT(nums[i] == 0);
        nums[i] = (i + 1) * 10;
    }

    // Reallocating the latest allocation grows in place without moving
    usize used_before = arena_used(&arena);
    u64  *grown       = (u64 *)arena_realloc_aligned(
        &arena,
        nums,
        4 * sizeof(u64),
        8 * sizeof(u64),
        alignof(u64)
    );
    TEST_ASSERT(grown == nums);
    TEST_ASSERT(arena_used(&arena) == used_before + 4 * sizeof(u64));
    TEST_ASSERT(grown[3] == 40);
    TEST_ASSERT(grown[7] == 0);

    // Temp savepoint rolls back scratch allocations cleanly
    ArenaTemp tmp     = arena_temp_begin(&arena);
    char     *scratch = arena_push_cstr(&arena, STR_LIT("temporary_cstr"));
    TEST_ASSERT(strcmp(scratch, "temporary_cstr") == 0);
    TEST_ASSERT(arena_used(&arena) > tmp.offset);
    arena_temp_end(tmp);
    TEST_ASSERT(arena_used(&arena) == tmp.offset);

    // Multi-chunk growth beyond initial chunk capacity never OOM-aborts
    byte *big = (byte *)arena_alloc(&arena, kb(16));
    TEST_ASSERT(big != nullptr && big[0] == 0 && big[kb(16) - 1] == 0);
    TEST_ASSERT(arena_total_cap(&arena) >= kb(20));

    arena_trim(&arena);
    TEST_ASSERT(arena_used(&arena) == 0);
    TEST_ASSERT(arena.first != nullptr && arena.first->next == nullptr);

    arena_destroy(&arena);
    TEST_ASSERT(arena.first == nullptr);
}

static void test_vec(void)
{
    Arena        arena  = arena_create(kb(64));
    MockTokenVec tokens = {};

    TEST_ASSERT(vec_is_empty(tokens));

    for (u32 i = 0; i < 20; i++)
    {
        MockToken tok = {
            .kind = i % 3,
            .line = i + 1,
            .text = STR_LIT("tok"),
        };
        vec_push(&tokens, &arena, tok);
    }

    TEST_ASSERT(tokens.len == 20);
    TEST_ASSERT(tokens.cap >= 20);
    TEST_ASSERT(vec_last(tokens).line == 20);

    // Ordered remove preserves sequence order
    vec_ordered_remove(&tokens, 0);
    TEST_ASSERT(tokens.len == 19);
    TEST_ASSERT(tokens.items[0].line == 2);

    // Swap remove replaces removed index with last element in O(1)
    vec_swap_remove(&tokens, 0);
    TEST_ASSERT(tokens.len == 18);
    TEST_ASSERT(tokens.items[0].line == 20);

    vec_pop(&tokens);
    TEST_ASSERT(tokens.len == 17);

    // Heap-backed vector (nullptr arena)
    U32Vec heap_vec = {};
    u32    batch[4] = { 100, 200, 300, 400 };
    vec_extend(&heap_vec, nullptr, batch, ARRAY_LEN(batch));
    TEST_ASSERT(heap_vec.len == 4);
    TEST_ASSERT(heap_vec.items[2] == 300);
    vec_free(&heap_vec, nullptr);
    TEST_ASSERT(heap_vec.items == nullptr);

    arena_destroy(&arena);
}

static void test_str_and_builder(void)
{
    Arena arena = arena_create(kb(64));

    Str raw     = STR_LIT("  \tlet x = 42;\n ");
    Str trimmed = str_trim(raw);
    TEST_ASSERT(str_eq(trimmed, STR_LIT("let x = 42;")));
    TEST_ASSERT(str_starts_with(trimmed, STR_LIT("let ")));
    TEST_ASSERT(str_ends_with(trimmed, STR_LIT("42;")));
    TEST_ASSERT(str_find_char(trimmed, '=') == 6);
    TEST_ASSERT(str_find_str(trimmed, STR_LIT("42")) == 8);
    TEST_ASSERT(str_find_str(trimmed, STR_LIT("missing")) == -1);

    StrBuilder sb = sb_init(&arena);
    sb_append_cstr(&sb, "int main(void)\n{\n");
    sb_append_indent(&sb, 1);
    sb_append_fmt(&sb, "const char *msg = ");
    sb_append_escaped_cstr(&sb, STR_LIT("hi\n\"tinoc\""));
    sb_append_cstr(&sb, ";\n");
    sb_append_indent(&sb, 1);
    sb_append_fmt(&sb, "return %d;\n}\n", 0);

    Str built = sb_as_str(&sb);
    TEST_ASSERT(str_find_str(built, STR_LIT("\"hi\\n\\\"tinoc\\\"\"")) >= 0);
    TEST_ASSERT(str_ends_with(built, STR_LIT("return 0;\n}\n")));

    char *c_code = sb_to_cstr(&sb, &arena);
    TEST_ASSERT(strlen(c_code) == sb.len);

    arena_destroy(&arena);
}

static void test_maps_and_pool(void)
{
    Arena arena = arena_create(kb(128));

    // StrPool string interning
    StrPool pool   = strpool_init(&arena);
    char    buf1[] = "variable_name";
    char    buf2[] = "variable_name";

    Str s1 = strpool_intern(&pool, str_from_cstr(buf1));
    Str s2 = strpool_intern(&pool, str_from_cstr(buf2));
    Str s3 = strpool_intern_cstr(&pool, "other_name");

    TEST_ASSERT(s1.ptr == s2.ptr);
    TEST_ASSERT(s1.ptr != s3.ptr);

    // StrMap growth & backward-shift deletion across many keys
    StrMap sym_map = strmap_init(&arena);
    for (u32 i = 0; i < 64; i++)
    {
        char key_buf[32] = {};
        int  n           = snprintf(key_buf, sizeof(key_buf), "sym_%u", i);
        Str interned = strpool_intern(&pool, str_from_parts(key_buf, (usize)n));
        TEST_ASSERT(strmap_put_u32(&sym_map, interned, i * 10));
    }

    TEST_ASSERT(sym_map.len == 64);

    // Overwrite existing key returns false and updates value
    TEST_ASSERT(!strmap_put_u32(&sym_map, STR_LIT("sym_5"), 999));
    u32 val = 0;
    TEST_ASSERT(strmap_get_u32(&sym_map, STR_LIT("sym_5"), &val));
    TEST_ASSERT(val == 999);

    // Remove half the keys and verify remaining keys still resolve
    for (u32 i = 0; i < 64; i += 2)
    {
        char key_buf[32] = {};
        int  n           = snprintf(key_buf, sizeof(key_buf), "sym_%u", i);
        Str  k           = str_from_parts(key_buf, (usize)n);
        TEST_ASSERT(strmap_remove(&sym_map, k));
        TEST_ASSERT(!strmap_has(&sym_map, k));
    }

    TEST_ASSERT(sym_map.len == 32);
    for (u32 i = 1; i < 64; i += 2)
    {
        char key_buf[32] = {};
        int  n           = snprintf(key_buf, sizeof(key_buf), "sym_%u", i);
        Str  k           = str_from_parts(key_buf, (usize)n);
        TEST_ASSERT(strmap_get_u32(&sym_map, k, &val));
        if (i == 5)
        {
            TEST_ASSERT(val == 999);
        }
        else
        {
            TEST_ASSERT(val == i * 10);
        }
    }

    // U64Map integer keys
    U64Map id_map = u64map_init(&arena);
    TEST_ASSERT(u64map_put(&id_map, 1001, 42));
    TEST_ASSERT(u64map_put(&id_map, 2002, 84));
    u64 uval = 0;
    TEST_ASSERT(u64map_get(&id_map, 1001, &uval) && uval == 42);
    TEST_ASSERT(u64map_remove(&id_map, 1001));
    TEST_ASSERT(!u64map_has(&id_map, 1001));
    TEST_ASSERT(u64map_get(&id_map, 2002, &uval) && uval == 84);

    arena_destroy(&arena);
}

int main(void)
{
    bool   c     = term_has_color(STDOUT_FILENO);
    double start = now_ms();

    (void)printf(
        "\n%stinoc%s %s▸%s core test suite\n"
        "%s────────────────────────────────────────%s\n",
        term_code(c, ANSI_BOLD),
        term_code(c, ANSI_RESET),
        term_code(c, ANSI_CYAN),
        term_code(c, ANSI_RESET),
        term_code(c, ANSI_DIM),
        term_code(c, ANSI_RESET)
    );

    RUN_TEST(test_types_and_math);
    RUN_TEST(test_arena);
    RUN_TEST(test_vec);
    RUN_TEST(test_str_and_builder);
    RUN_TEST(test_maps_and_pool);

    double total = now_ms() - start;
    (void)printf(
        "%s────────────────────────────────────────%s\n"
        "  %s%s%u/%u passed%s %s(%.2f ms)%s\n\n",
        term_code(c, ANSI_DIM),
        term_code(c, ANSI_RESET),
        term_code(c, ANSI_BOLD),
        term_code(c, ANSI_GREEN),
        tests_passed,
        tests_run,
        term_code(c, ANSI_RESET),
        term_code(c, ANSI_DIM),
        total,
        term_code(c, ANSI_RESET)
    );

    return 0;
}
