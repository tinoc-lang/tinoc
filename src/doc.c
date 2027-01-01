// doc.c — Offline API documentation generator (`tinoc doc`).
// Extracts `//!` module docs and `///` declaration docs directly from the
// Tinoc parser AST and renders Terminal, JSON (`--json`), Markdown (`--md`),
// and single-file offline HTML (`--html`, Rustdoc + cppreference layout).

#include "doc.h"
#include "arena.h"
#include "diag.h"
#include "lexer.h"
#include "parser.h"
#include "str.h"
#include "term.h"
#include "tncc.h"
#include "types.h"

#include <ctype.h>
#include <dirent.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <direct.h>
#define DOC_STDOUT_FD    1
#define DOC_STDERR_FD    2
#define doc_mkdir_one(p) _mkdir(p)
#else
#include <fcntl.h>
#include <unistd.h>
#define DOC_STDOUT_FD    STDOUT_FILENO
#define DOC_STDERR_FD    STDERR_FILENO
#define doc_mkdir_one(p) mkdir((p), 0755)
#endif

// === Theme ===

typedef struct
{
    const char *bold;
    const char *red;
    const char *green;
    const char *yellow;
    const char *cyan;
    const char *dim;
    const char *reset;
} DocTheme;

static DocTheme doc_theme(bool use_color)
{
    return (DocTheme){
        .bold   = term_code(use_color, ANSI_BOLD),
        .red    = term_code(use_color, ANSI_RED),
        .green  = term_code(use_color, ANSI_GREEN),
        .yellow = term_code(use_color, ANSI_YELLOW),
        .cyan   = term_code(use_color, ANSI_CYAN),
        .dim    = term_code(use_color, ANSI_DIM),
        .reset  = term_code(use_color, ANSI_RESET),
    };
}

// === String & Path Helpers ===

static char doc_ascii_lower(char c)
{
    unsigned char uc = (unsigned char)c;
    if (uc >= 'A' && uc <= 'Z')
    {
        return (char)(uc + ('a' - 'A'));
    }
    return c;
}

static bool doc_streq_ci(const char *a, usize alen, const char *b, usize blen)
{
    if (alen != blen)
    {
        return false;
    }
    for (usize i = 0; i < alen; i++)
    {
        if (doc_ascii_lower(a[i]) != doc_ascii_lower(b[i]))
        {
            return false;
        }
    }
    return true;
}

static bool
doc_starts_with_ci(const char *hay, usize hlen, const char *pre, usize plen)
{
    if (plen > hlen)
    {
        return false;
    }
    return doc_streq_ci(hay, plen, pre, plen);
}

static bool
doc_contains_ci(const char *hay, usize hlen, const char *needle, usize nlen)
{
    if (nlen == 0)
    {
        return true;
    }
    if (nlen > hlen)
    {
        return false;
    }
    usize limit = hlen - nlen;
    for (usize i = 0; i <= limit; i++)
    {
        usize j = 0;
        while (j < nlen &&
               doc_ascii_lower(hay[i + j]) == doc_ascii_lower(needle[j]))
        {
            j++;
        }
        if (j == nlen)
        {
            return true;
        }
    }
    return false;
}

static bool doc_path_is_dir(const char *path)
{
    struct stat st;
    if (path == nullptr || stat(path, &st) != 0)
    {
        return false;
    }
    return S_ISDIR(st.st_mode);
}

static bool doc_path_is_file(const char *path)
{
    struct stat st;
    if (path == nullptr || stat(path, &st) != 0)
    {
        return false;
    }
    return !S_ISDIR(st.st_mode);
}

static char *doc_arena_strdup(Arena *arena, const char *s)
{
    if (s == nullptr)
    {
        return arena_alloc(arena, 1);
    }
    usize len = strlen(s);
    char *dst = (char *)arena_alloc(arena, len + 1);
    memcpy(dst, s, len + 1);
    return dst;
}

static Str doc_sb_to_str(Arena *arena, const StrBuilder *sb)
{
    if (sb->len == 0 || sb->items == nullptr)
    {
        return STR_EMPTY;
    }
    char *dst = (char *)arena_alloc(arena, sb->len + 1);
    memcpy(dst, sb->items, sb->len);
    dst[sb->len] = '\0';
    return str_from_parts(dst, sb->len);
}

static char *
doc_read_entire_file(Arena *arena, const char *path, usize *out_len)
{
    FILE *fp = fopen(path, "rb");
    if (fp == nullptr)
    {
        return nullptr;
    }
    if (fseek(fp, 0, SEEK_END) != 0)
    {
        (void)fclose(fp);
        return nullptr;
    }
    long sz = ftell(fp);
    if (sz < 0)
    {
        (void)fclose(fp);
        return nullptr;
    }
    if (fseek(fp, 0, SEEK_SET) != 0)
    {
        (void)fclose(fp);
        return nullptr;
    }
    usize ulen = (usize)sz;
    char *buf  = (char *)arena_alloc(arena, ulen + 1);
    if (ulen > 0)
    {
        usize nread = fread(buf, 1, ulen, fp);
        buf[nread]  = '\0';
        if (out_len != nullptr)
        {
            *out_len = nread;
        }
    }
    else
    {
        buf[0] = '\0';
        if (out_len != nullptr)
        {
            *out_len = 0;
        }
    }
    (void)fclose(fp);
    return buf;
}

static u32 doc_line_of(const char *src, const char *loc)
{
    if (src == nullptr || loc == nullptr || loc < src)
    {
        return 1;
    }
    u32 line = 1;
    for (const char *p = src; p < loc && *p != '\0'; p++)
    {
        if (*p == '\n')
        {
            line++;
        }
    }
    return line;
}

// Extracts up to `max_lines` source lines starting at `start_line` as
// `"12:pub struct Foo {\n13:    ...\n"` for the HTML `[src]` drawer.
static Str doc_extract_source_snippet(
    Arena      *arena,
    const char *src,
    u32         start_line,
    u32         max_lines
)
{
    if (src == nullptr || start_line == 0 || max_lines == 0)
    {
        return STR_EMPTY;
    }
    const char *p   = src;
    u32         cur = 1;
    while (*p != '\0' && cur < start_line)
    {
        if (*p == '\n')
        {
            cur++;
        }
        p++;
    }
    if (*p == '\0')
    {
        return STR_EMPTY;
    }

    StrBuilder sb        = { .arena = arena };
    u32        count     = 0;
    int        depth     = 0;
    bool       saw_brace = false;
    while (*p != '\0' && count < max_lines)
    {
        const char *line_start = p;
        while (*p != '\0' && *p != '\n' && *p != '\r')
        {
            if (*p == '{')
            {
                depth++;
                saw_brace = true;
            }
            else if (*p == '}')
            {
                depth--;
            }
            p++;
        }
        usize line_len = (usize)(p - line_start);
        if (count > 0)
        {
            sb_append_char(&sb, '\n');
        }
        sb_append_fmt(&sb, "%u:", cur);
        sb_append_bytes(&sb, line_start, line_len);
        if (*p == '\r')
        {
            p++;
        }
        if (*p == '\n')
        {
            p++;
            cur++;
        }
        count++;
        if (saw_brace && depth <= 0)
        {
            break;
        }
    }
    if (saw_brace && depth > 0 && *p != '\0')
    {
        sb_append_cstr(&sb, "\n    : // ... (truncated)");
    }
    return doc_sb_to_str(arena, &sb);
}

// Returns the first non-empty line (trimmed) of a doc string.
static Str doc_first_line(Str doc)
{
    Str s = str_trim(doc);
    if (s.len == 0)
    {
        return STR_EMPTY;
    }
    usize i = 0;
    while (i < s.len && s.ptr[i] != '\n' && s.ptr[i] != '\r')
    {
        i++;
    }
    return str_trim(str_take(s, i));
}

static const char *doc_vis_str(Visibility vis)
{
    switch (vis)
    {
        case VIS_PUB:
            return "pub";
        case VIS_PKG:
            return "pkg";
        case VIS_PRIVATE:
            return "private";
    }
    return "private";
}

// === AST Signature & TypeExpr Pretty-Printer ===

static void doc_fmt_type_expr(StrBuilder *sb, const TypeExpr *te);
static void doc_fmt_type_expr(StrBuilder *sb, const TypeExpr *te);
static void doc_fmt_expr_short(StrBuilder *sb, const Node *n);

static void doc_fmt_gen_params(StrBuilder *sb, const GenericParam *gp)
{
    if (gp == nullptr)
    {
        return;
    }
    sb_append_char(sb, '(');
    bool first = true;
    for (const GenericParam *p = gp; p != nullptr; p = p->next)
    {
        if (!first)
        {
            sb_append_cstr(sb, ", ");
        }
        first = false;
        sb_append_char(sb, '$');
        sb_append_str(sb, p->name);
        if (p->is_const && p->type_expr != nullptr)
        {
            sb_append_cstr(sb, ": ");
            doc_fmt_type_expr(sb, p->type_expr);
        }
        if (p->default_type != nullptr)
        {
            sb_append_cstr(sb, " = ");
            doc_fmt_type_expr(sb, p->default_type);
        }
        else if (p->default_expr != nullptr)
        {
            sb_append_cstr(sb, " = ");
            doc_fmt_expr_short(sb, p->default_expr);
        }
    }
    sb_append_char(sb, ')');
}

static void doc_fmt_expr_short(StrBuilder *sb, const Node *n)
{
    if (n == nullptr)
    {
        return;
    }
    switch (n->kind)
    {
        case ND_NUM:
            sb_append_fmt(sb, "%lld", (long long)n->val);
            break;
        case ND_FLOAT:
            sb_append_fmt(sb, "%g", n->fval);
            break;
        case ND_BOOL:
            sb_append_cstr(sb, n->bool_val ? "true" : "false");
            break;
        case ND_NULL:
            sb_append_cstr(sb, "nullptr");
            break;
        case ND_STR:
            sb_append_char(sb, '"');
            sb_append_str(sb, n->str);
            sb_append_char(sb, '"');
            break;
        case ND_IDENT:
            sb_append_str(sb, n->name);
            break;
        case ND_GENERIC_VAL:
            sb_append_char(sb, '$');
            sb_append_str(sb, n->name);
            break;
        case ND_NEG:
            sb_append_char(sb, '-');
            doc_fmt_expr_short(sb, n->lhs);
            break;
        case ND_ADD:
        case ND_SUB:
        case ND_MUL:
        case ND_DIV:
        case ND_SHL:
        case ND_SHR:
            doc_fmt_expr_short(sb, n->lhs);
            if (n->kind == ND_ADD)
            {
                sb_append_cstr(sb, " + ");
            }
            else if (n->kind == ND_SUB)
            {
                sb_append_cstr(sb, " - ");
            }
            else if (n->kind == ND_MUL)
            {
                sb_append_cstr(sb, " * ");
            }
            else if (n->kind == ND_DIV)
            {
                sb_append_cstr(sb, " / ");
            }
            else if (n->kind == ND_SHL)
            {
                sb_append_cstr(sb, " << ");
            }
            else
            {
                sb_append_cstr(sb, " >> ");
            }
            doc_fmt_expr_short(sb, n->rhs);
            break;
        case ND_MOD:
        case ND_EQ:
        case ND_NE:
        case ND_LT:
        case ND_LE:
        case ND_GT:
        case ND_GE:
        case ND_LOGAND:
        case ND_LOGOR:
            doc_fmt_expr_short(sb, n->lhs);
            if (n->kind == ND_MOD)
            {
                sb_append_cstr(sb, " % ");
            }
            else if (n->kind == ND_EQ)
            {
                sb_append_cstr(sb, " == ");
            }
            else if (n->kind == ND_NE)
            {
                sb_append_cstr(sb, " != ");
            }
            else if (n->kind == ND_LT)
            {
                sb_append_cstr(sb, " < ");
            }
            else if (n->kind == ND_LE)
            {
                sb_append_cstr(sb, " <= ");
            }
            else if (n->kind == ND_GT)
            {
                sb_append_cstr(sb, " > ");
            }
            else if (n->kind == ND_GE)
            {
                sb_append_cstr(sb, " >= ");
            }
            else if (n->kind == ND_LOGAND)
            {
                sb_append_cstr(sb, " and ");
            }
            else
            {
                sb_append_cstr(sb, " or ");
            }
            doc_fmt_expr_short(sb, n->rhs);
            break;
        case ND_NOT:
            sb_append_char(sb, '!');
            doc_fmt_expr_short(sb, n->lhs);
            break;
        case ND_CALL:
            doc_fmt_expr_short(sb, n->lhs);
            sb_append_char(sb, '(');
            for (const Node *a = n->args; a != nullptr; a = a->next)
            {
                if (a != n->args)
                {
                    sb_append_cstr(sb, ", ");
                }
                doc_fmt_expr_short(sb, a);
            }
            sb_append_char(sb, ')');
            break;
        case ND_TYPE_ARG:
            doc_fmt_type_expr(sb, n->type_expr);
            break;
        case ND_FIELD:
            doc_fmt_expr_short(sb, n->lhs);
            sb_append_char(sb, '.');
            sb_append_str(sb, n->name);
            break;
        default:
            sb_append_cstr(sb, "...");
            break;
    }
}

static void
doc_fmt_param_list(StrBuilder *sb, const Param *params, bool is_variadic)
{
    bool first = true;
    for (const Param *p = params; p != nullptr; p = p->next)
    {
        if (!first)
        {
            sb_append_cstr(sb, ", ");
        }
        first = false;
        if (p->is_type_param)
        {
            sb_append_char(sb, '$');
            sb_append_str(sb, p->name);
        }
        else if (p->is_const_param)
        {
            sb_append_char(sb, '$');
            sb_append_str(sb, p->name);
            if (p->type_expr != nullptr)
            {
                sb_append_cstr(sb, ": ");
                doc_fmt_type_expr(sb, p->type_expr);
            }
        }
        else if (p->is_pack)
        {
            sb_append_str(sb, p->name);
            sb_append_cstr(sb, ": ...$");
            if (p->type_expr != nullptr)
            {
                sb_append_str(sb, p->type_expr->name);
            }
            else
            {
                sb_append_cstr(sb, "Args");
            }
        }
        else
        {
            if (p->name.len > 0)
            {
                sb_append_str(sb, p->name);
                sb_append_cstr(sb, ": ");
            }
            doc_fmt_type_expr(sb, p->type_expr);
        }
    }
    if (is_variadic)
    {
        if (!first)
        {
            sb_append_cstr(sb, ", ");
        }
        sb_append_cstr(sb, "...");
    }
}

static void doc_fmt_type_expr(StrBuilder *sb, const TypeExpr *te)
{
    if (te == nullptr)
    {
        sb_append_cstr(sb, "void");
        return;
    }
    switch (te->kind)
    {
        case TYE_NAME:
            if (te->mod_name.len > 0)
            {
                sb_append_str(sb, te->mod_name);
                sb_append_char(sb, '.');
            }
            sb_append_str(sb, te->name);
            break;
        case TYE_PTR:
            sb_append_cstr(sb, te->is_mut ? "*mut " : "*");
            doc_fmt_type_expr(sb, te->inner);
            break;
        case TYE_MPTR:
            sb_append_cstr(sb, te->is_mut ? "[*]mut " : "[*]");
            doc_fmt_type_expr(sb, te->inner);
            break;
        case TYE_REF:
            sb_append_cstr(sb, te->is_mut ? "&mut " : "&");
            doc_fmt_type_expr(sb, te->inner);
            break;
        case TYE_ARRAY:
            sb_append_char(sb, '[');
            doc_fmt_expr_short(sb, te->len_expr);
            sb_append_char(sb, ']');
            doc_fmt_type_expr(sb, te->inner);
            break;
        case TYE_SLICE:
            sb_append_cstr(sb, te->is_mut ? "[]mut " : "[]");
            doc_fmt_type_expr(sb, te->inner);
            break;
        case TYE_ERR_UNION:
            doc_fmt_type_expr(sb, te->err_type);
            sb_append_char(sb, '!');
            doc_fmt_type_expr(sb, te->inner);
            break;
        case TYE_FN:
            sb_append_cstr(sb, "proc(");
            doc_fmt_param_list(sb, te->params, te->is_variadic);
            sb_append_char(sb, ')');
            if (te->inner != nullptr)
            {
                sb_append_cstr(sb, ": ");
                doc_fmt_type_expr(sb, te->inner);
            }
            break;
        case TYE_GENERIC_PARAM:
            sb_append_char(sb, '$');
            sb_append_str(sb, te->name);
            break;
        case TYE_GENERIC_INST:
            if (te->mod_name.len > 0)
            {
                sb_append_str(sb, te->mod_name);
                sb_append_char(sb, '.');
            }
            sb_append_str(sb, te->name);
            sb_append_char(sb, '(');
            {
                bool first = true;
                for (const TypeArg *a = te->type_args; a != nullptr;
                     a                = a->next)
                {
                    if (!first)
                    {
                        sb_append_cstr(sb, ", ");
                    }
                    first = false;
                    if (a->type_expr != nullptr)
                    {
                        doc_fmt_type_expr(sb, a->type_expr);
                    }
                    else if (a->expr != nullptr)
                    {
                        doc_fmt_expr_short(sb, a->expr);
                    }
                }
            }
            sb_append_char(sb, ')');
            break;
    }
}

static void doc_fmt_tags(StrBuilder *sb, const Tag *tags, bool multiline)
{
    for (const Tag *t = tags; t != nullptr; t = t->next)
    {
        switch (t->kind)
        {
            case TAG_C_STRUCT:
                sb_append_cstr(sb, "#c_struct");
                break;
            case TAG_EXPORT:
                sb_append_cstr(sb, "#export");
                break;
            case TAG_ALIGN:
                sb_append_fmt(
                    sb,
                    "#align %llu",
                    (unsigned long long)t->int_val
                );
                break;
            case TAG_CNAME:
                sb_append_cstr(sb, "#cname \"");
                sb_append_str(sb, t->str_val);
                sb_append_char(sb, '"');
                break;
            case TAG_LINK:
                sb_append_cstr(sb, "#link \"");
                sb_append_str(sb, t->str_val);
                sb_append_char(sb, '"');
                break;
            case TAG_TEST:
                continue;
        }
        sb_append_char(sb, multiline ? '\n' : ' ');
    }
}

static void doc_fmt_where_clauses(StrBuilder *sb, const Node *wc)
{
    if (wc == nullptr)
    {
        return;
    }
    sb_append_cstr(sb, " where ");
    bool first = true;
    for (const Node *w = wc; w != nullptr; w = w->next)
    {
        if (!first)
        {
            sb_append_cstr(sb, ", ");
        }
        first = false;
        doc_fmt_expr_short(sb, w);
    }
}

static Str doc_fmt_proc_sig(Arena *arena, const Proc *p)
{
    StrBuilder sb = { .arena = arena };
    doc_fmt_tags(&sb, p->tags, false);
    if (p->vis == VIS_PUB)
    {
        sb_append_cstr(&sb, "pub ");
    }
    else if (p->vis == VIS_PKG)
    {
        sb_append_cstr(&sb, "pkg ");
    }
    if (p->is_extern)
    {
        sb_append_cstr(&sb, "extern ");
    }
    sb_append_cstr(&sb, "proc ");
    if (p->is_assoc && p->owner_name.len > 0)
    {
        if (p->recv_kind != RECV_NONE && p->params != nullptr)
        {
            sb_append_char(&sb, '(');
            sb_append_str(&sb, p->params->name);
            sb_append_cstr(&sb, ": ");
            doc_fmt_type_expr(&sb, p->params->type_expr);
            sb_append_cstr(&sb, ") ");
            sb_append_str(&sb, p->name);
            sb_append_char(&sb, '(');
            doc_fmt_param_list(&sb, p->params->next, p->is_variadic);
            sb_append_char(&sb, ')');
        }
        else
        {
            sb_append_str(&sb, p->owner_name);
            doc_fmt_gen_params(&sb, p->owner_gen_params);
            sb_append_char(&sb, '.');
            sb_append_str(&sb, p->name);
            sb_append_char(&sb, '(');
            doc_fmt_param_list(&sb, p->params, p->is_variadic);
            sb_append_char(&sb, ')');
        }
    }
    else
    {
        sb_append_str(&sb, p->name);
        sb_append_char(&sb, '(');
        doc_fmt_param_list(&sb, p->params, p->is_variadic);
        sb_append_char(&sb, ')');
    }
    if (p->ret_type_expr != nullptr)
    {
        sb_append_cstr(&sb, ": ");
        doc_fmt_type_expr(&sb, p->ret_type_expr);
    }
    doc_fmt_where_clauses(&sb, p->where_clauses);
    return doc_sb_to_str(arena, &sb);
}

static Str
doc_fmt_struct_decl(Arena *arena, const StructDecl *sd, bool include_private)
{
    StrBuilder sb = { .arena = arena };
    doc_fmt_tags(&sb, sd->tags, true);
    if (sd->vis == VIS_PUB)
    {
        sb_append_cstr(&sb, "pub ");
    }
    else if (sd->vis == VIS_PKG)
    {
        sb_append_cstr(&sb, "pkg ");
    }
    sb_append_cstr(&sb, sd->is_union ? "union " : "struct ");
    sb_append_str(&sb, sd->name);
    doc_fmt_gen_params(&sb, sd->gen_params);
    doc_fmt_where_clauses(&sb, sd->where_clauses);
    if (sd->is_opaque)
    {
        sb_append_char(&sb, ';');
        return doc_sb_to_str(arena, &sb);
    }
    sb_append_cstr(&sb, " {\n");
    bool has_hidden = false;
    for (const FieldDecl *f = sd->fields; f != nullptr; f = f->next)
    {
        if (!include_private && f->vis != VIS_PUB)
        {
            has_hidden = true;
            continue;
        }
        sb_append_cstr(&sb, "    ");
        if (f->vis == VIS_PUB)
        {
            sb_append_cstr(&sb, "pub ");
        }
        else if (f->vis == VIS_PKG)
        {
            sb_append_cstr(&sb, "pkg ");
        }
        sb_append_str(&sb, f->name);
        sb_append_cstr(&sb, ": ");
        doc_fmt_type_expr(&sb, f->type_expr);
        sb_append_cstr(&sb, ",\n");
    }
    if (has_hidden)
    {
        sb_append_cstr(&sb, "    /* private fields */\n");
    }
    sb_append_char(&sb, '}');
    return doc_sb_to_str(arena, &sb);
}

static Str doc_fmt_enum_decl(Arena *arena, const EnumDecl *ed)
{
    StrBuilder sb = { .arena = arena };
    doc_fmt_tags(&sb, ed->tags, true);
    if (ed->vis == VIS_PUB)
    {
        sb_append_cstr(&sb, "pub ");
    }
    else if (ed->vis == VIS_PKG)
    {
        sb_append_cstr(&sb, "pkg ");
    }
    sb_append_cstr(&sb, "enum ");
    sb_append_str(&sb, ed->name);
    doc_fmt_gen_params(&sb, ed->gen_params);
    if (ed->is_error)
    {
        sb_append_cstr(&sb, " : error");
    }
    else if (ed->backing_type != nullptr)
    {
        sb_append_cstr(&sb, " : ");
        doc_fmt_type_expr(&sb, ed->backing_type);
    }
    doc_fmt_where_clauses(&sb, ed->where_clauses);
    sb_append_cstr(&sb, " {\n");
    for (const VariantDecl *v = ed->variants; v != nullptr; v = v->next)
    {
        sb_append_cstr(&sb, "    ");
        sb_append_str(&sb, v->name);
        if (v->init != nullptr)
        {
            sb_append_cstr(&sb, " = ");
            doc_fmt_expr_short(&sb, v->init);
        }
        sb_append_cstr(&sb, ",\n");
    }
    sb_append_char(&sb, '}');
    return doc_sb_to_str(arena, &sb);
}

static Str doc_fmt_alias_decl(Arena *arena, const TypeAliasDecl *ad)
{
    StrBuilder sb = { .arena = arena };
    if (ad->vis == VIS_PUB)
    {
        sb_append_cstr(&sb, "pub ");
    }
    else if (ad->vis == VIS_PKG)
    {
        sb_append_cstr(&sb, "pkg ");
    }
    sb_append_cstr(&sb, "type ");
    sb_append_str(&sb, ad->name);
    doc_fmt_gen_params(&sb, ad->gen_params);
    doc_fmt_where_clauses(&sb, ad->where_clauses);
    sb_append_cstr(&sb, " = ");
    doc_fmt_type_expr(&sb, ad->target);
    sb_append_char(&sb, ';');
    return doc_sb_to_str(arena, &sb);
}

static Str
doc_fmt_global_decl(Arena *arena, const Node *g, Str *out_type, Str *out_val)
{
    StrBuilder sb = { .arena = arena };
    doc_fmt_tags(&sb, g->tags, false);
    if (g->vis == VIS_PUB)
    {
        sb_append_cstr(&sb, "pub ");
    }
    else if (g->vis == VIS_PKG)
    {
        sb_append_cstr(&sb, "pkg ");
    }
    if (g->is_extern)
    {
        sb_append_cstr(&sb, "extern ");
    }
    if (g->is_const)
    {
        sb_append_cstr(&sb, "const ");
    }
    else if (g->is_mut)
    {
        sb_append_cstr(&sb, "mut ");
    }
    else
    {
        sb_append_cstr(&sb, "let ");
    }
    sb_append_str(&sb, g->name);
    doc_fmt_gen_params(&sb, g->gen_params);
    if (g->type_expr != nullptr)
    {
        StrBuilder tsb = { .arena = arena };
        doc_fmt_type_expr(&tsb, g->type_expr);
        *out_type = doc_sb_to_str(arena, &tsb);
        sb_append_cstr(&sb, ": ");
        sb_append_str(&sb, *out_type);
    }
    else
    {
        *out_type = STR_EMPTY;
    }
    if (g->init != nullptr)
    {
        StrBuilder vsb = { .arena = arena };
        doc_fmt_expr_short(&vsb, g->init);
        *out_val = doc_sb_to_str(arena, &vsb);
        sb_append_cstr(&sb, " = ");
        sb_append_str(&sb, *out_val);
    }
    else
    {
        *out_val = STR_EMPTY;
    }
    sb_append_char(&sb, ';');
    return doc_sb_to_str(arena, &sb);
}

// === Doc Data Model ===

typedef enum
{
    DOC_SYM_STRUCT = 0,
    DOC_SYM_UNION,
    DOC_SYM_ENUM,
    DOC_SYM_ALIAS,
    DOC_SYM_CONST,
    DOC_SYM_PROC,
} DocSymKind;

static const char *doc_sym_kind_str(DocSymKind k)
{
    switch (k)
    {
        case DOC_SYM_STRUCT:
            return "struct";
        case DOC_SYM_UNION:
            return "union";
        case DOC_SYM_ENUM:
            return "enum";
        case DOC_SYM_ALIAS:
            return "type";
        case DOC_SYM_CONST:
            return "const";
        case DOC_SYM_PROC:
            return "proc";
    }
    return "symbol";
}

typedef struct
{
    Str        name;
    Str        type_str;
    Str        doc;
    Visibility vis;
    u32        line;
} DocField;

typedef struct
{
    Str name;
    Str val_str;
    Str doc;
    u32 line;
} DocVariant;

typedef struct
{
    Str        name;
    Str        owner;
    Str        sig;
    Str        doc;
    Str        short_doc;
    Str        source_snippet;
    Visibility vis;
    bool       is_static; // associated proc without receiver (e.g. Arena.init)
    u32        line;
} DocTypeProc;

typedef struct
{
    Str decl;       // e.g. "pub import .bot.{Bot, Config};"
    Str target_mod; // target module path (e.g. "tinocord.bot" or "std.mem")
    Visibility vis;
    u32        line;
} DocReexport;

typedef struct
{
    DocSymKind   kind;
    Str          name;
    Str          full_name; // includes ($T) if generic
    Str          sig;       // concise 1-line signature
    Str          decl;      // multi-line declaration block
    Str          type_str;  // for constants
    Str          val_str;   // for constants
    Str          doc;
    Str          short_doc;
    Str          source_snippet;
    Visibility   vis;
    bool         is_error;
    bool         is_opaque;
    bool         is_extern;
    u32          line;
    DocField    *fields;
    usize        field_count;
    DocVariant  *variants;
    usize        variant_count;
    DocTypeProc *type_procs;
    usize        type_proc_count;
} DocSymbol;

typedef struct
{
    Str          id;        // e.g. "std.mem", "std.collections.vec"
    Str          file_path; // e.g. "std/mem.tnc"
    Str          doc;       // module `//!` doc
    Str          short_doc; // first line of module doc
    DocReexport *reexports;
    usize        reexport_count;
    DocSymbol   *symbols;
    usize        symbol_count;
    usize        struct_count;
    usize        enum_count;
    usize        alias_count;
    usize        const_count;
    usize        proc_count;
} DocModule;

typedef struct
{
    char *abs_path;
    char *display_path;
    char *mod_id;
} DocFileEntry;

typedef struct
{
    DocFileEntry *items;
    usize         count;
    usize         cap;
} DocFileList;

static void
doc_file_list_push(DocFileList *list, char *abs_p, char *disp_p, char *id)
{
    if (list->count >= list->cap)
    {
        usize         ncap = list->cap == 0 ? 32 : list->cap * 2;
        DocFileEntry *nmem =
            (DocFileEntry *)realloc(list->items, ncap * sizeof(DocFileEntry));
        if (nmem == nullptr)
        {
            return;
        }
        list->items = nmem;
        list->cap   = ncap;
    }
    list->items[list->count++] = (DocFileEntry){
        .abs_path     = abs_p,
        .display_path = disp_p,
        .mod_id       = id,
    };
}

static int doc_file_entry_cmp(const void *a, const void *b)
{
    const DocFileEntry *ea = (const DocFileEntry *)a;
    const DocFileEntry *eb = (const DocFileEntry *)b;
    return strcmp(ea->mod_id, eb->mod_id);
}

typedef struct
{
    const char        *title;
    const char        *version;
    const char        *compiler_ver;
    const char        *kind;
    const char        *description;
    const char        *license;
    const char        *repository;
    const char        *homepage;
    StrVec             authors;
    const char        *min_tinoc_ver;
    const char        *readme;
    const char        *root_mod_id;
    const TnccFeature *features;
    const TnccDep     *deps;
    bool               has_manifest;
} DocProjectMeta;

static char *doc_arena_strndup(Arena *arena, const char *s, usize len)
{
    char *copy = (char *)arena_alloc(arena, len + 1);
    if (len > 0 && s != nullptr)
    {
        memcpy(copy, s, len);
    }
    copy[len] = '\0';
    return copy;
}

static char *
doc_read_text_file_capped(Arena *arena, const char *path, usize max_bytes)
{
    FILE *fp = fopen(path, "rb");
    if (fp == nullptr)
    {
        return nullptr;
    }
    if (fseek(fp, 0, SEEK_END) != 0)
    {
        (void)fclose(fp);
        return nullptr;
    }
    long fsz = ftell(fp);
    if (fsz <= 0 || fseek(fp, 0, SEEK_SET) != 0)
    {
        (void)fclose(fp);
        return nullptr;
    }
    usize to_read = (usize)fsz;
    if (to_read > max_bytes)
    {
        to_read = max_bytes;
    }
    char *buf = (char *)arena_alloc(arena, to_read + 1);
    usize n   = fread(buf, 1, to_read, fp);
    (void)fclose(fp);
    buf[n] = '\0';
    return buf;
}

static const char *doc_dir_basename(Arena *arena, const char *dir_path)
{
    char        cwd_buf[1024];
    const char *dir = dir_path;
    if (dir == nullptr || strcmp(dir, ".") == 0)
    {
#ifdef _WIN32
        dir = _getcwd(cwd_buf, (int)sizeof(cwd_buf));
#else
        dir = getcwd(cwd_buf, sizeof(cwd_buf));
#endif
        if (dir == nullptr || dir[0] == '\0')
        {
            return "project";
        }
    }
    usize len = strlen(dir);
    while (len > 1 && (dir[len - 1] == '/' || dir[len - 1] == '\\'))
    {
        len--;
    }
    usize start = len;
    while (start > 0 && dir[start - 1] != '/' && dir[start - 1] != '\\')
    {
        start--;
    }
    if (len == start)
    {
        return "project";
    }
    return doc_arena_strndup(arena, dir + start, len - start);
}

static bool doc_skip_dir_name(const char *name, bool skip_non_src)
{
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
        strcmp(name, ".git") == 0 || strcmp(name, ".tinoc") == 0 ||
        strcmp(name, "out") == 0 || strcmp(name, "tinoc-out") == 0 ||
        strcmp(name, "vendor") == 0 || strcmp(name, "third_party") == 0 ||
        strcmp(name, "node_modules") == 0)
    {
        return true;
    }
    if (skip_non_src)
    {
        return strcmp(name, "examples") == 0 || strcmp(name, "tests") == 0 ||
               strcmp(name, "test") == 0 || strcmp(name, "docs") == 0 ||
               strcmp(name, "scripts") == 0 || strcmp(name, "build") == 0 ||
               strcmp(name, "target") == 0;
    }
    return false;
}

static bool doc_glob_match(const char *pat, const char *str)
{
    while (*pat != '\0')
    {
        if (*pat == '*')
        {
            while (*pat == '*')
            {
                pat++;
            }
            if (*pat == '\0')
            {
                return true;
            }
            for (const char *s = str; *s != '\0'; s++)
            {
                if (doc_glob_match(pat, s))
                {
                    return true;
                }
            }
            return false;
        }
        if (*str == '\0' || (*pat != '?' && *pat != *str))
        {
            return false;
        }
        pat++;
        str++;
    }
    return *str == '\0';
}

static bool doc_is_excluded(
    const char *const *excludes,
    usize              exclude_count,
    const char        *name,
    const char        *disp_path,
    const char        *mod_id
)
{
    for (usize i = 0; i < exclude_count; i++)
    {
        const char *pat = excludes[i];
        if (pat == nullptr || pat[0] == '\0')
        {
            continue;
        }
        bool has_wild =
            (strchr(pat, '*') != nullptr || strchr(pat, '?') != nullptr);
        if (has_wild)
        {
            if ((name != nullptr && doc_glob_match(pat, name)) ||
                (disp_path != nullptr && doc_glob_match(pat, disp_path)) ||
                (mod_id != nullptr && doc_glob_match(pat, mod_id)))
            {
                return true;
            }
        }
        else
        {
            if ((name != nullptr && strcmp(name, pat) == 0) ||
                (disp_path != nullptr && (strcmp(disp_path, pat) == 0 ||
                                          strstr(disp_path, pat) != nullptr)) ||
                (mod_id != nullptr &&
                 (strcmp(mod_id, pat) == 0 || strstr(mod_id, pat) != nullptr)))
            {
                return true;
            }
        }
    }
    return false;
}

static void doc_collect_dir(
    Arena             *arena,
    DocFileList       *out,
    const char        *abs_dir,
    const char        *disp_prefix,
    const char        *mod_prefix,
    const char        *root_entry_file,
    bool               skip_non_src,
    const char *const *excludes,
    usize              exclude_count
)
{
    DIR *dp = opendir(abs_dir);
    if (dp == nullptr)
    {
        return;
    }
    struct dirent *ent = nullptr;
    while ((ent = readdir(dp)) != nullptr)
    {
        const char *name = ent->d_name;
        if (doc_skip_dir_name(name, skip_non_src))
        {
            continue;
        }
        StrBuilder abs_sb = { .arena = arena };
        sb_append_fmt(&abs_sb, "%s/%s", abs_dir, name);
        char *child_abs = doc_arena_strdup(arena, abs_sb.items);

        StrBuilder disp_sb = { .arena = arena };
        if (disp_prefix != nullptr && disp_prefix[0] != '\0')
        {
            sb_append_fmt(&disp_sb, "%s/%s", disp_prefix, name);
        }
        else
        {
            sb_append_cstr(&disp_sb, name);
        }
        char *child_disp = doc_arena_strdup(arena, disp_sb.items);

        if (doc_path_is_dir(child_abs))
        {
            StrBuilder mod_sb = { .arena = arena };
            if (mod_prefix != nullptr && mod_prefix[0] != '\0')
            {
                sb_append_fmt(&mod_sb, "%s.%s", mod_prefix, name);
            }
            else
            {
                sb_append_cstr(&mod_sb, name);
            }
            char *child_mod = doc_arena_strdup(arena, mod_sb.items);
            if (!doc_is_excluded(
                    excludes,
                    exclude_count,
                    name,
                    child_disp,
                    child_mod
                ))
            {
                doc_collect_dir(
                    arena,
                    out,
                    child_abs,
                    child_disp,
                    child_mod,
                    nullptr,
                    false,
                    excludes,
                    exclude_count
                );
            }
        }
        else
        {
            usize nlen = strlen(name);
            if (nlen > 4 && strcmp(name + nlen - 4, ".tnc") == 0)
            {
                usize stem_len = nlen - 4;
                bool  has_pref =
                    (mod_prefix != nullptr && mod_prefix[0] != '\0');
                bool is_mod_rt = (stem_len == 3 && memcmp(name, "mod", 3) == 0);
                bool is_entry =
                    (root_entry_file != nullptr &&
                     strcmp(name, root_entry_file) == 0);
                StrBuilder mod_sb = { .arena = arena };
                if (has_pref && (is_mod_rt || is_entry))
                {
                    sb_append_cstr(&mod_sb, mod_prefix);
                }
                else
                {
                    if (has_pref)
                    {
                        sb_append_cstr(&mod_sb, mod_prefix);
                        sb_append_char(&mod_sb, '.');
                    }
                    sb_append_bytes(&mod_sb, name, stem_len);
                }
                char *mod_id = doc_arena_strdup(arena, mod_sb.items);
                if (!doc_is_excluded(
                        excludes,
                        exclude_count,
                        name,
                        child_disp,
                        mod_id
                    ))
                {
                    doc_file_list_push(out, child_abs, child_disp, mod_id);
                }
            }
        }
    }
    (void)closedir(dp);
}

// === Module Parser ===

static Str doc_fmt_reexport_decl(Arena *arena, const ImportDecl *imp)
{
    StrBuilder sb = { .arena = arena };
    if (imp->vis == VIS_PUB)
    {
        sb_append_cstr(&sb, "pub ");
    }
    else if (imp->vis == VIS_PKG)
    {
        sb_append_cstr(&sb, "pkg ");
    }
    sb_append_cstr(&sb, "import ");
    for (u32 d = 0; d < imp->rel_depth; d++)
    {
        sb_append_char(&sb, '.');
    }
    sb_append_str(&sb, imp->path);
    if (imp->kind == IMP_GLOB)
    {
        sb_append_cstr(&sb, ".*");
    }
    else if (imp->kind == IMP_SELECTIVE)
    {
        sb_append_cstr(&sb, " : ");
        bool first = true;
        for (const ImportItem *it = imp->items; it != nullptr; it = it->next)
        {
            if (!first)
            {
                sb_append_cstr(&sb, ", ");
            }
            first = false;
            sb_append_str(&sb, it->name);
            if (it->alias.len > 0 && !str_eq(it->alias, it->name))
            {
                sb_append_cstr(&sb, " as ");
                sb_append_str(&sb, it->alias);
            }
        }
    }
    else if (imp->alias.len > 0)
    {
        const char *last_seg = imp->path.ptr;
        usize       last_len = imp->path.len;
        for (usize i = 0; i < imp->path.len; i++)
        {
            if (imp->path.ptr[i] == '.')
            {
                last_seg = imp->path.ptr + i + 1;
                last_len = imp->path.len - i - 1;
            }
        }
        if (!(imp->alias.len == last_len &&
              memcmp(imp->alias.ptr, last_seg, last_len) == 0))
        {
            sb_append_cstr(&sb, " as ");
            sb_append_str(&sb, imp->alias);
        }
    }
    sb_append_char(&sb, ';');
    return doc_sb_to_str(arena, &sb);
}

static Str
doc_resolve_reexport_target(Arena *arena, Str cur_mod_id, const ImportDecl *imp)
{
    if (imp->rel_depth == 0)
    {
        return imp->path;
    }
    usize prefix_len = cur_mod_id.len;
    for (u32 d = 1; d < imp->rel_depth; d++)
    {
        usize dot   = 0;
        bool  found = false;
        for (usize i = 0; i < prefix_len; i++)
        {
            if (cur_mod_id.ptr[i] == '.')
            {
                dot   = i;
                found = true;
            }
        }
        if (!found)
        {
            prefix_len = 0;
            break;
        }
        prefix_len = dot;
    }
    if (prefix_len == 0)
    {
        return imp->path;
    }
    StrBuilder sb = { .arena = arena };
    sb_append_str(&sb, (Str){ cur_mod_id.ptr, prefix_len });
    if (imp->path.len > 0)
    {
        sb_append_char(&sb, '.');
        sb_append_str(&sb, imp->path);
    }
    return doc_sb_to_str(arena, &sb);
}

static bool doc_parse_module(
    Arena      *arena,
    const char *abs_path,
    const char *display_path,
    const char *mod_id,
    bool        include_private,
    DocModule  *out
)
{
    memset(out, 0, sizeof(*out));
    out->id        = str_from_cstr(doc_arena_strdup(arena, mod_id));
    out->file_path = str_from_cstr(doc_arena_strdup(arena, display_path));

    usize src_len = 0;
    char *src     = doc_read_entire_file(arena, abs_path, &src_len);
    if (src == nullptr)
    {
        return false;
    }

    Program prog = {};
    jmp_buf trap;
    diag_suppress_begin();
    diag_trap_begin(&trap, nullptr);
    diag_set_source(display_path, src);
    bool parsed_ok = false;
    if (setjmp(trap) == 0)
    {
        Token *tok = lexme(arena, src);
        prog       = parse(arena, tok);
        parsed_ok  = true;
    }
    diag_trap_end();
    diag_suppress_end();

    if (!parsed_ok)
    {
        return false;
    }

    out->doc       = str_trim(prog.doc);
    out->short_doc = doc_first_line(out->doc);

    // Count symbols first so we allocate a flat arena array cleanly.
    usize sym_cap = 0;
    for (const StructDecl *sd = prog.structs; sd != nullptr; sd = sd->next)
    {
        if (sd->is_header_extern)
        {
            continue;
        }
        if (!include_private && sd->vis != VIS_PUB)
        {
            continue;
        }
        sym_cap++;
    }
    for (const EnumDecl *ed = prog.enums; ed != nullptr; ed = ed->next)
    {
        if (!include_private && ed->vis != VIS_PUB)
        {
            continue;
        }
        sym_cap++;
    }
    for (const TypeAliasDecl *ad = prog.aliases; ad != nullptr; ad = ad->next)
    {
        if (!include_private && ad->vis != VIS_PUB)
        {
            continue;
        }
        sym_cap++;
    }
    for (const Node *g = prog.globals; g != nullptr; g = g->next)
    {
        if (g->kind != ND_VAR_DECL || g->is_header_extern)
        {
            continue;
        }
        if (!include_private && g->vis != VIS_PUB)
        {
            continue;
        }
        sym_cap++;
    }
    for (const Proc *p = prog.procs; p != nullptr; p = p->next)
    {
        if (p->is_test || p->is_header_extern)
        {
            continue;
        }
        if (!include_private && p->vis != VIS_PUB)
        {
            continue;
        }
        sym_cap++;
    }

    DocSymbol *syms =
        sym_cap > 0
            ? (DocSymbol *)arena_alloc(arena, sym_cap * sizeof(DocSymbol))
            : nullptr;
    usize sym_count = 0;

    // 1. Structs & Unions
    for (const StructDecl *sd = prog.structs; sd != nullptr; sd = sd->next)
    {
        if (sd->is_header_extern)
        {
            continue;
        }
        if (!include_private && sd->vis != VIS_PUB)
        {
            continue;
        }
        DocSymbol *sym = &syms[sym_count++];
        memset(sym, 0, sizeof(*sym));
        sym->kind      = sd->is_union ? DOC_SYM_UNION : DOC_SYM_STRUCT;
        sym->name      = sd->name;
        sym->vis       = sd->vis;
        sym->is_opaque = sd->is_opaque;
        sym->line      = doc_line_of(src, sd->span.loc);
        sym->doc       = str_trim(sd->doc);
        sym->short_doc = doc_first_line(sym->doc);

        StrBuilder fn_sb = { .arena = arena };
        sb_append_str(&fn_sb, sd->name);
        doc_fmt_gen_params(&fn_sb, sd->gen_params);
        sym->full_name = doc_sb_to_str(arena, &fn_sb);

        StrBuilder sig_sb = { .arena = arena };
        if (sd->vis == VIS_PUB)
        {
            sb_append_cstr(&sig_sb, "pub ");
        }
        else if (sd->vis == VIS_PKG)
        {
            sb_append_cstr(&sig_sb, "pkg ");
        }
        sb_append_cstr(&sig_sb, sd->is_union ? "union " : "struct ");
        sb_append_str(&sig_sb, sym->full_name);
        sym->sig  = doc_sb_to_str(arena, &sig_sb);
        sym->decl = doc_fmt_struct_decl(arena, sd, include_private);
        sym->source_snippet =
            doc_extract_source_snippet(arena, src, sym->line, 80);

        usize fcount = 0;
        for (const FieldDecl *f = sd->fields; f != nullptr; f = f->next)
        {
            if (!include_private && f->vis != VIS_PUB)
            {
                continue;
            }
            fcount++;
        }
        if (fcount > 0)
        {
            sym->fields =
                (DocField *)arena_alloc(arena, fcount * sizeof(DocField));
            usize fi = 0;
            for (const FieldDecl *f = sd->fields; f != nullptr; f = f->next)
            {
                if (!include_private && f->vis != VIS_PUB)
                {
                    continue;
                }
                StrBuilder tsb = { .arena = arena };
                doc_fmt_type_expr(&tsb, f->type_expr);
                sym->fields[fi++] = (DocField){
                    .name     = f->name,
                    .type_str = doc_sb_to_str(arena, &tsb),
                    .doc      = str_trim(f->doc),
                    .vis      = f->vis,
                    .line     = doc_line_of(src, f->span.loc),
                };
            }
            sym->field_count = fi;
        }
        out->struct_count++;
    }

    // 2. Enums
    for (const EnumDecl *ed = prog.enums; ed != nullptr; ed = ed->next)
    {
        if (!include_private && ed->vis != VIS_PUB)
        {
            continue;
        }
        DocSymbol *sym = &syms[sym_count++];
        memset(sym, 0, sizeof(*sym));
        sym->kind      = DOC_SYM_ENUM;
        sym->name      = ed->name;
        sym->vis       = ed->vis;
        sym->is_error  = ed->is_error;
        sym->line      = doc_line_of(src, ed->span.loc);
        sym->doc       = str_trim(ed->doc);
        sym->short_doc = doc_first_line(sym->doc);

        StrBuilder fn_sb = { .arena = arena };
        sb_append_str(&fn_sb, ed->name);
        doc_fmt_gen_params(&fn_sb, ed->gen_params);
        sym->full_name = doc_sb_to_str(arena, &fn_sb);

        StrBuilder sig_sb = { .arena = arena };
        if (ed->vis == VIS_PUB)
        {
            sb_append_cstr(&sig_sb, "pub ");
        }
        else if (ed->vis == VIS_PKG)
        {
            sb_append_cstr(&sig_sb, "pkg ");
        }
        sb_append_cstr(&sig_sb, "enum ");
        sb_append_str(&sig_sb, sym->full_name);
        if (ed->is_error)
        {
            sb_append_cstr(&sig_sb, " : error");
        }
        sym->sig  = doc_sb_to_str(arena, &sig_sb);
        sym->decl = doc_fmt_enum_decl(arena, ed);
        sym->source_snippet =
            doc_extract_source_snippet(arena, src, sym->line, 80);

        usize vcount = 0;
        for (const VariantDecl *v = ed->variants; v != nullptr; v = v->next)
        {
            vcount++;
        }
        if (vcount > 0)
        {
            sym->variants =
                (DocVariant *)arena_alloc(arena, vcount * sizeof(DocVariant));
            usize vi = 0;
            for (const VariantDecl *v = ed->variants; v != nullptr; v = v->next)
            {
                Str val_s = STR_EMPTY;
                if (v->init != nullptr)
                {
                    StrBuilder vsb = { .arena = arena };
                    doc_fmt_expr_short(&vsb, v->init);
                    val_s = doc_sb_to_str(arena, &vsb);
                }
                sym->variants[vi++] = (DocVariant){
                    .name    = v->name,
                    .val_str = val_s,
                    .doc     = str_trim(v->doc),
                    .line    = doc_line_of(src, v->span.loc),
                };
            }
            sym->variant_count = vi;
        }
        out->enum_count++;
    }

    // 3. Type Aliases
    for (const TypeAliasDecl *ad = prog.aliases; ad != nullptr; ad = ad->next)
    {
        if (!include_private && ad->vis != VIS_PUB)
        {
            continue;
        }
        DocSymbol *sym = &syms[sym_count++];
        memset(sym, 0, sizeof(*sym));
        sym->kind      = DOC_SYM_ALIAS;
        sym->name      = ad->name;
        sym->vis       = ad->vis;
        sym->line      = doc_line_of(src, ad->span.loc);
        sym->doc       = str_trim(ad->doc);
        sym->short_doc = doc_first_line(sym->doc);

        StrBuilder fn_sb = { .arena = arena };
        sb_append_str(&fn_sb, ad->name);
        doc_fmt_gen_params(&fn_sb, ad->gen_params);
        sym->full_name = doc_sb_to_str(arena, &fn_sb);
        sym->decl      = doc_fmt_alias_decl(arena, ad);
        sym->sig       = sym->decl;
        sym->source_snippet =
            doc_extract_source_snippet(arena, src, sym->line, 4);
        out->alias_count++;
    }

    // 4. Constants & Globals
    for (const Node *g = prog.globals; g != nullptr; g = g->next)
    {
        if (g->kind != ND_VAR_DECL || g->is_header_extern)
        {
            continue;
        }
        if (!include_private && g->vis != VIS_PUB)
        {
            continue;
        }
        DocSymbol *sym = &syms[sym_count++];
        memset(sym, 0, sizeof(*sym));
        sym->kind      = DOC_SYM_CONST;
        sym->name      = g->name;
        sym->full_name = g->name;
        sym->vis       = g->vis;
        sym->is_extern = g->is_extern;
        sym->line      = doc_line_of(src, g->span.loc);
        sym->doc       = str_trim(g->doc);
        sym->short_doc = doc_first_line(sym->doc);
        sym->decl =
            doc_fmt_global_decl(arena, g, &sym->type_str, &sym->val_str);
        sym->sig = sym->decl;
        sym->source_snippet =
            doc_extract_source_snippet(arena, src, sym->line, 8);
        out->const_count++;
    }

    // 5. Attach associated and receiver procs to owning Struct/Enum; keep free
    // procs (or orphan assoc procs) as DOC_SYM_PROC.
    usize nominal_end = sym_count;
    for (usize si = 0; si < nominal_end; si++)
    {
        DocSymbol *owner_sym = &syms[si];
        if (owner_sym->kind != DOC_SYM_STRUCT &&
            owner_sym->kind != DOC_SYM_UNION && owner_sym->kind != DOC_SYM_ENUM)
        {
            continue;
        }
        usize mcount = 0;
        for (const Proc *p = prog.procs; p != nullptr; p = p->next)
        {
            if (p->is_test || p->is_header_extern)
            {
                continue;
            }
            if (!include_private && p->vis != VIS_PUB)
            {
                continue;
            }
            if (p->is_assoc && str_eq(p->owner_name, owner_sym->name))
            {
                mcount++;
            }
        }
        if (mcount > 0)
        {
            owner_sym->type_procs =
                (DocTypeProc *)arena_alloc(arena, mcount * sizeof(DocTypeProc));
            usize mi = 0;
            for (const Proc *p = prog.procs; p != nullptr; p = p->next)
            {
                if (p->is_test || p->is_header_extern)
                {
                    continue;
                }
                if (!include_private && p->vis != VIS_PUB)
                {
                    continue;
                }
                if (p->is_assoc && str_eq(p->owner_name, owner_sym->name))
                {
                    Str doc_s                   = str_trim(p->doc);
                    u32 mline                   = doc_line_of(src, p->span.loc);
                    owner_sym->type_procs[mi++] = (DocTypeProc){
                        .name      = p->name,
                        .owner     = p->owner_name,
                        .sig       = doc_fmt_proc_sig(arena, p),
                        .doc       = doc_s,
                        .short_doc = doc_first_line(doc_s),
                        .source_snippet =
                            doc_extract_source_snippet(arena, src, mline, 120),
                        .vis       = p->vis,
                        .is_static = (p->recv_kind == RECV_NONE),
                        .line      = mline,
                    };
                }
            }
            owner_sym->type_proc_count = mi;
        }
    }

    for (const Proc *p = prog.procs; p != nullptr; p = p->next)
    {
        if (p->is_test || p->is_header_extern)
        {
            continue;
        }
        if (!include_private && p->vis != VIS_PUB)
        {
            continue;
        }

        bool attached = false;
        if (p->is_assoc && p->owner_name.len > 0)
        {
            for (usize si = 0; si < nominal_end; si++)
            {
                if ((syms[si].kind == DOC_SYM_STRUCT ||
                     syms[si].kind == DOC_SYM_UNION ||
                     syms[si].kind == DOC_SYM_ENUM) &&
                    str_eq(syms[si].name, p->owner_name))
                {
                    attached = true;
                    break;
                }
            }
        }
        if (attached)
        {
            continue;
        }

        DocSymbol *sym = &syms[sym_count++];
        memset(sym, 0, sizeof(*sym));
        sym->kind = DOC_SYM_PROC;
        if (p->is_assoc && p->owner_name.len > 0)
        {
            StrBuilder nb = { .arena = arena };
            sb_append_str(&nb, p->owner_name);
            sb_append_char(&nb, '.');
            sb_append_str(&nb, p->name);
            sym->name = doc_sb_to_str(arena, &nb);
        }
        else
        {
            sym->name = p->name;
        }
        sym->full_name = sym->name;
        sym->vis       = p->vis;
        sym->is_extern = p->is_extern;
        sym->line      = doc_line_of(src, p->span.loc);
        sym->doc       = str_trim(p->doc);
        sym->short_doc = doc_first_line(sym->doc);
        sym->sig       = doc_fmt_proc_sig(arena, p);
        sym->decl      = sym->sig;
        sym->source_snippet =
            doc_extract_source_snippet(arena, src, sym->line, 120);
        out->proc_count++;
    }

    // 6. Re-exports (`pub import`, and `pkg import` when include_private)
    usize reexp_cap = 0;
    for (const ImportDecl *imp = prog.imports; imp != nullptr; imp = imp->next)
    {
        if (imp->vis == VIS_PUB || (include_private && imp->vis == VIS_PKG))
        {
            reexp_cap++;
        }
    }
    if (reexp_cap > 0)
    {
        DocReexport *reexps =
            (DocReexport *)arena_alloc(arena, reexp_cap * sizeof(DocReexport));
        usize ri = 0;
        for (const ImportDecl *imp = prog.imports; imp != nullptr;
             imp                   = imp->next)
        {
            if (imp->vis != VIS_PUB &&
                !(include_private && imp->vis == VIS_PKG))
            {
                continue;
            }
            reexps[ri++] = (DocReexport){
                .decl       = doc_fmt_reexport_decl(arena, imp),
                .target_mod = doc_resolve_reexport_target(arena, out->id, imp),
                .vis        = imp->vis,
                .line       = doc_line_of(src, imp->span.loc),
            };
        }
        out->reexports      = reexps;
        out->reexport_count = ri;
    }

    out->symbols      = syms;
    out->symbol_count = sym_count;
    return true;
}

// === Search ===

typedef struct
{
    const char *kind;
    Str         mod_id;
    Str         file_path;
    Str         name;
    Str         sig;
    Str         doc;
    u32         line;
    int         score;
} DocSearchMatch;

static int doc_search_match_cmp(const void *a, const void *b)
{
    const DocSearchMatch *ma = (const DocSearchMatch *)a;
    const DocSearchMatch *mb = (const DocSearchMatch *)b;
    if (ma->score != mb->score)
    {
        return mb->score - ma->score;
    }
    int mc = strncmp(
        ma->mod_id.ptr,
        mb->mod_id.ptr,
        MIN(ma->mod_id.len, mb->mod_id.len)
    );
    if (mc != 0)
    {
        return mc;
    }
    return strncmp(ma->name.ptr, mb->name.ptr, MIN(ma->name.len, mb->name.len));
}

static int doc_match_score(Str name, Str doc, const char *q, usize qlen)
{
    if (doc_streq_ci(name.ptr, name.len, q, qlen))
    {
        return 100;
    }
    if (doc_starts_with_ci(name.ptr, name.len, q, qlen))
    {
        return 80;
    }
    if (doc_contains_ci(name.ptr, name.len, q, qlen))
    {
        return 60;
    }
    if (doc_contains_ci(doc.ptr, doc.len, q, qlen))
    {
        return 30;
    }
    return 0;
}

// === JSON Helpers (safe for both --json and embedded <script> in --html) ===

static void
doc_write_json_str_safe(FILE *out, const char *s, usize len, bool html_script)
{
    if (!html_script)
    {
        diag_write_json_str_n(out, s, len);
        return;
    }
    (void)fputc('"', out);
    for (usize i = 0; i < len; i++)
    {
        unsigned char c = (unsigned char)s[i];
        switch (c)
        {
            case '"':
                (void)fputs("\\\"", out);
                break;
            case '\\':
                (void)fputs("\\\\", out);
                break;
            case '\b':
                (void)fputs("\\b", out);
                break;
            case '\f':
                (void)fputs("\\f", out);
                break;
            case '\n':
                (void)fputs("\\n", out);
                break;
            case '\r':
                (void)fputs("\\r", out);
                break;
            case '\t':
                (void)fputs("\\t", out);
                break;
            case '/':
                if (i > 0 && s[i - 1] == '<')
                {
                    (void)fputs("\\/", out);
                }
                else
                {
                    (void)fputc('/', out);
                }
                break;
            default:
                if (c < 0x20)
                {
                    (void)fprintf(out, "\\u%04x", (unsigned int)c);
                }
                else
                {
                    (void)fputc((int)c, out);
                }
                break;
        }
    }
    (void)fputc('"', out);
}

static void
doc_write_json_symbol(FILE *out, const DocSymbol *sym, bool html_script)
{
    (void)fputs("{\"kind\":", out);
    const char *ks = doc_sym_kind_str(sym->kind);
    doc_write_json_str_safe(out, ks, strlen(ks), html_script);
    (void)fputs(",\"name\":", out);
    doc_write_json_str_safe(out, sym->name.ptr, sym->name.len, html_script);
    (void)fputs(",\"full_name\":", out);
    doc_write_json_str_safe(
        out,
        sym->full_name.ptr,
        sym->full_name.len,
        html_script
    );
    (void)fputs(",\"visibility\":", out);
    const char *vs = doc_vis_str(sym->vis);
    doc_write_json_str_safe(out, vs, strlen(vs), html_script);
    (void)fprintf(out, ",\"line\":%u", sym->line);
    if (sym->is_error)
    {
        (void)fputs(",\"is_error\":true", out);
    }
    if (sym->is_opaque)
    {
        (void)fputs(",\"is_opaque\":true", out);
    }
    if (sym->is_extern)
    {
        (void)fputs(",\"is_extern\":true", out);
    }
    (void)fputs(",\"signature\":", out);
    doc_write_json_str_safe(out, sym->sig.ptr, sym->sig.len, html_script);
    (void)fputs(",\"decl\":", out);
    doc_write_json_str_safe(out, sym->decl.ptr, sym->decl.len, html_script);
    if (sym->type_str.len > 0)
    {
        (void)fputs(",\"type\":", out);
        doc_write_json_str_safe(
            out,
            sym->type_str.ptr,
            sym->type_str.len,
            html_script
        );
    }
    if (sym->val_str.len > 0)
    {
        (void)fputs(",\"value\":", out);
        doc_write_json_str_safe(
            out,
            sym->val_str.ptr,
            sym->val_str.len,
            html_script
        );
    }
    (void)fputs(",\"doc\":", out);
    doc_write_json_str_safe(out, sym->doc.ptr, sym->doc.len, html_script);
    (void)fputs(",\"short_doc\":", out);
    doc_write_json_str_safe(
        out,
        sym->short_doc.ptr,
        sym->short_doc.len,
        html_script
    );
    if (html_script && sym->source_snippet.len > 0)
    {
        (void)fputs(",\"source\":", out);
        doc_write_json_str_safe(
            out,
            sym->source_snippet.ptr,
            sym->source_snippet.len,
            html_script
        );
    }
    if (sym->field_count > 0)
    {
        (void)fputs(",\"fields\":[", out);
        for (usize i = 0; i < sym->field_count; i++)
        {
            if (i > 0)
            {
                (void)fputc(',', out);
            }
            const DocField *f = &sym->fields[i];
            (void)fputs("{\"name\":", out);
            doc_write_json_str_safe(out, f->name.ptr, f->name.len, html_script);
            (void)fputs(",\"type\":", out);
            doc_write_json_str_safe(
                out,
                f->type_str.ptr,
                f->type_str.len,
                html_script
            );
            (void)fputs(",\"doc\":", out);
            doc_write_json_str_safe(out, f->doc.ptr, f->doc.len, html_script);
            (void)fprintf(out, ",\"line\":%u}", f->line);
        }
        (void)fputc(']', out);
    }
    if (sym->variant_count > 0)
    {
        (void)fputs(",\"variants\":[", out);
        for (usize i = 0; i < sym->variant_count; i++)
        {
            if (i > 0)
            {
                (void)fputc(',', out);
            }
            const DocVariant *v = &sym->variants[i];
            (void)fputs("{\"name\":", out);
            doc_write_json_str_safe(out, v->name.ptr, v->name.len, html_script);
            if (v->val_str.len > 0)
            {
                (void)fputs(",\"value\":", out);
                doc_write_json_str_safe(
                    out,
                    v->val_str.ptr,
                    v->val_str.len,
                    html_script
                );
            }
            (void)fputs(",\"doc\":", out);
            doc_write_json_str_safe(out, v->doc.ptr, v->doc.len, html_script);
            (void)fprintf(out, ",\"line\":%u}", v->line);
        }
        (void)fputc(']', out);
    }
    if (sym->type_proc_count > 0)
    {
        (void)fputs(",\"procs\":[", out);
        for (usize i = 0; i < sym->type_proc_count; i++)
        {
            if (i > 0)
            {
                (void)fputc(',', out);
            }
            const DocTypeProc *m = &sym->type_procs[i];
            (void)fputs("{\"name\":", out);
            doc_write_json_str_safe(out, m->name.ptr, m->name.len, html_script);
            (void)fputs(",\"signature\":", out);
            doc_write_json_str_safe(out, m->sig.ptr, m->sig.len, html_script);
            (void)fputs(",\"doc\":", out);
            doc_write_json_str_safe(out, m->doc.ptr, m->doc.len, html_script);
            (void)fputs(",\"short_doc\":", out);
            doc_write_json_str_safe(
                out,
                m->short_doc.ptr,
                m->short_doc.len,
                html_script
            );
            if (m->vis != VIS_PUB)
            {
                const char *mvs = doc_vis_str(m->vis);
                (void)fputs(",\"visibility\":", out);
                doc_write_json_str_safe(out, mvs, strlen(mvs), html_script);
            }
            if (html_script && m->source_snippet.len > 0)
            {
                (void)fputs(",\"source\":", out);
                doc_write_json_str_safe(
                    out,
                    m->source_snippet.ptr,
                    m->source_snippet.len,
                    html_script
                );
            }
            (void)fprintf(
                out,
                ",\"kind\":\"%s\",\"is_static\":%s,\"line\":%u}",
                m->is_static ? "associated" : "receiver",
                m->is_static ? "true" : "false",
                m->line
            );
        }
        (void)fputc(']', out);
    }
    (void)fputc('}', out);
}

static void doc_write_json_module(
    FILE            *out,
    const DocModule *mod,
    bool             full,
    bool             html_script
)
{
    (void)fputs("{\"id\":", out);
    doc_write_json_str_safe(out, mod->id.ptr, mod->id.len, html_script);
    (void)fputs(",\"file\":", out);
    doc_write_json_str_safe(
        out,
        mod->file_path.ptr,
        mod->file_path.len,
        html_script
    );
    (void)fputs(",\"doc\":", out);
    doc_write_json_str_safe(out, mod->doc.ptr, mod->doc.len, html_script);
    (void)fputs(",\"short_doc\":", out);
    doc_write_json_str_safe(
        out,
        mod->short_doc.ptr,
        mod->short_doc.len,
        html_script
    );
    (void)fprintf(
        out,
        ",\"counts\":{\"structs\":%zu,\"enums\":%zu,\"aliases\":%zu,"
        "\"constants\":%zu,\"procs\":%zu}",
        mod->struct_count,
        mod->enum_count,
        mod->alias_count,
        mod->const_count,
        mod->proc_count
    );
    if (full)
    {
        if (mod->reexport_count > 0)
        {
            (void)fputs(",\"reexports\":[", out);
            for (usize i = 0; i < mod->reexport_count; i++)
            {
                if (i > 0)
                {
                    (void)fputc(',', out);
                }
                const DocReexport *r  = &mod->reexports[i];
                const char        *rv = doc_vis_str(r->vis);
                (void)fputs("{\"decl\":", out);
                doc_write_json_str_safe(
                    out,
                    r->decl.ptr,
                    r->decl.len,
                    html_script
                );
                (void)fputs(",\"target\":", out);
                doc_write_json_str_safe(
                    out,
                    r->target_mod.ptr,
                    r->target_mod.len,
                    html_script
                );
                (void)fputs(",\"visibility\":", out);
                doc_write_json_str_safe(out, rv, strlen(rv), html_script);
                (void)fprintf(out, ",\"line\":%u}", r->line);
            }
            (void)fputc(']', out);
        }
        (void)fputs(",\"symbols\":[", out);
        for (usize i = 0; i < mod->symbol_count; i++)
        {
            if (i > 0)
            {
                (void)fputc(',', out);
            }
            doc_write_json_symbol(out, &mod->symbols[i], html_script);
        }
        (void)fputc(']', out);
    }
    (void)fputc('}', out);
}

// === Terminal Renderers ===

static void
doc_print_indented_doc(FILE *out, Str doc, const char *prefix, DocTheme t)
{
    if (doc.len == 0)
    {
        return;
    }
    usize i = 0;
    while (i < doc.len)
    {
        usize start = i;
        while (i < doc.len && doc.ptr[i] != '\n')
        {
            i++;
        }
        usize len = i - start;
        if (len > 0 && doc.ptr[start + len - 1] == '\r')
        {
            len--;
        }
        (void)fprintf(
            out,
            "%s%s%.*s%s\n",
            prefix,
            t.dim,
            (int)len,
            doc.ptr + start,
            t.reset
        );
        if (i < doc.len && doc.ptr[i] == '\n')
        {
            i++;
        }
    }
}

static void doc_render_term_list(
    FILE                 *out,
    const DocModule      *mods,
    usize                 count,
    const DocProjectMeta *meta,
    DocTheme              t
)
{
    if (meta->version != nullptr && meta->version[0] != '\0')
    {
        (void)fprintf(
            out,
            "%s%stinoc[DOC]%s%s: %s %s%s%s (%zu modules)%s\n",
            t.bold,
            t.cyan,
            t.reset,
            t.bold,
            meta->title,
            t.dim,
            meta->version,
            t.reset,
            count,
            t.reset
        );
    }
    else
    {
        (void)fprintf(
            out,
            "%s%stinoc[DOC]%s%s: %s (%zu modules)%s\n",
            t.bold,
            t.cyan,
            t.reset,
            t.bold,
            meta->title,
            count,
            t.reset
        );
    }
    if (meta->description != nullptr && meta->description[0] != '\0')
    {
        (void)fprintf(out, "  %s%s%s\n", t.dim, meta->description, t.reset);
    }
    for (usize i = 0; i < count; i++)
    {
        bool        is_last = (i + 1 == count);
        const char *branch  = is_last ? "╰─" : "├─";
        (void)fprintf(
            out,
            "  %s%s%s %s%-24.*s%s %s%.*s%s\n",
            t.dim,
            branch,
            t.reset,
            t.yellow,
            STR_ARG(mods[i].id),
            t.reset,
            t.dim,
            STR_ARG(mods[i].short_doc),
            t.reset
        );
    }
}

static void doc_render_term_symbol(
    FILE            *out,
    const DocModule *mod,
    const DocSymbol *sym,
    DocTheme         t
)
{
    (void)fprintf(
        out,
        "%s%stinoc[DOC]%s%s: %s %.*s.%.*s%s  %s(%.*s:%u)%s\n",
        t.bold,
        t.cyan,
        t.reset,
        t.bold,
        doc_sym_kind_str(sym->kind),
        STR_ARG(mod->id),
        STR_ARG(sym->full_name),
        t.reset,
        t.dim,
        STR_ARG(mod->file_path),
        sym->line,
        t.reset
    );
    (void)fprintf(out, "\n%s%.*s%s\n", t.green, STR_ARG(sym->decl), t.reset);
    if (sym->doc.len > 0)
    {
        (void)fputc('\n', out);
        doc_print_indented_doc(out, sym->doc, "  ", t);
    }
    if (sym->field_count > 0)
    {
        (void)fprintf(out, "\n%sFields%s\n", t.bold, t.reset);
        for (usize i = 0; i < sym->field_count; i++)
        {
            const DocField *f      = &sym->fields[i];
            const char     *branch = (i + 1 == sym->field_count) ? "╰─" : "├─";
            (void)fprintf(
                out,
                "  %s%s%s %s%.*s%s: %s%.*s%s",
                t.dim,
                branch,
                t.reset,
                t.bold,
                STR_ARG(f->name),
                t.reset,
                t.cyan,
                STR_ARG(f->type_str),
                t.reset
            );
            Str fd = doc_first_line(f->doc);
            if (fd.len > 0)
            {
                (void)fprintf(out, "  %s— %.*s%s", t.dim, STR_ARG(fd), t.reset);
            }
            (void)fputc('\n', out);
        }
    }
    if (sym->variant_count > 0)
    {
        (void)fprintf(out, "\n%sVariants%s\n", t.bold, t.reset);
        for (usize i = 0; i < sym->variant_count; i++)
        {
            const DocVariant *v = &sym->variants[i];
            const char *branch  = (i + 1 == sym->variant_count) ? "╰─" : "├─";
            (void)fprintf(
                out,
                "  %s%s%s %s%.*s.%.*s%s",
                t.dim,
                branch,
                t.reset,
                t.green,
                STR_ARG(sym->name),
                STR_ARG(v->name),
                t.reset
            );
            if (v->val_str.len > 0)
            {
                (void)fprintf(out, " = %.*s", STR_ARG(v->val_str));
            }
            Str vd = doc_first_line(v->doc);
            if (vd.len > 0)
            {
                (void)fprintf(out, "  %s— %.*s%s", t.dim, STR_ARG(vd), t.reset);
            }
            (void)fputc('\n', out);
        }
    }
    if (sym->type_proc_count > 0)
    {
        usize assoc_count = 0;
        usize recv_count  = 0;
        for (usize i = 0; i < sym->type_proc_count; i++)
        {
            if (sym->type_procs[i].is_static)
            {
                assoc_count++;
            }
            else
            {
                recv_count++;
            }
        }
        if (assoc_count > 0)
        {
            (void)fprintf(
                out,
                "\n%sAssociated Procs (%zu)%s\n",
                t.bold,
                assoc_count,
                t.reset
            );
            usize seen = 0;
            for (usize i = 0; i < sym->type_proc_count; i++)
            {
                const DocTypeProc *m = &sym->type_procs[i];
                if (!m->is_static)
                {
                    continue;
                }
                seen++;
                const char *branch = (seen == assoc_count) ? "╰─" : "├─";
                (void)fprintf(
                    out,
                    "  %s%s%s %s%.*s%s  %s(line %u)%s\n",
                    t.dim,
                    branch,
                    t.reset,
                    t.yellow,
                    STR_ARG(m->sig),
                    t.reset,
                    t.dim,
                    m->line,
                    t.reset
                );
                if (m->short_doc.len > 0)
                {
                    const char *cont =
                        (seen == assoc_count) ? "     " : "  │  ";
                    (void)fprintf(
                        out,
                        "%s%s%.*s%s\n",
                        cont,
                        t.dim,
                        STR_ARG(m->short_doc),
                        t.reset
                    );
                }
            }
        }
        if (recv_count > 0)
        {
            (void)fprintf(
                out,
                "\n%sReceiver Procs (%zu)%s\n",
                t.bold,
                recv_count,
                t.reset
            );
            usize seen = 0;
            for (usize i = 0; i < sym->type_proc_count; i++)
            {
                const DocTypeProc *m = &sym->type_procs[i];
                if (m->is_static)
                {
                    continue;
                }
                seen++;
                const char *branch = (seen == recv_count) ? "╰─" : "├─";
                (void)fprintf(
                    out,
                    "  %s%s%s %s%.*s%s  %s(line %u)%s\n",
                    t.dim,
                    branch,
                    t.reset,
                    t.yellow,
                    STR_ARG(m->sig),
                    t.reset,
                    t.dim,
                    m->line,
                    t.reset
                );
                if (m->short_doc.len > 0)
                {
                    const char *cont = (seen == recv_count) ? "     " : "  │  ";
                    (void)fprintf(
                        out,
                        "%s%s%.*s%s\n",
                        cont,
                        t.dim,
                        STR_ARG(m->short_doc),
                        t.reset
                    );
                }
            }
        }
    }
}

static void doc_render_term_module(FILE *out, const DocModule *mod, DocTheme t)
{
    (void)fprintf(
        out,
        "%s%stinoc[DOC]%s%s: module %.*s%s  %s(%.*s)%s\n",
        t.bold,
        t.cyan,
        t.reset,
        t.bold,
        STR_ARG(mod->id),
        t.reset,
        t.dim,
        STR_ARG(mod->file_path),
        t.reset
    );
    if (mod->doc.len > 0)
    {
        (void)fputc('\n', out);
        doc_print_indented_doc(out, mod->doc, "  ", t);
    }
    if (mod->reexport_count > 0)
    {
        (void)fprintf(out, "\n%sRe-exports%s\n", t.bold, t.reset);
        for (usize i = 0; i < mod->reexport_count; i++)
        {
            const char *branch = (i + 1 == mod->reexport_count) ? "╰─" : "├─";
            (void)fprintf(
                out,
                "  %s%s%s %s%.*s%s\n",
                t.dim,
                branch,
                t.reset,
                t.cyan,
                STR_ARG(mod->reexports[i].decl),
                t.reset
            );
        }
    }

    const DocSymKind order[6]  = { DOC_SYM_STRUCT, DOC_SYM_UNION, DOC_SYM_ENUM,
                                   DOC_SYM_ALIAS,  DOC_SYM_CONST, DOC_SYM_PROC };
    const char      *labels[6] = { "Structs",      "Unions",    "Enums",
                                   "Type Aliases", "Constants", "Procedures" };

    for (int oi = 0; oi < 6; oi++)
    {
        usize cnt = 0;
        for (usize i = 0; i < mod->symbol_count; i++)
        {
            if (mod->symbols[i].kind == order[oi])
            {
                cnt++;
            }
        }
        if (cnt == 0)
        {
            continue;
        }

        (void)fprintf(out, "\n%s%s%s\n", t.bold, labels[oi], t.reset);
        usize seen = 0;
        for (usize i = 0; i < mod->symbol_count; i++)
        {
            const DocSymbol *sym = &mod->symbols[i];
            if (sym->kind != order[oi])
            {
                continue;
            }
            seen++;
            const char *branch = (seen == cnt) ? "╰─" : "├─";
            const char *col    = (sym->kind == DOC_SYM_ENUM)   ? t.green
                                 : (sym->kind == DOC_SYM_PROC) ? t.yellow
                                                               : t.cyan;
            if (sym->kind == DOC_SYM_PROC || sym->kind == DOC_SYM_CONST ||
                sym->kind == DOC_SYM_ALIAS)
            {
                (void)fprintf(
                    out,
                    "  %s%s%s %s%.*s%s\n",
                    t.dim,
                    branch,
                    t.reset,
                    col,
                    STR_ARG(sym->sig),
                    t.reset
                );
                if (sym->short_doc.len > 0)
                {
                    const char *cont = (seen == cnt) ? "     " : "  │  ";
                    (void)fprintf(
                        out,
                        "%s%s%.*s%s\n",
                        cont,
                        t.dim,
                        STR_ARG(sym->short_doc),
                        t.reset
                    );
                }
            }
            else
            {
                (void)fprintf(
                    out,
                    "  %s%s%s %s%-22.*s%s %s%.*s%s",
                    t.dim,
                    branch,
                    t.reset,
                    col,
                    STR_ARG(sym->full_name),
                    t.reset,
                    t.dim,
                    STR_ARG(sym->short_doc),
                    t.reset
                );
                if (sym->type_proc_count > 0)
                {
                    (void)fprintf(
                        out,
                        " %s[%zu procs]%s",
                        t.dim,
                        sym->type_proc_count,
                        t.reset
                    );
                }
                (void)fputc('\n', out);
            }
        }
    }
}

static void doc_render_term_search(
    FILE                 *out,
    const char           *query,
    const DocSearchMatch *matches,
    usize                 count,
    DocTheme              t
)
{
    (void)fprintf(
        out,
        "%s%stinoc[DOC]%s%s: search \"%s\" (%zu matches)%s\n",
        t.bold,
        t.cyan,
        t.reset,
        t.bold,
        query,
        count,
        t.reset
    );
    usize limit = count > 50 ? 50 : count;
    for (usize i = 0; i < limit; i++)
    {
        const DocSearchMatch *m      = &matches[i];
        const char           *branch = (i + 1 == limit) ? "╰─" : "├─";
        (void)fprintf(
            out,
            "  %s%s%s %s[%-6s]%s %s%.*s%s.%s%.*s%s  %s(%.*s:%u)%s\n",
            t.dim,
            branch,
            t.reset,
            t.cyan,
            m->kind,
            t.reset,
            t.dim,
            STR_ARG(m->mod_id),
            t.reset,
            t.bold,
            STR_ARG(m->name),
            t.reset,
            t.dim,
            STR_ARG(m->file_path),
            m->line,
            t.reset
        );
        Str sd = doc_first_line(m->doc);
        if (sd.len > 0)
        {
            const char *cont = (i + 1 == limit) ? "     " : "  │  ";
            (
                void
            )fprintf(out, "%s%s%.*s%s\n", cont, t.dim, STR_ARG(sd), t.reset);
        }
    }
}

// === Markdown Renderers ===

static void doc_render_md_list(
    FILE                 *out,
    const DocModule      *mods,
    usize                 count,
    const DocProjectMeta *meta
)
{
    if (meta->version != nullptr && meta->version[0] != '\0')
    {
        (void)fprintf(out, "# %s `%s`\n\n", meta->title, meta->version);
    }
    else
    {
        (void)fprintf(out, "# %s\n\n", meta->title);
    }
    if (meta->description != nullptr && meta->description[0] != '\0')
    {
        (void)fprintf(out, "%s\n\n", meta->description);
    }
    (void)fputs("| Module | File | Summary |\n| --- | --- | --- |\n", out);
    for (usize i = 0; i < count; i++)
    {
        (void)fprintf(
            out,
            "| `%.*s` | `%.*s` | %.*s |\n",
            STR_ARG(mods[i].id),
            STR_ARG(mods[i].file_path),
            STR_ARG(mods[i].short_doc)
        );
    }
}

static void
doc_render_md_symbol(FILE *out, const DocModule *mod, const DocSymbol *sym)
{
    (void)fprintf(
        out,
        "# `%s %.*s.%.*s`\n\nDefined in `%.*s:%u`\n\n```tinoc\n%.*s\n```\n",
        doc_sym_kind_str(sym->kind),
        STR_ARG(mod->id),
        STR_ARG(sym->full_name),
        STR_ARG(mod->file_path),
        sym->line,
        STR_ARG(sym->decl)
    );
    if (sym->doc.len > 0)
    {
        (void)fprintf(out, "\n%.*s\n", STR_ARG(sym->doc));
    }
    if (sym->field_count > 0)
    {
        (void)fputs(
            "\n## Fields\n\n| Field | Type | Description |\n| --- | --- | --- "
            "|\n",
            out
        );
        for (usize i = 0; i < sym->field_count; i++)
        {
            Str fd = doc_first_line(sym->fields[i].doc);
            (void)fprintf(
                out,
                "| `%.*s` | `%.*s` | %.*s |\n",
                STR_ARG(sym->fields[i].name),
                STR_ARG(sym->fields[i].type_str),
                STR_ARG(fd)
            );
        }
    }
    if (sym->variant_count > 0)
    {
        (void)fputs(
            "\n## Variants\n\n| Variant | Description |\n| --- | --- |\n",
            out
        );
        for (usize i = 0; i < sym->variant_count; i++)
        {
            Str vd = doc_first_line(sym->variants[i].doc);
            (void)fprintf(
                out,
                "| `%.*s.%.*s` | %.*s |\n",
                STR_ARG(sym->name),
                STR_ARG(sym->variants[i].name),
                STR_ARG(vd)
            );
        }
    }
    if (sym->type_proc_count > 0)
    {
        usize assoc_count = 0;
        usize recv_count  = 0;
        for (usize i = 0; i < sym->type_proc_count; i++)
        {
            if (sym->type_procs[i].is_static)
            {
                assoc_count++;
            }
            else
            {
                recv_count++;
            }
        }
        if (assoc_count > 0)
        {
            (void)fputs("\n## Associated Procs\n", out);
            for (usize i = 0; i < sym->type_proc_count; i++)
            {
                const DocTypeProc *m = &sym->type_procs[i];
                if (!m->is_static)
                {
                    continue;
                }
                (void)fprintf(
                    out,
                    "\n### `%.*s`\n\n```tinoc\n%.*s\n```\n",
                    STR_ARG(m->name),
                    STR_ARG(m->sig)
                );
                if (m->doc.len > 0)
                {
                    (void)fprintf(out, "\n%.*s\n", STR_ARG(m->doc));
                }
            }
        }
        if (recv_count > 0)
        {
            (void)fputs("\n## Receiver Procs\n", out);
            for (usize i = 0; i < sym->type_proc_count; i++)
            {
                const DocTypeProc *m = &sym->type_procs[i];
                if (m->is_static)
                {
                    continue;
                }
                (void)fprintf(
                    out,
                    "\n### `%.*s`\n\n```tinoc\n%.*s\n```\n",
                    STR_ARG(m->name),
                    STR_ARG(m->sig)
                );
                if (m->doc.len > 0)
                {
                    (void)fprintf(out, "\n%.*s\n", STR_ARG(m->doc));
                }
            }
        }
    }
}

static void doc_render_md_module(FILE *out, const DocModule *mod)
{
    (void)fprintf(
        out,
        "# Module `%.*s`\n\nSource: `%.*s`\n\n```tinoc\nimport %.*s;\n```\n",
        STR_ARG(mod->id),
        STR_ARG(mod->file_path),
        STR_ARG(mod->id)
    );
    if (mod->doc.len > 0)
    {
        (void)fprintf(out, "\n%.*s\n", STR_ARG(mod->doc));
    }
    if (mod->reexport_count > 0)
    {
        (void)fputs("\n## Re-exports\n\n", out);
        for (usize i = 0; i < mod->reexport_count; i++)
        {
            (void)fprintf(out, "- `%.*s`\n", STR_ARG(mod->reexports[i].decl));
        }
    }

    const DocSymKind order[6]  = { DOC_SYM_STRUCT, DOC_SYM_UNION, DOC_SYM_ENUM,
                                   DOC_SYM_ALIAS,  DOC_SYM_CONST, DOC_SYM_PROC };
    const char      *labels[6] = { "Structs",      "Unions",    "Enums",
                                   "Type Aliases", "Constants", "Procedures" };
    for (int oi = 0; oi < 6; oi++)
    {
        bool any = false;
        for (usize i = 0; i < mod->symbol_count; i++)
        {
            if (mod->symbols[i].kind == order[oi])
            {
                any = true;
                break;
            }
        }
        if (!any)
        {
            continue;
        }
        (void)fprintf(out, "\n## %s\n", labels[oi]);
        for (usize i = 0; i < mod->symbol_count; i++)
        {
            const DocSymbol *sym = &mod->symbols[i];
            if (sym->kind != order[oi])
            {
                continue;
            }
            (void)fprintf(
                out,
                "\n### `%.*s`\n\n```tinoc\n%.*s\n```\n",
                STR_ARG(sym->full_name),
                STR_ARG(sym->decl)
            );
            if (sym->doc.len > 0)
            {
                (void)fprintf(out, "\n%.*s\n", STR_ARG(sym->doc));
            }
            if (sym->type_proc_count > 0)
            {
                usize assoc_count = 0;
                usize recv_count  = 0;
                for (usize mi = 0; mi < sym->type_proc_count; mi++)
                {
                    if (sym->type_procs[mi].is_static)
                    {
                        assoc_count++;
                    }
                    else
                    {
                        recv_count++;
                    }
                }
                if (assoc_count > 0)
                {
                    (void)fputs("\nAssociated Procs:\n", out);
                    for (usize mi = 0; mi < sym->type_proc_count; mi++)
                    {
                        if (!sym->type_procs[mi].is_static)
                        {
                            continue;
                        }
                        (void)fprintf(
                            out,
                            "- `%.*s`",
                            STR_ARG(sym->type_procs[mi].sig)
                        );
                        if (sym->type_procs[mi].short_doc.len > 0)
                        {
                            (void)fprintf(
                                out,
                                " — %.*s",
                                STR_ARG(sym->type_procs[mi].short_doc)
                            );
                        }
                        (void)fputc('\n', out);
                    }
                }
                if (recv_count > 0)
                {
                    (void)fputs("\nReceiver Procs:\n", out);
                    for (usize mi = 0; mi < sym->type_proc_count; mi++)
                    {
                        if (sym->type_procs[mi].is_static)
                        {
                            continue;
                        }
                        (void)fprintf(
                            out,
                            "- `%.*s`",
                            STR_ARG(sym->type_procs[mi].sig)
                        );
                        if (sym->type_procs[mi].short_doc.len > 0)
                        {
                            (void)fprintf(
                                out,
                                " — %.*s",
                                STR_ARG(sym->type_procs[mi].short_doc)
                            );
                        }
                        (void)fputc('\n', out);
                    }
                }
            }
        }
    }
}

static void doc_render_md_search(
    FILE                 *out,
    const char           *query,
    const DocSearchMatch *matches,
    usize                 count
)
{
    (void)fprintf(
        out,
        "# Search: `%s` (%zu matches)\n\n| Kind | Symbol | Location | Summary "
        "|\n| --- | --- | --- | --- |\n",
        query,
        count
    );
    usize limit = count > 50 ? 50 : count;
    for (usize i = 0; i < limit; i++)
    {
        Str sd = doc_first_line(matches[i].doc);
        (void)fprintf(
            out,
            "| %s | `%.*s.%.*s` | `%.*s:%u` | %.*s |\n",
            matches[i].kind,
            STR_ARG(matches[i].mod_id),
            STR_ARG(matches[i].name),
            STR_ARG(matches[i].file_path),
            matches[i].line,
            STR_ARG(sd)
        );
    }
}

// === Self-Contained Offline HTML Renderer (Approved Rustdoc + cppreference v3)
// ===

static const char *const DOC_HTML_HEAD_PARTS[] = {
    "<!DOCTYPE html>\n"
    "<html lang=\"en\">\n"
    "<head>\n"
    "<meta charset=\"UTF-8\">\n"
    "<meta name=\"viewport\" content=\"width=device-width, "
    "initial-scale=1.0\">\n"
    "<title>tinoc doc</title>\n"
    "<style>\n"
    ":root{\n"
    "  "
    "--bg:#ffffff;--sidebar-bg:#f5f5f5;--code-bg:#f5f5f5;--header-bg:#f0f0f0;--"
    "hover-bg:#eaeaea;\n"
    "  "
    "--border:#e0e0e0;--border-strong:#c8c8c8;--text:#1c1c1c;--text-muted:#"
    "595959;--text-faint:#767676;\n"
    "  --link:#3873ad;--link-hover:#1d4e89;\n"
    "  "
    "--c-mod:#8a5600;--c-struct:#0d6a7a;--c-enum:#2a7832;--c-proc:#a3361c;--c-"
    "const:#5e478c;\n"
    "  "
    "--syn-kw:#8959a8;--syn-ty:#0d6a7a;--syn-fn:#a3361c;--syn-str:#2a7832;--"
    "syn-num:#b05a00;--syn-cmt:#757575;\n"
    "  --sans:\"Inter\",-apple-system,BlinkMacSystemFont,\"Segoe "
    "UI\",Roboto,Helvetica,Arial,sans-serif;\n"
    "  --body:\"Merriweather\",Georgia,\"Liberation Serif\",\"Times New "
    "Roman\",serif;\n"
    "  --mono:\"Cascadia Code\",\"Source Code "
    "Pro\",ui-monospace,SFMono-Regular,\"SF Mono\",Menlo,Consolas,monospace;\n"
    "  --sidebar-w:236px;\n"
    "}\n"
    "[data-theme=\"dark\"]{\n"
    "  "
    "--bg:#262626;--sidebar-bg:#2f2f2f;--code-bg:#1e1e1e;--header-bg:#323232;--"
    "hover-bg:#3a3a3a;\n"
    "  "
    "--border:#424242;--border-strong:#555555;--text:#dddddd;--text-muted:#"
    "a6a6a6;--text-faint:#888888;\n"
    "  --link:#7cb7ff;--link-hover:#a8d0ff;\n"
    "  "
    "--c-mod:#e3a84f;--c-struct:#56c2d6;--c-enum:#7ec77e;--c-proc:#e8836b;--c-"
    "const:#b89ee6;\n"
    "  "
    "--syn-kw:#cc99cd;--syn-ty:#56c2d6;--syn-fn:#e8836b;--syn-str:#7ec77e;--"
    "syn-num:#e3a84f;--syn-cmt:#8c8c8c;\n"
    "}\n"
    "[data-theme=\"ayu\"]{\n"
    "  "
    "--bg:#0f1419;--sidebar-bg:#14191f;--code-bg:#191f26;--header-bg:#191f26;--"
    "hover-bg:#1f262e;\n"
    "  "
    "--border:#252c35;--border-strong:#36404d;--text:#c5c5c5;--text-muted:#"
    "8a9199;--text-faint:#5c6773;\n"
    "  --link:#39bae6;--link-hover:#73d0ff;\n"
    "  "
    "--c-mod:#ffb454;--c-struct:#59c2ff;--c-enum:#aad94c;--c-proc:#f29668;--c-"
    "const:#d2a6ff;\n"
    "  "
    "--syn-kw:#ff8f40;--syn-ty:#59c2ff;--syn-fn:#ffb454;--syn-str:#aad94c;--"
    "syn-num:#d2a6ff;--syn-cmt:#5c6773;\n"
    "}\n"
    "*,*::before,*::after{box-sizing:border-box;}\n"
    "html,body{margin:0;padding:0;background:var(--bg);color:var(--text);font-"
    "family:var(--sans);font-size:15px;line-height:1.58;-webkit-font-smoothing:"
    "antialiased;}\n"
    "a{color:var(--link);text-decoration:none;}a:hover{color:var(--link-hover);"
    "text-decoration:underline;}\n"
    "code,pre{font-family:var(--mono);}\n"
    ".k-mod{color:var(--c-mod);}.k-struct{color:var(--c-struct);}.k-enum{color:"
    "var(--c-enum);}.k-proc{color:var(--c-proc);}.k-const{color:var(--c-const);"
    "}\n"
    ".ty-link{color:var(--syn-ty);text-decoration:none;border-bottom:1px "
    "dotted var(--border-strong);}\n"
    ".ty-link:hover{color:var(--link-hover);border-bottom-style:solid;text-"
    "decoration:none;}\n"
    ".layout{display:flex;min-height:100vh;}\n"
    ".sidebar{width:var(--sidebar-w);flex-shrink:0;background:var(--sidebar-bg)"
    ";border-right:1px solid "
    "var(--border);position:sticky;top:0;height:100vh;overflow-y:auto;padding:"
    "18px 14px 36px;font-size:13.5px;}\n"
    ".sb-brand{display:flex;align-items:baseline;justify-content:space-between;"
    "padding-bottom:12px;margin-bottom:12px;border-bottom:1px solid "
    "var(--border);}\n"
    ".sb-logo{font-family:var(--mono);font-size:16px;font-weight:700;color:var("
    "--text);letter-spacing:-0.02em;}\n"
    ".sb-logo:hover{text-decoration:none;color:var(--link);}\n"
    ".sb-ver{font-family:var(--mono);font-size:11px;color:var(--text-faint);}\n"
    ".sb-brand-right{display:flex;align-items:center;gap:6px;}\n"
    ".sb-close-btn{display:none;background:none;border:1px solid "
    "var(--border-strong);color:var(--text-muted);font-family:var(--mono);font-"
    "size:14px;line-height:1;width:26px;height:26px;align-items:center;justify-"
    "content:center;cursor:pointer;}\n"
    ".sb-close-btn:hover{color:var(--text);background:var(--hover-bg);}\n",
    ".sb-location{font-family:var(--mono);font-size:13px;font-weight:600;"
    "padding:5px 8px;margin-bottom:12px;border:1px solid "
    "var(--border);background:var(--bg);color:var(--text);word-break:break-"
    "word;}\n"
    ".sb-heading{font-size:12px;font-weight:600;color:var(--text-muted);margin:"
    "14px 0 5px;padding-bottom:2px;border-bottom:1px solid var(--border);}\n"
    ".sb-list{list-style:none;margin:0;padding:0;}\n"
    ".sb-list li a{display:block;padding:2.5px "
    "6px;font-family:var(--mono);font-size:12.5px;border-radius:2px;overflow:"
    "hidden;text-overflow:ellipsis;white-space:nowrap;}\n"
    ".sb-list li a:hover{background:var(--hover-bg);text-decoration:none;}\n"
    ".sb-list li a.current{background:var(--bg);font-weight:600;}\n"
    ".sb-all-link{display:block;font-family:var(--mono);font-size:12px;color:"
    "var(--text-muted);margin:-6px 0 10px;padding:3px 6px;}\n"
    ".sb-all-link:hover{background:var(--hover-bg);text-decoration:none;color:"
    "var(--text);}\n"
    ".main-wrap{flex:1;min-width:0;padding:14px 36px 64px;max-width:960px;}\n"
    ".sub-nav{display:flex;align-items:center;gap:10px;margin-bottom:20px;}\n"
    ".mobile-menu-btn{display:none;background:var(--sidebar-bg);border:1px "
    "solid "
    "var(--border-strong);color:var(--text);font-family:var(--mono);font-size:"
    "12px;padding:5px 9px;cursor:pointer;}\n"
    ".search-box{position:relative;flex:1;}\n"
    ".search-input{width:100%;height:34px;padding:0 "
    "12px;font-family:var(--sans);font-size:13.5px;color:var(--text);"
    "background:var(--bg);border:1px solid "
    "var(--border-strong);border-radius:2px;outline:none;}\n"
    ".search-input:focus{border-color:var(--link);}.search-input::placeholder{"
    "color:var(--text-faint);}\n"
    ".search-results{display:none;position:absolute;top:calc(100% + "
    "2px);left:0;right:0;max-height:420px;overflow-y:auto;background:var(--bg);"
    "border:1px solid var(--border-strong);box-shadow:0 6px 20px "
    "rgba(0,0,0,0.14);z-index:60;}\n"
    ".search-results.open{display:block;}\n"
    ".sr-row{display:grid;grid-template-columns:56px 220px "
    "minmax(0,1fr);gap:10px;padding:6px 12px;border-bottom:1px solid "
    "var(--border);cursor:pointer;font-size:13px;align-items:baseline;}\n"
    ".sr-row:last-child{border-bottom:none;}.sr-row:hover,.sr-row.active{"
    "background:var(--hover-bg);}\n"
    ".sr-kind{font-family:var(--mono);font-size:11px;color:var(--text-faint);"
    "text-transform:lowercase;}\n"
    ".sr-name{font-family:var(--mono);font-weight:500;overflow:hidden;text-"
    "overflow:ellipsis;white-space:nowrap;}\n"
    ".sr-desc{color:var(--text-muted);overflow:hidden;text-overflow:ellipsis;"
    "white-space:nowrap;}\n"
    ".sr-empty{padding:10px 12px;color:var(--text-muted);font-size:13px;}\n"
    ".theme-switch{display:flex;align-items:center;border:1px solid "
    "var(--border-strong);border-radius:2px;overflow:hidden;flex-shrink:0;}\n"
    ".theme-opt{background:var(--bg);border:none;border-right:1px solid "
    "var(--border);color:var(--text-muted);font-family:var(--mono);font-size:"
    "11.5px;padding:6px 9px;cursor:pointer;}\n"
    ".theme-opt:last-child{border-right:none;}.theme-opt:hover{background:var(-"
    "-hover-bg);color:var(--text);}\n"
    ".theme-opt.active{background:var(--header-bg);color:var(--text);font-"
    "weight:600;}\n"
    ".help-btn{background:var(--bg);border:1px solid "
    "var(--border-strong);border-radius:2px;color:var(--text-muted);font-"
    "family:var(--mono);font-size:12px;font-weight:600;width:30px;height:30px;"
    "cursor:pointer;flex-shrink:0;}\n"
    ".help-btn:hover{background:var(--hover-bg);color:var(--text);}\n"
    ".main-heading{display:flex;align-items:baseline;justify-content:space-"
    "between;gap:12px;padding-bottom:8px;margin-bottom:14px;border-bottom:1px "
    "solid var(--border);flex-wrap:wrap;}\n",
    ".main-heading "
    "h1{margin:0;font-size:23px;font-weight:600;line-height:1.3;letter-spacing:"
    "-0.015em;min-width:0;max-width:100%;overflow-wrap:anywhere;word-break:"
    "break-word;}\n"
    ".heading-kind{font-weight:400;color:var(--text-muted);margin-right:6px;}\n"
    ".heading-path{font-family:var(--mono);font-size:21px;overflow-wrap:"
    "anywhere;word-break:break-word;}\n"
    ".heading-actions{font-family:var(--mono);font-size:12px;color:var(--text-"
    "muted);display:flex;align-items:center;gap:10px;}\n"
    ".action-link{background:none;border:none;color:var(--link);font-family:"
    "var(--mono);font-size:12px;padding:0;cursor:pointer;}\n"
    ".action-link:hover{text-decoration:underline;}\n"
    ".defined-in{font-family:var(--mono);font-size:12px;color:var(--text-muted)"
    ";margin:-8px 0 14px;}\n"
    ".decl-pre{background:var(--code-bg);border:1px solid "
    "var(--border);padding:12px 15px;margin:0 0 "
    "16px;font-size:13.5px;line-height:1.55;overflow-x:auto;}\n"
    ".src-drawer{display:none;background:var(--code-bg);border:1px solid "
    "var(--border);margin:-8px 0 16px;padding:10px "
    "14px;font-size:12.5px;line-height:1.5;overflow-x:auto;max-width:100%;box-"
    "sizing:border-box;-webkit-overflow-scrolling:touch;}\n"
    ".proc-item .src-drawer{margin:8px 0 10px;}\n"
    ".src-drawer.open{display:block;}\n"
    ".badge{display:inline-block;font-family:var(--mono);font-size:10.5px;font-"
    "weight:600;padding:1px "
    "6px;border-radius:3px;vertical-align:middle;margin-left:6px;letter-"
    "spacing:.02em;border:1px solid "
    "var(--border);background:var(--code-bg);color:var(--muted)}\n"
    ".badge-err{color:#e06c75;border-color:rgba(224,108,117,.38);background:"
    "rgba(224,108,117,.08)}\n"
    ".badge-opaque{color:var(--k-struct);border-color:var(--border)}\n"
    ".badge-extern{color:var(--k-const);border-color:var(--border)}\n"
    ".badge-pkg{color:var(--muted)}\n"
    ".proc-meta{display:flex;align-items:center;gap:8px;flex-shrink:0}\n"
    ".reexport-row{display:flex;align-items:baseline;justify-content:space-"
    "between;gap:12px;flex-wrap:wrap}\n"
    ".reexport-target{font-family:var(--mono);font-size:12px;color:var(--muted)"
    ";white-space:nowrap}\n"
    ".src-line-num{display:inline-block;width:36px;color:var(--text-faint);"
    "user-select:none;text-align:right;padding-right:12px;}\n"
    ".docblock{font-family:var(--body);font-size:14.5px;line-height:1.72;}\n"
    ".docblock p{margin:0 0 12px;max-width:70ch;}\n"
    ".doc-h{font-family:var(--sans);font-size:15.5px;font-weight:600;margin:"
    "18px 0 8px;color:var(--text);}\n"
    ".doc-quote{margin:8px 0 12px;padding:4px 12px;border-left:3px solid "
    "var(--border-strong);color:var(--text-muted);max-width:70ch;}\n"
    ".doc-quote p{margin:0 0 6px;}.doc-quote p:last-child{margin-bottom:0;}\n"
    ".doc-table{border-collapse:collapse;margin:10px 0 "
    "14px;font-family:var(--sans);font-size:13.5px;max-width:100%;}\n"
    ".doc-table th,.doc-table td{border:1px solid var(--border);padding:5px "
    "10px;text-align:left;}\n"
    ".doc-table th{background:var(--header-bg);font-weight:600;}\n"
    ".doc-list{margin:0 0 12px;padding-left:20px;max-width:70ch;}\n"
    ".doc-list li{margin-bottom:4px;}\n"
    ".docblock code,.item-desc code,.proc-body "
    "code{font-family:var(--mono);font-size:12.5px;background:var(--code-bg);"
    "padding:1px 4px;border-radius:2px;}\n"
    ".code-wrap{position:relative;margin:8px 0 14px;}\n"
    ".code-wrap pre{background:var(--code-bg);border:1px solid "
    "var(--border);padding:11px "
    "14px;margin:0;font-family:var(--mono);font-size:13px;line-height:1.55;"
    "overflow-x:auto;}\n"
    ".copy-btn{position:absolute;top:7px;right:8px;background:var(--bg);border:"
    "1px solid "
    "var(--border-strong);color:var(--text-muted);font-family:var(--mono);font-"
    "size:11px;padding:2px 7px;cursor:pointer;opacity:0;transition:opacity "
    "0.12s;}\n"
    ".code-wrap:hover .copy-btn,.copy-btn:focus{opacity:1;}\n"
    ".copy-btn:hover{color:var(--text);}\n",
    "h2.section-header{font-size:18px;font-weight:600;margin:26px 0 "
    "10px;padding-bottom:4px;border-bottom:1px solid "
    "var(--border);position:relative;}\n"
    ".anchor{color:var(--text-faint);font-family:var(--mono);font-size:13px;"
    "font-weight:400;margin-left:6px;opacity:0;transition:opacity "
    "0.1s;text-decoration:none;}\n"
    "h2.section-header:hover .anchor,.doc-h:hover .anchor,tr:hover "
    ".anchor,.proc-sig-bar:hover "
    ".anchor,.anchor:focus{opacity:1;text-decoration:none;}\n"
    ".anchor:hover{color:var(--link);}\n"
    ".cppref-grid{display:grid;grid-template-columns:repeat(3,minmax(0,1fr));"
    "gap:20px 26px;margin-top:16px;}\n"
    ".cppref-col-group{margin-bottom:16px;break-inside:avoid;}\n"
    ".cppref-group-title{font-size:13px;font-weight:700;color:var(--text);"
    "padding-bottom:3px;margin:0 0 6px;border-bottom:1px solid "
    "var(--border);}\n"
    ".cppref-mod-list{list-style:none;margin:0;padding:0;font-size:13px;}\n"
    ".cppref-mod-list li{padding:2px 0;line-height:1.45;}\n"
    ".cppref-mod-list a{font-family:var(--mono);font-size:12.5px;}\n"
    ".cppref-mod-note{color:var(--text-muted);font-size:12px;margin-left:4px;}"
    "\n"
    ".item-table{width:100%;border-collapse:collapse;margin:0 0 18px;}\n"
    ".item-table td{padding:5px 0;vertical-align:top;border-bottom:1px solid "
    "var(--border);}\n"
    ".item-table tr:last-child td{border-bottom:none;}\n"
    ".item-name{width:30%;padding-right:18px "
    "!important;font-family:var(--mono);font-size:13.5px;font-weight:500;white-"
    "space:nowrap;}\n"
    ".item-type{width:24%;padding-right:14px "
    "!important;font-family:var(--mono);font-size:13px;color:var(--c-struct);}"
    "\n"
    ".item-desc{color:var(--text-muted);font-size:14px;}\n"
    ".impl-header{background:var(--header-bg);border-top:1px solid "
    "var(--border);border-bottom:1px solid var(--border);padding:6px "
    "12px;margin:18px 0 "
    "10px;font-family:var(--mono);font-size:13.5px;font-weight:600;display:"
    "flex;justify-content:space-between;align-items:center;}\n"
    ".impl-group-note{font-family:var(--sans);font-weight:400;font-size:12.5px;"
    "color:var(--text-muted);}\n"
    ".proc-item{margin:0 0 14px;padding-left:14px;}\n"
    ".proc-sig-bar{display:flex;align-items:baseline;justify-content:space-"
    "between;flex-wrap:wrap;gap:4px 12px;padding:4px "
    "0;font-family:var(--mono);font-size:13.5px;line-height:1.5;}\n"
    ".proc-sig-left{display:flex;align-items:baseline;gap:6px;min-width:0;flex:"
    "1 1 auto;}\n"
    ".proc-sig-code{min-width:0;overflow-wrap:anywhere;word-break:break-word;}"
    "\n"
    ".collapse-btn{background:none;border:none;color:var(--text-faint);font-"
    "family:var(--mono);font-size:12px;padding:0;cursor:pointer;flex-shrink:0;}"
    "\n"
    ".collapse-btn:hover{color:var(--text);}\n"
    ".proc-body{padding:4px 0 6px "
    "26px;color:var(--text);font-family:var(--body);font-size:14px;line-height:"
    "1.68;}\n"
    ".proc-item.collapsed .proc-body{display:none;}\n"
    ".hl-kw{color:var(--syn-kw);font-weight:500;}.hl-ty{color:var(--syn-ty);}."
    "hl-fn{color:var(--syn-fn);}.hl-str{color:var(--syn-str);}.hl-num{color:"
    "var(--syn-num);}.hl-cmt{color:var(--syn-cmt);font-style:italic;}\n"
    ".footer{margin-top:40px;padding-top:12px;border-top:1px solid "
    "var(--border);font-family:var(--mono);font-size:12px;color:var(--text-"
    "faint);display:flex;flex-wrap:wrap;justify-content:space-between;gap:8px;}"
    "\n"
    ".pkg-subtitle{color:var(--text-muted);font-size:15px;margin:-4px 0 "
    "12px;}\n"
    ".pkg-meta{display:flex;flex-wrap:wrap;gap:6px 14px;margin:0 0 "
    "16px;padding:7px 10px;background:var(--sidebar-bg);border:1px solid "
    "var(--border);font-family:var(--mono);font-size:12px;color:var(--text-"
    "muted);}\n"
    ".pkg-meta strong{color:var(--text);font-weight:600;}\n"
    ".mod-stats{font-family:var(--mono);font-size:11.5px;color:var(--text-"
    "faint);margin-top:2px;}\n",
    ".all-jumps{display:flex;flex-wrap:wrap;gap:8px 14px;margin:0 0 "
    "18px;font-family:var(--mono);font-size:12.5px;}\n"
    ".help-modal{display:none;position:fixed;inset:0;z-index:80;background:"
    "rgba(0,0,0,0.45);align-items:center;justify-content:center;padding:16px;}"
    "\n"
    ".help-modal.open{display:flex;}\n"
    ".help-card{background:var(--bg);border:1px solid "
    "var(--border-strong);max-width:460px;width:100%;padding:18px "
    "20px;box-shadow:0 10px 30px rgba(0,0,0,0.22);}\n"
    ".help-card-hd{display:flex;justify-content:space-between;align-items:"
    "center;padding-bottom:8px;margin-bottom:12px;border-bottom:1px solid "
    "var(--border);font-weight:600;font-size:15px;}\n"
    ".help-tbl{width:100%;border-collapse:collapse;font-size:13px;}\n"
    ".help-tbl td{padding:5px 0;border-bottom:1px solid var(--border);}\n"
    ".help-tbl tr:last-child td{border-bottom:none;}\n"
    ".help-tbl "
    "kbd{font-family:var(--mono);font-size:11.5px;background:var(--code-bg);"
    "border:1px solid var(--border-strong);border-radius:2px;padding:1px "
    "5px;color:var(--text);}\n"
    ".backdrop{display:none;position:fixed;inset:0;background:rgba(0,0,0,0.35);"
    "z-index:30;}.backdrop.open{display:block;}\n"
    "@media(hover:none){.copy-btn{opacity:0.85;}.anchor{opacity:0.55;}}\n"
    "@media(max-width:900px){.cppref-grid{grid-template-columns:repeat(2,"
    "minmax(0,1fr));}}\n"
    "@media(max-width:780px){html,body{overflow-x:clip;}.main-heading "
    "h1{font-size:19px;}.heading-path{font-size:17px;}.proc-item{padding-left:"
    "0;}.proc-body{padding-left:18px;}.proc-meta{padding-left:24px;}.mobile-"
    "menu-btn{display:inline-flex;align-items:center;height:34px;padding:0 "
    "11px;font-size:13px;order:1;}.theme-switch{order:2;margin-left:auto;}."
    "theme-opt{height:34px;padding:0 "
    "10px;font-size:12px;}.help-btn{order:2;height:34px;width:34px;}.search-"
    "box{order:3;flex:1 0 "
    "100%;min-width:0;}.search-input{height:38px;font-size:16px;}.sub-nav{flex-"
    "wrap:wrap;gap:8px;position:sticky;top:0;background:var(--bg);padding:8px "
    "0;margin:-12px 0 14px;z-index:25;border-bottom:1px solid "
    "var(--border);}.sidebar{position:fixed;left:0;top:0;bottom:0;z-index:40;"
    "width:260px;transform:translateX(-100%);transition:transform 0.16s "
    "ease;}.sidebar.open{transform:translateX(0);}.sb-close-btn{display:inline-"
    "flex;}.main-wrap{padding:12px 16px "
    "48px;}.cppref-grid{grid-template-columns:1fr;}.cppref-mod-list "
    "li{padding:4px "
    "0;}.item-name,.item-type,.item-desc{display:block;width:auto;white-space:"
    "normal;}.proc-sig-bar{flex-direction:column;gap:2px;}.proc-sig-left{max-"
    "width:100%;overflow-wrap:anywhere;}.proc-item{padding-left:6px;}.proc-"
    "body{padding-left:14px;}.sr-row{grid-template-columns:52px "
    "minmax(0,1fr);gap:2px 8px;}.sr-desc{grid-column:1 / -1;}}\n"
    "</style>\n"
    "</head>\n"
    "<body>\n"
    "<div id=\"backdrop\" class=\"backdrop\"></div>\n"
    "<div id=\"helpModal\" class=\"help-modal\" role=\"dialog\" "
    "aria-modal=\"true\" aria-label=\"Keyboard shortcuts\">\n"
    "  <div class=\"help-card\">\n"
    "    <div class=\"help-card-hd\"><span>Keyboard Shortcuts &amp; "
    "Search</span><button id=\"closeHelpBtn\" class=\"action-link\" "
    "type=\"button\">[close]</button></div>\n"
    "    <table class=\"help-tbl\">\n"
    "      <tr><td><kbd>S</kbd> or <kbd>/</kbd></td><td>Focus search "
    "box</td></tr>\n"
    "      <tr><td><kbd>?</kbd></td><td>Show or hide this help</td></tr>\n"
    "      <tr><td><kbd>+</kbd> / <kbd>-</kbd></td><td>Expand / collapse all "
    "procs</td></tr>\n"
    "      <tr><td><kbd>Esc</kbd></td><td>Close search, help, or "
    "menu</td></tr>\n"
    "      <tr><td><code>struct:</code> <code>proc:</code> <code>enum:</code> "
    "<code>field:</code></td><td>Filter search by item kind</td></tr>\n"
    "      <tr><td><code>-&gt; Type</code></td><td>Filter by return "
    "type</td></tr>\n"
    "    </table>\n"
    "  </div>\n"
    "</div>\n"
    "<div class=\"layout\">\n",
    "  <aside id=\"sidebar\" class=\"sidebar\" aria-label=\"Documentation "
    "sidebar\"></aside>\n"
    "  <div class=\"main-wrap\">\n"
    "    <nav class=\"sub-nav\" aria-label=\"Search and theme\">\n"
    "      <button id=\"menuBtn\" class=\"mobile-menu-btn\" "
    "type=\"button\">Menu</button>\n"
    "      <div class=\"search-box\">\n"
    "        <input id=\"searchInput\" class=\"search-input\" type=\"search\" "
    "placeholder=\"Search docs (S or /)...\" autocomplete=\"off\" "
    "spellcheck=\"false\" />\n"
    "        <div id=\"searchResults\" class=\"search-results\" "
    "role=\"listbox\"></div>\n"
    "      </div>\n"
    "      <div class=\"theme-switch\" role=\"group\" aria-label=\"Theme\">\n"
    "        <button type=\"button\" class=\"theme-opt active\" "
    "data-set-theme=\"light\">Light</button>\n"
    "        <button type=\"button\" class=\"theme-opt\" "
    "data-set-theme=\"dark\">Dark</button>\n"
    "        <button type=\"button\" class=\"theme-opt\" "
    "data-set-theme=\"ayu\">Ayu</button>\n"
    "      </div>\n"
    "      <button id=\"helpBtn\" class=\"help-btn\" type=\"button\" "
    "title=\"Keyboard shortcuts (?)\">?</button>\n"
    "    </nav>\n"
    "    <main id=\"content\"></main>\n"
    "  </div>\n"
    "</div>\n"
    "<script>\n"
    "const DOC_DATA = ",
};

static const char *const DOC_HTML_JS_PARTS[] = {
    ";\n"
    "(function(){\n"
    "\"use strict\";\n"
    "const MOD_MAP={};const TYPE_MAP={};const SYM_MAP={};const "
    "TYPE_PROC_MAP={};const SEARCH_INDEX=[];\n"
    "function symCls(k){return "
    "k===\"enum\"?\"k-enum\":k===\"proc\"?\"k-proc\":(k===\"const\"?\"k-"
    "const\":\"k-struct\");}\n"
    "function "
    "addMap(map,key,val){if(!map[key])map[key]=[];map[key].push(val);}\n"
    "DOC_DATA.modules.forEach(function(m){\n"
    "  MOD_MAP[m.id]=m;\n"
    "  var mRoute=\"#/mod/\"+encodeURIComponent(m.id);\n"
    "  "
    "SEARCH_INDEX.push({kind:\"mod\",cls:\"k-mod\",name:m.id,shortName:m.id."
    "split(\".\").pop(),modId:m.id,sig:\"\",desc:m.short_doc||m.file,route:"
    "mRoute});\n"
    "  (m.symbols||[]).forEach(function(s){\n"
    "    var cls=symCls(s.kind);\n"
    "    var "
    "route=\"#/sym/\"+encodeURIComponent(m.id)+\"/"
    "\"+encodeURIComponent(s.name);\n"
    "    var entry={route:route,modId:m.id,kind:s.kind,name:s.name};\n"
    "    addMap(SYM_MAP,s.name,entry);\n"
    "    addMap(SYM_MAP,m.id+\".\"+s.name,entry);\n"
    "    "
    "if(s.kind===\"struct\"||s.kind===\"union\"||s.kind===\"enum\"||s.kind==="
    "\"type\"){\n"
    "      addMap(TYPE_MAP,s.name,entry);\n"
    "      addMap(TYPE_MAP,m.id+\".\"+s.name,entry);\n"
    "    }\n"
    "    "
    "SEARCH_INDEX.push({kind:s.kind,cls:cls,name:m.id+\".\"+s.full_name,"
    "shortName:s.name,modId:m.id,sig:s.signature||s.decl||\"\",desc:s.short_"
    "doc||s.signature||\"\",route:route});\n"
    "    (s.fields||[]).forEach(function(f){\n"
    "      "
    "SEARCH_INDEX.push({kind:\"field\",cls:\"k-struct\",name:s.name+\".\"+f."
    "name,shortName:f.name,modId:m.id,sig:f.type||\"\",desc:f.doc||f.type||"
    "\"\",route:route+\"#f-\"+encodeURIComponent(f.name)});\n"
    "    });\n"
    "    (s.variants||[]).forEach(function(v){\n"
    "      "
    "SEARCH_INDEX.push({kind:\"variant\",cls:\"k-enum\",name:s.name+\".\"+v."
    "name,shortName:v.name,modId:m.id,sig:v.value||\"\",desc:v.doc||\"\",route:"
    "route+\"#v-\"+encodeURIComponent(v.name)});\n"
    "    });\n"
    "    (s.procs||[]).forEach(function(mt){\n"
    "      var mR=route+\"#m-\"+encodeURIComponent(mt.name);\n"
    "      var mk=mt.is_static?\"assoc\":\"receiver\";\n"
    "      var me={route:mR,modId:m.id,kind:mk,name:mt.name};\n"
    "      addMap(TYPE_PROC_MAP,s.name+\".\"+mt.name,me);\n"
    "      addMap(TYPE_PROC_MAP,m.id+\".\"+s.name+\".\"+mt.name,me);\n"
    "      "
    "SEARCH_INDEX.push({kind:mk,cls:\"k-proc\",name:s.name+\".\"+mt.name,"
    "shortName:mt.name,modId:m.id,sig:mt.signature||\"\",desc:mt.short_doc||mt."
    "signature||\"\",route:mR});\n"
    "    });\n"
    "  });\n"
    "});\n"
    "function pickBest(list,curMod){\n"
    "  if(!list||!list.length)return null;\n"
    "  if(curMod){for(var "
    "i=0;i<list.length;i++){if(list[i].modId===curMod)return list[i].route;}}\n"
    "  return list[0].route;\n"
    "}\n"
    "function resolveTypeLink(name,curMod){return "
    "pickBest(TYPE_MAP[name],curMod);}\n"
    "function resolveIntraLink(raw,curMod,curSym){\n"
    "  var t=String(raw||\"\").trim().replace(/\\(\\)$/,\"\");\n"
    "  if(!t)return null;\n"
    "  if(MOD_MAP[t])return \"#/mod/\"+encodeURIComponent(t);\n"
    "  var root=DOC_DATA.root_mod_id||DOC_DATA.title||\"\";\n"
    "  if(root&&MOD_MAP[root+\".\"+t])return "
    "\"#/mod/\"+encodeURIComponent(root+\".\"+t);\n"
    "  if(curSym&&TYPE_PROC_MAP[curSym+\".\"+t])return "
    "pickBest(TYPE_PROC_MAP[curSym+\".\"+t],curMod);\n"
    "  if(curMod&&SYM_MAP[curMod+\".\"+t])return "
    "SYM_MAP[curMod+\".\"+t][0].route;\n"
    "  if(SYM_MAP[t])return pickBest(SYM_MAP[t],curMod);\n"
    "  if(TYPE_PROC_MAP[t])return pickBest(TYPE_PROC_MAP[t],curMod);\n"
    "  return null;\n"
    "}\n"
    "function esc(s){return "
    "String(s||\"\").replace(/&/g,\"&amp;\").replace(/</g,\"&lt;\").replace(/>/"
    "g,\"&gt;\").replace(/\"/g,\"&quot;\");}\n"
    "function slugify(s){return "
    "\"h-\"+String(s||\"\").toLowerCase().replace(/[^a-z0-9]+/"
    "g,\"-\").replace(/^-|-$/g,\"\");}\n"
    "function fmtDoc(s,curMod,curSym){\n"
    "  var t=esc(s);\n"
    "  t=t.replace(/\\[`([^`]+)`\\]\\(([^)]+)\\)/g,function(_,lbl,u){\n"
    "    if(/^(https?:\\/\\/|#|\\/)/.test(u))return '<a "
    "href=\"'+u+'\"'+(/^https?:/.test(u)?' target=\"_blank\" "
    "rel=\"noopener\"':'')+'><code>'+lbl+'</code></a>';\n"
    "    var r=resolveIntraLink(u,curMod,curSym);return r?'<a "
    "href=\"'+r+'\"><code>'+lbl+'</code></a>':'<code>'+lbl+'</code>';\n"
    "  });\n",
    "  t=t.replace(/\\[`([^`]+)`\\]/g,function(_,lbl){\n"
    "    var r=resolveIntraLink(lbl,curMod,curSym);return r?'<a "
    "href=\"'+r+'\"><code>'+lbl+'</code></a>':'<code>'+lbl+'</code>';\n"
    "  });\n"
    "  t=t.replace(/\\[([^\\]]+)\\]\\(([^)]+)\\)/g,function(_,lbl,u){\n"
    "    if(/^(https?:\\/\\/|#|\\/)/.test(u))return '<a "
    "href=\"'+u+'\"'+(/^https?:/.test(u)?' target=\"_blank\" "
    "rel=\"noopener\"':'')+'>'+lbl+'</a>';\n"
    "    var r=resolveIntraLink(u,curMod,curSym);return r?'<a "
    "href=\"'+r+'\">'+lbl+'</a>':lbl;\n"
    "  });\n"
    "  t=t.replace(/`([^`]+)`/g,\"<code>$1</code>\");\n"
    "  t=t.replace(/\\*\\*([^*]+)\\*\\*/g,\"<strong>$1</strong>\");\n"
    "  t=t.replace(/\\*([^*]+)\\*/g,\"<em>$1</em>\");\n"
    "  t=t.replace(/~~([^~]+)~~/g,\"<del>$1</del>\");\n"
    "  return t;\n"
    "}\n"
    "function codeBox(c,curMod){return '<div class=\"code-wrap\"><button "
    "type=\"button\" class=\"copy-btn\" "
    "data-copy=\"'+esc(c)+'\">Copy</button><pre>'+hl(c,curMod)+'</pre></"
    "div>';}\n"
    "function renderDoc(raw,curMod,curSym){\n"
    "  if(!raw)return \"\";\n"
    "  var "
    "lines=String(raw).replace(/\\r\\n/g,\"\\n\").split(\"\\n\"),out=[],i=0;\n"
    "  function isBlk(x){var tr=x.trim();return "
    "/^```/.test(tr)||/^#{1,4}\\s+/.test(tr)||/^[-*]\\s+/.test(tr)||/"
    "^\\d+\\.\\s+/.test(tr)||/^>\\s?/.test(tr)||/^Example:\\s*$/i.test(tr);}\n"
    "  while(i<lines.length){\n"
    "    var ln=lines[i],tr=ln.trim();\n"
    "    if(/^```/.test(tr)){\n"
    "      i++;var "
    "cb=[];while(i<lines.length&&!/^```/"
    ".test(lines[i].trim())){cb.push(lines[i]);i++;}\n"
    "      "
    "if(i<lines.length)i++;out.push(codeBox(cb.join(\"\\n\")));continue;\n"
    "    }\n"
    "    "
    "if(/^Example:\\s*$/i.test(tr)&&i+1<lines.length&&(/^\\s{2,}/"
    ".test(lines[i+1])||lines[i+1].trim()===\"\")){\n"
    "      out.push(\"<p><strong>Example:</strong></p>\");i++;\n"
    "      while(i<lines.length&&lines[i].trim()===\"\")i++;\n"
    "      var "
    "ex=[];while(i<lines.length&&(/^\\s{2,}/"
    ".test(lines[i])||lines[i].trim()===\"\")){ex.push(lines[i]);i++;}\n"
    "      while(ex.length&&ex[ex.length-1].trim()===\"\")ex.pop();\n"
    "      var minI=99;ex.forEach(function(x){if(x.trim()){var "
    "m=x.match(/^(\\s*)/)[1].length;if(m<minI)minI=m;}});\n"
    "      if(minI<99)ex=ex.map(function(x){return x.slice(minI);});\n"
    "      out.push(codeBox(ex.join(\"\\n\")));continue;\n"
    "    }\n"
    "    var hm=tr.match(/^(#{1,4})\\s+(.+)$/);\n"
    "    if(hm){\n"
    "      var hid=slugify(hm[2]);\n"
    "      out.push('<h3 id=\"'+hid+'\" "
    "class=\"doc-h\">'+fmtDoc(hm[2],curMod,curSym)+'</h3>');i++;continue;\n"
    "    }\n"
    "    if(/^>\\s?/.test(tr)){\n"
    "      var "
    "bq=[];while(i<lines.length&&/^>\\s?/"
    ".test(lines[i].trim())){bq.push(lines[i].trim().replace(/^>\\s?/"
    ",\"\"));i++;}\n"
    "      out.push('<blockquote "
    "class=\"doc-quote\">'+renderDoc(bq.join(\"\\n\"),curMod,curSym)+'</"
    "blockquote>');continue;\n"
    "    }\n"
    "    "
    "if(tr.indexOf(\"|\")>=0&&i+1<lines.length&&/^\\|?[\\s:-]+\\|[\\s|:-]+$/"
    ".test(lines[i+1].trim())){\n"
    "      function splitRow(r){return "
    "r.trim().replace(/^\\||\\|$/g,\"\").split(\"|\").map(function(c){return "
    "c.trim();});}\n"
    "      var hdr=splitRow(lines[i]);i+=2;var rows=[];\n"
    "      "
    "while(i<lines.length&&lines[i].trim()&&lines[i].indexOf(\"|\")>=0){rows."
    "push(splitRow(lines[i]));i++;}\n"
    "      var tb='<table "
    "class=\"doc-table\"><thead><tr>'+hdr.map(function(c){return "
    "'<th>'+fmtDoc(c,curMod,curSym)+'</th>';}).join(\"\")+'</tr></"
    "thead><tbody>';\n"
    "      tb+=rows.map(function(r){return '<tr>'+r.map(function(c){return "
    "'<td>'+fmtDoc(c,curMod,curSym)+'</td>';}).join(\"\")+'</"
    "tr>';}).join(\"\")+'</tbody></table>';\n"
    "      out.push(tb);continue;\n"
    "    }\n"
    "    if(/^[-*]\\s+/.test(tr)){\n"
    "      var "
    "li=[];while(i<lines.length&&/^[-*]\\s+/"
    ".test(lines[i].trim())){li.push(\"<li>\"+fmtDoc(lines[i].trim().slice(2),"
    "curMod,curSym)+\"</li>\");i++;}\n"
    "      out.push('<ul "
    "class=\"doc-list\">'+li.join(\"\")+\"</ul>\");continue;\n"
    "    }\n"
    "    if(/^\\d+\\.\\s+/.test(tr)){\n",
    "      var "
    "oi=[];while(i<lines.length&&/^\\d+\\.\\s+/"
    ".test(lines[i].trim())){oi.push(\"<li>\"+fmtDoc(lines[i].trim().replace(/"
    "^\\d+\\.\\s+/,\"\"),curMod,curSym)+\"</li>\");i++;}\n"
    "      out.push('<ol "
    "class=\"doc-list\">'+oi.join(\"\")+\"</ol>\");continue;\n"
    "    }\n"
    "    if(!tr){i++;continue;}\n"
    "    var "
    "p=[];while(i<lines.length&&lines[i].trim()&&!isBlk(lines[i])){p.push("
    "lines[i].trim());i++;}\n"
    "    if(p.length)out.push(\"<p>\"+fmtDoc(p.join(\" "
    "\"),curMod,curSym)+\"</p>\");\n"
    "  }return out.join(\"\");\n"
    "}\n"
    "function copyText(txt,btn){function done(){var "
    "o=btn.textContent;btn.textContent=\"Copied\";setTimeout(function(){btn."
    "textContent=o;},1200);}if(navigator.clipboard&&navigator.clipboard."
    "writeText){navigator.clipboard.writeText(txt).then(done,function(){"
    "fallbackCopy(txt);done();});}else{fallbackCopy(txt);done();}}\n"
    "function fallbackCopy(txt){var "
    "ta=document.createElement(\"textarea\");ta.value=txt;ta.style.position="
    "\"fixed\";ta.style.opacity=\"0\";document.body.appendChild(ta);ta.select()"
    ";try{document.execCommand(\"copy\");}catch(_){}document.body.removeChild("
    "ta);}\n"
    "var KWS=new "
    "Set([\"pub\",\"pkg\",\"proc\",\"struct\",\"union\",\"enum\",\"type\","
    "\"const\",\"mut\",\"let\",\"import\",\"extern\",\"error\",\"return\","
    "\"if\",\"else\",\"for\",\"while\",\"defer\",\"try\",\"catch\",\"nullptr\","
    "\"true\",\"false\",\"where\"]);\n"
    "var TYS=new "
    "Set([\"void\",\"bool\",\"i8\",\"i16\",\"i32\",\"i64\",\"u8\",\"u16\","
    "\"u32\",\"u64\",\"usize\",\"isize\",\"f32\",\"f64\",\"str\",\"c_str\","
    "\"char\"]);\n"
    "function hl(code,curMod){\n"
    "  var out=[],i=0,s=String(code||\"\");\n"
    "  while(i<s.length){\n"
    "    if(s.slice(i,i+2)===\"//\"){var "
    "nl=s.indexOf(\"\\n\",i);if(nl<0)nl=s.length;out.push('<span "
    "class=\"hl-cmt\">'+esc(s.slice(i,nl))+\"</span>\");i=nl;continue;}\n"
    "    if(s.slice(i,i+2)===\"/*\"){var "
    "en=s.indexOf(\"*/\",i+2);en=en<0?s.length:en+2;out.push('<span "
    "class=\"hl-cmt\">'+esc(s.slice(i,en))+\"</span>\");i=en;continue;}\n"
    "    if(s[i]==='\"'||s[i]===\"'\"){var "
    "q=s[i],j=i+1;while(j<s.length&&s[j]!==q){if(s[j]==='\\\\')j++;j++;}j=Math."
    "min(j+1,s.length);out.push('<span "
    "class=\"hl-str\">'+esc(s.slice(i,j))+\"</span>\");i=j;continue;}\n"
    "    if(/[0-9]/.test(s[i])&&(i===0||!/[A-Za-z0-9_]/.test(s[i-1]))){var "
    "j=i;while(j<s.length&&/[0-9a-fA-FxX_.]/.test(s[j]))j++;out.push('<span "
    "class=\"hl-num\">'+esc(s.slice(i,j))+\"</span>\");i=j;continue;}\n"
    "    if(/[A-Za-z_$]/.test(s[i])){var "
    "j=i;while(j<s.length&&/[A-Za-z0-9_$]/.test(s[j]))j++;var w=s.slice(i,j);\n"
    "      if(KWS.has(w))out.push('<span "
    "class=\"hl-kw\">'+esc(w)+\"</span>\");\n"
    "      else if(TYS.has(w)||w[0]==='$')out.push('<span "
    "class=\"hl-ty\">'+esc(w)+\"</span>\");\n"
    "      else if(/^[A-Z]/.test(w)){\n"
    "        var lnk=curMod?resolveTypeLink(w,curMod):null;\n"
    "        if(lnk)out.push('<a class=\"ty-link\" "
    "href=\"'+lnk+'\">'+esc(w)+'</a>');\n"
    "        else out.push('<span class=\"hl-ty\">'+esc(w)+\"</span>\");\n"
    "      }\n"
    "      else if(s[j]==='(')out.push('<span "
    "class=\"hl-fn\">'+esc(w)+\"</span>\");\n"
    "      else out.push(esc(w));i=j;continue;}\n"
    "    out.push(esc(s[i]));i++;\n"
    "  }return out.join(\"\");\n"
    "}\n"
    "function stripPkgPrefix(id){\n"
    "  var root=DOC_DATA.root_mod_id||DOC_DATA.title||\"\";\n"
    "  if(root&&id.indexOf(root+\".\")===0)return id.slice(root.length+1);\n"
    "  if(id.indexOf(\"src.\")===0)return id.slice(4);\n"
    "  return id;\n"
    "}\n"
    "function modStats(m){\n"
    "  var syms=m.symbols||[];if(!syms.length)return \"\";\n"
    "  var st=0,en=0,pr=0,ot=0;\n"
    "  "
    "syms.forEach(function(s){if(s.kind===\"struct\"||s.kind===\"union\")st++;"
    "else if(s.kind===\"enum\")en++;else if(s.kind===\"proc\")pr++;else "
    "ot++;});\n"
    "  var p=[];if(st)p.push(st+(st===1?\" struct\":\" "
    "structs\"));if(en)p.push(en+(en===1?\" enum\":\" "
    "enums\"));if(pr)p.push(pr+(pr===1?\" proc\":\" "
    "procs\"));if(ot&&!p.length)p.push(ot+(ot===1?\" item\":\" items\"));\n"
    "  return p.join(\" · \");\n"
    "}\n"
    "function groupModules(mods){\n",
    "  var allStd=mods.length>0&&mods.every(function(m){return "
    "m.id===\"std\"||m.id.indexOf(\"std.\")===0;});\n"
    "  if(!allStd){\n"
    "    var pb={};\n"
    "    mods.forEach(function(m){\n"
    "      var clean=stripPkgPrefix(m.id);\n"
    "      var dot=clean.indexOf(\".\");\n"
    "      var grp=dot>0?clean.slice(0,dot):\"Modules\";\n"
    "      if(!pb[grp])pb[grp]=[];pb[grp].push(m);\n"
    "    });\n"
    "    var keys=Object.keys(pb).sort(function(a,b){if(a===\"Modules\")return "
    "-1;if(b===\"Modules\")return 1;return a.localeCompare(b);});\n"
    "    return keys.map(function(k){return {name:k,modules:pb[k]};});\n"
    "  }\n"
    "  var order=[\"Core & Memory\",\"Collections\",\"Strings & "
    "Formatting\",\"I/O & Filesystem\",\"Networking & HTTP\",\"Encoding & "
    "JSON\",\"Crypto & Hashing\",\"Math & Random\",\"System & "
    "Concurrency\",\"Testing & Other\"];\n"
    "  var buckets={};order.forEach(function(k){buckets[k]=[];});\n"
    "  mods.forEach(function(m){\n"
    "    var id=m.id;\n"
    "    "
    "if(id===\"std\"||id===\"std.mem\"||id===\"std.option\"||id===\"std."
    "slice\")buckets[\"Core & Memory\"].push(m);\n"
    "    else "
    "if(id.indexOf(\"std.collections\")===0)buckets[\"Collections\"].push(m);\n"
    "    else "
    "if(id===\"std.string\"||id===\"std.utf8\"||id===\"std.fmt\")buckets["
    "\"Strings & Formatting\"].push(m);\n"
    "    else "
    "if(id===\"std.io\"||id===\"std.fs\"||id===\"std.path\"||id===\"std.term\"|"
    "|id===\"std.log\")buckets[\"I/O & Filesystem\"].push(m);\n"
    "    else "
    "if(id.indexOf(\"std.net\")===0||id.indexOf(\"std.http\")===0)buckets["
    "\"Networking & HTTP\"].push(m);\n"
    "    else "
    "if(id.indexOf(\"std.encoding\")===0||id.indexOf(\"std.json\")===0)buckets["
    "\"Encoding & JSON\"].push(m);\n"
    "    else "
    "if(id.indexOf(\"std.crypto\")===0||id===\"std.hash\")buckets[\"Crypto & "
    "Hashing\"].push(m);\n"
    "    else if(id===\"std.math\"||id===\"std.rand\")buckets[\"Math & "
    "Random\"].push(m);\n"
    "    else "
    "if(id===\"std.os\"||id===\"std.time\"||id===\"std.sync\")buckets[\"System "
    "& Concurrency\"].push(m);\n"
    "    else buckets[\"Testing & Other\"].push(m);\n"
    "  });\n"
    "  return order.filter(function(k){return "
    "buckets[k].length>0;}).map(function(k){return "
    "{name:k,modules:buckets[k]};});\n"
    "}\n"
    "var GROUPS=groupModules(DOC_DATA.modules);\n"
    "var "
    "state={view:\"home\",modId:\"\",symName:\"\",allCollapsed:false,srMatches:"
    "[],srIdx:0,pendingAnchor:null};\n"
    "function parseHash(){\n"
    "  var raw=location.hash||DOC_DATA.initial_route||\"#/home\";\n"
    "  var p=raw.replace(/^#\\/?/,\"\").split(\"#\");\n"
    "  state.pendingAnchor=p[1]||null;\n"
    "  var segs=p[0].split(\"/\");\n"
    "  "
    "if(segs[0]===\"all\"){state.view=\"all\";state.modId=\"\";state.symName="
    "\"\";return;}\n"
    "  if(segs[0]===\"mod\"&&segs[1]&&MOD_MAP[decodeURIComponent(segs[1])]){\n"
    "    "
    "state.view=\"mod\";state.modId=decodeURIComponent(segs[1]);state.symName="
    "\"\";return;\n"
    "  }\n"
    "  "
    "if(segs[0]===\"sym\"&&segs[1]&&segs[2]&&MOD_MAP[decodeURIComponent(segs[1]"
    ")]){\n"
    "    "
    "state.view=\"sym\";state.modId=decodeURIComponent(segs[1]);state.symName="
    "decodeURIComponent(segs[2]);return;\n"
    "  }\n"
    "  "
    "if(DOC_DATA.modules.length===1){state.view=\"mod\";state.modId=DOC_DATA."
    "modules[0].id;state.symName=\"\";return;}\n"
    "  state.view=\"home\";state.modId=\"\";state.symName=\"\";\n"
    "}\n"
    "function navigate(r){if(location.hash===r){parseHash();render();}else "
    "location.hash=r;}\n"
    "function renderSidebar(){\n"
    "  var sb=document.getElementById(\"sidebar\"),out=[];\n"
    "  out.push('<div class=\"sb-brand\"><a class=\"sb-logo\" "
    "href=\"#/home\">'+esc(DOC_DATA.title)+'</a><div "
    "class=\"sb-brand-right\">'+(DOC_DATA.version?'<span "
    "class=\"sb-ver\">'+esc(DOC_DATA.version)+'</span>':'')+'<button "
    "id=\"closeDrawerBtn\" class=\"sb-close-btn\" type=\"button\" "
    "aria-label=\"Close menu\">&times;</button></div></div>');\n"
    "  if(state.view===\"home\"||state.view===\"all\"){\n"
    "    out.push('<div "
    "class=\"sb-location\">'+esc(DOC_DATA.kind||\"Library\")+' "
    "'+esc(DOC_DATA.title)+'</div>');\n",
    "    out.push('<a class=\"sb-all-link'+(state.view===\"all\"?\" "
    "current\":\"\")+'\" href=\"#/all\">All items &rarr;</a>');\n"
    "    if(state.view===\"home\"&&GROUPS.length>1){out.push('<div "
    "class=\"sb-heading\">Groups</div><ul "
    "class=\"sb-list\">');GROUPS.forEach(function(g){out.push('<li><a "
    "href=\"#/home\" "
    "data-scroll-group=\"'+esc(g.name)+'\">'+esc(g.name)+'</a></"
    "li>');});out.push('</ul>');}\n"
    "    out.push('<div class=\"sb-heading\">Modules "
    "('+DOC_DATA.modules.length+')</div><ul class=\"sb-list\">');\n"
    "    DOC_DATA.modules.forEach(function(m){out.push('<li><a class=\"k-mod\" "
    "href=\"#/mod/'+encodeURIComponent(m.id)+'\">'+esc(m.id)+'</a></li>');});\n"
    "    out.push('</ul>');\n"
    "  }else if(state.view===\"mod\"){\n"
    "    var m=MOD_MAP[state.modId];\n"
    "    out.push('<div class=\"sb-location\">Module '+esc(m.id)+'</div>');\n"
    "    out.push('<a class=\"sb-all-link\" href=\"#/all\">All items "
    "&rarr;</a>');\n"
    "    if(m.reexports&&m.reexports.length)out.push('<div "
    "class=\"sb-heading\">Sections</div><ul class=\"sb-list\"><li><a "
    "href=\"#/mod/'+encodeURIComponent(m.id)+'#reexports\">Re-exports "
    "('+m.reexports.length+')</a></li></ul>');\n"
    "    var "
    "secs=[[\"Structs\",[\"struct\",\"union\"],\"k-struct\"],[\"Enums\",["
    "\"enum\"],\"k-enum\"],[\"Aliases\",[\"type\"],\"k-struct\"],["
    "\"Constants\",[\"const\"],\"k-const\"],[\"Procedures\",[\"proc\"],\"k-"
    "proc\"]];\n"
    "    secs.forEach(function(sc){\n"
    "      var items=(m.symbols||[]).filter(function(s){return "
    "sc[1].indexOf(s.kind)>=0;});\n"
    "      if(!items.length)return;\n"
    "      out.push('<div class=\"sb-heading\">'+sc[0]+'</div><ul "
    "class=\"sb-list\">');\n"
    "      items.forEach(function(s){\n"
    "        var "
    "href=\"#/sym/\"+encodeURIComponent(m.id)+\"/"
    "\"+encodeURIComponent(s.name);\n"
    "        out.push('<li><a class=\"'+sc[2]+'\" "
    "href=\"'+href+'\">'+esc(s.full_name)+'</a></li>');\n"
    "      });out.push('</ul>');\n"
    "    });\n"
    "    if(DOC_DATA.modules.length>1)out.push('<div "
    "class=\"sb-heading\">'+esc(DOC_DATA.title)+'</div><ul "
    "class=\"sb-list\"><li><a href=\"#/home\">&larr; all "
    "modules</a></li></ul>');\n"
    "  }else{\n"
    "    var m=MOD_MAP[state.modId];\n"
    "    var sym=(m.symbols||[]).find(function(s){return "
    "s.name===state.symName;});\n"
    "    var "
    "sBase=\"#/sym/\"+encodeURIComponent(m.id)+\"/"
    "\"+encodeURIComponent(sym?sym.name:state.symName);\n"
    "    out.push('<div "
    "class=\"sb-location\">'+esc(sym?sym.full_name:state.symName)+'</div>');\n"
    "    out.push('<a class=\"sb-all-link\" href=\"#/all\">All items "
    "&rarr;</a>');\n"
    "    if(sym&&sym.fields&&sym.fields.length){out.push('<div "
    "class=\"sb-heading\">Fields ('+sym.fields.length+')</div><ul "
    "class=\"sb-list\">');sym.fields.forEach(function(f){out.push('<li><a "
    "href=\"'+sBase+'#f-'+encodeURIComponent(f.name)+'\">'+esc(f.name)+'</a></"
    "li>');});out.push('</ul>');}\n"
    "    if(sym&&sym.variants&&sym.variants.length){out.push('<div "
    "class=\"sb-heading\">Variants ('+sym.variants.length+')</div><ul "
    "class=\"sb-list\">');sym.variants.forEach(function(v){out.push('<li><a "
    "class=\"k-enum\" "
    "href=\"'+sBase+'#v-'+encodeURIComponent(v.name)+'\">'+esc(v.name)+'</a></"
    "li>');});out.push('</ul>');}\n"
    "    if(sym&&sym.procs&&sym.procs.length){\n"
    "      var sAssoc=sym.procs.filter(function(mt){return !!mt.is_static;});\n"
    "      var sRecv=sym.procs.filter(function(mt){return !mt.is_static;});\n"
    "      if(sAssoc.length){out.push('<div class=\"sb-heading\">Associated "
    "Procs ('+sAssoc.length+')</div><ul "
    "class=\"sb-list\">');sAssoc.forEach(function(mt){out.push('<li><a "
    "class=\"k-proc\" "
    "href=\"'+sBase+'#m-'+encodeURIComponent(mt.name)+'\">'+esc(mt.name)+'</"
    "a></li>');});out.push('</ul>');}\n",
    "      if(sRecv.length){out.push('<div class=\"sb-heading\">Receiver Procs "
    "('+sRecv.length+')</div><ul "
    "class=\"sb-list\">');sRecv.forEach(function(mt){out.push('<li><a "
    "class=\"k-proc\" "
    "href=\"'+sBase+'#m-'+encodeURIComponent(mt.name)+'\">'+esc(mt.name)+'</"
    "a></li>');});out.push('</ul>');}\n"
    "    }\n"
    "    out.push('<div class=\"sb-heading\">In <a class=\"k-mod\" "
    "href=\"#/mod/'+encodeURIComponent(m.id)+'\">'+esc(m.id)+'</a></div><ul "
    "class=\"sb-list\">');\n"
    "    (m.symbols||[]).forEach(function(s){\n"
    "      var cur=s.name===state.symName?\" current\":\"\";\n"
    "      out.push('<li><a class=\"'+symCls(s.kind)+cur+'\" "
    "href=\"#/sym/'+encodeURIComponent(m.id)+'/"
    "'+encodeURIComponent(s.name)+'\">'+esc(s.full_name)+'</a></li>');\n"
    "    });\n"
    "    if(DOC_DATA.modules.length>1)out.push('<li><a href=\"#/home\">&larr; "
    "all modules</a></li>');\n"
    "    out.push('</ul>');\n"
    "  }\n"
    "  sb.innerHTML=out.join(\"\");\n"
    "}\n"
    "function renderHome(){\n"
    "  var "
    "out=[],kind=DOC_DATA.kind||\"Library\",rootId=DOC_DATA.root_mod_id||DOC_"
    "DATA.title;\n"
    "  out.push('<div class=\"main-heading\"><h1><span "
    "class=\"heading-kind\">'+esc(kind)+'</span><span class=\"heading-path "
    "k-mod\">'+esc(DOC_DATA.title)+'</span></h1><div "
    "class=\"heading-actions\"><span>'+DOC_DATA.modules.length+' "
    "'+(DOC_DATA.modules.length===1?\"module\":\"modules\")+'</"
    "span>'+(DOC_DATA.version?'<span>'+esc(DOC_DATA.version)+'</span>':'')+'<a "
    "href=\"#/all\">All items</a></div></div>');\n"
    "  if(DOC_DATA.description)out.push('<p "
    "class=\"pkg-subtitle\">'+fmtDoc(DOC_DATA.description,rootId)+'</p>');\n"
    "  var meta=[];\n"
    "  if(DOC_DATA.license)meta.push('<span><strong>License:</strong> "
    "'+esc(DOC_DATA.license)+'</span>');\n"
    "  "
    "if(DOC_DATA.authors&&DOC_DATA.authors.length)meta.push('<span><strong>"
    "Authors:</strong> '+DOC_DATA.authors.map(esc).join(\", \")+'</span>');\n"
    "  if(DOC_DATA.repository){var "
    "ru=safeHref(DOC_DATA.repository);meta.push('<span><strong>Repo:</strong> "
    "'+(ru?'<a href=\"'+esc(ru)+'\" target=\"_blank\" "
    "rel=\"noopener\">'+esc(DOC_DATA.repository)+'</"
    "a>':esc(DOC_DATA.repository))+'</span>');}\n"
    "  if(DOC_DATA.homepage){var "
    "hu=safeHref(DOC_DATA.homepage);meta.push('<span><strong>Homepage:</"
    "strong> '+(hu?'<a href=\"'+esc(hu)+'\" target=\"_blank\" "
    "rel=\"noopener\">'+esc(DOC_DATA.homepage)+'</"
    "a>':esc(DOC_DATA.homepage))+'</span>');}\n"
    "  if(DOC_DATA.min_tinoc_version)meta.push('<span><strong>Tinoc:</strong> "
    "&ge; '+esc(DOC_DATA.min_tinoc_version)+'</span>');\n"
    "  "
    "if(DOC_DATA.features&&DOC_DATA.features.length)meta.push('<span><strong>"
    "Features:</strong> '+DOC_DATA.features.map(function(f){return "
    "esc(f.name);}).join(\", \")+'</span>');\n"
    "  "
    "if(DOC_DATA.deps&&DOC_DATA.deps.length)meta.push('<span><strong>Deps:</"
    "strong> '+DOC_DATA.deps.map(function(d){return esc(d.name);}).join(\", "
    "\")+'</span>');\n"
    "  if(meta.length)out.push('<div "
    "class=\"pkg-meta\">'+meta.join(\"\")+'</div>');\n"
    "  var rootMod=MOD_MAP[rootId];\n"
    "  if(rootMod&&rootMod.doc)out.push('<div "
    "class=\"docblock\">'+renderDoc(rootMod.doc,rootId)+'</div>');\n"
    "  else if(DOC_DATA.readme)out.push('<div "
    "class=\"docblock\">'+renderDoc(DOC_DATA.readme,rootId)+'</div>');\n"
    "  else if(!DOC_DATA.description)out.push('<div "
    "class=\"docblock\"><p>Offline API reference for "
    "<code>'+esc(DOC_DATA.title)+'</code>.</p></div>');\n"
    "  if(GROUPS.length===1){\n"
    "    out.push('<h2 class=\"section-header\">Modules</h2><table "
    "class=\"item-table\"><tbody>');\n"
    "    GROUPS[0].modules.forEach(function(m){\n"
    "      var st=modStats(m);\n"
    "      out.push('<tr><td class=\"item-name\"><a class=\"k-mod\" "
    "href=\"#/mod/'+encodeURIComponent(m.id)+'\">'+esc(m.id)+'</a></td><td "
    "class=\"item-desc\">'+(m.short_doc?fmtDoc(m.short_doc,m.id):'')+(st?'<div "
    "class=\"mod-stats\">'+esc(st)+'</div>':'')+'</td></tr>');\n"
    "    });\n"
    "    out.push('</tbody></table>');\n"
    "  }else{\n",
    "    out.push('<div class=\"cppref-grid\">');\n"
    "    GROUPS.forEach(function(g){\n"
    "      out.push('<section class=\"cppref-col-group\" "
    "data-group-section=\"'+esc(g.name)+'\"><h2 "
    "class=\"cppref-group-title\">'+esc(g.name)+'</h2><ul "
    "class=\"cppref-mod-list\">');\n"
    "      g.modules.forEach(function(m){\n"
    "        var shortId=stripPkgPrefix(m.id);\n"
    "        out.push('<li><a class=\"k-mod\" "
    "href=\"#/mod/'+encodeURIComponent(m.id)+'\">'+esc(shortId)+'</"
    "a>'+(m.short_doc?'<span class=\"cppref-mod-note\">&mdash; "
    "'+fmtDoc(m.short_doc,m.id)+'</span>':'')+'</li>');\n"
    "      });\n"
    "      out.push('</ul></section>');\n"
    "    });\n"
    "    out.push('</div>');\n"
    "  }\n"
    "  return out.join(\"\");\n"
    "}\n"
    "function renderAll(){\n"
    "  var out=[],buckets={struct:[],enum:[],type:[],const:[],proc:[]};\n"
    "  DOC_DATA.modules.forEach(function(m){\n"
    "    (m.symbols||[]).forEach(function(s){\n"
    "      var k=s.kind===\"union\"?\"struct\":s.kind;\n"
    "      if(buckets[k])buckets[k].push({mod:m.id,sym:s});\n"
    "    });\n"
    "  });\n"
    "  var "
    "defs=[[\"all-structs\",\"Structs\",\"struct\",\"k-struct\"],[\"all-"
    "enums\",\"Enums\",\"enum\",\"k-enum\"],[\"all-types\",\"Type "
    "Aliases\",\"type\",\"k-struct\"],[\"all-consts\",\"Constants\",\"const\","
    "\"k-const\"],[\"all-procs\",\"Procedures\",\"proc\",\"k-proc\"]];\n"
    "  out.push('<div class=\"main-heading\"><h1><span "
    "class=\"heading-kind\">All Items</span><span class=\"heading-path "
    "k-mod\">'+esc(DOC_DATA.title)+'</span></h1><div "
    "class=\"heading-actions\"><a href=\"#/home\">&larr; "
    "overview</a></div></div>');\n"
    "  out.push('<div class=\"all-jumps\"><a href=\"#/all#all-mods\">Modules "
    "('+DOC_DATA.modules.length+')</a>');\n"
    "  defs.forEach(function(d){if(buckets[d[2]].length)out.push('<a "
    "href=\"#/all#'+d[0]+'\">'+d[1]+' ('+buckets[d[2]].length+')</a>');});\n"
    "  out.push('</div>');\n"
    "  out.push('<h2 id=\"all-mods\" "
    "class=\"section-header\">Modules</h2><table "
    "class=\"item-table\"><tbody>');\n"
    "  DOC_DATA.modules.forEach(function(m){out.push('<tr><td "
    "class=\"item-name\"><a class=\"k-mod\" "
    "href=\"#/mod/'+encodeURIComponent(m.id)+'\">'+esc(m.id)+'</a></td><td "
    "class=\"item-desc\">'+fmtDoc(m.short_doc,m.id)+'</td></tr>');});\n"
    "  out.push('</tbody></table>');\n"
    "  defs.forEach(function(d){\n"
    "    var arr=buckets[d[2]];if(!arr.length)return;\n"
    "    out.push('<h2 id=\"'+d[0]+'\" "
    "class=\"section-header\">'+d[1]+'</h2><table "
    "class=\"item-table\"><tbody>');\n"
    "    arr.forEach(function(it){\n"
    "      out.push('<tr><td class=\"item-name\"><a class=\"'+d[3]+'\" "
    "href=\"#/sym/'+encodeURIComponent(it.mod)+'/"
    "'+encodeURIComponent(it.sym.name)+'\">'+esc(it.mod+'.'+it.sym.full_name)+'"
    "</a></td><td "
    "class=\"item-desc\">'+fmtDoc(it.sym.short_doc,it.mod)+'</td></tr>');\n"
    "    });\n"
    "    out.push('</tbody></table>');\n"
    "  });\n"
    "  return out.join(\"\");\n"
    "}\n"
    "function symBadges(s){\n"
    "  var b=[];\n"
    "  if(s.is_error)b.push('<span class=\"badge badge-err\">error</span>');\n"
    "  if(s.is_opaque)b.push('<span class=\"badge "
    "badge-opaque\">opaque</span>');\n"
    "  if(s.is_extern)b.push('<span class=\"badge "
    "badge-extern\">extern</span>');\n"
    "  if(s.visibility===\"pkg\")b.push('<span class=\"badge "
    "badge-pkg\">pkg</span>');\n"
    "  return b.join(\"\");\n"
    "}\n"
    "function fmtSrcLines(srcText,modId){\n"
    "  return srcText.split(\"\\n\").map(function(ln){var "
    "ix=ln.indexOf(\":\");return '<span "
    "class=\"src-line-num\">'+esc(ln.slice(0,ix))+'</"
    "span>'+hl(ln.slice(ix+1),modId);}).join(\"\\n\");\n"
    "}\n"
    "function renderMod(modId){\n"
    "  var m=MOD_MAP[modId],out=[];\n"
    "  out.push('<div class=\"main-heading\"><h1><span "
    "class=\"heading-kind\">Module</span><span class=\"heading-path "
    "k-mod\">'+esc(m.id)+'</span></h1><div class=\"heading-actions\"><button "
    "type=\"button\" class=\"action-link\" data-copy=\"'+esc(m.id)+'\">Copy "
    "path</button><span>'+esc(m.file)+'</span></div></div>');\n"
    "  out.push(codeBox(\"import \"+m.id+\";\",m.id));\n"
    "  if(m.doc)out.push('<div "
    "class=\"docblock\">'+renderDoc(m.doc,m.id)+'</div>');\n",
    "  var syms=m.symbols||[];\n"
    "  var structs=syms.filter(function(s){return "
    "s.kind===\"struct\"||s.kind===\"union\";});\n"
    "  var enums=syms.filter(function(s){return s.kind===\"enum\";});\n"
    "  var aliases=syms.filter(function(s){return s.kind===\"type\";});\n"
    "  var consts=syms.filter(function(s){return s.kind===\"const\";});\n"
    "  var procs=syms.filter(function(s){return s.kind===\"proc\";});\n"
    "  var mBase=\"#/mod/\"+encodeURIComponent(m.id);\n"
    "  if(m.reexports&&m.reexports.length){\n"
    "    out.push('<h2 id=\"reexports\" class=\"section-header\">Re-exports<a "
    "class=\"anchor\" href=\"'+mBase+'#reexports\">&sect;</a></h2><table "
    "class=\"item-table\"><tbody>');\n"
    "    m.reexports.forEach(function(r){\n"
    "      var "
    "tgt=r.target&&(MOD_MAP[r.target]?r.target:(MOD_MAP[m.id+\".\"+r.target]?m."
    "id+\".\"+r.target:null));\n"
    "      var tlink=tgt?'<a class=\"k-mod reexport-target\" "
    "href=\"#/mod/'+encodeURIComponent(tgt)+'\">&rarr; '+esc(tgt)+'</a>':'';\n"
    "      out.push('<tr><td class=\"item-desc\"><div "
    "class=\"reexport-row\"><span "
    "style=\"font-family:var(--mono);font-size:12.5px\">'+hl(r.decl,m.id)+'</"
    "span>'+tlink+'</div></td></tr>');\n"
    "    });\n"
    "    out.push('</tbody></table>');\n"
    "  }\n"
    "  if(structs.length){out.push('<h2 id=\"structs\" "
    "class=\"section-header\">Structs<a class=\"anchor\" "
    "href=\"'+mBase+'#structs\">&sect;</a></h2><table "
    "class=\"item-table\"><tbody>');structs.forEach(function(s){out.push('<tr><"
    "td class=\"item-name\"><a class=\"k-struct\" "
    "href=\"#/sym/'+encodeURIComponent(m.id)+'/"
    "'+encodeURIComponent(s.name)+'\">'+esc(s.full_name)+'</"
    "a>'+symBadges(s)+'</td><td "
    "class=\"item-desc\">'+fmtDoc(s.short_doc,m.id)+'</td></"
    "tr>');});out.push('</tbody></table>');}\n"
    "  if(enums.length){out.push('<h2 id=\"enums\" "
    "class=\"section-header\">Enums<a class=\"anchor\" "
    "href=\"'+mBase+'#enums\">&sect;</a></h2><table "
    "class=\"item-table\"><tbody>');enums.forEach(function(e){out.push('<tr><"
    "td class=\"item-name\"><a class=\"k-enum\" "
    "href=\"#/sym/'+encodeURIComponent(m.id)+'/"
    "'+encodeURIComponent(e.name)+'\">'+esc(e.full_name)+'</"
    "a>'+symBadges(e)+'</td><td "
    "class=\"item-desc\">'+fmtDoc(e.short_doc,m.id)+'</td></"
    "tr>');});out.push('</tbody></table>');}\n"
    "  if(aliases.length){out.push('<h2 id=\"aliases\" "
    "class=\"section-header\">Type Aliases<a class=\"anchor\" "
    "href=\"'+mBase+'#aliases\">&sect;</a></h2><table "
    "class=\"item-table\"><tbody>');aliases.forEach(function(a){out.push('<tr "
    "id=\"s-'+esc(a.name)+'\"><td class=\"item-name\"><a class=\"k-struct\" "
    "href=\"#/sym/'+encodeURIComponent(m.id)+'/"
    "'+encodeURIComponent(a.name)+'\">'+esc(a.full_name)+'</"
    "a>'+symBadges(a)+'</td><td "
    "class=\"item-desc\">'+fmtDoc(a.short_doc,m.id)+'<div "
    "style=\"font-family:var(--mono);font-size:12px;margin-top:2px\">'+hl(a."
    "signature,m.id)+'</div></td></tr>');});out.push('</tbody></table>');}\n"
    "  if(consts.length){out.push('<h2 id=\"constants\" "
    "class=\"section-header\">Constants<a class=\"anchor\" "
    "href=\"'+mBase+'#constants\">&sect;</a></h2><table "
    "class=\"item-table\"><tbody>');consts.forEach(function(c){out.push('<tr "
    "id=\"s-'+esc(c.name)+'\"><td class=\"item-name\"><a class=\"k-const\" "
    "href=\"#/sym/'+encodeURIComponent(m.id)+'/"
    "'+encodeURIComponent(c.name)+'\">'+esc(c.name)+'</a>'+symBadges(c)+'</"
    "td><td class=\"item-type\">'+hl((c.type||\"\")+(c.value?\" = "
    "\"+c.value:\"\"),m.id)+'</td><td "
    "class=\"item-desc\">'+fmtDoc(c.short_doc,m.id)+'</td></"
    "tr>');});out.push('</tbody></table>');}\n",
    "  if(procs.length){out.push('<h2 id=\"procedures\" "
    "class=\"section-header\">Procedures<a class=\"anchor\" "
    "href=\"'+mBase+'#procedures\">&sect;</a></h2><table "
    "class=\"item-table\"><tbody>');procs.forEach(function(p){out.push('<tr "
    "id=\"s-'+esc(p.name)+'\"><td class=\"item-name\"><a class=\"k-proc\" "
    "href=\"#/sym/'+encodeURIComponent(m.id)+'/"
    "'+encodeURIComponent(p.name)+'\">'+esc(p.name)+'</a>'+symBadges(p)+'</"
    "td><td class=\"item-desc\">'+fmtDoc(p.short_doc,m.id)+'<div "
    "style=\"font-family:var(--mono);font-size:12px;margin-top:2px\">'+hl(p."
    "signature,m.id)+'</div></td></tr>');});out.push('</tbody></table>');}\n"
    "  return out.join(\"\");\n"
    "}\n"
    "function renderProcCards(list,m,sym,sBase,out){\n"
    "  list.forEach(function(mt){\n"
    "    var cc=state.allCollapsed?\" "
    "collapsed\":\"\",mid=\"m-\"+esc(mt.name),srcId=\"src-\"+mid;\n"
    "    var srcBtn=mt.source?'<button type=\"button\" class=\"action-link\" "
    "data-toggle-src=\"'+srcId+'\">[src]</button>':'';\n"
    "    var srcPre=mt.source?'<pre id=\"'+srcId+'\" "
    "class=\"src-drawer\">'+fmtSrcLines(mt.source,m.id)+'</pre>':'';\n"
    "    var pkgB=mt.visibility===\"pkg\"?'<span class=\"badge "
    "badge-pkg\">pkg</span>':'';\n"
    "    out.push('<div id=\"'+mid+'\" class=\"proc-item'+cc+'\"><div "
    "class=\"proc-sig-bar\"><div class=\"proc-sig-left\"><button "
    "type=\"button\" class=\"collapse-btn\" "
    "data-toggle-proc=\"'+mid+'\">'+(state.allCollapsed?\"[+]\":\"[-]\")+'</"
    "button><span class=\"proc-sig-code\">'+hl(mt.signature,m.id)+pkgB+'<a "
    "class=\"anchor\" href=\"'+sBase+'#'+mid+'\">&sect;</a></span></div><div "
    "class=\"proc-meta\">'+srcBtn+'<span class=\"defined-in\" "
    "style=\"margin:0\">'+esc(m.file)+':'+mt.line+'</span></div></"
    "div>'+srcPre+'<div "
    "class=\"proc-body\">'+(mt.doc?renderDoc(mt.doc,m.id,sym.name):'')+'</"
    "div></div>');\n"
    "  });\n"
    "}\n"
    "function renderSym(){\n"
    "  var m=MOD_MAP[state.modId];\n"
    "  var sym=(m.symbols||[]).find(function(s){return "
    "s.name===state.symName;});\n"
    "  if(!sym)return renderMod(state.modId);\n"
    "  var kmap={struct:\"Struct\",union:\"Union\",enum:\"Enum\",type:\"Type "
    "Alias\",const:\"Constant\",proc:\"Procedure\"};\n"
    "  var kindLabel=kmap[sym.kind]||\"Item\",cls=symCls(sym.kind),out=[];\n"
    "  var "
    "sBase=\"#/sym/\"+encodeURIComponent(m.id)+\"/"
    "\"+encodeURIComponent(sym.name);\n"
    "  var fullPath=m.id+\".\"+sym.name;\n"
    "  out.push('<div class=\"main-heading\"><h1><span "
    "class=\"heading-kind\">'+kindLabel+'</span><span "
    "class=\"heading-path\"><a class=\"k-mod\" "
    "href=\"#/mod/'+encodeURIComponent(m.id)+'\">'+esc(m.id)+'</a>.<span "
    "class=\"'+cls+'\">'+esc(sym.full_name)+'</span>'+symBadges(sym)+'</span></"
    "h1><div class=\"heading-actions\"><button type=\"button\" "
    "class=\"action-link\" data-copy=\"'+esc(fullPath)+'\">Copy "
    "path</button>'+(sym.source?'<button type=\"button\" class=\"action-link\" "
    "data-toggle-src=\"item-src\">[src]</"
    "button>':'')+(sym.procs&&sym.procs.length?'<button type=\"button\" "
    "class=\"action-link\" "
    "id=\"collapseAllBtn\">'+(state.allCollapsed?\"[+]\":\"[-]\")+'</"
    "button>':'')+'</div></div>');\n"
    "  out.push('<div class=\"defined-in\">Defined in "
    "<code>'+esc(m.file)+':'+sym.line+'</code></div>');\n"
    "  out.push(codeBox(sym.decl||sym.signature||\"\",m.id));\n"
    "  if(sym.source)out.push('<pre id=\"item-src\" "
    "class=\"src-drawer\">'+fmtSrcLines(sym.source,m.id)+'</pre>');\n"
    "  if(sym.doc)out.push('<div "
    "class=\"docblock\">'+renderDoc(sym.doc,m.id,sym.name)+'</div>');\n",
    "  if(sym.fields&&sym.fields.length){out.push('<h2 id=\"fields\" "
    "class=\"section-header\">Fields<a class=\"anchor\" "
    "href=\"'+sBase+'#fields\">&sect;</a></h2><table "
    "class=\"item-table\"><tbody>');sym.fields.forEach(function(f){var "
    "fid=\"f-\"+esc(f.name);out.push('<tr id=\"'+fid+'\"><td "
    "class=\"item-name\">'+esc(f.name)+'<a class=\"anchor\" "
    "href=\"'+sBase+'#'+fid+'\">&sect;</a></td><td "
    "class=\"item-type\">'+hl(f.type,m.id)+'</td><td "
    "class=\"item-desc\">'+fmtDoc(f.doc,m.id,sym.name)+'</td></"
    "tr>');});out.push('</tbody></table>');}\n"
    "  if(sym.variants&&sym.variants.length){out.push('<h2 id=\"variants\" "
    "class=\"section-header\">Variants<a class=\"anchor\" "
    "href=\"'+sBase+'#variants\">&sect;</a></h2><table "
    "class=\"item-table\"><tbody>');sym.variants.forEach(function(v){var "
    "vid=\"v-\"+esc(v.name);out.push('<tr id=\"'+vid+'\"><td class=\"item-name "
    "k-enum\">'+esc(sym.name+\".\"+v.name)+(v.value?' = '+esc(v.value):'')+'<a "
    "class=\"anchor\" href=\"'+sBase+'#'+vid+'\">&sect;</a></td><td "
    "class=\"item-desc\">'+fmtDoc(v.doc,m.id,sym.name)+'</td></"
    "tr>');});out.push('</tbody></table>');}\n"
    "  if(sym.procs&&sym.procs.length){\n"
    "    var assoc=sym.procs.filter(function(mt){return !!mt.is_static;});\n"
    "    var recv=sym.procs.filter(function(mt){return !mt.is_static;});\n"
    "    if(assoc.length){\n"
    "      out.push('<h2 id=\"associated\" class=\"section-header\">Associated "
    "Procs<a class=\"anchor\" "
    "href=\"'+sBase+'#associated\">&sect;</a></h2><div "
    "class=\"impl-header\"><span>'+esc(sym.full_name)+'</span><span "
    "class=\"impl-group-note\">'+assoc.length+' "
    "'+(assoc.length===1?\"proc\":\"procs\")+'</span></div>');\n"
    "      renderProcCards(assoc,m,sym,sBase,out);\n"
    "    }\n"
    "    if(recv.length){\n"
    "      out.push('<h2 id=\"receiver-procs\" "
    "class=\"section-header\">Receiver Procs<a class=\"anchor\" "
    "href=\"'+sBase+'#receiver-procs\">&sect;</a></h2><div "
    "class=\"impl-header\"><span>'+esc(sym.full_name)+'</span><span "
    "class=\"impl-group-note\">'+recv.length+' "
    "'+(recv.length===1?\"proc\":\"procs\")+'</span></div>');\n"
    "      renderProcCards(recv,m,sym,sBase,out);\n"
    "    }\n"
    "  }\n"
    "  return out.join(\"\");\n"
    "}\n"
    "function render(){\n"
    "  renderSidebar();\n"
    "  var el=document.getElementById(\"content\"),html=\"\";\n"
    "  "
    "if(state.view===\"home\"){html=renderHome();document.title=DOC_DATA.title+"
    "\" — tinoc doc\";}\n"
    "  else if(state.view===\"all\"){html=renderAll();document.title=\"All "
    "items — \"+DOC_DATA.title;}\n"
    "  else "
    "if(state.view===\"mod\"){html=renderMod(state.modId);document.title=state."
    "modId+\" — tinoc doc\";}\n"
    "  else{html=renderSym();document.title=state.symName+\" in "
    "\"+state.modId+\" — tinoc doc\";}\n"
    "  el.innerHTML=html+'<footer class=\"footer\"><span>tinoc doc · "
    "'+esc(DOC_DATA.compiler_version||DOC_DATA.version)+'</span><span><a "
    "href=\"#/home\">'+esc(DOC_DATA.title)+(DOC_DATA.version?' "
    "'+esc(DOC_DATA.version):'')+'</a></span></footer>';\n"
    "  if(state.pendingAnchor){var "
    "t=document.getElementById(state.pendingAnchor);if(t)t.scrollIntoView({"
    "behavior:\"smooth\",block:\"start\"});state.pendingAnchor=null;}\n"
    "  else window.scrollTo(0,0);\n"
    "}\n"
    "var "
    "si=document.getElementById(\"searchInput\"),sr=document.getElementById("
    "\"searchResults\");\n"
    "function runSearch(){\n"
    "  var raw=si.value.trim();\n"
    "  if(!raw){sr.classList.remove(\"open\");state.srMatches=[];return;}\n"
    "  var kindFilter=null,retFilter=null,q=raw;\n"
    "  var "
    "km=q.match(/"
    "^(mod|struct|union|enum|type|const|proc|fn|assoc|receiver|field|variant):("
    ".*)$/i);\n"
    "  if(km){kindFilter=km[1].toLowerCase();q=km[2].trim();}\n"
    "  var rm=q.match(/^(.*?)->\\s*(.+)$/);\n"
    "  if(rm){q=rm[1].trim();retFilter=rm[2].trim().toLowerCase();}\n"
    "  var ql=q.toLowerCase(),qdot=ql.replace(/\\s+/g,\".\");\n"
    "  var scored=[];\n"
    "  SEARCH_INDEX.forEach(function(it){\n"
    "    if(kindFilter){\n",
    "      "
    "if(kindFilter===\"fn\"){if(it.kind!==\"proc\"&&it.kind!==\"assoc\"&&it."
    "kind!==\"receiver\")return;}\n"
    "      else "
    "if(kindFilter===\"struct\"){if(it.kind!==\"struct\"&&it.kind!==\"union\")"
    "return;}\n"
    "      else if(it.kind!==kindFilter)return;\n"
    "    }\n"
    "    var sigL=(it.sig||\"\").toLowerCase();\n"
    "    if(retFilter){\n"
    "      var col=sigL.lastIndexOf(\":\");\n"
    "      var retPart=col>=0?sigL.slice(col+1):sigL;\n"
    "      if(retPart.indexOf(retFilter)<0)return;\n"
    "    }\n"
    "    if(!ql){scored.push({sc:50,it:it});return;}\n"
    "    var "
    "sn=it.shortName.toLowerCase(),fn=it.name.toLowerCase(),dl=(it.desc||\"\")."
    "toLowerCase();\n"
    "    var sc=0;\n"
    "    if(sn===ql)sc=100;\n"
    "    else if(fn===ql||fn===qdot)sc=95;\n"
    "    else if(sn.indexOf(ql)===0)sc=80;\n"
    "    else if(sn.indexOf(ql)>=0)sc=60;\n"
    "    else if(fn.indexOf(qdot)>=0||fn.indexOf(ql)>=0)sc=45;\n"
    "    else if(sigL.indexOf(ql)>=0)sc=30;\n"
    "    else if(dl.indexOf(ql)>=0)sc=15;\n"
    "    if(sc>0)scored.push({sc:sc,it:it});\n"
    "  });\n"
    "  scored.sort(function(a,b){return "
    "b.sc-a.sc||a.it.name.length-b.it.name.length||a.it.name.localeCompare(b."
    "it.name);});\n"
    "  var ms=scored.slice(0,24).map(function(x){return x.it;});\n"
    "  state.srMatches=ms;state.srIdx=0;\n"
    "  if(!ms.length)sr.innerHTML='<div class=\"sr-empty\">No results for "
    "\"'+esc(raw)+'\"</div>';\n"
    "  else sr.innerHTML=ms.map(function(m,i){return '<div "
    "class=\"sr-row'+(i===0?\" active\":\"\")+'\" data-sr=\"'+i+'\" "
    "role=\"option\"><span class=\"sr-kind\">'+esc(m.kind)+'</span><span "
    "class=\"sr-name '+m.cls+'\">'+esc(m.name)+'</span><span "
    "class=\"sr-desc\">'+esc(m.desc)+'</span></div>';}).join(\"\");\n"
    "  sr.classList.add(\"open\");\n"
    "}\n"
    "function openSr(i){var "
    "m=state.srMatches[i];if(!m)return;sr.classList.remove(\"open\");si.value="
    "\"\";si.blur();navigate(m.route);}\n"
    "si.addEventListener(\"input\",runSearch);\n"
    "si.addEventListener(\"keydown\",function(e){\n"
    "  if(!sr.classList.contains(\"open\"))return;\n"
    "  "
    "if(e.key===\"ArrowDown\"){e.preventDefault();if(state.srMatches.length){"
    "state.srIdx=(state.srIdx+1)%state.srMatches.length;sr.querySelectorAll(\"."
    "sr-row\").forEach(function(el,i){el.classList.toggle(\"active\",i===state."
    "srIdx);});}}\n"
    "  else "
    "if(e.key===\"ArrowUp\"){e.preventDefault();if(state.srMatches.length){"
    "state.srIdx=(state.srIdx-1+state.srMatches.length)%state.srMatches.length;"
    "sr.querySelectorAll(\".sr-row\").forEach(function(el,i){el.classList."
    "toggle(\"active\",i===state.srIdx);});}}\n"
    "  else if(e.key===\"Enter\"){e.preventDefault();openSr(state.srIdx);}\n"
    "  else if(e.key===\"Escape\"){sr.classList.remove(\"open\");si.blur();}\n"
    "});\n"
    "sr.addEventListener(\"click\",function(e){var "
    "r=e.target.closest(\".sr-row\");if(r)openSr(Number(r.getAttribute(\"data-"
    "sr\")));});\n"
    "document.addEventListener(\"click\",function(e){if(!e.target.closest(\"."
    "search-box\"))sr.classList.remove(\"open\");});\n"
    "var helpEl=document.getElementById(\"helpModal\");\n"
    "function "
    "toggleHelp(show){helpEl.classList.toggle(\"open\",show===undefined?!"
    "helpEl.classList.contains(\"open\"):!!show);}\n"
    "document.getElementById(\"helpBtn\").addEventListener(\"click\",function()"
    "{toggleHelp();});\n"
    "document.getElementById(\"closeHelpBtn\").addEventListener(\"click\","
    "function(){toggleHelp(false);});\n"
    "helpEl.addEventListener(\"click\",function(e){if(e.target===helpEl)"
    "toggleHelp(false);});\n"
    "document.addEventListener(\"keydown\",function(e){\n"
    "  var tag=document.activeElement?document.activeElement.tagName:\"\";\n"
    "  "
    "if(e.key===\"Escape\"){if(helpEl.classList.contains(\"open\"))toggleHelp("
    "false);if(sbEl.classList.contains(\"open\"))closeDrawer();sr.classList."
    "remove(\"open\");return;}\n"
    "  "
    "if(tag===\"INPUT\"||tag===\"TEXTAREA\"||e.ctrlKey||e.metaKey||e.altKey)"
    "return;\n"
    "  "
    "if(e.key===\"/"
    "\"||e.key===\"s\"||e.key===\"S\"){e.preventDefault();si.focus();}\n"
    "  else if(e.key===\"?\"){e.preventDefault();toggleHelp();}\n",
    "  else "
    "if((e.key===\"+\"||e.key===\"=\")&&state.view===\"sym\"){state."
    "allCollapsed=false;render();}\n"
    "  else "
    "if(e.key===\"-\"&&state.view===\"sym\"){state.allCollapsed=true;render();}"
    "\n"
    "});\n"
    "document.getElementById(\"content\").addEventListener(\"click\",function("
    "e){\n"
    "  var "
    "cb=e.target.closest(\"[data-copy]\");if(cb){copyText(cb.getAttribute("
    "\"data-copy\"),cb);return;}\n"
    "  var sb=e.target.closest(\"[data-toggle-src]\");if(sb){var "
    "bx=document.getElementById(sb.getAttribute(\"data-toggle-src\"));if(bx)bx."
    "classList.toggle(\"open\");return;}\n"
    "  var mb=e.target.closest(\"[data-toggle-proc]\");if(mb){var "
    "rw=document.getElementById(mb.getAttribute(\"data-toggle-proc\"));if(rw){"
    "var "
    "c=rw.classList.toggle(\"collapsed\");mb.textContent=c?\"[+]\":\"[-]\";}"
    "return;}\n"
    "  "
    "if(e.target&&e.target.id===\"collapseAllBtn\"){state.allCollapsed=!state."
    "allCollapsed;render();}\n"
    "});\n"
    "var "
    "sbEl=document.getElementById(\"sidebar\"),bdEl=document.getElementById("
    "\"backdrop\");\n"
    "function "
    "closeDrawer(){sbEl.classList.remove(\"open\");bdEl.classList.remove("
    "\"open\");document.body.style.overflow=\"\";}\n"
    "sbEl.addEventListener(\"click\",function(e){if(e.target&&e.target.id==="
    "\"closeDrawerBtn\"){closeDrawer();return;}var "
    "gl=e.target.closest(\"[data-scroll-group]\");if(gl){e.preventDefault();"
    "var "
    "sec=document.querySelector('[data-group-section=\"'+gl.getAttribute("
    "\"data-scroll-group\")+'\"]');if(sec)sec.scrollIntoView({behavior:"
    "\"smooth\",block:\"start\"});closeDrawer();return;}if(e.target.closest("
    "\"a\"))closeDrawer();});\n"
    "document.getElementById(\"menuBtn\").addEventListener(\"click\",function()"
    "{var "
    "o=!sbEl.classList.contains(\"open\");sbEl.classList.toggle(\"open\",o);"
    "bdEl.classList.toggle(\"open\",o);document.body.style.overflow=o?"
    "\"hidden\":\"\";});\n"
    "bdEl.addEventListener(\"click\",closeDrawer);\n"
    "function syncPlaceholder(){si.placeholder=window.innerWidth<=780?\"Search "
    "docs...\":\"Search docs (S or /)...\";}\n"
    "syncPlaceholder();window.addEventListener(\"resize\",syncPlaceholder);\n"
    "function "
    "applyTheme(t){if(t===\"light\")document.documentElement.removeAttribute("
    "\"data-theme\");else "
    "document.documentElement.setAttribute(\"data-theme\",t);document."
    "querySelectorAll(\"[data-set-theme]\").forEach(function(b){b.classList."
    "toggle(\"active\",b.getAttribute(\"data-set-theme\")===t);});try{"
    "localStorage.setItem(\"tinoc_doc_theme\",t);}catch(_){}}\n"
    "document.querySelectorAll(\"[data-set-theme]\").forEach(function(b){b."
    "addEventListener(\"click\",function(){applyTheme(b.getAttribute(\"data-"
    "set-theme\"));});});\n"
    "try{var "
    "sv=localStorage.getItem(\"tinoc_doc_theme\");if(sv===\"dark\"||sv==="
    "\"ayu\"||sv===\"light\")applyTheme(sv);}catch(_){}\n"
    "window.addEventListener(\"hashchange\",function(){parseHash();render();});"
    "\n"
    "parseHash();render();\n"
    "})();\n"
    "</script>\n"
    "</body>\n"
    "</html>\n",
};

static void doc_mkdir_parents(const char *file_path)
{
    if (file_path == nullptr || file_path[0] == '\0')
    {
        return;
    }
    usize len = strlen(file_path);
    char *buf = (char *)malloc(len + 1);
    if (buf == nullptr)
    {
        return;
    }
    memcpy(buf, file_path, len + 1);
    for (usize i = 1; i < len; i++)
    {
        if (buf[i] == '/' || buf[i] == '\\')
        {
            char saved = buf[i];
            buf[i]     = '\0';
            if (buf[0] != '\0' && !(i == 2 && buf[1] == ':'))
            {
                (void)doc_mkdir_one(buf);
            }
            buf[i] = saved;
        }
    }
    free(buf);
}

static void doc_write_base64(FILE *out, const unsigned char *data, usize len)
{
    static const char B64[65] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    usize i = 0;
    while (i < len)
    {
        usize        chunk  = len - i;
        unsigned int a      = data[i++];
        unsigned int b      = chunk > 1 ? data[i++] : 0U;
        unsigned int c      = chunk > 2 ? data[i++] : 0U;
        unsigned int triple = (a << 16U) | (b << 8U) | c;
        (void)fputc(B64[(triple >> 18U) & 0x3FU], out);
        (void)fputc(B64[(triple >> 12U) & 0x3FU], out);
        (void)fputc(chunk > 1 ? B64[(triple >> 6U) & 0x3FU] : '=', out);
        (void)fputc(chunk > 2 ? B64[triple & 0x3FU] : '=', out);
    }
}

typedef struct
{
    const char *family;
    const char *weight;
    const char *candidates[4];
} DocFontSpec;

static void doc_emit_embedded_fonts(FILE *out)
{
    const char *fonts_env = getenv("TINOC_FONTS");
    char        dir_buf[1024];
    const char *fonts_dir = nullptr;

    if (fonts_env != nullptr && fonts_env[0] != '\0' &&
        doc_path_is_dir(fonts_env))
    {
        fonts_dir = fonts_env;
    }
    else
    {
        const char *home = getenv("HOME");
#ifdef _WIN32
        if (home == nullptr || home[0] == '\0')
        {
            home = getenv("USERPROFILE");
        }
#endif
        if (home != nullptr && home[0] != '\0')
        {
            int n = snprintf(dir_buf, sizeof(dir_buf), "%s/.tinoc/fonts", home);
            if (n > 0 && (usize)n < sizeof(dir_buf) && doc_path_is_dir(dir_buf))
            {
                fonts_dir = dir_buf;
            }
        }
    }

    if (fonts_dir == nullptr)
    {
        return;
    }

    static const DocFontSpec SPECS[] = {
        { "Inter",
          "400",
          { "Inter-Regular.woff2",
            "inter-regular.woff2",
            "inter.woff2",
            nullptr } },
        { "Inter",
          "600 700",
          { "Inter-SemiBold.woff2",
            "inter-semibold.woff2",
            "Inter-Bold.woff2",
            "inter-bold.woff2" } },
        { "Merriweather",
          "400",
          { "Merriweather-Regular.woff2",
            "merriweather-regular.woff2",
            "merriweather.woff2",
            nullptr } },
        { "Merriweather",
          "700",
          { "Merriweather-Bold.woff2",
            "merriweather-bold.woff2",
            nullptr,
            nullptr } },
        { "Cascadia Code",
          "400",
          { "CascadiaCode-Regular.woff2",
            "cascadia-code.woff2",
            "CascadiaCode.woff2",
            nullptr } },
        { "Source Code Pro",
          "400",
          { "SourceCodePro-Regular.woff2",
            "source-code-pro.woff2",
            "SourceCodePro.woff2",
            nullptr } },
        { "Source Code Pro",
          "600",
          { "SourceCodePro-SemiBold.woff2",
            "source-code-pro-semibold.woff2",
            nullptr,
            nullptr } },
    };

    usize spec_count = sizeof(SPECS) / sizeof(SPECS[0]);
    for (usize si = 0; si < spec_count; si++)
    {
        for (usize ci = 0; ci < 4 && SPECS[si].candidates[ci] != nullptr; ci++)
        {
            char fpath[1280];
            int  n = snprintf(
                fpath,
                sizeof(fpath),
                "%s/%s",
                fonts_dir,
                SPECS[si].candidates[ci]
            );
            if (n <= 0 || (usize)n >= sizeof(fpath) || !doc_path_is_file(fpath))
            {
                continue;
            }
            FILE *fp = fopen(fpath, "rb");
            if (fp == nullptr)
            {
                continue;
            }
            if (fseek(fp, 0, SEEK_END) != 0)
            {
                (void)fclose(fp);
                continue;
            }
            long sz = ftell(fp);
            if (sz <= 0 || sz > 2L * 1024L * 1024L ||
                fseek(fp, 0, SEEK_SET) != 0)
            {
                (void)fclose(fp);
                continue;
            }
            usize          ulen = (usize)sz;
            unsigned char *buf  = (unsigned char *)malloc(ulen);
            if (buf == nullptr)
            {
                (void)fclose(fp);
                continue;
            }
            usize nread = fread(buf, 1, ulen, fp);
            (void)fclose(fp);
            if (nread == ulen)
            {
                (void)fprintf(
                    out,
                    "@font-face{font-family:\"%s\";font-weight:%s;font-style:"
                    "normal;font-display:swap;src:url(\"data:font/"
                    "woff2;base64,",
                    SPECS[si].family,
                    SPECS[si].weight
                );
                doc_write_base64(out, buf, nread);
                (void)fputs("\") format(\"woff2\");}\n", out);
            }
            free(buf);
            break;
        }
    }
}

static void doc_render_html(
    FILE                 *out,
    const DocModule      *mods,
    usize                 count,
    const DocProjectMeta *meta,
    const char           *initial_route
)
{
    usize head_n = sizeof(DOC_HTML_HEAD_PARTS) / sizeof(DOC_HTML_HEAD_PARTS[0]);
    for (usize i = 0; i < head_n; i++)
    {
        (void)fputs(DOC_HTML_HEAD_PARTS[i], out);
        if (i == 0)
        {
            doc_emit_embedded_fonts(out);
        }
    }

    const char *ver = (meta->version != nullptr) ? meta->version : "";
    const char *cver =
        (meta->compiler_ver != nullptr) ? meta->compiler_ver : TINOC_VERSION;
    const char *kind  = (meta->kind != nullptr) ? meta->kind : "Library";
    const char *desc  = (meta->description != nullptr) ? meta->description : "";
    const char *lic   = (meta->license != nullptr) ? meta->license : "";
    const char *repo  = (meta->repository != nullptr) ? meta->repository : "";
    const char *homep = (meta->homepage != nullptr) ? meta->homepage : "";
    const char *mver =
        (meta->min_tinoc_ver != nullptr) ? meta->min_tinoc_ver : "";
    const char *rmid = (meta->root_mod_id != nullptr) ? meta->root_mod_id : "";
    const char *rdme = (meta->readme != nullptr) ? meta->readme : "";

    (void)fputs("{\"title\":", out);
    doc_write_json_str_safe(out, meta->title, strlen(meta->title), true);
    (void)fputs(",\"version\":", out);
    doc_write_json_str_safe(out, ver, strlen(ver), true);
    (void)fputs(",\"compiler_version\":", out);
    doc_write_json_str_safe(out, cver, strlen(cver), true);
    (void)fputs(",\"kind\":", out);
    doc_write_json_str_safe(out, kind, strlen(kind), true);
    if (desc[0] != '\0')
    {
        (void)fputs(",\"description\":", out);
        doc_write_json_str_safe(out, desc, strlen(desc), true);
    }
    if (lic[0] != '\0')
    {
        (void)fputs(",\"license\":", out);
        doc_write_json_str_safe(out, lic, strlen(lic), true);
    }
    if (repo[0] != '\0')
    {
        (void)fputs(",\"repository\":", out);
        doc_write_json_str_safe(out, repo, strlen(repo), true);
    }
    if (homep[0] != '\0')
    {
        (void)fputs(",\"homepage\":", out);
        doc_write_json_str_safe(out, homep, strlen(homep), true);
    }
    if (meta->authors.len > 0)
    {
        (void)fputs(",\"authors\":[", out);
        for (usize i = 0; i < meta->authors.len; i++)
        {
            if (i > 0)
            {
                (void)fputc(',', out);
            }
            doc_write_json_str_safe(
                out,
                meta->authors.items[i].ptr,
                meta->authors.items[i].len,
                true
            );
        }
        (void)fputc(']', out);
    }
    if (mver[0] != '\0')
    {
        (void)fputs(",\"min_tinoc_version\":", out);
        doc_write_json_str_safe(out, mver, strlen(mver), true);
    }
    if (rmid[0] != '\0')
    {
        (void)fputs(",\"root_mod_id\":", out);
        doc_write_json_str_safe(out, rmid, strlen(rmid), true);
    }
    if (rdme[0] != '\0')
    {
        (void)fputs(",\"readme\":", out);
        doc_write_json_str_safe(out, rdme, strlen(rdme), true);
    }
    if (meta->features != nullptr)
    {
        (void)fputs(",\"features\":[", out);
        bool first = true;
        for (const TnccFeature *f = meta->features; f != nullptr; f = f->next)
        {
            if (!first)
            {
                (void)fputc(',', out);
            }
            first = false;
            (void)fputs("{\"name\":", out);
            doc_write_json_str_safe(out, f->name.ptr, f->name.len, true);
            (void)fputc('}', out);
        }
        (void)fputc(']', out);
    }
    if (meta->deps != nullptr)
    {
        (void)fputs(",\"deps\":[", out);
        bool first = true;
        for (const TnccDep *d = meta->deps; d != nullptr; d = d->next)
        {
            if (!first)
            {
                (void)fputc(',', out);
            }
            first = false;
            (void)fputs("{\"name\":", out);
            doc_write_json_str_safe(out, d->name.ptr, d->name.len, true);
            (void)fputc('}', out);
        }
        (void)fputc(']', out);
    }
    (void)fputs(",\"initial_route\":", out);
    doc_write_json_str_safe(out, initial_route, strlen(initial_route), true);
    (void)fputs(",\"modules\":[", out);
    for (usize i = 0; i < count; i++)
    {
        if (i > 0)
        {
            (void)fputc(',', out);
        }
        doc_write_json_module(out, &mods[i], true, true);
    }
    (void)fputs("]}", out);

    usize js_n = sizeof(DOC_HTML_JS_PARTS) / sizeof(DOC_HTML_JS_PARTS[0]);
    for (usize i = 0; i < js_n; i++)
    {
        (void)fputs(DOC_HTML_JS_PARTS[i], out);
    }
}

// === Help & Error Reporting ===

void doc_print_help(bool plain)
{
    bool     use_color = !plain && term_has_color(DOC_STDERR_FD);
    DocTheme t         = doc_theme(use_color);

    (void)fprintf(
        stderr,
        "%s%stinoc[DOC]%s%s: offline API documentation from '//!/' and '///' "
        "comments%s\n"
        "  %susage:%s tinoc doc [std | std.<mod> | <file.tnc> | . | search "
        "<query>] [flags]\n",
        t.bold,
        t.cyan,
        t.reset,
        t.bold,
        t.reset,
        t.dim,
        t.reset
    );

    (void)fprintf(stderr, "\n%sTargets%s\n", t.bold, t.reset);
    (void)fprintf(
        stderr,
        "  %s├─%s %s%-20s%s list all standard library modules\n",
        t.dim,
        t.reset,
        t.bold,
        "std",
        t.reset
    );
    (void)fprintf(
        stderr,
        "  %s├─%s %s%-20s%s show a stdlib module (e.g. std.mem, "
        "std.collections.vec)\n",
        t.dim,
        t.reset,
        t.bold,
        "std.<mod>",
        t.reset
    );
    (void)fprintf(
        stderr,
        "  %s├─%s %s%-20s%s document a single Tinoc source file\n",
        t.dim,
        t.reset,
        t.bold,
        "<file.tnc>",
        t.reset
    );
    (void)fprintf(
        stderr,
        "  %s├─%s %s%-20s%s document all modules in the current project\n",
        t.dim,
        t.reset,
        t.bold,
        ".",
        t.reset
    );
    (void)fprintf(
        stderr,
        "  %s╰─%s %s%-20s%s search modules, symbols, procs, and docs\n",
        t.dim,
        t.reset,
        t.bold,
        "search <query>",
        t.reset
    );

    (void)fprintf(stderr, "\n%sFlags%s\n", t.bold, t.reset);
    (void)fprintf(
        stderr,
        "  %s├─%s %s%-20s%s drill into a single struct, enum, or proc\n",
        t.dim,
        t.reset,
        t.yellow,
        "--symbol <name>",
        t.reset
    );
    (void)fprintf(
        stderr,
        "  %s├─%s %s%-20s%s include non-pub declarations\n",
        t.dim,
        t.reset,
        t.yellow,
        "--private",
        t.reset
    );
    (void)fprintf(
        stderr,
        "  %s├─%s %s%-20s%s emit structured JSON (schema_version: 1)\n",
        t.dim,
        t.reset,
        t.yellow,
        "--json",
        t.reset
    );
    (void)fprintf(
        stderr,
        "  %s├─%s %s%-20s%s emit clean Markdown\n",
        t.dim,
        t.reset,
        t.yellow,
        "--md",
        t.reset
    );
    (void)fprintf(
        stderr,
        "  %s├─%s %s%-20s%s emit single-file offline HTML (default: "
        "tinoc-out/doc.html)\n",
        t.dim,
        t.reset,
        t.yellow,
        "--html",
        t.reset
    );
    (void)fprintf(
        stderr,
        "  %s├─%s %s%-20s%s write output to <path> (or '-' for stdout)\n",
        t.dim,
        t.reset,
        t.yellow,
        "-o, --out <path>",
        t.reset
    );
    (void)fprintf(
        stderr,
        "  %s├─%s %s%-20s%s fail if any public module, symbol, or proc lacks "
        "docs\n",
        t.dim,
        t.reset,
        t.yellow,
        "--check",
        t.reset
    );
    (void)fprintf(
        stderr,
        "  %s├─%s %s%-20s%s open generated HTML in the default browser\n",
        t.dim,
        t.reset,
        t.yellow,
        "--open",
        t.reset
    );
    (void)fprintf(
        stderr,
        "  %s├─%s %s%-20s%s skip matching files, dirs, or modules "
        "(repeatable)\n",
        t.dim,
        t.reset,
        t.yellow,
        "--exclude <pat>",
        t.reset
    );
    (void)fprintf(
        stderr,
        "  %s├─%s %s%-20s%s skip README.md fallback on the home page\n",
        t.dim,
        t.reset,
        t.yellow,
        "--no-readme",
        t.reset
    );
    (void)fprintf(
        stderr,
        "  %s├─%s %s%-20s%s disable ANSI colors\n",
        t.dim,
        t.reset,
        t.yellow,
        "--plain",
        t.reset
    );
    (void)fprintf(
        stderr,
        "  %s╰─%s %s%-20s%s override standard library path ($TINOC_STD)\n",
        t.dim,
        t.reset,
        t.yellow,
        "-std=<path>",
        t.reset
    );
}

static int doc_fail(const DocOptions *opts, const char *msg)
{
    if (opts->json)
    {
        (void)fputs(
            "{\"schema_version\":1,\"command\":\"doc\",\"ok\":false,\"error\":",
            stdout
        );
        diag_write_json_str(stdout, msg);
        (void)fputs("}\n", stdout);
        return 1;
    }
    bool     use_color = !opts->plain && term_has_color(DOC_STDERR_FD);
    DocTheme t         = doc_theme(use_color);
    (
        void
    )fprintf(stderr, "%s%serror[DOC]%s: %s\n", t.bold, t.red, t.reset, msg);
    return 1;
}

static bool doc_resolve_std_module_file(
    Arena      *arena,
    const char *std_dir,
    const char *mod_id,
    char      **out_abs,
    char      **out_disp
)
{
    const char *rel    = mod_id + 4; // skip "std."
    StrBuilder  rel_sb = { .arena = arena };
    for (const char *p = rel; *p != '\0'; p++)
    {
        sb_append_char(&rel_sb, (char)(*p == '.' ? '/' : *p));
    }

    StrBuilder abs1 = { .arena = arena };
    sb_append_fmt(&abs1, "%s/%s.tnc", std_dir, rel_sb.items);
    if (doc_path_is_file(abs1.items))
    {
        StrBuilder d1 = { .arena = arena };
        sb_append_fmt(&d1, "std/%s.tnc", rel_sb.items);
        *out_abs  = doc_arena_strdup(arena, abs1.items);
        *out_disp = doc_arena_strdup(arena, d1.items);
        return true;
    }

    StrBuilder abs2 = { .arena = arena };
    sb_append_fmt(&abs2, "%s/%s/mod.tnc", std_dir, rel_sb.items);
    if (doc_path_is_file(abs2.items))
    {
        StrBuilder d2 = { .arena = arena };
        sb_append_fmt(&d2, "std/%s/mod.tnc", rel_sb.items);
        *out_abs  = doc_arena_strdup(arena, abs2.items);
        *out_disp = doc_arena_strdup(arena, d2.items);
        return true;
    }
    return false;
}

static void doc_open_in_browser(const char *path)
{
    if (path == nullptr || path[0] == '\0')
    {
        return;
    }
#ifdef _WIN32
    char cmd[1280];
    int  n = snprintf(cmd, sizeof(cmd), "start \"\" \"%s\"", path);
    if (n > 0 && (usize)n < sizeof(cmd))
    {
        (void)system(cmd);
    }
#else
    pid_t pid = fork();
    if (pid == 0)
    {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0)
        {
            (void)dup2(devnull, STDIN_FILENO);
            (void)dup2(devnull, STDOUT_FILENO);
            (void)dup2(devnull, STDERR_FILENO);
            if (devnull > 2)
            {
                (void)close(devnull);
            }
        }
#ifdef __APPLE__
        const char *prog = "open";
#else
        const char *prog =
            (getenv("TERMUX_VERSION") != nullptr) ? "termux-open" : "xdg-open";
#endif
        char *const argv_open[] = { (char *)(uintptr_t)prog,
                                    (char *)(uintptr_t)path,
                                    nullptr };
        (void)execvp(prog, argv_open);
        _exit(127);
    }
#endif
}

typedef struct
{
    const char *kind;
    Str         mod_id;
    Str         name;
    Str         file_path;
    u32         line;
} DocMissingItem;

static int doc_run_check(
    FILE             *out,
    const DocModule  *mods,
    usize             mod_count,
    const DocOptions *opts,
    DocTheme          t
)
{
    usize           total = 0;
    usize           mcap  = 32;
    usize           mcnt  = 0;
    DocMissingItem *missing =
        (DocMissingItem *)malloc(mcap * sizeof(DocMissingItem));

    for (usize mi = 0; mi < mod_count; mi++)
    {
        const DocModule *m = &mods[mi];
        total++;
        if (m->doc.len == 0 && missing != nullptr)
        {
            if (mcnt >= mcap)
            {
                mcap *= 2;
                DocMissingItem *nm = (DocMissingItem *)
                    realloc(missing, mcap * sizeof(DocMissingItem));
                if (nm != nullptr)
                {
                    missing = nm;
                }
            }
            if (mcnt < mcap)
            {
                missing[mcnt++] = (DocMissingItem){
                    .kind      = "module",
                    .mod_id    = m->id,
                    .name      = m->id,
                    .file_path = m->file_path,
                    .line      = 1,
                };
            }
        }
        for (usize si = 0; si < m->symbol_count; si++)
        {
            const DocSymbol *s = &m->symbols[si];
            if (s->vis != VIS_PUB)
            {
                continue;
            }
            total++;
            if (s->doc.len == 0 && missing != nullptr)
            {
                if (mcnt >= mcap)
                {
                    mcap *= 2;
                    DocMissingItem *nm = (DocMissingItem *)
                        realloc(missing, mcap * sizeof(DocMissingItem));
                    if (nm != nullptr)
                    {
                        missing = nm;
                    }
                }
                if (mcnt < mcap)
                {
                    missing[mcnt++] = (DocMissingItem){
                        .kind      = doc_sym_kind_str(s->kind),
                        .mod_id    = m->id,
                        .name      = s->name,
                        .file_path = m->file_path,
                        .line      = s->line,
                    };
                }
            }
            for (usize ki = 0; ki < s->type_proc_count; ki++)
            {
                const DocTypeProc *mt = &s->type_procs[ki];
                if (mt->vis != VIS_PUB)
                {
                    continue;
                }
                total++;
                if (mt->doc.len == 0 && missing != nullptr)
                {
                    if (mcnt >= mcap)
                    {
                        mcap *= 2;
                        DocMissingItem *nm = (DocMissingItem *)
                            realloc(missing, mcap * sizeof(DocMissingItem));
                        if (nm != nullptr)
                        {
                            missing = nm;
                        }
                    }
                    if (mcnt < mcap)
                    {
                        missing[mcnt++] = (DocMissingItem){
                            .kind      = mt->is_static ? "associated proc"
                                                       : "receiver proc",
                            .mod_id    = m->id,
                            .name      = mt->name,
                            .file_path = m->file_path,
                            .line      = mt->line,
                        };
                    }
                }
            }
        }
    }

    double coverage =
        total > 0 ? (100.0 * (double)(total - mcnt) / (double)total) : 100.0;
    if (opts->json)
    {
        (void)fprintf(
            out,
            "{\"schema_version\":1,\"command\":\"doc\",\"ok\":%s,\"mode\":"
            "\"check\",\"checked\":%zu,\"missing_count\":%zu,\"coverage\":%.1f,"
            "\"missing\":[",
            mcnt == 0 ? "true" : "false",
            total,
            mcnt,
            coverage
        );
        for (usize i = 0; i < mcnt; i++)
        {
            if (i > 0)
            {
                (void)fputc(',', out);
            }
            (void)fputs("{\"kind\":", out);
            diag_write_json_str(out, missing[i].kind);
            (void)fputs(",\"module\":", out);
            diag_write_json_str_n(
                out,
                missing[i].mod_id.ptr,
                missing[i].mod_id.len
            );
            (void)fputs(",\"name\":", out);
            diag_write_json_str_n(
                out,
                missing[i].name.ptr,
                missing[i].name.len
            );
            (void)fputs(",\"file\":", out);
            diag_write_json_str_n(
                out,
                missing[i].file_path.ptr,
                missing[i].file_path.len
            );
            (void)fprintf(out, ",\"line\":%u}", missing[i].line);
        }
        (void)fputs("]}\n", out);
    }
    else if (mcnt == 0)
    {
        (void)fprintf(
            out,
            "%s%stinoc[DOC]%s: %sall %zu public items documented (100.0%%)%s\n",
            t.bold,
            t.cyan,
            t.reset,
            t.green,
            total,
            t.reset
        );
    }
    else
    {
        (void)fprintf(
            out,
            "%s%stinoc[DOC]%s: %smissing docs (%zu/%zu public items "
            "undocumented, %.1f%% documented)%s\n",
            t.bold,
            t.cyan,
            t.reset,
            t.yellow,
            mcnt,
            total,
            coverage,
            t.reset
        );
        for (usize i = 0; i < mcnt; i++)
        {
            const DocMissingItem *it = &missing[i];
            if (strcmp(it->kind, "module") == 0)
            {
                (void)fprintf(
                    out,
                    "  %s%.*s:%u%s: missing `//!` doc comment for module "
                    "`%.*s`\n",
                    t.dim,
                    STR_ARG(it->file_path),
                    it->line,
                    t.reset,
                    STR_ARG(it->mod_id)
                );
            }
            else
            {
                (void)fprintf(
                    out,
                    "  %s%.*s:%u%s: missing `///` doc comment for %s "
                    "`%.*s.%.*s`\n",
                    t.dim,
                    STR_ARG(it->file_path),
                    it->line,
                    t.reset,
                    it->kind,
                    STR_ARG(it->mod_id),
                    STR_ARG(it->name)
                );
            }
        }
    }
    free(missing);
    return mcnt > 0 ? 1 : 0;
}

static void doc_collect_project_dir(
    Arena             *arena,
    DocFileList       *out,
    const char        *proj_dir,
    const char        *disp_base,
    const TinocConfig *cfg,
    const char        *pkg_prefix,
    const char *const *excludes,
    usize              exclude_count
)
{
    const char *entry_file = "mod.tnc";
    const char *src_root   = nullptr;
    const char *disp_root  = disp_base;

    if (cfg != nullptr)
    {
        Str ent = (cfg->has_lib && cfg->lib_entry.len > 0) ? cfg->lib_entry
                                                           : cfg->entry;
        if (ent.len > 0)
        {
            const char *es = doc_arena_strndup(arena, ent.ptr, ent.len);
            const char *sl = strrchr(es, '/');
            if (sl != nullptr && sl[1] != '\0')
            {
                entry_file         = sl + 1;
                StrBuilder ent_dir = { .arena = arena };
                sb_append_fmt(
                    &ent_dir,
                    "%s/%.*s",
                    proj_dir,
                    (int)(sl - es),
                    es
                );
                if (doc_path_is_dir(ent_dir.items))
                {
                    src_root      = doc_arena_strdup(arena, ent_dir.items);
                    StrBuilder db = { .arena = arena };
                    if (disp_base != nullptr && disp_base[0] != '\0')
                    {
                        sb_append_fmt(
                            &db,
                            "%s/%.*s",
                            disp_base,
                            (int)(sl - es),
                            es
                        );
                    }
                    else
                    {
                        sb_append_bytes(&db, es, (usize)(sl - es));
                    }
                    disp_root = doc_arena_strdup(arena, db.items);
                }
            }
            else
            {
                entry_file = es;
            }
        }
    }

    if (src_root != nullptr)
    {
        doc_collect_dir(
            arena,
            out,
            src_root,
            disp_root,
            pkg_prefix,
            entry_file,
            false,
            excludes,
            exclude_count
        );
        return;
    }

    StrBuilder src_sub = { .arena = arena };
    sb_append_fmt(&src_sub, "%s/src", proj_dir);
    if (doc_path_is_dir(src_sub.items))
    {
        StrBuilder db = { .arena = arena };
        if (disp_base != nullptr && disp_base[0] != '\0')
        {
            sb_append_fmt(&db, "%s/src", disp_base);
        }
        else
        {
            sb_append_cstr(&db, "src");
        }
        doc_collect_dir(
            arena,
            out,
            src_sub.items,
            doc_arena_strdup(arena, db.items),
            pkg_prefix,
            entry_file,
            false,
            excludes,
            exclude_count
        );
    }
    else
    {
        doc_collect_dir(
            arena,
            out,
            proj_dir,
            disp_base,
            pkg_prefix,
            entry_file,
            true,
            excludes,
            exclude_count
        );
    }
}

// === Entry Point ===

int doc_run(const DocOptions *opts)
{
    if (opts == nullptr)
    {
        return 1;
    }

    Arena          arena     = arena_create(kb(256));
    DocFileList    file_list = {};
    const char    *target    = opts->target != nullptr ? opts->target : "std";
    TinocConfig    tncc_cfg  = {};
    DocProjectMeta meta      = {
             .title        = target,
             .version      = "",
             .compiler_ver = TINOC_VERSION,
             .kind         = "Library",
    };
    bool is_search = (opts->search_query != nullptr);
    bool is_single = false;

    if (is_search)
    {
        if (opts->std_dir != nullptr && doc_path_is_dir(opts->std_dir))
        {
            doc_collect_dir(
                &arena,
                &file_list,
                opts->std_dir,
                "std",
                "std",
                "mod.tnc",
                false,
                opts->excludes,
                opts->exclude_count
            );
        }
        if (doc_path_is_dir("src"))
        {
            const char *pkg_pref = "";
            const char *ent_file = "mod.tnc";
            if (doc_path_is_file("tinoc.tncc") &&
                tncc_load_file(&arena, "tinoc.tncc", &tncc_cfg) &&
                tncc_cfg.name.len > 0)
            {
                pkg_pref = doc_arena_strndup(
                    &arena,
                    tncc_cfg.name.ptr,
                    tncc_cfg.name.len
                );
                ent_file = (tncc_cfg.kind == TNCC_KIND_BIN && !tncc_cfg.has_lib)
                               ? "main.tnc"
                               : "mod.tnc";
            }
            doc_collect_dir(
                &arena,
                &file_list,
                "src",
                "src",
                pkg_pref,
                ent_file,
                false,
                opts->excludes,
                opts->exclude_count
            );
        }
        if (file_list.count == 0)
        {
            free(file_list.items);
            arena_destroy(&arena);
            return doc_fail(
                opts,
                "no standard library or project source files found to search"
            );
        }
    }
    else if (strcmp(target, "std") == 0)
    {
        if (opts->std_dir == nullptr || !doc_path_is_dir(opts->std_dir))
        {
            arena_destroy(&arena);
            return doc_fail(
                opts,
                "could not locate standard library directory (pass -std=<path> "
                "or set TINOC_STD)"
            );
        }
        doc_collect_dir(
            &arena,
            &file_list,
            opts->std_dir,
            "std",
            "std",
            "mod.tnc",
            false,
            opts->excludes,
            opts->exclude_count
        );
        meta.title       = "std";
        meta.version     = TINOC_VERSION;
        meta.kind        = "Standard Library";
        meta.root_mod_id = "std";
    }
    else if (strncmp(target, "std.", 4) == 0)
    {
        if (opts->std_dir == nullptr || !doc_path_is_dir(opts->std_dir))
        {
            arena_destroy(&arena);
            return doc_fail(
                opts,
                "could not locate standard library directory (pass -std=<path> "
                "or set TINOC_STD)"
            );
        }
        char *abs_p  = nullptr;
        char *disp_p = nullptr;
        if (!doc_resolve_std_module_file(
                &arena,
                opts->std_dir,
                target,
                &abs_p,
                &disp_p
            ))
        {
            char msg[256];
            (void)snprintf(
                msg,
                sizeof(msg),
                "standard library module '%s' not found",
                target
            );
            arena_destroy(&arena);
            return doc_fail(opts, msg);
        }
        doc_file_list_push(
            &file_list,
            abs_p,
            disp_p,
            doc_arena_strdup(&arena, target)
        );
        is_single = true;
    }
    else if (doc_path_is_file(target))
    {
        const char *slash = strrchr(target, '/');
        const char *base  = slash != nullptr ? slash + 1 : target;
        usize       blen  = strlen(base);
        if (blen > 4 && strcmp(base + blen - 4, ".tnc") == 0)
        {
            blen -= 4;
        }
        char *mod_id = (char *)arena_alloc(&arena, blen + 1);
        memcpy(mod_id, base, blen);
        mod_id[blen] = '\0';
        doc_file_list_push(
            &file_list,
            doc_arena_strdup(&arena, target),
            doc_arena_strdup(&arena, target),
            mod_id
        );
        is_single = true;
    }
    else if (doc_path_is_dir(target))
    {
        const char *pkg_prefix = "";
        const char *proj_root  = target;

        StrBuilder tncc_path = { .arena = &arena };
        sb_append_fmt(&tncc_path, "%s/tinoc.tncc", target);
        bool loaded_tncc = false;
        if (doc_path_is_file(tncc_path.items))
        {
            loaded_tncc = tncc_load_file(&arena, tncc_path.items, &tncc_cfg);
        }
        else if (strcmp(target, ".") == 0)
        {
            loaded_tncc = tncc_discover_and_load(&arena, ".", &tncc_cfg);
            if (loaded_tncc && tncc_cfg.root_dir.len > 0)
            {
                proj_root = doc_arena_strndup(
                    &arena,
                    tncc_cfg.root_dir.ptr,
                    tncc_cfg.root_dir.len
                );
            }
        }

        if (loaded_tncc)
        {
            meta.has_manifest = true;
            if (tncc_cfg.name.len > 0)
            {
                meta.title = doc_arena_strndup(
                    &arena,
                    tncc_cfg.name.ptr,
                    tncc_cfg.name.len
                );
                pkg_prefix       = meta.title;
                meta.root_mod_id = meta.title;
            }
            else
            {
                meta.title = doc_dir_basename(&arena, proj_root);
            }
            if (tncc_cfg.version.len > 0)
            {
                meta.version = doc_arena_strndup(
                    &arena,
                    tncc_cfg.version.ptr,
                    tncc_cfg.version.len
                );
            }
            if (tncc_cfg.kind == TNCC_KIND_WORKSPACE ||
                tncc_cfg.workspace_members.len > 0)
            {
                meta.kind = "Workspace";
            }
            else if (tncc_cfg.kind == TNCC_KIND_LIB || tncc_cfg.has_lib)
            {
                meta.kind = "Library";
            }
            else
            {
                meta.kind = "Binary";
            }
            if (tncc_cfg.description.len > 0)
            {
                meta.description = doc_arena_strndup(
                    &arena,
                    tncc_cfg.description.ptr,
                    tncc_cfg.description.len
                );
            }
            if (tncc_cfg.license.len > 0)
            {
                meta.license = doc_arena_strndup(
                    &arena,
                    tncc_cfg.license.ptr,
                    tncc_cfg.license.len
                );
            }
            if (tncc_cfg.repository.len > 0)
            {
                meta.repository = doc_arena_strndup(
                    &arena,
                    tncc_cfg.repository.ptr,
                    tncc_cfg.repository.len
                );
            }
            if (tncc_cfg.homepage.len > 0)
            {
                meta.homepage = doc_arena_strndup(
                    &arena,
                    tncc_cfg.homepage.ptr,
                    tncc_cfg.homepage.len
                );
            }
            meta.authors = tncc_cfg.authors;
            if (tncc_cfg.min_tinoc_version.len > 0)
            {
                meta.min_tinoc_ver = doc_arena_strndup(
                    &arena,
                    tncc_cfg.min_tinoc_version.ptr,
                    tncc_cfg.min_tinoc_version.len
                );
            }
            meta.features = tncc_cfg.features;
            meta.deps     = tncc_cfg.deps;
        }
        else
        {
            meta.title = doc_dir_basename(&arena, target);
            meta.kind  = "Project";
        }

        if (!opts->no_readme)
        {
            StrBuilder readme_p = { .arena = &arena };
            sb_append_fmt(&readme_p, "%s/README.md", proj_root);
            if (doc_path_is_file(readme_p.items))
            {
                meta.readme =
                    doc_read_text_file_capped(&arena, readme_p.items, kb(64));
            }
            else
            {
                StrBuilder readme_lo = { .arena = &arena };
                sb_append_fmt(&readme_lo, "%s/readme.md", proj_root);
                if (doc_path_is_file(readme_lo.items))
                {
                    meta.readme = doc_read_text_file_capped(
                        &arena,
                        readme_lo.items,
                        kb(64)
                    );
                }
            }
        }

        if (loaded_tncc && tncc_cfg.workspace_members.len > 0)
        {
            for (usize wi = 0; wi < tncc_cfg.workspace_members.len; wi++)
            {
                Str        mrel = tncc_cfg.workspace_members.items[wi];
                StrBuilder mdir = { .arena = &arena };
                sb_append_fmt(&mdir, "%s/%.*s", proj_root, STR_ARG(mrel));
                if (!doc_path_is_dir(mdir.items))
                {
                    continue;
                }
                const char *mrel_s =
                    doc_arena_strndup(&arena, mrel.ptr, mrel.len);
                if (doc_is_excluded(
                        opts->excludes,
                        opts->exclude_count,
                        mrel_s,
                        mrel_s,
                        mrel_s
                    ))
                {
                    continue;
                }
                TinocConfig mcfg       = {};
                bool        has_mcfg   = false;
                StrBuilder  mtncc_path = { .arena = &arena };
                sb_append_fmt(&mtncc_path, "%s/tinoc.tncc", mdir.items);
                if (doc_path_is_file(mtncc_path.items))
                {
                    has_mcfg = tncc_load_file(&arena, mtncc_path.items, &mcfg);
                }
                const char *m_prefix =
                    (has_mcfg && mcfg.name.len > 0)
                        ? doc_arena_strndup(
                              &arena,
                              mcfg.name.ptr,
                              mcfg.name.len
                          )
                        : doc_dir_basename(&arena, mdir.items);
                doc_collect_project_dir(
                    &arena,
                    &file_list,
                    mdir.items,
                    mrel_s,
                    has_mcfg ? &mcfg : nullptr,
                    m_prefix,
                    opts->excludes,
                    opts->exclude_count
                );
            }
            // Also include root src/ if present alongside workspace members
            StrBuilder root_src = { .arena = &arena };
            sb_append_fmt(&root_src, "%s/src", proj_root);
            if (doc_path_is_dir(root_src.items))
            {
                doc_collect_dir(
                    &arena,
                    &file_list,
                    root_src.items,
                    "src",
                    pkg_prefix,
                    "mod.tnc",
                    false,
                    opts->excludes,
                    opts->exclude_count
                );
            }
        }
        else
        {
            const char *disp_base = "";
            doc_collect_project_dir(
                &arena,
                &file_list,
                proj_root,
                disp_base,
                loaded_tncc ? &tncc_cfg : nullptr,
                pkg_prefix,
                opts->excludes,
                opts->exclude_count
            );
        }
    }
    else
    {
        char msg[256];
        (void)snprintf(
            msg,
            sizeof(msg),
            "target '%s' not found (expected 'std', 'std.<mod>', '.', or a "
            ".tnc file)",
            target
        );
        arena_destroy(&arena);
        return doc_fail(opts, msg);
    }

    if (file_list.count == 0)
    {
        free(file_list.items);
        arena_destroy(&arena);
        return doc_fail(opts, "no .tnc source files found for target");
    }

    if (file_list.count > 1)
    {
        qsort(
            file_list.items,
            file_list.count,
            sizeof(DocFileEntry),
            doc_file_entry_cmp
        );
    }

    DocModule *mods =
        (DocModule *)arena_alloc(&arena, file_list.count * sizeof(DocModule));
    usize mod_count = 0;
    for (usize i = 0; i < file_list.count; i++)
    {
        if (doc_parse_module(
                &arena,
                file_list.items[i].abs_path,
                file_list.items[i].display_path,
                file_list.items[i].mod_id,
                opts->include_private,
                &mods[mod_count]
            ))
        {
            mod_count++;
        }
    }
    free(file_list.items);

    if (mod_count == 0)
    {
        arena_destroy(&arena);
        return doc_fail(opts, "failed to parse any .tnc source files");
    }

    // Open output stream if `-o <path>` (or default `tinoc-doc.html` for
    // `--html`).
    FILE       *out          = stdout;
    const char *written_path = nullptr;
    if (!opts->check && opts->html)
    {
        const char *hp =
            opts->out_path != nullptr ? opts->out_path : "tinoc-out/doc.html";
        if (strcmp(hp, "-") != 0)
        {
            doc_mkdir_parents(hp);
            out = fopen(hp, "wb");
            if (out == nullptr)
            {
                char msg[256];
                (void)snprintf(
                    msg,
                    sizeof(msg),
                    "could not open output file '%s' for writing",
                    hp
                );
                arena_destroy(&arena);
                return doc_fail(opts, msg);
            }
            written_path = hp;
        }
    }
    else if (opts->out_path != nullptr && strcmp(opts->out_path, "-") != 0)
    {
        doc_mkdir_parents(opts->out_path);
        out = fopen(opts->out_path, "wb");
        if (out == nullptr)
        {
            char msg[256];
            (void)snprintf(
                msg,
                sizeof(msg),
                "could not open output file '%s' for writing",
                opts->out_path
            );
            arena_destroy(&arena);
            return doc_fail(opts, msg);
        }
        written_path = opts->out_path;
    }

    bool use_color =
        !opts->plain && out == stdout && term_has_color(DOC_STDOUT_FD);
    DocTheme t  = doc_theme(use_color);
    int      rc = 0;

    if (opts->check)
    {
        rc = doc_run_check(out, mods, mod_count, opts, t);
    }
    else if (opts->html)
    {
        char initial_route[256] = "#/home";
        if (opts->symbol != nullptr && mod_count >= 1)
        {
            (void)snprintf(
                initial_route,
                sizeof(initial_route),
                "#/sym/%.*s/%s",
                STR_ARG(mods[0].id),
                opts->symbol
            );
        }
        else if (is_single && mod_count == 1)
        {
            (void)snprintf(
                initial_route,
                sizeof(initial_route),
                "#/mod/%.*s",
                STR_ARG(mods[0].id)
            );
        }
        doc_render_html(out, mods, mod_count, &meta, initial_route);
        if (written_path != nullptr)
        {
            usize total_syms = 0;
            for (usize i = 0; i < mod_count; i++)
            {
                total_syms += mods[i].symbol_count;
            }
            bool     err_col = !opts->plain && term_has_color(DOC_STDERR_FD);
            DocTheme et      = doc_theme(err_col);
            (void)fprintf(
                stderr,
                "%s%stinoc[DOC]%s: wrote %s%s%s (%zu %s, %zu symbols)\n",
                et.bold,
                et.cyan,
                et.reset,
                et.green,
                written_path,
                et.reset,
                mod_count,
                mod_count == 1 ? "module" : "modules",
                total_syms
            );
        }
    }
    else if (is_search)
    {
        const char     *q    = opts->search_query;
        usize           qlen = strlen(q);
        usize           mcap = 64;
        usize           mcnt = 0;
        DocSearchMatch *matches =
            (DocSearchMatch *)malloc(mcap * sizeof(DocSearchMatch));

        for (usize mi = 0; mi < mod_count; mi++)
        {
            const DocModule *m  = &mods[mi];
            int              ms = doc_match_score(m->id, m->doc, q, qlen);
            if (ms > 0 && matches != nullptr)
            {
                if (mcnt >= mcap)
                {
                    mcap *= 2;
                    DocSearchMatch *nm = (DocSearchMatch *)
                        realloc(matches, mcap * sizeof(DocSearchMatch));
                    if (nm != nullptr)
                    {
                        matches = nm;
                    }
                }
                if (mcnt < mcap)
                {
                    matches[mcnt++] = (DocSearchMatch){
                        .kind      = "module",
                        .mod_id    = m->id,
                        .file_path = m->file_path,
                        .name      = m->id,
                        .sig       = m->id,
                        .doc       = m->doc,
                        .line      = 1,
                        .score     = ms,
                    };
                }
            }
            for (usize si = 0; si < m->symbol_count; si++)
            {
                const DocSymbol *s  = &m->symbols[si];
                int              ss = doc_match_score(s->name, s->doc, q, qlen);
                if (ss > 0 && matches != nullptr)
                {
                    if (mcnt >= mcap)
                    {
                        mcap *= 2;
                        DocSearchMatch *nm = (DocSearchMatch *)
                            realloc(matches, mcap * sizeof(DocSearchMatch));
                        if (nm != nullptr)
                        {
                            matches = nm;
                        }
                    }
                    if (mcnt < mcap)
                    {
                        matches[mcnt++] = (DocSearchMatch){
                            .kind      = doc_sym_kind_str(s->kind),
                            .mod_id    = m->id,
                            .file_path = m->file_path,
                            .name      = s->full_name,
                            .sig       = s->sig,
                            .doc       = s->doc,
                            .line      = s->line,
                            .score     = ss,
                        };
                    }
                }
                for (usize k = 0; k < s->type_proc_count; k++)
                {
                    const DocTypeProc *mt = &s->type_procs[k];
                    StrBuilder         qn = { .arena = &arena };
                    sb_append_str(&qn, s->name);
                    sb_append_char(&qn, '.');
                    sb_append_str(&qn, mt->name);
                    Str qname = doc_sb_to_str(&arena, &qn);
                    int mts   = doc_match_score(mt->name, mt->doc, q, qlen);
                    int qts   = doc_match_score(qname, STR_EMPTY, q, qlen);
                    if (qts > mts)
                    {
                        mts = qts;
                    }
                    if (mts > 0 && matches != nullptr)
                    {
                        if (mcnt >= mcap)
                        {
                            mcap *= 2;
                            DocSearchMatch *nm = (DocSearchMatch *)
                                realloc(matches, mcap * sizeof(DocSearchMatch));
                            if (nm != nullptr)
                            {
                                matches = nm;
                            }
                        }
                        if (mcnt < mcap)
                        {
                            matches[mcnt++] = (DocSearchMatch){
                                .kind   = mt->is_static ? "assoc" : "receiver",
                                .mod_id = m->id,
                                .file_path = m->file_path,
                                .name      = qname,
                                .sig       = mt->sig,
                                .doc       = mt->doc,
                                .line      = mt->line,
                                .score     = mts,
                            };
                        }
                    }
                }
            }
        }

        if (mcnt > 1)
        {
            qsort(matches, mcnt, sizeof(DocSearchMatch), doc_search_match_cmp);
        }

        if (opts->json)
        {
            (void)fputs(
                "{\"schema_version\":1,\"command\":\"doc\",\"ok\":true,"
                "\"mode\":\"search\",\"query\":",
                out
            );
            diag_write_json_str(out, q);
            (void)fprintf(out, ",\"count\":%zu,\"matches\":[", mcnt);
            usize limit = mcnt > 100 ? 100 : mcnt;
            for (usize i = 0; i < limit; i++)
            {
                if (i > 0)
                {
                    (void)fputc(',', out);
                }
                (void)fputs("{\"kind\":", out);
                diag_write_json_str(out, matches[i].kind);
                (void)fputs(",\"module\":", out);
                diag_write_json_str_n(
                    out,
                    matches[i].mod_id.ptr,
                    matches[i].mod_id.len
                );
                (void)fputs(",\"name\":", out);
                diag_write_json_str_n(
                    out,
                    matches[i].name.ptr,
                    matches[i].name.len
                );
                (void)fputs(",\"signature\":", out);
                diag_write_json_str_n(
                    out,
                    matches[i].sig.ptr,
                    matches[i].sig.len
                );
                (void)fputs(",\"doc\":", out);
                diag_write_json_str_n(
                    out,
                    matches[i].doc.ptr,
                    matches[i].doc.len
                );
                (void)fputs(",\"file\":", out);
                diag_write_json_str_n(
                    out,
                    matches[i].file_path.ptr,
                    matches[i].file_path.len
                );
                (void)fprintf(out, ",\"line\":%u}", matches[i].line);
            }
            (void)fputs("]}\n", out);
        }
        else if (opts->md)
        {
            doc_render_md_search(out, q, matches, mcnt);
        }
        else
        {
            doc_render_term_search(out, q, matches, mcnt, t);
        }
        free(matches);
    }
    else if (opts->symbol != nullptr)
    {
        const DocModule *found_mod = nullptr;
        const DocSymbol *found_sym = nullptr;
        usize            sym_len   = strlen(opts->symbol);

        for (usize mi = 0; mi < mod_count && found_sym == nullptr; mi++)
        {
            for (usize si = 0; si < mods[mi].symbol_count; si++)
            {
                if (str_eq_cstr(mods[mi].symbols[si].name, opts->symbol))
                {
                    found_mod = &mods[mi];
                    found_sym = &mods[mi].symbols[si];
                    break;
                }
            }
        }
        if (found_sym == nullptr)
        {
            for (usize mi = 0; mi < mod_count && found_sym == nullptr; mi++)
            {
                for (usize si = 0; si < mods[mi].symbol_count; si++)
                {
                    if (doc_streq_ci(
                            mods[mi].symbols[si].name.ptr,
                            mods[mi].symbols[si].name.len,
                            opts->symbol,
                            sym_len
                        ))
                    {
                        found_mod = &mods[mi];
                        found_sym = &mods[mi].symbols[si];
                        break;
                    }
                }
            }
        }

        if (found_sym == nullptr)
        {
            if (out != stdout)
            {
                (void)fclose(out);
            }
            char msg[256];
            (void)snprintf(
                msg,
                sizeof(msg),
                "symbol '%s' not found in '%s'",
                opts->symbol,
                target
            );
            arena_destroy(&arena);
            return doc_fail(opts, msg);
        }

        if (opts->json)
        {
            (void)fputs(
                "{\"schema_version\":1,\"command\":\"doc\",\"ok\":true,"
                "\"mode\":\"symbol\",\"module\":",
                out
            );
            diag_write_json_str_n(out, found_mod->id.ptr, found_mod->id.len);
            (void)fputs(",\"file\":", out);
            diag_write_json_str_n(
                out,
                found_mod->file_path.ptr,
                found_mod->file_path.len
            );
            (void)fputs(",\"symbol\":", out);
            doc_write_json_symbol(out, found_sym, false);
            (void)fputs("}\n", out);
        }
        else if (opts->md)
        {
            doc_render_md_symbol(out, found_mod, found_sym);
        }
        else
        {
            doc_render_term_symbol(out, found_mod, found_sym, t);
        }
    }
    else if (is_single || mod_count == 1)
    {
        if (opts->json)
        {
            (void)fputs(
                "{\"schema_version\":1,\"command\":\"doc\",\"ok\":true,"
                "\"mode\":\"module\",\"module\":",
                out
            );
            doc_write_json_module(out, &mods[0], true, false);
            (void)fputs("}\n", out);
        }
        else if (opts->md)
        {
            doc_render_md_module(out, &mods[0]);
        }
        else
        {
            doc_render_term_module(out, &mods[0], t);
        }
    }
    else
    {
        if (opts->json)
        {
            (void)fputs(
                "{\"schema_version\":1,\"command\":\"doc\",\"ok\":true,"
                "\"mode\":\"list\",\"target\":",
                out
            );
            diag_write_json_str(out, meta.title);
            if (meta.has_manifest)
            {
                (void)fputs(",\"package\":{\"name\":", out);
                diag_write_json_str(out, meta.title);
                (void)fputs(",\"version\":", out);
                diag_write_json_str(
                    out,
                    meta.version != nullptr ? meta.version : ""
                );
                (void)fputs(",\"kind\":", out);
                diag_write_json_str(out, meta.kind != nullptr ? meta.kind : "");
                if (meta.description != nullptr && meta.description[0] != '\0')
                {
                    (void)fputs(",\"description\":", out);
                    diag_write_json_str(out, meta.description);
                }
                if (meta.license != nullptr && meta.license[0] != '\0')
                {
                    (void)fputs(",\"license\":", out);
                    diag_write_json_str(out, meta.license);
                }
                if (meta.repository != nullptr && meta.repository[0] != '\0')
                {
                    (void)fputs(",\"repository\":", out);
                    diag_write_json_str(out, meta.repository);
                }
                if (meta.homepage != nullptr && meta.homepage[0] != '\0')
                {
                    (void)fputs(",\"homepage\":", out);
                    diag_write_json_str(out, meta.homepage);
                }
                if (meta.authors.len > 0)
                {
                    (void)fputs(",\"authors\":[", out);
                    for (usize ai = 0; ai < meta.authors.len; ai++)
                    {
                        if (ai > 0)
                        {
                            (void)fputc(',', out);
                        }
                        diag_write_json_str_n(
                            out,
                            meta.authors.items[ai].ptr,
                            meta.authors.items[ai].len
                        );
                    }
                    (void)fputc(']', out);
                }
                (void)fputc('}', out);
            }
            (void)fprintf(out, ",\"count\":%zu,\"modules\":[", mod_count);
            for (usize i = 0; i < mod_count; i++)
            {
                if (i > 0)
                {
                    (void)fputc(',', out);
                }
                doc_write_json_module(out, &mods[i], false, false);
            }
            (void)fputs("]}\n", out);
        }
        else if (opts->md)
        {
            doc_render_md_list(out, mods, mod_count, &meta);
        }
        else
        {
            doc_render_term_list(out, mods, mod_count, &meta, t);
        }
    }

    if (out != stdout)
    {
        (void)fclose(out);
    }
    if (opts->html && opts->open_browser && written_path != nullptr && rc == 0)
    {
        doc_open_in_browser(written_path);
    }
    arena_destroy(&arena);
    return rc;
}
