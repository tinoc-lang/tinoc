#ifndef TINOC_UNITY_BUILD
#include "lexer.h"
#include "term.h"
#endif

#include <ctype.h>
#include <stdarg.h>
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
        int pos = (int)(loc - current_input);
        (void)fprintf(
            stderr,
            "  %s│%s %s\n",
            term_code(c, ANSI_DIM),
            term_code(c, ANSI_RESET),
            current_input
        );
        (void)fprintf(
            stderr,
            "  %s│%s %*s%s%s^%s ",
            term_code(c, ANSI_DIM),
            term_code(c, ANSI_RESET),
            pos,
            "",
            term_code(c, ANSI_BOLD),
            term_code(c, ANSI_GREEN),
            term_code(c, ANSI_RESET)
        );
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
    return memcmp(tok->loc, op, (usize)tok->len) == 0 && op[tok->len] == '\0';
}

Token *skip(Token *tok, const char *s)
{
    if (!equal(tok, s))
    {
        error_tok(tok, "expected '%s', got '%.*s'", s, tok->len, tok->loc);
    }
    return tok->next;
}

int get_number(const Token *tok)
{
    if (tok->kind != TK_NUM)
    {
        error_tok(tok, "expected a number, got '%.*s'", tok->len, tok->loc);
    }
    return tok->val;
}

static Token *new_token(TokenKind kind, const char *start, const char *end)
{
    Token *tok = (Token *)calloc(1, sizeof(Token));
    if (tok == nullptr)
    {
        error("out of memory");
    }
    tok->kind = kind;
    tok->loc  = start;
    tok->len  = (int)(end - start);
    return tok;
}

Token *lexme(const char *p)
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

        if (isdigit((unsigned char)*p))
        {
            const char *q       = p;
            char       *end_ptr = nullptr;
            long        val     = strtol(p, &end_ptr, 10);
            p                   = end_ptr;

            cur = cur->next = new_token(TK_NUM, q, p);
            cur->val        = (int)val;
            continue;
        }

        if (*p == '+' || *p == '-')
        {
            cur = cur->next = new_token(TK_PUNCT, p, p + 1);
            p++;
            continue;
        }

        error_at(p, "invalid token: '%c'", *p);
    }

    cur->next = new_token(TK_EOF, p, p);
    return head.next;
}
