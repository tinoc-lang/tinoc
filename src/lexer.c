#ifndef TINOC_UNITY_BUILD
#include "lexer.h"
#include "str.h"
#include "term.h"
#endif

#include <ctype.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *current_input = nullptr;

NORETURN void error(const char *fmt, ...)
{
    bool    c = term_has_color(STDERR_FILENO);
    va_list ap;
    va_start(ap, fmt);
    (void)fprintf(
        stderr,
        "%s%serror:%s ",
        term_code(c, ANSI_BOLD),
        term_code(c, ANSI_RED),
        term_code(c, ANSI_RESET)
    );
    (void)vfprintf(stderr, fmt, ap);
    (void)fprintf(stderr, "\n");
    va_end(ap);
    exit(1);
}

NORETURN [[gnu::format(printf, 2, 0)]]
static void verror_at(const char *loc, const char *fmt, va_list ap)
{
    bool c = term_has_color(STDERR_FILENO);

    if (current_input != nullptr && loc >= current_input)
    {
        const char *line_start = loc;
        while (line_start > current_input && line_start[-1] != '\n')
        {
            line_start--;
        }

        const char *line_end = loc;
        while (*line_end != '\0' && *line_end != '\n')
        {
            line_end++;
        }

        u32 line_num = 1;
        for (const char *scan = current_input; scan < line_start; scan++)
        {
            if (*scan == '\n')
            {
                line_num++;
            }
        }

        int col      = (int)(loc - line_start);
        int line_len = (int)(line_end - line_start);

        char num_buf[16] = {};
        int  gutter_w    = snprintf(num_buf, sizeof(num_buf), "%u", line_num);

        (void)fprintf(
            stderr,
            "%s%serror:%s %s%u:%d:%s ",
            term_code(c, ANSI_BOLD),
            term_code(c, ANSI_RED),
            term_code(c, ANSI_RESET),
            term_code(c, ANSI_BOLD),
            line_num,
            col + 1,
            term_code(c, ANSI_RESET)
        );
        (void)vfprintf(stderr, fmt, ap);
        (void)fprintf(stderr, "\n");

        (void)fprintf(
            stderr,
            "  %s%*u │%s %.*s\n",
            term_code(c, ANSI_DIM),
            gutter_w,
            line_num,
            term_code(c, ANSI_RESET),
            line_len,
            line_start
        );
        (void)fprintf(
            stderr,
            "  %s%*s │%s %*s%s%s^%s\n",
            term_code(c, ANSI_DIM),
            gutter_w,
            "",
            term_code(c, ANSI_RESET),
            col,
            "",
            term_code(c, ANSI_BOLD),
            term_code(c, ANSI_GREEN),
            term_code(c, ANSI_RESET)
        );
        va_end(ap);
        exit(1);
    }

    (void)fprintf(
        stderr,
        "%s%serror:%s ",
        term_code(c, ANSI_BOLD),
        term_code(c, ANSI_RED),
        term_code(c, ANSI_RESET)
    );
    (void)vfprintf(stderr, fmt, ap);
    (void)fprintf(stderr, "\n");
    va_end(ap);
    exit(1);
}

NORETURN void error_at(const char *loc, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    verror_at(loc, fmt, ap);
}

NORETURN void error_tok(const Token *tok, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    verror_at(tok->loc, fmt, ap);
}

bool equal(const Token *tok, const char *op)
{
    return strncmp(tok->loc, op, (size_t)tok->len) == 0 && op[tok->len] == '\0';
}

Token *skip(Token *tok, const char *op)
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
        "proc", "return", "true", "false", "and", "or", "nullptr",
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
        error_at(p, "invalid suffix '%c' on integer literal", *p);
    }

    *rest = p;
    return (i64)val;
}

static char read_escaped_char(const char **rest, const char *p)
{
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
                error_at(p - 1, "unknown escape sequence '\\%c'", *p);
            }
    }
}

static int read_punct_len(const char *p)
{
    static const char *const MULTI[] = {
        "==", "!=", "<=", ">=", "<<", ">>", "=>", ".*",
    };

    size_t count = sizeof(MULTI) / sizeof(MULTI[0]);
    for (size_t i = 0; i < count; i++)
    {
        if (strncmp(p, MULTI[i], 2) == 0)
        {
            return 2;
        }
    }

    if (strchr("+-*/%&|^~!<>(){}[]:;,.=", *p) != nullptr)
    {
        return 1;
    }

    return 0;
}

static Token *
new_token(Arena *arena, TokenKind kind, const char *start, const char *end)
{
    Token *tok = arena_push_array(arena, Token, 1);
    tok->kind  = kind;
    tok->loc   = start;
    tok->len   = (int)(end - start);
    return tok;
}

Token *lexme(Arena *arena, const char *p)
{
    current_input = p;

    Token  head = {};
    Token *cur  = &head;

    while (*p != '\0')
    {
        if (isspace((unsigned char)*p))
        {
            p++;
            continue;
        }

        if (p[0] == '/' && p[1] == '/')
        {
            p += 2;
            while (*p != '\0' && *p != '\n')
            {
                p++;
            }
            continue;
        }

        if (p[0] == '/' && p[1] == '*')
        {
            const char *start = p;
            p += 2;
            while (*p != '\0' && !(p[0] == '*' && p[1] == '/'))
            {
                p++;
            }
            if (*p == '\0')
            {
                error_at(start, "unclosed block comment");
            }
            p += 2;
            continue;
        }

        if (isdigit((unsigned char)*p))
        {
            const char *start = p;
            i64         val   = read_int_literal(&p, start);
            cur = cur->next = new_token(arena, TK_NUM, start, p);
            cur->val        = val;
            continue;
        }

        if (*p == '\'')
        {
            const char *start = p++;
            if (*p == '\0' || *p == '\n')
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
                error_at(start, "unclosed string literal");
            }
            p++;

            cur = cur->next = new_token(arena, TK_STR, start, p);
            cur->str        = sb_as_str(&sb);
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
            continue;
        }

        int punct_len = read_punct_len(p);
        if (punct_len > 0)
        {
            cur = cur->next = new_token(arena, TK_PUNCT, p, p + punct_len);
            p += punct_len;
            continue;
        }

        error_at(p, "invalid token: '%c'", *p);
    }

    cur->next = new_token(arena, TK_EOF, p, p);
    return head.next;
}
