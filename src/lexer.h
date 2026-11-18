#pragma once

#include "types.h"

typedef enum
{
    TK_PUNCT, // Punctuators
    TK_NUM,   // Numeric literals
    TK_EOF,   // End-of-file markers
} TokenKind;

typedef struct Token Token;

struct Token
{
    TokenKind   kind; // Token kind
    Token      *next; // Next token
    int         val;  // If kind is TK_NUM, its value
    const char *loc;  // Token location
    int         len;  // Token length
};

// Reports an error and exits.
NORETURN [[gnu::format(printf, 1, 2)]]
void error(const char *fmt, ...);

// Reports an error location and exit.
static void verror_at(char *loc, char *fmt, va_list ap);

static void error_at(char *loc, char *fmt, ...);

static void error_tok(Token *tok, char *fmt, ...);

// Consumes the current token if it matches `op`.
bool equal(const Token *tok, const char *op);

// Ensures that the current token is `s` and returns the next token.
Token *skip(Token *tok, const char *s);

// Ensures that the current token is TK_NUM and returns its value.
int get_number(const Token *tok);

// Tokenizes `p` and returns a linked list of tokens.
Token *lexme(const char *p);
