#pragma once

#include "arena.h"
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

// Reports an error at a source pointer location and exits.
NORETURN [[gnu::format(printf, 2, 3)]]
void error_at(const char *loc, const char *fmt, ...);

// Reports an error at a token's location and exits.
NORETURN [[gnu::format(printf, 2, 3)]]
void error_tok(const Token *tok, const char *fmt, ...);

// Consumes the current token if it matches `op`.
bool equal(const Token *tok, const char *op);

// Ensures that the current token is `s` and returns the next token.
Token *skip(Token *tok, const char *s);

// Ensures that the current token is TK_NUM and returns its value.
int get_number(const Token *tok);

// Tokenizes `p` into `arena` and returns a linked list of tokens.
Token *lexme(Arena *arena, const char *p);
