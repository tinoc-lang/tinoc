// lexer.h — Token kinds (`TokenKind`), `Token` struct, and lexer entry
// point (`lexme`) plus token matching helpers.

#pragma once

#include "arena.h"
#include "diag.h"
#include "types.h"

typedef enum
{
    TK_IDENT,   // Identifiers
    TK_PUNCT,   // Punctuators
    TK_KEYWORD, // Reserved keywords
    TK_NUM,     // Integer literals
    TK_FLOAT,   // Floating-point literals
    TK_CHAR,    // Character literals
    TK_STR,     // String literals
    TK_MOD_DOC, // Top-level/module doc comment (`//!`)
    TK_EOF,     // End-of-file markers
} TokenKind;

typedef struct Token Token;

struct Token
{
    TokenKind   kind; // Token kind
    Token      *next; // Next token
    i64         val;  // Integer or character value
    double      fval; // Floating-point value (TK_FLOAT)
    Str         str;  // Decoded string value (TK_STR, TK_MOD_DOC)
    Str         doc;  // Attached `///` doc comments immediately preceding token
    Span        doc_span; // Source span covering the attached `///` block
    const char *loc;      // Token location in source
    int         len;      // Token length in source
};

// Reports a fatal lexer error without a source span.
NORETURN [[gnu::format(printf, 1, 2)]]
void error(const char *fmt, ...);

// Reports a fatal lexer error pointing at `loc`.
NORETURN [[gnu::format(printf, 2, 3)]]
void error_at(const char *loc, const char *fmt, ...);

// Reports a fatal lexer/parser error pointing at `tok`.
NORETURN [[gnu::format(printf, 2, 3)]]
void error_tok(const Token *tok, const char *fmt, ...);

// Returns true if `tok` matches the exact text `op`.
NODISCARD bool equal(const Token *tok, const char *op);

// Expects `tok` to match `op` and returns `tok->next` (errors otherwise).
Token *lex_skip(Token *tok, const char *op);

// Builds a diagnostic `Span` covering `tok`.
NODISCARD Span tok_span(const Token *tok);

// Expects `tok` to be `TK_NUM` and returns its integer value.
NODISCARD i64 get_number(const Token *tok);

// Tokenizes `p` into `arena` and returns a linked list of tokens.
Token *lexme(Arena *arena, const char *p);
