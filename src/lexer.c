// lexer.c — Converts Tinoc source text into a linked list of tokens,
// attaching `///` doc comments and `//!` module doc comments.

#ifndef TINOC_UNITY_BUILD
#include "lexer.h"
#include "diag.h"
#include "str.h"
#endif

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static Span span_between(const char *start, const char *end)
{
    if (start == nullptr || end == nullptr || end <= start)
    {
        return span_make(start, 0);
    }
    usize diff = (usize)(end - start);
    return span_make(start, diff > (usize)UINT32_MAX ? UINT32_MAX : (u32)diff);
}

static const char *fmt_src_byte(char buf[static 8], unsigned char ch)
{
    if (ch < 0x20U || ch == 0x7FU || (ch >= 0x80U && ch <= 0x9FU) ||
        !isprint(ch))
    {
        (void)snprintf(buf, 8, "\\x%02x", (unsigned int)ch);
        return buf;
    }
    buf[0] = (char)ch;
    buf[1] = '\0';
    return buf;
}

Span tok_span(const Token *tok)
{
    return span_make(tok->loc, tok->len > 0 ? (u32)tok->len : 0);
}

NORETURN void error(const char *fmt, ...)
{
    char    buf[512] = {};
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    diag_fatal(DIAG_LEX, "%s", buf);
}

NORETURN void error_at(const char *loc, const char *fmt, ...)
{
    char    buf[512] = {};
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    diag_error(DIAG_LEX, span_make(loc, 1), "%s", buf);
}

NORETURN void error_tok(const Token *tok, const char *fmt, ...)
{
    char    buf[512] = {};
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    diag_error(DIAG_LEX, tok_span(tok), "%s", buf);
}

bool equal(const Token *tok, const char *op)
{
    return strncmp(tok->loc, op, (size_t)tok->len) == 0 && op[tok->len] == '\0';
}

Token *lex_skip(Token *tok, const char *op)
{
    if (!equal(tok, op))
    {
        error_tok(tok, "expected '%s'", op);
    }
    return tok->next;
}

i64 get_number(const Token *tok)
{
    if (tok->kind != TK_NUM)
    {
        error_tok(tok, "expected a number");
    }
    return tok->val;
}

static bool is_ident_start(char ch)
{
    return isalpha((unsigned char)ch) || ch == '_';
}

static bool is_ident_cont(char ch)
{
    return isalnum((unsigned char)ch) || ch == '_';
}

static bool is_keyword(const Token *tok)
{
    static const char *const KEYWORDS[] = {
        "proc",    "return", "true", "false",  "and",   "or",
        "nullptr", "let",    "mut",  "const",  "if",    "else",
        "while",   "loop",   "for",  "switch", "break", "continue",
        "struct",  "enum",   "type", "extern", "defer", "errdefer",
        "try",     "catch",  "when", "where",
    };

    size_t count = sizeof(KEYWORDS) / sizeof(KEYWORDS[0]);
    for (size_t i = 0; i < count; i++)
    {
        if (equal(tok, KEYWORDS[i]))
        {
            return true;
        }
    }

    return false;
}

static int hex_digit_val(char ch)
{
    if (ch >= '0' && ch <= '9')
    {
        return ch - '0';
    }
    if (ch >= 'a' && ch <= 'f')
    {
        return 10 + (ch - 'a');
    }
    if (ch >= 'A' && ch <= 'F')
    {
        return 10 + (ch - 'A');
    }
    return -1;
}

static i64 read_int_literal(const char **rest, const char *start)
{
    const char *p    = start;
    u64         base = 10;

    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X'))
    {
        base = 16;
        p += 2;
    }
    else if (p[0] == '0' && (p[1] == 'b' || p[1] == 'B'))
    {
        base = 2;
        p += 2;
    }
    else if (p[0] == '0' && (p[1] == 'o' || p[1] == 'O'))
    {
        base = 8;
        p += 2;
    }

    u64   val        = 0;
    usize digits     = 0;
    bool  prev_under = false;

    while (*p != '\0')
    {
        if (*p == '_')
        {
            if (digits == 0 || prev_under)
            {
                error_at(p, "invalid '_' separator in integer literal");
            }
            prev_under = true;
            p++;
            continue;
        }

        int d = hex_digit_val(*p);
        if (d < 0)
        {
            break;
        }

        if ((u64)d >= base)
        {
            error_at(
                p,
                "invalid digit '%c' for base %llu literal",
                *p,
                (unsigned long long)base
            );
        }

        if (val > (UINT64_MAX - (u64)d) / base)
        {
            error_at(start, "integer literal overflows 64 bits");
        }

        val = (val * base) + (u64)d;
        digits++;
        prev_under = false;
        p++;
    }

    if (digits == 0)
    {
        error_at(start, "expected digits after base prefix");
    }

    if (prev_under)
    {
        error_at(p - 1, "trailing '_' in integer literal");
    }

    if (isalpha((unsigned char)*p) || *p == '_')
    {
        char ch_buf[8] = {};
        error_at(
            p,
            "invalid suffix '%s' on integer literal",
            fmt_src_byte(ch_buf, (unsigned char)*p)
        );
    }

    *rest = p;
    return (i64)val;
}

// Parses a base-10 floating-point literal (e.g. 3.14, 1_000.5, 1e-5).
// Strips `_` separators into a stack buffer before calling `strtod`.
static double read_float_literal(const char **rest, const char *start)
{
    const char *p          = start;
    char        buf[128]   = {};
    usize       len        = 0;
    bool        prev_under = false;

    // Integer part
    while (isdigit((unsigned char)*p) || *p == '_')
    {
        if (*p == '_')
        {
            if (prev_under)
            {
                error_at(p, "invalid '_' separator in float literal");
            }
            prev_under = true;
            p++;
            continue;
        }
        if (len + 1 >= sizeof(buf))
        {
            error_at(start, "float literal is too long");
        }
        buf[len++] = *p++;
        prev_under = false;
    }
    if (prev_under)
    {
        error_at(
            p - 1,
            *p == '.' ? "trailing '_' before decimal point"
                      : "trailing '_' in float literal"
        );
    }

    // Fractional part
    if (*p == '.')
    {
        if (len + 1 >= sizeof(buf))
        {
            error_at(start, "float literal is too long");
        }
        buf[len++] = *p++;

        usize frac_digits = 0;
        prev_under        = false;
        while (isdigit((unsigned char)*p) || *p == '_')
        {
            if (*p == '_')
            {
                if (frac_digits == 0 || prev_under)
                {
                    error_at(p, "invalid '_' separator in float literal");
                }
                prev_under = true;
                p++;
                continue;
            }
            if (len + 1 >= sizeof(buf))
            {
                error_at(start, "float literal is too long");
            }
            buf[len++] = *p++;
            frac_digits++;
            prev_under = false;
        }
        if (prev_under)
        {
            error_at(p - 1, "trailing '_' in float literal");
        }
    }

    // Optional exponent part
    if (*p == 'e' || *p == 'E')
    {
        if (len + 1 >= sizeof(buf))
        {
            error_at(start, "float literal is too long");
        }
        buf[len++] = *p++;

        if (*p == '+' || *p == '-')
        {
            if (len + 1 >= sizeof(buf))
            {
                error_at(start, "float literal is too long");
            }
            buf[len++] = *p++;
        }

        usize exp_digits = 0;
        prev_under       = false;
        while (isdigit((unsigned char)*p) || *p == '_')
        {
            if (*p == '_')
            {
                if (exp_digits == 0 || prev_under)
                {
                    error_at(p, "invalid '_' separator in float exponent");
                }
                prev_under = true;
                p++;
                continue;
            }
            if (len + 1 >= sizeof(buf))
            {
                error_at(start, "float literal is too long");
            }
            buf[len++] = *p++;
            exp_digits++;
            prev_under = false;
        }
        if (exp_digits == 0)
        {
            error_at(p, "expected digits in float exponent");
        }
        if (prev_under)
        {
            error_at(p - 1, "trailing '_' in float exponent");
        }
    }

    if (isalpha((unsigned char)*p) || *p == '_')
    {
        char ch_buf[8] = {};
        error_at(
            p,
            "invalid suffix '%s' on float literal",
            fmt_src_byte(ch_buf, (unsigned char)*p)
        );
    }

    char *end  = nullptr;
    errno      = 0;
    double val = strtod(buf, &end);
    if (end != buf + len)
    {
        error_at(start, "invalid floating-point literal");
    }
    if (errno == ERANGE && (val == HUGE_VAL || val == -HUGE_VAL))
    {
        error_at(start, "floating-point literal out of range");
    }

    *rest = p;
    return val;
}

// Peeks ahead from a decimal digit to determine whether the token is a float.
static bool is_float_ahead(const char *p)
{
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X' || p[1] == 'b' ||
                        p[1] == 'B' || p[1] == 'o' || p[1] == 'O'))
    {
        return false;
    }

    while (isdigit((unsigned char)*p) || *p == '_')
    {
        p++;
    }

    if (*p == '.' && isdigit((unsigned char)p[1]))
    {
        return true;
    }
    return *p == 'e' || *p == 'E';
}

static char read_escaped_char(const char **rest, const char *p)
{
    if (*p == '\0')
    {
        error_at(p - 1, "unterminated escape sequence");
    }

    switch (*p)
    {
        case 'n':
            {
                *rest = p + 1;
                return '\n';
            }
        case 'r':
            {
                *rest = p + 1;
                return '\r';
            }
        case 't':
            {
                *rest = p + 1;
                return '\t';
            }
        case '0':
            {
                *rest = p + 1;
                return '\0';
            }
        case '\\':
            {
                *rest = p + 1;
                return '\\';
            }
        case '\'':
            {
                *rest = p + 1;
                return '\'';
            }
        case '"':
            {
                *rest = p + 1;
                return '"';
            }
        case 'x':
            {
                int hi = hex_digit_val(p[1]);
                int lo = p[1] != '\0' ? hex_digit_val(p[2]) : -1;
                if (hi < 0 || lo < 0)
                {
                    error_at(p - 1, "invalid hex escape sequence");
                }
                *rest = p + 3;
                return (char)((hi << 4) | lo);
            }
        default:
            {
                char ch_buf[8] = {};
                error_at(
                    p - 1,
                    "unknown escape sequence '\\%s'",
                    fmt_src_byte(ch_buf, (unsigned char)*p)
                );
            }
    }
}

static int read_punct_len(const char *p)
{
    static const char *const MULTI3[] = {
        "<<=",
        ">>=",
        "..=",
        "...",
    };

    for (usize i = 0; i < sizeof(MULTI3) / sizeof(MULTI3[0]); i++)
    {
        if (strncmp(p, MULTI3[i], 3) == 0)
        {
            return 3;
        }
    }

    static const char *const MULTI2[] = {
        "==", "!=", "<=", ">=", "<<", ">>", "=>", "->", "..", ".*", ".&", ".=",
        "++", "+=", "-=", "*=", "/=", "%=", "&=", "^=", "|=", "&&", "||",
    };

    for (usize i = 0; i < sizeof(MULTI2) / sizeof(MULTI2[0]); i++)
    {
        if (strncmp(p, MULTI2[i], 2) == 0)
        {
            return 2;
        }
    }

    if (strchr("+-*/%&|^~!<>(){}[]:;,.=@#$", *p) != nullptr)
    {
        return 1;
    }

    return 0;
}

static Token *
new_token(Arena *arena, TokenKind kind, const char *start, const char *end)
{
    if (end < start || (usize)(end - start) > (usize)INT_MAX)
    {
        error_at(start, "token exceeds maximum supported length");
    }

    Token *tok = arena_push_array(arena, Token, 1);
    tok->kind  = kind;
    tok->loc   = start;
    tok->len   = (int)(end - start);
    return tok;
}

static void lex_doc_error(Span span, const char *msg, const char *help)
{
    Diag d = {
        .stage       = DIAG_LEX,
        .primary     = span,
        .primary_msg = msg,
        .help        = help,
    };
    if (diag_is_collecting())
    {
        diag_emit_soft(&d);
        return;
    }
    diag_emit(&d);
}

Token *lexme(Arena *arena, const char *p)
{
    Token       head          = {};
    Token      *cur           = &head;
    StrBuilder  doc_sb        = sb_init(arena);
    bool        has_doc       = false;
    const char *doc_start     = nullptr;
    const char *doc_end       = nullptr;
    u32         nl_streak     = 0;
    bool        at_line_start = true;

    while (*p != '\0')
    {
        if (isspace((unsigned char)*p))
        {
            if (*p == '\n')
            {
                nl_streak++;
                at_line_start = true;
                if (nl_streak >= 2 && has_doc)
                {
                    lex_doc_error(
                        span_between(doc_start, doc_end),
                        "detached doc comment ('///') separated from "
                        "declaration by a blank line",
                        "remove the blank line to attach '///' to the "
                        "declaration, use '//!' for module docs, or use '//' "
                        "for a regular comment"
                    );
                    sb_clear(&doc_sb);
                    has_doc   = false;
                    doc_start = nullptr;
                    doc_end   = nullptr;
                }
            }
            p++;
            continue;
        }

        if (p[0] == '/' && p[1] == '/')
        {
            if (p[2] == '!' && p[3] != '!')
            {
                const char *tok_start = p;
                p += 3;
                while (*p != '\0' && *p != '\n')
                {
                    p++;
                }
                const char *raw_end = p;
                while (raw_end > tok_start && raw_end[-1] == '\r')
                {
                    raw_end--;
                }
                if (!at_line_start)
                {
                    lex_doc_error(
                        span_between(tok_start, raw_end),
                        "doc comment cannot appear after code on the same line",
                        "move the doc comment to its own line above the "
                        "declaration, or use '//' for a trailing comment"
                    );
                    continue;
                }

                Str  pending_doc      = STR_EMPTY;
                Span pending_doc_span = {};
                if (has_doc)
                {
                    pending_doc = sb_to_str(&doc_sb, arena);
                    pending_doc_span =
                        span_between(doc_start, doc_end);
                    sb_clear(&doc_sb);
                    has_doc   = false;
                    doc_start = nullptr;
                    doc_end   = nullptr;
                }

                const char *text_start = tok_start + 3;
                if (text_start < raw_end && *text_start == ' ')
                {
                    text_start++;
                }
                const char *text_end = raw_end;
                while (text_end > text_start &&
                       (text_end[-1] == ' ' || text_end[-1] == '\t' ||
                        text_end[-1] == '\r'))
                {
                    text_end--;
                }

                cur = cur->next =
                    new_token(arena, TK_MOD_DOC, tok_start, raw_end);
                cur->str =
                    str_from_parts(text_start, (usize)(text_end - text_start));
                cur->doc      = pending_doc;
                cur->doc_span = pending_doc_span;
                nl_streak     = 0;
                at_line_start = false;
            }
            else if (p[2] == '/' && p[3] != '/')
            {
                const char *line_raw_start = p;
                p += 3;
                while (*p != '\0' && *p != '\n')
                {
                    p++;
                }
                const char *line_raw_end = p;
                while (line_raw_end > line_raw_start &&
                       line_raw_end[-1] == '\r')
                {
                    line_raw_end--;
                }
                if (!at_line_start)
                {
                    lex_doc_error(
                        span_between(line_raw_start, line_raw_end),
                        "doc comment cannot appear after code on the same line",
                        "move the doc comment to its own line above the "
                        "declaration, or use '//' for a trailing comment"
                    );
                    continue;
                }

                const char *line_start = line_raw_start + 3;
                if (line_start < line_raw_end && *line_start == ' ')
                {
                    line_start++;
                }
                const char *line_end = line_raw_end;
                while (line_end > line_start &&
                       (line_end[-1] == ' ' || line_end[-1] == '\t' ||
                        line_end[-1] == '\r'))
                {
                    line_end--;
                }
                if (!has_doc)
                {
                    doc_start = line_raw_start;
                }
                else
                {
                    sb_append_char(&doc_sb, '\n');
                }
                doc_end = line_raw_end;
                sb_append_bytes(
                    &doc_sb,
                    line_start,
                    (usize)(line_end - line_start)
                );
                has_doc       = true;
                nl_streak     = 0;
                at_line_start = false;
            }
            else
            {
                p += 2;
                while (*p != '\0' && *p != '\n')
                {
                    p++;
                }
                if (has_doc)
                {
                    lex_doc_error(
                        span_between(doc_start, doc_end),
                        "doc comment ('///') cannot be followed by a regular "
                        "comment",
                        "place regular '//' comments above '///' or convert "
                        "them to '///'"
                    );
                    sb_clear(&doc_sb);
                    has_doc   = false;
                    doc_start = nullptr;
                    doc_end   = nullptr;
                }
                at_line_start = false;
            }
            continue;
        }

        if (p[0] == '/' && p[1] == '*')
        {
            const char *start = p;
            p += 2;
            u32 depth = 1;
            while (*p != '\0' && depth > 0)
            {
                if (p[0] == '/' && p[1] == '*')
                {
                    depth++;
                    p += 2;
                }
                else if (p[0] == '*' && p[1] == '/')
                {
                    depth--;
                    p += 2;
                }
                else
                {
                    if (*p == '\n')
                    {
                        at_line_start = true;
                    }
                    p++;
                }
            }
            if (depth > 0)
            {
                Diag d = {
                    .stage       = DIAG_LEX,
                    .primary     = span_make(start, 2),
                    .primary_msg = "unclosed block comment",
                    .expected    = "'*/' before end of file",
                };
                diag_emit(&d);
            }
            if (has_doc)
            {
                lex_doc_error(
                    span_between(doc_start, doc_end),
                    "doc comment ('///') cannot be followed by a regular "
                    "comment",
                    "place regular '//' comments above '///' or convert them "
                    "to '///'"
                );
                sb_clear(&doc_sb);
                has_doc   = false;
                doc_start = nullptr;
                doc_end   = nullptr;
            }
            continue;
        }

        Str  pending_doc      = STR_EMPTY;
        Span pending_doc_span = {};
        if (has_doc)
        {
            pending_doc      = sb_to_str(&doc_sb, arena);
            pending_doc_span = span_between(doc_start, doc_end);
            sb_clear(&doc_sb);
            has_doc   = false;
            doc_start = nullptr;
            doc_end   = nullptr;
        }
        nl_streak     = 0;
        at_line_start = false;

        if (isdigit((unsigned char)*p))
        {
            const char *start = p;
            if (is_float_ahead(start))
            {
                double fval = read_float_literal(&p, start);
                cur = cur->next = new_token(arena, TK_FLOAT, start, p);
                cur->fval       = fval;
            }
            else
            {
                i64 val = read_int_literal(&p, start);
                cur = cur->next = new_token(arena, TK_NUM, start, p);
                cur->val        = val;
            }
            cur->doc      = pending_doc;
            cur->doc_span = pending_doc_span;
            continue;
        }

        if (*p == '\'')
        {
            const char *start = p++;
            if (*p == '\0' || *p == '\n' || *p == '\r')
            {
                error_at(start, "unclosed character literal");
            }
            if (*p == '\'')
            {
                error_at(start, "empty character literal");
            }

            char ch = 0;
            if (*p == '\\')
            {
                p++;
                ch = read_escaped_char(&p, p);
            }
            else
            {
                ch = *p++;
            }

            if (*p != '\'')
            {
                error_at(start, "unclosed character literal");
            }
            p++;

            cur = cur->next = new_token(arena, TK_CHAR, start, p);
            cur->val        = (unsigned char)ch;
            cur->doc        = pending_doc;
            cur->doc_span   = pending_doc_span;
            continue;
        }

        if (*p == '"')
        {
            const char *start = p++;
            StrBuilder  sb    = sb_init(arena);

            while (*p != '\0' && *p != '"')
            {
                if (*p == '\n')
                {
                    error_at(start, "unclosed string literal");
                }
                if (*p == '\r')
                {
                    error_at(
                        p,
                        "unescaped carriage return '\\r' in string literal"
                    );
                }
                if (*p == '\\')
                {
                    p++;
                    sb_append_char(&sb, read_escaped_char(&p, p));
                }
                else
                {
                    sb_append_char(&sb, *p++);
                }
            }

            if (*p != '"')
            {
                Diag d = {
                    .stage       = DIAG_LEX,
                    .primary     = span_between(start, p),
                    .primary_msg = "unclosed string literal",
                    .expected    = "closing '\"'",
                };
                diag_emit(&d);
            }

            p++;

            cur = cur->next = new_token(arena, TK_STR, start, p);
            cur->str        = sb_as_str(&sb);
            cur->doc        = pending_doc;
            cur->doc_span   = pending_doc_span;
            continue;
        }

        if (is_ident_start(*p))
        {
            const char *start = p;
            while (is_ident_cont(*p))
            {
                p++;
            }

            cur = cur->next = new_token(arena, TK_IDENT, start, p);
            if (is_keyword(cur))
            {
                cur->kind = TK_KEYWORD;
            }
            cur->doc      = pending_doc;
            cur->doc_span = pending_doc_span;
            continue;
        }

        int punct_len = read_punct_len(p);
        if (punct_len > 0)
        {
            cur = cur->next = new_token(arena, TK_PUNCT, p, p + punct_len);
            cur->doc        = pending_doc;
            cur->doc_span   = pending_doc_span;
            p += punct_len;
            continue;
        }

        unsigned char bad = (unsigned char)*p;
        if (bad >= 0x20U && bad != 0x7FU && !(bad >= 0x80U && bad <= 0x9FU) &&
            isprint(bad))
        {
            error_at(p, "invalid token: '%c'", *p);
        }
        error_at(p, "invalid token: \\x%02x", (unsigned int)bad);
    }

    if (has_doc)
    {
        lex_doc_error(
            span_between(doc_start, doc_end),
            "dangling doc comment ('///') at end of file",
            "attach '///' directly above a declaration, or use '//' for a "
            "regular comment"
        );
    }

    cur->next = new_token(arena, TK_EOF, p, p);
    return head.next;
}
