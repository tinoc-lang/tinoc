#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef struct {
    const uint8_t *ptr;
    size_t len;
} str_t;

[[maybe_unused]] static inline bool tinoc_str_eq(str_t a, str_t b)
{
    return a.len == b.len && (a.len == 0 || memcmp(a.ptr, b.ptr, a.len) == 0);
}

typedef struct { int32_t const *ptr; size_t len; } tnc_slice_1;
typedef struct { uint8_t *ptr; size_t len; } tnc_slice_2;
[[maybe_unused]] static inline tnc_slice_1 tinoc_mk_tnc_slice_1(int32_t const *ptr, size_t lo, size_t hi) { return (tnc_slice_1){ .ptr = ptr + lo, .len = hi - lo }; }
[[maybe_unused]] static inline tnc_slice_1 tinoc_tail_tnc_slice_1(tnc_slice_1 s, size_t lo) { return (tnc_slice_1){ .ptr = s.ptr + lo, .len = s.len - lo }; }
[[maybe_unused]] static inline tnc_slice_2 tinoc_mk_tnc_slice_2(uint8_t *ptr, size_t lo, size_t hi) { return (tnc_slice_2){ .ptr = ptr + lo, .len = hi - lo }; }
[[maybe_unused]] static inline tnc_slice_2 tinoc_tail_tnc_slice_2(tnc_slice_2 s, size_t lo) { return (tnc_slice_2){ .ptr = s.ptr + lo, .len = s.len - lo }; }

typedef struct { int32_t data[4]; } tnc_arr_3;
typedef struct { uint8_t data[4]; } tnc_arr_4;

int32_t sum_slice(tnc_slice_1 const xs);
void fill_seq(tnc_slice_2 const buf);

int32_t sum_slice(tnc_slice_1 const xs)
{
    int32_t total = 0;
    {
        tnc_slice_1 const _tnc_col_1 = xs;
        for (size_t _tnc_it_1 = 0; _tnc_it_1 < _tnc_col_1.len; _tnc_it_1++)
        {
            int32_t const v = _tnc_col_1.ptr[_tnc_it_1];
            total += v;
        }
    }
    return total;
}

void fill_seq(tnc_slice_2 const buf)
{
    {
        const size_t _tnc_lo_1 = 0ULL;
        const size_t _tnc_hi_1 = buf.len;
        for (size_t _tnc_it_1 = _tnc_lo_1; _tnc_it_1 < _tnc_hi_1; _tnc_it_1++)
        {
            const size_t i = _tnc_it_1;
            buf.ptr[i] = (uint8_t)(i + 1ULL);
        }
    }
}

int main(void)
{
    tnc_arr_3 const nums = (tnc_arr_3){ .data = { 10, 20, 30, 40 } };
    tnc_arr_4 buf = (tnc_arr_4){ .data = { 1U, 2U, 3U, 4U } };
    tnc_slice_1 const mid = tinoc_mk_tnc_slice_1(nums.data, (size_t)(1), (size_t)(3));
    tnc_slice_1 const all = tinoc_mk_tnc_slice_1(nums.data, 0ULL, 4ULL);
    tnc_slice_2 const mbuf = tinoc_mk_tnc_slice_2(buf.data, 0ULL, 4ULL);
    fill_seq(mbuf);
    str_t const s = { .ptr = (const uint8_t *)"Tinoc", .len = 5 };
    uint8_t const first_byte = s.ptr[0];
    if (((((4ULL == 4ULL) && (sum_slice(mid) == 50)) && (sum_slice(all) == 100)) && (buf.data[3] == 4U)) && (first_byte == 'T'))
    {
        return 0;
    }
    return 1;
}
