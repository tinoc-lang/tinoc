// diag.c — Renders structured diagnostics to stderr with source snippets,
// tracks source line tables, and collects errors for LSP mode.

#ifndef TINOC_UNITY_BUILD
#include "diag.h"
#include "term.h"
#endif

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct
{
    const char *path;
    const char *source;
    usize       len;
    u32        *line_starts; // Lazily built byte offsets of each line start
    u32         line_count;
} DiagFile;

static const char *diag_path          = "<input>";
static const char *diag_source        = nullptr;
static DiagFile   *diag_files         = nullptr;
static usize       diag_file_count    = 0;
static usize       diag_file_cap      = 0;
static usize       diag_last_file_idx = 0;

enum
{
    MAX_RECOVER_DEPTH = 64,
};

static jmp_buf     *diag_trap_env    = nullptr;
static DiagCapture *diag_trap_out    = nullptr;
static DiagList    *diag_collect_out = nullptr;
static usize        diag_err_count   = 0;

typedef struct
{
    jmp_buf *env;
    u32      suppress_depth;
} DiagRecoverFrame;

static u32              diag_suppress_depth                   = 0;
static DiagRecoverFrame diag_recover_stack[MAX_RECOVER_DEPTH] = {};
static usize            diag_recover_depth                    = 0;

void diag_list_free(DiagList *list)
{
    if (list == nullptr)
    {
        return;
    }
    free(list->items);
    *list = (DiagList){};
}

void diag_list_clear(DiagList *list)
{
    if (list == nullptr)
    {
        return;
    }
    list->count     = 0;
    list->truncated = false;
}

#define MAX_STDERR_DEDUP 128

typedef struct StderrDedupEntry
{
    u32  line;
    u32  col;
    char path[256];
    char message[256];
} StderrDedupEntry;

static StderrDedupEntry diag_stderr_dedup[MAX_STDERR_DEDUP];
static usize            diag_stderr_dedup_count = 0;

void diag_reset_files(void)
{
    diag_stderr_dedup_count = 0;
    for (usize i = 0; i < diag_file_count; i++)
    {
        free(diag_files[i].line_starts);
        diag_files[i].line_starts = nullptr;
        diag_files[i].line_count  = 0;
    }
    diag_file_count    = 0;
    diag_last_file_idx = 0;
    diag_path          = "<input>";
    diag_source        = nullptr;
}

void diag_unregister_source(const char *source)
{
    if (source == nullptr)
    {
        return;
    }
    if (diag_source == source)
    {
        diag_source = nullptr;
        diag_path   = "<input>";
    }
    if (diag_file_count == 0)
    {
        return;
    }

    uptr  target = (uptr)source;
    usize lo     = 0;
    usize hi     = diag_file_count;
    while (lo < hi)
    {
        usize mid = lo + (hi - lo) / 2;
        if ((uptr)diag_files[mid].source < target)
        {
            lo = mid + 1;
        }
        else
        {
            hi = mid;
        }
    }

    if (lo >= diag_file_count || diag_files[lo].source != source)
    {
        return;
    }

    free(diag_files[lo].line_starts);
    if (lo + 1 < diag_file_count)
    {
        memmove(
            &diag_files[lo],
            &diag_files[lo + 1],
            (diag_file_count - lo - 1) * sizeof(DiagFile)
        );
    }
    diag_file_count--;
    if (diag_file_count == 0 || diag_last_file_idx == lo)
    {
        diag_last_file_idx = 0;
    }
    else if (diag_last_file_idx > lo)
    {
        diag_last_file_idx--;
    }
}

void diag_trap_begin(jmp_buf *env, DiagCapture *out)
{
    diag_recover_depth  = 0;
    diag_suppress_depth = 0;
    diag_trap_env       = env;
    diag_trap_out       = out;
    if (out != nullptr)
    {
        *out = (DiagCapture){};
    }
}

void diag_trap_end(void)
{
    diag_trap_env       = nullptr;
    diag_trap_out       = nullptr;
    diag_recover_depth  = 0;
    diag_suppress_depth = 0;
}

void diag_collect_begin(DiagList *out)
{
    diag_recover_depth  = 0;
    diag_suppress_depth = 0;
    diag_collect_out    = out;
    if (out != nullptr)
    {
        out->count     = 0;
        out->truncated = false;
    }
}

void diag_collect_end(void)
{
    diag_collect_out    = nullptr;
    diag_recover_depth  = 0;
    diag_suppress_depth = 0;
}

bool diag_is_collecting(void)
{
    return diag_collect_out != nullptr;
}

usize diag_error_count_get(void)
{
    return diag_err_count;
}

void diag_error_count_reset(void)
{
    diag_err_count = 0;
}

void diag_suppress_begin(void)
{
    diag_suppress_depth++;
}

void diag_suppress_end(void)
{
    if (diag_suppress_depth > 0)
    {
        diag_suppress_depth--;
    }
}

bool diag_is_suppressed(void)
{
    return diag_suppress_depth > 0;
}

bool diag_recover_push(jmp_buf *env)
{
    if (diag_recover_depth >= MAX_RECOVER_DEPTH)
    {
        return false;
    }
    diag_recover_stack[diag_recover_depth++] = (DiagRecoverFrame){
        .env            = env,
        .suppress_depth = diag_suppress_depth,
    };
    return true;
}

void diag_recover_pop(void)
{
    if (diag_recover_depth > 0)
    {
        diag_recover_depth--;
    }
}

static void diag_file_ensure_lines(DiagFile *df)
{
    if (df->line_starts != nullptr)
    {
        return;
    }

    u32   cap = 64;
    usize est = df->len / 32 + 16;
    if (est > (usize)cap)
    {
        cap = est > (usize)UINT32_MAX ? UINT32_MAX : (u32)est;
    }

    if ((usize)cap > USIZE_MAX_VAL / sizeof(u32))
    {
        return;
    }
    u32 *starts = (u32 *)malloc((usize)cap * sizeof(u32));
    if (starts == nullptr)
    {
        return;
    }

    u32 count       = 0;
    starts[count++] = 0;

    usize scan_len =
        df->len < (usize)UINT32_MAX ? df->len : (usize)(UINT32_MAX - 1);
    for (usize i = 0; i < scan_len; i++)
    {
        if (df->source[i] == '\n')
        {
            if (count >= cap)
            {
                if (cap == UINT32_MAX)
                {
                    free(starts);
                    return;
                }
                u32 new_cap = cap <= UINT32_MAX / 2 ? cap * 2 : UINT32_MAX;
                if ((usize)new_cap > USIZE_MAX_VAL / sizeof(u32))
                {
                    free(starts);
                    return;
                }
                u32 *grown =
                    (u32 *)realloc(starts, (usize)new_cap * sizeof(u32));
                if (grown == nullptr)
                {
                    free(starts);
                    return;
                }
                starts = grown;
                cap    = new_cap;
            }
            starts[count++] = (u32)(i + 1);
        }
    }

    df->line_starts = starts;
    df->line_count  = count;
}

void diag_set_source(const char *path, const char *source)
{
    const char *safe_path =
        (path != nullptr && path[0] != '\0') ? path : "<input>";
    diag_path   = safe_path;
    diag_source = source;

    if (source == nullptr)
    {
        return;
    }

    uptr  target = (uptr)source;
    usize lo     = 0;
    usize hi     = diag_file_count;
    while (lo < hi)
    {
        usize mid = lo + (hi - lo) / 2;
        if ((uptr)diag_files[mid].source < target)
        {
            lo = mid + 1;
        }
        else
        {
            hi = mid;
        }
    }

    if (lo < diag_file_count && diag_files[lo].source == source)
    {
        free(diag_files[lo].line_starts);
        diag_files[lo].path        = safe_path;
        diag_files[lo].len         = strlen(source);
        diag_files[lo].line_starts = nullptr;
        diag_files[lo].line_count  = 0;
        diag_last_file_idx         = lo;
        return;
    }

    if (diag_file_count >= diag_file_cap)
    {
        if (diag_file_cap > USIZE_MAX_VAL / 2)
        {
            return;
        }
        usize new_cap = diag_file_cap == 0 ? 64 : diag_file_cap * 2;
        if (new_cap > USIZE_MAX_VAL / sizeof(DiagFile))
        {
            return;
        }
        DiagFile *grown =
            (DiagFile *)realloc(diag_files, new_cap * sizeof(DiagFile));
        if (grown == nullptr)
        {
            return;
        }
        diag_files    = grown;
        diag_file_cap = new_cap;
    }

    if (lo < diag_file_count)
    {
        memmove(
            &diag_files[lo + 1],
            &diag_files[lo],
            (diag_file_count - lo) * sizeof(DiagFile)
        );
    }

    diag_files[lo] = (DiagFile){
        .path        = safe_path,
        .source      = source,
        .len         = strlen(source),
        .line_starts = nullptr,
        .line_count  = 0,
    };
    diag_file_count++;
    diag_last_file_idx = lo;
}

static DiagFile *find_span_file(Span sp)
{
    if (sp.loc == nullptr || diag_file_count == 0)
    {
        return nullptr;
    }

    uptr loc_addr = (uptr)sp.loc;

    // O(1) hot-path check for the most recently accessed file
    if (diag_last_file_idx < diag_file_count)
    {
        DiagFile *last = &diag_files[diag_last_file_idx];
        uptr      s    = (uptr)last->source;
        if (loc_addr >= s && loc_addr <= s + last->len)
        {
            return last;
        }
    }

    // O(log F) binary search on sorted source buffer addresses
    usize lo = 0;
    usize hi = diag_file_count;
    while (lo < hi)
    {
        usize mid = lo + (hi - lo) / 2;
        if ((uptr)diag_files[mid].source <= loc_addr)
        {
            lo = mid + 1;
        }
        else
        {
            hi = mid;
        }
    }

    if (lo > 0)
    {
        usize     idx = lo - 1;
        DiagFile *df  = &diag_files[idx];
        uptr      s   = (uptr)df->source;
        if (loc_addr >= s && loc_addr <= s + df->len)
        {
            diag_last_file_idx = idx;
            return df;
        }
    }

    return nullptr;
}

static bool find_span_source(
    Span         sp,
    DiagFile   **out_file,
    const char **out_path,
    const char **out_src,
    const char **out_end
)
{
    if (sp.loc == nullptr)
    {
        return false;
    }

    DiagFile *df = find_span_file(sp);
    if (df != nullptr)
    {
        if (out_file != nullptr)
        {
            *out_file = df;
        }
        *out_path = df->path;
        *out_src  = df->source;
        *out_end  = df->source + df->len;
        return true;
    }

    if (diag_source != nullptr)
    {
        const char *e = diag_source + strlen(diag_source);
        if ((uptr)sp.loc >= (uptr)diag_source && (uptr)sp.loc <= (uptr)e)
        {
            if (out_file != nullptr)
            {
                *out_file = nullptr;
            }
            *out_path = diag_path;
            *out_src  = diag_source;
            *out_end  = e;
            return true;
        }
    }

    return false;
}

Span span_make(const char *loc, u32 len)
{
    return (Span){ .loc = loc, .len = len };
}

Span span_join(Span start, Span end)
{
    if (start.loc == nullptr)
    {
        return end;
    }
    if (end.loc == nullptr || (uptr)end.loc < (uptr)start.loc)
    {
        return start;
    }

    DiagFile *start_df = find_span_file(start);
    DiagFile *end_df   = find_span_file(end);
    if (start_df == nullptr || start_df != end_df)
    {
        return start;
    }

    uptr start_lo = (uptr)start.loc;
    uptr start_hi = start_lo + (uptr)start.len;
    uptr end_hi   = (uptr)end.loc + (uptr)end.len;
    if (start_hi < start_lo || end_hi < (uptr)end.loc)
    {
        return start;
    }
    uptr hi = end_hi > start_hi ? end_hi : start_hi;
    if (hi < start_lo || (hi - start_lo) > (uptr)0x10000000ULL)
    {
        return start;
    }
    return (Span){ .loc = start.loc, .len = (u32)(hi - start_lo) };
}

static const char *stage_name(DiagStage stage)
{
    switch (stage)
    {
        case DIAG_LEX:
            return "LEX";
        case DIAG_PARSE:
            return "PARSE";
        case DIAG_SEMA:
            return "SEMA";
        case DIAG_TYPE:
            return "TYPE";
        case DIAG_CODEGEN:
            return "CODEGEN";
        case DIAG_BUILD:
            return "BUILD";
    }
    return "ERROR";
}

static u32 digit_count(u32 n)
{
    u32 d = 1;
    while (n >= 10)
    {
        n /= 10;
        d++;
    }
    return d;
}

static void print_spaces(u32 count)
{
    for (u32 i = 0; i < count; i++)
    {
        (void)fputc(' ', stderr);
    }
}

static void print_repeat(const char *glyph, u32 count)
{
    for (u32 i = 0; i < count; i++)
    {
        (void)fputs(glyph, stderr);
    }
}

static void print_rail_bar(u32 gutter_w, const char *dim, const char *reset)
{
    print_spaces(gutter_w + 1);
    (void)fprintf(stderr, "%s│%s ", dim, reset);
}

static bool has_valid_span(Span sp, const char *src, const char *src_end)
{
    return src != nullptr && sp.loc != nullptr && (uptr)sp.loc >= (uptr)src &&
           (uptr)sp.loc <= (uptr)src_end;
}

static u32 locate_line_linear(
    const char  *src,
    const char  *target,
    const char **out_start,
    const char **out_end
)
{
    const char *ls = target;
    while (ls > src && ls[-1] != '\n')
    {
        ls--;
    }

    const char *le = target;
    while (*le != '\0' && *le != '\n')
    {
        le++;
    }
    if (le > ls && le[-1] == '\r')
    {
        le--;
    }

    u32 line_num = 1;
    for (const char *p = src; p < ls; p++)
    {
        if (*p == '\n')
        {
            line_num++;
        }
    }

    *out_start = ls;
    *out_end   = le;
    return line_num;
}

static u32 locate_line_in_file(
    DiagFile    *df,
    const char  *src,
    const char  *target,
    const char **out_start,
    const char **out_end
)
{
    if (df == nullptr)
    {
        return locate_line_linear(src, target, out_start, out_end);
    }

    diag_file_ensure_lines(df);
    if (df->line_starts == nullptr || df->line_count == 0)
    {
        return locate_line_linear(src, target, out_start, out_end);
    }

    usize raw_off = target >= df->source ? (usize)(target - df->source) : 0;
    u32   off     = raw_off < (usize)UINT32_MAX ? (u32)raw_off : UINT32_MAX;

    u32 lo = 0;
    u32 hi = df->line_count;
    while (lo + 1 < hi)
    {
        u32 mid = lo + (hi - lo) / 2;
        if (df->line_starts[mid] <= off)
        {
            lo = mid;
        }
        else
        {
            hi = mid;
        }
    }

    const char *ls = df->source + df->line_starts[lo];
    const char *le = (lo + 1 < df->line_count)
                         ? (df->source + df->line_starts[lo + 1] - 1)
                         : (df->source + df->len);
    if (le > ls && le[-1] == '\r')
    {
        le--;
    }

    *out_start = ls;
    *out_end   = le;
    return lo + 1;
}

static bool find_line_bounds(
    DiagFile    *df,
    const char  *src,
    u32          target_line,
    const char **out_start,
    const char **out_end
)
{
    if (df != nullptr)
    {
        diag_file_ensure_lines(df);
        if (df->line_starts != nullptr && df->line_count > 0)
        {
            if (target_line == 0 || target_line > df->line_count)
            {
                return false;
            }
            u32         idx = target_line - 1;
            const char *ls  = df->source + df->line_starts[idx];
            const char *le  = (idx + 1 < df->line_count)
                                  ? (df->source + df->line_starts[idx + 1] - 1)
                                  : (df->source + df->len);
            if (le > ls && le[-1] == '\r')
            {
                le--;
            }
            *out_start = ls;
            *out_end   = le;
            return true;
        }
    }

    u32         cur = 1;
    const char *p   = src;

    while (*p != '\0' && cur < target_line)
    {
        if (*p == '\n')
        {
            cur++;
        }
        p++;
    }

    if (cur != target_line)
    {
        return false;
    }

    const char *le = p;
    while (*le != '\0' && *le != '\n')
    {
        le++;
    }
    if (le > p && le[-1] == '\r')
    {
        le--;
    }

    *out_start = p;
    *out_end   = le;
    return true;
}

static u32 count_total_lines(DiagFile *df, const char *src)
{
    if (df != nullptr)
    {
        diag_file_ensure_lines(df);
        if (df->line_starts != nullptr && df->line_count > 0)
        {
            return df->line_count;
        }
    }

    u32 lines = 1;
    for (const char *p = src; *p != '\0'; p++)
    {
        if (*p == '\n')
        {
            lines++;
        }
    }
    return lines;
}

// Decodes one UTF-8 scalar value from [p, end). Returns the byte length
// consumed (1..4). Invalid, truncated, overlong, surrogate, or > U+10FFFF
// sequences consume 1 byte and yield `*out_cp = 0xFFFD` with `*out_valid =
// false`.
static usize
utf8_decode_one(const char *p, const char *end, u32 *out_cp, bool *out_valid)
{
    usize         rem = (usize)(end - p);
    unsigned char b0  = (unsigned char)p[0];

    if (b0 < 0x80U)
    {
        *out_cp    = (u32)b0;
        *out_valid = true;
        return 1;
    }

    if (b0 >= 0xC2U && b0 <= 0xDFU && rem >= 2)
    {
        unsigned char b1 = (unsigned char)p[1];
        if ((b1 & 0xC0U) == 0x80U)
        {
            u32 cp = ((u32)(b0 & 0x1FU) << 6) | (u32)(b1 & 0x3FU);
            if (cp >= 0x80U)
            {
                *out_cp    = cp;
                *out_valid = true;
                return 2;
            }
        }
    }
    else if (b0 >= 0xE0U && b0 <= 0xEFU && rem >= 3)
    {
        unsigned char b1 = (unsigned char)p[1];
        unsigned char b2 = (unsigned char)p[2];
        if ((b1 & 0xC0U) == 0x80U && (b2 & 0xC0U) == 0x80U)
        {
            u32 cp = ((u32)(b0 & 0x0FU) << 12) | ((u32)(b1 & 0x3FU) << 6) |
                     (u32)(b2 & 0x3FU);
            if (cp >= 0x800U && !(cp >= 0xD800U && cp <= 0xDFFFU))
            {
                *out_cp    = cp;
                *out_valid = true;
                return 3;
            }
        }
    }
    else if (b0 >= 0xF0U && b0 <= 0xF4U && rem >= 4)
    {
        unsigned char b1 = (unsigned char)p[1];
        unsigned char b2 = (unsigned char)p[2];
        unsigned char b3 = (unsigned char)p[3];
        if ((b1 & 0xC0U) == 0x80U && (b2 & 0xC0U) == 0x80U &&
            (b3 & 0xC0U) == 0x80U)
        {
            u32 cp = ((u32)(b0 & 0x07U) << 18) | ((u32)(b1 & 0x3FU) << 12) |
                     ((u32)(b2 & 0x3FU) << 6) | (u32)(b3 & 0x3FU);
            if (cp >= 0x10000U && cp <= 0x10FFFFU)
            {
                *out_cp    = cp;
                *out_valid = true;
                return 4;
            }
        }
    }

    *out_cp    = 0xFFFDU;
    *out_valid = false;
    return 1;
}

static void print_sanitized(const char *s, bool allow_newline)
{
    if (s == nullptr)
    {
        return;
    }
    const char *end = s + strlen(s);
    for (const char *p = s; p < end;)
    {
        u32   cp    = 0;
        bool  valid = false;
        usize step  = utf8_decode_one(p, end, &cp, &valid);
        if (!valid)
        {
            (void)fprintf(stderr, "\\x%02x", (unsigned int)(unsigned char)*p);
        }
        else if (cp == '\n')
        {
            if (allow_newline)
            {
                (void)fputc('\n', stderr);
            }
            else
            {
                (void)fputs("\\n", stderr);
            }
        }
        else if (cp == '\t')
        {
            (void)fputc('\t', stderr);
        }
        else if (cp < 0x20U || cp == 0x7FU || (cp >= 0x80U && cp <= 0x9FU))
        {
            (void)fprintf(stderr, "\\x%02x", (unsigned int)cp);
        }
        else
        {
            (void)fwrite(p, 1, step, stderr);
        }
        p += step;
    }
}

static u32 byte_to_vis_col(
    const char *line_start,
    const char *line_end,
    const char *target
)
{
    if (target <= line_start)
    {
        return 0;
    }
    if (target > line_end)
    {
        target = line_end;
    }

    u32 col = 0;
    for (const char *p = line_start; p < target;)
    {
        u32   cp    = 0;
        bool  valid = false;
        usize step  = utf8_decode_one(p, line_end, &cp, &valid);
        if (valid && cp == '\t')
        {
            col += 4 - (col % 4);
        }
        else
        {
            col += 1;
        }
        p += step;
    }
    return col;
}

static u32 byte_to_utf16_col(
    const char *line_start,
    const char *line_end,
    const char *target
)
{
    if (target <= line_start)
    {
        return 0;
    }
    if (target > line_end)
    {
        target = line_end;
    }

    u32 col = 0;
    for (const char *p = line_start; p < target;)
    {
        u32   cp    = 0;
        bool  valid = false;
        usize step  = utf8_decode_one(p, line_end, &cp, &valid);
        col += (valid && cp > 0xFFFFU) ? 2U : 1U;
        p += step;
    }
    return col;
}

static void span_vis_range(
    Span        sp,
    const char *line_start,
    const char *line_end,
    u32        *out_col,
    u32        *out_len
)
{
    const char *s = sp.loc < line_start ? line_start : sp.loc;
    const char *e = line_end;
    if (sp.loc < line_end)
    {
        usize rem     = (usize)(line_end - sp.loc);
        usize clamped = (usize)sp.len < rem ? (usize)sp.len : rem;
        e             = sp.loc + clamped;
    }

    u32 c0 = byte_to_vis_col(line_start, line_end, s);
    u32 c1 = byte_to_vis_col(line_start, line_end, e);

    *out_col = c0;
    *out_len = (c1 > c0) ? (c1 - c0) : 1;
}

static void print_expanded_line(const char *line_start, const char *line_end)
{
    u32 col = 0;
    for (const char *p = line_start; p < line_end;)
    {
        u32   cp    = 0;
        bool  valid = false;
        usize step  = utf8_decode_one(p, line_end, &cp, &valid);
        if (!valid || cp < 0x20U || cp == 0x7FU || (cp >= 0x80U && cp <= 0x9FU))
        {
            (void)fputc('?', stderr);
            col += 1;
        }
        else if (cp == '\t')
        {
            u32 pad = 4 - (col % 4);
            print_spaces(pad);
            col += pad;
        }
        else
        {
            (void)fwrite(p, 1, step, stderr);
            col += 1;
        }
        p += step;
    }
}

static void render_line_annotations(
    const Diag *diag,
    u32         gutter_w,
    bool        has_pri,
    u32         pri_col,
    u32         pri_len,
    bool        has_sec,
    u32         sec_col,
    u32         sec_len,
    const char *bold,
    const char *red,
    const char *cyan,
    const char *dim,
    const char *reset
)
{
    if (!has_pri && !has_sec)
    {
        return;
    }

    if (has_pri && !has_sec)
    {
        print_rail_bar(gutter_w, dim, reset);
        print_spaces(pri_col);
        (void)fputs(bold, stderr);
        (void)fputs(red, stderr);
        print_repeat("^", pri_len);
        if (diag->primary_msg != nullptr && diag->primary_msg[0] != '\0')
        {
            (void)fputc(' ', stderr);
            print_sanitized(diag->primary_msg, false);
        }
        (void)fputs(reset, stderr);
        (void)fputc('\n', stderr);
        return;
    }

    if (has_sec && !has_pri)
    {
        u32 sec_mid = sec_col + (sec_len - 1) / 2;
        print_rail_bar(gutter_w, dim, reset);
        print_spaces(sec_col);
        (void)fputs(cyan, stderr);

        if (diag->secondary_msg != nullptr && diag->secondary_msg[0] != '\0')
        {
            u32 left  = sec_mid - sec_col;
            u32 right = (sec_col + sec_len) - (sec_mid + 1);
            print_repeat("─", left);
            (void)fputs("┬", stderr);
            print_repeat("─", right);
            (void)fputs(reset, stderr);
            (void)fputc('\n', stderr);

            print_rail_bar(gutter_w, dim, reset);
            print_spaces(sec_mid);
            (void)fputs(cyan, stderr);
            (void)fputs("╰── ", stderr);
            print_sanitized(diag->secondary_msg, false);
            (void)fputs(reset, stderr);
            (void)fputc('\n', stderr);
        }
        else
        {
            print_repeat("─", sec_len);
            (void)fputs(reset, stderr);
            (void)fputc('\n', stderr);
        }
        return;
    }

    // Both primary and secondary spans appear on the same line
    u32  sec_mid = sec_col + (sec_len - 1) / 2;
    bool has_smsg =
        diag->secondary_msg != nullptr && diag->secondary_msg[0] != '\0';
    bool has_pmsg =
        diag->primary_msg != nullptr && diag->primary_msg[0] != '\0';

    if (sec_col + sec_len <= pri_col)
    {
        u32 gap = pri_col - (sec_col + sec_len);
        print_rail_bar(gutter_w, dim, reset);
        print_spaces(sec_col);
        (void)fputs(cyan, stderr);
        if (has_smsg)
        {
            u32 left  = sec_mid - sec_col;
            u32 right = (sec_col + sec_len) - (sec_mid + 1);
            print_repeat("─", left);
            (void)fputs("┬", stderr);
            print_repeat("─", right);
        }
        else
        {
            print_repeat("─", sec_len);
        }
        (void)fputs(reset, stderr);

        print_spaces(gap);
        (void)fputs(bold, stderr);
        (void)fputs(red, stderr);
        print_repeat("^", pri_len);
        if (has_pmsg)
        {
            (void)fputc(' ', stderr);
            print_sanitized(diag->primary_msg, false);
        }
        (void)fputs(reset, stderr);
        (void)fputc('\n', stderr);

        if (has_smsg)
        {
            print_rail_bar(gutter_w, dim, reset);
            print_spaces(sec_mid);
            (void)fputs(cyan, stderr);
            (void)fputs("╰── ", stderr);
            print_sanitized(diag->secondary_msg, false);
            (void)fputs(reset, stderr);
            (void)fputc('\n', stderr);
        }
        return;
    }

    if (pri_col + pri_len <= sec_col)
    {
        // Emit primary on its own row so primary_msg stays attached to `^^^`.
        print_rail_bar(gutter_w, dim, reset);
        print_spaces(pri_col);
        (void)fputs(bold, stderr);
        (void)fputs(red, stderr);
        print_repeat("^", pri_len);
        if (has_pmsg)
        {
            (void)fputc(' ', stderr);
            print_sanitized(diag->primary_msg, false);
        }
        (void)fputs(reset, stderr);
        (void)fputc('\n', stderr);

        print_rail_bar(gutter_w, dim, reset);
        print_spaces(sec_col);
        (void)fputs(cyan, stderr);
        if (has_smsg)
        {
            u32 left  = sec_mid - sec_col;
            u32 right = (sec_col + sec_len) - (sec_mid + 1);
            print_repeat("─", left);
            (void)fputs("┬", stderr);
            print_repeat("─", right);
            (void)fputs(reset, stderr);
            (void)fputc('\n', stderr);

            print_rail_bar(gutter_w, dim, reset);
            print_spaces(sec_mid);
            (void)fputs(cyan, stderr);
            (void)fputs("╰── ", stderr);
            print_sanitized(diag->secondary_msg, false);
            (void)fputs(reset, stderr);
            (void)fputc('\n', stderr);
        }
        else
        {
            print_repeat("─", sec_len);
            (void)fputs(reset, stderr);
            (void)fputc('\n', stderr);
        }
        return;
    }

    // Overlapping spans fallback
    print_rail_bar(gutter_w, dim, reset);
    print_spaces(pri_col);
    (void)fputs(bold, stderr);
    (void)fputs(red, stderr);
    print_repeat("^", pri_len);
    if (has_pmsg)
    {
        (void)fputc(' ', stderr);
        print_sanitized(diag->primary_msg, false);
    }
    (void)fputs(reset, stderr);
    (void)fputc('\n', stderr);

    if (has_smsg)
    {
        print_rail_bar(gutter_w, dim, reset);
        print_spaces(sec_col);
        (void)fputs(cyan, stderr);
        (void)fputs("╰── ", stderr);
        print_sanitized(diag->secondary_msg, false);
        (void)fputs(reset, stderr);
        (void)fputc('\n', stderr);
    }
}

static void render_footer(
    const Diag *diag,
    u32         gutter_w,
    u32         default_fix_line,
    const char *bold,
    const char *red,
    const char *green,
    const char *yellow,
    const char *cyan,
    const char *dim,
    const char *reset
)
{
    bool has_found = diag->found != nullptr && diag->found[0] != '\0';
    bool has_exp   = diag->expected != nullptr && diag->expected[0] != '\0';
    bool has_note  = diag->note != nullptr && diag->note[0] != '\0';
    bool has_help  = diag->help != nullptr && diag->help[0] != '\0';
    bool has_fix   = diag->fix_text != nullptr && diag->fix_text[0] != '\0';

    u32 total = (u32)has_found + (u32)has_exp + (u32)has_note + (u32)has_help +
                (u32)has_fix;

    if (total == 0)
    {
        print_spaces(gutter_w + 1);
        (void)fprintf(stderr, "%s╰─%s\n", dim, reset);
        return;
    }

    print_spaces(gutter_w + 1);
    (void)fprintf(stderr, "%s│%s\n", dim, reset);

    u32 idx = 0;

    if (has_found)
    {
        bool        last = (++idx == total);
        const char *arm  = last ? "╰─" : "├─";
        print_spaces(gutter_w + 1);
        (void)fprintf(
            stderr,
            "%s%s%s %sfound:%s    %s",
            dim,
            arm,
            reset,
            bold,
            reset,
            red
        );
        print_sanitized(diag->found, false);
        (void)fprintf(stderr, "%s\n", reset);
    }

    if (has_exp)
    {
        bool        last = (++idx == total);
        const char *arm  = last ? "╰─" : "├─";
        print_spaces(gutter_w + 1);
        (void)fprintf(
            stderr,
            "%s%s%s %sexpected:%s %s",
            dim,
            arm,
            reset,
            bold,
            reset,
            green
        );
        print_sanitized(diag->expected, false);
        (void)fprintf(stderr, "%s\n", reset);
    }

    if (has_note)
    {
        bool        last = (++idx == total);
        const char *arm  = last ? "╰─" : "├─";
        print_spaces(gutter_w + 1);
        (
            void
        )fprintf(stderr, "%s%s%s %snote:%s     ", dim, arm, reset, cyan, reset);
        print_sanitized(diag->note, true);
        (void)fputc('\n', stderr);
    }

    if (has_help)
    {
        bool        last = (++idx == total);
        const char *arm  = last ? "╰─" : "├─";
        print_spaces(gutter_w + 1);
        (void)fprintf(
            stderr,
            "%s%s%s %s%shelp:%s     ",
            dim,
            arm,
            reset,
            bold,
            yellow,
            reset
        );
        print_sanitized(diag->help, true);
        (void)fputc('\n', stderr);
    }

    if (has_fix)
    {
        bool        last = (++idx == total);
        const char *arm  = last ? "╰─" : "├─";
        u32         fl = diag->fix_line > 0 ? diag->fix_line : default_fix_line;

        print_spaces(gutter_w + 1);
        (void)fprintf(
            stderr,
            "%s%s%s %s%sfix:%s\n",
            dim,
            arm,
            reset,
            bold,
            green,
            reset
        );

        print_spaces(gutter_w + 4);
        (
            void
        )fprintf(stderr, "%s%*u │%s %s", dim, (int)gutter_w, fl, reset, green);
        print_sanitized(diag->fix_text, true);
        (void)fprintf(stderr, "%s\n", reset);
    }
}

SpanLoc diag_locate_span(Span sp)
{
    DiagFile   *df      = nullptr;
    const char *path    = nullptr;
    const char *src     = nullptr;
    const char *src_end = nullptr;
    if (!find_span_source(sp, &df, &path, &src, &src_end) || src == nullptr)
    {
        return (SpanLoc){};
    }

    const char *ls      = nullptr;
    const char *le      = nullptr;
    u32         ln      = locate_line_in_file(df, src, sp.loc, &ls, &le);
    u32         c0      = byte_to_utf16_col(ls, le, sp.loc);
    usize       max_len = (usize)(src_end - sp.loc);
    usize       eff_len = (usize)sp.len <= max_len ? (usize)sp.len : max_len;
    const char *ep      = sp.loc + eff_len;

    u32 end_ln = ln;
    u32 c1     = 0;
    if (ep <= le)
    {
        c1 = byte_to_utf16_col(ls, le, ep);
    }
    else
    {
        const char *els = nullptr;
        const char *ele = nullptr;
        end_ln          = locate_line_in_file(df, src, ep, &els, &ele);
        c1              = byte_to_utf16_col(els, ele, ep);
    }

    u32 l0 = ln > 0 ? ln - 1 : 0;
    u32 l1 = end_ln > 0 ? end_ln - 1 : 0;
    if (l1 == l0 && c1 <= c0)
    {
        c1 = c0 + 1;
    }

    return (SpanLoc){
        .ok       = true,
        .path     = path != nullptr ? path : "<input>",
        .line     = l0,
        .col      = c0,
        .end_line = l1,
        .end_col  = c1,
    };
}

static void diag_fill_capture(const Diag *diag, DiagCapture *cap)
{
    *cap = (DiagCapture){
        .has_error = true,
        .stage     = diag->stage,
        .severity  = diag->severity != 0 ? diag->severity : DIAG_SEV_ERROR,
        .tags      = diag->tags,
    };

    const char *eff_code = diag_infer_code(diag);
    if (eff_code != nullptr && eff_code[0] != '\0')
    {
        (void)snprintf(cap->code, sizeof(cap->code), "%s", eff_code);
    }

    const char *title = "compilation failed";
    if (diag->title != nullptr && diag->title[0] != '\0')
    {
        title = diag->title;
    }
    else if (diag->primary_msg != nullptr && diag->primary_msg[0] != '\0')
    {
        title = diag->primary_msg;
    }

    (void)snprintf(cap->title, sizeof(cap->title), "%s", title);
    if (diag->primary_msg != nullptr && diag->primary_msg[0] != '\0')
    {
        (void)snprintf(
            cap->primary_msg,
            sizeof(cap->primary_msg),
            "%s",
            diag->primary_msg
        );
    }
    if (diag->found != nullptr && diag->found[0] != '\0')
    {
        (void)snprintf(cap->found, sizeof(cap->found), "%s", diag->found);
    }
    if (diag->expected != nullptr && diag->expected[0] != '\0')
    {
        (
            void
        )snprintf(cap->expected, sizeof(cap->expected), "%s", diag->expected);
    }
    if (diag->note != nullptr && diag->note[0] != '\0')
    {
        (void)snprintf(cap->note, sizeof(cap->note), "%s", diag->note);
    }
    if (diag->help != nullptr && diag->help[0] != '\0')
    {
        (void)snprintf(cap->help, sizeof(cap->help), "%s", diag->help);
    }

    usize pos = 0;
    int   n   = snprintf(
        cap->message,
        sizeof(cap->message),
        "[%s] %s",
        stage_name(diag->stage),
        title
    );
    if (n > 0)
    {
        pos = (usize)n < sizeof(cap->message) ? (usize)n
                                              : sizeof(cap->message) - 1;
    }
    if (diag->primary_msg != nullptr && diag->primary_msg[0] != '\0' &&
        strcmp(title, diag->primary_msg) != 0 && pos + 4 < sizeof(cap->message))
    {
        n = snprintf(
            cap->message + pos,
            sizeof(cap->message) - pos,
            ": %s",
            diag->primary_msg
        );
        if (n > 0)
        {
            pos += (usize)n;
            if (pos >= sizeof(cap->message))
            {
                pos = sizeof(cap->message) - 1;
            }
        }
    }
    if (diag->found != nullptr && diag->found[0] != '\0' &&
        pos + 16 < sizeof(cap->message))
    {
        n = snprintf(
            cap->message + pos,
            sizeof(cap->message) - pos,
            "\nfound: %s",
            diag->found
        );
        if (n > 0)
        {
            pos += (usize)n;
            if (pos >= sizeof(cap->message))
            {
                pos = sizeof(cap->message) - 1;
            }
        }
    }
    if (diag->expected != nullptr && diag->expected[0] != '\0' &&
        pos + 16 < sizeof(cap->message))
    {
        n = snprintf(
            cap->message + pos,
            sizeof(cap->message) - pos,
            "\nexpected: %s",
            diag->expected
        );
        if (n > 0)
        {
            pos += (usize)n;
            if (pos >= sizeof(cap->message))
            {
                pos = sizeof(cap->message) - 1;
            }
        }
    }
    if (diag->note != nullptr && diag->note[0] != '\0' &&
        pos + 16 < sizeof(cap->message))
    {
        n = snprintf(
            cap->message + pos,
            sizeof(cap->message) - pos,
            "\nnote: %s",
            diag->note
        );
        if (n > 0)
        {
            pos += (usize)n;
            if (pos >= sizeof(cap->message))
            {
                pos = sizeof(cap->message) - 1;
            }
        }
    }
    if (diag->help != nullptr && diag->help[0] != '\0' &&
        pos + 16 < sizeof(cap->message))
    {
        (void)snprintf(
            cap->message + pos,
            sizeof(cap->message) - pos,
            "\nhelp: %s",
            diag->help
        );
    }

    DiagFile   *df          = nullptr;
    const char *active_path = diag_path;
    const char *src         = nullptr;
    const char *src_end     = nullptr;
    bool        pri_ok =
        find_span_source(diag->primary, &df, &active_path, &src, &src_end);
    bool sec_promoted = false;
    Span active_pri   = diag->primary;
    if (!pri_ok && diag->secondary.len > 0)
    {
        pri_ok = find_span_source(
            diag->secondary,
            &df,
            &active_path,
            &src,
            &src_end
        );
        active_pri   = diag->secondary;
        sec_promoted = pri_ok;
    }

    if (active_path != nullptr)
    {
        (void)snprintf(cap->path, sizeof(cap->path), "%s", active_path);
    }

    if (pri_ok && src != nullptr)
    {
        const char *ls = nullptr;
        const char *le = nullptr;
        u32         ln = locate_line_in_file(df, src, active_pri.loc, &ls, &le);
        u32         c0 = byte_to_utf16_col(ls, le, active_pri.loc);
        usize       max_len = (usize)(src_end - active_pri.loc);
        usize       eff_len =
            (usize)active_pri.len <= max_len ? (usize)active_pri.len : max_len;
        const char *end_p = active_pri.loc + eff_len;

        u32 end_ln = ln;
        u32 c1     = 0;
        if (end_p <= le)
        {
            c1 = byte_to_utf16_col(ls, le, end_p);
        }
        else
        {
            const char *els = nullptr;
            const char *ele = nullptr;
            end_ln          = locate_line_in_file(df, src, end_p, &els, &ele);
            c1              = byte_to_utf16_col(els, ele, end_p);
        }

        u32 l0 = ln > 0 ? ln - 1 : 0;
        u32 l1 = end_ln > 0 ? end_ln - 1 : 0;
        if (l1 == l0 && c1 <= c0)
        {
            c1 = c0 + 1;
        }
        cap->has_span = true;
        cap->line     = l0;
        cap->col      = c0;
        cap->end_line = l1;
        cap->end_col  = c1;
    }

    if (!sec_promoted && diag->secondary.len > 0)
    {
        SpanLoc sloc = diag_locate_span(diag->secondary);
        if (sloc.ok)
        {
            cap->has_secondary = true;
            cap->sec_line      = sloc.line;
            cap->sec_col       = sloc.col;
            cap->sec_end_line  = sloc.end_line;
            cap->sec_end_col   = sloc.end_col;
            if (sloc.path != nullptr)
            {
                (void)snprintf(
                    cap->sec_path,
                    sizeof(cap->sec_path),
                    "%s",
                    sloc.path
                );
            }
            if (diag->secondary_msg != nullptr &&
                diag->secondary_msg[0] != '\0')
            {
                (void)snprintf(
                    cap->sec_message,
                    sizeof(cap->sec_message),
                    "%s",
                    diag->secondary_msg
                );
            }
        }
    }

    if (diag->fix_text != nullptr && diag->fix_text[0] != '\0')
    {
        cap->has_fix  = true;
        cap->fix_line = cap->line;
        if (diag->fix_line > 0)
        {
            cap->fix_line = diag->fix_line - 1;
        }
        else if (diag->fix_span.len > 0)
        {
            SpanLoc floc = diag_locate_span(diag->fix_span);
            if (floc.ok)
            {
                cap->fix_line = floc.line;
            }
        }
        (
            void
        )snprintf(cap->fix_text, sizeof(cap->fix_text), "%s", diag->fix_text);
    }
}

static void diag_record_in_list(const Diag *diag)
{
    if (diag_collect_out == nullptr)
    {
        return;
    }
    DiagCapture cap = {};
    diag_fill_capture(diag, &cap);
    for (usize i = 0; i < diag_collect_out->count; i++)
    {
        const DiagCapture *prev = &diag_collect_out->items[i];
        if (prev->line == cap.line && prev->col == cap.col &&
            strcmp(prev->path, cap.path) == 0 &&
            strcmp(prev->message, cap.message) == 0)
        {
            return;
        }
    }
    if (diag_collect_out->count >= MAX_DIAG_CAPTURES)
    {
        diag_collect_out->truncated = true;
        return;
    }
    if (diag_collect_out->count >= diag_collect_out->cap)
    {
        usize new_cap =
            diag_collect_out->cap == 0 ? 8 : diag_collect_out->cap * 2;
        if (new_cap > MAX_DIAG_CAPTURES)
        {
            new_cap = MAX_DIAG_CAPTURES;
        }
        DiagCapture *grown = (DiagCapture *)
            realloc(diag_collect_out->items, new_cap * sizeof(DiagCapture));
        if (grown == nullptr)
        {
            diag_collect_out->truncated = true;
            return;
        }
        diag_collect_out->items = grown;
        diag_collect_out->cap   = new_cap;
    }
    diag_collect_out->items[diag_collect_out->count++] = cap;
}

void diag_emit_soft(const Diag *diag)
{
    if (diag == nullptr || diag_collect_out == nullptr ||
        diag_suppress_depth > 0)
    {
        return;
    }
    diag_record_in_list(diag);
}

NORETURN void diag_emit(const Diag *diag)
{
    if (diag_suppress_depth > 0)
    {
        if (diag_recover_depth > 0)
        {
            DiagRecoverFrame frame = diag_recover_stack[--diag_recover_depth];
            diag_suppress_depth    = frame.suppress_depth;
            longjmp(*frame.env, 1);
        }
        if (diag_trap_env != nullptr)
        {
            jmp_buf *env        = diag_trap_env;
            diag_trap_env       = nullptr;
            diag_trap_out       = nullptr;
            diag_recover_depth  = 0;
            diag_suppress_depth = 0;
            longjmp(*env, 1);
        }
        exit(1);
    }

    diag_err_count++;

    if (diag_collect_out != nullptr)
    {
        diag_record_in_list(diag);
        if (diag_recover_depth > 0)
        {
            DiagRecoverFrame frame = diag_recover_stack[--diag_recover_depth];
            diag_suppress_depth    = frame.suppress_depth;
            longjmp(*frame.env, 1);
        }
        if (diag_trap_env != nullptr)
        {
            jmp_buf *env       = diag_trap_env;
            diag_trap_env      = nullptr;
            diag_trap_out      = nullptr;
            diag_recover_depth = 0;
            longjmp(*env, 1);
        }
        exit(1);
    }

    if (diag_trap_env != nullptr)
    {
        if (diag_trap_out != nullptr)
        {
            diag_fill_capture(diag, diag_trap_out);
        }

        jmp_buf *env       = diag_trap_env;
        diag_trap_env      = nullptr;
        diag_trap_out      = nullptr;
        diag_recover_depth = 0;
        longjmp(*env, 1);
    }

    {
        DiagCapture cap = {};
        diag_fill_capture(diag, &cap);
        for (usize di = 0; di < diag_stderr_dedup_count; di++)
        {
            const StderrDedupEntry *prev = &diag_stderr_dedup[di];
            if (prev->line == cap.line && prev->col == cap.col &&
                strncmp(prev->path, cap.path, sizeof(prev->path) - 1) == 0 &&
                strncmp(
                    prev->message,
                    cap.message,
                    sizeof(prev->message) - 1
                ) == 0)
            {
                if (diag_recover_depth > 0)
                {
                    DiagRecoverFrame frame =
                        diag_recover_stack[--diag_recover_depth];
                    diag_suppress_depth = frame.suppress_depth;
                    longjmp(*frame.env, 1);
                }
                exit(1);
            }
        }
        if (diag_stderr_dedup_count < MAX_STDERR_DEDUP)
        {
            StderrDedupEntry *slot =
                &diag_stderr_dedup[diag_stderr_dedup_count++];
            slot->line = cap.line;
            slot->col  = cap.col;
            (void)snprintf(slot->path, sizeof(slot->path), "%s", cap.path);
            (
                void
            )snprintf(slot->message, sizeof(slot->message), "%s", cap.message);
        }
    }

    bool        c      = term_has_color(STDERR_FILENO);
    const char *bold   = term_code(c, ANSI_BOLD);
    const char *red    = term_code(c, ANSI_RED);
    const char *green  = term_code(c, ANSI_GREEN);
    const char *yellow = term_code(c, ANSI_YELLOW);
    const char *cyan   = term_code(c, ANSI_CYAN);
    const char *dim    = term_code(c, ANSI_DIM);
    const char *reset  = term_code(c, ANSI_RESET);

    const char *title = "compilation failed";
    if (diag->title != nullptr && diag->title[0] != '\0')
    {
        title = diag->title;
    }
    else if (diag->primary_msg != nullptr && diag->primary_msg[0] != '\0')
    {
        title = diag->primary_msg;
    }

    (void)fprintf(
        stderr,
        "%s%serror[%s]%s%s: ",
        bold,
        red,
        stage_name(diag->stage),
        reset,
        bold
    );
    print_sanitized(title, false);
    (void)fprintf(stderr, "%s\n", reset);

    DiagFile   *df          = nullptr;
    const char *active_path = diag_path;
    const char *src         = nullptr;
    const char *src_end     = nullptr;

    bool pri_ok =
        find_span_source(diag->primary, &df, &active_path, &src, &src_end);
    bool        sec_ok         = false;
    bool        sec_cross_file = false;
    DiagFile   *sec_df         = nullptr;
    const char *sec_path       = nullptr;
    const char *sec_src        = nullptr;
    const char *sec_src_end    = nullptr;

    if (pri_ok)
    {
        sec_ok = diag->secondary.len > 0 &&
                 has_valid_span(diag->secondary, src, src_end);
        if (!sec_ok && diag->secondary.len > 0)
        {
            sec_cross_file = find_span_source(
                diag->secondary,
                &sec_df,
                &sec_path,
                &sec_src,
                &sec_src_end
            );
        }
    }
    else if (diag->secondary.len > 0)
    {
        sec_ok = find_span_source(
            diag->secondary,
            &df,
            &active_path,
            &src,
            &src_end
        );
    }

    if (!pri_ok && !sec_ok)
    {
        render_footer(diag, 1, 1, bold, red, green, yellow, cyan, dim, reset);
        if (diag_recover_depth > 0)
        {
            DiagRecoverFrame frame = diag_recover_stack[--diag_recover_depth];
            diag_suppress_depth    = frame.suppress_depth;
            longjmp(*frame.env, 1);
        }
        exit(1);
    }

    Span active_pri = pri_ok ? diag->primary : diag->secondary;

    const char *pri_ls = nullptr;
    const char *pri_le = nullptr;
    u32         pri_line =
        locate_line_in_file(df, src, active_pri.loc, &pri_ls, &pri_le);
    u32 pri_col = 0;
    u32 pri_len = 1;
    span_vis_range(active_pri, pri_ls, pri_le, &pri_col, &pri_len);

    const char *sec_ls   = nullptr;
    const char *sec_le   = nullptr;
    u32         sec_line = pri_line;
    u32         sec_col  = 0;
    u32         sec_len  = 0;

    if (sec_ok)
    {
        sec_line =
            locate_line_in_file(df, src, diag->secondary.loc, &sec_ls, &sec_le);
        span_vis_range(diag->secondary, sec_ls, sec_le, &sec_col, &sec_len);
    }

    u32 total_lines = count_total_lines(df, src);
    u32 first_line  = (sec_ok && sec_line < pri_line) ? sec_line : pri_line;
    u32 last_line   = (sec_ok && sec_line > pri_line) ? sec_line : pri_line;

    u32 ctx_start = (first_line > 1) ? (first_line - 1) : 1;
    u32 ctx_end   = (last_line < total_lines) ? (last_line + 1) : total_lines;

    u32 default_fix_line = pri_line;
    if (diag->fix_line == 0 && diag->fix_span.len > 0 &&
        has_valid_span(diag->fix_span, src, src_end))
    {
        const char *fls = nullptr;
        const char *fle = nullptr;
        default_fix_line =
            locate_line_in_file(df, src, diag->fix_span.loc, &fls, &fle);
    }

    u32 max_line = ctx_end;
    if (diag->fix_line > max_line)
    {
        max_line = diag->fix_line;
    }
    if (default_fix_line > max_line)
    {
        max_line = default_fix_line;
    }

    u32 gutter_w = digit_count(max_line);

    print_spaces(gutter_w + 1);
    (void)fprintf(stderr, "%s╭─[%s %s", dim, reset, bold);
    print_sanitized(active_path, false);
    (void)fprintf(
        stderr,
        ":%u:%u%s %s]%s\n",
        pri_line,
        pri_col + 1,
        reset,
        dim,
        reset
    );

    print_spaces(gutter_w + 1);
    (void)fprintf(stderr, "%s│%s\n", dim, reset);

    bool elide_gap = (last_line - first_line) > 8;

    for (u32 ln = ctx_start; ln <= ctx_end; ln++)
    {
        if (elide_gap && ln == first_line + 2)
        {
            print_spaces(gutter_w + 1);
            (void)fprintf(stderr, "%s┆%s\n", dim, reset);
            ln = last_line - 2;
            continue;
        }

        const char *ls = nullptr;
        const char *le = nullptr;
        if (!find_line_bounds(df, src, ln, &ls, &le))
        {
            continue;
        }

        bool is_pri_line = pri_ok && (ln == pri_line);
        bool is_sec_line = sec_ok && (ln == sec_line);

        (void)fprintf(
            stderr,
            "%s%*u │%s ",
            (is_pri_line || is_sec_line) ? bold : dim,
            (int)gutter_w,
            ln,
            reset
        );
        print_expanded_line(ls, le);
        (void)fputc('\n', stderr);

        render_line_annotations(
            diag,
            gutter_w,
            is_pri_line,
            pri_col,
            pri_len,
            is_sec_line,
            sec_col,
            sec_len,
            bold,
            red,
            cyan,
            dim,
            reset
        );
    }

    if (sec_cross_file)
    {
        const char *xsec_ls   = nullptr;
        const char *xsec_le   = nullptr;
        u32         xsec_line = locate_line_in_file(
            sec_df,
            sec_src,
            diag->secondary.loc,
            &xsec_ls,
            &xsec_le
        );
        u32 xsec_col = 0;
        u32 xsec_len = 1;
        span_vis_range(diag->secondary, xsec_ls, xsec_le, &xsec_col, &xsec_len);

        u32 xgutter_w = digit_count(xsec_line);
        if (xgutter_w < gutter_w)
        {
            xgutter_w = gutter_w;
        }

        print_spaces(xgutter_w + 1);
        (void)fprintf(stderr, "%s├─[%s %s", dim, reset, bold);
        print_sanitized(sec_path, false);
        (void)fprintf(
            stderr,
            ":%u:%u%s %s]%s\n",
            xsec_line,
            xsec_col + 1,
            reset,
            dim,
            reset
        );

        const char *xls = nullptr;
        const char *xle = nullptr;
        if (find_line_bounds(sec_df, sec_src, xsec_line, &xls, &xle))
        {
            (void)fprintf(
                stderr,
                "%s%*u │%s ",
                bold,
                (int)xgutter_w,
                xsec_line,
                reset
            );
            print_expanded_line(xls, xle);
            (void)fputc('\n', stderr);

            render_line_annotations(
                diag,
                xgutter_w,
                false,
                0,
                0,
                true,
                xsec_col,
                xsec_len,
                bold,
                red,
                cyan,
                dim,
                reset
            );
        }
    }

    render_footer(
        diag,
        gutter_w,
        default_fix_line,
        bold,
        red,
        green,
        yellow,
        cyan,
        dim,
        reset
    );
    if (diag_recover_depth > 0)
    {
        DiagRecoverFrame frame = diag_recover_stack[--diag_recover_depth];
        diag_suppress_depth    = frame.suppress_depth;
        longjmp(*frame.env, 1);
    }
    exit(1);
}

NORETURN void diag_error(DiagStage stage, Span span, const char *fmt, ...)
{
    char    buf[512] = {};
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    Diag d = {
        .stage       = stage,
        .primary     = span,
        .primary_msg = buf,
    };
    diag_emit(&d);
}

NORETURN void diag_fatal(DiagStage stage, const char *fmt, ...)
{
    char    buf[512] = {};
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    Diag d = {
        .stage       = stage,
        .primary_msg = buf,
    };
    diag_emit(&d);
}

u32 diag_edit_distance(Str a, Str b, u32 max_dist)
{
    enum
    {
        MAX_WORD = 64
    };

    u32 fail_dist = max_dist == UINT32_MAX ? UINT32_MAX : max_dist + 1U;
    if (a.ptr == nullptr || b.ptr == nullptr || a.len == 0 || b.len == 0 ||
        a.len > MAX_WORD || b.len > MAX_WORD)
    {
        return fail_dist;
    }

    usize diff = a.len > b.len ? a.len - b.len : b.len - a.len;
    if (diff > (usize)max_dist)
    {
        return fail_dist;
    }

    u32 prev[MAX_WORD + 1] = {};
    u32 curr[MAX_WORD + 1] = {};

    for (usize j = 0; j <= b.len; j++)
    {
        prev[j] = (u32)j;
    }

    for (usize i = 1; i <= a.len; i++)
    {
        curr[0]     = (u32)i;
        u32 row_min = curr[0];
        int ca      = tolower((unsigned char)a.ptr[i - 1]);

        for (usize j = 1; j <= b.len; j++)
        {
            int cb   = tolower((unsigned char)b.ptr[j - 1]);
            u32 cost = (ca == cb) ? 0U : 1U;
            u32 del  = prev[j] + 1U;
            u32 ins  = curr[j - 1] + 1U;
            u32 sub  = prev[j - 1] + cost;
            u32 best = del < ins ? del : ins;
            if (sub < best)
            {
                best = sub;
            }
            curr[j] = best;
            if (best < row_min)
            {
                row_min = best;
            }
        }

        if (row_min > max_dist)
        {
            return fail_dist;
        }
        memcpy(prev, curr, (b.len + 1) * sizeof(u32));
    }

    return prev[b.len] > max_dist ? fail_dist : prev[b.len];
}

const char *diag_find_closest_cstr(
    Str                needle,
    const char *const *candidates,
    usize              count,
    u32                max_dist
)
{
    if (needle.len == 0 || needle.ptr == nullptr || candidates == nullptr ||
        count == 0)
    {
        return nullptr;
    }

    u32 eff_max = needle.len <= 2 ? 1U : max_dist;
    if (eff_max == UINT32_MAX)
    {
        eff_max = UINT32_MAX - 1U;
    }
    const char *best      = nullptr;
    u32         best_dist = eff_max + 1U;

    for (usize i = 0; i < count; i++)
    {
        if (candidates[i] == nullptr)
        {
            continue;
        }
        Str cand = { .ptr = candidates[i], .len = strlen(candidates[i]) };
        u32 d    = diag_edit_distance(needle, cand, eff_max);
        if (d < best_dist)
        {
            best_dist = d;
            best      = candidates[i];
        }
    }

    return best;
}

const char *diag_stage_str(DiagStage stage)
{
    return stage_name(stage);
}

const char *diag_severity_str(DiagSeverity sev)
{
    switch (sev)
    {
        case DIAG_SEV_WARN:
            return "warning";
        case DIAG_SEV_INFO:
            return "info";
        case DIAG_SEV_HINT:
            return "hint";
        case DIAG_SEV_ERROR:
        default:
            return "error";
    }
}

void diag_write_json_str_n(FILE *out, const char *s, usize len)
{
    (void)fputc('"', out);
    if (s != nullptr)
    {
        const unsigned char *p = (const unsigned char *)s;
        usize                i = 0;
        while (i < len)
        {
            unsigned char ch = p[i];
            switch (ch)
            {
                case '"':
                    (void)fputs("\\\"", out);
                    i++;
                    break;
                case '\\':
                    (void)fputs("\\\\", out);
                    i++;
                    break;
                case '\b':
                    (void)fputs("\\b", out);
                    i++;
                    break;
                case '\f':
                    (void)fputs("\\f", out);
                    i++;
                    break;
                case '\n':
                    (void)fputs("\\n", out);
                    i++;
                    break;
                case '\r':
                    (void)fputs("\\r", out);
                    i++;
                    break;
                case '\t':
                    (void)fputs("\\t", out);
                    i++;
                    break;
                default:
                    if (ch < 0x20U || ch == 0x7FU)
                    {
                        (void)fprintf(out, "\\u%04x", (unsigned int)ch);
                        i++;
                    }
                    else if (ch < 0x80U)
                    {
                        (void)fputc((int)ch, out);
                        i++;
                    }
                    else
                    {
                        usize seq_len = 0;
                        if ((ch & 0xE0U) == 0xC0U && i + 1 < len &&
                            ch >= 0xC2U && (p[i + 1] & 0xC0U) == 0x80U)
                        {
                            seq_len = 2;
                        }
                        else if ((ch & 0xF0U) == 0xE0U && i + 2 < len &&
                                 (p[i + 1] & 0xC0U) == 0x80U &&
                                 (p[i + 2] & 0xC0U) == 0x80U &&
                                 !(ch == 0xE0U && p[i + 1] < 0xA0U) &&
                                 !(ch == 0xEDU && p[i + 1] >= 0xA0U))
                        {
                            seq_len = 3;
                        }
                        else if ((ch & 0xF8U) == 0xF0U && i + 3 < len &&
                                 ch <= 0xF4U && (p[i + 1] & 0xC0U) == 0x80U &&
                                 (p[i + 2] & 0xC0U) == 0x80U &&
                                 (p[i + 3] & 0xC0U) == 0x80U &&
                                 !(ch == 0xF0U && p[i + 1] < 0x90U) &&
                                 !(ch == 0xF4U && p[i + 1] >= 0x90U))
                        {
                            seq_len = 4;
                        }
                        if (seq_len > 0)
                        {
                            (void)fwrite(p + i, 1, seq_len, out);
                            i += seq_len;
                        }
                        else
                        {
                            (void)fprintf(out, "\\u%04x", (unsigned int)ch);
                            i++;
                        }
                    }
                    break;
            }
        }
    }
    (void)fputc('"', out);
}

void diag_write_json_str(FILE *out, const char *s)
{
    diag_write_json_str_n(out, s, s != nullptr ? strlen(s) : 0);
}

void diag_print_json_items(FILE *out, const DiagList *list)
{
    (void)fputc('[', out);
    if (list != nullptr)
    {
        for (usize i = 0; i < list->count; i++)
        {
            const DiagCapture *cap = &list->items[i];
            if (i > 0)
            {
                (void)fputc(',', out);
            }
            (void)fputs("{\"stage\":", out);
            diag_write_json_str(out, diag_stage_str(cap->stage));
            (void)fputs(",\"severity\":", out);
            diag_write_json_str(out, diag_severity_str(cap->severity));
            if (cap->code[0] != '\0')
            {
                (void)fputs(",\"code\":", out);
                diag_write_json_str(out, cap->code);
            }
            (void)fputs(",\"path\":", out);
            diag_write_json_str(out, cap->path);
            u32 l1  = cap->has_span ? (cap->line + 1U) : 0U;
            u32 c1  = cap->has_span ? (cap->col + 1U) : 0U;
            u32 el1 = cap->has_span ? (cap->end_line + 1U) : 0U;
            u32 ec1 = cap->has_span ? (cap->end_col + 1U) : 0U;
            (void)fprintf(
                out,
                ",\"line\":%u,\"col\":%u,\"end_line\":%u,\"end_col\":%u",
                l1,
                c1,
                el1,
                ec1
            );
            (void)fputs(",\"title\":", out);
            diag_write_json_str(out, cap->title);
            (void)fputs(",\"message\":", out);
            diag_write_json_str(out, cap->message);
            if (cap->primary_msg[0] != '\0')
            {
                (void)fputs(",\"primary_message\":", out);
                diag_write_json_str(out, cap->primary_msg);
            }
            if (cap->found[0] != '\0')
            {
                (void)fputs(",\"found\":", out);
                diag_write_json_str(out, cap->found);
            }
            if (cap->expected[0] != '\0')
            {
                (void)fputs(",\"expected\":", out);
                diag_write_json_str(out, cap->expected);
            }
            if (cap->note[0] != '\0')
            {
                (void)fputs(",\"note\":", out);
                diag_write_json_str(out, cap->note);
            }
            if (cap->help[0] != '\0')
            {
                (void)fputs(",\"help\":", out);
                diag_write_json_str(out, cap->help);
            }
            if (cap->has_fix)
            {
                u32 fl1 = (cap->has_span || cap->fix_line > 0U)
                              ? (cap->fix_line + 1U)
                              : 0U;
                (void)fprintf(out, ",\"fix_line\":%u", fl1);
                (void)fputs(",\"fix_text\":", out);
                diag_write_json_str(out, cap->fix_text);
                (void)fputs(",\"edits\":[{\"path\":", out);
                diag_write_json_str(out, cap->path);
                (void)fprintf(
                    out,
                    ",\"start_line\":%u,\"start_col\":1,\"end_line\":%u,\"end_"
                    "col\":1,\"new_text\":",
                    fl1,
                    fl1
                );
                diag_write_json_str(out, cap->fix_text);
                (void)fputs("}]", out);
            }
            if (cap->has_secondary)
            {
                (void)fputs(",\"secondary\":{\"path\":", out);
                diag_write_json_str(out, cap->sec_path);
                (void)fprintf(
                    out,
                    ",\"line\":%u,\"col\":%u,\"end_line\":%u,\"end_col\":%u",
                    cap->sec_line + 1U,
                    cap->sec_col + 1U,
                    cap->sec_end_line + 1U,
                    cap->sec_end_col + 1U
                );
                if (cap->sec_message[0] != '\0')
                {
                    (void)fputs(",\"message\":", out);
                    diag_write_json_str(out, cap->sec_message);
                }
                (void)fputc('}', out);
            }
            (void)fputc('}', out);
        }
    }
    (void)fputc(']', out);
}

void diag_print_json_list(
    FILE           *out,
    const char     *command,
    const char     *file,
    const DiagList *list,
    bool            ok
)
{
    usize err_cnt  = 0;
    usize warn_cnt = 0;
    if (list != nullptr)
    {
        for (usize i = 0; i < list->count; i++)
        {
            if (list->items[i].severity == DIAG_SEV_WARN)
            {
                warn_cnt++;
            }
            else if (list->items[i].severity == DIAG_SEV_ERROR ||
                     list->items[i].severity == 0)
            {
                err_cnt++;
            }
        }
    }
    (void)fputs("{\"schema_version\":1,\"version\":", out);
    diag_write_json_str(out, TINOC_VERSION);
    (void)fputs(",\"command\":", out);
    diag_write_json_str(out, command != nullptr ? command : "check");
    (void)fprintf(out, ",\"ok\":%s,\"file\":", ok ? "true" : "false");
    diag_write_json_str(out, file != nullptr ? file : "");
    (void)fprintf(
        out,
        ",\"error_count\":%zu,\"warning_count\":%zu,\"truncated\":%s,"
        "\"diagnostics\":",
        err_cnt,
        warn_cnt,
        (list != nullptr && list->truncated) ? "true" : "false"
    );
    diag_print_json_items(out, list);
    (void)fputs("}\n", out);
}
