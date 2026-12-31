// fmt.c — Parses and formats `.tnc` files in `modern` or `classic` style
// while preserving comments and doc comments.

#ifndef TINOC_UNITY_BUILD
#include "fmt.h"
#include "diag.h"
#include "lexer.h"
#include "parser.h"
#include "str.h"
#include "vec.h"
#endif

#include <ctype.h>
#include <string.h>

typedef enum
{
    BRACE_BLOCK = 0,
    BRACE_ENUM,
    BRACE_STRUCT_LIT_INLINE,
    BRACE_STRUCT_LIT_MULTI,
    BRACE_IMPORT_GROUP,
    BRACE_EXTERN_IMPORT,
} BraceKind;

enum
{
    DELIM_BRACE_HAS_NL     = 1 << 0,
    DELIM_PROC_LPAREN_RECV = 1 << 1,
};

typedef struct
{
    Arena       *arena;
    StrBuilder   sb;
    FmtStyle     style;
    u32          indent;
    bool         at_line_start;
    bool         pending_space;
    bool         just_opened_block;
    bool         in_sys_header;
    bool         in_import_stmt;
    bool         in_extern_import;
    bool         in_enum_decl;
    bool         in_for_header;
    bool         last_closed_bracket_is_index;
    u32          paren_depth;
    u32          bracket_depth;
    const Token *paren_before_lparen[64];
    const Token *paren_before_chain[64];
    const Token *ident_chain_before;
    usize        paren_track_depth;
    bool         last_rparen_is_generic_struct_lit;
    u8          *delim_flags;
    usize        tok_count;
    Vec(BraceKind) brace_stack;
    Vec(bool) bracket_is_index;
} Fmt;

static bool tok_is(const Token *t, const char *s)
{
    return t != nullptr && equal(t, s);
}

static bool has_newline_between(const char *a, const char *b)
{
    for (const char *p = a; p < b; p++)
    {
        if (*p == '\n')
        {
            return true;
        }
    }
    return false;
}

static bool has_comment_between(const char *a, const char *b)
{
    if (a == nullptr || b == nullptr || a >= b)
    {
        return false;
    }
    for (const char *p = a; (usize)(b - p) >= 2; p++)
    {
        if (p[0] == '/' && (p[1] == '/' || p[1] == '*'))
        {
            return true;
        }
    }
    return false;
}

static bool has_same_line_comment(const char *start, const char *end)
{
    if (start == nullptr || end == nullptr || start >= end)
    {
        return false;
    }
    const char *p = start;
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r'))
    {
        p++;
    }
    return (usize)(end - p) >= 2 && p[0] == '/' && (p[1] == '/' || p[1] == '*');
}

static BraceKind current_brace_kind(const Fmt *f)
{
    return f->brace_stack.len > 0 ? vec_last(f->brace_stack) : BRACE_BLOCK;
}

static bool is_primitive_type_tok(const Token *t)
{
    if (t == nullptr)
    {
        return false;
    }
    return equal(t, "i8") || equal(t, "i16") || equal(t, "i32") ||
           equal(t, "i64") || equal(t, "isize") || equal(t, "u8") ||
           equal(t, "u16") || equal(t, "u32") || equal(t, "u64") ||
           equal(t, "usize") || equal(t, "f32") || equal(t, "f64") ||
           equal(t, "bool") || equal(t, "char") || equal(t, "void") ||
           equal(t, "str") || equal(t, "c_str") || equal(t, "c_int") ||
           equal(t, "c_uint") || equal(t, "c_short") || equal(t, "c_ushort") ||
           equal(t, "c_long") || equal(t, "c_ulong") ||
           equal(t, "c_longlong") || equal(t, "c_ulonglong") ||
           equal(t, "c_char") || equal(t, "c_schar") || equal(t, "c_uchar") ||
           equal(t, "va_list");
}

static void fmt_newline(Fmt *f)
{
    while (f->sb.len > 0 && (f->sb.items[f->sb.len - 1] == ' ' ||
                             f->sb.items[f->sb.len - 1] == '\t'))
    {
        f->sb.len--;
        f->sb.items[f->sb.len] = '\0';
    }
    sb_append_char(&f->sb, '\n');
    f->at_line_start = true;
    f->pending_space = false;
}

static void fmt_ensure_indent(Fmt *f, u32 extra_indent)
{
    if (f->at_line_start)
    {
        sb_append_indent(&f->sb, f->indent + extra_indent);
        f->at_line_start = false;
        f->pending_space = false;
    }
    else if (f->pending_space)
    {
        sb_append_char(&f->sb, ' ');
        f->pending_space = false;
    }
}

static void fmt_emit_raw(Fmt *f, const char *ptr, usize len)
{
    sb_append_bytes(&f->sb, ptr, len);
    f->at_line_start     = false;
    f->pending_space     = false;
    f->just_opened_block = false;
}

// Emits a single-line comment, normalizing `///` and `//!` doc comments:
// - Empty doc line (`///` or `//!`) emits bare prefix with no trailing space.
// - Non-empty doc line without a space after `///`/`//!` inserts a single
// space.
// - Extra indentation after the first space is preserved for Markdown blocks.
// - Banner comments (`////`, `//!!`) and regular `//` comments are emitted
// verbatim.
static void fmt_emit_line_comment(Fmt *f, const char *p, const char *trim)
{
    usize len    = (usize)(trim - p);
    bool  is_doc = len >= 3 && p[0] == '/' && p[1] == '/' &&
                  ((p[2] == '/' && !(len >= 4 && p[3] == '/')) ||
                   (p[2] == '!' && !(len >= 4 && p[3] == '!')));
    if (is_doc)
    {
        const char *body = p + 3;
        if (body == trim)
        {
            fmt_emit_raw(f, p, 3);
        }
        else if (*body == ' ')
        {
            fmt_emit_raw(f, p, len);
        }
        else
        {
            fmt_emit_raw(f, p, 3);
            fmt_emit_raw(f, " ", 1);
            fmt_emit_raw(f, body, (usize)(trim - body));
        }
        return;
    }
    fmt_emit_raw(f, p, len);
}

// Scans a block comment starting at `start` (`/*`), tracking nested `/* ... */`
// comments so inner `*/` tokens do not prematurely terminate the outer comment.
static const char *scan_block_comment_end(const char *start, const char *end)
{
    const char *c_end = start + 2;
    u32         depth = 1;
    while (c_end < end && depth > 0)
    {
        if (c_end + 1 < end && c_end[0] == '/' && c_end[1] == '*')
        {
            depth++;
            c_end += 2;
        }
        else if (c_end + 1 < end && c_end[0] == '*' && c_end[1] == '/')
        {
            depth--;
            c_end += 2;
        }
        else
        {
            c_end++;
        }
    }
    return c_end;
}

// Emits comments and preserves at most 1 intentional blank line in [start,
// end). Returns true if at least one newline was present in the gap.
static bool fmt_needs_space_before_inline_comment(const Fmt *f)
{
    if (f->sb.len == 0)
    {
        return false;
    }
    char last = f->sb.items[f->sb.len - 1];
    return last != '(' && last != '[' && last != ' ' && last != '\t' &&
           last != '\n';
}

static bool fmt_needs_space_after_inline_comment(const Token *next_tok)
{
    if (next_tok == nullptr || next_tok->kind == TK_EOF)
    {
        return false;
    }
    return !equal(next_tok, ")") && !equal(next_tok, "]") &&
           !equal(next_tok, ",") && !equal(next_tok, ";");
}

static bool is_horiz_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f';
}

static bool fmt_emit_gap(
    Fmt         *f,
    const char  *start,
    const char  *end,
    bool         is_file_start,
    const Token *next_tok,
    u32          wrap_extra
)
{
    const char *p              = start;
    bool        saw_newline    = false;
    u32         blank_newlines = 0;
    bool        next_is_rbrace = tok_is(next_tok, "}");

    // 1. Handle trailing same-line comment (before first '\n')
    if (!is_file_start && !f->at_line_start)
    {
        const char *q = p;
        while (q < end && is_horiz_space(*q))
        {
            q++;
        }
        if (q + 1 < end && q[0] == '/' && q[1] == '/')
        {
            const char *c_end = q;
            while (c_end < end && *c_end != '\n')
            {
                c_end++;
            }
            const char *trim = c_end;
            while (trim > q && is_horiz_space(trim[-1]))
            {
                trim--;
            }
            bool was_opened  = f->just_opened_block;
            f->pending_space = false;
            if (fmt_needs_space_before_inline_comment(f))
            {
                sb_append_char(&f->sb, ' ');
            }
            fmt_emit_raw(f, q, (usize)(trim - q));
            fmt_newline(f);
            f->just_opened_block = was_opened;
            p           = (c_end < end && *c_end == '\n') ? c_end + 1 : c_end;
            saw_newline = true;
        }
        else if (q + 1 < end && q[0] == '/' && q[1] == '*')
        {
            const char *c_end      = scan_block_comment_end(q, end);
            bool        was_opened = f->just_opened_block;
            f->pending_space       = false;
            if (fmt_needs_space_before_inline_comment(f))
            {
                sb_append_char(&f->sb, ' ');
            }
            fmt_emit_raw(f, q, (usize)(c_end - q));
            p                 = c_end;
            const char *after = p;
            while (after < end && is_horiz_space(*after))
            {
                after++;
            }
            if (after < end && *after == '\n')
            {
                fmt_newline(f);
                f->just_opened_block = was_opened;
                p                    = after + 1;
                saw_newline          = true;
            }
            else if (fmt_needs_space_after_inline_comment(next_tok))
            {
                f->pending_space = true;
            }
        }
    }

    // 2. Scan remaining gap for standalone comments and blank lines
    while (p < end)
    {
        if (*p == '\n')
        {
            saw_newline = true;
            blank_newlines++;
            p++;
            continue;
        }
        if (*p == ' ' || *p == '\t' || *p == '\r')
        {
            p++;
            continue;
        }
        if (p + 1 < end && p[0] == '/' && p[1] == '/')
        {
            const char *c_end = p;
            while (c_end < end && *c_end != '\n')
            {
                c_end++;
            }
            const char *trim = c_end;
            while (trim > p &&
                   (trim[-1] == ' ' || trim[-1] == '\t' || trim[-1] == '\r'))
            {
                trim--;
            }
            if (!f->at_line_start)
            {
                fmt_newline(f);
            }
            if (blank_newlines >= 2 && f->sb.len > 0 && !f->just_opened_block)
            {
                if (!(f->sb.len >= 2 && f->sb.items[f->sb.len - 1] == '\n' &&
                      f->sb.items[f->sb.len - 2] == '\n'))
                {
                    fmt_newline(f);
                }
            }
            fmt_ensure_indent(f, wrap_extra);
            fmt_emit_line_comment(f, p, trim);
            fmt_newline(f);
            p           = (c_end < end && *c_end == '\n') ? c_end + 1 : c_end;
            saw_newline = true;
            blank_newlines = 1;
            continue;
        }
        if (p + 1 < end && p[0] == '/' && p[1] == '*')
        {
            const char *c_end = scan_block_comment_end(p, end);
            if (!saw_newline && !f->at_line_start)
            {
                f->pending_space = false;
                if (fmt_needs_space_before_inline_comment(f))
                {
                    sb_append_char(&f->sb, ' ');
                }
                fmt_emit_raw(f, p, (usize)(c_end - p));
                p                 = c_end;
                const char *after = p;
                while (after < end &&
                       (*after == ' ' || *after == '\t' || *after == '\r'))
                {
                    after++;
                }
                if (after < end && *after == '\n')
                {
                    fmt_newline(f);
                    p           = after + 1;
                    saw_newline = true;
                }
                else if (fmt_needs_space_after_inline_comment(next_tok))
                {
                    f->pending_space = true;
                }
                continue;
            }
            if (!f->at_line_start)
            {
                fmt_newline(f);
            }
            if (blank_newlines >= 2 && f->sb.len > 0 && !f->just_opened_block)
            {
                if (!(f->sb.len >= 2 && f->sb.items[f->sb.len - 1] == '\n' &&
                      f->sb.items[f->sb.len - 2] == '\n'))
                {
                    fmt_newline(f);
                }
            }
            fmt_ensure_indent(f, wrap_extra);
            fmt_emit_raw(f, p, (usize)(c_end - p));
            fmt_newline(f);
            p              = c_end;
            saw_newline    = true;
            blank_newlines = 0;
            continue;
        }
        p++;
    }

    // Preserve a single intentional blank line before the next token
    if (blank_newlines >= 2 && f->at_line_start && f->sb.len > 0 &&
        !f->just_opened_block && !next_is_rbrace)
    {
        if (!(f->sb.len >= 2 && f->sb.items[f->sb.len - 1] == '\n' &&
              f->sb.items[f->sb.len - 2] == '\n'))
        {
            fmt_newline(f);
        }
    }

    return saw_newline;
}

static bool is_unary_prev(const Token *prev)
{
    if (prev == nullptr)
    {
        return true;
    }
    if (prev->kind == TK_KEYWORD)
    {
        return equal(prev, "return") || equal(prev, "if") ||
               equal(prev, "when") || equal(prev, "where") ||
               equal(prev, "while") || equal(prev, "switch") ||
               equal(prev, "and") || equal(prev, "or") || equal(prev, "for") ||
               equal(prev, "break") || equal(prev, "mut") ||
               equal(prev, "try") || equal(prev, "catch");
    }

    if (prev->kind != TK_PUNCT)
    {
        return false;
    }
    return equal(prev, "(") || equal(prev, "[") || equal(prev, "{") ||
           equal(prev, ",") || equal(prev, ";") || equal(prev, ":") ||
           equal(prev, "=") || equal(prev, ".=") || equal(prev, "+=") ||
           equal(prev, "-=") || equal(prev, "*=") || equal(prev, "/=") ||
           equal(prev, "%=") || equal(prev, "&=") || equal(prev, "^=") ||
           equal(prev, "|=") || equal(prev, "<<=") || equal(prev, ">>=") ||
           equal(prev, "==") || equal(prev, "!=") || equal(prev, "<") ||
           equal(prev, "<=") || equal(prev, ">") || equal(prev, ">=") ||
           equal(prev, "+") || equal(prev, "++") || equal(prev, "-") ||
           equal(prev, "*") || equal(prev, "/") || equal(prev, "%") ||
           equal(prev, "&") || equal(prev, "|") || equal(prev, "^") ||
           equal(prev, "<<") || equal(prev, ">>") || equal(prev, "!") ||
           equal(prev, "~") || equal(prev, "=>") || equal(prev, "..") ||
           equal(prev, "..=") || equal(prev, "->");
}

static bool is_binary_op(const Token *t)
{
    if (t == nullptr || t->kind != TK_PUNCT)
    {
        return false;
    }
    return equal(t, "=") || equal(t, ".=") || equal(t, "+=") ||
           equal(t, "-=") || equal(t, "*=") || equal(t, "/=") ||
           equal(t, "%=") || equal(t, "&=") || equal(t, "^=") ||
           equal(t, "|=") || equal(t, "<<=") || equal(t, ">>=") ||
           equal(t, "==") || equal(t, "!=") || equal(t, "<") ||
           equal(t, "<=") || equal(t, ">") || equal(t, ">=") || equal(t, "+") ||
           equal(t, "++") || equal(t, "-") || equal(t, "*") || equal(t, "/") ||
           equal(t, "%") || equal(t, "&") || equal(t, "|") || equal(t, "^") ||
           equal(t, "<<") || equal(t, ">>") || equal(t, "=>") || equal(t, "->");
}

static bool is_struct_lit_expr_prefix(const Token *t)
{
    return t != nullptr &&
           (equal(t, "=") || equal(t, "(") || equal(t, ",") || equal(t, "[") ||
            equal(t, "return") || equal(t, "=>") || equal(t, "catch"));
}

static bool is_empty_struct_lit_after_eq(const Token *rbrace)
{
    const Token *after = rbrace != nullptr ? rbrace->next : nullptr;
    if (after == nullptr || after->kind == TK_EOF)
    {
        return false;
    }
    return equal(after, "{") || equal(after, ";") || equal(after, ",") ||
           equal(after, ")") || equal(after, "]") || equal(after, "and") ||
           equal(after, "or") || equal(after, "==") || equal(after, "!=");
}

static bool is_struct_lit_lbrace(
    const Fmt   *f,
    const Token *prev,
    const Token *prev2,
    const Token *tok,
    bool         rparen_is_generic
)
{
    (void)f;
    if (tok_is(prev, "."))
    {
        return true;
    }
    if (prev == nullptr || (prev->kind != TK_IDENT && !equal(prev, ")")))
    {
        return false;
    }
    const Token *n1 = tok->next;
    if (tok_is(n1, ".") && n1->next != nullptr && n1->next->kind == TK_IDENT &&
        tok_is(n1->next->next, "="))
    {
        return true;
    }
    if (tok_is(n1, "}"))
    {
        if (prev->kind == TK_IDENT &&
            (is_struct_lit_expr_prefix(prev2) ||
             ((tok_is(prev2, "==") || tok_is(prev2, "!=")) &&
              is_empty_struct_lit_after_eq(n1))))
        {
            return true;
        }
        if (equal(prev, ")") && rparen_is_generic)
        {
            return true;
        }
    }

    return false;
}

typedef struct
{
    usize idx;
    u64   nl_count;
} OpenBraceInfo;

static void fmt_precompute_delims(Fmt *f, const Token *tokens)
{
    usize count = 0;
    for (const Token *cur = tokens; cur != nullptr && cur->kind != TK_EOF;
         cur              = cur->next)
    {
        count++;
    }
    f->tok_count = count;
    if (count == 0)
    {
        f->delim_flags = nullptr;
        return;
    }

    f->delim_flags = arena_push_array(f->arena, u8, count);

    Vec(OpenBraceInfo) open_braces = {};
    Vec(usize) open_parens         = {};
    const Token *prev              = nullptr;
    u64          nl_count          = 0;
    usize        idx               = 0;

    for (const Token *cur = tokens; cur != nullptr && cur->kind != TK_EOF;
         prev = cur, cur = cur->next, idx++)
    {
        if (prev != nullptr &&
            has_newline_between(prev->loc + prev->len, cur->loc))
        {
            nl_count++;
        }

        if (equal(cur, "{"))
        {
            OpenBraceInfo ob = { .idx = idx, .nl_count = nl_count };
            vec_push(&open_braces, f->arena, ob);
        }
        else if (equal(cur, "}"))
        {
            if (open_braces.len > 0)
            {
                OpenBraceInfo ob = vec_last(open_braces);
                vec_pop(&open_braces);
                if (nl_count > ob.nl_count)
                {
                    f->delim_flags[ob.idx] |= DELIM_BRACE_HAS_NL;
                }
            }
        }
        else if (equal(cur, "("))
        {
            vec_push(&open_parens, f->arena, idx);
        }
        else if (equal(cur, ")"))
        {
            if (open_parens.len > 0)
            {
                usize open_idx = vec_last(open_parens);
                vec_pop(&open_parens);
                if (cur->next != nullptr && cur->next->kind == TK_IDENT)
                {
                    f->delim_flags[open_idx] |= DELIM_PROC_LPAREN_RECV;
                }
            }
        }
    }
}

static bool brace_pair_has_newline(const Fmt *f, usize tok_idx)
{
    return f->delim_flags != nullptr && tok_idx < f->tok_count &&
           (f->delim_flags[tok_idx] & DELIM_BRACE_HAS_NL) != 0;
}

static bool for_is_three_clause(const Token *for_tok)
{
    int          paren                  = 0;
    int          brace                  = 0;
    const Token *before_lparen[64]      = {};
    const Token *before_chain[64]       = {};
    usize        pdepth                 = 0;
    const Token *chain_before           = nullptr;
    bool         last_rparen_is_generic = false;
    const Token *prev                   = for_tok;
    const Token *prev2                  = nullptr;
    const Token *cur                    = for_tok->next;
    while (cur != nullptr && cur->kind != TK_EOF)
    {
        if (equal(cur, "{"))
        {
            if (paren == 0 && brace == 0 &&
                !is_struct_lit_lbrace(
                    nullptr,
                    prev,
                    prev2,
                    cur,
                    last_rparen_is_generic
                ))
            {
                return false;
            }
            brace++;
            chain_before           = nullptr;
            last_rparen_is_generic = false;
        }
        else if (equal(cur, "}"))
        {
            if (brace > 0)
            {
                brace--;
            }
            chain_before           = nullptr;
            last_rparen_is_generic = false;
        }
        else if (equal(cur, "("))
        {
            if (pdepth < 64)
            {
                before_lparen[pdepth] = prev;
                before_chain[pdepth]  = chain_before;
            }
            pdepth++;
            paren++;
            chain_before           = nullptr;
            last_rparen_is_generic = false;
        }
        else if (equal(cur, ")"))
        {
            if (paren > 0)
            {
                paren--;
            }
            last_rparen_is_generic = false;
            if (pdepth > 0)
            {
                pdepth--;
                if (pdepth < 64)
                {
                    const Token *blp = before_lparen[pdepth];
                    const Token *bch = before_chain[pdepth];
                    last_rparen_is_generic =
                        blp != nullptr && blp->kind == TK_IDENT &&
                        (is_struct_lit_expr_prefix(bch) || tok_is(bch, "==") ||
                         tok_is(bch, "!="));
                }
            }
            chain_before = nullptr;
        }
        else if (paren == 0 && brace == 0 && equal(cur, ";"))
        {
            return true;
        }
        else if (cur->kind == TK_IDENT)
        {
            if (!tok_is(prev, "."))
            {
                chain_before = prev;
            }
            last_rparen_is_generic = false;
        }
        else if (!equal(cur, "."))
        {
            chain_before           = nullptr;
            last_rparen_is_generic = false;
        }
        prev2 = prev;
        prev  = cur;
        cur   = cur->next;
    }
    return false;
}

static bool need_space_between(
    const Fmt   *f,
    const Token *prev,
    const Token *prev2,
    const Token *prev3,
    const Token *tok,
    usize        tok_idx
)
{
    if (prev == nullptr || f->at_line_start || prev->kind == TK_MOD_DOC)
    {
        return false;
    }
    if (f->in_sys_header)
    {
        return false;
    }

    bool prev_is_cap =
        prev2 != nullptr && equal(prev2, "->") && prev->kind == TK_IDENT;
    bool prev2_is_cap = prev3 != nullptr && equal(prev3, "->") &&
                        prev2 != nullptr && prev2->kind == TK_IDENT;

    // Always put a space right after `import` (handles `import .mem;` and
    // `import ..shared;`)
    if (equal(prev, "import"))
    {
        return true;
    }

    // `for ; cond; step` (omitted init in 3-clause for)
    if (equal(prev, "for") && equal(tok, ";"))
    {
        return true;
    }

    // Prevent `..` followed by `.` or `=` from merging into `...` or `..=`
    if (equal(prev, "..") && (equal(tok, ".") || equal(tok, "=")))
    {
        return true;
    }

    // Never space after these
    if (equal(prev, "(") || equal(prev, "[") || equal(prev, "@") ||
        equal(prev, "#") || equal(prev, "!") || equal(prev, "~") ||
        equal(prev, "$") || equal(prev, "..") || equal(prev, "..=") ||
        equal(prev, "..."))
    {
        return false;
    }

    // Never space before these
    if (equal(tok, ")") || equal(tok, "]") || equal(tok, ",") ||
        equal(tok, ";") || equal(tok, ".*") || equal(tok, ".&") ||
        equal(tok, "..") || equal(tok, "..="))
    {
        return false;
    }

    // Error union type `E!T` (no space between error enum name and `!`)
    if (equal(tok, "!") && prev->kind == TK_IDENT)
    {
        return false;
    }

    // Colon: `import a.b : X;`, grouped imports `time : Instant, now;`,
    // and `enum IoError : error` / `enum Color : u8` have space before `:`
    if (equal(tok, ":"))
    {
        return f->in_import_stmt || (f->in_enum_decl && f->paren_depth == 0) ||
               current_brace_kind(f) == BRACE_IMPORT_GROUP;
    }
    if (equal(prev, ":"))
    {
        return true;
    }

    // Dot handling:
    // - `a.b`, `a.&.b`, `std.io`, `.mem` -> no space after `.`
    // - `= .Normal`, `= .{`, `catch -> e .NotFound` -> space before `.` when
    // prev is not postfix-capable
    if (equal(prev, "."))
    {
        return false;
    }
    if (equal(tok, "."))
    {
        if (!prev_is_cap &&
            (prev->kind == TK_IDENT || prev->kind == TK_STR ||
             equal(prev, "pkg") || equal(prev, ")") || equal(prev, "]") ||
             equal(prev, ".*") || equal(prev, ".&")))
        {
            return false;
        }
        return true;
    }

    // Function call `foo(` / fn-ptr type `proc(` vs receiver proc `proc (v: T)
    // f(` vs keyword `if (` / `return (` / `catch -> e (`
    if (equal(tok, "("))
    {
        if (equal(prev, "proc"))
        {
            // Distinguish receiver proc `proc (self: T) name(` (space before
            // `(`) from function pointer type `proc(a: T): R` (no space before
            // `(`).
            return f->delim_flags != nullptr && tok_idx < f->tok_count &&
                   (f->delim_flags[tok_idx] & DELIM_PROC_LPAREN_RECV) != 0;
        }
        if (!prev_is_cap &&
            (prev->kind == TK_IDENT || equal(prev, ")") || equal(prev, "]")))
        {
            return false;
        }
        return true;
    }

    // Indexing `a[i]` vs slice/array type `x: []u8`, `= [1, 2]`, `catch -> e [`
    if (equal(tok, "["))
    {
        if (equal(prev, "in"))
        {
            return true;
        }
        if (equal(prev, ")") && tok_is(tok->next, "]"))
        {
            return true;
        }
        if (!prev_is_cap &&
            (prev->kind == TK_IDENT || prev->kind == TK_STR ||
             equal(prev, ")") || equal(prev, "]") || equal(prev, ".*") ||
             equal(prev, ".&") || equal(prev, "*") || equal(prev, "&")))
        {
            return false;
        }
        return true;
    }

    // After `]`: `[]u8`, `[16]u8`, `[]mut u8`, `[*]u8`, `[]*T`, `[]&T` have no
    // space before element type, while indexing `arr[i] * 2` / `arr[i] & mask`
    // keeps spaces around binary operators.
    if (equal(prev, "]"))
    {
        if (!f->last_closed_bracket_is_index &&
            (tok->kind == TK_IDENT || is_primitive_type_tok(tok) ||
             equal(tok, "mut") || equal(tok, "proc") || equal(tok, "*") ||
             equal(tok, "&") || equal(tok, "[") || equal(tok, "$")))
        {
            return false;
        }
        return true;
    }

    // After `.*` or `.&`: space before binary ops / keywords (`.` / `[` / `(`
    // handled above)
    if (equal(prev, ".*") || equal(prev, ".&"))
    {
        return true;
    }

    // Unary / pointer / reference prefix (`*i32`, `&mut App`, `-1`, `+1`,
    // `[*]u8`, `catch -> e -1`)
    if ((equal(prev, "*") || equal(prev, "&") || equal(prev, "-") ||
         equal(prev, "+")) &&
        (is_unary_prev(prev2) || prev2_is_cap ||
         ((equal(prev, "*") || equal(prev, "&")) && tok_is(prev2, "]") &&
          !f->last_closed_bracket_is_index)))
    {
        if ((equal(prev, "+") && equal(tok, "+")) ||
            (equal(prev, "-") && equal(tok, "-")) ||
            (equal(prev, "&") && equal(tok, "&")))
        {
            return true;
        }
        return false;
    }

    // Binary operators always take spaces (when not unary)
    if (is_binary_op(tok))
    {
        if ((equal(tok, "*") || equal(tok, "&") || equal(tok, "-") ||
             equal(tok, "+")) &&
            is_unary_prev(prev))
        {
            if ((equal(prev, "+") && equal(tok, "+")) ||
                (equal(prev, "-") && equal(tok, "-")) ||
                (equal(prev, "&") && equal(tok, "&")))
            {
                return true;
            }
            if ((equal(tok, "*") || equal(tok, "&")) &&
                (equal(prev, "[") ||
                 ((equal(prev, "*") || equal(prev, "&")) &&
                  (is_unary_prev(prev2) || prev2_is_cap ||
                   (tok_is(prev2, "]") &&
                    !f->last_closed_bracket_is_index)))))
            {
                return false;
            }
            if ((equal(tok, "-") || equal(tok, "+")) && equal(prev, "["))
            {
                return false;
            }
            return true;
        }
        return true;
    }
    if (is_binary_op(prev))
    {
        return true;
    }

    // Comma and semicolon (inside 3-clause for header) always followed by space
    if (equal(prev, ",") || equal(prev, ";"))
    {
        return true;
    }

    // Inline struct literal `{ .x = 1 }` vs empty `{}`
    if (equal(prev, "{"))
    {
        return !equal(tok, "}");
    }
    if (equal(tok, "}"))
    {
        return !equal(prev, "{");
    }

    return true;
}

Str tinoc_format_source(
    Arena      *arena,
    const char *filename,
    const char *source,
    FmtStyle    style
)
{
    if (source == nullptr)
    {
        return STR_EMPTY;
    }
    // 1. Validate syntax via compiler lexer & parser before formatting
    diag_error_count_reset();
    diag_set_source(filename, source);
    Token *tokens = lexme(arena, source);
    (void)parse(arena, tokens);
    if (diag_error_count_get() > 0)
    {
        diag_fatal(
            DIAG_PARSE,
            "cannot format '%s' due to syntax errors",
            filename
        );
    }

    // 2. Format token stream while preserving comments & blank lines
    Fmt f = {
        .arena         = arena,
        .sb            = sb_init(arena),
        .style         = style,
        .indent        = 0,
        .at_line_start = true,
    };

    fmt_precompute_delims(&f, tokens);

    const char  *source_end = source + strlen(source);
    const Token *prev       = nullptr;
    const Token *prev2      = nullptr;
    const Token *prev3      = nullptr;
    usize        tok_idx    = 0;

    for (const Token *tok = tokens; tok != nullptr && tok->kind != TK_EOF;
         prev3 = prev2, prev2 = prev, prev = tok, tok = tok->next, tok_idx++)
    {
        const char *gap_start =
            prev != nullptr ? (prev->loc + prev->len) : source;
        const char *gap_end = tok->loc;

        if (tok->kind == TK_MOD_DOC)
        {
            (void)fmt_emit_gap(&f, gap_start, gap_end, prev == nullptr, tok, 0);
            if (!f.at_line_start)
            {
                fmt_newline(&f);
            }
            fmt_ensure_indent(&f, 0);
            const char *trim = tok->loc + tok->len;
            while (trim > tok->loc &&
                   (trim[-1] == ' ' || trim[-1] == '\t' || trim[-1] == '\r'))
            {
                trim--;
            }
            fmt_emit_line_comment(&f, tok->loc, trim);
            fmt_newline(&f);
            continue;
        }

        bool is_rbrace = equal(tok, "}");
        bool is_lbrace = equal(tok, "{");

        // Handle closing brace before emitting gap so comments inside block
        // stay indented
        if (is_rbrace)
        {
            BraceKind bk = current_brace_kind(&f);

            if (bk == BRACE_STRUCT_LIT_INLINE)
            {
                (
                    void
                )fmt_emit_gap(&f, gap_start, gap_end, prev == nullptr, tok, 0);
                vec_pop(&f.brace_stack);
                if (need_space_between(&f, prev, prev2, prev3, tok, tok_idx))
                {
                    f.pending_space = true;
                }
                fmt_ensure_indent(&f, 0);
                fmt_emit_raw(&f, "}", 1);
                continue;
            }

            (void)fmt_emit_gap(&f, gap_start, gap_end, prev == nullptr, tok, 0);

            vec_pop(&f.brace_stack);
            if (f.indent > 0)
            {
                f.indent--;
            }

            if (!f.at_line_start)
            {
                fmt_newline(&f);
            }
            fmt_ensure_indent(&f, 0);
            fmt_emit_raw(&f, "}", 1);

            const Token *nxt       = tok->next;
            bool         keep_line = false;
            if (bk == BRACE_STRUCT_LIT_MULTI)
            {
                keep_line = tok_is(nxt, ";") || tok_is(nxt, ",") ||
                            tok_is(nxt, ")") || tok_is(nxt, "]");
            }
            else
            {
                if (tok_is(nxt, ",") || tok_is(nxt, ";") || tok_is(nxt, ")") ||
                    (f.style == FMT_MODERN && tok_is(nxt, "else") &&
                     !has_comment_between(tok->loc + tok->len, nxt->loc)))
                {
                    keep_line = true;
                }
            }

            if (!keep_line)
            {
                const char *after = tok->loc + tok->len;
                const char *limit = (nxt != nullptr && nxt->kind != TK_EOF)
                                        ? nxt->loc
                                        : source_end;
                if (!has_same_line_comment(after, limit))
                {
                    fmt_newline(&f);
                }
            }
            continue;
        }

        // Track extra indent for wrapped lines inside `(...)` or `[...]`
        bool is_closing_delim = equal(tok, ")") || equal(tok, "]");
        u32  wrap_extra =
            (!is_closing_delim && (f.paren_depth > 0 || f.bracket_depth > 0))
                 ? 1
                 : 0;

        bool block_pending_nl = f.just_opened_block;
        bool saw_nl           = fmt_emit_gap(
            &f,
            gap_start,
            gap_end,
            prev == nullptr,
            tok,
            wrap_extra
        );
        if (block_pending_nl && !f.at_line_start)
        {
            fmt_newline(&f);
        }

        // Preserve intentional line breaks inside `(...)`, `[...]`, multiline
        // struct literals, enums, and switch arms.
        if (saw_nl && !f.at_line_start)
        {
            bool preserve_nl = false;
            if (f.paren_depth > 0 || f.bracket_depth > 0 || tok_is(prev, ",") ||
                current_brace_kind(&f) == BRACE_STRUCT_LIT_MULTI)
            {
                preserve_nl = true;
            }
            if (preserve_nl)
            {
                fmt_newline(&f);
            }
        }

        // Opening brace `{`
        if (is_lbrace)
        {
            BraceKind bk = BRACE_BLOCK;
            if (f.in_extern_import)
            {
                bk = BRACE_EXTERN_IMPORT;
            }
            else if (f.in_import_stmt)
            {
                bk = BRACE_IMPORT_GROUP;
            }
            else if (f.in_enum_decl)
            {
                bk = BRACE_ENUM;
            }
            else if (is_struct_lit_lbrace(
                         &f,
                         prev,
                         prev2,
                         tok,
                         f.last_rparen_is_generic_struct_lit
                     ))
            {
                bk = brace_pair_has_newline(&f, tok_idx)
                         ? BRACE_STRUCT_LIT_MULTI
                         : BRACE_STRUCT_LIT_INLINE;
            }

            if (bk == BRACE_BLOCK)
            {
                f.in_for_header = false;
            }
            f.in_import_stmt   = false;
            f.in_extern_import = false;
            f.in_enum_decl     = false;

            vec_push(&f.brace_stack, f.arena, bk);

            if (bk == BRACE_STRUCT_LIT_INLINE)
            {
                if (!tok_is(prev, ".") && !f.at_line_start)
                {
                    f.pending_space = true;
                }
                fmt_ensure_indent(&f, wrap_extra);
                fmt_emit_raw(&f, "{", 1);
                continue;
            }

            if (bk == BRACE_STRUCT_LIT_MULTI)
            {
                if (!tok_is(prev, ".") && !f.at_line_start)
                {
                    f.pending_space = true;
                }
                fmt_ensure_indent(&f, wrap_extra);
                fmt_emit_raw(&f, "{", 1);
                {
                    const Token *nxt   = tok->next;
                    const char  *after = tok->loc + tok->len;
                    const char  *limit = (nxt != nullptr && nxt->kind != TK_EOF)
                                             ? nxt->loc
                                             : source_end;
                    if (!has_same_line_comment(after, limit))
                    {
                        fmt_newline(&f);
                    }
                }
                f.indent++;
                f.just_opened_block                 = true;
                f.ident_chain_before                = nullptr;
                f.last_rparen_is_generic_struct_lit = false;
                continue;
            }

            // Normal block `{`
            if (bk == BRACE_IMPORT_GROUP && tok_is(prev, "."))
            {
                fmt_ensure_indent(&f, 0);
                fmt_emit_raw(&f, "{", 1);
            }
            else if (f.style == FMT_CLASSIC)
            {
                if (!f.at_line_start)
                {
                    fmt_newline(&f);
                }
                fmt_ensure_indent(&f, 0);
                fmt_emit_raw(&f, "{", 1);
            }
            else
            {
                if (!f.at_line_start)
                {
                    f.pending_space = true;
                }
                fmt_ensure_indent(&f, 0);
                fmt_emit_raw(&f, "{", 1);
            }

            // Empty block `{}` with no comments inside (modern style)
            const Token *nxt = tok->next;
            if (f.style == FMT_MODERN && tok_is(nxt, "}") &&
                !has_comment_between(tok->loc + 1, nxt->loc))
            {
                fmt_emit_raw(&f, "}", 1);
                vec_pop(&f.brace_stack);
                prev2 = prev;
                prev  = tok;
                tok   = nxt;
                tok_idx++;
                f.ident_chain_before                = nullptr;
                f.last_rparen_is_generic_struct_lit = false;
                if (!tok_is(tok->next, ",") && !tok_is(tok->next, ";") &&
                    !tok_is(tok->next, ")") &&
                    !(tok_is(tok->next, "else") &&
                      !has_comment_between(tok->loc + 1, tok->next->loc)))
                {
                    const char *after = tok->loc + tok->len;
                    const char *limit =
                        (tok->next != nullptr && tok->next->kind != TK_EOF)
                            ? tok->next->loc
                            : source_end;
                    if (!has_same_line_comment(after, limit))
                    {
                        fmt_newline(&f);
                    }
                }
                continue;
            }

            {
                const char *after = tok->loc + tok->len;
                const char *limit = (nxt != nullptr && nxt->kind != TK_EOF)
                                        ? nxt->loc
                                        : source_end;
                if (!has_same_line_comment(after, limit))
                {
                    fmt_newline(&f);
                }
            }
            f.indent++;
            f.just_opened_block                 = true;
            f.ident_chain_before                = nullptr;
            f.last_rparen_is_generic_struct_lit = false;
            continue;
        }

        // System header `<stdio.h>` / `<sys/stat.h>`
        if (equal(tok, "<") && (tok_is(prev, "extern") ||
                                (f.in_extern_import && tok_is(prev, "import")) ||
                                current_brace_kind(&f) == BRACE_EXTERN_IMPORT))
        {
            const Token *scan = tok->next;
            while (scan != nullptr && scan->kind != TK_EOF &&
                   !equal(scan, ";") && !equal(scan, "{"))
            {
                if (equal(scan, ">"))
                {
                    f.in_sys_header = true;
                    break;
                }
                scan = scan->next;
            }
        }

        // Track `import` and `extern import` headers
        if (equal(tok, "import"))
        {
            if (tok_is(prev, "extern"))
            {
                f.in_extern_import = true;
            }
            else
            {
                f.in_import_stmt = true;
            }
        }

        // Track `enum` header (`enum Name : error` / `enum Name : u8`)
        if (equal(tok, "enum"))
        {
            f.in_enum_decl = true;
        }

        // Track 3-clause `for` header
        if (equal(tok, "for") && for_is_three_clause(tok))
        {
            f.in_for_header = true;
        }

        // Track `(` `)` `[` `]` depths (update closing before indenting)
        if (equal(tok, ")"))
        {
            if (f.paren_depth > 0)
            {
                f.paren_depth--;
            }
            f.last_rparen_is_generic_struct_lit = false;
            if (f.paren_track_depth > 0)
            {
                f.paren_track_depth--;
                if (f.paren_track_depth < 64)
                {
                    const Token *blp =
                        f.paren_before_lparen[f.paren_track_depth];
                    const Token *bch =
                        f.paren_before_chain[f.paren_track_depth];
                    bool eq_ctx = (tok_is(bch, "==") || tok_is(bch, "!=")) &&
                                  tok_is(tok->next, "{") &&
                                  tok_is(tok->next->next, "}") &&
                                  is_empty_struct_lit_after_eq(tok->next->next);
                    f.last_rparen_is_generic_struct_lit =
                        blp != nullptr && blp->kind == TK_IDENT &&
                        (is_struct_lit_expr_prefix(bch) || eq_ctx);
                }
            }
            f.ident_chain_before = nullptr;
        }
        else if (equal(tok, "]"))
        {
            if (f.bracket_depth > 0)
            {
                f.bracket_depth--;
            }
            if (f.bracket_is_index.len > 0)
            {
                f.last_closed_bracket_is_index = vec_last(f.bracket_is_index);
                vec_pop(&f.bracket_is_index);
            }
            else
            {
                f.last_closed_bracket_is_index = false;
            }
        }

        // Compute spacing before emitting token
        bool was_sys_start = f.in_sys_header && equal(tok, "<");
        if (was_sys_start)
        {
            if (!f.at_line_start)
            {
                f.pending_space = true;
            }
        }
        else if (need_space_between(&f, prev, prev2, prev3, tok, tok_idx))
        {
            f.pending_space = true;
        }

        u32 line_extra =
            (!is_closing_delim && (f.paren_depth > 0 || f.bracket_depth > 0))
                ? 1
                : 0;
        fmt_ensure_indent(&f, line_extra);
        fmt_emit_raw(&f, tok->loc, (usize)tok->len);

        if (equal(tok, "("))
        {
            if (f.paren_track_depth < 64)
            {
                f.paren_before_lparen[f.paren_track_depth] = prev;
                f.paren_before_chain[f.paren_track_depth] =
                    f.ident_chain_before;
            }
            f.paren_track_depth++;
            f.paren_depth++;
            f.ident_chain_before                = nullptr;
            f.last_rparen_is_generic_struct_lit = false;
        }
        else if (equal(tok, "["))
        {
            f.bracket_depth++;
            bool prev_is_cap = prev2 != nullptr && equal(prev2, "->") &&
                               prev != nullptr && prev->kind == TK_IDENT;
            bool is_idx = false;
            if (!prev_is_cap && prev != nullptr)
            {
                if (equal(prev, "in"))
                {
                    is_idx = false;
                }
                else if (equal(prev, ")") && tok_is(tok->next, "]"))
                {
                    is_idx = false;
                }
                else if (prev->kind == TK_IDENT || prev->kind == TK_STR ||
                         equal(prev, ")") || equal(prev, ".*") ||
                         equal(prev, ".&"))
                {
                    is_idx = true;
                }
                else if (equal(prev, "]"))
                {
                    is_idx = f.last_closed_bracket_is_index;
                }
            }
            vec_push(&f.bracket_is_index, f.arena, is_idx);
        }
        else if (equal(tok, ">") && f.in_sys_header)
        {
            f.in_sys_header = false;
        }

        if (!equal(tok, "(") && !equal(tok, ")"))
        {
            if (tok->kind == TK_IDENT)
            {
                if (!tok_is(prev, "."))
                {
                    f.ident_chain_before = prev;
                }
            }
            else if (!equal(tok, "."))
            {
                f.ident_chain_before = nullptr;
            }
            f.last_rparen_is_generic_struct_lit = false;
        }

        // Tag `#link "m"`, `#c_struct`, `#align 16`, `#export` -> newline after
        // tag
        bool end_tag_line = false;
        if (tok_is(prev, "#"))
        {
            const Token *nxt = tok->next;
            if (!(nxt != nullptr &&
                  (nxt->kind == TK_STR || nxt->kind == TK_NUM)))
            {
                end_tag_line = true;
            }
        }
        else if (tok_is(prev2, "#") &&
                 (tok->kind == TK_STR || tok->kind == TK_NUM))
        {
            end_tag_line = true;
        }

        if (end_tag_line)
        {
            const Token *nxt   = tok->next;
            const char  *after = tok->loc + tok->len;
            const char  *limit =
                (nxt != nullptr && nxt->kind != TK_EOF) ? nxt->loc : source_end;
            if (!has_same_line_comment(after, limit))
            {
                fmt_newline(&f);
            }
        }

        // Semicolon: end statement line (unless inside 3-clause `for` header or
        // trailing comment)
        if (equal(tok, ";"))
        {
            f.in_import_stmt = false;
            f.in_enum_decl   = false;
            if (current_brace_kind(&f) != BRACE_EXTERN_IMPORT)
            {
                f.in_extern_import = false;
            }
            if (!f.in_for_header && f.bracket_depth == 0)
            {
                const Token *nxt   = tok->next;
                const char  *after = tok->loc + tok->len;
                const char  *limit = (nxt != nullptr && nxt->kind != TK_EOF)
                                         ? nxt->loc
                                         : source_end;
                if (!has_same_line_comment(after, limit))
                {
                    fmt_newline(&f);
                }
            }
        }

        // Comma inside `enum { ... }` puts each variant on its own line
        if (equal(tok, ",") && current_brace_kind(&f) == BRACE_ENUM)
        {
            const Token *nxt   = tok->next;
            const char  *after = tok->loc + tok->len;
            const char  *limit =
                (nxt != nullptr && nxt->kind != TK_EOF) ? nxt->loc : source_end;
            if (!has_same_line_comment(after, limit))
            {
                fmt_newline(&f);
            }
        }
    }

    // Emit any trailing comments at EOF
    const char *eof_start = prev != nullptr ? (prev->loc + prev->len) : source;
    const char *eof_end   = source_end;
    (void)fmt_emit_gap(&f, eof_start, eof_end, prev == nullptr, nullptr, 0);

    // Ensure exactly one trailing newline for non-empty files
    while (f.sb.len >= 2 && f.sb.items[f.sb.len - 1] == '\n' &&
           f.sb.items[f.sb.len - 2] == '\n')
    {
        f.sb.len--;
        f.sb.items[f.sb.len] = '\0';
    }
    if (f.sb.len > 0 && f.sb.items[f.sb.len - 1] != '\n')
    {
        sb_append_char(&f.sb, '\n');
    }

    return sb_as_str(&f.sb);
}
