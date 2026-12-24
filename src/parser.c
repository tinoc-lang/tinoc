// parser.c — Recursive-descent parser turning tokens into Tinoc AST nodes,
// declarations, generics, imports, and `#` tags.

#ifndef TINOC_UNITY_BUILD
#include "parser.h"
#include "cli.h"
#include "diag.h"
#include "str.h"
#endif

enum
{
    MAX_PARSE_DEPTH = 512,
};

static bool g_no_struct_lit = false;
static u32  g_parse_depth   = 0;

static void parse_depth_enter(const Token *tok)
{
    if (g_parse_depth >= MAX_PARSE_DEPTH)
    {
        diag_error(
            DIAG_PARSE,
            tok_span(tok),
            "maximum nesting depth (%u) exceeded",
            (unsigned int)MAX_PARSE_DEPTH
        );
    }
    g_parse_depth++;
}

static void parse_depth_leave(void)
{
    if (g_parse_depth > 0)
    {
        g_parse_depth--;
    }
}

static Node *compound_stmt(Arena *arena, Token **rest, Token *tok);
static Node *stmt(Arena *arena, Token **rest, Token *tok);
static Node *expr(Arena *arena, Token **rest, Token *tok);

static Node *expr_no_struct(Arena *arena, Token **rest, Token *tok)
{
    bool saved      = g_no_struct_lit;
    g_no_struct_lit = true;
    Node *node      = expr(arena, rest, tok);
    g_no_struct_lit = saved;
    return node;
}

static Node *log_or(Arena *arena, Token **rest, Token *tok);
static Node *log_and(Arena *arena, Token **rest, Token *tok);
static Node *equality(Arena *arena, Token **rest, Token *tok);
static Node *relational(Arena *arena, Token **rest, Token *tok);
static Node *bit_or(Arena *arena, Token **rest, Token *tok);
static Node *bit_xor(Arena *arena, Token **rest, Token *tok);
static Node *bit_and(Arena *arena, Token **rest, Token *tok);
static Node *shift(Arena *arena, Token **rest, Token *tok);
static Node *add(Arena *arena, Token **rest, Token *tok);
static Node *mul(Arena *arena, Token **rest, Token *tok);
static Node *unary(Arena *arena, Token **rest, Token *tok);
static Node *postfix(Arena *arena, Token **rest, Token *tok);
static Node *primary(Arena *arena, Token **rest, Token *tok);

static void parse_doc_error(Span span, const char *msg, const char *help)
{
    Diag d = {
        .stage       = DIAG_PARSE,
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

static Token *reject_misplaced_mod_docs(Token *tok)
{
    while (tok != nullptr && tok->kind == TK_MOD_DOC)
    {
        parse_doc_error(
            tok_span(tok),
            "top-level doc comment ('//!') is only allowed at the start of a "
            "file",
            "move '//!' comments to the top of the file, or use '///' to "
            "document a declaration"
        );
        tok = tok->next;
    }
    return tok;
}

static void
reject_doc_on_tok(const Token *tok, const char *msg, const char *help)
{
    if (tok != nullptr && tok->doc_span.len > 0)
    {
        parse_doc_error(tok->doc_span, msg, help);
    }
}

static Node *new_node(Arena *arena, NodeKind kind)
{
    Node *node = arena_push_array(arena, Node, 1);
    node->kind = kind;
    return node;
}

static Node *new_unary(Arena *arena, NodeKind kind, Node *lhs)
{
    Node *node = new_node(arena, kind);
    node->lhs  = lhs;
    if (lhs != nullptr)
    {
        node->span = lhs->span;
    }
    return node;
}

static Node *new_binary(Arena *arena, NodeKind kind, Node *lhs, Node *rhs)
{
    Node *node = new_node(arena, kind);
    node->lhs  = lhs;
    node->rhs  = rhs;
    if (lhs != nullptr && rhs != nullptr)
    {
        node->span = span_join(lhs->span, rhs->span);
    }
    return node;
}

static Node *new_num(Arena *arena, i64 val)
{
    Node *node = new_node(arena, ND_NUM);
    node->val  = val;
    return node;
}

static Node *new_float(Arena *arena, double fval)
{
    Node *node = new_node(arena, ND_FLOAT);
    node->fval = fval;
    return node;
}

static Node *new_char(Arena *arena, i64 val)
{
    Node *node = new_node(arena, ND_CHAR);
    node->val  = val;
    return node;
}

static Node *new_str(Arena *arena, Str s)
{
    Node *node = new_node(arena, ND_STR);
    node->str  = s;
    return node;
}

static Node *new_bool(Arena *arena, bool val)
{
    Node *node     = new_node(arena, ND_BOOL);
    node->bool_val = val;
    return node;
}

static Str tok_str(const Token *tok)
{
    return (Str){ .ptr = tok->loc, .len = (usize)tok->len };
}

static Token *expect_punct(Token *tok, const char *op)
{
    if (!equal(tok, op))
    {
        char found_buf[64] = {};
        if (tok->kind == TK_EOF)
        {
            (void)snprintf(found_buf, sizeof(found_buf), "end of file");
        }
        else
        {
            (void)snprintf(
                found_buf,
                sizeof(found_buf),
                "'%.*s'",
                tok->len,
                tok->loc
            );
        }

        char exp_buf[32] = {};
        (void)snprintf(exp_buf, sizeof(exp_buf), "'%s'", op);

        char msg_buf[64] = {};
        (void)snprintf(msg_buf, sizeof(msg_buf), "expected '%s'", op);

        Diag d = {
            .stage       = DIAG_PARSE,
            .primary     = tok_span(tok),
            .primary_msg = msg_buf,
            .found       = found_buf,
            .expected    = exp_buf,
        };
        diag_emit(&d);
    }

    return tok->next;
}

static Str consume_ident(Token **rest, Token *tok)
{
    if (tok->kind != TK_IDENT)
    {
        char found_buf[64] = {};
        if (tok->kind == TK_EOF)
        {
            (void)snprintf(found_buf, sizeof(found_buf), "end of file");
        }
        else
        {
            (void)snprintf(
                found_buf,
                sizeof(found_buf),
                "'%.*s'",
                tok->len,
                tok->loc
            );
        }

        Diag d = {
            .stage       = DIAG_PARSE,
            .primary     = tok_span(tok),
            .primary_msg = "expected an identifier",
            .found       = found_buf,
            .expected    = "identifier",
        };
        diag_emit(&d);
    }

    Str name = tok_str(tok);
    *rest    = tok->next;
    return name;
}

// type_expr = "[" "]" "mut"? type_expr
//           | "[" expr "]" type_expr
//           | ("*" | "&") "mut"? type_expr
//           | "&&" "mut"? type_expr
//           | ident
static TypeExpr *parse_type_atom(Arena *arena, Token **rest, Token *tok);
static TypeExpr *parse_type_expr(Arena *arena, Token **rest, Token *tok);

static bool is_const_binop_tok(const Token *tok)
{
    return equal(tok, "+") || equal(tok, "-") || equal(tok, "*") ||
           equal(tok, "/") || equal(tok, "%") || equal(tok, "<<") ||
           equal(tok, ">>") || equal(tok, "&") || equal(tok, "|") ||
           equal(tok, "^") || equal(tok, "==") || equal(tok, "!=") ||
           equal(tok, "<") || equal(tok, "<=") || equal(tok, ">") ||
           equal(tok, ">=") || equal(tok, "and") || equal(tok, "or");
}

static bool looks_like_const_type_arg(const Token *tok)
{
    if (tok->kind == TK_NUM || tok->kind == TK_CHAR || tok->kind == TK_STR ||
        tok->kind == TK_FLOAT || equal(tok, "true") || equal(tok, "false") ||
        equal(tok, "-") || equal(tok, "+") || equal(tok, "~") ||
        equal(tok, "!") || equal(tok, "(") || equal(tok, "@"))
    {
        return true;
    }
    if (equal(tok, "$") && tok->next->kind == TK_IDENT &&
        is_const_binop_tok(tok->next->next))
    {
        return true;
    }
    if (tok->kind == TK_IDENT)
    {
        const Token *p = tok->next;
        while (equal(p, ".") && p->next->kind == TK_IDENT)
        {
            p = p->next->next;
        }
        if (is_const_binop_tok(p))
        {
            return true;
        }
    }
    return false;
}

static TypeArg *
parse_type_args(Arena *arena, Token **rest, Token *tok, Span *end_span)
{
    tok = expect_punct(tok, "(");

    TypeArg  head = {};
    TypeArg *cur  = &head;

    if (!equal(tok, ")"))
    {
        for (;;)
        {
            TypeArg *arg = arena_push_array(arena, TypeArg, 1);
            if (looks_like_const_type_arg(tok))
            {
                arg->expr = expr(arena, &tok, tok);
                arg->span = arg->expr->span;
            }
            else
            {
                arg->type_expr = parse_type_expr(arena, &tok, tok);
                arg->span      = arg->type_expr->span;
            }
            cur = cur->next = arg;

            if (!equal(tok, ","))
            {
                break;
            }
            tok = tok->next;
            if (equal(tok, ")"))
            {
                break;
            }
        }
    }

    if (end_span != nullptr)
    {
        *end_span = tok_span(tok);
    }
    *rest = expect_punct(tok, ")");
    return head.next;
}

static GenericParam *
parse_generic_params(Arena *arena, Token **rest, Token *tok)
{
    tok = expect_punct(tok, "(");

    GenericParam  head = {};
    GenericParam *cur  = &head;

    if (!equal(tok, ")"))
    {
        for (;;)
        {
            Span start_sp = tok_span(tok);
            tok           = expect_punct(tok, "$");
            Token *nm_tok = tok;
            Str    name   = consume_ident(&tok, tok);

            GenericParam *gp = arena_push_array(arena, GenericParam, 1);
            gp->name         = name;
            gp->span         = span_join(start_sp, tok_span(nm_tok));

            if (equal(tok, ":"))
            {
                tok           = tok->next;
                gp->is_const  = true;
                gp->type_expr = parse_type_expr(arena, &tok, tok);
                gp->span      = span_join(start_sp, gp->type_expr->span);
            }

            if (equal(tok, "="))
            {
                tok = tok->next;
                if (gp->is_const)
                {
                    gp->default_expr = expr(arena, &tok, tok);
                    gp->span = span_join(start_sp, gp->default_expr->span);
                }
                else
                {
                    gp->default_type = parse_type_expr(arena, &tok, tok);
                    gp->span = span_join(start_sp, gp->default_type->span);
                }
            }

            cur = cur->next = gp;

            if (!equal(tok, ","))
            {
                break;
            }
            tok = tok->next;
            if (equal(tok, ")"))
            {
                break;
            }
        }
    }

    *rest = expect_punct(tok, ")");
    return head.next;
}

static Node *parse_where_clauses(Arena *arena, Token **rest, Token *tok)
{
    if (!equal(tok, "where"))
    {
        *rest = tok;
        return nullptr;
    }
    tok = tok->next;

    Node  head = {};
    Node *cur  = &head;
    for (;;)
    {
        cur = cur->next = expr_no_struct(arena, &tok, tok);
        if (!equal(tok, ","))
        {
            break;
        }
        tok = tok->next;
    }
    *rest = tok;
    return head.next;
}

static TypeExpr *parse_type_expr(Arena *arena, Token **rest, Token *tok)
{
    parse_depth_enter(tok);
    TypeExpr *lhs = parse_type_atom(arena, &tok, tok);
    if (equal(tok, "!"))
    {
        tok          = tok->next;
        TypeExpr *ok = parse_type_expr(arena, &tok, tok);
        TypeExpr *te = arena_push_array(arena, TypeExpr, 1);
        te->kind     = TYE_ERR_UNION;
        te->err_type = lhs;
        te->inner    = ok;
        te->span     = span_join(lhs->span, ok->span);
        *rest        = tok;
        parse_depth_leave();
        return te;
    }
    *rest = tok;
    parse_depth_leave();
    return lhs;
}

static TypeExpr *parse_type_atom(Arena *arena, Token **rest, Token *tok)
{
    if (equal(tok, "["))
    {
        Span start_sp = tok_span(tok);
        tok           = tok->next;

        if (equal(tok, "*"))
        {
            tok = expect_punct(tok->next, "]");

            bool is_mut = false;
            if (equal(tok, "mut"))
            {
                is_mut = true;
                tok    = tok->next;
            }

            TypeExpr *inner = parse_type_expr(arena, &tok, tok);

            TypeExpr *te = arena_push_array(arena, TypeExpr, 1);
            te->kind     = TYE_MPTR;
            te->is_mut   = is_mut;
            te->inner    = inner;
            te->span     = span_join(start_sp, inner->span);
            *rest        = tok;
            return te;
        }

        if (equal(tok, "]"))
        {
            tok = tok->next;

            bool is_mut = false;
            if (equal(tok, "mut"))
            {
                is_mut = true;
                tok    = tok->next;
            }

            TypeExpr *inner = parse_type_expr(arena, &tok, tok);

            TypeExpr *te = arena_push_array(arena, TypeExpr, 1);
            te->kind     = TYE_SLICE;
            te->is_mut   = is_mut;
            te->inner    = inner;
            te->span     = span_join(start_sp, inner->span);
            *rest        = tok;
            return te;
        }

        Node *len_expr  = expr(arena, &tok, tok);
        tok             = expect_punct(tok, "]");
        TypeExpr *inner = parse_type_expr(arena, &tok, tok);

        TypeExpr *te = arena_push_array(arena, TypeExpr, 1);
        te->kind     = TYE_ARRAY;
        te->len_expr = len_expr;
        te->inner    = inner;
        te->span     = span_join(start_sp, inner->span);
        *rest        = tok;
        return te;
    }

    if (equal(tok, "&&"))
    {
        Span outer_sp = span_make(tok->loc, 1);
        Span inner_sp = span_make(tok->loc + 1, 1);
        tok           = tok->next;

        bool inner_mut = false;
        if (equal(tok, "mut"))
        {
            inner_mut = true;
            tok       = tok->next;
        }

        TypeExpr *base = parse_type_expr(arena, &tok, tok);

        TypeExpr *inner = arena_push_array(arena, TypeExpr, 1);
        inner->kind     = TYE_REF;
        inner->is_mut   = inner_mut;
        inner->inner    = base;
        inner->span     = span_join(inner_sp, base->span);

        TypeExpr *outer = arena_push_array(arena, TypeExpr, 1);
        outer->kind     = TYE_REF;
        outer->is_mut   = false;
        outer->inner    = inner;
        outer->span     = span_join(outer_sp, base->span);

        *rest = tok;
        return outer;
    }

    if (equal(tok, "*") || equal(tok, "&"))
    {
        Span start_sp = tok_span(tok);
        bool is_ptr   = equal(tok, "*");
        tok           = tok->next;

        bool is_mut = false;
        if (equal(tok, "mut"))
        {
            is_mut = true;
            tok    = tok->next;
        }

        TypeExpr *inner = parse_type_expr(arena, &tok, tok);

        TypeExpr *te = arena_push_array(arena, TypeExpr, 1);
        te->kind     = is_ptr ? TYE_PTR : TYE_REF;
        te->is_mut   = is_mut;
        te->inner    = inner;
        te->span     = span_join(start_sp, inner->span);
        *rest        = tok;
        return te;
    }

    if (equal(tok, "proc"))
    {
        Span start_sp = tok_span(tok);
        tok           = expect_punct(tok->next, "(");

        Param  phead       = {};
        Param *pcur        = &phead;
        bool   is_variadic = false;

        if (!equal(tok, ")"))
        {
            for (;;)
            {
                if (equal(tok, "..."))
                {
                    is_variadic = true;
                    tok         = tok->next;
                    break;
                }

                Span psp = tok_span(tok);
                Str  pnm = STR_EMPTY;
                if (tok->kind == TK_IDENT && equal(tok->next, ":"))
                {
                    pnm = tok_str(tok);
                    tok = tok->next->next;
                }
                TypeExpr *pte = parse_type_expr(arena, &tok, tok);

                Param *p     = arena_push_array(arena, Param, 1);
                p->name      = pnm;
                p->type_expr = pte;
                p->span      = span_join(psp, pte->span);
                pcur = pcur->next = p;

                if (!equal(tok, ","))
                {
                    break;
                }
                tok = tok->next;
            }
        }

        Span end_sp = tok_span(tok);
        tok         = expect_punct(tok, ")");

        TypeExpr *ret_te = nullptr;
        if (equal(tok, ":"))
        {
            tok    = tok->next;
            ret_te = parse_type_expr(arena, &tok, tok);
            end_sp = ret_te->span;
        }

        TypeExpr *te    = arena_push_array(arena, TypeExpr, 1);
        te->kind        = TYE_FN;
        te->params      = phead.next;
        te->inner       = ret_te;
        te->is_variadic = is_variadic;
        te->span        = span_join(start_sp, end_sp);
        *rest           = tok;
        return te;
    }

    if (equal(tok, "$"))
    {
        Span start_sp = tok_span(tok);
        tok           = tok->next;
        Token *nm_tok = tok;
        Str    name   = consume_ident(&tok, tok);

        TypeExpr *te = arena_push_array(arena, TypeExpr, 1);
        te->kind     = TYE_GENERIC_PARAM;
        te->name     = name;
        te->span     = span_join(start_sp, tok_span(nm_tok));
        *rest        = tok;
        return te;
    }

    Span sp       = tok_span(tok);
    Str  first    = consume_ident(&tok, tok);
    Str  mod_name = STR_EMPTY;
    Str  name     = first;

    if (equal(tok, "."))
    {
        StrBuilder mb = sb_init(arena);
        sb_append_str(&mb, first);
        tok            = tok->next;
        Token *rhs_tok = tok;
        name           = consume_ident(&tok, tok);
        sp             = span_join(sp, tok_span(rhs_tok));

        while (equal(tok, "."))
        {
            sb_append_char(&mb, '.');
            sb_append_str(&mb, name);
            tok     = tok->next;
            rhs_tok = tok;
            name    = consume_ident(&tok, tok);
            sp      = span_join(sp, tok_span(rhs_tok));
        }
        mod_name = sb_to_str(&mb, arena);
    }

    if (equal(tok, "("))
    {
        Span      end_sp = sp;
        TypeArg  *targs  = parse_type_args(arena, &tok, tok, &end_sp);
        TypeExpr *te     = arena_push_array(arena, TypeExpr, 1);
        te->kind         = TYE_GENERIC_INST;
        te->mod_name     = mod_name;
        te->name         = name;
        te->type_args    = targs;
        te->span         = span_join(sp, end_sp);
        *rest            = tok;
        return te;
    }

    TypeExpr *te = arena_push_array(arena, TypeExpr, 1);
    te->kind     = TYE_NAME;
    te->mod_name = mod_name;
    te->name     = name;
    te->span     = sp;
    *rest        = tok;
    return te;
}

// var_decl = ("let" | "mut" | "const") ident (":" type_expr)? "=" expr ";"
static Tag *parse_one_tag(Arena *arena, Token **rest, Token *tok)
{
    Span start = tok_span(tok);
    tok        = expect_punct(tok, "#");

    Token *name_tok = tok;
    Str    name     = consume_ident(&tok, tok);

    Span    end_sp  = tok_span(name_tok);
    TagKind kind    = TAG_LINK;
    Str     str_val = {};
    u64     int_val = 0;

    if (str_eq_cstr(name, "link"))
    {
        kind = TAG_LINK;
        if (tok->kind != TK_STR)
        {
            diag_error(
                DIAG_PARSE,
                tok_span(tok),
                "#link expects a string literal"
            );
        }
        str_val = tok->str;
        end_sp  = tok_span(tok);
        tok     = tok->next;
    }
    else if (str_eq_cstr(name, "cname"))
    {
        kind = TAG_CNAME;
        if (tok->kind != TK_STR)
        {
            diag_error(
                DIAG_PARSE,
                tok_span(tok),
                "#cname expects a string literal"
            );
        }
        str_val = tok->str;
        end_sp  = tok_span(tok);
        tok     = tok->next;
    }
    else if (str_eq_cstr(name, "c_struct"))
    {
        kind = TAG_C_STRUCT;
    }
    else if (str_eq_cstr(name, "align"))
    {
        kind = TAG_ALIGN;
        if (tok->kind != TK_NUM)
        {
            diag_error(
                DIAG_PARSE,
                tok_span(tok),
                "#align expects an integer literal"
            );
        }
        int_val = (u64)tok->val;
        end_sp  = tok_span(tok);
        tok     = tok->next;
    }
    else if (str_eq_cstr(name, "export"))
    {
        kind = TAG_EXPORT;
        if (tok->kind == TK_STR)
        {
            str_val = tok->str;
            end_sp  = tok_span(tok);
            tok     = tok->next;
        }
    }
    else if (str_eq_cstr(name, "test"))
    {
        kind = TAG_TEST;
        if (tok->kind == TK_STR)
        {
            str_val = tok->str;
            end_sp  = tok_span(tok);
            tok     = tok->next;
        }
    }
    else
    {
        diag_error(
            DIAG_PARSE,
            tok_span(name_tok),
            "unknown tag '#%.*s'",
            (int)name.len,
            name.ptr
        );
    }

    Tag *tag     = arena_push_array(arena, Tag, 1);
    tag->kind    = kind;
    tag->str_val = str_val;
    tag->int_val = int_val;
    tag->span    = span_join(start, end_sp);
    *rest        = tok;
    return tag;
}

static Tag *parse_tags(Arena *arena, Token **rest, Token *tok)
{
    Tag  head  = {};
    Tag *cur   = &head;
    bool first = true;

    while (equal(tok, "#"))
    {
        if (!first && tok->doc_span.len > 0)
        {
            parse_doc_error(
                tok->doc_span,
                "doc comment ('///') is not allowed between tags",
                "place a single '///' block above the first tag or directly "
                "above the declaration"
            );
        }
        first = false;
        cur = cur->next = parse_one_tag(arena, &tok, tok);
    }

    *rest = tok;
    return head.next;
}

static Node *var_decl_ext(
    Arena  *arena,
    Token **rest,
    Token  *tok,
    Tag    *tags,
    bool    is_extern,
    bool    is_header_extern
)
{
    Span start_sp = tok_span(tok);
    bool is_mut   = equal(tok, "mut");
    bool is_const = equal(tok, "const");

    if (!equal(tok, "let") && !is_mut && !is_const)
    {
        diag_error(
            DIAG_PARSE,
            tok_span(tok),
            "expected 'let', 'mut', or 'const'"
        );
    }

    tok = tok->next;

    Node *node             = new_node(arena, ND_VAR_DECL);
    node->tags             = tags;
    node->is_mut           = is_mut;
    node->is_const         = is_const;
    node->is_extern        = is_extern;
    node->is_header_extern = is_header_extern;

    Token *name_tok = tok;
    node->name      = consume_ident(&tok, tok);
    node->span      = span_join(start_sp, tok_span(name_tok));

    if (is_const && !is_extern && equal(tok, "("))
    {
        node->gen_params = parse_generic_params(arena, &tok, tok);
    }

    if (equal(tok, ":"))
    {
        tok              = tok->next;
        node->type_expr  = parse_type_expr(arena, &tok, tok);
        node->annot_span = node->type_expr->span;
        node->span       = span_join(node->span, node->annot_span);
    }

    if (is_extern)
    {
        if (node->type_expr == nullptr)
        {
            diag_error(
                DIAG_PARSE,
                node->span,
                "extern variable declaration requires an explicit type"
            );
        }
        *rest = expect_punct(tok, ";");
        return node;
    }

    if (equal(tok, ".="))
    {
        Span op_sp = tok_span(tok);
        if (node->type_expr == nullptr || (node->type_expr->kind != TYE_PTR &&
                                           node->type_expr->kind != TYE_REF))
        {
            Diag d = {
                .stage       = DIAG_PARSE,
                .primary     = op_sp,
                .primary_msg = "'.=' requires an explicit pointer or reference "
                               "type annotation",
                .expected    = "': &T', ': &mut T', ': *T', or ': *mut T' "
                               "before '.='",
                .help        = "example: let r: &i32 .= val;",
            };
            diag_emit(&d);
        }

        tok          = tok->next;
        Node *target = expr(arena, &tok, tok);

        Node *addr   = new_unary(arena, ND_ADDR, target);
        addr->is_raw = (node->type_expr->kind == TYE_PTR);
        addr->is_mut = node->type_expr->is_mut;
        addr->span   = span_join(op_sp, target->span);
        node->init   = addr;
    }
    else
    {
        tok        = expect_punct(tok, "=");
        node->init = expr(arena, &tok, tok);
    }

    *rest = expect_punct(tok, ";");
    return node;
}

static Node *var_decl_tagged(Arena *arena, Token **rest, Token *tok, Tag *tags)
{
    return var_decl_ext(arena, rest, tok, tags, false, false);
}

static Node *var_decl(Arena *arena, Token **rest, Token *tok)
{
    return var_decl_tagged(arena, rest, tok, nullptr);
}

static bool match_assign_op(const Token *tok, AssignOp *out_op)
{
    static const struct
    {
        const char *text;
        AssignOp    op;
    } OPS[] = {
        { "=", ASSIGN_PLAIN },   { "+=", ASSIGN_ADD },
        { "-=", ASSIGN_SUB },    { "*=", ASSIGN_MUL },
        { "/=", ASSIGN_DIV },    { "%=", ASSIGN_MOD },
        { "<<=", ASSIGN_SHL },   { ">>=", ASSIGN_SHR },
        { "&=", ASSIGN_BITAND }, { "^=", ASSIGN_BITXOR },
        { "|=", ASSIGN_BITOR },
    };

    if (tok->kind != TK_PUNCT)
    {
        return false;
    }

    for (usize i = 0; i < sizeof(OPS) / sizeof(OPS[0]); i++)
    {
        if (equal(tok, OPS[i].text))
        {
            *out_op = OPS[i].op;
            return true;
        }
    }

    return false;
}

static bool is_top_level_start(const Token *tok)
{
    if (tok == nullptr || tok->kind == TK_EOF)
    {
        return true;
    }
    return equal(tok, "proc") || equal(tok, "struct") || equal(tok, "union") ||
           equal(tok, "enum") || equal(tok, "type") || equal(tok, "pub") ||
           equal(tok, "pkg") || equal(tok, "const") || equal(tok, "mut") ||
           equal(tok, "import") || equal(tok, "extern") || equal(tok, "#");
}

static bool is_stmt_or_decl_boundary(const Token *tok)
{
    return equal(tok, "return") || equal(tok, "if") || equal(tok, "when") ||
           equal(tok, "for") || equal(tok, "while") || equal(tok, "switch") ||
           equal(tok, "match") || equal(tok, "defer") ||
           equal(tok, "errdefer") || equal(tok, "break") ||
           equal(tok, "continue") || equal(tok, "proc") || equal(tok, "pub") ||
           equal(tok, "pkg") || equal(tok, "struct") || equal(tok, "union") ||
           equal(tok, "enum") || equal(tok, "import") || equal(tok, "const") ||
           equal(tok, "type") || equal(tok, "global");
}

static Token *sync_stmt(Token *tok)
{
    if (tok == nullptr || tok->kind == TK_EOF)
    {
        return tok;
    }
    if (equal(tok, "}"))
    {
        return tok;
    }
    if (equal(tok, ";"))
    {
        return tok->next;
    }
    int depth = 0;
    if (equal(tok, "{") || equal(tok, "(") || equal(tok, "["))
    {
        depth = 1;
    }
    tok = tok->next;
    while (tok->kind != TK_EOF)
    {
        if (equal(tok, "{") || equal(tok, "(") || equal(tok, "["))
        {
            depth++;
            tok = tok->next;
            continue;
        }
        if (equal(tok, ")") || equal(tok, "]"))
        {
            if (depth > 0)
            {
                depth--;
            }
            tok = tok->next;
            continue;
        }
        if (equal(tok, "}"))
        {
            if (depth == 0)
            {
                return tok;
            }
            depth--;
            tok = tok->next;
            continue;
        }
        if (depth == 0)
        {
            if (equal(tok, ";"))
            {
                return tok->next;
            }
            if (is_stmt_or_decl_boundary(tok))
            {
                return tok;
            }
        }
        tok = tok->next;
    }
    return tok;
}

static Token *sync_top_level(Token *tok)
{
    if (tok == nullptr || tok->kind == TK_EOF)
    {
        return tok;
    }
    tok             = tok->next;
    int brace_depth = 0;
    while (tok->kind != TK_EOF)
    {
        if (equal(tok, "{"))
        {
            brace_depth++;
            tok = tok->next;
            continue;
        }
        if (equal(tok, "}"))
        {
            if (brace_depth > 0)
            {
                brace_depth--;
            }
            tok = tok->next;
            continue;
        }
        if (brace_depth == 0 && is_top_level_start(tok))
        {
            return tok;
        }
        tok = tok->next;
    }
    return tok;
}

// compound_stmt = "{" stmt* "}"
static Node *compound_stmt(Arena *arena, Token **rest, Token *tok)
{
    parse_depth_enter(tok);
    Span open_sp = tok_span(tok);
    tok          = expect_punct(tok, "{");

    Node head          = {};
    Node *volatile cur = &head;

    while (!equal(tok, "}"))
    {
        if (tinoc_is_cancelled())
        {
            break;
        }
        if (tok->kind == TK_MOD_DOC)
        {
            tok = reject_misplaced_mod_docs(tok);
            continue;
        }
        if (tok->kind == TK_EOF)
        {
            if (diag_is_collecting())
            {
                Diag d = {
                    .stage       = DIAG_PARSE,
                    .severity    = DIAG_SEV_ERROR,
                    .primary     = tok_span(tok),
                    .primary_msg = "expected '}' before end of file",
                };
                diag_emit_soft(&d);
                break;
            }
            diag_error(
                DIAG_PARSE,
                tok_span(tok),
                "expected '}' before end of file"
            );
        }
        Token *volatile saved_tok         = tok;
        volatile bool saved_no_struct_lit = g_no_struct_lit;
        volatile u32  saved_depth         = g_parse_depth;
        jmp_buf       renv;
        bool          pushed = diag_recover_push(&renv);
        if (!pushed || setjmp(renv) == 0)
        {
            reject_doc_on_tok(
                tok,
                "doc comment ('///') is not allowed on statements",
                "use '//' for comments inside procedures, or attach '///' to "
                "a declaration"
            );
            Node *s = stmt(arena, &tok, tok);
            if (pushed)
            {
                diag_recover_pop();
            }
            cur = cur->next = s;
        }
        else
        {
            g_no_struct_lit = saved_no_struct_lit;
            g_parse_depth   = saved_depth;
            tok             = sync_stmt(saved_tok);
        }
    }

    if (equal(tok, "}"))
    {
        reject_doc_on_tok(
            tok,
            "dangling doc comment ('///') is not attached to any declaration",
            "attach '///' directly above a declaration, or use '//' for a "
            "regular comment"
        );
    }

    Node *node = new_node(arena, ND_BLOCK);
    node->body = head.next;
    node->span = span_join(open_sp, tok_span(tok));
    *rest      = equal(tok, "}") ? tok->next : tok;
    parse_depth_leave();
    return node;
}

// if_stmt = "if" expr compound_stmt ("else" (if_stmt | compound_stmt))?
static Node *if_stmt(Arena *arena, Token **rest, Token *tok)
{
    parse_depth_enter(tok);
    Span start_sp = tok_span(tok);
    tok           = expect_punct(tok, "if");

    Node *node        = new_node(arena, ND_IF);
    node->span        = start_sp;
    node->cond        = expr_no_struct(arena, &tok, tok);
    node->then_branch = compound_stmt(arena, &tok, tok);

    if (equal(tok, "else"))
    {
        tok = tok->next;
        if (equal(tok, "if"))
        {
            node->else_branch = if_stmt(arena, &tok, tok);
        }
        else
        {
            node->else_branch = compound_stmt(arena, &tok, tok);
        }
    }

    *rest = tok;
    parse_depth_leave();
    return node;
}

// when_stmt = "when" expr compound_stmt ("else" (when_stmt | compound_stmt))?
static Node *when_stmt(Arena *arena, Token **rest, Token *tok)
{
    parse_depth_enter(tok);
    Span start_sp = tok_span(tok);
    tok           = expect_punct(tok, "when");

    if (equal(tok, "for"))
    {
        tok        = tok->next;
        Node *iter = expr_no_struct(arena, &tok, tok);
        tok        = expect_punct(tok, "->");

        Token *cap_tok = tok;
        Str    cap     = consume_ident(&tok, tok);

        Str  idx_name = {};
        Span idx_span = {};
        Span end_sp   = tok_span(cap_tok);
        if (equal(tok, ","))
        {
            tok            = tok->next;
            Token *idx_tok = tok;
            idx_name       = consume_ident(&tok, tok);
            idx_span       = tok_span(idx_tok);
            end_sp         = idx_span;
        }

        Node *node       = new_node(arena, ND_WHEN_FOR);
        node->lhs        = iter;
        node->name       = cap;
        node->annot_span = tok_span(cap_tok);
        node->idx_name   = idx_name;
        node->idx_span   = idx_span;
        node->span       = span_join(start_sp, end_sp);
        node->body       = compound_stmt(arena, &tok, tok);

        *rest = tok;
        parse_depth_leave();
        return node;
    }

    Node *node        = new_node(arena, ND_WHEN);
    node->span        = start_sp;
    node->cond        = expr_no_struct(arena, &tok, tok);
    node->then_branch = compound_stmt(arena, &tok, tok);

    if (equal(tok, "else"))
    {
        tok = tok->next;
        if (equal(tok, "when"))
        {
            node->else_branch = when_stmt(arena, &tok, tok);
        }
        else
        {
            node->else_branch = compound_stmt(arena, &tok, tok);
        }
    }

    *rest = tok;
    parse_depth_leave();
    return node;
}

// while_stmt = "while" expr compound_stmt
static Node *while_stmt(Arena *arena, Token **rest, Token *tok)
{
    Span start_sp = tok_span(tok);
    tok           = expect_punct(tok, "while");

    Node *node = new_node(arena, ND_WHILE);
    node->span = start_sp;
    node->cond = expr_no_struct(arena, &tok, tok);
    node->body = compound_stmt(arena, &tok, tok);

    *rest = tok;
    return node;
}

// loop_stmt = "loop" compound_stmt
static Node *loop_stmt(Arena *arena, Token **rest, Token *tok)
{
    Span start_sp = tok_span(tok);
    tok           = expect_punct(tok, "loop");

    Node *node = new_node(arena, ND_LOOP);
    node->span = start_sp;
    node->body = compound_stmt(arena, &tok, tok);

    *rest = tok;
    return node;
}

// Parses an assignment or expression without consuming a trailing ';'.
static Node *assign_or_expr(Arena *arena, Token **rest, Token *tok)
{
    Node    *lhs = expr(arena, &tok, tok);
    AssignOp op  = ASSIGN_PLAIN;
    if (match_assign_op(tok, &op))
    {
        tok             = tok->next;
        Node *rhs       = expr(arena, &tok, tok);
        Node *node      = new_node(arena, ND_ASSIGN);
        node->assign_op = op;
        node->lhs       = lhs;
        node->rhs       = rhs;
        node->span      = span_join(lhs->span, rhs->span);
        *rest           = tok;
        return node;
    }

    *rest = tok;
    return new_unary(arena, ND_EXPR_STMT, lhs);
}

// for_stmt = "for" expr (".." | "..=") expr "->" ident compound_stmt
//          | "for" (var_decl | assign_or_expr ";"? | ";") expr? ";"
//            assign_or_expr? compound_stmt
static Node *for_stmt(Arena *arena, Token **rest, Token *tok)
{
    Span start_sp = tok_span(tok);
    tok           = expect_punct(tok, "for");

    Node *init_node = nullptr;

    if (equal(tok, ";"))
    {
        tok = tok->next;
    }
    else if (equal(tok, "let") || equal(tok, "mut") || equal(tok, "const"))
    {
        init_node = var_decl(arena, &tok, tok);
    }
    else
    {
        Node *first = expr(arena, &tok, tok);

        if (equal(tok, "->"))
        {
            tok            = tok->next;
            Token *cap_tok = tok;
            Str    cap     = consume_ident(&tok, tok);

            Node *node       = new_node(arena, ND_FOR_EACH);
            node->lhs        = first;
            node->name       = cap;
            node->annot_span = tok_span(cap_tok);
            node->span       = span_join(start_sp, node->annot_span);
            node->body       = compound_stmt(arena, &tok, tok);

            *rest = tok;
            return node;
        }

        if (equal(tok, "..") || equal(tok, "..="))
        {
            bool is_inc = equal(tok, "..=");
            tok         = tok->next;

            Node *hi       = expr(arena, &tok, tok);
            tok            = expect_punct(tok, "->");
            Token *cap_tok = tok;
            Str    cap     = consume_ident(&tok, tok);

            Node *node         = new_node(arena, ND_FOR_RANGE);
            node->lhs          = first;
            node->rhs          = hi;
            node->is_inclusive = is_inc;
            node->name         = cap;
            node->annot_span   = tok_span(cap_tok);
            node->span         = span_join(start_sp, node->annot_span);
            node->body         = compound_stmt(arena, &tok, tok);

            *rest = tok;
            return node;
        }

        AssignOp op = ASSIGN_PLAIN;
        if (match_assign_op(tok, &op))
        {
            tok             = tok->next;
            Node *rhs       = expr(arena, &tok, tok);
            Node *asgn      = new_node(arena, ND_ASSIGN);
            asgn->assign_op = op;
            asgn->lhs       = first;
            asgn->rhs       = rhs;
            asgn->span      = span_join(first->span, rhs->span);
            init_node       = asgn;
        }
        else
        {
            init_node = new_unary(arena, ND_EXPR_STMT, first);
        }

        tok = expect_punct(tok, ";");
    }

    Node *node = new_node(arena, ND_FOR);
    node->span = start_sp;
    node->init = init_node;

    if (!equal(tok, ";"))
    {
        node->cond = expr(arena, &tok, tok);
    }
    tok = expect_punct(tok, ";");

    if (!equal(tok, "{"))
    {
        bool saved      = g_no_struct_lit;
        g_no_struct_lit = true;
        node->step      = assign_or_expr(arena, &tok, tok);
        g_no_struct_lit = saved;
    }

    node->body = compound_stmt(arena, &tok, tok);
    *rest      = tok;
    return node;
}

// switch_stmt = "switch" expr "{" switch_arm* "}"
// switch_arm  = ("else" | expr ("," expr)*) "=>" (compound_stmt | stmt)
static Node *switch_stmt(Arena *arena, Token **rest, Token *tok)
{
    Span start_sp = tok_span(tok);
    tok           = expect_punct(tok, "switch");

    Node *node = new_node(arena, ND_SWITCH);
    node->span = start_sp;
    node->cond = expr_no_struct(arena, &tok, tok);

    tok = expect_punct(tok, "{");

    Node  head = {};
    Node *cur  = &head;

    while (!equal(tok, "}"))
    {
        if (tok->kind == TK_MOD_DOC)
        {
            tok = reject_misplaced_mod_docs(tok);
            continue;
        }
        if (tok->kind == TK_EOF)
        {
            diag_error(
                DIAG_PARSE,
                tok_span(tok),
                "expected '}' before end of file"
            );
        }
        reject_doc_on_tok(
            tok,
            "doc comment ('///') is not allowed on statements",
            "use '//' for comments inside procedures, or attach '///' to a "
            "declaration"
        );

        Node *arm = new_node(arena, ND_CASE);
        arm->span = tok_span(tok);

        if (equal(tok, "else"))
        {
            arm->is_default = true;
            tok             = tok->next;
        }
        else
        {
            Node  vhead = {};
            Node *vcur  = &vhead;
            for (;;)
            {
                vcur = vcur->next = expr(arena, &tok, tok);
                if (!equal(tok, ","))
                {
                    break;
                }
                tok = tok->next;
            }
            arm->args = vhead.next;
        }

        tok = expect_punct(tok, "=>");

        if (equal(tok, "{"))
        {
            arm->body = compound_stmt(arena, &tok, tok);
        }
        else
        {
            arm->body = stmt(arena, &tok, tok);
        }

        cur = cur->next = arm;
    }

    if (equal(tok, "}"))
    {
        reject_doc_on_tok(
            tok,
            "dangling doc comment ('///') is not attached to any declaration",
            "attach '///' directly above a declaration, or use '//' for a "
            "regular comment"
        );
    }

    node->body = head.next;
    *rest      = tok->next;
    return node;
}

// stmt = "{" stmt* "}"
//      | "if" expr compound_stmt ("else" (if_stmt | compound_stmt))?
//      | "while" expr compound_stmt
//      | "loop" compound_stmt
//      | "for" ...
//      | "switch" expr "{" switch_arm* "}"
//      | "break" ";"
//      | "continue" ";"
//      | "return" expr? ";"
//      | ("let" | "mut" | "const") ident (":" ident)? "=" expr ";"
//      | expr assign_op expr ";"
//      | expr ";"
static Node *stmt_inner(Arena *arena, Token **rest, Token *tok)
{
    if (equal(tok, "{"))
    {
        return compound_stmt(arena, rest, tok);
    }

    if (equal(tok, "if"))
    {
        return if_stmt(arena, rest, tok);
    }

    if (equal(tok, "when"))
    {
        return when_stmt(arena, rest, tok);
    }

    if (equal(tok, "while"))
    {
        return while_stmt(arena, rest, tok);
    }

    if (equal(tok, "loop"))
    {
        return loop_stmt(arena, rest, tok);
    }

    if (equal(tok, "for"))
    {
        return for_stmt(arena, rest, tok);
    }

    if (equal(tok, "switch"))
    {
        return switch_stmt(arena, rest, tok);
    }

    if (equal(tok, "break"))
    {
        Node *node = new_node(arena, ND_BREAK);
        node->span = tok_span(tok);
        *rest      = expect_punct(tok->next, ";");
        return node;
    }

    if (equal(tok, "continue"))
    {
        Node *node = new_node(arena, ND_CONTINUE);
        node->span = tok_span(tok);
        *rest      = expect_punct(tok->next, ";");
        return node;
    }

    if (equal(tok, "defer"))
    {
        Node *node = new_node(arena, ND_DEFER);
        node->span = tok_span(tok);
        tok        = tok->next;
        if (equal(tok, "{"))
        {
            node->body = compound_stmt(arena, rest, tok);
        }
        else
        {
            node->body = stmt(arena, rest, tok);
        }
        return node;
    }

    if (equal(tok, "errdefer"))
    {
        Node *node = new_node(arena, ND_ERRDEFER);
        node->span = tok_span(tok);
        tok        = tok->next;

        if (equal(tok, "->"))
        {
            tok              = tok->next;
            node->annot_span = tok_span(tok);
            node->name       = consume_ident(&tok, tok);
        }

        if (equal(tok, "{"))
        {
            node->body = compound_stmt(arena, rest, tok);
        }
        else
        {
            node->body = stmt(arena, rest, tok);
        }
        return node;
    }

    if (equal(tok, "return"))
    {
        Span  ret_sp = tok_span(tok);
        Node *node   = new_node(arena, ND_RETURN);
        node->span   = ret_sp;
        tok          = tok->next;

        if (equal(tok, ";"))
        {
            node->lhs = nullptr;
            *rest     = tok->next;
            return node;
        }

        node->lhs = expr(arena, &tok, tok);
        if (!equal(tok, ";"))
        {
            char found_buf[64] = {};
            if (tok->kind == TK_EOF)
            {
                (void)snprintf(found_buf, sizeof(found_buf), "end of file");
            }
            else
            {
                (void)snprintf(
                    found_buf,
                    sizeof(found_buf),
                    "'%.*s'",
                    tok->len,
                    tok->loc
                );
            }

            Diag d = {
                .stage         = DIAG_PARSE,
                .primary       = tok_span(tok),
                .primary_msg   = "expected ';' after return expression",
                .secondary     = ret_sp,
                .secondary_msg = "while parsing this 'return' statement",
                .found         = found_buf,
                .expected      = "';'",
            };
            diag_emit(&d);
        }
        *rest = tok->next;
        return node;
    }

    if (equal(tok, "let") || equal(tok, "mut") || equal(tok, "const"))
    {
        return var_decl(arena, rest, tok);
    }

    if (tok->kind == TK_IDENT && equal(tok, "var") &&
        tok->next->kind == TK_IDENT)
    {
        Diag d = {
            .stage       = DIAG_PARSE,
            .title       = "'var' is not a Tinoc keyword",
            .primary     = tok_span(tok),
            .primary_msg = "unexpected 'var'",
            .expected    = "'let', 'mut', or 'const'",
            .help        = "use 'mut' for mutable variables or 'let' for "
                           "immutable bindings",
        };
        diag_emit(&d);
    }

    Node    *lhs = expr(arena, &tok, tok);
    AssignOp op  = ASSIGN_PLAIN;
    if (match_assign_op(tok, &op))
    {
        tok             = tok->next;
        Node *rhs       = expr(arena, &tok, tok);
        Node *node      = new_node(arena, ND_ASSIGN);
        node->assign_op = op;
        node->lhs       = lhs;
        node->rhs       = rhs;
        node->span      = span_join(lhs->span, rhs->span);
        *rest           = expect_punct(tok, ";");
        return node;
    }

    Node *node = new_unary(arena, ND_EXPR_STMT, lhs);
    *rest      = expect_punct(tok, ";");
    return node;
}

static Node *stmt(Arena *arena, Token **rest, Token *tok)
{
    parse_depth_enter(tok);
    Node *node = stmt_inner(arena, rest, tok);
    parse_depth_leave();
    return node;
}

// expr = log_or
static Node *catch_expr(Arena *arena, Token **rest, Token *tok)
{
    Node *node = log_or(arena, &tok, tok);

    if (equal(tok, "catch"))
    {
        Span catch_sp = tok_span(tok);
        tok           = tok->next;

        Str  cap_name = STR_EMPTY;
        Span cap_sp   = {};
        if (equal(tok, "->"))
        {
            tok      = tok->next;
            cap_sp   = tok_span(tok);
            cap_name = consume_ident(&tok, tok);
        }

        Node *rhs = nullptr;
        if (equal(tok, "{"))
        {
            rhs = compound_stmt(arena, &tok, tok);
        }
        else
        {
            parse_depth_enter(tok);
            rhs = catch_expr(arena, &tok, tok);
            parse_depth_leave();
        }

        Node *c       = new_binary(arena, ND_CATCH, node, rhs);
        c->name       = cap_name;
        c->annot_span = cap_sp;
        c->span = span_join(node->span, rhs != nullptr ? rhs->span : catch_sp);
        *rest   = tok;
        return c;
    }

    *rest = tok;
    return node;
}

static Node *expr(Arena *arena, Token **rest, Token *tok)
{
    parse_depth_enter(tok);
    Node *node = catch_expr(arena, rest, tok);
    parse_depth_leave();
    return node;
}

// log_or = log_and ("or" log_and)*
static Node *log_or(Arena *arena, Token **rest, Token *tok)
{
    Node *node = log_and(arena, &tok, tok);

    for (;;)
    {
        if (equal(tok, "or"))
        {
            node = new_binary(
                arena,
                ND_LOGOR,
                node,
                log_and(arena, &tok, tok->next)
            );
            continue;
        }

        if (equal(tok, "||"))
        {
            Diag d = {
                .stage       = DIAG_PARSE,
                .title       = "invalid logical operator '||'",
                .primary     = tok_span(tok),
                .primary_msg = "use 'or' instead of '||'",
                .found       = "'||'",
                .expected    = "'or'",
                .help        = "Tinoc uses keyword 'or' for logical OR",
            };
            diag_emit(&d);
        }

        *rest = tok;
        return node;
    }
}

// log_and = equality ("and" equality)*
static Node *log_and(Arena *arena, Token **rest, Token *tok)
{
    Node *node = equality(arena, &tok, tok);

    for (;;)
    {
        if (equal(tok, "and"))
        {
            node = new_binary(
                arena,
                ND_LOGAND,
                node,
                equality(arena, &tok, tok->next)
            );
            continue;
        }

        if (equal(tok, "&&"))
        {
            Diag d = {
                .stage       = DIAG_PARSE,
                .title       = "invalid logical operator '&&'",
                .primary     = tok_span(tok),
                .primary_msg = "use 'and' instead of '&&'",
                .found       = "'&&'",
                .expected    = "'and'",
                .help        = "Tinoc uses keyword 'and' for logical AND",
            };
            diag_emit(&d);
        }

        *rest = tok;
        return node;
    }
}

// equality = relational ("==" relational | "!=" relational)*
static Node *equality(Arena *arena, Token **rest, Token *tok)
{
    Node *node = relational(arena, &tok, tok);

    for (;;)
    {
        if (equal(tok, "=="))
        {
            node = new_binary(
                arena,
                ND_EQ,
                node,
                relational(arena, &tok, tok->next)
            );
            continue;
        }

        if (equal(tok, "!="))
        {
            node = new_binary(
                arena,
                ND_NE,
                node,
                relational(arena, &tok, tok->next)
            );
            continue;
        }

        *rest = tok;
        return node;
    }
}

// relational = bit_or ("<" bit_or | "<=" bit_or | ">" bit_or | ">=" bit_or)*
static Node *relational(Arena *arena, Token **rest, Token *tok)
{
    Node *node = bit_or(arena, &tok, tok);

    for (;;)
    {
        if (equal(tok, "<"))
        {
            node =
                new_binary(arena, ND_LT, node, bit_or(arena, &tok, tok->next));
            continue;
        }

        if (equal(tok, "<="))
        {
            node =
                new_binary(arena, ND_LE, node, bit_or(arena, &tok, tok->next));
            continue;
        }

        if (equal(tok, ">"))
        {
            node =
                new_binary(arena, ND_GT, node, bit_or(arena, &tok, tok->next));
            continue;
        }

        if (equal(tok, ">="))
        {
            node =
                new_binary(arena, ND_GE, node, bit_or(arena, &tok, tok->next));
            continue;
        }

        *rest = tok;
        return node;
    }
}

// bit_or = bit_xor ("|" bit_xor)*
static Node *bit_or(Arena *arena, Token **rest, Token *tok)
{
    Node *node = bit_xor(arena, &tok, tok);

    for (;;)
    {
        if (equal(tok, "|"))
        {
            node = new_binary(
                arena,
                ND_BITOR,
                node,
                bit_xor(arena, &tok, tok->next)
            );
            continue;
        }

        *rest = tok;
        return node;
    }
}

// bit_xor = bit_and ("^" bit_and)*
static Node *bit_xor(Arena *arena, Token **rest, Token *tok)
{
    Node *node = bit_and(arena, &tok, tok);

    for (;;)
    {
        if (equal(tok, "^"))
        {
            node = new_binary(
                arena,
                ND_BITXOR,
                node,
                bit_and(arena, &tok, tok->next)
            );
            continue;
        }

        *rest = tok;
        return node;
    }
}

// bit_and = shift ("&" shift)*
static Node *bit_and(Arena *arena, Token **rest, Token *tok)
{
    Node *node = shift(arena, &tok, tok);

    for (;;)
    {
        if (equal(tok, "&"))
        {
            node = new_binary(
                arena,
                ND_BITAND,
                node,
                shift(arena, &tok, tok->next)
            );
            continue;
        }

        *rest = tok;
        return node;
    }
}

// shift = add ("<<" add | ">>" add)*
static Node *shift(Arena *arena, Token **rest, Token *tok)
{
    Node *node = add(arena, &tok, tok);

    for (;;)
    {
        if (equal(tok, "<<"))
        {
            node = new_binary(arena, ND_SHL, node, add(arena, &tok, tok->next));
            continue;
        }

        if (equal(tok, ">>"))
        {
            node = new_binary(arena, ND_SHR, node, add(arena, &tok, tok->next));
            continue;
        }

        *rest = tok;
        return node;
    }
}

// add = mul ("+" mul | "-" mul)*
static Node *add(Arena *arena, Token **rest, Token *tok)
{
    Node *node = mul(arena, &tok, tok);

    for (;;)
    {
        if (equal(tok, "+"))
        {
            node = new_binary(arena, ND_ADD, node, mul(arena, &tok, tok->next));
            continue;
        }

        if (equal(tok, "++"))
        {
            node = new_binary(
                arena,
                ND_STR_CONCAT,
                node,
                mul(arena, &tok, tok->next)
            );
            continue;
        }

        if (equal(tok, "-"))
        {
            node = new_binary(arena, ND_SUB, node, mul(arena, &tok, tok->next));
            continue;
        }

        *rest = tok;
        return node;
    }
}

// mul = unary ("*" unary | "/" unary | "%" unary)*
static Node *mul(Arena *arena, Token **rest, Token *tok)
{
    Node *node = unary(arena, &tok, tok);

    for (;;)
    {
        if (equal(tok, "*"))
        {
            node =
                new_binary(arena, ND_MUL, node, unary(arena, &tok, tok->next));
            continue;
        }

        if (equal(tok, "/"))
        {
            node =
                new_binary(arena, ND_DIV, node, unary(arena, &tok, tok->next));
            continue;
        }

        if (equal(tok, "%"))
        {
            node =
                new_binary(arena, ND_MOD, node, unary(arena, &tok, tok->next));
            continue;
        }

        *rest = tok;
        return node;
    }
}

// unary = ("+" | "-" | "!" | "~") unary
//       | "&" "raw"? "mut"? unary
//       | postfix
static Node *unary_inner(Arena *arena, Token **rest, Token *tok)
{
    if (equal(tok, "try"))
    {
        Span  sp      = tok_span(tok);
        Node *operand = unary(arena, rest, tok->next);
        Node *node    = new_unary(arena, ND_TRY, operand);
        node->span    = span_join(sp, operand->span);
        return node;
    }

    if (equal(tok, "&"))
    {
        Span start_sp = tok_span(tok);
        tok           = tok->next;

        // Contextual `raw` keyword after `&` (preserves `&raw` when `raw` is a
        // variable followed by a terminator like `;`, `)`, `,`).
        bool is_raw = false;
        if (tok->kind == TK_IDENT && equal(tok, "raw") &&
            (equal(tok->next, "mut") || tok->next->kind == TK_IDENT ||
             equal(tok->next, "(") || equal(tok->next, "@")))
        {
            is_raw = true;
            tok    = tok->next;
        }

        bool is_mut = false;
        if (equal(tok, "mut"))
        {
            is_mut = true;
            tok    = tok->next;
        }

        Node *operand = unary(arena, rest, tok);
        Node *node    = new_unary(arena, ND_ADDR, operand);
        node->is_raw  = is_raw;
        node->is_mut  = is_mut;
        node->span    = span_join(start_sp, operand->span);
        return node;
    }

    if (equal(tok, "+"))
    {
        Span  sp   = tok_span(tok);
        Node *node = new_unary(arena, ND_POS, unary(arena, rest, tok->next));
        node->span = span_join(sp, node->lhs->span);
        return node;
    }

    if (equal(tok, "-"))
    {
        Span  sp   = tok_span(tok);
        Node *node = new_unary(arena, ND_NEG, unary(arena, rest, tok->next));
        node->span = span_join(sp, node->lhs->span);
        return node;
    }

    if (equal(tok, "!"))
    {
        Span  sp   = tok_span(tok);
        Node *node = new_unary(arena, ND_NOT, unary(arena, rest, tok->next));
        node->span = span_join(sp, node->lhs->span);
        return node;
    }

    if (equal(tok, "~"))
    {
        Span  sp   = tok_span(tok);
        Node *node = new_unary(arena, ND_BITNOT, unary(arena, rest, tok->next));
        node->span = span_join(sp, node->lhs->span);
        return node;
    }

    return postfix(arena, rest, tok);
}

static Node *unary(Arena *arena, Token **rest, Token *tok)
{
    parse_depth_enter(tok);
    Node *node = unary_inner(arena, rest, tok);
    parse_depth_leave();
    return node;
}

// postfix = primary (".*" | ".&" | "." ident | "(" (expr ("," expr)*)? ")")*
static bool looks_like_type_only_arg(const Token *tok)
{
    if (tok == nullptr || tok->kind == TK_EOF)
    {
        return false;
    }
    if (equal(tok, "*") || equal(tok, "proc") || equal(tok, "&&"))
    {
        return true;
    }
    if (equal(tok, "&"))
    {
        const Token *next = tok->next;
        if (equal(next, "mut"))
        {
            next = next->next;
        }
        return looks_like_type_only_arg(next);
    }
    if (equal(tok, "["))
    {
        if (equal(tok->next, "*"))
        {
            return true;
        }
        if (equal(tok->next, "]"))
        {
            const Token *after = tok->next->next;
            return !equal(after, ",") && !equal(after, ")");
        }
        // Check for fixed-size array type `[N]T`: balanced `[...]` with no
        // top-level `,` or `;`, followed by a type start.
        const Token *p     = tok->next;
        u32          depth = 1;
        while (p != nullptr && p->kind != TK_EOF && depth > 0)
        {
            if (equal(p, "[") || equal(p, "("))
            {
                depth++;
            }
            else if (equal(p, "]") || equal(p, ")"))
            {
                depth--;
                if (depth == 0)
                {
                    if (!equal(p, "]"))
                    {
                        return false;
                    }
                    p = p->next;
                    break;
                }
            }
            else if (depth == 1 && (equal(p, ",") || equal(p, ";")))
            {
                return false;
            }
            p = p->next;
        }
        if (depth != 0 || p == nullptr || p->kind == TK_EOF)
        {
            return false;
        }
        if (p->kind == TK_IDENT || equal(p, "$") || equal(p, "*") ||
            equal(p, "&") || equal(p, "&&") || equal(p, "proc"))
        {
            return true;
        }
        if (equal(p, "["))
        {
            return looks_like_type_only_arg(p);
        }
        return false;
    }
    // Check for error union type `E!T` (where `!` is never binary in Tinoc).
    if (tok->kind == TK_IDENT)
    {
        const Token *p = tok->next;
        while (equal(p, ".") && p->next != nullptr && p->next->kind == TK_IDENT)
        {
            p = p->next->next;
        }
        if (equal(p, "!"))
        {
            return true;
        }
    }
    return false;
}

static Node *postfix(Arena *arena, Token **rest, Token *tok)
{
    Node *node = primary(arena, &tok, tok);

    for (;;)
    {
        if (equal(tok, ".*"))
        {
            Span op_sp = tok_span(tok);
            tok        = tok->next;

            Node *d = new_unary(arena, ND_DEREF_PTR, node);
            d->span = span_join(node->span, op_sp);
            node    = d;
            continue;
        }

        if (equal(tok, ".&"))
        {
            Span op_sp = tok_span(tok);
            tok        = tok->next;

            Node *d = new_unary(arena, ND_DEREF_REF, node);
            d->span = span_join(node->span, op_sp);
            node    = d;
            continue;
        }

        if (equal(tok, "."))
        {
            tok             = tok->next;
            Token *fld_tok  = tok;
            Str    fld_name = consume_ident(&tok, tok);

            Node *fld = new_node(arena, ND_FIELD);
            fld->lhs  = node;
            fld->name = fld_name;
            fld->span = span_join(node->span, tok_span(fld_tok));
            node      = fld;
            continue;
        }

        if (equal(tok, "("))
        {
            tok = tok->next;

            Node  head = {};
            Node *cur  = &head;

            if (!equal(tok, ")"))
            {
                for (;;)
                {
                    if (equal(tok, "..."))
                    {
                        Span sp     = tok_span(tok);
                        tok         = tok->next;
                        Node *inner = expr(arena, &tok, tok);
                        Node *spr   = new_node(arena, ND_PACK_SPREAD);
                        spr->lhs    = inner;
                        spr->span   = span_join(sp, inner->span);
                        cur = cur->next = spr;
                    }
                    else if (looks_like_type_only_arg(tok))
                    {
                        TypeExpr *arg_te = parse_type_expr(arena, &tok, tok);
                        Node     *ta     = new_node(arena, ND_TYPE_ARG);
                        ta->type_expr    = arg_te;
                        ta->span         = arg_te->span;
                        cur = cur->next = ta;
                    }
                    else
                    {
                        cur = cur->next = expr(arena, &tok, tok);
                    }

                    if (!equal(tok, ","))
                    {
                        break;
                    }
                    tok = tok->next;
                }
            }

            Span close_sp = tok_span(tok);
            tok           = expect_punct(tok, ")");

            Node *call = new_node(arena, ND_CALL);
            call->lhs  = node;
            call->args = head.next;
            call->span = span_join(node->span, close_sp);
            node       = call;
            continue;
        }

        if (equal(tok, "["))
        {
            tok             = tok->next;
            bool saved      = g_no_struct_lit;
            g_no_struct_lit = false;

            if (equal(tok, ".."))
            {
                tok      = tok->next;
                Node *hi = nullptr;
                if (!equal(tok, "]"))
                {
                    hi = expr(arena, &tok, tok);
                }
                g_no_struct_lit = saved;

                Span close_sp = tok_span(tok);
                tok           = expect_punct(tok, "]");

                Node *sl = new_node(arena, ND_SLICE);
                sl->lhs  = node;
                sl->init = nullptr;
                sl->rhs  = hi;
                sl->span = span_join(node->span, close_sp);
                node     = sl;
                continue;
            }

            Node *first = expr(arena, &tok, tok);

            if (equal(tok, ".."))
            {
                tok      = tok->next;
                Node *hi = nullptr;
                if (!equal(tok, "]"))
                {
                    hi = expr(arena, &tok, tok);
                }
                g_no_struct_lit = saved;

                Span close_sp = tok_span(tok);
                tok           = expect_punct(tok, "]");

                Node *sl = new_node(arena, ND_SLICE);
                sl->lhs  = node;
                sl->init = first;
                sl->rhs  = hi;
                sl->span = span_join(node->span, close_sp);
                node     = sl;
                continue;
            }

            g_no_struct_lit = saved;
            Span close_sp   = tok_span(tok);
            tok             = expect_punct(tok, "]");

            Node *ix = new_node(arena, ND_INDEX);
            ix->lhs  = node;
            ix->rhs  = first;
            ix->span = span_join(node->span, close_sp);
            node     = ix;
            continue;
        }

        *rest = tok;
        return node;
    }
}

// builtin_expr = "@" ident "(" (type ("," expr)* | expr ("," expr)*) ")"
static Node *builtin_expr(Arena *arena, Token **rest, Token *tok)
{
    static const struct
    {
        const char *name;
        BuiltinKind kind;
        bool        has_type_arg;
        u32         expr_args;
    } BUILTINS[] = {
        { "cast", BLT_CAST, true, 1 },
        { "bit_cast", BLT_BIT_CAST, true, 1 },
        { "size_of", BLT_SIZE_OF, true, 0 },
        { "align_of", BLT_ALIGN_OF, true, 0 },
        { "min", BLT_MIN, false, 2 },
        { "max", BLT_MAX, false, 2 },
        { "clamp", BLT_CLAMP, false, 3 },
        { "abs", BLT_ABS, false, 1 },
        { "assert", BLT_ASSERT, false, 1 },
        { "assert_eq", BLT_ASSERT_EQ, false, 2 },
        { "error_name", BLT_ERROR_NAME, false, 1 },
        { "va_start", BLT_VA_START, false, 1 },
        { "va_arg", BLT_VA_ARG, true, 1 },
        { "va_end", BLT_VA_END, false, 1 },
        { "va_copy", BLT_VA_COPY, false, 2 },
        { "compile_error", BLT_COMPILE_ERROR, false, 1 },
        { "is_int", BLT_IS_INT, true, 0 },
        { "is_float", BLT_IS_FLOAT, true, 0 },
        { "is_signed", BLT_IS_SIGNED, true, 0 },
        { "is_unsigned", BLT_IS_UNSIGNED, true, 0 },
        { "is_bool", BLT_IS_BOOL, true, 0 },
        { "is_pointer", BLT_IS_POINTER, true, 0 },
        { "is_ref", BLT_IS_REF, true, 0 },
        { "is_slice", BLT_IS_SLICE, true, 0 },
        { "is_array", BLT_IS_ARRAY, true, 0 },
        { "is_struct", BLT_IS_STRUCT, true, 0 },
        { "is_union", BLT_IS_UNION, true, 0 },
        { "is_enum", BLT_IS_ENUM, true, 0 },
        { "is_fn", BLT_IS_FN, true, 0 },
        { "is_void", BLT_IS_VOID, true, 0 },
        { "has_field", BLT_HAS_FIELD, true, 1 },
        { "has_decl", BLT_HAS_DECL, true, 1 },
        { "offset_of", BLT_OFFSET_OF, true, 1 },
        { "type_of", BLT_TYPE_OF, false, 1 },
        { "compile_warn", BLT_COMPILE_WARN, false, 1 },
        { "type_name", BLT_TYPE_NAME, true, 0 },
        { "fields_of", BLT_FIELDS_OF, true, 0 },
        { "field", BLT_FIELD, false, 2 },
        { "enum_name", BLT_ENUM_NAME, false, 1 },
        { "has_feature", BLT_HAS_FEATURE, false, 1 },
        { "target_os", BLT_TARGET_OS, false, 0 },
        { "target_arch", BLT_TARGET_ARCH, false, 0 },
        { "target_pointer_width", BLT_TARGET_PTR_WIDTH, false, 0 },
        { "target_endian", BLT_TARGET_ENDIAN, false, 0 },
        { "build_profile", BLT_BUILD_PROFILE, false, 0 },
    };

    Span start_sp   = tok_span(tok);
    tok             = tok->next; // consume '@'
    Token *name_tok = tok;
    Str    name     = consume_ident(&tok, tok);

    usize match_idx = sizeof(BUILTINS) / sizeof(BUILTINS[0]);
    for (usize i = 0; i < sizeof(BUILTINS) / sizeof(BUILTINS[0]); i++)
    {
        if (str_eq_cstr(name, BUILTINS[i].name))
        {
            match_idx = i;
            break;
        }
    }

    if (match_idx == sizeof(BUILTINS) / sizeof(BUILTINS[0]))
    {
        static const char *const BLT_NAMES[] = {
            "cast",
            "bit_cast",
            "size_of",
            "align_of",
            "min",
            "max",
            "clamp",
            "abs",
            "assert",
            "assert_eq",
            "error_name",
            "va_start",
            "va_arg",
            "va_end",
            "va_copy",
            "compile_error",
            "is_int",
            "is_float",
            "is_signed",
            "is_unsigned",
            "is_bool",
            "is_pointer",
            "is_ref",
            "is_slice",
            "is_array",
            "is_struct",
            "is_union",
            "is_enum",
            "has_field",
            "type_name",
            "fields_of",
            "field",
            "enum_name",
            "has_feature",
            "target_os",
            "target_arch",
            "target_pointer_width",
            "target_endian",
            "build_profile",
        };

        char found_buf[64] = {};
        char title_buf[96] = {};
        char help_buf[96]  = {};
        (void)snprintf(
            found_buf,
            sizeof(found_buf),
            "@%.*s",
            name_tok->len,
            name_tok->loc
        );
        (void)snprintf(
            title_buf,
            sizeof(title_buf),
            "unknown prelude builtin '%s'",
            found_buf
        );

        const char *closest = diag_find_closest_cstr(
            name,
            BLT_NAMES,
            sizeof(BLT_NAMES) / sizeof(BLT_NAMES[0]),
            2
        );
        if (closest != nullptr)
        {
            (void)snprintf(
                help_buf,
                sizeof(help_buf),
                "did you mean '@%s'?",
                closest
            );
        }

        Diag d = {
            .stage       = DIAG_PARSE,
            .title       = title_buf,
            .primary     = span_join(start_sp, tok_span(name_tok)),
            .primary_msg = "not a recognized prelude",
            .found       = found_buf,
            .expected    = "@cast, @bit_cast, @size_of, @align_of, @min, "
                           "@max, @clamp, @abs, @assert, or @error_name",
            .help        = closest != nullptr ? help_buf : nullptr,
        };
        diag_emit(&d);
    }

    tok = expect_punct(tok, "(");

    Node *node    = new_node(arena, ND_BUILTIN);
    node->builtin = BUILTINS[match_idx].kind;

    if (BUILTINS[match_idx].has_type_arg)
    {
        node->type_expr  = parse_type_expr(arena, &tok, tok);
        node->annot_span = node->type_expr->span;
        if (BUILTINS[match_idx].expr_args > 0)
        {
            tok = expect_punct(tok, ",");
        }
    }

    Node  head = {};
    Node *cur  = &head;
    for (u32 i = 0; i < BUILTINS[match_idx].expr_args; i++)
    {
        if (i > 0)
        {
            tok = expect_punct(tok, ",");
        }
        cur = cur->next = expr(arena, &tok, tok);
    }

    Span end_sp = tok_span(tok);
    tok         = expect_punct(tok, ")");

    node->args = head.next;
    node->span = span_join(start_sp, end_sp);
    *rest      = tok;
    return node;
}

// Parses `{ (.field = expr (, .field = expr)* ,?)? }` for struct literals.
static Node *parse_struct_lit_fields(
    Arena    *arena,
    Token   **rest,
    Token    *tok,
    TypeExpr *type_expr,
    Span      start_sp
)
{
    tok = expect_punct(tok, "{");

    bool saved      = g_no_struct_lit;
    g_no_struct_lit = false;

    Node  head = {};
    Node *cur  = &head;

    while (!equal(tok, "}"))
    {
        if (tok->kind == TK_EOF)
        {
            diag_error(
                DIAG_PARSE,
                tok_span(tok),
                "expected '}' before end of file"
            );
        }

        Span dot_sp = tok_span(tok);
        tok         = expect_punct(tok, ".");
        Str fname   = consume_ident(&tok, tok);
        tok         = expect_punct(tok, "=");
        Node *val   = expr(arena, &tok, tok);

        Node *fi = new_node(arena, ND_FIELD_INIT);
        fi->name = fname;
        fi->lhs  = val;
        fi->span = span_join(dot_sp, val->span);
        cur = cur->next = fi;

        if (!equal(tok, ","))
        {
            break;
        }
        tok = tok->next;
    }

    g_no_struct_lit = saved;

    Span close_sp = tok_span(tok);
    tok           = expect_punct(tok, "}");

    Node *lit      = new_node(arena, ND_STRUCT_LIT);
    lit->type_expr = type_expr;
    lit->args      = head.next;
    lit->span      = span_join(start_sp, close_sp);
    *rest          = tok;
    return lit;
}

// primary = "@" builtin | "(" expr ")" | ".{" ... "}" | "." ident
//         | num | float | char | str | "true" | "false" | "nullptr"
//         | ident ("{" ... "}")?
static Node *primary(Arena *arena, Token **rest, Token *tok)
{
    if (equal(tok, "@"))
    {
        return builtin_expr(arena, rest, tok);
    }

    if (equal(tok, "("))
    {
        bool saved      = g_no_struct_lit;
        g_no_struct_lit = false;
        Node *node      = expr(arena, &tok, tok->next);
        g_no_struct_lit = saved;
        *rest           = expect_punct(tok, ")");
        return node;
    }

    if (equal(tok, "["))
    {
        Span start_sp   = tok_span(tok);
        tok             = tok->next;
        bool saved      = g_no_struct_lit;
        g_no_struct_lit = false;

        Node  head    = {};
        Node *cur     = &head;
        Node *rep_cnt = nullptr;

        if (!equal(tok, "]"))
        {
            if (tok->kind == TK_EOF)
            {
                diag_error(
                    DIAG_PARSE,
                    tok_span(tok),
                    "expected ']' before end of file"
                );
            }

            Node *first = expr(arena, &tok, tok);
            cur = cur->next = first;

            if (equal(tok, ";"))
            {
                tok     = tok->next;
                rep_cnt = expr(arena, &tok, tok);
            }
            else
            {
                while (equal(tok, ","))
                {
                    tok = tok->next;
                    if (equal(tok, "]"))
                    {
                        break;
                    }
                    if (tok->kind == TK_EOF)
                    {
                        diag_error(
                            DIAG_PARSE,
                            tok_span(tok),
                            "expected ']' before end of file"
                        );
                    }
                    cur = cur->next = expr(arena, &tok, tok);
                }
            }
        }

        g_no_struct_lit = saved;
        Span close_sp   = tok_span(tok);
        tok             = expect_punct(tok, "]");

        Node *arr = new_node(arena, ND_ARRAY_LIT);
        arr->args = head.next;
        arr->rhs  = rep_cnt;
        arr->span = span_join(start_sp, close_sp);
        *rest     = tok;
        return arr;
    }

    if (equal(tok, "."))
    {
        Span dot_sp = tok_span(tok);
        if (equal(tok->next, "{"))
        {
            return parse_struct_lit_fields(
                arena,
                rest,
                tok->next,
                nullptr,
                dot_sp
            );
        }
        if (tok->next->kind == TK_IDENT)
        {
            Token *var_tok = tok->next;
            Node  *node    = new_node(arena, ND_ENUM_LIT);
            node->name     = tok_str(var_tok);
            node->span     = span_join(dot_sp, tok_span(var_tok));
            *rest          = var_tok->next;
            return node;
        }
    }

    if (tok->kind == TK_NUM)
    {
        Node *node = new_num(arena, tok->val);
        node->span = tok_span(tok);
        *rest      = tok->next;
        return node;
    }

    if (tok->kind == TK_FLOAT)
    {
        Node *node = new_float(arena, tok->fval);
        node->span = tok_span(tok);
        *rest      = tok->next;
        return node;
    }

    if (tok->kind == TK_CHAR)
    {
        Node *node = new_char(arena, tok->val);
        node->span = tok_span(tok);
        *rest      = tok->next;
        return node;
    }

    if (tok->kind == TK_STR)
    {
        Node *node = new_str(arena, tok->str);
        node->span = tok_span(tok);
        *rest      = tok->next;
        return node;
    }

    if (equal(tok, "true"))
    {
        Node *node = new_bool(arena, true);
        node->span = tok_span(tok);
        *rest      = tok->next;
        return node;
    }

    if (equal(tok, "false"))
    {
        Node *node = new_bool(arena, false);
        node->span = tok_span(tok);
        *rest      = tok->next;
        return node;
    }

    if (equal(tok, "nullptr"))
    {
        Node *node = new_node(arena, ND_NULL);
        node->span = tok_span(tok);
        *rest      = tok->next;
        return node;
    }

    if (equal(tok, "$"))
    {
        Span start_sp = tok_span(tok);
        tok           = tok->next;
        Token *nm_tok = tok;
        Str    name   = consume_ident(&tok, tok);

        Node *node = new_node(arena, ND_GENERIC_VAL);
        node->name = name;
        node->span = span_join(start_sp, tok_span(nm_tok));
        *rest      = tok;
        return node;
    }

    if (tok->kind == TK_IDENT)
    {
        // Generic struct literal: `Person(str, i32) { ... }` or `ns.Vec(i32) {
        // ... }`
        if (!g_no_struct_lit)
        {
            Token *scan = tok->next;
            while (equal(scan, ".") && scan->next->kind == TK_IDENT)
            {
                scan = scan->next->next;
            }
            if (equal(scan, "("))
            {
                int    depth = 0;
                Token *p     = scan;
                while (p->kind != TK_EOF)
                {
                    if (equal(p, "("))
                    {
                        depth++;
                    }
                    else if (equal(p, ")"))
                    {
                        depth--;
                        if (depth == 0)
                        {
                            p = p->next;
                            break;
                        }
                    }
                    p = p->next;
                }
                if (depth == 0 && equal(p, "{"))
                {
                    Span      start_sp = tok_span(tok);
                    TypeExpr *te       = parse_type_atom(arena, &tok, tok);
                    return parse_struct_lit_fields(
                        arena,
                        rest,
                        tok,
                        te,
                        start_sp
                    );
                }
            }
        }

        if (!g_no_struct_lit && equal(tok->next, "."))
        {
            Token *scan    = tok->next;
            Token *last_id = tok;
            usize  dot_cnt = 0;
            while (equal(scan, ".") && scan->next->kind == TK_IDENT)
            {
                last_id = scan->next;
                scan    = last_id->next;
                dot_cnt++;
            }
            if (dot_cnt > 0 && equal(scan, "{"))
            {
                StrBuilder mb = sb_init(arena);
                Token     *p  = tok;
                for (usize di = 0; di < dot_cnt; di++)
                {
                    if (di > 0)
                    {
                        sb_append_char(&mb, '.');
                    }
                    sb_append_str(&mb, tok_str(p));
                    p = p->next->next;
                }
                Span      sp = span_join(tok_span(tok), tok_span(last_id));
                TypeExpr *te = arena_push_array(arena, TypeExpr, 1);
                te->kind     = TYE_NAME;
                te->mod_name = sb_to_str(&mb, arena);
                te->name     = tok_str(last_id);
                te->span     = sp;
                return parse_struct_lit_fields(arena, rest, scan, te, sp);
            }
        }

        if (!g_no_struct_lit && equal(tok->next, "{"))
        {
            Span      sp = tok_span(tok);
            TypeExpr *te = arena_push_array(arena, TypeExpr, 1);
            te->kind     = TYE_NAME;
            te->name     = tok_str(tok);
            te->span     = sp;
            return parse_struct_lit_fields(arena, rest, tok->next, te, sp);
        }

        Node *node = new_node(arena, ND_IDENT);
        node->name = tok_str(tok);
        node->span = tok_span(tok);
        *rest      = tok->next;
        return node;
    }

    char found_buf[64] = {};
    if (tok->kind == TK_EOF)
    {
        (void)snprintf(found_buf, sizeof(found_buf), "end of file");
    }
    else
    {
        (
            void
        )snprintf(found_buf, sizeof(found_buf), "'%.*s'", tok->len, tok->loc);
    }

    Diag d = {
        .stage       = DIAG_PARSE,
        .primary     = tok_span(tok),
        .primary_msg = "expected an expression",
        .found       = found_buf,
        .expected    = "literal, identifier, or '('",
    };
    diag_emit(&d);
}

// Returns true if `tok` begins a generic associated proc header:
// `Owner($T, $N: usize).method_name(...)`.
static bool is_generic_assoc_proc_head(const Token *tok)
{
    if (tok == nullptr || tok->kind != TK_IDENT || !equal(tok->next, "("))
    {
        return false;
    }
    const Token *p     = tok->next;
    u32          depth = 0;
    while (p != nullptr && p->kind != TK_EOF)
    {
        if (equal(p, "("))
        {
            depth++;
        }
        else if (equal(p, ")"))
        {
            if (depth == 0)
            {
                return false;
            }
            depth--;
            if (depth == 0)
            {
                return equal(p->next, ".");
            }
        }
        p = p->next;
    }
    return false;
}

// proc_def = "proc" ( "(" ident ":" type_expr ")" ident
//                   | ident ( generic_params )? "." ident
//                   | ident ) "(" params? ")" (":" type_expr)? where? block
static Proc *proc_def_ext(
    Arena  *arena,
    Token **rest,
    Token  *tok,
    Tag    *tags,
    bool    is_extern,
    bool    is_header_extern
)
{
    Span proc_sp = tok_span(tok);
    tok          = expect_punct(tok, "proc");

    Proc *fn             = arena_push_array(arena, Proc, 1);
    fn->tags             = tags;
    fn->is_extern        = is_extern;
    fn->is_header_extern = is_header_extern;
    fn->span             = proc_sp;

    Param *recv_param = nullptr;

    if (equal(tok, "("))
    {
        // Receiver proc: `proc (self: TypeExpr) name(...)`
        if (is_extern)
        {
            Diag d = {
                .stage   = DIAG_PARSE,
                .primary = tok_span(tok),
                .primary_msg =
                    "receiver procedures cannot be declared 'extern'",
            };
            diag_emit(&d);
        }

        tok = tok->next;
        tok = reject_misplaced_mod_docs(tok);
        reject_doc_on_tok(
            tok,
            "doc comment ('///') is not allowed on receiver parameter",
            "document the receiver in the procedure's '///' doc comment"
        );

        Span rsp      = tok_span(tok);
        Str  rnm      = consume_ident(&tok, tok);
        tok           = expect_punct(tok, ":");
        TypeExpr *rte = parse_type_expr(arena, &tok, tok);

        if (equal(tok, ","))
        {
            Diag d = {
                .stage   = DIAG_PARSE,
                .primary = tok_span(tok),
                .primary_msg =
                    "receiver list must contain exactly one parameter",
                .help = "put additional parameters after the method name",
            };
            diag_emit(&d);
        }
        tok = expect_punct(tok, ")");

        ReceiverKind rkind = RECV_VAL;
        TypeExpr    *inner = rte;
        if (rte->kind == TYE_REF)
        {
            rkind = rte->is_mut ? RECV_MUT_REF : RECV_REF;
            inner = rte->inner;
        }
        else if (rte->kind == TYE_PTR)
        {
            rkind = rte->is_mut ? RECV_MUT_PTR : RECV_PTR;
            inner = rte->inner;
        }

        if (inner == nullptr ||
            (inner->kind != TYE_NAME && inner->kind != TYE_GENERIC_INST))
        {
            Diag d = {
                .stage       = DIAG_PARSE,
                .primary     = rte->span,
                .primary_msg = "receiver type must be a nominal type "
                               "(T, &T, &mut T, *T, or *mut T)",
            };
            diag_emit(&d);
        }
        if (inner->mod_name.len > 0)
        {
            Diag d = {
                .stage   = DIAG_PARSE,
                .primary = inner->span,
                .primary_msg =
                    "cannot define methods on a qualified/imported type",
                .help =
                    "define receiver procedures in the same module as the type",
            };
            diag_emit(&d);
        }

        recv_param            = arena_push_array(arena, Param, 1);
        recv_param->name      = rnm;
        recv_param->type_expr = rte;
        recv_param->span      = span_join(rsp, rte->span);

        fn->is_assoc   = true;
        fn->recv_kind  = rkind;
        fn->owner_name = inner->name;
        fn->owner_span = inner->span;
        fn->name       = consume_ident(&tok, tok);
    }
    else if (tok->kind == TK_IDENT && equal(tok->next, "."))
    {
        // Non-generic associated proc: `proc Type.name(...)`
        if (is_extern)
        {
            Diag d = {
                .stage   = DIAG_PARSE,
                .primary = tok_span(tok),
                .primary_msg =
                    "associated procedures cannot be declared 'extern'",
            };
            diag_emit(&d);
        }
        Span osp       = tok_span(tok);
        fn->is_assoc   = true;
        fn->recv_kind  = RECV_NONE;
        fn->owner_name = consume_ident(&tok, tok);
        fn->owner_span = osp;
        tok            = expect_punct(tok, ".");
        fn->name       = consume_ident(&tok, tok);
    }
    else if (is_generic_assoc_proc_head(tok))
    {
        // Generic associated proc: `proc Type($T, $N: usize).name(...)`
        if (is_extern)
        {
            Diag d = {
                .stage   = DIAG_PARSE,
                .primary = tok_span(tok),
                .primary_msg =
                    "associated procedures cannot be declared 'extern'",
            };
            diag_emit(&d);
        }
        Span osp             = tok_span(tok);
        fn->is_assoc         = true;
        fn->recv_kind        = RECV_NONE;
        fn->owner_name       = consume_ident(&tok, tok);
        fn->owner_span       = osp;
        fn->owner_gen_params = parse_generic_params(arena, &tok, tok);
        tok                  = expect_punct(tok, ".");
        fn->name             = consume_ident(&tok, tok);
    }
    else
    {
        fn->name = consume_ident(&tok, tok);
    }

    tok = expect_punct(tok, "(");

    Param  phead = {};
    Param *pcur  = &phead;
    if (recv_param != nullptr)
    {
        pcur = pcur->next = recv_param;
    }

    tok = reject_misplaced_mod_docs(tok);
    if (!equal(tok, ")"))
    {
        for (;;)
        {
            tok = reject_misplaced_mod_docs(tok);
            if (equal(tok, ")"))
            {
                break;
            }
            reject_doc_on_tok(
                tok,
                "doc comment ('///') is not allowed on parameters",
                "document parameters in the procedure's '///' doc comment"
            );

            if (equal(tok, "..."))
            {
                fn->is_variadic = true;
                tok             = tok->next;
                break;
            }

            if (equal(tok, "$"))
            {
                Span psp      = tok_span(tok);
                tok           = tok->next;
                Token *nm_tok = tok;
                Str    pnm    = consume_ident(&tok, tok);

                Param *p = arena_push_array(arena, Param, 1);
                p->name  = pnm;
                if (equal(tok, ":"))
                {
                    tok               = tok->next;
                    p->is_const_param = true;
                    p->type_expr      = parse_type_expr(arena, &tok, tok);
                    p->span           = span_join(psp, p->type_expr->span);
                }
                else
                {
                    p->is_type_param = true;
                    p->span          = span_join(psp, tok_span(nm_tok));
                }
                pcur = pcur->next = p;
            }
            else
            {
                Span psp = tok_span(tok);
                Str  pnm = consume_ident(&tok, tok);
                tok      = expect_punct(tok, ":");
                if (equal(tok, "..."))
                {
                    tok            = tok->next;
                    Span dollar_sp = tok_span(tok);
                    tok            = expect_punct(tok, "$");
                    Token *pk_tok  = tok;
                    Str    pk_nm   = consume_ident(&tok, tok);

                    TypeExpr *pte = arena_push_array(arena, TypeExpr, 1);
                    pte->kind     = TYE_GENERIC_PARAM;
                    pte->name     = pk_nm;
                    pte->span     = span_join(dollar_sp, tok_span(pk_tok));

                    Param *p           = arena_push_array(arena, Param, 1);
                    p->name            = pnm;
                    p->type_expr       = pte;
                    p->is_pack         = true;
                    p->span            = span_join(psp, pte->span);
                    fn->has_pack_param = true;
                    pcur = pcur->next = p;
                }
                else
                {
                    TypeExpr *pte = parse_type_expr(arena, &tok, tok);

                    Param *p     = arena_push_array(arena, Param, 1);
                    p->name      = pnm;
                    p->type_expr = pte;
                    p->span      = span_join(psp, pte->span);
                    pcur = pcur->next = p;
                }
            }

            if (!equal(tok, ","))
            {
                break;
            }
            tok = tok->next;
        }
    }

    tok = reject_misplaced_mod_docs(tok);
    reject_doc_on_tok(
        tok,
        "doc comment ('///') is not allowed on parameters",
        "document parameters in the procedure's '///' doc comment"
    );
    tok        = expect_punct(tok, ")");
    fn->params = phead.next;

    Span ret_sp = proc_sp;
    if (equal(tok, ":"))
    {
        tok               = tok->next;
        fn->ret_type_expr = parse_type_expr(arena, &tok, tok);
        ret_sp            = fn->ret_type_expr->span;
    }

    if (!is_extern)
    {
        fn->where_clauses = parse_where_clauses(arena, &tok, tok);
    }

    if (is_extern)
    {
        *rest = expect_punct(tok, ";");
        return fn;
    }

    (void)ret_sp;
    (void)proc_sp;
    fn->body = compound_stmt(arena, &tok, tok);
    *rest    = tok;
    return fn;
}

static Proc *proc_def(Arena *arena, Token **rest, Token *tok, Tag *tags)
{
    return proc_def_ext(arena, rest, tok, tags, false, false);
}

// struct_decl = ("struct" | "union") ident (";" | "{" field* "}")
static StructDecl *struct_decl_ext(
    Arena  *arena,
    Token **rest,
    Token  *tok,
    Tag    *tags,
    bool    is_header_extern
)
{
    Span start_sp = tok_span(tok);
    bool is_union = equal(tok, "union");
    tok           = expect_punct(tok, is_union ? "union" : "struct");

    Token        *name_tok   = tok;
    Str           name       = consume_ident(&tok, tok);
    GenericParam *gen_params = nullptr;
    if (equal(tok, "("))
    {
        gen_params = parse_generic_params(arena, &tok, tok);
    }

    if (!is_union && equal(tok, ";"))
    {
        if (gen_params != nullptr)
        {
            diag_error(
                DIAG_PARSE,
                gen_params->span,
                "opaque struct declarations cannot have generic parameters"
            );
        }
        tok                  = tok->next;
        StructDecl *sd       = arena_push_array(arena, StructDecl, 1);
        sd->tags             = tags;
        sd->is_opaque        = true;
        sd->is_header_extern = is_header_extern;
        sd->name             = name;
        sd->span             = span_join(start_sp, tok_span(name_tok));
        *rest                = tok;
        return sd;
    }

    Node *where_clauses = parse_where_clauses(arena, &tok, tok);
    tok                 = expect_punct(tok, "{");

    FieldDecl  fhead = {};
    FieldDecl *fcur  = &fhead;

    while (!equal(tok, "}"))
    {
        if (tok->kind == TK_MOD_DOC)
        {
            tok = reject_misplaced_mod_docs(tok);
            continue;
        }
        if (tok->kind == TK_EOF)
        {
            diag_error(
                DIAG_PARSE,
                tok_span(tok),
                "expected '}' before end of file"
            );
        }

        Str        fdoc    = tok->doc;
        Span       fdoc_sp = tok->doc_span;
        Visibility fvis    = is_header_extern ? VIS_PUB : VIS_PRIVATE;
        if ((equal(tok, "pub") || equal(tok, "pkg")) &&
            tok->next->kind == TK_IDENT && equal(tok->next->next, ":"))
        {
            fvis = equal(tok, "pub") ? VIS_PUB : VIS_PKG;
            tok  = tok->next;
            if (tok->doc_span.len > 0)
            {
                if (fdoc_sp.len > 0)
                {
                    parse_doc_error(
                        tok->doc_span,
                        "duplicate doc comment ('///') on field",
                        "place a single '///' block above 'pub'/'pkg' rather "
                        "than both before and after it"
                    );
                }
                else
                {
                    fdoc = tok->doc;
                }
            }
        }

        Span fsp      = tok_span(tok);
        Str  fnm      = consume_ident(&tok, tok);
        tok           = expect_punct(tok, ":");
        TypeExpr *fte = parse_type_expr(arena, &tok, tok);
        tok           = expect_punct(tok, ";");

        FieldDecl *f = arena_push_array(arena, FieldDecl, 1);
        f->vis       = fvis;
        f->doc       = fdoc;
        f->name      = fnm;
        f->type_expr = fte;
        f->span      = span_join(fsp, fte->span);
        fcur = fcur->next = f;
    }

    reject_doc_on_tok(
        tok,
        "dangling doc comment ('///') is not attached to any declaration",
        "attach '///' directly above a field, or use '//' for a regular comment"
    );
    tok = expect_punct(tok, "}");

    StructDecl *sd       = arena_push_array(arena, StructDecl, 1);
    sd->tags             = tags;
    sd->is_union         = is_union;
    sd->is_header_extern = is_header_extern;
    sd->name             = name;
    sd->gen_params       = gen_params;
    sd->where_clauses    = where_clauses;
    sd->fields           = fhead.next;
    sd->span             = span_join(start_sp, tok_span(name_tok));
    *rest                = tok;
    return sd;
}

static StructDecl *
struct_decl(Arena *arena, Token **rest, Token *tok, Tag *tags)
{
    return struct_decl_ext(arena, rest, tok, tags, false);
}

// enum_decl = "enum" ident (":" type_expr)?
//             "{" (ident ("=" expr)? ("," ident ("=" expr)?)* ","?)? "}"
static EnumDecl *enum_decl(Arena *arena, Token **rest, Token *tok, Tag *tags)
{
    Span start_sp            = tok_span(tok);
    tok                      = expect_punct(tok, "enum");
    Token        *name_tok   = tok;
    Str           name       = consume_ident(&tok, tok);
    GenericParam *gen_params = nullptr;
    if (equal(tok, "("))
    {
        gen_params = parse_generic_params(arena, &tok, tok);
    }

    bool      is_error = false;
    TypeExpr *backing  = nullptr;
    if (equal(tok, ":"))
    {
        tok = tok->next;
        if (equal(tok, "error"))
        {
            is_error = true;
            tok      = tok->next;
        }
        else
        {
            backing = parse_type_expr(arena, &tok, tok);
        }
    }

    Node *where_clauses = parse_where_clauses(arena, &tok, tok);
    tok                 = expect_punct(tok, "{");

    VariantDecl  vhead = {};
    VariantDecl *vcur  = &vhead;

    while (!equal(tok, "}"))
    {
        if (tok->kind == TK_MOD_DOC)
        {
            tok = reject_misplaced_mod_docs(tok);
            continue;
        }
        if (tok->kind == TK_EOF)
        {
            diag_error(
                DIAG_PARSE,
                tok_span(tok),
                "expected '}' before end of file"
            );
        }

        Str   vdoc = tok->doc;
        Span  vsp  = tok_span(tok);
        Str   vnm  = consume_ident(&tok, tok);
        Node *init = nullptr;
        if (equal(tok, "="))
        {
            tok  = tok->next;
            init = expr(arena, &tok, tok);
        }

        VariantDecl *v = arena_push_array(arena, VariantDecl, 1);
        v->doc         = vdoc;
        v->name        = vnm;
        v->init        = init;
        v->span        = init != nullptr ? span_join(vsp, init->span) : vsp;
        vcur = vcur->next = v;

        if (!equal(tok, ","))
        {
            break;
        }
        tok = tok->next;
    }

    reject_doc_on_tok(
        tok,
        "dangling doc comment ('///') is not attached to any declaration",
        "attach '///' directly above an enum variant, or use '//' for a "
        "regular comment"
    );
    tok = expect_punct(tok, "}");

    EnumDecl *ed      = arena_push_array(arena, EnumDecl, 1);
    ed->tags          = tags;
    ed->name          = name;
    ed->gen_params    = gen_params;
    ed->backing_type  = backing;
    ed->where_clauses = where_clauses;
    ed->is_error      = is_error;
    ed->variants      = vhead.next;
    ed->span          = span_join(start_sp, tok_span(name_tok));
    *rest             = tok;
    return ed;
}

// type_alias_decl = "type" ident "=" type_expr ";"
static TypeAliasDecl *
type_alias_decl(Arena *arena, Token **rest, Token *tok, Tag *tags)
{
    Span start_sp            = tok_span(tok);
    tok                      = expect_punct(tok, "type");
    Str           name       = consume_ident(&tok, tok);
    GenericParam *gen_params = nullptr;
    if (equal(tok, "("))
    {
        gen_params = parse_generic_params(arena, &tok, tok);
    }
    Node *where_clauses = parse_where_clauses(arena, &tok, tok);
    tok                 = expect_punct(tok, "=");
    TypeExpr *target    = parse_type_expr(arena, &tok, tok);
    tok                 = expect_punct(tok, ";");

    TypeAliasDecl *td = arena_push_array(arena, TypeAliasDecl, 1);
    td->tags          = tags;
    td->name          = name;
    td->gen_params    = gen_params;
    td->where_clauses = where_clauses;
    td->target        = target;
    td->span          = span_join(start_sp, target->span);
    *rest             = tok;
    return td;
}

static Str last_dot_segment(Str path)
{
    usize start = 0;
    for (usize i = 0; i < path.len; i++)
    {
        if (path.ptr[i] == '.')
        {
            start = i + 1;
        }
    }
    return str_slice(path, start);
}

// Parses `ident ("." ident)*` into a dot-separated path string.
static Str parse_dotted_ident_path(Arena *arena, Token **rest, Token *tok)
{
    StrBuilder sb  = sb_init(arena);
    Str        seg = consume_ident(&tok, tok);
    sb_append_str(&sb, seg);

    while (equal(tok, "."))
    {
        tok = tok->next;
        seg = consume_ident(&tok, tok);
        sb_append_char(&sb, '.');
        sb_append_str(&sb, seg);
    }

    *rest = tok;
    return sb_to_str(&sb, arena);
}

// Parses the tail of an import entry (`.*`, `as alias`, `: a, b as c`, or
// bare) followed by `;`, producing one ImportDecl.
static ImportDecl *parse_import_tail(
    Arena     *arena,
    Token    **rest,
    Token     *tok,
    Visibility vis,
    u32        rel_depth,
    Str        full_path,
    Span       start_sp
)
{
    ImportDecl *imp = arena_push_array(arena, ImportDecl, 1);
    imp->vis        = vis;
    imp->rel_depth  = rel_depth;
    imp->path       = full_path;
    imp->span       = start_sp;

    if (equal(tok, ".*"))
    {
        imp->kind = IMP_GLOB;
        tok       = tok->next;
    }
    else if (equal(tok, ":"))
    {
        imp->kind = IMP_SELECTIVE;
        tok       = tok->next;

        ImportItem  head = {};
        ImportItem *cur  = &head;

        for (;;)
        {
            Span isp   = tok_span(tok);
            Str  sym   = consume_ident(&tok, tok);
            Str  alias = sym;
            if (tok->kind == TK_IDENT && equal(tok, "as"))
            {
                tok         = tok->next;
                Token *atok = tok;
                alias       = consume_ident(&tok, tok);
                isp         = span_join(isp, tok_span(atok));
            }

            ImportItem *item = arena_push_array(arena, ImportItem, 1);
            item->name       = sym;
            item->alias      = alias;
            item->span       = isp;
            cur = cur->next = item;

            if (!equal(tok, ","))
            {
                break;
            }
            tok = tok->next;
            if (equal(tok, ";"))
            {
                break;
            }
        }
        imp->items = head.next;
    }
    else if (tok->kind == TK_IDENT && equal(tok, "as"))
    {
        imp->kind  = IMP_NAMESPACE;
        tok        = tok->next;
        imp->alias = consume_ident(&tok, tok);
    }
    else
    {
        imp->kind  = IMP_NAMESPACE;
        imp->alias = last_dot_segment(full_path);
    }

    tok   = expect_punct(tok, ";");
    *rest = tok;
    return imp;
}

// Parses a full `import ...` statement (single or grouped `{ ... }` block),
// appending one or more ImportDecl nodes to `*icur_io`.
static Token *parse_import_stmt(
    Arena       *arena,
    Token       *tok,
    Visibility   vis,
    ImportDecl **icur_io
)
{
    Span start_sp = tok_span(tok);
    tok           = expect_punct(tok, "import");

    u32 rel_depth = 0;
    while (equal(tok, ".") || equal(tok, "..") || equal(tok, "..."))
    {
        rel_depth += equal(tok, "...") ? 3U : (equal(tok, "..") ? 2U : 1U);
        tok = tok->next;
    }

    Str base_path = STR_EMPTY;
    if (!(rel_depth > 0 && equal(tok, "{")))
    {
        base_path = parse_dotted_ident_path(arena, &tok, tok);
    }

    if (equal(tok, "{"))
    {
        tok = tok->next;
        while (!equal(tok, "}"))
        {
            if (tok->kind == TK_EOF)
            {
                diag_error(
                    DIAG_PARSE,
                    tok_span(tok),
                    "expected '}' before end of file in import block"
                );
            }

            Span item_sp   = tok_span(tok);
            Str  sub       = parse_dotted_ident_path(arena, &tok, tok);
            Str  full_path = sub;
            if (base_path.len > 0)
            {
                StrBuilder fb = sb_init(arena);
                sb_append_str(&fb, base_path);
                sb_append_char(&fb, '.');
                sb_append_str(&fb, sub);
                full_path = sb_to_str(&fb, arena);
            }

            ImportDecl *imp = parse_import_tail(
                arena,
                &tok,
                tok,
                vis,
                rel_depth,
                full_path,
                item_sp
            );
            *icur_io = (*icur_io)->next = imp;
        }
        tok = expect_punct(tok, "}");
        if (equal(tok, ";"))
        {
            tok = tok->next;
        }
        return tok;
    }

    ImportDecl *imp = parse_import_tail(
        arena,
        &tok,
        tok,
        vis,
        rel_depth,
        base_path,
        start_sp
    );
    *icur_io = (*icur_io)->next = imp;
    return tok;
}

static Str parse_system_header_path(Token **rest, Token *tok, Span open_sp)
{
    tok           = tok->next;
    const char *s = tok->loc;
    const char *e = s;
    while (!equal(tok, ">") && tok->kind != TK_EOF)
    {
        e   = tok->loc + tok->len;
        tok = tok->next;
    }
    if (!equal(tok, ">"))
    {
        diag_error(
            DIAG_PARSE,
            open_sp,
            "unterminated system header path '<...>' (expected '>')"
        );
    }
    Span path_sp = span_join(open_sp, tok_span(tok));
    *rest        = tok->next;

    usize len = (usize)(e - s);
    if (len == 0)
    {
        diag_error(
            DIAG_PARSE,
            path_sp,
            "system header path '<>' cannot be empty"
        );
    }
    Str path = str_from_parts(s, len);
    if (!str_is_safe_extern_header(path, true))
    {
        diag_error(
            DIAG_PARSE,
            path_sp,
            "invalid character or path traversal in system header path '<...>'"
        );
    }
    return path;
}

Program parse(Arena *arena, Token *tok)
{
    g_no_struct_lit = false;
    g_parse_depth   = 0;

    ExternHeader ehhead          = {};
    ExternHeader *volatile ehcur = &ehhead;

    ExternImport eihead          = {};
    ExternImport *volatile eicur = &eihead;

    ImportDecl ihead          = {};
    ImportDecl *volatile icur = &ihead;

    TypeAliasDecl ahead          = {};
    TypeAliasDecl *volatile acur = &ahead;

    EnumDecl ehead          = {};
    EnumDecl *volatile ecur = &ehead;

    StructDecl shead          = {};
    StructDecl *volatile scur = &shead;

    Node ghead          = {};
    Node *volatile gcur = &ghead;

    Proc phead          = {};
    Proc *volatile pcur = &phead;

    StrBuilder mod_doc_sb   = sb_init(arena);
    bool       has_mod_doc  = false;
    Token     *prev_mod_doc = nullptr;
    while (tok->kind == TK_MOD_DOC)
    {
        if (tok->doc_span.len > 0)
        {
            parse_doc_error(
                tok_span(tok),
                "top-level doc comment ('//!') must appear before any "
                "declarations or '///' comments",
                "move '//!' comments above any '///' comments or declarations"
            );
        }
        if (has_mod_doc)
        {
            u32 nl_between = 0;
            if (prev_mod_doc != nullptr)
            {
                const char *scan = prev_mod_doc->loc + prev_mod_doc->len;
                while (scan < tok->loc)
                {
                    if (*scan == '\n')
                    {
                        nl_between++;
                    }
                    scan++;
                }
            }
            sb_append_char(&mod_doc_sb, '\n');
            if (nl_between >= 2)
            {
                sb_append_char(&mod_doc_sb, '\n');
            }
        }
        sb_append_str(&mod_doc_sb, tok->str);
        has_mod_doc  = true;
        prev_mod_doc = tok;
        tok          = tok->next;
    }
    Str prog_doc = has_mod_doc ? sb_to_str(&mod_doc_sb, arena) : STR_EMPTY;

    while (tok->kind != TK_EOF)
    {
        if (tinoc_is_cancelled())
        {
            break;
        }
        Token *volatile item_start = tok;
        jmp_buf renv;
        bool    pushed = diag_recover_push(&renv);
        if (pushed && setjmp(renv) != 0)
        {
            g_no_struct_lit = false;
            g_parse_depth   = 0;
            while (icur->next != nullptr)
            {
                icur = icur->next;
            }
            tok = sync_top_level(item_start);
            continue;
        }

        if (tok->kind == TK_MOD_DOC)
        {
            tok = reject_misplaced_mod_docs(tok);
            if (pushed)
            {
                diag_recover_pop();
            }
            continue;
        }

        Str        doc    = tok->doc;
        Span       doc_sp = tok->doc_span;
        Tag       *tags   = parse_tags(arena, &tok, tok);
        Visibility vis    = VIS_PRIVATE;

        tok = reject_misplaced_mod_docs(tok);
        if (tags != nullptr && tok->doc_span.len > 0)
        {
            if (doc_sp.len > 0)
            {
                parse_doc_error(
                    tok->doc_span,
                    "duplicate doc comment ('///') on declaration",
                    "combine doc comments into a single '///' block above the "
                    "declaration or tags"
                );
            }
            else
            {
                doc    = tok->doc;
                doc_sp = tok->doc_span;
            }
        }

        if (equal(tok, "pub"))
        {
            vis = VIS_PUB;
            tok = tok->next;
        }
        else if (equal(tok, "pkg"))
        {
            vis = VIS_PKG;
            tok = tok->next;
        }

        tok = reject_misplaced_mod_docs(tok);
        if (vis != VIS_PRIVATE && tok->doc_span.len > 0)
        {
            if (doc_sp.len > 0)
            {
                parse_doc_error(
                    tok->doc_span,
                    "duplicate doc comment ('///') on declaration",
                    "place a single '///' block above 'pub'/'pkg' rather than "
                    "both before and after it"
                );
            }
            else
            {
                doc    = tok->doc;
                doc_sp = tok->doc_span;
            }
        }

        if (equal(tok, "proc"))
        {
            Proc *fn = proc_def(arena, &tok, tok, tags);
            fn->vis  = vis;
            fn->doc  = doc;
            pcur = pcur->next = fn;
            if (pushed)
            {
                diag_recover_pop();
            }
            continue;
        }

        if (equal(tok, "struct") || equal(tok, "union"))
        {
            StructDecl *sd = struct_decl(arena, &tok, tok, tags);
            sd->vis        = vis;
            sd->doc        = doc;
            scur = scur->next = sd;
            if (pushed)
            {
                diag_recover_pop();
            }
            continue;
        }

        if (equal(tok, "extern"))
        {
            Span ext_sp = tok_span(tok);
            tok         = tok->next;

            // 1. `extern import c { <errno.h>; "local.h"; }`
            if (equal(tok, "import"))
            {
                if (doc_sp.len > 0)
                {
                    parse_doc_error(
                        doc_sp,
                        "doc comment ('///') is not allowed on 'extern import' "
                        "blocks",
                        "use '//' for a regular comment"
                    );
                }
                tok       = tok->next;
                Str ns_nm = consume_ident(&tok, tok);
                tok       = expect_punct(tok, "{");

                while (!equal(tok, "}"))
                {
                    if (tok->kind == TK_EOF)
                    {
                        diag_error(
                            DIAG_PARSE,
                            tok_span(tok),
                            "expected '}' before end of file in extern import"
                        );
                    }

                    ExternHeader *eh = arena_push_array(arena, ExternHeader, 1);
                    eh->tags         = tags;
                    eh->span         = tok_span(tok);
                    tags             = nullptr;

                    if (equal(tok, "<"))
                    {
                        eh->is_system = true;
                        eh->path =
                            parse_system_header_path(&tok, tok, tok_span(tok));
                    }
                    else if (tok->kind == TK_STR)
                    {
                        eh->is_system = false;
                        eh->path      = tok->str;
                        if (!str_is_safe_extern_header(eh->path, false))
                        {
                            diag_error(
                                DIAG_PARSE,
                                tok_span(tok),
                                "invalid character in extern header path"
                            );
                        }
                        tok = tok->next;
                    }
                    else
                    {
                        diag_error(
                            DIAG_PARSE,
                            tok_span(tok),
                            "expected '<header.h>' or '\"header.h\"' in extern "
                            "import"
                        );
                    }

                    tok   = expect_punct(tok, ";");
                    ehcur = ehcur->next = eh;
                }
                tok = expect_punct(tok, "}");
                if (tags != nullptr)
                {
                    diag_error(
                        DIAG_PARSE,
                        tags->span,
                        "tags cannot be applied to an empty 'extern import' "
                        "block"
                    );
                }

                ExternImport *ei = arena_push_array(arena, ExternImport, 1);
                ei->vis          = vis;
                ei->ns_name      = ns_nm;
                ei->span         = ext_sp;
                eicur = eicur->next = ei;
                if (pushed)
                {
                    diag_recover_pop();
                }
                continue;
            }

            // 2. Header-backed `extern <stdio.h> { ... }` or `extern "foo.h" {
            // ... }`
            if (equal(tok, "<") || tok->kind == TK_STR)
            {
                ExternHeader *eh = arena_push_array(arena, ExternHeader, 1);
                eh->tags         = tags;
                eh->span         = tok_span(tok);

                if (equal(tok, "<"))
                {
                    eh->is_system = true;
                    eh->path =
                        parse_system_header_path(&tok, tok, tok_span(tok));
                }
                else
                {
                    eh->is_system = false;
                    eh->path      = tok->str;
                    if (!str_is_safe_extern_header(eh->path, false))
                    {
                        diag_error(
                            DIAG_PARSE,
                            tok_span(tok),
                            "invalid character in extern header path"
                        );
                    }
                    tok = tok->next;
                }
                ehcur = ehcur->next = eh;

                tok = expect_punct(tok, "{");
                while (!equal(tok, "}"))
                {
                    if (tok->kind == TK_MOD_DOC)
                    {
                        tok = reject_misplaced_mod_docs(tok);
                        continue;
                    }
                    if (tok->kind == TK_EOF)
                    {
                        diag_error(
                            DIAG_PARSE,
                            tok_span(tok),
                            "expected '}' before end of file in extern block"
                        );
                    }
                    Str  mdoc    = tok->doc;
                    Span mdoc_sp = tok->doc_span;
                    Tag *mtags   = parse_tags(arena, &tok, tok);
                    tok          = reject_misplaced_mod_docs(tok);
                    if (mtags != nullptr && tok->doc_span.len > 0)
                    {
                        if (mdoc_sp.len > 0)
                        {
                            parse_doc_error(
                                tok->doc_span,
                                "duplicate doc comment ('///') on declaration",
                                "combine doc comments into a single '///' "
                                "block above the declaration or tags"
                            );
                        }
                        else
                        {
                            mdoc = tok->doc;
                        }
                    }
                    if (equal(tok, "proc"))
                    {
                        Proc *fn =
                            proc_def_ext(arena, &tok, tok, mtags, true, true);
                        fn->vis = vis;
                        fn->doc = mdoc;
                        pcur = pcur->next = fn;
                    }
                    else if (equal(tok, "struct") || equal(tok, "union"))
                    {
                        StructDecl *sd =
                            struct_decl_ext(arena, &tok, tok, mtags, true);
                        sd->vis = vis;
                        sd->doc = mdoc;
                        scur = scur->next = sd;
                    }
                    else if (equal(tok, "const") || equal(tok, "mut"))
                    {
                        Node *g =
                            var_decl_ext(arena, &tok, tok, mtags, true, true);
                        g->vis = vis;
                        g->doc = mdoc;
                        gcur = gcur->next = g;
                    }
                    else
                    {
                        diag_error(
                            DIAG_PARSE,
                            tok_span(tok),
                            "expected 'proc', 'struct', 'union', 'const', or "
                            "'mut' inside extern block"
                        );
                    }
                }
                reject_doc_on_tok(
                    tok,
                    "dangling doc comment ('///') is not attached to any "
                    "declaration",
                    "attach '///' directly above a declaration, or use '//' "
                    "for a regular comment"
                );
                tok = expect_punct(tok, "}");
                if (pushed)
                {
                    diag_recover_pop();
                }
                continue;
            }

            // 3. Headerless `extern proc ...;` / `extern mut ...;` / `extern
            // const ...;`
            if (equal(tok, "proc"))
            {
                Proc *fn = proc_def_ext(arena, &tok, tok, tags, true, false);
                fn->vis  = vis;
                fn->doc  = doc;
                pcur = pcur->next = fn;
                if (pushed)
                {
                    diag_recover_pop();
                }
                continue;
            }
            if (equal(tok, "const") || equal(tok, "mut"))
            {
                Node *g = var_decl_ext(arena, &tok, tok, tags, true, false);
                g->vis  = vis;
                g->doc  = doc;
                gcur = gcur->next = g;
                if (pushed)
                {
                    diag_recover_pop();
                }
                continue;
            }

            diag_error(
                DIAG_PARSE,
                tok_span(tok),
                "expected '<header>', '\"header\"', 'import', 'proc', 'const', "
                "or 'mut' after 'extern'"
            );
        }

        if (equal(tok, "enum"))
        {
            EnumDecl *ed = enum_decl(arena, &tok, tok, tags);
            ed->vis      = vis;
            ed->doc      = doc;
            ecur = ecur->next = ed;
            if (pushed)
            {
                diag_recover_pop();
            }
            continue;
        }

        if (equal(tok, "type"))
        {
            TypeAliasDecl *td = type_alias_decl(arena, &tok, tok, tags);
            td->vis           = vis;
            td->doc           = doc;
            acur = acur->next = td;
            if (pushed)
            {
                diag_recover_pop();
            }
            continue;
        }

        if (equal(tok, "const") || equal(tok, "mut"))
        {
            Node *g = var_decl_tagged(arena, &tok, tok, tags);
            g->vis  = vis;
            g->doc  = doc;
            gcur = gcur->next = g;
            if (pushed)
            {
                diag_recover_pop();
            }
            continue;
        }

        if (equal(tok, "import"))
        {
            if (doc_sp.len > 0)
            {
                parse_doc_error(
                    doc_sp,
                    "doc comment ('///') is not allowed on 'import' statements",
                    "use '//!' at the top of the file for module docs, or "
                    "'//' for a regular comment"
                );
            }
            if (tags != nullptr)
            {
                diag_error(
                    DIAG_PARSE,
                    tags->span,
                    "tags cannot be applied to 'import' declarations"
                );
            }
            ImportDecl *icur_tmp = icur;
            tok  = parse_import_stmt(arena, tok, vis, &icur_tmp);
            icur = icur_tmp;
            if (pushed)
            {
                diag_recover_pop();
            }
            while (icur->next != nullptr)
            {
                icur = icur->next;
            }
            continue;
        }

        if (equal(tok, "let"))
        {
            Diag d = {
                .stage       = DIAG_PARSE,
                .primary     = tok_span(tok),
                .primary_msg = "'let' is only allowed inside procedures",
                .found       = "'let'",
                .expected    = "'proc', 'struct', 'enum', 'type', 'const', "
                               "or 'mut'",
                .note = "use 'const' for compile-time globals or 'mut' for "
                        "mutable globals",
            };
            diag_emit(&d);
        }

        char found_buf[64] = {};
        char help_buf[128] = {};
        if (tok->kind == TK_EOF)
        {
            (void)snprintf(found_buf, sizeof(found_buf), "end of file");
        }
        else
        {
            (void)snprintf(
                found_buf,
                sizeof(found_buf),
                "'%.*s'",
                tok->len,
                tok->loc
            );
        }

        const char *help = nullptr;
        if (equal(tok, "fn") || equal(tok, "func") || equal(tok, "function") ||
            equal(tok, "def"))
        {
            (void)snprintf(
                help_buf,
                sizeof(help_buf),
                "procedures in Tinoc use 'proc' instead of %s",
                found_buf
            );
            help = help_buf;
        }

        Diag d = {
            .stage       = DIAG_PARSE,
            .title       = "expected a top-level declaration",
            .primary     = tok_span(tok),
            .primary_msg = "unexpected token at file scope",
            .found       = found_buf,
            .expected    = "'proc', 'struct', 'enum', 'type', 'const', or "
                           "'mut'",
            .help        = help,
        };
        diag_emit(&d);
    }

    return (Program){
        .doc            = prog_doc,
        .extern_headers = ehhead.next,
        .extern_imports = eihead.next,
        .imports        = ihead.next,
        .aliases        = ahead.next,
        .enums          = ehead.next,
        .structs        = shead.next,
        .globals        = ghead.next,
        .procs          = phead.next,
    };
}
