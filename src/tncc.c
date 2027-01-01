// tncc.c — Parses and schema-validates `tinoc.tncc` manifests and
// `tinoc.lock` files, with typo suggestions for unknown keys.

#ifndef TINOC_UNITY_BUILD
#include "tncc.h"
#include "diag.h"
#include "map.h"
#endif

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

constexpr usize TNCC_MAX_FILE_SIZE = 16ULL * 1024ULL * 1024ULL;

typedef enum
{
    TNCC_V_NULL = 0,
    TNCC_V_BOOL,
    TNCC_V_INT,
    TNCC_V_FLOAT,
    TNCC_V_STR,
    TNCC_V_ARR,
    TNCC_V_OBJ,
} TnccValKind;

typedef struct TnccVal   TnccVal;
typedef struct TnccField TnccField;
typedef struct TnccItem  TnccItem;

struct TnccField
{
    Str        key;
    Span       key_span;
    TnccVal   *val;
    TnccField *next;
};

struct TnccItem
{
    TnccVal  *val;
    TnccItem *next;
};

struct TnccVal
{
    TnccValKind kind;
    Span        span;
    bool        bval;
    i64         ival;
    double      fval;
    Str         sval;
    TnccItem   *items;
    TnccField  *fields;
};

typedef struct
{
    Arena      *arena;
    const char *file_label;
    const char *src;
    const char *p;
    const char *end;
} TnccParser;

static const char *tncc_file(const TnccParser *tp)
{
    return tp->file_label != nullptr ? tp->file_label : "tinoc.tncc";
}

static bool tncc_file_exists(const char *path)
{
    struct stat st = {};
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static bool tncc_is_ident_start(char c)
{
    return isalpha((unsigned char)c) || c == '_';
}

static bool tncc_is_ident_char(char c)
{
    return isalnum((unsigned char)c) || c == '_';
}

NORETURN static void tncc_parse_err(
    const TnccParser *tp,
    const char       *msg,
    Span              primary,
    const char       *primary_msg
)
{
    char title_buf[160] = {};
    (
        void
    )snprintf(title_buf, sizeof(title_buf), "%s in %s", msg, tncc_file(tp));
    Diag d = {
        .stage       = DIAG_PARSE,
        .title       = title_buf,
        .primary     = primary,
        .primary_msg = primary_msg,
    };
    diag_emit(&d);
}

static void tncc_skip_ws_and_comments(TnccParser *tp)
{
    while (tp->p < tp->end)
    {
        char ch = *tp->p;
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n')
        {
            tp->p++;
            continue;
        }
        if (ch == '/' && tp->p + 1 < tp->end && tp->p[1] == '/')
        {
            tp->p += 2;
            while (tp->p < tp->end && *tp->p != '\n')
            {
                tp->p++;
            }
            continue;
        }
        if (ch == '/' && tp->p + 1 < tp->end && tp->p[1] == '*')
        {
            const char *start = tp->p;
            tp->p += 2;
            bool closed = false;
            while (tp->p + 1 < tp->end)
            {
                if (tp->p[0] == '*' && tp->p[1] == '/')
                {
                    tp->p += 2;
                    closed = true;
                    break;
                }
                tp->p++;
            }
            if (!closed)
            {
                tncc_parse_err(
                    tp,
                    "unterminated block comment",
                    span_make(start, 2),
                    "comment starts here"
                );
            }
            continue;
        }
        break;
    }
}

static Span tncc_cur_span(const TnccParser *tp)
{
    if (tp->p < tp->end)
    {
        return span_make(tp->p, 1);
    }
    return tp->end > tp->src ? span_make(tp->end - 1, 1)
                             : span_make(tp->src, 0);
}

static Str tncc_parse_string(TnccParser *tp, Span *out_span)
{
    const char *start = tp->p;
    if (tp->p >= tp->end || *tp->p != '"')
    {
        tncc_parse_err(
            tp,
            "expected string literal",
            tncc_cur_span(tp),
            "expected '\"'"
        );
    }
    tp->p++;

    StrBuilder sb = sb_init(tp->arena);
    while (tp->p < tp->end && *tp->p != '"')
    {
        char ch = *tp->p++;
        if (ch == '\n')
        {
            tncc_parse_err(
                tp,
                "unterminated string literal",
                span_make(start, (u32)(tp->p - start)),
                "string is not closed before end of line"
            );
        }
        if ((unsigned char)ch < 0x20)
        {
            tncc_parse_err(
                tp,
                "invalid control character in string literal",
                span_make(tp->p - 1, 1),
                "raw control characters and NUL bytes are not allowed in "
                "strings"
            );
        }
        if (ch != '\\')
        {
            sb_append_char(&sb, ch);
            continue;
        }
        if (tp->p >= tp->end)
        {
            break;
        }
        const char *esc_start = tp->p - 1;
        char        esc       = *tp->p++;
        switch (esc)
        {
            case '"':
                sb_append_char(&sb, '"');
                break;
            case '\\':
                sb_append_char(&sb, '\\');
                break;
            case '/':
                sb_append_char(&sb, '/');
                break;
            case 'b':
                sb_append_char(&sb, '\b');
                break;
            case 'f':
                sb_append_char(&sb, '\f');
                break;
            case 'n':
                sb_append_char(&sb, '\n');
                break;
            case 'r':
                sb_append_char(&sb, '\r');
                break;
            case 't':
                sb_append_char(&sb, '\t');
                break;
            case 'u':
                {
                    if (tp->end - tp->p < 4)
                    {
                        tncc_parse_err(
                            tp,
                            "incomplete unicode escape",
                            span_make(esc_start, (u32)(tp->end - esc_start)),
                            "expected 4 hex digits after '\\u'"
                        );
                    }
                    u32 cp = 0;
                    for (int i = 0; i < 4; i++)
                    {
                        char h = tp->p[i];
                        u32  d = 0;
                        if (h >= '0' && h <= '9')
                        {
                            d = (u32)(h - '0');
                        }
                        else if (h >= 'a' && h <= 'f')
                        {
                            d = (u32)(h - 'a' + 10);
                        }
                        else if (h >= 'A' && h <= 'F')
                        {
                            d = (u32)(h - 'A' + 10);
                        }
                        else
                        {
                            tncc_parse_err(
                                tp,
                                "invalid unicode escape",
                                span_make(esc_start, 6),
                                "expected hexadecimal digit in '\\uXXXX'"
                            );
                        }
                        cp = (cp << 4) | d;
                    }
                    tp->p += 4;
                    if (cp == 0)
                    {
                        tncc_parse_err(
                            tp,
                            "embedded NUL escape",
                            span_make(esc_start, 6),
                            "NUL byte '\\u0000' is not allowed in strings"
                        );
                    }
                    if (cp >= 0xD800 && cp <= 0xDBFF)
                    {
                        bool paired = false;
                        if (tp->end - tp->p >= 6 && tp->p[0] == '\\' &&
                            tp->p[1] == 'u')
                        {
                            u32  lo     = 0;
                            bool hex_ok = true;
                            for (int i = 0; i < 4; i++)
                            {
                                char h = tp->p[2 + i];
                                u32  d = 0;
                                if (h >= '0' && h <= '9')
                                {
                                    d = (u32)(h - '0');
                                }
                                else if (h >= 'a' && h <= 'f')
                                {
                                    d = (u32)(h - 'a' + 10);
                                }
                                else if (h >= 'A' && h <= 'F')
                                {
                                    d = (u32)(h - 'A' + 10);
                                }
                                else
                                {
                                    hex_ok = false;
                                    break;
                                }
                                lo = (lo << 4) | d;
                            }
                            if (hex_ok && lo >= 0xDC00 && lo <= 0xDFFF)
                            {
                                tp->p += 6;
                                cp = 0x10000U + ((cp - 0xD800U) << 10) +
                                     (lo - 0xDC00U);
                                paired = true;
                            }
                        }
                        if (!paired)
                        {
                            tncc_parse_err(
                                tp,
                                "invalid unicode surrogate",
                                span_make(esc_start, 6),
                                "unpaired UTF-16 surrogate code point is not "
                                "allowed"
                            );
                        }
                    }
                    else if (cp >= 0xDC00 && cp <= 0xDFFF)
                    {
                        tncc_parse_err(
                            tp,
                            "invalid unicode surrogate",
                            span_make(esc_start, 6),
                            "unpaired UTF-16 surrogate code point is not "
                            "allowed"
                        );
                    }
                    if (cp <= 0x7F)
                    {
                        sb_append_char(&sb, (char)cp);
                    }
                    else if (cp <= 0x7FF)
                    {
                        sb_append_char(&sb, (char)(0xC0U | (cp >> 6)));
                        sb_append_char(&sb, (char)(0x80U | (cp & 0x3FU)));
                    }
                    else if (cp <= 0xFFFF)
                    {
                        sb_append_char(&sb, (char)(0xE0U | (cp >> 12)));
                        sb_append_char(
                            &sb,
                            (char)(0x80U | ((cp >> 6) & 0x3FU))
                        );
                        sb_append_char(&sb, (char)(0x80U | (cp & 0x3FU)));
                    }
                    else
                    {
                        sb_append_char(&sb, (char)(0xF0U | (cp >> 18)));
                        sb_append_char(
                            &sb,
                            (char)(0x80U | ((cp >> 12) & 0x3FU))
                        );
                        sb_append_char(
                            &sb,
                            (char)(0x80U | ((cp >> 6) & 0x3FU))
                        );
                        sb_append_char(&sb, (char)(0x80U | (cp & 0x3FU)));
                    }
                    break;
                }
            default:
                {
                    tncc_parse_err(
                        tp,
                        "invalid escape sequence",
                        span_make(esc_start, 2),
                        esc == '0' ? "embedded NUL escape '\\0' is not allowed "
                                     "in strings"
                                   : "unknown escape sequence"
                    );
                }
        }
    }

    if (tp->p >= tp->end || *tp->p != '"')
    {
        tncc_parse_err(
            tp,
            "unterminated string literal",
            span_make(start, 1),
            "missing closing '\"'"
        );
    }
    tp->p++;
    if (out_span != nullptr)
    {
        *out_span = span_make(start, (u32)(tp->p - start));
    }
    return sb_as_str(&sb);
}

static Str tncc_parse_key(TnccParser *tp, Span *out_span)
{
    tncc_skip_ws_and_comments(tp);
    if (tp->p < tp->end && *tp->p == '"')
    {
        return tncc_parse_string(tp, out_span);
    }
    if (tp->p < tp->end && tncc_is_ident_start(*tp->p))
    {
        const char *start = tp->p;
        while (tp->p < tp->end && tncc_is_ident_char(*tp->p))
        {
            tp->p++;
        }
        usize len = (usize)(tp->p - start);
        if (out_span != nullptr)
        {
            *out_span = span_make(start, (u32)len);
        }
        return str_from_parts(start, len);
    }

    char title_buf[160] = {};
    (void)snprintf(
        title_buf,
        sizeof(title_buf),
        "expected key name in %s object",
        tncc_file(tp)
    );
    Diag d = {
        .stage       = DIAG_PARSE,
        .title       = title_buf,
        .primary     = tncc_cur_span(tp),
        .primary_msg = "expected identifier or quoted string key",
    };
    diag_emit(&d);
}

static TnccVal *tncc_parse_val_depth(TnccParser *tp, int depth);

static TnccVal *tncc_parse_number(TnccParser *tp)
{
    const char *start = tp->p;
    bool        neg   = false;
    if (*tp->p == '-')
    {
        neg = true;
        tp->p++;
    }

    int base = 10;
    if (tp->p + 1 < tp->end && tp->p[0] == '0')
    {
        if (tp->p[1] == 'x' || tp->p[1] == 'X')
        {
            base = 16;
            tp->p += 2;
        }
        else if (tp->p[1] == 'b' || tp->p[1] == 'B')
        {
            base = 2;
            tp->p += 2;
        }
        else if (tp->p[1] == 'o' || tp->p[1] == 'O')
        {
            base = 8;
            tp->p += 2;
        }
    }

    char  clean[128]      = {};
    usize clen            = 0;
    bool  is_float        = false;
    bool  saw_dot         = false;
    bool  frac_has_digit  = false;
    bool  has_exp         = false;
    bool  exp_has_digit   = false;
    bool  prev_underscore = false;
    bool  prev_non_digit  = true;

    if (neg)
    {
        clean[clen++] = '-';
    }

    while (tp->p < tp->end)
    {
        char c = *tp->p;
        if (c == '_')
        {
            if (prev_non_digit || prev_underscore)
            {
                tncc_parse_err(
                    tp,
                    "invalid number literal",
                    span_make(start, (u32)(tp->p - start + 1)),
                    "invalid underscore position in number literal"
                );
            }
            prev_underscore = true;
            tp->p++;
            continue;
        }
        bool digit_ok = false;
        if (base == 16)
        {
            digit_ok = isxdigit((unsigned char)c) != 0;
        }
        else if (base == 2)
        {
            digit_ok = (c == '0' || c == '1');
        }
        else if (base == 8)
        {
            digit_ok = (c >= '0' && c <= '7');
        }
        else
        {
            digit_ok = isdigit((unsigned char)c) != 0;
        }

        if (digit_ok)
        {
            if (clen + 1 >= sizeof(clean))
            {
                tncc_parse_err(
                    tp,
                    "number literal too long",
                    span_make(start, (u32)(tp->p - start + 1)),
                    "exceeds maximum literal length"
                );
            }
            clean[clen++]   = c;
            prev_underscore = false;
            prev_non_digit  = false;
            if (has_exp)
            {
                exp_has_digit = true;
            }
            else if (saw_dot)
            {
                frac_has_digit = true;
            }
            tp->p++;
            continue;
        }
        if (base == 10 && c == '.' && !is_float && !has_exp)
        {
            if (prev_underscore)
            {
                tncc_parse_err(
                    tp,
                    "invalid number literal",
                    span_make(start, (u32)(tp->p - start + 1)),
                    "underscore cannot precede decimal point"
                );
            }
            saw_dot        = true;
            is_float       = true;
            prev_non_digit = true;
            if (clen + 1 >= sizeof(clean))
            {
                tncc_parse_err(
                    tp,
                    "number literal too long",
                    span_make(start, (u32)(tp->p - start + 1)),
                    "exceeds maximum literal length"
                );
            }
            clean[clen++] = c;
            tp->p++;
            continue;
        }
        if (base == 10 && !has_exp && (c == 'e' || c == 'E'))
        {
            if (prev_underscore)
            {
                tncc_parse_err(
                    tp,
                    "invalid number literal",
                    span_make(start, (u32)(tp->p - start + 1)),
                    "underscore cannot precede exponent"
                );
            }
            if (saw_dot && !frac_has_digit)
            {
                tncc_parse_err(
                    tp,
                    "invalid number literal",
                    span_make(start, (u32)(tp->p - start)),
                    "expected at least one digit after decimal point"
                );
            }
            is_float       = true;
            has_exp        = true;
            prev_non_digit = true;
            if (clen + 1 >= sizeof(clean))
            {
                tncc_parse_err(
                    tp,
                    "number literal too long",
                    span_make(start, (u32)(tp->p - start + 1)),
                    "exceeds maximum literal length"
                );
            }
            clean[clen++] = c;
            tp->p++;
            if (tp->p < tp->end && (*tp->p == '+' || *tp->p == '-'))
            {
                if (clen + 1 >= sizeof(clean))
                {
                    tncc_parse_err(
                        tp,
                        "number literal too long",
                        span_make(start, (u32)(tp->p - start + 1)),
                        "exceeds maximum literal length"
                    );
                }
                clean[clen++] = *tp->p;
                tp->p++;
            }
            continue;
        }
        break;
    }

    clean[clen] = '\0';
    Span sp     = span_make(start, (u32)(tp->p - start));

    if (clen == 0 || (clen == 1 && clean[0] == '-'))
    {
        tncc_parse_err(tp, "invalid number literal", sp, "expected digits");
    }

    if (prev_underscore)
    {
        tncc_parse_err(
            tp,
            "invalid number literal",
            sp,
            "trailing underscore in number literal"
        );
    }

    if (saw_dot && !frac_has_digit)
    {
        tncc_parse_err(
            tp,
            "invalid number literal",
            sp,
            "expected at least one digit after decimal point"
        );
    }

    if (has_exp && !exp_has_digit)
    {
        tncc_parse_err(
            tp,
            "invalid number literal",
            sp,
            "expected at least one digit in exponent"
        );
    }

    TnccVal *v   = arena_push(tp->arena, TnccVal);
    *v           = (TnccVal){ .span = sp };
    errno        = 0;
    char *endptr = nullptr;
    if (is_float)
    {
        v->kind = TNCC_V_FLOAT;
        v->fval = strtod(clean, &endptr);
    }
    else
    {
        v->kind = TNCC_V_INT;
        v->ival = (i64)strtoll(clean, &endptr, base);
    }
    if (errno == ERANGE || endptr != clean + clen)
    {
        tncc_parse_err(
            tp,
            "invalid number literal",
            sp,
            errno == ERANGE ? "number literal out of range"
                            : "malformed number literal"
        );
    }
    return v;
}

static TnccVal *tncc_parse_val_depth(TnccParser *tp, int depth)
{
    if (depth > 64)
    {
        char title_buf[160] = {};
        (void)snprintf(
            title_buf,
            sizeof(title_buf),
            "%s nesting exceeds maximum depth",
            tncc_file(tp)
        );
        Diag d = {
            .stage       = DIAG_PARSE,
            .title       = title_buf,
            .primary     = tncc_cur_span(tp),
            .primary_msg = "too deeply nested",
        };
        diag_emit(&d);
    }

    tncc_skip_ws_and_comments(tp);
    if (tp->p >= tp->end)
    {
        tncc_parse_err(
            tp,
            "unexpected end of file",
            tncc_cur_span(tp),
            "expected a value"
        );
    }

    const char *start = tp->p;

    if (*tp->p == '"')
    {
        TnccVal *v = arena_push(tp->arena, TnccVal);
        *v         = (TnccVal){ .kind = TNCC_V_STR };
        v->sval    = tncc_parse_string(tp, &v->span);
        return v;
    }

    if (*tp->p == '{')
    {
        tp->p++;
        TnccField  head = {};
        TnccField *cur  = &head;
        StrMap     seen = strmap_init(tp->arena);

        for (;;)
        {
            tncc_skip_ws_and_comments(tp);
            if (tp->p < tp->end && *tp->p == '}')
            {
                tp->p++;
                break;
            }

            Span kspan    = {};
            Str  key      = tncc_parse_key(tp, &kspan);
            u64  prev_raw = 0;

            if (strmap_get(&seen, key, &prev_raw))
            {
                const TnccField *prev = (const TnccField *)(uintptr_t)prev_raw;
                char             title_buf[160] = {};
                (void)snprintf(
                    title_buf,
                    sizeof(title_buf),
                    "duplicate key '" STR_FMT "' in %s",
                    STR_ARG(key),
                    tncc_file(tp)
                );
                Diag d = {
                    .stage         = DIAG_PARSE,
                    .title         = title_buf,
                    .primary       = kspan,
                    .primary_msg   = "duplicate key defined here",
                    .secondary     = prev->key_span,
                    .secondary_msg = "first defined here",
                };
                diag_emit(&d);
            }

            tncc_skip_ws_and_comments(tp);
            if (tp->p >= tp->end || *tp->p != ':')
            {
                tncc_parse_err(
                    tp,
                    "expected ':' after key",
                    tncc_cur_span(tp),
                    "expected ':'"
                );
            }
            tp->p++;

            TnccVal   *fv = tncc_parse_val_depth(tp, depth + 1);
            TnccField *f  = arena_push(tp->arena, TnccField);
            *f            = (TnccField){
                           .key      = key,
                           .key_span = kspan,
                           .val      = fv,
                           .next     = nullptr,
            };
            (void)strmap_put(&seen, key, (u64)(uintptr_t)f);
            cur = cur->next = f;

            tncc_skip_ws_and_comments(tp);
            if (tp->p < tp->end && *tp->p == ',')
            {
                tp->p++;
                continue;
            }
            if (tp->p < tp->end && *tp->p == '}')
            {
                tp->p++;
                break;
            }
            char title_buf[160] = {};
            (void)snprintf(
                title_buf,
                sizeof(title_buf),
                "expected ',' or '}' in %s object",
                tncc_file(tp)
            );
            Diag d = {
                .stage       = DIAG_PARSE,
                .title       = title_buf,
                .primary     = tncc_cur_span(tp),
                .primary_msg = "expected ',' or '}'",
            };
            diag_emit(&d);
        }

        TnccVal *v = arena_push(tp->arena, TnccVal);
        *v         = (TnccVal){
                    .kind   = TNCC_V_OBJ,
                    .span   = span_make(start, (u32)(tp->p - start)),
                    .fields = head.next,
        };
        return v;
    }

    if (*tp->p == '[')
    {
        tp->p++;
        TnccItem  head = {};
        TnccItem *cur  = &head;

        for (;;)
        {
            tncc_skip_ws_and_comments(tp);
            if (tp->p < tp->end && *tp->p == ']')
            {
                tp->p++;
                break;
            }

            TnccVal  *iv = tncc_parse_val_depth(tp, depth + 1);
            TnccItem *it = arena_push(tp->arena, TnccItem);
            *it          = (TnccItem){ .val = iv, .next = nullptr };
            cur = cur->next = it;

            tncc_skip_ws_and_comments(tp);
            if (tp->p < tp->end && *tp->p == ',')
            {
                tp->p++;
                continue;
            }
            if (tp->p < tp->end && *tp->p == ']')
            {
                tp->p++;
                break;
            }
            char title_buf[160] = {};
            (void)snprintf(
                title_buf,
                sizeof(title_buf),
                "expected ',' or ']' in %s array",
                tncc_file(tp)
            );
            Diag d = {
                .stage       = DIAG_PARSE,
                .title       = title_buf,
                .primary     = tncc_cur_span(tp),
                .primary_msg = "expected ',' or ']'",
            };
            diag_emit(&d);
        }

        TnccVal *v = arena_push(tp->arena, TnccVal);
        *v         = (TnccVal){
                    .kind  = TNCC_V_ARR,
                    .span  = span_make(start, (u32)(tp->p - start)),
                    .items = head.next,
        };
        return v;
    }

    if (*tp->p == '-' || isdigit((unsigned char)*tp->p))
    {
        return tncc_parse_number(tp);
    }

    if (tncc_is_ident_start(*tp->p))
    {
        while (tp->p < tp->end && tncc_is_ident_char(*tp->p))
        {
            tp->p++;
        }
        Str  word = str_from_parts(start, (usize)(tp->p - start));
        Span sp   = span_make(start, (u32)word.len);

        TnccVal *v = arena_push(tp->arena, TnccVal);
        *v         = (TnccVal){ .span = sp };
        if (str_eq_cstr(word, "true"))
        {
            v->kind = TNCC_V_BOOL;
            v->bval = true;
            return v;
        }
        if (str_eq_cstr(word, "false"))
        {
            v->kind = TNCC_V_BOOL;
            v->bval = false;
            return v;
        }
        if (str_eq_cstr(word, "null"))
        {
            v->kind = TNCC_V_NULL;
            return v;
        }

        char title_buf[160] = {};
        (void)snprintf(
            title_buf,
            sizeof(title_buf),
            "unexpected identifier '" STR_FMT "' in %s",
            STR_ARG(word),
            tncc_file(tp)
        );
        Diag d = {
            .stage       = DIAG_PARSE,
            .title       = title_buf,
            .primary     = sp,
            .primary_msg = "expected a string, number, bool, array, or object",
            .help        = "wrap string values in double quotes (e.g. \"bin\")",
        };
        diag_emit(&d);
    }

    tncc_parse_err(
        tp,
        "unexpected token",
        tncc_cur_span(tp),
        "expected a value"
    );
}

// === Schema validation helpers ===

static const char *tncc_kind_name(TnccValKind k)
{
    switch (k)
    {
        case TNCC_V_NULL:
            return "null";
        case TNCC_V_BOOL:
            return "bool";
        case TNCC_V_INT:
            return "integer";
        case TNCC_V_FLOAT:
            return "float";
        case TNCC_V_STR:
            return "string";
        case TNCC_V_ARR:
            return "array";
        case TNCC_V_OBJ:
            return "object";
    }
    return "value";
}

static void
tncc_expect_kind(const TnccVal *v, TnccValKind want, const char *field_label)
{
    if (v->kind == want)
    {
        return;
    }
    char title_buf[128] = {};
    (void)snprintf(
        title_buf,
        sizeof(title_buf),
        "invalid type for '%s' in tinoc.tncc",
        field_label
    );
    Diag d = {
        .stage       = DIAG_BUILD,
        .title       = title_buf,
        .primary     = v->span,
        .primary_msg = "type mismatch",
        .found       = tncc_kind_name(v->kind),
        .expected    = tncc_kind_name(want),
    };
    diag_emit(&d);
}

NORETURN static void tncc_unknown_key(
    const TnccField  *f,
    const char       *section,
    const char *const allowed[],
    usize             allowed_count
)
{
    char title_buf[128] = {};
    char help_buf[128]  = {};
    (void)snprintf(
        title_buf,
        sizeof(title_buf),
        "unknown key '" STR_FMT "' in tinoc.tncc%s%s",
        STR_ARG(f->key),
        section[0] != '\0' ? " (" : "",
        section[0] != '\0' ? section : ""
    );
    if (section[0] != '\0')
    {
        usize tlen = strlen(title_buf);
        if (tlen + 2 < sizeof(title_buf))
        {
            title_buf[tlen]     = ')';
            title_buf[tlen + 1] = '\0';
        }
    }

    const char *closest =
        diag_find_closest_cstr(f->key, allowed, allowed_count, 2);
    if (closest != nullptr)
    {
        (
            void
        )snprintf(help_buf, sizeof(help_buf), "did you mean '%s'?", closest);
    }

    Diag d = {
        .stage       = DIAG_BUILD,
        .title       = title_buf,
        .primary     = f->key_span,
        .primary_msg = "unrecognized configuration key",
        .help        = closest != nullptr ? help_buf : nullptr,
    };
    diag_emit(&d);
}

static void tncc_read_str_array(
    Arena         *arena,
    const TnccVal *arr,
    const char    *label,
    StrVec        *out
)
{
    tncc_expect_kind(arr, TNCC_V_ARR, label);
    for (const TnccItem *it = arr->items; it != nullptr; it = it->next)
    {
        tncc_expect_kind(it->val, TNCC_V_STR, label);
        vec_push(out, arena, arena_push_str(arena, it->val->sval));
    }
}

static bool
tncc_parse_u32_part(const char *p, const char *end, const char **next, u32 *out)
{
    if (p >= end || *p < '0' || *p > '9')
    {
        return false;
    }
    u64 val = 0;
    while (p < end && *p >= '0' && *p <= '9')
    {
        val = (val * 10) + (u64)(*p - '0');
        if (val > 999999999ULL)
        {
            return false;
        }
        p++;
    }
    *next = p;
    *out  = (u32)val;
    return true;
}

typedef struct
{
    u32  major;
    u32  minor;
    u32  patch;
    bool is_pre;
    Str  pre_prefix; // e.g. "beta" from "beta-v1.0-p1"
    Str  pre_suffix; // e.g. "beta.1" from "1.0.0-beta.1"
} TnccVersionParts;

static bool tncc_valid_dot_segments(const char *p, const char *end)
{
    if (p >= end)
    {
        return false;
    }
    for (;;)
    {
        const char *seg_start = p;
        while (p < end && *p != '.')
        {
            unsigned char c = (unsigned char)*p;
            bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                      (c >= 'A' && c <= 'Z') || c == '-';
            if (!ok)
            {
                return false;
            }
            p++;
        }
        if (p == seg_start)
        {
            return false;
        }
        if (p == end)
        {
            return true;
        }
        p++;
    }
}

static bool tncc_parse_version_parts(Str text, TnccVersionParts *out)
{
    if (text.len == 0 || text.ptr == nullptr)
    {
        return false;
    }
    const char *p          = text.ptr;
    const char *end        = text.ptr + text.len;
    bool        pre        = false;
    Str         pre_prefix = STR_EMPTY;
    Str         pre_suffix = STR_EMPTY;

    if ((usize)(end - p) >= 5 && memcmp(p, "beta-", 5) == 0)
    {
        pre        = true;
        pre_prefix = STR_LIT("beta");
        p += 5;
    }
    else if ((usize)(end - p) >= 6 && memcmp(p, "alpha-", 6) == 0)
    {
        pre        = true;
        pre_prefix = STR_LIT("alpha");
        p += 6;
    }
    else if ((usize)(end - p) >= 3 && memcmp(p, "rc-", 3) == 0)
    {
        pre        = true;
        pre_prefix = STR_LIT("rc");
        p += 3;
    }

    if (p < end && (*p == 'v' || *p == 'V'))
    {
        p++;
    }

    u32 major = 0;
    u32 minor = 0;
    u32 patch = 0;
    if (!tncc_parse_u32_part(p, end, &p, &major))
    {
        return false;
    }
    if (p < end && *p == '.')
    {
        p++;
        if (!tncc_parse_u32_part(p, end, &p, &minor))
        {
            return false;
        }
        if (p < end && *p == '.')
        {
            p++;
            if (!tncc_parse_u32_part(p, end, &p, &patch))
            {
                return false;
            }
        }
    }

    // Strip optional SemVer build metadata (`+...`) which does not affect
    // precedence.
    const char *meta = p;
    while (meta < end && *meta != '+')
    {
        meta++;
    }
    const char *pre_end = meta;

    if (p < pre_end)
    {
        if (*p != '-' || !tncc_valid_dot_segments(p + 1, pre_end))
        {
            return false;
        }
        pre        = true;
        pre_suffix = str_from_parts(p + 1, (usize)(pre_end - (p + 1)));
    }
    if (meta < end && !tncc_valid_dot_segments(meta + 1, end))
    {
        return false;
    }

    *out = (TnccVersionParts){
        .major      = major,
        .minor      = minor,
        .patch      = patch,
        .is_pre     = pre,
        .pre_prefix = pre_prefix,
        .pre_suffix = pre_suffix,
    };
    return true;
}

static bool
tncc_next_pre_ident(const TnccVersionParts *v, usize *state, Str *out_ident)
{
    if (*state == 0)
    {
        *state = 1;
        if (v->pre_prefix.len > 0)
        {
            *out_ident = v->pre_prefix;
            return true;
        }
    }
    usize off = *state - 1;
    if (off >= v->pre_suffix.len)
    {
        return false;
    }
    usize start = off;
    while (off < v->pre_suffix.len && v->pre_suffix.ptr[off] != '.')
    {
        off++;
    }
    *out_ident = str_from_parts(v->pre_suffix.ptr + start, off - start);
    if (off < v->pre_suffix.len && v->pre_suffix.ptr[off] == '.')
    {
        off++;
    }
    *state = off + 1;
    return true;
}

static bool tncc_str_is_digits(Str s)
{
    if (s.len == 0)
    {
        return false;
    }
    for (usize i = 0; i < s.len; i++)
    {
        if (s.ptr[i] < '0' || s.ptr[i] > '9')
        {
            return false;
        }
    }
    return true;
}

static int tncc_compare_pre_idents(Str a, Str b)
{
    bool a_num = tncc_str_is_digits(a);
    bool b_num = tncc_str_is_digits(b);
    if (a_num && b_num)
    {
        usize ai = 0;
        while (ai + 1 < a.len && a.ptr[ai] == '0')
        {
            ai++;
        }
        usize bi = 0;
        while (bi + 1 < b.len && b.ptr[bi] == '0')
        {
            bi++;
        }
        usize alen = a.len - ai;
        usize blen = b.len - bi;
        if (alen != blen)
        {
            return alen < blen ? -1 : 1;
        }
        int cmp = memcmp(a.ptr + ai, b.ptr + bi, alen);
        return cmp < 0 ? -1 : (cmp > 0 ? 1 : 0);
    }
    if (a_num != b_num)
    {
        // SemVer 2.0.0 §11.4.3: numeric identifiers always have lower
        // precedence than non-numeric identifiers.
        return a_num ? -1 : 1;
    }
    usize min_len = a.len < b.len ? a.len : b.len;
    int   cmp     = min_len > 0 ? memcmp(a.ptr, b.ptr, min_len) : 0;
    if (cmp != 0)
    {
        return cmp < 0 ? -1 : 1;
    }
    if (a.len != b.len)
    {
        return a.len < b.len ? -1 : 1;
    }
    return 0;
}

bool tncc_parse_version(
    Str   text,
    u32  *out_major,
    u32  *out_minor,
    u32  *out_patch,
    bool *out_prerelease
)
{
    TnccVersionParts parts = {};
    if (!tncc_parse_version_parts(text, &parts))
    {
        return false;
    }
    if (out_major != nullptr)
    {
        *out_major = parts.major;
    }
    if (out_minor != nullptr)
    {
        *out_minor = parts.minor;
    }
    if (out_patch != nullptr)
    {
        *out_patch = parts.patch;
    }
    if (out_prerelease != nullptr)
    {
        *out_prerelease = parts.is_pre;
    }
    return true;
}

int tncc_compare_versions(Str a, Str b, bool *ok)
{
    TnccVersionParts pa = {};
    TnccVersionParts pb = {};
    bool             valid =
        tncc_parse_version_parts(a, &pa) && tncc_parse_version_parts(b, &pb);
    if (ok != nullptr)
    {
        *ok = valid;
    }
    if (!valid)
    {
        return 0;
    }
    if (pa.major != pb.major)
    {
        return pa.major < pb.major ? -1 : 1;
    }
    if (pa.minor != pb.minor)
    {
        return pa.minor < pb.minor ? -1 : 1;
    }
    if (pa.patch != pb.patch)
    {
        return pa.patch < pb.patch ? -1 : 1;
    }
    if (pa.is_pre != pb.is_pre)
    {
        return pa.is_pre ? -1 : 1;
    }
    if (!pa.is_pre)
    {
        return 0;
    }

    usize sa = 0;
    usize sb = 0;
    for (;;)
    {
        Str  ia    = STR_EMPTY;
        Str  ib    = STR_EMPTY;
        bool has_a = tncc_next_pre_ident(&pa, &sa, &ia);
        bool has_b = tncc_next_pre_ident(&pb, &sb, &ib);
        if (!has_a && !has_b)
        {
            return 0;
        }
        if (!has_a)
        {
            return -1;
        }
        if (!has_b)
        {
            return 1;
        }
        int cmp = tncc_compare_pre_idents(ia, ib);
        if (cmp != 0)
        {
            return cmp;
        }
    }
}

static int tncc_hex_digit(char c)
{
    if (c >= '0' && c <= '9')
    {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f')
    {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F')
    {
        return 10 + (c - 'A');
    }
    return -1;
}

bool tncc_parse_fingerprint(Str text, u64 *out)
{
    if (text.ptr == nullptr || text.len != 18)
    {
        return false;
    }
    if (text.ptr[0] != '0' || (text.ptr[1] != 'x' && text.ptr[1] != 'X'))
    {
        return false;
    }
    u64 val = 0;
    for (usize i = 2; i < 18; i++)
    {
        int d = tncc_hex_digit(text.ptr[i]);
        if (d < 0)
        {
            return false;
        }
        val = (val << 4) | (u64)d;
    }
    if (val == 0)
    {
        return false;
    }
    if (out != nullptr)
    {
        *out = val;
    }
    return true;
}

u64 tncc_generate_fingerprint(Str pkg_name)
{
    u64   entropy = 0;
    FILE *urand   = fopen("/dev/urandom", "rb");
    if (urand != nullptr)
    {
        if (fread(&entropy, sizeof(entropy), 1, urand) != 1)
        {
            entropy = 0;
        }
        (void)fclose(urand);
    }
    if (entropy == 0)
    {
        struct timespec ts = {};
        if (clock_gettime(CLOCK_REALTIME, &ts) == 0)
        {
            entropy = ((u64)ts.tv_sec * 1000000007ULL) ^
                      ((u64)ts.tv_nsec * 2654435761ULL);
        }
        entropy ^= ((u64)(u32)getpid() << 32);
    }

    u64 h = 14695981039346656037ULL;
    for (usize i = 0; i < pkg_name.len; i++)
    {
        h ^= (u64)(u8)pkg_name.ptr[i];
        h *= 1099511628211ULL;
    }

    // Mix random entropy with package name hash (SplitMix64 finalizer).
    u64 z = entropy ^ h;
    z     = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z     = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    z     = z ^ (z >> 31);
    return z == 0 ? 0x1a2b3c4d5e6f7a8bULL : z;
}

static bool tncc_has_ctrl_char(Str s)
{
    for (usize i = 0; i < s.len; i++)
    {
        unsigned char c = (unsigned char)s.ptr[i];
        if (c < 0x20U || c == 0x7FU)
        {
            return true;
        }
    }
    return false;
}

static bool tncc_is_safe_name(Str s, bool allow_dot)
{
    if (s.len == 0 || s.ptr == nullptr || s.ptr[0] == '-' || s.ptr[0] == '.' ||
        s.ptr[s.len - 1] == '.')
    {
        return false;
    }
    for (usize i = 0; i < s.len; i++)
    {
        unsigned char c  = (unsigned char)s.ptr[i];
        bool          ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-' ||
                  (allow_dot && c == '.');
        if (!ok || (c == '.' && i + 1 < s.len && s.ptr[i + 1] == '.'))
        {
            return false;
        }
    }
    return true;
}

static bool tncc_is_safe_rel_path(Str rel, bool reject_dot)
{
    if (rel.len == 0 || rel.ptr == nullptr || rel.ptr[0] == '/' ||
        rel.ptr[0] == '\\')
    {
        return false;
    }
    if (reject_dot && rel.len == 1 && rel.ptr[0] == '.')
    {
        return false;
    }
    usize i = 0;
    while (i < rel.len)
    {
        usize start = i;
        while (i < rel.len && rel.ptr[i] != '/' && rel.ptr[i] != '\\')
        {
            unsigned char c = (unsigned char)rel.ptr[i];
            if (c < 0x20U || c == 0x7FU)
            {
                return false;
            }
            i++;
        }
        usize seg_len = i - start;
        if (seg_len == 2 && rel.ptr[start] == '.' && rel.ptr[start + 1] == '.')
        {
            return false;
        }
        if (i < rel.len && rel.ptr[i] == '\\')
        {
            return false;
        }
        while (i < rel.len && rel.ptr[i] == '/')
        {
            i++;
        }
    }
    return true;
}

static bool tncc_is_safe_pkg_config(Str s)
{
    if (s.len == 0 || s.ptr == nullptr || s.ptr[0] == '-')
    {
        return false;
    }
    for (usize i = 0; i < s.len; i++)
    {
        unsigned char c = (unsigned char)s.ptr[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.' ||
              c == '+'))
        {
            return false;
        }
    }
    return true;
}

static void
tncc_require_safe_rel(const TnccVal *val, const char *field, bool reject_dot)
{
    if (!tncc_is_safe_rel_path(val->sval, reject_dot))
    {
        char title[128] = {};
        (
            void
        )snprintf(title, sizeof(title), "invalid %s path in tinoc.tncc", field);
        Diag d = {
            .stage       = DIAG_BUILD,
            .title       = title,
            .primary     = val->span,
            .primary_msg = "expected a safe relative path without '..' or "
                           "leading '/'",
        };
        diag_emit(&d);
    }
}

static void
tncc_parse_package(Arena *arena, const TnccVal *obj, TinocConfig *cfg)
{
    tncc_expect_kind(obj, TNCC_V_OBJ, "package");
    static const char *const ALLOWED[] = {
        "name",       "version",  "min_tinoc_version", "fingerprint",
        "kind",       "entry",    "description",       "license",
        "repository", "homepage", "authors",
    };

    for (const TnccField *f = obj->fields; f != nullptr; f = f->next)
    {
        if (str_eq_cstr(f->key, "name"))
        {
            tncc_expect_kind(f->val, TNCC_V_STR, "package.name");
            if (!tncc_is_safe_name(f->val->sval, true))
            {
                Diag d = {
                    .stage       = DIAG_BUILD,
                    .title       = "invalid 'package.name' in tinoc.tncc",
                    .primary     = f->val->span,
                    .primary_msg = "expected [A-Za-z0-9_.-]+ without leading "
                                   "'-', '.', or '..'",
                };
                diag_emit(&d);
            }
            cfg->name = arena_push_str(arena, f->val->sval);
        }
        else if (str_eq_cstr(f->key, "version"))
        {
            tncc_expect_kind(f->val, TNCC_V_STR, "package.version");
            cfg->version = arena_push_str(arena, f->val->sval);
        }
        else if (str_eq_cstr(f->key, "min_tinoc_version"))
        {
            tncc_expect_kind(f->val, TNCC_V_STR, "package.min_tinoc_version");
            cfg->min_tinoc_version = arena_push_str(arena, f->val->sval);
            bool ver_ok            = false;
            int  cmp               = tncc_compare_versions(
                STR_LIT(TINOC_VERSION),
                cfg->min_tinoc_version,
                &ver_ok
            );
            if (!ver_ok)
            {
                Diag d = {
                    .stage = DIAG_BUILD,
                    .title =
                        "invalid 'package.min_tinoc_version' in tinoc.tncc",
                    .primary     = f->val->span,
                    .primary_msg = "expected a version like \"0.3.5-p1\", "
                                   "\"beta-v1.0-p1\", or \"1.0.0\"",
                };
                diag_emit(&d);
            }
            else if (cmp < 0)
            {
                char msg[256] = {};
                (void)snprintf(
                    msg,
                    sizeof(msg),
                    "requires tinoc >= " STR_FMT ", but this compiler is %s",
                    STR_ARG(cfg->min_tinoc_version),
                    TINOC_VERSION
                );
                Diag d = {
                    .stage = DIAG_BUILD,
                    .title =
                        "tinoc compiler version is too old for this project",
                    .primary     = f->val->span,
                    .primary_msg = msg,
                    .help        = "upgrade tinoc or lower "
                                   "'package.min_tinoc_version' in tinoc.tncc",
                };
                diag_emit(&d);
            }
        }
        else if (str_eq_cstr(f->key, "kind"))
        {
            tncc_expect_kind(f->val, TNCC_V_STR, "package.kind");
            if (str_eq_cstr(f->val->sval, "bin"))
            {
                cfg->kind = TNCC_KIND_BIN;
            }
            else if (str_eq_cstr(f->val->sval, "lib"))
            {
                cfg->kind = TNCC_KIND_LIB;
            }
            else if (str_eq_cstr(f->val->sval, "workspace"))
            {
                cfg->kind = TNCC_KIND_WORKSPACE;
            }
            else
            {
                Diag d = {
                    .stage       = DIAG_BUILD,
                    .title       = "invalid 'package.kind' in tinoc.tncc",
                    .primary     = f->val->span,
                    .primary_msg = "expected \"bin\", \"lib\", or "
                                   "\"workspace\"",
                };
                diag_emit(&d);
            }
        }
        else if (str_eq_cstr(f->key, "entry"))
        {
            tncc_expect_kind(f->val, TNCC_V_STR, "package.entry");
            tncc_require_safe_rel(f->val, "package.entry", true);
            cfg->entry = arena_push_str(arena, f->val->sval);
        }
        else if (str_eq_cstr(f->key, "description"))
        {
            tncc_expect_kind(f->val, TNCC_V_STR, "package.description");
            cfg->description = arena_push_str(arena, f->val->sval);
        }
        else if (str_eq_cstr(f->key, "license"))
        {
            tncc_expect_kind(f->val, TNCC_V_STR, "package.license");
            cfg->license = arena_push_str(arena, f->val->sval);
        }
        else if (str_eq_cstr(f->key, "repository"))
        {
            tncc_expect_kind(f->val, TNCC_V_STR, "package.repository");
            cfg->repository = arena_push_str(arena, f->val->sval);
        }
        else if (str_eq_cstr(f->key, "homepage"))
        {
            tncc_expect_kind(f->val, TNCC_V_STR, "package.homepage");
            cfg->homepage = arena_push_str(arena, f->val->sval);
        }
        else if (str_eq_cstr(f->key, "authors"))
        {
            tncc_read_str_array(
                arena,
                f->val,
                "package.authors",
                &cfg->authors
            );
        }
        else if (str_eq_cstr(f->key, "fingerprint"))
        {
            tncc_expect_kind(f->val, TNCC_V_STR, "package.fingerprint");
            u64 fp = 0;
            if (!tncc_parse_fingerprint(f->val->sval, &fp))
            {
                Diag d = {
                    .stage   = DIAG_BUILD,
                    .title   = "invalid 'package.fingerprint' in tinoc.tncc",
                    .primary = f->val->span,
                    .primary_msg = "expected a non-zero 64-bit hex ID like "
                                   "\"0x1a2b3c4d5e6f7a8b\"",
                };
                diag_emit(&d);
            }
            else
            {
                cfg->fingerprint_str = arena_push_str(arena, f->val->sval);
                cfg->fingerprint     = fp;
                cfg->has_fingerprint = true;
            }
        }
        else
        {
            tncc_unknown_key(
                f,
                "package",
                ALLOWED,
                sizeof(ALLOWED) / sizeof(ALLOWED[0])
            );
        }
    }
}

static void tncc_parse_build(Arena *arena, const TnccVal *obj, TinocConfig *cfg)
{
    tncc_expect_kind(obj, TNCC_V_OBJ, "build");
    static const char *const ALLOWED[] = {
        "c_std",     "out_dir",    "cc",         "links",    "c_flags",
        "c_sources", "c_includes", "pkg_config", "std_path", "script",
    };

    for (const TnccField *f = obj->fields; f != nullptr; f = f->next)
    {
        if (str_eq_cstr(f->key, "c_std"))
        {
            tncc_expect_kind(f->val, TNCC_V_STR, "build.c_std");
            if (!str_eq_cstr(f->val->sval, "c23") &&
                !str_eq_cstr(f->val->sval, "c11"))
            {
                Diag d = {
                    .stage       = DIAG_BUILD,
                    .title       = "invalid 'build.c_std' in tinoc.tncc",
                    .primary     = f->val->span,
                    .primary_msg = "expected \"c23\" or \"c11\"",
                };
                diag_emit(&d);
            }
            cfg->c_std = arena_push_str(arena, f->val->sval);
        }
        else if (str_eq_cstr(f->key, "out_dir"))
        {
            tncc_expect_kind(f->val, TNCC_V_STR, "build.out_dir");
            tncc_require_safe_rel(f->val, "build.out_dir", true);
            cfg->out_dir = arena_push_str(arena, f->val->sval);
        }
        else if (str_eq_cstr(f->key, "cc"))
        {
            tncc_expect_kind(f->val, TNCC_V_STR, "build.cc");
            cfg->cc = arena_push_str(arena, f->val->sval);
        }
        else if (str_eq_cstr(f->key, "links"))
        {
            tncc_read_str_array(arena, f->val, "build.links", &cfg->links);
        }
        else if (str_eq_cstr(f->key, "c_flags"))
        {
            tncc_read_str_array(arena, f->val, "build.c_flags", &cfg->c_flags);
        }
        else if (str_eq_cstr(f->key, "c_sources"))
        {
            tncc_read_str_array(
                arena,
                f->val,
                "build.c_sources",
                &cfg->c_sources
            );
            for (usize i = 0; i < cfg->c_sources.len; i++)
            {
                if (!tncc_is_safe_rel_path(cfg->c_sources.items[i], true))
                {
                    Diag d = {
                        .stage       = DIAG_BUILD,
                        .title       = "invalid 'build.c_sources' path in "
                                       "tinoc.tncc",
                        .primary     = f->val->span,
                        .primary_msg = "expected safe relative paths without "
                                       "'..' or leading '/'",
                    };
                    diag_emit(&d);
                }
            }
        }
        else if (str_eq_cstr(f->key, "c_includes"))
        {
            tncc_read_str_array(
                arena,
                f->val,
                "build.c_includes",
                &cfg->c_includes
            );
            for (usize i = 0; i < cfg->c_includes.len; i++)
            {
                if (!tncc_is_safe_rel_path(cfg->c_includes.items[i], false))
                {
                    Diag d = {
                        .stage       = DIAG_BUILD,
                        .title       = "invalid 'build.c_includes' path in "
                                       "tinoc.tncc",
                        .primary     = f->val->span,
                        .primary_msg = "expected safe relative paths without "
                                       "'..' or leading '/'",
                    };
                    diag_emit(&d);
                }
            }
        }
        else if (str_eq_cstr(f->key, "pkg_config"))
        {
            tncc_read_str_array(
                arena,
                f->val,
                "build.pkg_config",
                &cfg->pkg_config
            );
            for (usize i = 0; i < cfg->pkg_config.len; i++)
            {
                if (!tncc_is_safe_pkg_config(cfg->pkg_config.items[i]))
                {
                    Diag d = {
                        .stage       = DIAG_BUILD,
                        .title       = "invalid 'build.pkg_config' name in "
                                       "tinoc.tncc",
                        .primary     = f->val->span,
                        .primary_msg = "expected [A-Za-z0-9._+-]+ without "
                                       "leading '-'",
                    };
                    diag_emit(&d);
                }
            }
        }
        else if (str_eq_cstr(f->key, "std_path"))
        {
            tncc_expect_kind(f->val, TNCC_V_STR, "build.std_path");
            cfg->std_path = arena_push_str(arena, f->val->sval);
        }
        else if (str_eq_cstr(f->key, "script"))
        {
            tncc_expect_kind(f->val, TNCC_V_STR, "build.script");
            tncc_require_safe_rel(f->val, "build.script", true);
            cfg->build_script = arena_push_str(arena, f->val->sval);
        }
        else
        {
            tncc_unknown_key(
                f,
                "build",
                ALLOWED,
                sizeof(ALLOWED) / sizeof(ALLOWED[0])
            );
        }
    }
}

static void tncc_parse_fmt(Arena *arena, const TnccVal *obj, TinocConfig *cfg)
{
    tncc_expect_kind(obj, TNCC_V_OBJ, "fmt");
    static const char *const ALLOWED[] = { "style", "ignore" };

    for (const TnccField *f = obj->fields; f != nullptr; f = f->next)
    {
        if (str_eq_cstr(f->key, "style"))
        {
            tncc_expect_kind(f->val, TNCC_V_STR, "fmt.style");
            if (str_eq_cstr(f->val->sval, "modern"))
            {
                cfg->fmt_style     = FMT_MODERN;
                cfg->has_fmt_style = true;
            }
            else if (str_eq_cstr(f->val->sval, "classic"))
            {
                cfg->fmt_style     = FMT_CLASSIC;
                cfg->has_fmt_style = true;
            }
            else
            {
                Diag d = {
                    .stage       = DIAG_BUILD,
                    .title       = "invalid 'fmt.style' in tinoc.tncc",
                    .primary     = f->val->span,
                    .primary_msg = "expected \"modern\" or \"classic\"",
                };
                diag_emit(&d);
            }
        }
        else if (str_eq_cstr(f->key, "ignore"))
        {
            tncc_read_str_array(arena, f->val, "fmt.ignore", &cfg->fmt_ignore);
        }
        else
        {
            tncc_unknown_key(
                f,
                "fmt",
                ALLOWED,
                sizeof(ALLOWED) / sizeof(ALLOWED[0])
            );
        }
    }
}

static void tncc_parse_test(Arena *arena, const TnccVal *obj, TinocConfig *cfg)
{
    tncc_expect_kind(obj, TNCC_V_OBJ, "test");
    static const char *const ALLOWED[] = { "dir" };

    for (const TnccField *f = obj->fields; f != nullptr; f = f->next)
    {
        if (str_eq_cstr(f->key, "dir"))
        {
            tncc_expect_kind(f->val, TNCC_V_STR, "test.dir");
            tncc_require_safe_rel(f->val, "test.dir", true);
            cfg->test_dir = arena_push_str(arena, f->val->sval);
        }
        else
        {
            tncc_unknown_key(
                f,
                "test",
                ALLOWED,
                sizeof(ALLOWED) / sizeof(ALLOWED[0])
            );
        }
    }
}

static void tncc_parse_deps(Arena *arena, const TnccVal *obj, TinocConfig *cfg)
{
    tncc_expect_kind(obj, TNCC_V_OBJ, "deps");
    static const char *const ALLOWED[] = {
        "path", "git", "tag", "branch", "rev", "workspace",
    };

    TnccDep  head = {};
    TnccDep *cur  = &head;

    for (const TnccField *f = obj->fields; f != nullptr; f = f->next)
    {
        tncc_expect_kind(f->val, TNCC_V_OBJ, "deps entry");
        TnccDep *dep = arena_push(arena, TnccDep);
        *dep         = (TnccDep){ .name = arena_push_str(arena, f->key) };

        for (const TnccField *df = f->val->fields; df != nullptr; df = df->next)
        {
            if (str_eq_cstr(df->key, "path"))
            {
                tncc_expect_kind(df->val, TNCC_V_STR, "deps.*.path");
                dep->path = arena_push_str(arena, df->val->sval);
            }
            else if (str_eq_cstr(df->key, "git"))
            {
                tncc_expect_kind(df->val, TNCC_V_STR, "deps.*.git");
                dep->git = arena_push_str(arena, df->val->sval);
            }
            else if (str_eq_cstr(df->key, "tag"))
            {
                tncc_expect_kind(df->val, TNCC_V_STR, "deps.*.tag");
                dep->tag = arena_push_str(arena, df->val->sval);
            }
            else if (str_eq_cstr(df->key, "branch"))
            {
                tncc_expect_kind(df->val, TNCC_V_STR, "deps.*.branch");
                dep->branch = arena_push_str(arena, df->val->sval);
            }
            else if (str_eq_cstr(df->key, "rev"))
            {
                tncc_expect_kind(df->val, TNCC_V_STR, "deps.*.rev");
                dep->rev = arena_push_str(arena, df->val->sval);
            }
            else if (str_eq_cstr(df->key, "workspace"))
            {
                tncc_expect_kind(df->val, TNCC_V_BOOL, "deps.*.workspace");
                dep->workspace = df->val->bval;
            }
            else
            {
                tncc_unknown_key(
                    df,
                    "deps",
                    ALLOWED,
                    sizeof(ALLOWED) / sizeof(ALLOWED[0])
                );
            }
        }
        cur = cur->next = dep;
    }

    cfg->deps = head.next;
}

static void tncc_parse_lib(Arena *arena, const TnccVal *obj, TinocConfig *cfg)
{
    tncc_expect_kind(obj, TNCC_V_OBJ, "lib");
    static const char *const ALLOWED[] = {
        "name",
        "entry",
        "kind",
        "emit_header",
    };

    cfg->has_lib = true;
    for (const TnccField *f = obj->fields; f != nullptr; f = f->next)
    {
        if (str_eq_cstr(f->key, "name"))
        {
            tncc_expect_kind(f->val, TNCC_V_STR, "lib.name");
            cfg->lib_name = arena_push_str(arena, f->val->sval);
        }
        else if (str_eq_cstr(f->key, "entry"))
        {
            tncc_expect_kind(f->val, TNCC_V_STR, "lib.entry");
            tncc_require_safe_rel(f->val, "lib.entry", true);
            cfg->lib_entry = arena_push_str(arena, f->val->sval);
        }
        else if (str_eq_cstr(f->key, "kind"))
        {
            tncc_expect_kind(f->val, TNCC_V_STR, "lib.kind");
            if (str_eq_cstr(f->val->sval, "static"))
            {
                cfg->lib_kind = TNCC_LIB_STATIC;
            }
            else if (str_eq_cstr(f->val->sval, "shared"))
            {
                cfg->lib_kind = TNCC_LIB_SHARED;
            }
            else
            {
                Diag d = {
                    .stage       = DIAG_BUILD,
                    .title       = "invalid 'lib.kind' in tinoc.tncc",
                    .primary     = f->val->span,
                    .primary_msg = "expected \"static\" or \"shared\"",
                };
                diag_emit(&d);
            }
        }
        else if (str_eq_cstr(f->key, "emit_header"))
        {
            tncc_expect_kind(f->val, TNCC_V_BOOL, "lib.emit_header");
            cfg->lib_emit_header = f->val->bval;
        }
        else
        {
            tncc_unknown_key(
                f,
                "lib",
                ALLOWED,
                sizeof(ALLOWED) / sizeof(ALLOWED[0])
            );
        }
    }
}

static TnccTarget *
tncc_parse_targets(Arena *arena, const TnccVal *arr, const char *section_name)
{
    tncc_expect_kind(arr, TNCC_V_ARR, section_name);
    static const char *const ALLOWED[] = { "name", "entry" };

    TnccTarget  head = {};
    TnccTarget *cur  = &head;
    StrMap      seen = strmap_init(arena);

    for (const TnccItem *it = arr->items; it != nullptr; it = it->next)
    {
        tncc_expect_kind(it->val, TNCC_V_OBJ, section_name);
        TnccTarget *tgt = arena_push(arena, TnccTarget);
        *tgt            = (TnccTarget){};

        for (const TnccField *f = it->val->fields; f != nullptr; f = f->next)
        {
            if (str_eq_cstr(f->key, "name"))
            {
                tncc_expect_kind(f->val, TNCC_V_STR, section_name);
                tgt->name = arena_push_str(arena, f->val->sval);
            }
            else if (str_eq_cstr(f->key, "entry"))
            {
                tncc_expect_kind(f->val, TNCC_V_STR, section_name);
                tncc_require_safe_rel(f->val, section_name, true);
                tgt->entry = arena_push_str(arena, f->val->sval);
            }
            else
            {
                tncc_unknown_key(
                    f,
                    section_name,
                    ALLOWED,
                    sizeof(ALLOWED) / sizeof(ALLOWED[0])
                );
            }
        }

        if (tgt->name.len == 0 || tgt->entry.len == 0)
        {
            char title_buf[128] = {};
            (void)snprintf(
                title_buf,
                sizeof(title_buf),
                "target in '%s' requires both 'name' and 'entry'",
                section_name
            );
            Diag d = {
                .stage       = DIAG_BUILD,
                .title       = title_buf,
                .primary     = it->val->span,
                .primary_msg = "expected `{ name: \"...\", entry: \"...\" }`",
            };
            diag_emit(&d);
        }

        if (!strmap_put(&seen, tgt->name, 1))
        {
            char title_buf[128] = {};
            (void)snprintf(
                title_buf,
                sizeof(title_buf),
                "duplicate target name '" STR_FMT "' in '%s'",
                STR_ARG(tgt->name),
                section_name
            );
            Diag d = {
                .stage       = DIAG_BUILD,
                .title       = title_buf,
                .primary     = it->val->span,
                .primary_msg = "duplicate target name",
            };
            diag_emit(&d);
        }

        cur = cur->next = tgt;
    }

    return head.next;
}

static void
tncc_parse_profiles(Arena *arena, const TnccVal *obj, TinocConfig *cfg)
{
    tncc_expect_kind(obj, TNCC_V_OBJ, "profiles");
    static const char *const ALLOWED[] = {
        "inherits", "opt", "debug_info", "lto", "strip", "c_flags",
    };

    TnccProfile  head = {};
    TnccProfile *cur  = &head;

    for (const TnccField *pf = obj->fields; pf != nullptr; pf = pf->next)
    {
        tncc_expect_kind(pf->val, TNCC_V_OBJ, "profiles.*");
        TnccProfile *prof = arena_push(arena, TnccProfile);
        *prof             = (TnccProfile){
                        .name       = arena_push_str(arena, pf->key),
                        .opt        = TNCC_OPT_UNSET,
                        .debug_info = -1,
                        .lto        = TNCC_LTO_UNSET,
                        .strip      = -1,
        };

        for (const TnccField *f = pf->val->fields; f != nullptr; f = f->next)
        {
            if (str_eq_cstr(f->key, "inherits"))
            {
                tncc_expect_kind(f->val, TNCC_V_STR, "profiles.*.inherits");
                prof->inherits = arena_push_str(arena, f->val->sval);
            }
            else if (str_eq_cstr(f->key, "opt"))
            {
                if (f->val->kind == TNCC_V_INT)
                {
                    if (f->val->ival == 0)
                    {
                        prof->opt = TNCC_OPT_0;
                    }
                    else if (f->val->ival == 1)
                    {
                        prof->opt = TNCC_OPT_1;
                    }
                    else if (f->val->ival == 2)
                    {
                        prof->opt = TNCC_OPT_2;
                    }
                    else if (f->val->ival == 3)
                    {
                        prof->opt = TNCC_OPT_3;
                    }
                    else
                    {
                        Diag d = {
                            .stage       = DIAG_BUILD,
                            .title       = "invalid 'opt' level in tinoc.tncc",
                            .primary     = f->val->span,
                            .primary_msg = "expected 0, 1, 2, 3, 's', or 'z'",
                        };
                        diag_emit(&d);
                    }
                }
                else if (f->val->kind == TNCC_V_STR)
                {
                    if (str_eq_cstr(f->val->sval, "0"))
                    {
                        prof->opt = TNCC_OPT_0;
                    }
                    else if (str_eq_cstr(f->val->sval, "1"))
                    {
                        prof->opt = TNCC_OPT_1;
                    }
                    else if (str_eq_cstr(f->val->sval, "2"))
                    {
                        prof->opt = TNCC_OPT_2;
                    }
                    else if (str_eq_cstr(f->val->sval, "3"))
                    {
                        prof->opt = TNCC_OPT_3;
                    }
                    else if (str_eq_cstr(f->val->sval, "s") ||
                             str_eq_cstr(f->val->sval, "S"))
                    {
                        prof->opt = TNCC_OPT_S;
                    }
                    else if (str_eq_cstr(f->val->sval, "z") ||
                             str_eq_cstr(f->val->sval, "Z"))
                    {
                        prof->opt = TNCC_OPT_Z;
                    }
                    else
                    {
                        Diag d = {
                            .stage       = DIAG_BUILD,
                            .title       = "invalid 'opt' level in tinoc.tncc",
                            .primary     = f->val->span,
                            .primary_msg = "expected 0, 1, 2, 3, 's', or 'z'",
                        };
                        diag_emit(&d);
                    }
                }
                else
                {
                    Diag d = {
                        .stage       = DIAG_BUILD,
                        .title       = "invalid type for 'profiles.*.opt'",
                        .primary     = f->val->span,
                        .primary_msg = "expected integer (0..3) or string "
                                       "('0'..'3', 's', 'z')",
                    };
                    diag_emit(&d);
                }
            }
            else if (str_eq_cstr(f->key, "debug_info"))
            {
                tncc_expect_kind(f->val, TNCC_V_BOOL, "profiles.*.debug_info");
                prof->debug_info = f->val->bval ? 1 : 0;
            }
            else if (str_eq_cstr(f->key, "lto"))
            {
                if (f->val->kind == TNCC_V_BOOL)
                {
                    prof->lto = f->val->bval ? TNCC_LTO_FULL : TNCC_LTO_NONE;
                }
                else if (f->val->kind == TNCC_V_STR)
                {
                    if (str_eq_cstr(f->val->sval, "none") ||
                        str_eq_cstr(f->val->sval, "off") ||
                        str_eq_cstr(f->val->sval, "false"))
                    {
                        prof->lto = TNCC_LTO_NONE;
                    }
                    else if (str_eq_cstr(f->val->sval, "thin"))
                    {
                        prof->lto = TNCC_LTO_THIN;
                    }
                    else if (str_eq_cstr(f->val->sval, "full") ||
                             str_eq_cstr(f->val->sval, "fat") ||
                             str_eq_cstr(f->val->sval, "true"))
                    {
                        prof->lto = TNCC_LTO_FULL;
                    }
                    else
                    {
                        Diag d = {
                            .stage   = DIAG_BUILD,
                            .title   = "invalid 'lto' mode in tinoc.tncc",
                            .primary = f->val->span,
                            .primary_msg =
                                "expected false, true, 'thin', or 'full'",
                        };
                        diag_emit(&d);
                    }
                }
                else
                {
                    Diag d = {
                        .stage       = DIAG_BUILD,
                        .title       = "invalid type for 'profiles.*.lto'",
                        .primary     = f->val->span,
                        .primary_msg = "expected bool or string ('thin' | "
                                       "'full' | 'none')",
                    };
                    diag_emit(&d);
                }
            }
            else if (str_eq_cstr(f->key, "strip"))
            {
                tncc_expect_kind(f->val, TNCC_V_BOOL, "profiles.*.strip");
                prof->strip = f->val->bval ? 1 : 0;
            }
            else if (str_eq_cstr(f->key, "c_flags"))
            {
                tncc_read_str_array(
                    arena,
                    f->val,
                    "profiles.*.c_flags",
                    &prof->c_flags
                );
            }
            else
            {
                tncc_unknown_key(
                    f,
                    "profiles",
                    ALLOWED,
                    sizeof(ALLOWED) / sizeof(ALLOWED[0])
                );
            }
        }
        cur = cur->next = prof;
    }

    cfg->profiles = head.next;
}

static void
tncc_parse_features(Arena *arena, const TnccVal *obj, TinocConfig *cfg)
{
    tncc_expect_kind(obj, TNCC_V_OBJ, "features");
    cfg->has_features = true;

    TnccFeature  head = {};
    TnccFeature *cur  = &head;

    for (const TnccField *ff = obj->fields; ff != nullptr; ff = ff->next)
    {
        TnccFeature *feat = arena_push(arena, TnccFeature);
        *feat = (TnccFeature){ .name = arena_push_str(arena, ff->key) };
        tncc_read_str_array(arena, ff->val, "features.*", &feat->implies);
        cur = cur->next = feat;
    }

    cfg->features = head.next;
}

static void
tncc_parse_target_cfgs(Arena *arena, const TnccVal *obj, TinocConfig *cfg)
{
    tncc_expect_kind(obj, TNCC_V_OBJ, "target");
    static const char *const ALLOWED[] = {
        "sysroot", "links", "c_flags", "c_sources", "c_includes", "pkg_config",
    };

    TnccTargetCfg  head = {};
    TnccTargetCfg *cur  = &head;

    for (const TnccField *tf = obj->fields; tf != nullptr; tf = tf->next)
    {
        tncc_expect_kind(tf->val, TNCC_V_OBJ, "target.*");
        TnccTargetCfg *tc = arena_push(arena, TnccTargetCfg);
        *tc               = (TnccTargetCfg){
                          .key = arena_push_str(arena, tf->key),
        };

        for (const TnccField *f = tf->val->fields; f != nullptr; f = f->next)
        {
            if (str_eq_cstr(f->key, "sysroot"))
            {
                tncc_expect_kind(f->val, TNCC_V_STR, "target.*.sysroot");
                tc->sysroot = arena_push_str(arena, f->val->sval);
            }
            else if (str_eq_cstr(f->key, "links"))
            {
                tncc_read_str_array(
                    arena,
                    f->val,
                    "target.*.links",
                    &tc->links
                );
            }
            else if (str_eq_cstr(f->key, "c_flags"))
            {
                tncc_read_str_array(
                    arena,
                    f->val,
                    "target.*.c_flags",
                    &tc->c_flags
                );
            }
            else if (str_eq_cstr(f->key, "c_sources"))
            {
                tncc_read_str_array(
                    arena,
                    f->val,
                    "target.*.c_sources",
                    &tc->c_sources
                );
                for (usize i = 0; i < tc->c_sources.len; i++)
                {
                    if (!tncc_is_safe_rel_path(tc->c_sources.items[i], true))
                    {
                        Diag d = {
                            .stage   = DIAG_BUILD,
                            .title   = "invalid path in 'target.*.c_sources'",
                            .primary = f->val->span,
                            .primary_msg = "expected a safe relative path",
                        };
                        diag_emit(&d);
                    }
                }
            }
            else if (str_eq_cstr(f->key, "c_includes"))
            {
                tncc_read_str_array(
                    arena,
                    f->val,
                    "target.*.c_includes",
                    &tc->c_includes
                );
                for (usize i = 0; i < tc->c_includes.len; i++)
                {
                    if (!tncc_is_safe_rel_path(tc->c_includes.items[i], false))
                    {
                        Diag d = {
                            .stage   = DIAG_BUILD,
                            .title   = "invalid path in 'target.*.c_includes'",
                            .primary = f->val->span,
                            .primary_msg = "expected a safe relative path",
                        };
                        diag_emit(&d);
                    }
                }
            }
            else if (str_eq_cstr(f->key, "pkg_config"))
            {
                tncc_read_str_array(
                    arena,
                    f->val,
                    "target.*.pkg_config",
                    &tc->pkg_config
                );
            }
            else
            {
                tncc_unknown_key(
                    f,
                    "target",
                    ALLOWED,
                    sizeof(ALLOWED) / sizeof(ALLOWED[0])
                );
            }
        }
        cur = cur->next = tc;
    }

    cfg->target_cfgs = head.next;
}

static void
tncc_parse_workspace(Arena *arena, const TnccVal *obj, TinocConfig *cfg)
{
    tncc_expect_kind(obj, TNCC_V_OBJ, "workspace");
    static const char *const ALLOWED[] = { "members" };

    for (const TnccField *f = obj->fields; f != nullptr; f = f->next)
    {
        if (str_eq_cstr(f->key, "members"))
        {
            tncc_read_str_array(
                arena,
                f->val,
                "workspace.members",
                &cfg->workspace_members
            );
            for (usize i = 0; i < cfg->workspace_members.len; i++)
            {
                if (!tncc_is_safe_rel_path(
                        cfg->workspace_members.items[i],
                        true
                    ))
                {
                    Diag d = {
                        .stage       = DIAG_BUILD,
                        .title       = "invalid 'workspace.members' path in "
                                       "tinoc.tncc",
                        .primary     = f->val->span,
                        .primary_msg = "expected safe relative paths without "
                                       "'..', '.', or leading '/'",
                    };
                    diag_emit(&d);
                }
            }
        }
        else
        {
            tncc_unknown_key(
                f,
                "workspace",
                ALLOWED,
                sizeof(ALLOWED) / sizeof(ALLOWED[0])
            );
        }
    }
}

bool tncc_find_root(const char *start_dir, char *out_root, usize out_cap)
{
    char cur[PATH_MAX] = {};
    if (start_dir == nullptr || start_dir[0] == '\0')
    {
        start_dir = ".";
    }
    if (realpath(start_dir, cur) == nullptr)
    {
        return false;
    }

    for (;;)
    {
        char cand[PATH_MAX] = {};
        int  n = snprintf(cand, sizeof(cand), "%s/tinoc.tncc", cur);
        if (n > 0 && (usize)n < sizeof(cand) && tncc_file_exists(cand))
        {
            int rn = snprintf(out_root, out_cap, "%s", cur);
            if (rn < 0 || (usize)rn >= out_cap)
            {
                return false;
            }
            return true;
        }

        char *slash = strrchr(cur, '/');
        if (slash == nullptr || slash == cur)
        {
            if (strcmp(cur, "/") != 0)
            {
                cur[0] = '/';
                cur[1] = '\0';
                continue;
            }
            return false;
        }
        *slash = '\0';
    }
}

bool tncc_load_file(Arena *arena, const char *path, TinocConfig *out)
{
    FILE *fp = fopen(path, "rb");
    if (fp == nullptr)
    {
        return false;
    }
    struct stat st = {};
    if (fstat(fileno(fp), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        (usize)st.st_size > TNCC_MAX_FILE_SIZE)
    {
        (void)fclose(fp);
        return false;
    }

    usize sz  = (usize)st.st_size;
    char *buf = arena_push_array(arena, char, sz + 1);
    usize rd  = fread(buf, 1, sz, fp);
    (void)fclose(fp);
    if (rd != sz)
    {
        return false;
    }
    buf[sz] = '\0';

    char        real_cfg[PATH_MAX] = {};
    const char *canon_cfg =
        realpath(path, real_cfg) != nullptr ? real_cfg : path;
    Str cfg_path_str = arena_push_str(arena, str_from_cstr(canon_cfg));

    char        root_buf[PATH_MAX] = {};
    const char *slash              = strrchr(canon_cfg, '/');
    if (slash == nullptr)
    {
        (void)snprintf(root_buf, sizeof(root_buf), ".");
    }
    else if (slash == canon_cfg)
    {
        (void)snprintf(root_buf, sizeof(root_buf), "/");
    }
    else
    {
        usize rlen = (usize)(slash - canon_cfg);
        if (rlen >= sizeof(root_buf))
        {
            rlen = sizeof(root_buf) - 1;
        }
        memcpy(root_buf, canon_cfg, rlen);
        root_buf[rlen] = '\0';
    }

    *out = (TinocConfig){
        .root_dir    = arena_push_str(arena, str_from_cstr(root_buf)),
        .config_path = cfg_path_str,
        .version     = STR_LIT("0.1.0"),
        .kind        = TNCC_KIND_BIN,
        .c_std       = STR_LIT("c11"),
        .out_dir     = STR_LIT("tinoc-out"),
        .fmt_style   = FMT_MODERN,
        .test_dir    = STR_LIT("tests"),
    };

    diag_set_source(arena_push_cstr(arena, cfg_path_str), buf);

    TnccParser tp = {
        .arena      = arena,
        .file_label = "tinoc.tncc",
        .src        = buf,
        .p          = buf,
        .end        = buf + sz,
    };

    TnccVal *root = tncc_parse_val_depth(&tp, 0);
    tncc_skip_ws_and_comments(&tp);
    if (tp.p < tp.end)
    {
        Diag d = {
            .stage       = DIAG_PARSE,
            .title       = "unexpected trailing tokens in tinoc.tncc",
            .primary     = tncc_cur_span(&tp),
            .primary_msg = "expected end of file",
        };
        diag_emit(&d);
    }

    tncc_expect_kind(root, TNCC_V_OBJ, "root");

    static const char *const TOP_ALLOWED[] = {
        "package",  "lib",    "bins", "examples", "build", "profiles",
        "features", "target", "fmt",  "test",     "deps",  "workspace",
    };

    for (const TnccField *f = root->fields; f != nullptr; f = f->next)
    {
        if (str_eq_cstr(f->key, "package"))
        {
            tncc_parse_package(arena, f->val, out);
        }
        else if (str_eq_cstr(f->key, "lib"))
        {
            tncc_parse_lib(arena, f->val, out);
        }
        else if (str_eq_cstr(f->key, "bins"))
        {
            out->bins = tncc_parse_targets(arena, f->val, "bins");
        }
        else if (str_eq_cstr(f->key, "examples"))
        {
            out->examples = tncc_parse_targets(arena, f->val, "examples");
        }
        else if (str_eq_cstr(f->key, "build"))
        {
            tncc_parse_build(arena, f->val, out);
        }
        else if (str_eq_cstr(f->key, "profiles"))
        {
            tncc_parse_profiles(arena, f->val, out);
        }
        else if (str_eq_cstr(f->key, "features"))
        {
            tncc_parse_features(arena, f->val, out);
        }
        else if (str_eq_cstr(f->key, "target"))
        {
            tncc_parse_target_cfgs(arena, f->val, out);
        }
        else if (str_eq_cstr(f->key, "fmt"))
        {
            tncc_parse_fmt(arena, f->val, out);
        }
        else if (str_eq_cstr(f->key, "test"))
        {
            tncc_parse_test(arena, f->val, out);
        }
        else if (str_eq_cstr(f->key, "deps"))
        {
            tncc_parse_deps(arena, f->val, out);
        }
        else if (str_eq_cstr(f->key, "workspace"))
        {
            tncc_parse_workspace(arena, f->val, out);
        }
        else
        {
            tncc_unknown_key(
                f,
                "",
                TOP_ALLOWED,
                sizeof(TOP_ALLOWED) / sizeof(TOP_ALLOWED[0])
            );
        }
    }

    if (out->name.len == 0 && out->kind != TNCC_KIND_WORKSPACE)
    {
        Diag d = {
            .stage       = DIAG_BUILD,
            .title       = "missing required 'package.name' in tinoc.tncc",
            .primary     = root->span,
            .primary_msg = "add `package: { name: \"my_app\", ... }`",
        };
        diag_emit(&d);
    }

    if (out->entry.len == 0)
    {
        out->entry = out->kind == TNCC_KIND_LIB ? STR_LIT("src/mod.tnc")
                                                : STR_LIT("src/main.tnc");
    }

    return true;
}

bool tncc_discover_and_load(
    Arena       *arena,
    const char  *start_dir,
    TinocConfig *out
)
{
    char root_dir[PATH_MAX] = {};
    if (!tncc_find_root(start_dir, root_dir, sizeof(root_dir)))
    {
        return false;
    }
    char cfg_path[PATH_MAX] = {};
    int  n = snprintf(cfg_path, sizeof(cfg_path), "%s/tinoc.tncc", root_dir);
    if (n <= 0 || (usize)n >= sizeof(cfg_path))
    {
        return false;
    }
    return tncc_load_file(arena, cfg_path, out);
}

TnccLockEntry *tncc_load_lockfile(Arena *arena, const char *path)
{
    if (path == nullptr || !tncc_file_exists(path))
    {
        return nullptr;
    }

    FILE *fp = fopen(path, "rb");
    if (fp == nullptr)
    {
        diag_fatal(
            DIAG_BUILD,
            "cannot open lockfile '%s': %s",
            path,
            strerror(errno)
        );
    }
    struct stat st = {};
    if (fstat(fileno(fp), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        (usize)st.st_size > TNCC_MAX_FILE_SIZE)
    {
        (void)fclose(fp);
        diag_fatal(DIAG_BUILD, "invalid or unreadable lockfile '%s'", path);
    }

    usize sz  = (usize)st.st_size;
    char *buf = arena_push_array(arena, char, sz + 1);
    usize rd  = fread(buf, 1, sz, fp);
    (void)fclose(fp);
    if (rd != sz)
    {
        diag_fatal(DIAG_BUILD, "failed to read lockfile '%s'", path);
    }
    buf[sz] = '\0';

    diag_set_source(arena_push_cstr(arena, str_from_cstr(path)), buf);

    TnccParser tp = {
        .arena      = arena,
        .file_label = "tinoc.lock",
        .src        = buf,
        .p          = buf,
        .end        = buf + sz,
    };

    jmp_buf       renv   = {};
    volatile bool pushed = false;
    TnccVal      *root   = nullptr;

    diag_suppress_begin();
    pushed = diag_recover_push(&renv);
    if (pushed && setjmp(renv) != 0)
    {
        diag_suppress_end();
        diag_fatal(
            DIAG_BUILD,
            "malformed lockfile '%s' (fix or remove it and run 'tinoc pkg "
            "sync' to regenerate)",
            path
        );
    }

    root = tncc_parse_val_depth(&tp, 0);
    tncc_skip_ws_and_comments(&tp);
    if (pushed)
    {
        diag_recover_pop();
    }
    diag_suppress_end();

    if (root == nullptr || root->kind != TNCC_V_OBJ || tp.p < tp.end)
    {
        diag_fatal(
            DIAG_BUILD,
            "malformed lockfile '%s': expected a single root object",
            path
        );
    }

    TnccLockEntry  head        = {};
    TnccLockEntry *tail        = &head;
    bool           saw_version = false;

    for (const TnccField *f = root->fields; f != nullptr; f = f->next)
    {
        if (str_eq_cstr(f->key, "version"))
        {
            if (f->val->kind != TNCC_V_INT || f->val->ival != 1)
            {
                diag_fatal(
                    DIAG_BUILD,
                    "malformed lockfile '%s': unsupported lockfile version "
                    "(expected 1)",
                    path
                );
            }
            saw_version = true;
            continue;
        }
        if (!str_eq_cstr(f->key, "packages"))
        {
            diag_fatal(
                DIAG_BUILD,
                "malformed lockfile '%s': unknown top-level key '" STR_FMT "'",
                path,
                STR_ARG(f->key)
            );
        }
        if (f->val->kind != TNCC_V_OBJ)
        {
            diag_fatal(
                DIAG_BUILD,
                "malformed lockfile '%s': 'packages' must be an object",
                path
            );
        }
        for (const TnccField *pf = f->val->fields; pf != nullptr; pf = pf->next)
        {
            if (!tncc_is_safe_name(pf->key, true))
            {
                diag_fatal(
                    DIAG_BUILD,
                    "malformed lockfile '%s': invalid package name '" STR_FMT
                    "'",
                    path,
                    STR_ARG(pf->key)
                );
            }
            if (pf->val->kind != TNCC_V_OBJ)
            {
                diag_fatal(
                    DIAG_BUILD,
                    "malformed lockfile '%s': package '" STR_FMT
                    "' must be an object",
                    path,
                    STR_ARG(pf->key)
                );
            }
            TnccLockEntry *lp = arena_push(arena, TnccLockEntry);
            *lp               = (TnccLockEntry){ .name = pf->key };
            for (const TnccField *df = pf->val->fields; df != nullptr;
                 df                  = df->next)
            {
                if (df->val->kind != TNCC_V_STR)
                {
                    diag_fatal(
                        DIAG_BUILD,
                        "malformed lockfile '%s': field '" STR_FMT "." STR_FMT
                        "' must be a string",
                        path,
                        STR_ARG(pf->key),
                        STR_ARG(df->key)
                    );
                }
                if (tncc_has_ctrl_char(df->val->sval))
                {
                    diag_fatal(
                        DIAG_BUILD,
                        "malformed lockfile '%s': control character in "
                        "'" STR_FMT "." STR_FMT "'",
                        path,
                        STR_ARG(pf->key),
                        STR_ARG(df->key)
                    );
                }
                if (str_eq_cstr(df->key, "git"))
                {
                    lp->git = df->val->sval;
                }
                else if (str_eq_cstr(df->key, "tag"))
                {
                    lp->tag = df->val->sval;
                }
                else if (str_eq_cstr(df->key, "branch"))
                {
                    lp->branch = df->val->sval;
                }
                else if (str_eq_cstr(df->key, "rev"))
                {
                    lp->rev = df->val->sval;
                }
                else if (str_eq_cstr(df->key, "fingerprint"))
                {
                    u64 fprint = 0;
                    if (df->val->sval.len > 0 &&
                        !tncc_parse_fingerprint(df->val->sval, &fprint))
                    {
                        diag_fatal(
                            DIAG_BUILD,
                            "malformed lockfile '%s': invalid fingerprint for "
                            "'" STR_FMT "'",
                            path,
                            STR_ARG(pf->key)
                        );
                    }
                    lp->fingerprint = df->val->sval;
                }
                else if (str_eq_cstr(df->key, "sha256"))
                {
                    if (df->val->sval.len > 0)
                    {
                        if (df->val->sval.len != 64)
                        {
                            diag_fatal(
                                DIAG_BUILD,
                                "malformed lockfile '%s': invalid sha256 "
                                "length for '" STR_FMT "'",
                                path,
                                STR_ARG(pf->key)
                            );
                        }
                        for (usize hi = 0; hi < 64; hi++)
                        {
                            unsigned char hc =
                                (unsigned char)df->val->sval.ptr[hi];
                            if (!((hc >= '0' && hc <= '9') ||
                                  (hc >= 'a' && hc <= 'f') ||
                                  (hc >= 'A' && hc <= 'F')))
                            {
                                diag_fatal(
                                    DIAG_BUILD,
                                    "malformed lockfile '%s': invalid sha256 "
                                    "hex for '" STR_FMT "'",
                                    path,
                                    STR_ARG(pf->key)
                                );
                            }
                        }
                    }
                    lp->sha256 = df->val->sval;
                }
                else
                {
                    diag_fatal(
                        DIAG_BUILD,
                        "malformed lockfile '%s': unknown field '" STR_FMT
                        "." STR_FMT "'",
                        path,
                        STR_ARG(pf->key),
                        STR_ARG(df->key)
                    );
                }
            }
            if (lp->git.len == 0 || lp->rev.len == 0)
            {
                diag_fatal(
                    DIAG_BUILD,
                    "malformed lockfile '%s': package '" STR_FMT
                    "' is missing required 'git' or 'rev'",
                    path,
                    STR_ARG(pf->key)
                );
            }
            tail = tail->next = lp;
        }
    }

    if (!saw_version)
    {
        diag_fatal(
            DIAG_BUILD,
            "malformed lockfile '%s': missing required 'version' field",
            path
        );
    }

    return head.next;
}
