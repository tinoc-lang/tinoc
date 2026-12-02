#ifndef TINOC_UNITY_BUILD
#include "arena.h"
#include "cli.h"
#include "diag.h"
#include "fmt.h"
#include "lsp.h"
#include "sema.h"
#include "str.h"
#endif

#include <limits.h>

#include <ctype.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// === minimal arena-backed JSON parser ===

typedef enum
{
    JSON_NULL = 0,
    JSON_BOOL,
    JSON_NUM,
    JSON_STR,
    JSON_ARR,
    JSON_OBJ,
} JsonKind;

typedef struct JsonVal   JsonVal;
typedef struct JsonField JsonField;
typedef struct JsonItem  JsonItem;

struct JsonField
{
    Str        key;
    JsonVal   *val;
    JsonField *next;
};

struct JsonItem
{
    JsonVal  *val;
    JsonItem *next;
};

struct JsonVal
{
    JsonKind   kind;
    bool       bval;
    i64        ival;
    Str        sval;
    Str        raw;
    JsonItem  *items;
    JsonField *fields;
};

typedef struct
{
    Arena      *arena;
    const char *p;
    const char *end;
} JsonParser;

static void json_skip_ws(JsonParser *jp)
{
    while (jp->p < jp->end && (*jp->p == ' ' || *jp->p == '\t' ||
                               *jp->p == '\r' || *jp->p == '\n'))
    {
        jp->p++;
    }
}

static int hex_val(char ch)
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

static void sb_append_utf8(StrBuilder *sb, u32 cp)
{
    if (cp <= 0x7FU)
    {
        sb_append_char(sb, (char)cp);
    }
    else if (cp <= 0x7FFU)
    {
        sb_append_char(sb, (char)(0xC0U | (cp >> 6)));
        sb_append_char(sb, (char)(0x80U | (cp & 0x3FU)));
    }
    else if (cp <= 0xFFFFU)
    {
        sb_append_char(sb, (char)(0xE0U | (cp >> 12)));
        sb_append_char(sb, (char)(0x80U | ((cp >> 6) & 0x3FU)));
        sb_append_char(sb, (char)(0x80U | (cp & 0x3FU)));
    }
    else
    {
        sb_append_char(sb, (char)(0xF0U | (cp >> 18)));
        sb_append_char(sb, (char)(0x80U | ((cp >> 12) & 0x3FU)));
        sb_append_char(sb, (char)(0x80U | ((cp >> 6) & 0x3FU)));
        sb_append_char(sb, (char)(0x80U | (cp & 0x3FU)));
    }
}

static bool json_parse_hex4(JsonParser *jp, u32 *out)
{
    if (jp->end - jp->p < 4)
    {
        return false;
    }
    u32 v = 0;
    for (int i = 0; i < 4; i++)
    {
        int d = hex_val(jp->p[i]);
        if (d < 0)
        {
            return false;
        }
        v = (v << 4) | (u32)d;
    }
    jp->p += 4;
    *out = v;
    return true;
}

static bool json_parse_string(JsonParser *jp, Str *out)
{
    if (jp->p >= jp->end || *jp->p != '"')
    {
        return false;
    }
    jp->p++;

    StrBuilder sb = sb_init(jp->arena);
    while (jp->p < jp->end && *jp->p != '"')
    {
        char ch = *jp->p++;
        if (ch != '\\')
        {
            sb_append_char(&sb, ch);
            continue;
        }
        if (jp->p >= jp->end)
        {
            return false;
        }
        char esc = *jp->p++;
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
                    u32 cp = 0;
                    if (!json_parse_hex4(jp, &cp))
                    {
                        return false;
                    }
                    if (cp >= 0xD800U && cp <= 0xDBFFU &&
                        jp->end - jp->p >= 6 && jp->p[0] == '\\' &&
                        jp->p[1] == 'u')
                    {
                        jp->p += 2;
                        u32 low = 0;
                        if (json_parse_hex4(jp, &low) && low >= 0xDC00U &&
                            low <= 0xDFFFU)
                        {
                            cp = 0x10000U +
                                 (((cp - 0xD800U) << 10) | (low - 0xDC00U));
                        }
                    }
                    sb_append_utf8(&sb, cp);
                    break;
                }
            default:
                sb_append_char(&sb, esc);
                break;
        }
    }

    if (jp->p >= jp->end || *jp->p != '"')
    {
        return false;
    }
    jp->p++;
    *out = sb_as_str(&sb);
    return true;
}

static JsonVal *json_parse_val(JsonParser *jp);

static JsonVal *json_parse_val(JsonParser *jp)
{
    json_skip_ws(jp);
    if (jp->p >= jp->end)
    {
        return nullptr;
    }

    const char *start = jp->p;
    JsonVal    *v     = arena_push(jp->arena, JsonVal);
    *v                = (JsonVal){};

    if (*jp->p == '"')
    {
        v->kind = JSON_STR;
        if (!json_parse_string(jp, &v->sval))
        {
            return nullptr;
        }
        v->raw = str_from_parts(start, (usize)(jp->p - start));
        return v;
    }

    if (*jp->p == '{')
    {
        v->kind = JSON_OBJ;
        jp->p++;
        json_skip_ws(jp);
        JsonField  head = {};
        JsonField *cur  = &head;
        while (jp->p < jp->end && *jp->p != '}')
        {
            Str key = {};
            if (!json_parse_string(jp, &key))
            {
                return nullptr;
            }
            json_skip_ws(jp);
            if (jp->p >= jp->end || *jp->p != ':')
            {
                return nullptr;
            }
            jp->p++;
            JsonVal *fv = json_parse_val(jp);
            if (fv == nullptr)
            {
                return nullptr;
            }
            JsonField *f = arena_push(jp->arena, JsonField);
            *f  = (JsonField){ .key = key, .val = fv, .next = nullptr };
            cur = cur->next = f;

            json_skip_ws(jp);
            if (jp->p < jp->end && *jp->p == ',')
            {
                jp->p++;
                json_skip_ws(jp);
            }
        }
        if (jp->p >= jp->end || *jp->p != '}')
        {
            return nullptr;
        }
        jp->p++;
        v->fields = head.next;
        v->raw    = str_from_parts(start, (usize)(jp->p - start));
        return v;
    }

    if (*jp->p == '[')
    {
        v->kind = JSON_ARR;
        jp->p++;
        json_skip_ws(jp);
        JsonItem  head = {};
        JsonItem *cur  = &head;
        while (jp->p < jp->end && *jp->p != ']')
        {
            JsonVal *iv = json_parse_val(jp);
            if (iv == nullptr)
            {
                return nullptr;
            }
            JsonItem *it = arena_push(jp->arena, JsonItem);
            *it          = (JsonItem){ .val = iv, .next = nullptr };
            cur = cur->next = it;

            json_skip_ws(jp);
            if (jp->p < jp->end && *jp->p == ',')
            {
                jp->p++;
                json_skip_ws(jp);
            }
        }
        if (jp->p >= jp->end || *jp->p != ']')
        {
            return nullptr;
        }
        jp->p++;
        v->items = head.next;
        v->raw   = str_from_parts(start, (usize)(jp->p - start));
        return v;
    }

    if (jp->end - jp->p >= 4 && memcmp(jp->p, "true", 4) == 0)
    {
        v->kind = JSON_BOOL;
        v->bval = true;
        jp->p += 4;
        v->raw = str_from_parts(start, 4);
        return v;
    }
    if (jp->end - jp->p >= 5 && memcmp(jp->p, "false", 5) == 0)
    {
        v->kind = JSON_BOOL;
        v->bval = false;
        jp->p += 5;
        v->raw = str_from_parts(start, 5);
        return v;
    }
    if (jp->end - jp->p >= 4 && memcmp(jp->p, "null", 4) == 0)
    {
        v->kind = JSON_NULL;
        jp->p += 4;
        v->raw = str_from_parts(start, 4);
        return v;
    }

    if (*jp->p == '-' || isdigit((unsigned char)*jp->p))
    {
        v->kind  = JSON_NUM;
        bool neg = false;
        if (*jp->p == '-')
        {
            neg = true;
            jp->p++;
        }
        i64 num = 0;
        while (jp->p < jp->end && isdigit((unsigned char)*jp->p))
        {
            num = num * 10 + (*jp->p - '0');
            jp->p++;
        }
        if (jp->p < jp->end && *jp->p == '.')
        {
            jp->p++;
            while (jp->p < jp->end && isdigit((unsigned char)*jp->p))
            {
                jp->p++;
            }
        }
        if (jp->p < jp->end && (*jp->p == 'e' || *jp->p == 'E'))
        {
            jp->p++;
            if (jp->p < jp->end && (*jp->p == '+' || *jp->p == '-'))
            {
                jp->p++;
            }
            while (jp->p < jp->end && isdigit((unsigned char)*jp->p))
            {
                jp->p++;
            }
        }
        v->ival = neg ? -num : num;
        v->raw  = str_from_parts(start, (usize)(jp->p - start));
        return v;
    }

    return nullptr;
}

static const JsonVal *json_obj_get(const JsonVal *obj, const char *key)
{
    if (obj == nullptr || obj->kind != JSON_OBJ)
    {
        return nullptr;
    }
    for (const JsonField *f = obj->fields; f != nullptr; f = f->next)
    {
        if (str_eq_cstr(f->key, key))
        {
            return f->val;
        }
    }
    return nullptr;
}

static void sb_append_json_str(StrBuilder *sb, Str s)
{
    sb_append_char(sb, '"');
    for (usize i = 0; i < s.len; i++)
    {
        unsigned char c = (unsigned char)s.ptr[i];
        switch (c)
        {
            case '"':
                sb_append_cstr(sb, "\\\"");
                break;
            case '\\':
                sb_append_cstr(sb, "\\\\");
                break;
            case '\b':
                sb_append_cstr(sb, "\\b");
                break;
            case '\f':
                sb_append_cstr(sb, "\\f");
                break;
            case '\n':
                sb_append_cstr(sb, "\\n");
                break;
            case '\r':
                sb_append_cstr(sb, "\\r");
                break;
            case '\t':
                sb_append_cstr(sb, "\\t");
                break;
            default:
                if (c < 0x20U)
                {
                    sb_append_fmt(sb, "\\u%04x", (unsigned int)c);
                }
                else
                {
                    sb_append_char(sb, (char)c);
                }
                break;
        }
    }
    sb_append_char(sb, '"');
}

// === LSP stdio transport ===

static void lsp_send(Str payload)
{
    (void)fprintf(stdout, "Content-Length: %zu\r\n\r\n", payload.len);
    if (payload.len > 0)
    {
        (void)fwrite(payload.ptr, 1, payload.len, stdout);
    }
    (void)fflush(stdout);
}

static char *lsp_read_message(usize *out_len)
{
    usize content_len = 0;
    bool  got_len     = false;
    char  line[1024]  = {};

    for (;;)
    {
        if (fgets(line, (int)sizeof(line), stdin) == nullptr)
        {
            return nullptr;
        }
        if (strcmp(line, "\r\n") == 0 || strcmp(line, "\n") == 0)
        {
            break;
        }
        if (strncasecmp(line, "Content-Length:", 15) == 0)
        {
            const char *p = line + 15;
            while (*p == ' ' || *p == '\t')
            {
                p++;
            }
            content_len = (usize)strtoull(p, nullptr, 10);
            got_len     = true;
        }
    }

    if (!got_len)
    {
        return nullptr;
    }

    char *buf = (char *)malloc(content_len + 1);
    if (buf == nullptr)
    {
        return nullptr;
    }

    usize got = 0;
    while (got < content_len)
    {
        usize n = fread(buf + got, 1, content_len - got, stdin);
        if (n == 0)
        {
            free(buf);
            return nullptr;
        }
        got += n;
    }
    buf[content_len] = '\0';
    *out_len         = content_len;
    return buf;
}

// === URI decoding & open document store ===

enum
{
    MAX_LSP_DOCS = 64,
};

typedef struct
{
    char    *uri;
    char    *path;
    char    *text;
    usize    text_len;
    Arena    index_arena;
    LspIndex index;
    bool     has_index;
} LspDoc;

typedef struct
{
    LspDoc docs[MAX_LSP_DOCS];
    usize  count;
    bool   shutting_down;
} LspState;

static char *uri_to_fs_path(Str uri)
{
    const char *p   = uri.ptr;
    usize       len = uri.len;

    if (len >= 7 && memcmp(p, "file://", 7) == 0)
    {
        p += 7;
        len -= 7;
    }

    char *out = (char *)malloc(len + 1);
    if (out == nullptr)
    {
        return nullptr;
    }

    usize j = 0;
    for (usize i = 0; i < len; i++)
    {
        if (p[i] == '%' && i + 2 < len)
        {
            int hi = hex_val(p[i + 1]);
            int lo = hex_val(p[i + 2]);
            if (hi >= 0 && lo >= 0)
            {
                out[j++] = (char)((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        out[j++] = p[i];
    }
    out[j] = '\0';
    return out;
}

static LspDoc *doc_find(LspState *st, Str uri)
{
    for (usize i = 0; i < st->count; i++)
    {
        if (strlen(st->docs[i].uri) == uri.len &&
            memcmp(st->docs[i].uri, uri.ptr, uri.len) == 0)
        {
            return &st->docs[i];
        }
    }
    return nullptr;
}

static LspDoc *doc_upsert(LspState *st, Str uri, Str text)
{
    LspDoc *doc = doc_find(st, uri);
    if (doc == nullptr)
    {
        if (st->count >= MAX_LSP_DOCS)
        {
            return nullptr;
        }
        doc       = &st->docs[st->count++];
        *doc      = (LspDoc){};
        doc->uri  = (char *)malloc(uri.len + 1);
        doc->path = uri_to_fs_path(uri);
        if (doc->uri == nullptr || doc->path == nullptr)
        {
            free(doc->uri);
            free(doc->path);
            st->count--;
            return nullptr;
        }
        memcpy(doc->uri, uri.ptr, uri.len);
        doc->uri[uri.len] = '\0';
    }

    char *copy = (char *)malloc(text.len + 1);
    if (copy == nullptr)
    {
        return doc;
    }
    if (text.len > 0)
    {
        memcpy(copy, text.ptr, text.len);
    }
    copy[text.len] = '\0';

    free(doc->text);
    doc->text     = copy;
    doc->text_len = text.len;
    return doc;
}

static void doc_remove(LspState *st, Str uri)
{
    for (usize i = 0; i < st->count; i++)
    {
        if (strlen(st->docs[i].uri) == uri.len &&
            memcmp(st->docs[i].uri, uri.ptr, uri.len) == 0)
        {
            free(st->docs[i].uri);
            free(st->docs[i].path);
            free(st->docs[i].text);
            if (st->docs[i].has_index)
            {
                arena_destroy(&st->docs[i].index_arena);
            }
            st->docs[i] = st->docs[st->count - 1];
            st->count--;
            return;
        }
    }
}

static void state_destroy(LspState *st)
{
    for (usize i = 0; i < st->count; i++)
    {
        free(st->docs[i].uri);
        free(st->docs[i].path);
        free(st->docs[i].text);
        if (st->docs[i].has_index)
        {
            arena_destroy(&st->docs[i].index_arena);
        }
    }

    st->count = 0;
}

// === diagnostics & formatting handlers ===

static void lsp_publish_diag(Arena *arena, Str uri, const DiagCapture *cap)
{
    StrBuilder sb = sb_init(arena);
    sb_append_cstr(
        &sb,
        "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/"
        "publishDiagnostics\",\"params\":{\"uri\":"
    );
    sb_append_json_str(&sb, uri);
    sb_append_cstr(&sb, ",\"diagnostics\":[");

    if (cap != nullptr && cap->has_error)
    {
        sb_append_fmt(
            &sb,
            "{\"range\":{\"start\":{\"line\":%u,\"character\":%u},"
            "\"end\":{\"line\":%u,\"character\":%u}},"
            "\"severity\":1,\"source\":\"tinoc\",\"message\":",
            cap->line,
            cap->col,
            cap->end_line,
            cap->end_col
        );
        Str msg = { .ptr = cap->message, .len = strlen(cap->message) };
        sb_append_json_str(&sb, msg);
        sb_append_char(&sb, '}');
    }

    sb_append_cstr(&sb, "]}}");
    lsp_send(sb_as_str(&sb));
}

static void lsp_check_and_publish(BuildPlan *plan, LspDoc *doc)
{
    if (doc == nullptr || doc->text == nullptr)
    {
        return;
    }

    Arena       arena     = arena_create(mb(16));
    Arena       idx_arena = arena_create(mb(2));
    LspIndex    new_idx   = { .arena = &idx_arena };
    DiagCapture cap       = {};
    jmp_buf     env;

    diag_reset_files();
    sema_set_lsp_index(&new_idx);
    diag_trap_begin(&env, &cap);
    if (setjmp(env) == 0)
    {
        tinoc_check_buffer(&arena, plan, doc->path, doc->text);
    }
    diag_trap_end();
    sema_set_lsp_index(nullptr);

    if (!cap.has_error || (!doc->has_index && new_idx.head != nullptr))
    {
        if (doc->has_index)
        {
            arena_destroy(&doc->index_arena);
        }
        doc->index_arena = idx_arena;
        doc->index       = new_idx;
        doc->index.arena = &doc->index_arena;
        doc->has_index   = true;
    }
    else
    {
        // Error recovery: keep previous valid index while user is mid-edit.
        arena_destroy(&idx_arena);
    }

    Str uri = { .ptr = doc->uri, .len = strlen(doc->uri) };
    lsp_publish_diag(&arena, uri, &cap);
    arena_destroy(&arena);
}

static void
text_end_position(const char *text, usize len, u32 *out_line, u32 *out_col)
{
    u32 line = 0;
    u32 col  = 0;
    for (usize i = 0; i < len;)
    {
        unsigned char c = (unsigned char)text[i];
        if (c == '\n')
        {
            line++;
            col = 0;
            i++;
        }
        else if (c < 0x80U)
        {
            col += 1;
            i += 1;
        }
        else if ((c & 0xE0U) == 0xC0U)
        {
            col += 1;
            i += 2;
        }
        else if ((c & 0xF0U) == 0xE0U)
        {
            col += 1;
            i += 3;
        }
        else
        {
            col += 2;
            i += 4;
        }
    }
    *out_line = line;
    *out_col  = col;
}

static void lsp_handle_formatting(
    Arena        *req_arena,
    BuildPlan    *plan,
    const LspDoc *doc,
    Str           id_raw
)
{
    StrBuilder sb = sb_init(req_arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);
    sb_append_cstr(&sb, ",\"result\":[");

    if (doc != nullptr && doc->text != nullptr)
    {
        Arena       fmt_arena = arena_create(mb(4));
        DiagCapture cap       = {};
        jmp_buf     env;
        Str         formatted = STR_EMPTY;
        bool        ok        = false;

        diag_reset_files();
        diag_trap_begin(&env, &cap);
        if (setjmp(env) == 0)
        {
            formatted = tinoc_format_source(
                &fmt_arena,
                doc->path,
                doc->text,
                plan->fmt_style
            );
            ok = true;
        }
        diag_trap_end();

        if (ok && (formatted.len != doc->text_len ||
                   memcmp(formatted.ptr, doc->text, doc->text_len) != 0))
        {
            u32 end_line = 0;
            u32 end_col  = 0;
            text_end_position(doc->text, doc->text_len, &end_line, &end_col);

            sb_append_fmt(
                &sb,
                "{\"range\":{\"start\":{\"line\":0,\"character\":0},"
                "\"end\":{\"line\":%u,\"character\":%u}},\"newText\":",
                end_line,
                end_col
            );
            sb_append_json_str(&sb, formatted);
            sb_append_char(&sb, '}');
        }

        arena_destroy(&fmt_arena);
    }

    sb_append_cstr(&sb, "]}");
    lsp_send(sb_as_str(&sb));
}

static Str fs_path_to_uri(Arena *arena, Str path)
{
    char        tmp[PATH_MAX]  = {};
    char        real[PATH_MAX] = {};
    const char *src            = path.ptr;
    usize       len            = path.len;

    if (len < sizeof(tmp))
    {
        memcpy(tmp, path.ptr, len);
        tmp[len] = '\0';
        if (realpath(tmp, real) != nullptr)
        {
            src = real;
            len = strlen(real);
        }
    }

    StrBuilder sb = sb_init(arena);
    sb_append_cstr(&sb, "file://");
    for (usize i = 0; i < len; i++)
    {
        unsigned char c = (unsigned char)src[i];
        if (c == ' ' || c == '%' || c == '#' || c == '?')
        {
            sb_append_fmt(&sb, "%%%02X", (unsigned int)c);
        }
        else
        {
            sb_append_char(&sb, (char)c);
        }
    }
    return sb_as_str(&sb);
}

static const LspEntry *lsp_find_entry(const LspDoc *doc, u32 line, u32 col)
{
    if (doc == nullptr || !doc->has_index)
    {
        return nullptr;
    }

    Str             doc_path = { .ptr = doc->path, .len = strlen(doc->path) };
    const LspEntry *best     = nullptr;
    u32             best_len = UINT32_MAX;

    for (const LspEntry *e = doc->index.head; e != nullptr; e = e->next)
    {
        if (!str_eq(e->path, doc_path))
        {
            continue;
        }
        if (line < e->line || line > e->end_line)
        {
            continue;
        }
        if (line == e->line && col < e->col)
        {
            continue;
        }
        if (line == e->end_line && col >= e->end_col)
        {
            continue;
        }

        u32 span_len = (e->end_line == e->line && e->end_col >= e->col)
                           ? (e->end_col - e->col)
                           : UINT32_MAX;
        if (best == nullptr || span_len < best_len)
        {
            best     = e;
            best_len = span_len;
        }
    }

    return best;
}

static void lsp_handle_hover(
    Arena        *req_arena,
    const LspDoc *doc,
    u32           line,
    u32           col,
    Str           id_raw
)
{
    const LspEntry *e  = lsp_find_entry(doc, line, col);
    StrBuilder      sb = sb_init(req_arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);

    if (e == nullptr || e->hover.len == 0)
    {
        sb_append_cstr(&sb, ",\"result\":null}");
        lsp_send(sb_as_str(&sb));
        return;
    }

    StrBuilder md = sb_init(req_arena);
    sb_append_cstr(&md, "```tinoc\n");
    sb_append_str(&md, e->hover);
    sb_append_cstr(&md, "\n```");

    sb_append_cstr(
        &sb,
        ",\"result\":{\"contents\":{\"kind\":\"markdown\",\"value\":"
    );
    sb_append_json_str(&sb, sb_as_str(&md));
    sb_append_fmt(
        &sb,
        "},\"range\":{\"start\":{\"line\":%u,\"character\":%u},"
        "\"end\":{\"line\":%u,\"character\":%u}}}}",
        e->line,
        e->col,
        e->end_line,
        e->end_col
    );
    lsp_send(sb_as_str(&sb));
}

static void lsp_handle_definition(
    Arena        *req_arena,
    const LspDoc *doc,
    u32           line,
    u32           col,
    Str           id_raw
)
{
    const LspEntry *e  = lsp_find_entry(doc, line, col);
    StrBuilder      sb = sb_init(req_arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);

    if (e == nullptr || e->def_path.len == 0)
    {
        sb_append_cstr(&sb, ",\"result\":null}");
        lsp_send(sb_as_str(&sb));
        return;
    }

    Str def_uri = fs_path_to_uri(req_arena, e->def_path);
    sb_append_cstr(&sb, ",\"result\":{\"uri\":");
    sb_append_json_str(&sb, def_uri);
    sb_append_fmt(
        &sb,
        ",\"range\":{\"start\":{\"line\":%u,\"character\":%u},"
        "\"end\":{\"line\":%u,\"character\":%u}}}}",
        e->def_line,
        e->def_col,
        e->def_end_line,
        e->def_end_col
    );
    lsp_send(sb_as_str(&sb));
}

int tinoc_lsp_main(BuildPlan *plan)
{
    LspState state = {};

    for (;;)
    {
        usize msg_len = 0;
        char *raw     = lsp_read_message(&msg_len);
        if (raw == nullptr)
        {
            break;
        }

        Arena      req_arena = arena_create(mb(2));
        JsonParser jp        = {
                   .arena = &req_arena,
                   .p     = raw,
                   .end   = raw + msg_len,
        };
        JsonVal *root = json_parse_val(&jp);
        if (root == nullptr || root->kind != JSON_OBJ)
        {
            arena_destroy(&req_arena);
            free(raw);
            continue;
        }

        const JsonVal *id_val     = json_obj_get(root, "id");
        const JsonVal *method_val = json_obj_get(root, "method");
        const JsonVal *params     = json_obj_get(root, "params");

        if (method_val == nullptr || method_val->kind != JSON_STR)
        {
            arena_destroy(&req_arena);
            free(raw);
            continue;
        }

        Str method = method_val->sval;

        if (str_eq_cstr(method, "initialize") && id_val != nullptr)
        {
            StrBuilder sb = sb_init(&req_arena);
            sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
            sb_append_str(&sb, id_val->raw);
            sb_append_cstr(
                &sb,
                ",\"result\":{\"capabilities\":{"
                "\"textDocumentSync\":1,"
                "\"documentFormattingProvider\":true,"
                "\"hoverProvider\":true,"
                "\"definitionProvider\":true"
                "},\"serverInfo\":{\"name\":\"tinoc-lsp\",\"version\":\"0.1."
                "0\"}}}"
            );
            lsp_send(sb_as_str(&sb));
        }
        else if (str_eq_cstr(method, "shutdown") && id_val != nullptr)
        {
            state.shutting_down = true;
            StrBuilder sb       = sb_init(&req_arena);
            sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
            sb_append_str(&sb, id_val->raw);
            sb_append_cstr(&sb, ",\"result\":null}");
            lsp_send(sb_as_str(&sb));
        }
        else if (str_eq_cstr(method, "exit"))
        {
            bool clean = state.shutting_down;
            arena_destroy(&req_arena);
            free(raw);
            state_destroy(&state);
            return clean ? 0 : 1;
        }
        else if (str_eq_cstr(method, "textDocument/didOpen"))
        {
            const JsonVal *td   = json_obj_get(params, "textDocument");
            const JsonVal *uri  = json_obj_get(td, "uri");
            const JsonVal *text = json_obj_get(td, "text");
            if (uri != nullptr && uri->kind == JSON_STR && text != nullptr &&
                text->kind == JSON_STR)
            {
                LspDoc *doc = doc_upsert(&state, uri->sval, text->sval);
                lsp_check_and_publish(plan, doc);
            }
        }
        else if (str_eq_cstr(method, "textDocument/didChange"))
        {
            const JsonVal *td      = json_obj_get(params, "textDocument");
            const JsonVal *uri     = json_obj_get(td, "uri");
            const JsonVal *changes = json_obj_get(params, "contentChanges");
            if (uri != nullptr && uri->kind == JSON_STR && changes != nullptr &&
                changes->kind == JSON_ARR && changes->items != nullptr)
            {
                const JsonVal *text = json_obj_get(changes->items->val, "text");
                if (text != nullptr && text->kind == JSON_STR)
                {
                    LspDoc *doc = doc_upsert(&state, uri->sval, text->sval);
                    lsp_check_and_publish(plan, doc);
                }
            }
        }
        else if (str_eq_cstr(method, "textDocument/didSave"))
        {
            const JsonVal *td  = json_obj_get(params, "textDocument");
            const JsonVal *uri = json_obj_get(td, "uri");
            if (uri != nullptr && uri->kind == JSON_STR)
            {
                LspDoc *doc = doc_find(&state, uri->sval);
                lsp_check_and_publish(plan, doc);
            }
        }
        else if (str_eq_cstr(method, "textDocument/didClose"))
        {
            const JsonVal *td  = json_obj_get(params, "textDocument");
            const JsonVal *uri = json_obj_get(td, "uri");
            if (uri != nullptr && uri->kind == JSON_STR)
            {
                doc_remove(&state, uri->sval);
                lsp_publish_diag(&req_arena, uri->sval, nullptr);
            }
        }
        else if (str_eq_cstr(method, "textDocument/formatting") &&
                 id_val != nullptr)
        {
            const JsonVal *td  = json_obj_get(params, "textDocument");
            const JsonVal *uri = json_obj_get(td, "uri");
            LspDoc        *doc = (uri != nullptr && uri->kind == JSON_STR)
                                     ? doc_find(&state, uri->sval)
                                     : nullptr;
            lsp_handle_formatting(&req_arena, plan, doc, id_val->raw);
        }
        else if ((str_eq_cstr(method, "textDocument/hover") ||
                  str_eq_cstr(method, "textDocument/definition")) &&
                 id_val != nullptr)
        {
            const JsonVal *td   = json_obj_get(params, "textDocument");
            const JsonVal *uri  = json_obj_get(td, "uri");
            const JsonVal *pos  = json_obj_get(params, "position");
            const JsonVal *line = json_obj_get(pos, "line");
            const JsonVal *ch   = json_obj_get(pos, "character");
            LspDoc        *doc  = (uri != nullptr && uri->kind == JSON_STR)
                                      ? doc_find(&state, uri->sval)
                                      : nullptr;
            u32            ln =
                (line != nullptr && line->kind == JSON_NUM && line->ival >= 0)
                               ? (u32)line->ival
                               : 0;
            u32 col = (ch != nullptr && ch->kind == JSON_NUM && ch->ival >= 0)
                          ? (u32)ch->ival
                          : 0;
            if (str_eq_cstr(method, "textDocument/hover"))
            {
                lsp_handle_hover(&req_arena, doc, ln, col, id_val->raw);
            }
            else
            {
                lsp_handle_definition(&req_arena, doc, ln, col, id_val->raw);
            }
        }
        else if (id_val != nullptr)
        {
            StrBuilder sb = sb_init(&req_arena);
            sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
            sb_append_str(&sb, id_val->raw);
            sb_append_cstr(
                &sb,
                ",\"error\":{\"code\":-32601,\"message\":\"Method not found\"}}"
            );
            lsp_send(sb_as_str(&sb));
        }

        arena_destroy(&req_arena);
        free(raw);
    }

    state_destroy(&state);
    return 0;
}
