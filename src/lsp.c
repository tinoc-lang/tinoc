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
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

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

static bool lsp_write_all(int fd, const void *buf, usize len)
{
    const char *p   = (const char *)buf;
    usize       off = 0;
    while (off < len)
    {
        ssize_t n = write(fd, p + off, len - off);
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return false;
        }
        if (n == 0)
        {
            return false;
        }
        off += (usize)n;
    }
    return true;
}

static bool lsp_send_fd(int fd, Str payload)
{
    char hdr[64] = {};
    int  hlen =
        snprintf(hdr, sizeof(hdr), "Content-Length: %zu\r\n\r\n", payload.len);
    if (hlen <= 0)
    {
        return false;
    }
    if (!lsp_write_all(fd, hdr, (usize)hlen))
    {
        return false;
    }
    if (payload.len > 0 && !lsp_write_all(fd, payload.ptr, payload.len))
    {
        return false;
    }
    return true;
}

static void lsp_send(Str payload)
{
    (void)lsp_send_fd(STDOUT_FILENO, payload);
}

static bool lsp_read_line_fd(int fd, char *buf, usize cap)
{
    usize len = 0;
    while (len + 1 < cap)
    {
        char    ch = '\0';
        ssize_t n  = read(fd, &ch, 1);
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return false;
        }
        if (n == 0)
        {
            return len > 0;
        }
        buf[len++] = ch;
        if (ch == '\n')
        {
            break;
        }
    }
    buf[len] = '\0';
    return len > 0;
}

static char *lsp_read_message_fd(int fd, usize *out_len)
{
    usize content_len = 0;
    bool  got_len     = false;
    char  line[1024]  = {};

    for (;;)
    {
        if (!lsp_read_line_fd(fd, line, sizeof(line)))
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
        ssize_t n = read(fd, buf + got, content_len - got);
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            free(buf);
            return nullptr;
        }
        if (n == 0)
        {
            free(buf);
            return nullptr;
        }
        got += (usize)n;
    }
    buf[content_len] = '\0';
    *out_len         = content_len;
    return buf;
}

static char *lsp_read_message(usize *out_len)
{
    return lsp_read_message_fd(STDIN_FILENO, out_len);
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

static u32 lsp_symbol_kind(LspSymKind k)
{
    switch (k)
    {
        case LSP_SYM_PROC:
            return 12; // Function
        case LSP_SYM_STRUCT:
        case LSP_SYM_UNION:
            return 23; // Struct
        case LSP_SYM_ENUM:
            return 10; // Enum
        case LSP_SYM_ENUM_VARIANT:
            return 22; // EnumMember
        case LSP_SYM_FIELD:
            return 8; // Field
        case LSP_SYM_ALIAS:
            return 26; // TypeParameter
        case LSP_SYM_GLOBAL:
        case LSP_SYM_VAR:
        case LSP_SYM_PARAM:
            return 13; // Variable
    }
    return 13;
}

static u32 lsp_completion_kind(LspSymKind k)
{
    switch (k)
    {
        case LSP_SYM_PROC:
            return 3; // Function
        case LSP_SYM_STRUCT:
        case LSP_SYM_UNION:
            return 22; // Struct
        case LSP_SYM_ENUM:
            return 13; // Enum
        case LSP_SYM_ENUM_VARIANT:
            return 20; // EnumMember
        case LSP_SYM_FIELD:
            return 5; // Field
        case LSP_SYM_ALIAS:
            return 25; // TypeParameter
        case LSP_SYM_GLOBAL:
        case LSP_SYM_VAR:
        case LSP_SYM_PARAM:
            return 6; // Variable
    }
    return 6;
}

static void
lsp_handle_document_symbol(Arena *req_arena, const LspDoc *doc, Str id_raw)
{
    StrBuilder sb = sb_init(req_arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);
    sb_append_cstr(&sb, ",\"result\":[");

    if (doc != nullptr && doc->has_index)
    {
        Str  doc_path = { .ptr = doc->path, .len = strlen(doc->path) };
        bool first    = true;

        for (const LspEntry *e = doc->index.head; e != nullptr; e = e->next)
        {
            if (!e->is_def || !str_eq(e->path, doc_path))
            {
                continue;
            }
            if (e->kind == LSP_SYM_VAR || e->kind == LSP_SYM_PARAM)
            {
                continue;
            }

            if (!first)
            {
                sb_append_char(&sb, ',');
            }
            first = false;

            sb_append_cstr(&sb, "{\"name\":");
            sb_append_json_str(&sb, e->name);
            if (e->hover.len > 0)
            {
                sb_append_cstr(&sb, ",\"detail\":");
                sb_append_json_str(&sb, e->hover);
            }
            sb_append_fmt(
                &sb,
                ",\"kind\":%u,"
                "\"range\":{\"start\":{\"line\":%u,\"character\":%u},"
                "\"end\":{\"line\":%u,\"character\":%u}},"
                "\"selectionRange\":{\"start\":{\"line\":%u,\"character\":%u},"
                "\"end\":{\"line\":%u,\"character\":%u}}}",
                lsp_symbol_kind(e->kind),
                e->line,
                e->col,
                e->end_line,
                e->end_col,
                e->line,
                e->col,
                e->end_line,
                e->end_col
            );
        }
    }

    sb_append_cstr(&sb, "]}");
    lsp_send(sb_as_str(&sb));
}

static void lsp_handle_references(
    Arena        *req_arena,
    const LspDoc *doc,
    u32           line,
    u32           col,
    bool          include_decl,
    Str           id_raw
)
{
    StrBuilder sb = sb_init(req_arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);
    sb_append_cstr(&sb, ",\"result\":[");

    const LspEntry *target = lsp_find_entry(doc, line, col);
    if (target != nullptr && target->def_path.len > 0 && doc != nullptr &&
        doc->has_index)
    {
        bool first = true;
        for (const LspEntry *e = doc->index.head; e != nullptr; e = e->next)
        {
            if (e->is_def && !include_decl)
            {
                continue;
            }
            if (e->def_line != target->def_line ||
                e->def_col != target->def_col ||
                !str_eq(e->def_path, target->def_path))
            {
                continue;
            }

            // Deduplicate identical locations
            bool dup = false;
            for (const LspEntry *prev = doc->index.head; prev != e;
                 prev                 = prev->next)
            {
                if (prev->line == e->line && prev->col == e->col &&
                    str_eq(prev->path, e->path))
                {
                    dup = true;
                    break;
                }
            }
            if (dup)
            {
                continue;
            }

            if (!first)
            {
                sb_append_char(&sb, ',');
            }
            first = false;

            Str loc_uri = fs_path_to_uri(req_arena, e->path);
            sb_append_cstr(&sb, "{\"uri\":");
            sb_append_json_str(&sb, loc_uri);
            sb_append_fmt(
                &sb,
                ",\"range\":{\"start\":{\"line\":%u,\"character\":%u},"
                "\"end\":{\"line\":%u,\"character\":%u}}}",
                e->line,
                e->col,
                e->end_line,
                e->end_col
            );
        }
    }

    sb_append_cstr(&sb, "]}");
    lsp_send(sb_as_str(&sb));
}

static bool is_ident_char(char c)
{
    return isalnum((unsigned char)c) || c == '_';
}

static bool str_starts_with_ci(Str s, Str prefix)
{
    if (prefix.len == 0)
    {
        return true;
    }
    if (s.len < prefix.len)
    {
        return false;
    }
    for (usize i = 0; i < prefix.len; i++)
    {
        if (tolower((unsigned char)s.ptr[i]) !=
            tolower((unsigned char)prefix.ptr[i]))
        {
            return false;
        }
    }
    return true;
}

static usize lsp_pos_to_offset(const char *text, usize len, u32 line, u32 col)
{
    u32   cur_line = 0;
    usize i        = 0;
    while (i < len && cur_line < line)
    {
        if (text[i] == '\n')
        {
            cur_line++;
        }
        i++;
    }

    u32 cur_col = 0;
    while (i < len && text[i] != '\n' && cur_col < col)
    {
        unsigned char c = (unsigned char)text[i];
        if (c < 0x80U)
        {
            cur_col += 1;
            i += 1;
        }
        else if ((c & 0xE0U) == 0xC0U)
        {
            cur_col += 1;
            i += 2;
        }
        else if ((c & 0xF0U) == 0xE0U)
        {
            cur_col += 1;
            i += 3;
        }
        else
        {
            cur_col += 2;
            i += 4;
        }
    }
    return i <= len ? i : len;
}

static void emit_completion_item(
    StrBuilder *sb,
    bool       *first,
    Str         label,
    u32         kind,
    Str         detail
)
{
    if (!*first)
    {
        sb_append_char(sb, ',');
    }
    *first = false;

    sb_append_cstr(sb, "{\"label\":");
    sb_append_json_str(sb, label);
    sb_append_fmt(sb, ",\"kind\":%u", kind);
    if (detail.len > 0)
    {
        sb_append_cstr(sb, ",\"detail\":");
        sb_append_json_str(sb, detail);
    }
    sb_append_char(sb, '}');
}

static void lsp_handle_completion(
    Arena        *req_arena,
    const LspDoc *doc,
    u32           line,
    u32           col,
    Str           id_raw
)
{
    StrBuilder sb = sb_init(req_arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);
    sb_append_cstr(&sb, ",\"result\":{\"isIncomplete\":false,\"items\":[");

    bool first = true;

    if (doc != nullptr && doc->text != nullptr)
    {
        usize off   = lsp_pos_to_offset(doc->text, doc->text_len, line, col);
        usize start = off;
        while (start > 0 && is_ident_char(doc->text[start - 1]))
        {
            start--;
        }
        Str  prefix  = str_from_parts(doc->text + start, off - start);
        char trigger = start > 0 ? doc->text[start - 1] : '\0';

        if (trigger == '@')
        {
            static const struct
            {
                const char *name;
                const char *sig;
            } BUILTINS[] = {
                { "cast", "@cast(T, expr): T" },
                { "bit_cast", "@bit_cast(T, expr): T" },
                { "size_of", "@size_of(T): usize" },
                { "align_of", "@align_of(T): usize" },
                { "min", "@min(a, b)" },
                { "max", "@max(a, b)" },
                { "clamp", "@clamp(x, lo, hi)" },
                { "abs", "@abs(x)" },
                { "assert", "@assert(cond): void" },
                { "error_name", "@error_name(err): str" },
            };

            for (usize bi = 0; bi < sizeof(BUILTINS) / sizeof(BUILTINS[0]);
                 bi++)
            {
                Str nm = { .ptr = BUILTINS[bi].name,
                           .len = strlen(BUILTINS[bi].name) };
                if (str_starts_with_ci(nm, prefix))
                {
                    Str dt = { .ptr = BUILTINS[bi].sig,
                               .len = strlen(BUILTINS[bi].sig) };
                    emit_completion_item(&sb, &first, nm, 3, dt);
                }
            }
        }
        else if (trigger == '.')
        {
            bool has_lhs  = start >= 2 && is_ident_char(doc->text[start - 2]);
            Str  lhs_name = STR_EMPTY;
            if (has_lhs)
            {
                usize le = start - 1;
                usize ls = le;
                while (ls > 0 && is_ident_char(doc->text[ls - 1]))
                {
                    ls--;
                }
                lhs_name = str_from_parts(doc->text + ls, le - ls);
            }

            if (doc->has_index)
            {
                StrMap seen = strmap_init(req_arena);
                for (const LspEntry *e = doc->index.head; e != nullptr;
                     e                 = e->next)
                {
                    if (!e->is_def)
                    {
                        continue;
                    }
                    if (!has_lhs && e->kind != LSP_SYM_ENUM_VARIANT)
                    {
                        continue;
                    }
                    if (has_lhs && e->kind != LSP_SYM_FIELD &&
                        e->kind != LSP_SYM_ENUM_VARIANT &&
                        e->kind != LSP_SYM_PROC)
                    {
                        continue;
                    }
                    if (!str_starts_with_ci(e->name, prefix))
                    {
                        continue;
                    }
                    if (strmap_get_ptr(&seen, e->name) != nullptr)
                    {
                        continue;
                    }
                    strmap_put_ptr(&seen, e->name, (void *)1);
                    emit_completion_item(
                        &sb,
                        &first,
                        e->name,
                        lsp_completion_kind(e->kind),
                        e->hover
                    );
                }
            }

            if (has_lhs && lhs_name.len > 0)
            {
                if (str_starts_with_ci(STR_LIT("len"), prefix))
                {
                    emit_completion_item(
                        &sb,
                        &first,
                        STR_LIT("len"),
                        5,
                        STR_LIT("usize")
                    );
                }
                if (str_starts_with_ci(STR_LIT("ptr"), prefix))
                {
                    emit_completion_item(
                        &sb,
                        &first,
                        STR_LIT("ptr"),
                        5,
                        STR_LIT("pointer")
                    );
                }
            }
        }
        else
        {
            StrMap seen = strmap_init(req_arena);
            if (doc->has_index)
            {
                for (const LspEntry *e = doc->index.head; e != nullptr;
                     e                 = e->next)
                {
                    if (!e->is_def || e->kind == LSP_SYM_FIELD ||
                        e->kind == LSP_SYM_ENUM_VARIANT)
                    {
                        continue;
                    }
                    if (!str_starts_with_ci(e->name, prefix))
                    {
                        continue;
                    }
                    if (strmap_get_ptr(&seen, e->name) != nullptr)
                    {
                        continue;
                    }
                    strmap_put_ptr(&seen, e->name, (void *)1);
                    emit_completion_item(
                        &sb,
                        &first,
                        e->name,
                        lsp_completion_kind(e->kind),
                        e->hover
                    );
                }
            }

            static const char *const KEYWORDS[] = {
                "proc",     "struct", "union", "enum",     "type",   "let",
                "mut",      "const",  "if",    "else",     "while",  "loop",
                "for",      "switch", "break", "continue", "return", "defer",
                "errdefer", "try",    "catch", "import",   "extern", "pub",
                "pkg",      "and",    "or",    "true",     "false",  "nullptr",
            };
            for (usize ki = 0; ki < sizeof(KEYWORDS) / sizeof(KEYWORDS[0]);
                 ki++)
            {
                Str kw = { .ptr = KEYWORDS[ki], .len = strlen(KEYWORDS[ki]) };
                if (str_starts_with_ci(kw, prefix) &&
                    strmap_get_ptr(&seen, kw) == nullptr)
                {
                    strmap_put_ptr(&seen, kw, (void *)1);
                    emit_completion_item(
                        &sb,
                        &first,
                        kw,
                        14,
                        STR_LIT("keyword")
                    );
                }
            }

            static const char *const PRIM_TYPES[] = {
                "i8",   "i16",  "i32",  "i64",   "isize", "u8",
                "u16",  "u32",  "u64",  "usize", "f32",   "f64",
                "bool", "char", "void", "str",   "c_str", "c_int",
            };
            for (usize ti = 0; ti < sizeof(PRIM_TYPES) / sizeof(PRIM_TYPES[0]);
                 ti++)
            {
                Str pt = { .ptr = PRIM_TYPES[ti],
                           .len = strlen(PRIM_TYPES[ti]) };
                if (str_starts_with_ci(pt, prefix) &&
                    strmap_get_ptr(&seen, pt) == nullptr)
                {
                    strmap_put_ptr(&seen, pt, (void *)1);
                    emit_completion_item(
                        &sb,
                        &first,
                        pt,
                        25,
                        STR_LIT("builtin type")
                    );
                }
            }
        }
    }

    sb_append_cstr(&sb, "]}}");
    lsp_send(sb_as_str(&sb));
}

// === Phase 4: Signal Crash Recovery ===

static sigjmp_buf            g_crash_env;
static volatile sig_atomic_t g_crash_armed = 0;
static volatile sig_atomic_t g_crash_sig   = 0;

static void lsp_crash_handler(int sig)
{
    if (g_crash_armed)
    {
        g_crash_armed = 0;
        g_crash_sig   = sig;
        siglongjmp(g_crash_env, 1);
    }
    _exit(128 + sig);
}

static void lsp_install_crash_handlers(void)
{
    struct sigaction sa = {};
    sa.sa_handler       = lsp_crash_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_NODEFER;

    (void)sigaction(SIGSEGV, &sa, nullptr);
    (void)sigaction(SIGBUS, &sa, nullptr);
    (void)sigaction(SIGFPE, &sa, nullptr);
    (void)sigaction(SIGABRT, &sa, nullptr);
    (void)signal(SIGPIPE, SIG_IGN);
}

static void lsp_send_internal_error(Arena *arena, Str id_raw, int sig)
{
    if (id_raw.len == 0)
    {
        return;
    }
    StrBuilder sb = sb_init(arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);
    sb_append_fmt(
        &sb,
        ",\"error\":{\"code\":-32603,\"message\":\"Internal compiler fault "
        "(signal %d) recovered\"}}",
        sig
    );
    lsp_send(sb_as_str(&sb));
}

// Dispatches one parsed JSON-RPC message. Returns true if the worker should
// exit.
static bool lsp_dispatch_message(
    BuildPlan     *plan,
    LspState      *state,
    Arena         *req_arena,
    const JsonVal *root,
    int           *out_exit_code
)
{
    const JsonVal *id_val     = json_obj_get(root, "id");
    const JsonVal *method_val = json_obj_get(root, "method");
    const JsonVal *params     = json_obj_get(root, "params");

    if (method_val == nullptr || method_val->kind != JSON_STR)
    {
        return false;
    }

    Str method = method_val->sval;

    if (str_eq_cstr(method, "initialize") && id_val != nullptr)
    {
        StrBuilder sb = sb_init(req_arena);
        sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
        sb_append_str(&sb, id_val->raw);
        sb_append_cstr(
            &sb,
            ",\"result\":{\"capabilities\":{"
            "\"textDocumentSync\":1,"
            "\"documentFormattingProvider\":true,"
            "\"hoverProvider\":true,"
            "\"definitionProvider\":true,"
            "\"documentSymbolProvider\":true,"
            "\"referencesProvider\":true,"
            "\"completionProvider\":{\"triggerCharacters\":[\".\",\"@\"]}"
            "},\"serverInfo\":{\"name\":\"tinoc-lsp\",\"version\":\"0.1.0\"}}}"
        );
        lsp_send(sb_as_str(&sb));
        return false;
    }

    if (str_eq_cstr(method, "shutdown") && id_val != nullptr)
    {
        state->shutting_down = true;
        StrBuilder sb        = sb_init(req_arena);
        sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
        sb_append_str(&sb, id_val->raw);
        sb_append_cstr(&sb, ",\"result\":null}");
        lsp_send(sb_as_str(&sb));
        return false;
    }

    if (str_eq_cstr(method, "exit"))
    {
        *out_exit_code = state->shutting_down ? 0 : 1;
        return true;
    }

    if (str_eq_cstr(method, "initialized"))
    {
        return false;
    }

    // Optional test hooks for verifying Phase 4 crash recovery & auto-restart
    if (getenv("TINOC_LSP_TEST") != nullptr)
    {
        if (str_eq_cstr(method, "$/tinoc/testSignalCrash"))
        {
            (void)raise(SIGSEGV);
            return false;
        }
        if (str_eq_cstr(method, "$/tinoc/testHardCrash"))
        {
            _exit(139);
        }
    }

    if (str_eq_cstr(method, "textDocument/didOpen"))
    {
        const JsonVal *td   = json_obj_get(params, "textDocument");
        const JsonVal *uri  = json_obj_get(td, "uri");
        const JsonVal *text = json_obj_get(td, "text");
        if (uri != nullptr && uri->kind == JSON_STR && text != nullptr &&
            text->kind == JSON_STR)
        {
            LspDoc *doc = doc_upsert(state, uri->sval, text->sval);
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
                LspDoc *doc = doc_upsert(state, uri->sval, text->sval);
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
            LspDoc *doc = doc_find(state, uri->sval);
            lsp_check_and_publish(plan, doc);
        }
    }
    else if (str_eq_cstr(method, "textDocument/didClose"))
    {
        const JsonVal *td  = json_obj_get(params, "textDocument");
        const JsonVal *uri = json_obj_get(td, "uri");
        if (uri != nullptr && uri->kind == JSON_STR)
        {
            doc_remove(state, uri->sval);
            lsp_publish_diag(req_arena, uri->sval, nullptr);
        }
    }
    else if (str_eq_cstr(method, "textDocument/formatting") &&
             id_val != nullptr)
    {
        const JsonVal *td  = json_obj_get(params, "textDocument");
        const JsonVal *uri = json_obj_get(td, "uri");
        LspDoc        *doc = (uri != nullptr && uri->kind == JSON_STR)
                                 ? doc_find(state, uri->sval)
                                 : nullptr;
        lsp_handle_formatting(req_arena, plan, doc, id_val->raw);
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
                                  ? doc_find(state, uri->sval)
                                  : nullptr;
        u32 ln  = (line != nullptr && line->kind == JSON_NUM && line->ival >= 0)
                      ? (u32)line->ival
                      : 0;
        u32 col = (ch != nullptr && ch->kind == JSON_NUM && ch->ival >= 0)
                      ? (u32)ch->ival
                      : 0;
        if (str_eq_cstr(method, "textDocument/hover"))
        {
            lsp_handle_hover(req_arena, doc, ln, col, id_val->raw);
        }
        else
        {
            lsp_handle_definition(req_arena, doc, ln, col, id_val->raw);
        }
    }
    else if (str_eq_cstr(method, "textDocument/documentSymbol") &&
             id_val != nullptr)
    {
        const JsonVal *td  = json_obj_get(params, "textDocument");
        const JsonVal *uri = json_obj_get(td, "uri");
        LspDoc        *doc = (uri != nullptr && uri->kind == JSON_STR)
                                 ? doc_find(state, uri->sval)
                                 : nullptr;
        lsp_handle_document_symbol(req_arena, doc, id_val->raw);
    }
    else if (str_eq_cstr(method, "textDocument/references") &&
             id_val != nullptr)
    {
        const JsonVal *td   = json_obj_get(params, "textDocument");
        const JsonVal *uri  = json_obj_get(td, "uri");
        const JsonVal *pos  = json_obj_get(params, "position");
        const JsonVal *line = json_obj_get(pos, "line");
        const JsonVal *ch   = json_obj_get(pos, "character");
        const JsonVal *ctx  = json_obj_get(params, "context");
        const JsonVal *inc  = json_obj_get(ctx, "includeDeclaration");
        LspDoc        *doc  = (uri != nullptr && uri->kind == JSON_STR)
                                  ? doc_find(state, uri->sval)
                                  : nullptr;
        u32  ln = (line != nullptr && line->kind == JSON_NUM && line->ival >= 0)
                      ? (u32)line->ival
                      : 0;
        u32  col = (ch != nullptr && ch->kind == JSON_NUM && ch->ival >= 0)
                       ? (u32)ch->ival
                       : 0;
        bool include_decl =
            (inc != nullptr && inc->kind == JSON_BOOL) ? inc->bval : true;
        lsp_handle_references(
            req_arena,
            doc,
            ln,
            col,
            include_decl,
            id_val->raw
        );
    }
    else if (str_eq_cstr(method, "textDocument/completion") &&
             id_val != nullptr)
    {
        const JsonVal *td   = json_obj_get(params, "textDocument");
        const JsonVal *uri  = json_obj_get(td, "uri");
        const JsonVal *pos  = json_obj_get(params, "position");
        const JsonVal *line = json_obj_get(pos, "line");
        const JsonVal *ch   = json_obj_get(pos, "character");
        LspDoc        *doc  = (uri != nullptr && uri->kind == JSON_STR)
                                  ? doc_find(state, uri->sval)
                                  : nullptr;
        u32 ln  = (line != nullptr && line->kind == JSON_NUM && line->ival >= 0)
                      ? (u32)line->ival
                      : 0;
        u32 col = (ch != nullptr && ch->kind == JSON_NUM && ch->ival >= 0)
                      ? (u32)ch->ival
                      : 0;
        lsp_handle_completion(req_arena, doc, ln, col, id_val->raw);
    }
    else if (id_val != nullptr)
    {
        StrBuilder sb = sb_init(req_arena);
        sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
        sb_append_str(&sb, id_val->raw);
        sb_append_cstr(
            &sb,
            ",\"error\":{\"code\":-32601,\"message\":\"Method not found\"}}"
        );
        lsp_send(sb_as_str(&sb));
    }

    return false;
}

static int lsp_worker_main(BuildPlan *plan)
{
    lsp_install_crash_handlers();

    LspState state     = {};
    int      exit_code = 0;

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

        const JsonVal *id_val   = json_obj_get(root, "id");
        Str            saved_id = id_val != nullptr ? id_val->raw : STR_EMPTY;
        bool           should_exit = false;

        g_crash_sig   = 0;
        g_crash_armed = 1;
        if (sigsetjmp(g_crash_env, 1) == 0)
        {
            should_exit = lsp_dispatch_message(
                plan,
                &state,
                &req_arena,
                root,
                &exit_code
            );
            g_crash_armed = 0;
        }
        else
        {
            g_crash_armed = 0;
            diag_trap_end();
            sema_set_lsp_index(nullptr);
            (void)fprintf(
                stderr,
                "[tinoc-lsp] recovered from signal %d during request\n",
                (int)g_crash_sig
            );
            lsp_send_internal_error(&req_arena, saved_id, (int)g_crash_sig);
        }

        arena_destroy(&req_arena);
        free(raw);

        if (should_exit)
        {
            break;
        }
    }

    state_destroy(&state);
    return exit_code;
}

// === Phase 4: Stateful Auto-Restart Supervisor ===

enum
{
    LSP_MAX_RESTARTS   = 5,
    LSP_RESTART_WINDOW = 10, // seconds
};

typedef struct
{
    char    *init_raw;
    usize    init_len;
    bool     saw_initialized;
    bool     saw_exit;
    LspState mirror;
    double   restart_times[LSP_MAX_RESTARTS];
    usize    restart_count;
} SupervisorState;

static double lsp_now_sec(void)
{
    struct timespec ts = {};
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static bool supervisor_can_restart(SupervisorState *sup)
{
    double now    = lsp_now_sec();
    usize  recent = 0;
    for (usize i = 0; i < sup->restart_count; i++)
    {
        if (now - sup->restart_times[i] <= (double)LSP_RESTART_WINDOW)
        {
            sup->restart_times[recent++] = sup->restart_times[i];
        }
    }
    sup->restart_count = recent;
    if (sup->restart_count >= LSP_MAX_RESTARTS)
    {
        return false;
    }
    sup->restart_times[sup->restart_count++] = now;
    return true;
}

static void supervisor_track_client_msg(
    SupervisorState *sup,
    const char      *raw,
    usize            raw_len
)
{
    Arena      a  = arena_create(mb(1));
    JsonParser jp = { .arena = &a, .p = raw, .end = raw + raw_len };
    JsonVal   *rt = json_parse_val(&jp);
    if (rt == nullptr || rt->kind != JSON_OBJ)
    {
        arena_destroy(&a);
        return;
    }

    const JsonVal *mv     = json_obj_get(rt, "method");
    const JsonVal *params = json_obj_get(rt, "params");
    if (mv == nullptr || mv->kind != JSON_STR)
    {
        arena_destroy(&a);
        return;
    }

    Str method = mv->sval;
    if (str_eq_cstr(method, "initialize"))
    {
        free(sup->init_raw);
        sup->init_raw = (char *)malloc(raw_len + 1);
        if (sup->init_raw != nullptr)
        {
            memcpy(sup->init_raw, raw, raw_len);
            sup->init_raw[raw_len] = '\0';
            sup->init_len          = raw_len;
        }
    }
    else if (str_eq_cstr(method, "initialized"))
    {
        sup->saw_initialized = true;
    }
    else if (str_eq_cstr(method, "exit"))
    {
        sup->saw_exit = true;
    }
    else if (str_eq_cstr(method, "textDocument/didOpen"))
    {
        const JsonVal *td   = json_obj_get(params, "textDocument");
        const JsonVal *uri  = json_obj_get(td, "uri");
        const JsonVal *text = json_obj_get(td, "text");
        if (uri != nullptr && uri->kind == JSON_STR && text != nullptr &&
            text->kind == JSON_STR)
        {
            (void)doc_upsert(&sup->mirror, uri->sval, text->sval);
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
                (void)doc_upsert(&sup->mirror, uri->sval, text->sval);
            }
        }
    }
    else if (str_eq_cstr(method, "textDocument/didClose"))
    {
        const JsonVal *td  = json_obj_get(params, "textDocument");
        const JsonVal *uri = json_obj_get(td, "uri");
        if (uri != nullptr && uri->kind == JSON_STR)
        {
            doc_remove(&sup->mirror, uri->sval);
        }
    }

    arena_destroy(&a);
}

static bool supervisor_spawn_worker(
    BuildPlan *plan,
    pid_t     *out_pid,
    int       *out_to_worker,
    int       *out_from_worker
)
{
    int to_w[2]   = { -1, -1 };
    int from_w[2] = { -1, -1 };
    if (pipe(to_w) != 0)
    {
        return false;
    }
    if (pipe(from_w) != 0)
    {
        (void)close(to_w[0]);
        (void)close(to_w[1]);
        return false;
    }

    pid_t pid = fork();
    if (pid < 0)
    {
        (void)close(to_w[0]);
        (void)close(to_w[1]);
        (void)close(from_w[0]);
        (void)close(from_w[1]);
        return false;
    }

    if (pid == 0)
    {
        (void)dup2(to_w[0], STDIN_FILENO);
        (void)dup2(from_w[1], STDOUT_FILENO);
        (void)close(to_w[0]);
        (void)close(to_w[1]);
        (void)close(from_w[0]);
        (void)close(from_w[1]);
        _exit(lsp_worker_main(plan));
    }

    (void)close(to_w[0]);
    (void)close(from_w[1]);
    *out_pid         = pid;
    *out_to_worker   = to_w[1];
    *out_from_worker = from_w[0];
    return true;
}

static bool supervisor_replay_session(
    const SupervisorState *sup,
    int                    to_worker,
    int                    from_worker
)
{
    if (sup->init_raw != nullptr && sup->init_len > 0)
    {
        Str init_s = { .ptr = sup->init_raw, .len = sup->init_len };
        if (!lsp_send_fd(to_worker, init_s))
        {
            return false;
        }
        // Consume & discard the replayed initialize response so the editor
        // never sees a duplicate response ID.
        usize resp_len = 0;
        char *resp     = lsp_read_message_fd(from_worker, &resp_len);
        if (resp == nullptr)
        {
            return false;
        }
        free(resp);
    }

    if (sup->saw_initialized)
    {
        Str notif = STR_LIT(
            "{\"jsonrpc\":\"2.0\",\"method\":\"initialized\","
            "\"params\":{}}"
        );
        if (!lsp_send_fd(to_worker, notif))
        {
            return false;
        }
    }

    Arena replay_arena = arena_create(mb(2));
    for (usize i = 0; i < sup->mirror.count; i++)
    {
        const LspDoc *doc = &sup->mirror.docs[i];
        if (doc->uri == nullptr || doc->text == nullptr)
        {
            continue;
        }
        StrBuilder sb = sb_init(&replay_arena);
        sb_append_cstr(
            &sb,
            "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\","
            "\"params\":{\"textDocument\":{\"uri\":"
        );
        sb_append_json_str(
            &sb,
            (Str){ .ptr = doc->uri, .len = strlen(doc->uri) }
        );
        sb_append_cstr(
            &sb,
            ",\"languageId\":\"tinoc\",\"version\":1,\"text\":"
        );
        sb_append_json_str(
            &sb,
            (Str){ .ptr = doc->text, .len = doc->text_len }
        );
        sb_append_cstr(&sb, "}}}");

        if (!lsp_send_fd(to_worker, sb_as_str(&sb)))
        {
            arena_destroy(&replay_arena);
            return false;
        }
        // Drain the worker's publishDiagnostics from replay and forward to
        // editor
        usize diag_len = 0;
        char *diag_msg = lsp_read_message_fd(from_worker, &diag_len);
        if (diag_msg != nullptr)
        {
            (void)lsp_send_fd(
                STDOUT_FILENO,
                (Str){ .ptr = diag_msg, .len = diag_len }
            );
            free(diag_msg);
        }
    }
    arena_destroy(&replay_arena);
    return true;
}

int tinoc_lsp_main(BuildPlan *plan)
{
    (void)signal(SIGPIPE, SIG_IGN);

    SupervisorState sup         = {};
    pid_t           worker_pid  = -1;
    int             to_worker   = -1;
    int             from_worker = -1;
    bool            client_eof  = false;
    int             final_code  = 0;

    if (!supervisor_spawn_worker(plan, &worker_pid, &to_worker, &from_worker))
    {
        // Fallback: run directly without supervisor if fork() is unavailable
        return lsp_worker_main(plan);
    }

    for (;;)
    {
        struct pollfd pfds[2] = {
            { .fd = client_eof ? -1 : STDIN_FILENO, .events = POLLIN },
            { .fd = from_worker, .events = POLLIN },
        };

        int pr = poll(pfds, 2, -1);
        if (pr < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            break;
        }

        // 1. Forward worker -> editor
        if ((pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0)
        {
            usize wlen = 0;
            char *wmsg = lsp_read_message_fd(from_worker, &wlen);
            if (wmsg != nullptr)
            {
                (
                    void
                )lsp_send_fd(STDOUT_FILENO, (Str){ .ptr = wmsg, .len = wlen });
                free(wmsg);
                continue;
            }

            // Worker closed stdout / crashed
            (void)close(to_worker);
            (void)close(from_worker);
            to_worker   = -1;
            from_worker = -1;

            int status = 0;
            (void)waitpid(worker_pid, &status, 0);
            worker_pid = -1;

            if (sup.saw_exit || client_eof)
            {
                final_code = WIFEXITED(status) ? WEXITSTATUS(status) : 0;
                break;
            }

            if (!supervisor_can_restart(&sup))
            {
                (void)fprintf(
                    stderr,
                    "[tinoc-lsp] crash loop detected (%d restarts in %ds), "
                    "stopping\n",
                    LSP_MAX_RESTARTS,
                    LSP_RESTART_WINDOW
                );
                final_code = 1;
                break;
            }

            (void)fprintf(
                stderr,
                "[tinoc-lsp] worker exited unexpectedly (status=%d), "
                "restarting...\n",
                status
            );

            if (!supervisor_spawn_worker(
                    plan,
                    &worker_pid,
                    &to_worker,
                    &from_worker
                ) ||
                !supervisor_replay_session(&sup, to_worker, from_worker))
            {
                final_code = 1;
                break;
            }
            continue;
        }

        // 2. Forward editor -> worker
        if (!client_eof &&
            (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) != 0)
        {
            usize clen = 0;
            char *cmsg = lsp_read_message_fd(STDIN_FILENO, &clen);
            if (cmsg == nullptr)
            {
                client_eof = true;
                (void)close(to_worker);
                to_worker = -1;
                continue;
            }

            supervisor_track_client_msg(&sup, cmsg, clen);
            bool ok = lsp_send_fd(to_worker, (Str){ .ptr = cmsg, .len = clen });
            free(cmsg);
            if (!ok)
            {
                // Worker pipe broke; next poll iteration triggers auto-restart
                continue;
            }
        }
    }

    if (to_worker >= 0)
    {
        (void)close(to_worker);
    }
    if (from_worker >= 0)
    {
        (void)close(from_worker);
    }
    if (worker_pid > 0)
    {
        (void)waitpid(worker_pid, nullptr, 0);
    }
    free(sup.init_raw);
    state_destroy(&sup.mirror);
    return final_code;
}
