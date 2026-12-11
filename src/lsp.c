#ifndef TINOC_UNITY_BUILD
#include "lsp.h"
#include "arena.h"
#include "cli.h"
#include "diag.h"
#include "fmt.h"
#include "sema.h"
#include "str.h"
#include "tncc.h"
#endif

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <strings.h>
#endif
#include <sys/stat.h>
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
        if ((unsigned char)ch < 0x20U)
        {
            return false;
        }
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
                    if (cp >= 0xD800U && cp <= 0xDBFFU)
                    {
                        bool paired = false;
                        if (jp->end - jp->p >= 6 && jp->p[0] == '\\' &&
                            jp->p[1] == 'u')
                        {
                            const char *saved = jp->p;
                            jp->p += 2;
                            u32 low = 0;
                            if (json_parse_hex4(jp, &low) && low >= 0xDC00U &&
                                low <= 0xDFFFU)
                            {
                                cp = 0x10000U +
                                     (((cp - 0xD800U) << 10) | (low - 0xDC00U));
                                paired = true;
                            }
                            else
                            {
                                jp->p = saved;
                            }
                        }
                        if (!paired)
                        {
                            cp = 0xFFFDU;
                        }
                    }
                    else if (cp >= 0xDC00U && cp <= 0xDFFFU)
                    {
                        cp = 0xFFFDU;
                    }
                    sb_append_utf8(&sb, cp);
                    break;
                }
            default:
                return false;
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

constexpr int JSON_MAX_DEPTH = 128;

static JsonVal *json_parse_val_depth(JsonParser *jp, int depth);

static JsonVal *json_parse_val_depth(JsonParser *jp, int depth)
{
    if (depth > JSON_MAX_DEPTH)
    {
        return nullptr;
    }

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
            JsonVal *fv = json_parse_val_depth(jp, depth + 1);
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
                if (jp->p >= jp->end || *jp->p == '}')
                {
                    return nullptr;
                }
            }
            else if (jp->p >= jp->end || *jp->p != '}')
            {
                return nullptr;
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
            JsonVal *iv = json_parse_val_depth(jp, depth + 1);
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
                if (jp->p >= jp->end || *jp->p == ']')
                {
                    return nullptr;
                }
            }
            else if (jp->p >= jp->end || *jp->p != ']')
            {
                return nullptr;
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
            if (jp->p >= jp->end || !isdigit((unsigned char)*jp->p))
            {
                return nullptr;
            }
        }
        u64  num      = 0;
        bool overflow = false;
        u64  limit    = neg ? ((u64)INT64_MAX + 1ULL) : (u64)INT64_MAX;
        if (*jp->p == '0')
        {
            jp->p++;
            if (jp->p < jp->end && isdigit((unsigned char)*jp->p))
            {
                return nullptr;
            }
        }
        else
        {
            while (jp->p < jp->end && isdigit((unsigned char)*jp->p))
            {
                u64 digit = (u64)(*jp->p - '0');
                if (!overflow)
                {
                    if (num > (limit - digit) / 10ULL)
                    {
                        overflow = true;
                        num      = limit;
                    }
                    else
                    {
                        num = num * 10ULL + digit;
                    }
                }
                jp->p++;
            }
        }
        if (jp->p < jp->end && *jp->p == '.')
        {
            jp->p++;
            if (jp->p >= jp->end || !isdigit((unsigned char)*jp->p))
            {
                return nullptr;
            }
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
            if (jp->p >= jp->end || !isdigit((unsigned char)*jp->p))
            {
                return nullptr;
            }
            while (jp->p < jp->end && isdigit((unsigned char)*jp->p))
            {
                jp->p++;
            }
        }
        if (neg)
        {
            v->ival = (num >= (u64)INT64_MAX + 1ULL) ? INT64_MIN : -(i64)num;
        }
        else
        {
            v->ival = (i64)num;
        }
        v->raw = str_from_parts(start, (usize)(jp->p - start));
        return v;
    }

    return nullptr;
}

static JsonVal *json_parse_val(JsonParser *jp)
{
    JsonVal *v = json_parse_val_depth(jp, 0);
    if (v == nullptr)
    {
        return nullptr;
    }
    json_skip_ws(jp);
    if (jp->p != jp->end)
    {
        return nullptr;
    }
    return v;
}

static u32 json_u32_clamped(const JsonVal *v, u32 fallback)
{
    if (v == nullptr || v->kind != JSON_NUM || v->ival < 0)
    {
        return fallback;
    }
    if ((u64)v->ival > (u64)UINT32_MAX)
    {
        return UINT32_MAX;
    }
    return (u32)v->ival;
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
        if (c >= 0x80U)
        {
            usize rem = s.len - i;
            if (c >= 0xC2U && c <= 0xDFU && rem >= 2)
            {
                unsigned char b1 = (unsigned char)s.ptr[i + 1];
                if ((b1 & 0xC0U) == 0x80U)
                {
                    sb_append_char(sb, (char)c);
                    sb_append_char(sb, (char)b1);
                    i += 1;
                    continue;
                }
            }
            else if (c >= 0xE0U && c <= 0xEFU && rem >= 3)
            {
                unsigned char b1 = (unsigned char)s.ptr[i + 1];
                unsigned char b2 = (unsigned char)s.ptr[i + 2];
                if ((b1 & 0xC0U) == 0x80U && (b2 & 0xC0U) == 0x80U &&
                    !(c == 0xE0U && b1 < 0xA0U) && !(c == 0xEDU && b1 >= 0xA0U))
                {
                    sb_append_char(sb, (char)c);
                    sb_append_char(sb, (char)b1);
                    sb_append_char(sb, (char)b2);
                    i += 2;
                    continue;
                }
            }
            else if (c >= 0xF0U && c <= 0xF4U && rem >= 4)
            {
                unsigned char b1 = (unsigned char)s.ptr[i + 1];
                unsigned char b2 = (unsigned char)s.ptr[i + 2];
                unsigned char b3 = (unsigned char)s.ptr[i + 3];
                if ((b1 & 0xC0U) == 0x80U && (b2 & 0xC0U) == 0x80U &&
                    (b3 & 0xC0U) == 0x80U && !(c == 0xF0U && b1 < 0x90U) &&
                    !(c == 0xF4U && b1 >= 0x90U))
                {
                    sb_append_char(sb, (char)c);
                    sb_append_char(sb, (char)b1);
                    sb_append_char(sb, (char)b2);
                    sb_append_char(sb, (char)b3);
                    i += 3;
                    continue;
                }
            }
            sb_append_utf8(sb, 0xFFFDU);
            continue;
        }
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

constexpr usize LSP_MAX_CONTENT_LEN  = 64ULL * 1024ULL * 1024ULL;
constexpr usize LSP_MAX_DOC_BYTES    = 64ULL * 1024ULL * 1024ULL;
constexpr usize LSP_MAX_HEADER_LINE  = 8192;
constexpr usize LSP_MAX_HEADER_LINES = 32;
constexpr usize LSP_WQ_MAX_BYTES     = 64ULL * 1024ULL * 1024ULL;
constexpr int   LSP_DEBOUNCE_MS      = 40;

static void lsp_set_nonblock(int fd)
{
    if (fd < 0)
    {
        return;
    }
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0 && (flags & O_NONBLOCK) == 0)
    {
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

typedef struct
{
    char *buf;
    usize head;
    usize len;
    usize cap;
} LspWriteQueue;

static void lsp_wq_clear(LspWriteQueue *q)
{
    q->head = 0;
    q->len  = 0;
}

static void lsp_wq_free(LspWriteQueue *q)
{
    free(q->buf);
    *q = (LspWriteQueue){};
}

static bool lsp_wq_enqueue_raw(LspWriteQueue *q, const void *data, usize n)
{
    if (n == 0)
    {
        return true;
    }
    if (q->len > LSP_WQ_MAX_BYTES || n > LSP_WQ_MAX_BYTES - q->len)
    {
        return false;
    }
    if (q->head + q->len + n > q->cap)
    {
        if (q->head > 0)
        {
            if (q->len > 0)
            {
                memmove(q->buf, q->buf + q->head, q->len);
            }
            q->head = 0;
        }
        if (q->len + n > q->cap)
        {
            usize needed  = q->len + n;
            usize new_cap = q->cap == 0 ? 16384 : q->cap;
            while (new_cap < needed)
            {
                if (new_cap >= LSP_WQ_MAX_BYTES / 2)
                {
                    new_cap = LSP_WQ_MAX_BYTES;
                    break;
                }
                new_cap *= 2;
            }
            if (new_cap < needed)
            {
                return false;
            }
            char *g = (char *)realloc(q->buf, new_cap);
            if (g == nullptr)
            {
                return false;
            }
            q->buf = g;
            q->cap = new_cap;
        }
    }
    memcpy(q->buf + q->head + q->len, data, n);
    q->len += n;
    return true;
}

static usize lsp_wq_frame_bytes(usize payload_len)
{
    char hdr[64] = {};
    int  hlen =
        snprintf(hdr, sizeof(hdr), "Content-Length: %zu\r\n\r\n", payload_len);
    if (hlen <= 0)
    {
        return ~(usize)0;
    }
    if (payload_len > (~(usize)0) - (usize)hlen)
    {
        return ~(usize)0;
    }
    return (usize)hlen + payload_len;
}

static bool lsp_wq_enqueue_frame(LspWriteQueue *q, Str payload)
{
    char hdr[64] = {};
    int  hlen =
        snprintf(hdr, sizeof(hdr), "Content-Length: %zu\r\n\r\n", payload.len);
    if (hlen <= 0)
    {
        return false;
    }
    usize total = (usize)hlen + payload.len;
    if (q->len > LSP_WQ_MAX_BYTES || total > LSP_WQ_MAX_BYTES - q->len)
    {
        return false;
    }
    if (!lsp_wq_enqueue_raw(q, hdr, (usize)hlen))
    {
        return false;
    }
    if (payload.len > 0 && !lsp_wq_enqueue_raw(q, payload.ptr, payload.len))
    {
        q->len -= (usize)hlen;
        return false;
    }
    return true;
}

static bool lsp_wq_flush(LspWriteQueue *q, int fd)
{
    if (fd < 0)
    {
        return false;
    }
    while (q->len > 0)
    {
        ssize_t n = write(fd, q->buf + q->head, q->len);
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK)
            {
                break;
            }
            return false;
        }
        if (n == 0)
        {
            return false;
        }
        q->head += (usize)n;
        q->len -= (usize)n;
    }
    if (q->len == 0)
    {
        q->head = 0;
    }
    else if (q->head >= 65536 && q->head >= q->cap / 2)
    {
        memmove(q->buf, q->buf + q->head, q->len);
        q->head = 0;
    }
    return true;
}

typedef enum
{
    LSP_FR_HDR = 0,
    LSP_FR_BODY,
} LspFrameState;

typedef struct
{
    int           fd;
    char         *buf;
    usize         head;
    usize         len;
    usize         cap;
    LspFrameState state;
    usize         content_len;
    bool          got_len;
    usize         header_lines;
    bool          eof;
    bool          error;
} LspFrameReader;

static void lsp_fr_init(LspFrameReader *r, int fd)
{
    *r    = (LspFrameReader){};
    r->fd = fd;
}

static void lsp_fr_reset(LspFrameReader *r, int fd)
{
    r->fd           = fd;
    r->head         = 0;
    r->len          = 0;
    r->state        = LSP_FR_HDR;
    r->content_len  = 0;
    r->got_len      = false;
    r->header_lines = 0;
    r->eof          = false;
    r->error        = false;
}

static void lsp_fr_free(LspFrameReader *r)
{
    free(r->buf);
    *r    = (LspFrameReader){};
    r->fd = -1;
}

static bool lsp_fr_pump(LspFrameReader *r)
{
    if (r->fd < 0 || r->eof || r->error)
    {
        return false;
    }
    constexpr usize MAX_BUF_BYTES = LSP_MAX_CONTENT_LEN + 65536ULL;
    usize           total_read    = 0;
    while (total_read < 262144ULL)
    {
        if (r->len == 0)
        {
            r->head = 0;
        }
        else if (r->head > 0 &&
                 (r->head + r->len == r->cap || r->head >= 65536ULL))
        {
            memmove(r->buf, r->buf + r->head, r->len);
            r->head = 0;
        }

        if (r->cap - (r->head + r->len) < 4096ULL)
        {
            if (r->head > 0)
            {
                if (r->len > 0)
                {
                    memmove(r->buf, r->buf + r->head, r->len);
                }
                r->head = 0;
            }
            if (r->cap - r->len < 4096ULL)
            {
                if (r->len >= MAX_BUF_BYTES)
                {
                    r->error = true;
                    return false;
                }
                usize new_cap = r->cap == 0 ? 16384ULL : r->cap * 2;
                if (new_cap < r->len + 4096ULL)
                {
                    new_cap = r->len + 4096ULL;
                }
                if (new_cap > MAX_BUF_BYTES)
                {
                    new_cap = MAX_BUF_BYTES;
                }
                char *g = (char *)realloc(r->buf, new_cap);
                if (g == nullptr)
                {
                    r->error = true;
                    return false;
                }
                r->buf = g;
                r->cap = new_cap;
            }
        }

        usize   avail = r->cap - (r->head + r->len);
        ssize_t n     = read(r->fd, r->buf + r->head + r->len, avail);
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK)
            {
                return true;
            }
            r->error = true;
            return false;
        }
        if (n == 0)
        {
            r->eof = true;
            return false;
        }
        r->len += (usize)n;
        total_read += (usize)n;
    }
    return true;
}

static bool lsp_fr_prepare_frame(LspFrameReader *r, usize *out_len)
{
    if (r->error)
    {
        return false;
    }
    for (;;)
    {
        if (r->state == LSP_FR_HDR)
        {
            if (r->len == 0)
            {
                return false;
            }
            const char *base = r->buf + r->head;
            const char *nl   = (const char *)memchr(base, '\n', r->len);
            if (nl == nullptr)
            {
                if (r->len >= LSP_MAX_HEADER_LINE)
                {
                    r->error = true;
                }
                return false;
            }
            usize line_len = (usize)(nl - base) + 1;
            if (line_len >= LSP_MAX_HEADER_LINE)
            {
                r->error = true;
                return false;
            }
            char line[LSP_MAX_HEADER_LINE];
            memcpy(line, base, line_len);
            line[line_len] = '\0';

            r->head += line_len;
            r->len -= line_len;
            if (r->len == 0)
            {
                r->head = 0;
            }

            if (strcmp(line, "\r\n") == 0 || strcmp(line, "\n") == 0)
            {
                if (!r->got_len)
                {
                    r->error = true;
                    return false;
                }
                r->state = LSP_FR_BODY;
                continue;
            }

            r->header_lines++;
            if (r->header_lines > LSP_MAX_HEADER_LINES)
            {
                r->error = true;
                return false;
            }

            if (strncasecmp(line, "Content-Length:", 15) == 0)
            {
                if (r->got_len)
                {
                    r->error = true;
                    return false;
                }
                const char *p = line + 15;
                while (*p == ' ' || *p == '\t')
                {
                    p++;
                }
                if (!isdigit((unsigned char)*p))
                {
                    r->error = true;
                    return false;
                }
                errno                     = 0;
                char              *endptr = nullptr;
                unsigned long long parsed = strtoull(p, &endptr, 10);
                if (errno == ERANGE || endptr == p ||
                    parsed > LSP_MAX_CONTENT_LEN)
                {
                    r->error = true;
                    return false;
                }
                while (*endptr == ' ' || *endptr == '\t')
                {
                    endptr++;
                }
                if (*endptr == '\r')
                {
                    if (endptr[1] != '\n' || endptr[2] != '\0')
                    {
                        r->error = true;
                        return false;
                    }
                }
                else if (*endptr != '\n' || endptr[1] != '\0')
                {
                    r->error = true;
                    return false;
                }
                r->content_len = (usize)parsed;
                r->got_len     = true;
            }
            continue;
        }

        // LSP_FR_BODY
        if (r->len < r->content_len)
        {
            return false;
        }
        if (out_len != nullptr)
        {
            *out_len = r->content_len;
        }
        return true;
    }
}

static void lsp_fr_discard_frame(LspFrameReader *r)
{
    if (r->state != LSP_FR_BODY || r->len < r->content_len)
    {
        return;
    }
    r->head += r->content_len;
    r->len -= r->content_len;
    if (r->len == 0)
    {
        r->head = 0;
    }
    r->state        = LSP_FR_HDR;
    r->content_len  = 0;
    r->got_len      = false;
    r->header_lines = 0;
}

static char *lsp_fr_next_frame(LspFrameReader *r, usize *out_len)
{
    usize frame_len = 0;
    if (!lsp_fr_prepare_frame(r, &frame_len))
    {
        return nullptr;
    }
    char *out = (char *)malloc(frame_len + 1);
    if (out == nullptr)
    {
        r->error = true;
        return nullptr;
    }
    if (frame_len > 0)
    {
        memcpy(out, r->buf + r->head, frame_len);
    }
    out[frame_len] = '\0';
    *out_len       = frame_len;

    lsp_fr_discard_frame(r);
    return out;
}

static double lsp_now_sec(void)
{
    struct timespec ts = {};
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static usize lsp_pos_to_offset(const char *text, usize len, u32 line, u32 col);

// === URI decoding & open document store ===

enum
{
    LSP_CANCEL_RING_CAP = 64,
};

typedef struct
{
    char *ids[LSP_CANCEL_RING_CAP];
    usize head;
} CancelledIdSet;

typedef struct
{
    char *raw;
    usize len;
} LspPendingMsg;

typedef struct
{
    LspPendingMsg *items;
    usize          head;
    usize          count;
    usize          cap;
} LspPendingQueue;

typedef struct
{
    char    *uri;
    char    *path;
    char    *text;
    usize    text_len;
    i64      version;
    bool     has_version;
    u64      export_hash;
    bool     has_export_hash;
    char   **imports;
    usize    import_count;
    u32     *line_starts; // Lazily built byte offset of each line start
    u32      line_count;
    Arena   *index_arena;
    LspIndex index;
    bool     has_index;
    bool     dirty;
    bool     quarantined;
    double   dirty_since;
    DiagList last_diags;
    char   **last_foreign_uris;
    usize    last_foreign_count;
} LspDoc;

typedef struct
{
    Str        name;
    Str        path;
    LspSymKind kind;
    u32        line;
    u32        col;
    u32        end_col;
} WsSymbol;

typedef struct
{
    LspDoc         *docs;
    usize           count;
    usize           cap;
    StrMap          docs_by_uri;  // heap-backed: uri -> (u64)doc_index
    StrMap          docs_by_path; // heap-backed: fs_path -> (u64)doc_index
    char           *workspace_root;
    StrMap          uri_cache; // heap-backed: fs_path -> heap char* uri
    Arena           ws_arena;
    WsSymbol       *ws_syms;
    usize           ws_sym_count;
    usize           ws_sym_cap;
    bool            ws_indexed;
    bool            initialized;
    bool            shutting_down;
    CancelledIdSet  cancelled;
    Str             active_req_id;
    volatile int    cancel_flag;
    LspFrameReader *reader;
    LspPendingQueue pending_msgs;
} LspState;

static void cancelled_set_add(CancelledIdSet *s, Str id_raw)
{
    if (id_raw.len == 0)
    {
        return;
    }
    for (usize i = 0; i < LSP_CANCEL_RING_CAP; i++)
    {
        if (s->ids[i] != nullptr && str_eq_cstr(id_raw, s->ids[i]))
        {
            return;
        }
    }
    char *copy = (char *)malloc(id_raw.len + 1);
    if (copy == nullptr)
    {
        return;
    }
    memcpy(copy, id_raw.ptr, id_raw.len);
    copy[id_raw.len] = '\0';
    free(s->ids[s->head]);
    s->ids[s->head] = copy;
    s->head         = (s->head + 1) % LSP_CANCEL_RING_CAP;
}

static bool cancelled_set_consume(CancelledIdSet *s, Str id_raw)
{
    if (id_raw.len == 0)
    {
        return false;
    }
    for (usize i = 0; i < LSP_CANCEL_RING_CAP; i++)
    {
        if (s->ids[i] != nullptr && str_eq_cstr(id_raw, s->ids[i]))
        {
            free(s->ids[i]);
            s->ids[i] = nullptr;
            return true;
        }
    }
    return false;
}

static void cancelled_set_free(CancelledIdSet *s)
{
    for (usize i = 0; i < LSP_CANCEL_RING_CAP; i++)
    {
        free(s->ids[i]);
        s->ids[i] = nullptr;
    }
    s->head = 0;
}

static void pending_queue_push(LspPendingQueue *q, char *raw, usize len)
{
    if (q->count >= q->cap)
    {
        usize          ncap = q->cap == 0 ? 16 : q->cap * 2;
        LspPendingMsg *g =
            (LspPendingMsg *)malloc(ncap * sizeof(LspPendingMsg));
        if (g == nullptr)
        {
            free(raw);
            return;
        }
        for (usize i = 0; i < q->count; i++)
        {
            g[i] = q->items[(q->head + i) % q->cap];
        }
        free(q->items);
        q->items = g;
        q->head  = 0;
        q->cap   = ncap;
    }
    usize tail         = (q->head + q->count) % q->cap;
    q->items[tail].raw = raw;
    q->items[tail].len = len;
    q->count++;
}

static bool
pending_queue_pop(LspPendingQueue *q, char **out_raw, usize *out_len)
{
    if (q->count == 0)
    {
        return false;
    }
    *out_raw = q->items[q->head].raw;
    *out_len = q->items[q->head].len;
    q->head  = (q->head + 1) % q->cap;
    q->count--;
    return true;
}

static void pending_queue_free(LspPendingQueue *q)
{
    for (usize i = 0; i < q->count; i++)
    {
        free(q->items[(q->head + i) % q->cap].raw);
    }
    free(q->items);
    *q = (LspPendingQueue){};
}

static void lsp_extract_top_level_id_and_method(
    const char *raw,
    usize       raw_len,
    Str        *out_id,
    Str        *out_method
);

static void lsp_worker_peek_cancel(LspState *state)
{
    if (state == nullptr || state->reader == nullptr)
    {
        return;
    }
    for (;;)
    {
        struct pollfd pfd = { .fd = state->reader->fd, .events = POLLIN };
        if (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN) != 0)
        {
            (void)lsp_fr_pump(state->reader);
        }
        usize mlen = 0;
        char *msg  = lsp_fr_next_frame(state->reader, &mlen);
        if (msg == nullptr)
        {
            break;
        }
        Str method = STR_EMPTY;
        lsp_extract_top_level_id_and_method(msg, mlen, nullptr, &method);
        if (str_eq_cstr(method, "$/cancelRequest"))
        {
            Arena      ca = arena_create(kb(4));
            JsonParser jp = { .arena = &ca, .p = msg, .end = msg + mlen };
            JsonVal   *rt = json_parse_val(&jp);
            if (rt != nullptr && rt->kind == JSON_OBJ)
            {
                const JsonVal *params = json_obj_get(rt, "params");
                const JsonVal *cid    = json_obj_get(params, "id");
                if (cid != nullptr && cid->raw.len > 0)
                {
                    if (state->active_req_id.len > 0 &&
                        str_eq(cid->raw, state->active_req_id))
                    {
                        state->cancel_flag = 1;
                    }
                    else
                    {
                        cancelled_set_add(&state->cancelled, cid->raw);
                    }
                }
            }
            arena_destroy(&ca);
            free(msg);
        }
        else
        {
            pending_queue_push(&state->pending_msgs, msg, mlen);
        }
    }
}

static usize lsp_utf8_step(const char *text, usize len, usize i, u32 *out_u16)
{
    unsigned char c   = (unsigned char)text[i];
    usize         rem = len - i;
    if (c < 0x80U)
    {
        *out_u16 = 1;
        return 1;
    }
    if ((c & 0xE0U) == 0xC0U && rem >= 2 &&
        (((unsigned char)text[i + 1] & 0xC0U) == 0x80U))
    {
        *out_u16 = 1;
        return 2;
    }
    if ((c & 0xF0U) == 0xE0U && rem >= 3 &&
        (((unsigned char)text[i + 1] & 0xC0U) == 0x80U) &&
        (((unsigned char)text[i + 2] & 0xC0U) == 0x80U))
    {
        *out_u16 = 1;
        return 3;
    }
    if ((c & 0xF8U) == 0xF0U && rem >= 4 &&
        (((unsigned char)text[i + 1] & 0xC0U) == 0x80U) &&
        (((unsigned char)text[i + 2] & 0xC0U) == 0x80U) &&
        (((unsigned char)text[i + 3] & 0xC0U) == 0x80U))
    {
        *out_u16 = 2;
        return 4;
    }
    *out_u16 = 1;
    return 1;
}

static u32 lsp_utf8_to_utf16_cols(const char *text, usize len)
{
    u32   col = 0;
    usize i   = 0;
    while (i < len)
    {
        if (text[i] == '\r' && i + 1 < len && text[i + 1] == '\n')
        {
            i += 2;
            continue;
        }
        u32   u16_units = 0;
        usize step      = lsp_utf8_step(text, len, i, &u16_units);
        col += u16_units;
        i += step;
    }
    return col;
}

static void doc_free_index(LspDoc *doc)
{
    if (doc->index_arena != nullptr)
    {
        arena_destroy(doc->index_arena);
        free(doc->index_arena);
        doc->index_arena = nullptr;
    }
    doc->index     = (LspIndex){};
    doc->has_index = false;
}

static void doc_invalidate_lines(LspDoc *doc)
{
    free(doc->line_starts);
    doc->line_starts = nullptr;
    doc->line_count  = 0;
}

static void doc_ensure_lines(LspDoc *doc)
{
    if (doc == nullptr || doc->text == nullptr || doc->line_starts != nullptr)
    {
        return;
    }

    u32   cap = 64;
    usize est = doc->text_len / 32 + 16;
    if (est > (usize)cap)
    {
        cap = est > (usize)UINT32_MAX ? UINT32_MAX : (u32)est;
    }

    u32 *starts = (u32 *)malloc((usize)cap * sizeof(u32));
    if (starts == nullptr)
    {
        return;
    }

    u32 count       = 0;
    starts[count++] = 0;
    usize scan_len  = doc->text_len < (usize)UINT32_MAX
                          ? doc->text_len
                          : (usize)(UINT32_MAX - 1);
    for (usize i = 0; i < scan_len; i++)
    {
        if (doc->text[i] == '\n')
        {
            if (count >= cap)
            {
                if (cap == UINT32_MAX)
                {
                    break;
                }
                u32  ncap = cap <= UINT32_MAX / 2 ? cap * 2 : UINT32_MAX;
                u32 *g    = (u32 *)realloc(starts, (usize)ncap * sizeof(u32));
                if (g == nullptr)
                {
                    break;
                }
                starts = g;
                cap    = ncap;
            }
            starts[count++] = (u32)(i + 1);
        }
    }

    doc->line_starts = starts;
    doc->line_count  = count;
}

static usize doc_pos_to_offset(LspDoc *doc, u32 line, u32 col)
{
    if (doc == nullptr || doc->text == nullptr)
    {
        return 0;
    }
    doc_ensure_lines(doc);
    if (doc->line_starts == nullptr || doc->line_count == 0)
    {
        return lsp_pos_to_offset(doc->text, doc->text_len, line, col);
    }
    if (line >= doc->line_count)
    {
        return doc->text_len;
    }

    usize i        = (usize)doc->line_starts[line];
    usize line_end = (line + 1 < doc->line_count)
                         ? (usize)doc->line_starts[line + 1] - 1
                         : doc->text_len;
    if (line + 1 < doc->line_count && line_end > i &&
        doc->text[line_end - 1] == '\r')
    {
        line_end--;
    }
    u32 cur_col = 0;
    while (i < line_end && cur_col < col)
    {
        if (doc->text[i] == '\r' && i + 1 < doc->text_len &&
            doc->text[i + 1] == '\n')
        {
            break;
        }
        u32   u16_units = 0;
        usize step      = lsp_utf8_step(doc->text, line_end, i, &u16_units);
        cur_col += u16_units;
        i += step;
    }
    return i <= doc->text_len ? i : doc->text_len;
}

static void
doc_offset_to_pos(LspDoc *doc, usize target, u32 *out_line, u32 *out_col)
{
    if (doc == nullptr || doc->text == nullptr)
    {
        *out_line = 0;
        *out_col  = 0;
        return;
    }
    if (target > doc->text_len)
    {
        target = doc->text_len;
    }
    doc_ensure_lines(doc);
    if (doc->line_starts == nullptr || doc->line_count == 0)
    {
        *out_line = 0;
        *out_col  = 0;
        return;
    }

    u32 off32 = target < (usize)UINT32_MAX ? (u32)target : UINT32_MAX;
    u32 lo    = 0;
    u32 hi    = doc->line_count;
    while (lo + 1 < hi)
    {
        u32 mid = lo + (hi - lo) / 2;
        if (doc->line_starts[mid] <= off32)
        {
            lo = mid;
        }
        else
        {
            hi = mid;
        }
    }

    u32   col = 0;
    usize i   = (usize)doc->line_starts[lo];
    while (i < target)
    {
        if (doc->text[i] == '\r' && i + 1 < doc->text_len &&
            doc->text[i + 1] == '\n')
        {
            i += 1;
            continue;
        }
        u32   u16_units = 0;
        usize step      = lsp_utf8_step(doc->text, target, i, &u16_units);
        col += u16_units;
        i += step;
    }
    *out_line = lo;
    *out_col  = col;
}

static void doc_free_foreign_uris(LspDoc *doc)
{
    for (usize i = 0; i < doc->last_foreign_count; i++)
    {
        free(doc->last_foreign_uris[i]);
    }
    free(doc->last_foreign_uris);
    doc->last_foreign_uris  = nullptr;
    doc->last_foreign_count = 0;
}

static void doc_free_imports(LspDoc *doc)
{
    for (usize i = 0; i < doc->import_count; i++)
    {
        free(doc->imports[i]);
    }
    free(doc->imports);
    doc->imports      = nullptr;
    doc->import_count = 0;
}

static char *uri_to_fs_path(Str uri)
{
    const char *p   = uri.ptr;
    usize       len = uri.len;

    if (p == nullptr || len < 7 || memcmp(p, "file://", 7) != 0)
    {
        return nullptr;
    }
    p += 7;
    len -= 7;

    if (len >= 10 && strncasecmp(p, "localhost/", 10) == 0)
    {
        p += 9;
        len -= 9;
    }
    if (len == 0 || p[0] != '/')
    {
        return nullptr;
    }

    char *out = (char *)malloc(len + 1);
    if (out == nullptr)
    {
        return nullptr;
    }

    usize j = 0;
    for (usize i = 0; i < len; i++)
    {
        if (p[i] == '\0')
        {
            free(out);
            return nullptr;
        }
        if (p[i] == '%' && i + 2 < len)
        {
            int hi = hex_val(p[i + 1]);
            int lo = hex_val(p[i + 2]);
            if (hi >= 0 && lo >= 0)
            {
                unsigned char decoded = (unsigned char)((hi << 4) | lo);
                if (decoded == 0)
                {
                    free(out);
                    return nullptr;
                }
                out[j++] = (char)decoded;
                i += 2;
                continue;
            }
        }
        out[j++] = p[i];
    }
    out[j] = '\0';

    char real[PATH_MAX] = {};
    if (realpath(out, real) != nullptr)
    {
        usize rlen  = strlen(real);
        char *canon = (char *)malloc(rlen + 1);
        if (canon != nullptr)
        {
            memcpy(canon, real, rlen + 1);
            free(out);
            return canon;
        }
    }
    return out;
}

static LspDoc *doc_find(LspState *st, Str uri)
{
    if (st == nullptr || uri.len == 0)
    {
        return nullptr;
    }
    u64 idx = 0;
    if (!strmap_get(&st->docs_by_uri, uri, &idx) || idx >= st->count)
    {
        return nullptr;
    }
    return &st->docs[(usize)idx];
}

static LspDoc *doc_upsert(LspState *st, Str uri, Str text)
{
    if (text.len > LSP_MAX_DOC_BYTES)
    {
        return nullptr;
    }
    char *copy = (char *)malloc(text.len + 1);
    if (copy == nullptr)
    {
        return nullptr;
    }
    if (text.len > 0)
    {
        memcpy(copy, text.ptr, text.len);
    }
    copy[text.len] = '\0';

    LspDoc *doc = doc_find(st, uri);
    if (doc == nullptr)
    {
        if (st->count >= st->cap)
        {
            usize   new_cap = st->cap == 0 ? 16 : st->cap * 2;
            LspDoc *new_docs =
                (LspDoc *)realloc(st->docs, new_cap * sizeof(LspDoc));
            if (new_docs == nullptr)
            {
                free(copy);
                return nullptr;
            }
            st->docs = new_docs;
            st->cap  = new_cap;
        }

        char *uri_copy  = (char *)malloc(uri.len + 1);
        char *path_copy = uri_to_fs_path(uri);
        if (uri_copy == nullptr || path_copy == nullptr)
        {
            free(uri_copy);
            free(path_copy);
            free(copy);
            return nullptr;
        }
        if (uri.len > 0)
        {
            memcpy(uri_copy, uri.ptr, uri.len);
        }
        uri_copy[uri.len] = '\0';

        usize idx = st->count++;
        doc       = &st->docs[idx];
        *doc      = (LspDoc){};
        doc->uri  = uri_copy;
        doc->path = path_copy;
        (void)strmap_put(
            &st->docs_by_uri,
            (Str){ .ptr = doc->uri, .len = uri.len },
            (u64)idx
        );
        Str path_str = str_from_cstr(doc->path);
        (void)strmap_remove(&st->docs_by_path, path_str);
        (void)strmap_put(&st->docs_by_path, path_str, (u64)idx);
    }

    free(doc->text);
    doc->text        = copy;
    doc->text_len    = text.len;
    doc->quarantined = false;
    doc_invalidate_lines(doc);
    return doc;
}

static LspDoc *doc_apply_changes(LspState *st, Str uri, const JsonVal *changes)
{
    if (changes == nullptr || changes->kind != JSON_ARR ||
        changes->items == nullptr)
    {
        return doc_find(st, uri);
    }

    LspDoc *doc = doc_find(st, uri);
    for (const JsonItem *it = changes->items; it != nullptr; it = it->next)
    {
        const JsonVal *text = json_obj_get(it->val, "text");
        if (text == nullptr || text->kind != JSON_STR)
        {
            continue;
        }
        const JsonVal *rng = json_obj_get(it->val, "range");
        if (rng == nullptr || rng->kind != JSON_OBJ || doc == nullptr ||
            doc->text == nullptr)
        {
            doc = doc_upsert(st, uri, text->sval);
            continue;
        }

        const JsonVal *spos = json_obj_get(rng, "start");
        const JsonVal *epos = json_obj_get(rng, "end");
        const JsonVal *sl   = json_obj_get(spos, "line");
        const JsonVal *sc   = json_obj_get(spos, "character");
        const JsonVal *el   = json_obj_get(epos, "line");
        const JsonVal *ec   = json_obj_get(epos, "character");

        u32 sline = json_u32_clamped(sl, 0);
        u32 scol  = json_u32_clamped(sc, 0);
        u32 eline = json_u32_clamped(el, sline);
        u32 ecol  = json_u32_clamped(ec, scol);

        usize soff = doc_pos_to_offset(doc, sline, scol);
        usize eoff = doc_pos_to_offset(doc, eline, ecol);

        if (eoff < soff)
        {
            eoff = soff;
        }
        if (eoff > doc->text_len)
        {
            eoff = doc->text_len;
        }

        usize tail_len = doc->text_len - eoff;
        if (soff > LSP_MAX_DOC_BYTES ||
            text->sval.len > LSP_MAX_DOC_BYTES - soff ||
            tail_len > LSP_MAX_DOC_BYTES - soff - text->sval.len)
        {
            continue;
        }
        usize new_len = soff + text->sval.len + tail_len;
        char *new_buf = (char *)malloc(new_len + 1);
        if (new_buf == nullptr)
        {
            continue;
        }
        if (soff > 0)
        {
            memcpy(new_buf, doc->text, soff);
        }
        if (text->sval.len > 0)
        {
            memcpy(new_buf + soff, text->sval.ptr, text->sval.len);
        }
        if (tail_len > 0)
        {
            memcpy(new_buf + soff + text->sval.len, doc->text + eoff, tail_len);
        }
        new_buf[new_len] = '\0';

        free(doc->text);
        doc->text        = new_buf;
        doc->text_len    = new_len;
        doc->quarantined = false;
        doc_invalidate_lines(doc);
    }

    return doc;
}

static void doc_remove(LspState *st, Str uri)
{
    u64 idx_u64 = 0;
    if (!strmap_get(&st->docs_by_uri, uri, &idx_u64) || idx_u64 >= st->count)
    {
        return;
    }
    usize i = (usize)idx_u64;

    (void)strmap_remove(&st->docs_by_uri, str_from_cstr(st->docs[i].uri));
    if (st->docs[i].path != nullptr)
    {
        u64 p_idx = 0;
        Str p_str = str_from_cstr(st->docs[i].path);
        if (strmap_get(&st->docs_by_path, p_str, &p_idx) && p_idx == (u64)i)
        {
            (void)strmap_remove(&st->docs_by_path, p_str);
            for (usize j = 0; j < st->count; j++)
            {
                if (j != i && st->docs[j].path != nullptr &&
                    strcmp(st->docs[j].path, st->docs[i].path) == 0)
                {
                    (void)strmap_put(
                        &st->docs_by_path,
                        str_from_cstr(st->docs[j].path),
                        (u64)j
                    );
                    break;
                }
            }
        }
    }

    free(st->docs[i].uri);
    free(st->docs[i].path);
    free(st->docs[i].text);
    doc_invalidate_lines(&st->docs[i]);
    doc_free_foreign_uris(&st->docs[i]);
    doc_free_imports(&st->docs[i]);
    diag_list_free(&st->docs[i].last_diags);
    doc_free_index(&st->docs[i]);

    usize last = st->count - 1;
    if (i != last)
    {
        st->docs[i] = st->docs[last];
        (
            void
        )strmap_put(&st->docs_by_uri, str_from_cstr(st->docs[i].uri), (u64)i);
        if (st->docs[i].path != nullptr)
        {
            u64 p_idx = 0;
            Str p_str = str_from_cstr(st->docs[i].path);
            if (strmap_get(&st->docs_by_path, p_str, &p_idx) &&
                p_idx == (u64)last)
            {
                (void)strmap_remove(&st->docs_by_path, p_str);
                (void)strmap_put(&st->docs_by_path, p_str, (u64)i);
            }
        }
    }
    st->count--;
}

static void state_destroy(LspState *st, BuildPlan *plan)
{
    strmap_free(&st->docs_by_uri);
    strmap_free(&st->docs_by_path);

    for (usize i = 0; i < st->count; i++)
    {
        free(st->docs[i].uri);
        free(st->docs[i].path);
        free(st->docs[i].text);
        doc_invalidate_lines(&st->docs[i]);
        doc_free_foreign_uris(&st->docs[i]);
        doc_free_imports(&st->docs[i]);
        diag_list_free(&st->docs[i].last_diags);
        doc_free_index(&st->docs[i]);
    }

    for (usize i = 0; i < st->uri_cache.cap; i++)
    {
        if (st->uri_cache.slots[i].occupied)
        {
            free((void *)(uptr)st->uri_cache.slots[i].key.ptr);
            free((void *)(uptr)st->uri_cache.slots[i].val);
        }
    }
    strmap_free(&st->uri_cache);

    cancelled_set_free(&st->cancelled);
    pending_queue_free(&st->pending_msgs);

    free(st->ws_syms);
    arena_destroy(&st->ws_arena);
    if (plan != nullptr && plan->workspace_root == st->workspace_root)
    {
        plan->workspace_root = nullptr;
    }
    free(st->workspace_root);
    free(st->docs);
    *st = (LspState){};
}

// === diagnostics & formatting handlers ===

static Str lsp_cached_path_to_uri(LspState *st, Arena *arena, Str path);

static void lsp_publish_diags_list(
    LspState          *state,
    Arena             *arena,
    Str                uri,
    bool               has_version,
    i64                version,
    const DiagCapture *items,
    usize              count,
    const char        *filter_path,
    bool               match_doc_default
)
{
    StrBuilder sb = sb_init(arena);
    sb_append_cstr(
        &sb,
        "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/"
        "publishDiagnostics\",\"params\":{\"uri\":"
    );
    sb_append_json_str(&sb, uri);
    if (has_version)
    {
        sb_append_fmt(&sb, ",\"version\":%lld", (long long)version);
    }
    sb_append_cstr(&sb, ",\"diagnostics\":[");

    bool first = true;
    for (usize i = 0; i < count; i++)
    {
        const DiagCapture *cap = &items[i];
        if (!cap->has_error)
        {
            continue;
        }
        if (filter_path != nullptr)
        {
            bool is_default =
                cap->path[0] == '\0' || strcmp(cap->path, "<input>") == 0;
            bool matched = strcmp(cap->path, filter_path) == 0 ||
                           (match_doc_default && is_default);
            if (!matched)
            {
                continue;
            }
        }
        if (!first)
        {
            sb_append_char(&sb, ',');
        }
        first = false;
        u32 sev =
            (cap->severity >= DIAG_SEV_ERROR && cap->severity <= DIAG_SEV_HINT)
                ? (u32)cap->severity
                : 1U;
        sb_append_fmt(
            &sb,
            "{\"range\":{\"start\":{\"line\":%u,\"character\":%u},"
            "\"end\":{\"line\":%u,\"character\":%u}},"
            "\"severity\":%u,\"source\":\"tinoc\"",
            cap->line,
            cap->col,
            cap->end_line,
            cap->end_col,
            sev
        );
        if (cap->code[0] != '\0')
        {
            sb_append_cstr(&sb, ",\"code\":");
            sb_append_json_str(&sb, str_from_cstr(cap->code));
        }
        if (cap->tags != 0)
        {
            sb_append_cstr(&sb, ",\"tags\":[");
            bool first_tag = true;
            if ((cap->tags & (u32)DIAG_TAG_UNNECESSARY) != 0)
            {
                sb_append_char(&sb, '1');
                first_tag = false;
            }
            if ((cap->tags & (u32)DIAG_TAG_DEPRECATED) != 0)
            {
                if (!first_tag)
                {
                    sb_append_char(&sb, ',');
                }
                sb_append_char(&sb, '2');
            }
            sb_append_char(&sb, ']');
        }
        sb_append_cstr(&sb, ",\"message\":");
        Str msg = { .ptr = cap->message, .len = strlen(cap->message) };
        sb_append_json_str(&sb, msg);
        if (cap->has_secondary && cap->sec_path[0] != '\0')
        {
            Str sec_uri = lsp_cached_path_to_uri(
                state,
                arena,
                str_from_cstr(cap->sec_path)
            );
            sb_append_cstr(
                &sb,
                ",\"relatedInformation\":[{\"location\":{\"uri\":"
            );
            sb_append_json_str(&sb, sec_uri);
            sb_append_fmt(
                &sb,
                ",\"range\":{\"start\":{\"line\":%u,\"character\":%u},"
                "\"end\":{\"line\":%u,\"character\":%u}}},\"message\":",
                cap->sec_line,
                cap->sec_col,
                cap->sec_end_line,
                cap->sec_end_col
            );
            sb_append_json_str(&sb, str_from_cstr(cap->sec_message));
            sb_append_cstr(&sb, "}]");
        }
        sb_append_char(&sb, '}');
    }

    sb_append_cstr(&sb, "]}}");
    lsp_send(sb_as_str(&sb));
}

static void lsp_publish_diag(Arena *arena, Str uri, const DiagCapture *cap)
{
    lsp_publish_diags_list(
        nullptr,
        arena,
        uri,
        false,
        0,
        cap,
        (cap != nullptr && cap->has_error) ? 1 : 0,
        nullptr,
        true
    );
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
        bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                          (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                          c == '.' || c == '~' || c == '/' || c == ':';
        if (!unreserved)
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

static Str lsp_cached_path_to_uri(LspState *st, Arena *arena, Str path)
{
    if (st != nullptr && path.len > 0)
    {
        const char *hit = (const char *)strmap_get_ptr(&st->uri_cache, path);
        if (hit != nullptr)
        {
            return str_from_cstr(hit);
        }
    }

    Str uri = fs_path_to_uri(arena, path);
    if (st != nullptr && path.len > 0 && uri.len > 0 &&
        st->uri_cache.len < 8192)
    {
        char *kbuf = (char *)malloc(path.len + 1);
        char *vbuf = (char *)malloc(uri.len + 1);
        if (kbuf != nullptr && vbuf != nullptr)
        {
            memcpy(kbuf, path.ptr, path.len);
            kbuf[path.len] = '\0';
            memcpy(vbuf, uri.ptr, uri.len);
            vbuf[uri.len] = '\0';
            if (!strmap_put_ptr(
                    &st->uri_cache,
                    (Str){ .ptr = kbuf, .len = path.len },
                    vbuf
                ))
            {
                free(kbuf);
                free(vbuf);
            }
        }
        else
        {
            free(kbuf);
            free(vbuf);
        }
    }
    return uri;
}

static const char *lsp_read_overlay(const char *path, void *userdata)
{
    const LspState *st = (const LspState *)userdata;
    if (st == nullptr || path == nullptr)
    {
        return nullptr;
    }
    u64 idx = 0;
    if (!strmap_get(&st->docs_by_path, str_from_cstr(path), &idx) ||
        idx >= st->count)
    {
        return nullptr;
    }
    return st->docs[(usize)idx].text;
}

static bool lsp_any_other_doc_owns_foreign(
    const LspState *state,
    const LspDoc   *exclude,
    Str             uri
)
{
    if (state == nullptr || uri.len == 0)
    {
        return false;
    }
    for (usize i = 0; i < state->count; i++)
    {
        const LspDoc *d = &state->docs[i];
        if (d == exclude)
        {
            continue;
        }
        for (usize j = 0; j < d->last_foreign_count; j++)
        {
            if (d->last_foreign_uris[j] != nullptr &&
                str_eq_cstr(uri, d->last_foreign_uris[j]))
            {
                return true;
            }
        }
    }
    return false;
}

static void lsp_doc_update_imports(LspDoc *doc, Arena *scratch)
{
    doc_free_imports(doc);
    if (doc == nullptr || !doc->has_index || doc->path == nullptr)
    {
        return;
    }
    Str    doc_path = str_from_cstr(doc->path);
    StrMap seen     = strmap_init(scratch);
    char **list     = nullptr;
    usize  cnt      = 0;
    usize  cap      = 0;

    for (const LspImport *imp = doc->index.imports_head; imp != nullptr;
         imp                  = imp->next)
    {
        if (imp->target_path.len == 0 || !str_eq(imp->importer_path, doc_path))
        {
            continue;
        }
        if (strmap_get_ptr(&seen, imp->target_path) != nullptr)
        {
            continue;
        }
        strmap_put_ptr(&seen, imp->target_path, (void *)1);
        if (cnt >= cap)
        {
            usize  ncap = cap == 0 ? 8 : cap * 2;
            char **g    = (char **)realloc(list, ncap * sizeof(char *));
            if (g == nullptr)
            {
                break;
            }
            list = g;
            cap  = ncap;
        }
        char *copy = (char *)malloc(imp->target_path.len + 1);
        if (copy == nullptr)
        {
            break;
        }
        memcpy(copy, imp->target_path.ptr, imp->target_path.len);
        copy[imp->target_path.len] = '\0';
        list[cnt++]                = copy;
    }

    doc->imports      = list;
    doc->import_count = cnt;
}

static void
lsp_mark_reverse_importers_dirty(LspState *state, const char *changed_path)
{
    if (state == nullptr || changed_path == nullptr || changed_path[0] == '\0')
    {
        return;
    }
    double now = lsp_now_sec();
    for (usize i = 0; i < state->count; i++)
    {
        LspDoc *d = &state->docs[i];
        if (d->path != nullptr && strcmp(d->path, changed_path) == 0)
        {
            continue;
        }
        for (usize j = 0; j < d->import_count; j++)
        {
            if (d->imports[j] != nullptr &&
                strcmp(d->imports[j], changed_path) == 0)
            {
                if (d->path != nullptr)
                {
                    tinoc_module_cache_invalidate(d->path);
                }
                if (!d->dirty)
                {
                    d->dirty       = true;
                    d->dirty_since = now;
                }
                break;
            }
        }
    }
}

static bool lsp_run_check_trapped(
    Arena      *arena,
    BuildPlan  *plan,
    LspState   *state,
    const char *path,
    const char *text,
    LspIndex   *idx,
    DiagList   *out_diags
)
{
    jmp_buf env;
    diag_reset_files();
    sema_set_lsp_index(idx);
    tinoc_set_read_overlay(lsp_read_overlay, state);
    diag_collect_begin(out_diags);
    diag_trap_begin(&env, nullptr);
    bool ok = false;
    if (setjmp(env) == 0)
    {
        tinoc_check_buffer(arena, plan, path, text);
        ok = (out_diags->count == 0);
    }
    diag_trap_end();
    diag_collect_end();
    tinoc_set_read_overlay(nullptr, nullptr);
    sema_set_lsp_index(nullptr);
    if (idx != nullptr && !idx->finalized && idx->head != nullptr)
    {
        lsp_index_finalize(idx);
    }
    return ok;
}

static void lsp_check_and_publish(BuildPlan *plan, LspState *state, LspDoc *doc)
{
    if (doc == nullptr || doc->text == nullptr)
    {
        return;
    }

    lsp_worker_peek_cancel(state);
    if (state->cancel_flag != 0)
    {
        return;
    }

    Arena  arena     = arena_create(mb(4));
    Arena *idx_arena = (Arena *)malloc(sizeof(Arena));
    if (idx_arena == nullptr)
    {
        arena_destroy(&arena);
        return;
    }
    *idx_arena       = arena_create(kb(256));
    LspIndex new_idx = {
        .arena             = idx_arena,
        .max_dep_body_mods = 32,
    };
    DiagList diags = {};

    (void)lsp_run_check_trapped(
        &arena,
        plan,
        state,
        doc->path,
        doc->text,
        &new_idx,
        &diags
    );

    lsp_worker_peek_cancel(state);
    if (state->cancel_flag != 0)
    {
        diag_list_free(&diags);
        arena_destroy(idx_arena);
        free(idx_arena);
        arena_destroy(&arena);
        return;
    }

    if (diags.count == 0 || new_idx.head != nullptr)
    {
        doc_free_index(doc);
        doc->index_arena = idx_arena;
        doc->index       = new_idx;
        doc->has_index   = true;
        lsp_doc_update_imports(doc, &arena);
    }
    else
    {
        // Error recovery: keep previous valid index while user is mid-edit.
        arena_destroy(idx_arena);
        free(idx_arena);
    }

    u64 new_hash = tinoc_compute_export_hash(doc->text);
    if (doc->has_index && doc->path != nullptr)
    {
        const LspFileIndex *fi =
            lsp_index_find_file(&doc->index, str_from_cstr(doc->path));
        if (fi != nullptr)
        {
            for (usize i = 0; i < fi->count; i++)
            {
                const LspEntry *e = fi->entries[i];
                if (!e->is_def || (!e->is_pub && !e->is_pkg))
                {
                    continue;
                }
                if (e->kind == LSP_SYM_VAR || e->kind == LSP_SYM_PARAM)
                {
                    continue;
                }
                new_hash ^= (u64)e->kind * 0x9E3779B97F4A7C15ULL;
                new_hash ^= str_hash(e->name) * 0xBF58476D1CE4E5B9ULL;
                new_hash ^= str_hash(e->hover) * 0x94D049BB133111EBULL;
                new_hash = (new_hash << 13) | (new_hash >> 51);
            }
        }
    }
    if (!doc->has_export_hash || new_hash != doc->export_hash)
    {
        doc->export_hash     = new_hash;
        doc->has_export_hash = true;
        lsp_mark_reverse_importers_dirty(state, doc->path);
    }

    diag_list_free(&doc->last_diags);
    doc->last_diags = diags;

    doc->dirty = false;

    Str    doc_uri      = { .ptr = doc->uri, .len = strlen(doc->uri) };
    StrMap emitted      = strmap_init(&arena);
    StrMap emitted_uris = strmap_init(&arena);
    usize  foreign_cap  = 0;
    usize  foreign_cnt  = 0;
    char **new_foreigns = nullptr;

    for (usize i = 0; i < diags.count; i++)
    {
        const DiagCapture *c = &diags.items[i];
        if (c->path[0] == '\0' || strcmp(c->path, "<input>") == 0 ||
            strcmp(c->path, doc->path) == 0)
        {
            continue;
        }
        Str fpath = { .ptr = c->path, .len = strlen(c->path) };
        if (strmap_get_ptr(&emitted, fpath) != nullptr)
        {
            continue;
        }
        strmap_put_ptr(&emitted, fpath, (void *)1);
        Str target_uri = lsp_cached_path_to_uri(state, &arena, fpath);
        // Never overwrite diagnostics of a document that is currently open.
        if (doc_find(state, target_uri) != nullptr)
        {
            continue;
        }
        strmap_put_ptr(&emitted_uris, target_uri, (void *)1);
        lsp_publish_diags_list(
            state,
            &arena,
            target_uri,
            false,
            0,
            diags.items,
            diags.count,
            c->path,
            false
        );

        if (foreign_cnt >= foreign_cap)
        {
            usize  ncap = foreign_cap == 0 ? 4 : foreign_cap * 2;
            char **nf   = (char **)realloc(new_foreigns, ncap * sizeof(char *));
            if (nf != nullptr)
            {
                new_foreigns = nf;
                foreign_cap  = ncap;
            }
        }
        if (foreign_cnt < foreign_cap)
        {
            char *uc = (char *)malloc(target_uri.len + 1);
            if (uc != nullptr)
            {
                if (target_uri.len > 0)
                {
                    memcpy(uc, target_uri.ptr, target_uri.len);
                }
                uc[target_uri.len]          = '\0';
                new_foreigns[foreign_cnt++] = uc;
            }
        }
    }

    for (usize i = 0; i < doc->last_foreign_count; i++)
    {
        Str prev_uri = { .ptr = doc->last_foreign_uris[i],
                         .len = strlen(doc->last_foreign_uris[i]) };
        if (strmap_get_ptr(&emitted_uris, prev_uri) == nullptr &&
            doc_find(state, prev_uri) == nullptr &&
            !lsp_any_other_doc_owns_foreign(state, doc, prev_uri))
        {
            lsp_publish_diag(&arena, prev_uri, nullptr);
        }
    }
    doc_free_foreign_uris(doc);
    doc->last_foreign_uris  = new_foreigns;
    doc->last_foreign_count = foreign_cnt;

    lsp_publish_diags_list(
        state,
        &arena,
        doc_uri,
        doc->has_version,
        doc->version,
        diags.items,
        diags.count,
        doc->path,
        true
    );
    arena_destroy(&arena);
}

static void lsp_flush_doc(BuildPlan *plan, LspState *state, LspDoc *doc)
{
    if (doc != nullptr && doc->dirty)
    {
        lsp_check_and_publish(plan, state, doc);
    }
}

static void
lsp_flush_doc_interactive(BuildPlan *plan, LspState *state, LspDoc *doc)
{
    if (doc == nullptr || !doc->dirty)
    {
        return;
    }
    double win_sec = (double)LSP_DEBOUNCE_MS / 1000.0;
    if (doc->has_index && (lsp_now_sec() - doc->dirty_since) < win_sec)
    {
        return;
    }
    lsp_check_and_publish(plan, state, doc);
}

static bool lsp_flush_all_dirty(BuildPlan *plan, LspState *state)
{
    for (usize i = 0; i < state->count; i++)
    {
        lsp_worker_peek_cancel(state);
        if (state->cancel_flag != 0)
        {
            return false;
        }
        if (state->docs[i].dirty)
        {
            lsp_check_and_publish(plan, state, &state->docs[i]);
            if (state->cancel_flag != 0)
            {
                return false;
            }
        }
    }
    return true;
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
        else if (c == '\r' && i + 1 < len && text[i + 1] == '\n')
        {
            line++;
            col = 0;
            i += 2;
        }
        else
        {
            u32   u16_units = 0;
            usize step      = lsp_utf8_step(text, len, i, &u16_units);
            col += u16_units;
            i += step;
        }
    }
    *out_line = line;
    *out_col  = col;
}

static bool lsp_run_format_trapped(
    Arena        *fmt_arena,
    BuildPlan    *plan,
    const LspDoc *doc,
    Str          *out_formatted
)
{
    DiagCapture cap = {};
    jmp_buf     env;
    diag_reset_files();
    diag_trap_begin(&env, &cap);
    bool ok = false;
    if (setjmp(env) == 0)
    {
        *out_formatted = tinoc_format_source(
            fmt_arena,
            doc->path,
            doc->text,
            plan->fmt_style
        );
        ok = true;
    }
    diag_trap_end();
    return ok;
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
        usize fmt_cap = doc->text_len * 4 + mb(2);
        if (fmt_cap < mb(4))
        {
            fmt_cap = mb(4);
        }
        Arena fmt_arena = arena_create(fmt_cap);
        Str   formatted = STR_EMPTY;
        bool  ok = lsp_run_format_trapped(&fmt_arena, plan, doc, &formatted);

        if (ok && (formatted.len != doc->text_len ||
                   (doc->text_len > 0 && formatted.ptr != nullptr &&
                    memcmp(formatted.ptr, doc->text, doc->text_len) != 0)))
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

static const LspEntry *lsp_find_entry(const LspDoc *doc, u32 line, u32 col)
{
    if (doc == nullptr || !doc->has_index)
    {
        return nullptr;
    }
    Str doc_path = { .ptr = doc->path, .len = strlen(doc->path) };
    if (doc->index.finalized)
    {
        return lsp_index_find_at(&doc->index, doc_path, line, col);
    }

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

    Arena      scratch = arena_create(e->hover.len + e->doc.len + 128);
    StrBuilder md      = sb_init(&scratch);
    sb_append_cstr(&md, "```tinoc\n");
    sb_append_str(&md, e->hover);
    sb_append_cstr(&md, "\n```");
    if (e->doc.len > 0)
    {
        sb_append_cstr(&md, "\n\n");
        sb_append_str(&md, e->doc);
    }

    sb_append_cstr(
        &sb,
        ",\"result\":{\"contents\":{\"kind\":\"markdown\",\"value\":"
    );
    sb_append_json_str(&sb, sb_as_str(&md));
    arena_destroy(&scratch);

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

    Arena scratch = arena_create(e->def_path.len * 3 + 64);
    Str   def_uri = fs_path_to_uri(&scratch, e->def_path);
    sb_append_cstr(&sb, ",\"result\":{\"uri\":");
    sb_append_json_str(&sb, def_uri);
    arena_destroy(&scratch);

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
        case LSP_SYM_TYPE_PARAM:
            return 26; // TypeParameter
        case LSP_SYM_NAMESPACE:
            return 2; // Module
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
        case LSP_SYM_TYPE_PARAM:
            return 25; // TypeParameter
        case LSP_SYM_NAMESPACE:
            return 9; // Module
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
        Str doc_path           = { .ptr = doc->path, .len = strlen(doc->path) };
        const LspFileIndex *fi = lsp_index_find_file(&doc->index, doc_path);
        bool                first = true;

        if (fi != nullptr)
        {
            for (usize idx = 0; idx < fi->count; idx++)
            {
                const LspEntry *e = fi->entries[idx];
                if (!e->is_def || e->kind == LSP_SYM_VAR ||
                    e->kind == LSP_SYM_PARAM || e->kind == LSP_SYM_TYPE_PARAM)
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
                    "\"selectionRange\":{\"start\":{\"line\":%u,\"character\":%"
                    "u},"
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
    }

    sb_append_cstr(&sb, "]}");
    lsp_send(sb_as_str(&sb));
}

static Str lsp_loc_key(Arena *arena, Str path, u32 line, u32 col)
{
    StrBuilder kb = sb_init(arena);
    sb_append_str(&kb, path);
    sb_append_fmt(&kb, ":%u:%u", line, col);
    return sb_as_str(&kb);
}

static void
lsp_send_error_code(Arena *arena, Str id_raw, int code, const char *msg);

static void lsp_handle_references(
    Arena        *req_arena,
    LspState     *st,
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
    if (target != nullptr && target->def_path.len > 0)
    {
        Arena  scratch = arena_create(kb(64));
        StrMap seen    = strmap_init(&scratch);
        bool   first   = true;

        for (usize di = 0; di < st->count; di++)
        {
            lsp_worker_peek_cancel(st);
            if (st->cancel_flag != 0)
            {
                arena_destroy(&scratch);
                lsp_send_error_code(
                    req_arena,
                    id_raw,
                    -32800,
                    "Request cancelled"
                );
                return;
            }
            const LspDoc *d = &st->docs[di];
            if (!d->has_index)
            {
                continue;
            }
            usize                  scount = 0;
            const LspEntry *const *bucket =
                lsp_index_find_by_sym_id(&d->index, target->sym_id, &scount);
            for (usize bi = 0; bi < scount; bi++)
            {
                const LspEntry *e = bucket[bi];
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

                Str key = lsp_loc_key(&scratch, e->path, e->line, e->col);
                if (strmap_get_ptr(&seen, key) != nullptr)
                {
                    continue;
                }
                strmap_put_ptr(&seen, key, (void *)1);

                if (!first)
                {
                    sb_append_char(&sb, ',');
                }
                first = false;

                ArenaTemp tmp = arena_temp_begin(&scratch);
                Str loc_uri   = lsp_cached_path_to_uri(st, &scratch, e->path);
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
                arena_temp_end(tmp);
            }
        }
        arena_destroy(&scratch);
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
        if (text[i] == '\r' && i + 1 < len && text[i + 1] == '\n')
        {
            break;
        }
        u32   u16_units = 0;
        usize step      = lsp_utf8_step(text, len, i, &u16_units);
        cur_col += u16_units;
        i += step;
    }
    return i <= len ? i : len;
}

static void emit_completion_item_doc(
    StrBuilder *sb,
    bool       *first,
    Str         label,
    u32         kind,
    Str         detail,
    Str         doc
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
    if (doc.len > 0)
    {
        sb_append_cstr(
            sb,
            ",\"documentation\":{\"kind\":\"markdown\",\"value\":"
        );
        sb_append_json_str(sb, doc);
        sb_append_char(sb, '}');
    }
    sb_append_char(sb, '}');
}

static void emit_completion_item(
    StrBuilder *sb,
    bool       *first,
    Str         label,
    u32         kind,
    Str         detail
)
{
    emit_completion_item_doc(sb, first, label, kind, detail, STR_EMPTY);
}

static Str lsp_extract_type_from_hover(const LspEntry *e);
static Str lsp_unwrap_base_type(Str ty);

static void lsp_emit_dir_modules(
    StrBuilder *sb,
    Arena      *scratch,
    StrMap     *seen,
    bool       *first,
    const char *dir_path,
    const char *skip_file,
    Str         prefix
)
{
    DIR *dir = opendir(dir_path);
    if (dir == nullptr)
    {
        return;
    }

    struct dirent *ent = nullptr;
    while ((ent = readdir(dir)) != nullptr)
    {
        const char *name = ent->d_name;
        if (name[0] == '.')
        {
            continue;
        }

        char child[PATH_MAX] = {};
        int  n = snprintf(child, sizeof(child), "%s/%s", dir_path, name);
        if (n <= 0 || (usize)n >= sizeof(child))
        {
            continue;
        }

        struct stat st = {};
        if (stat(child, &st) != 0)
        {
            continue;
        }

        Str mod_name = STR_EMPTY;
        if (S_ISREG(st.st_mode))
        {
            usize len = strlen(name);
            if (len <= 4 || strcmp(name + len - 4, ".tnc") != 0 ||
                strcmp(name, "mod.tnc") == 0)
            {
                continue;
            }
            if (skip_file != nullptr && strcmp(child, skip_file) == 0)
            {
                continue;
            }
            mod_name = arena_push_str(scratch, str_from_parts(name, len - 4));
        }
        else if (S_ISDIR(st.st_mode))
        {
            mod_name = arena_push_str(scratch, str_from_cstr(name));
        }
        else
        {
            continue;
        }

        if (!str_starts_with_ci(mod_name, prefix))
        {
            continue;
        }
        if (strmap_get_ptr(seen, mod_name) != nullptr)
        {
            continue;
        }
        strmap_put_ptr(seen, mod_name, (void *)1);
        emit_completion_item(sb, first, mod_name, 9, STR_LIT("module"));
    }

    (void)closedir(dir);
}

static bool lsp_is_keyword(Str s);

static bool lsp_file_exists_reg(const char *path)
{
    struct stat stbuf = {};
    return stat(path, &stbuf) == 0 && S_ISREG(stbuf.st_mode);
}

static void lsp_doc_dir(const char *doc_path, char *out, usize out_cap)
{
    const char *slash = strrchr(doc_path, '/');
    if (slash == nullptr)
    {
        (void)snprintf(out, out_cap, ".");
    }
    else if (slash == doc_path)
    {
        (void)snprintf(out, out_cap, "/");
    }
    else
    {
        usize dlen = (usize)(slash - doc_path);
        if (dlen >= out_cap)
        {
            dlen = out_cap - 1;
        }
        memcpy(out, doc_path, dlen);
        out[dlen] = '\0';
    }
}

static bool lsp_try_resolve_mod_file_base(
    Arena *scratch,
    Str    base_no_ext,
    char  *out,
    usize  out_cap
)
{
    StrBuilder c1 = sb_init(scratch);
    sb_append_str(&c1, base_no_ext);
    sb_append_cstr(&c1, ".tnc");
    if (lsp_file_exists_reg(sb_as_cstr(&c1)))
    {
        (void)snprintf(out, out_cap, "%s", sb_as_cstr(&c1));
        return true;
    }
    StrBuilder c2 = sb_init(scratch);
    sb_append_str(&c2, base_no_ext);
    sb_append_cstr(&c2, "/mod.tnc");
    if (lsp_file_exists_reg(sb_as_cstr(&c2)))
    {
        (void)snprintf(out, out_cap, "%s", sb_as_cstr(&c2));
        return true;
    }
    return false;
}

static bool lsp_path_within_root(const char *path, const char *root)
{
    if (path == nullptr || path[0] == '\0' || root == nullptr ||
        root[0] == '\0')
    {
        return false;
    }
    char real_root[PATH_MAX] = {};
    char real_path[PATH_MAX] = {};
    if (realpath(root, real_root) == nullptr ||
        realpath(path, real_path) == nullptr)
    {
        return false;
    }
    usize rlen = strlen(real_root);
    if (strcmp(real_path, real_root) == 0)
    {
        return true;
    }
    if (strncmp(real_path, real_root, rlen) == 0 &&
        (real_root[rlen - 1] == '/' || real_path[rlen] == '/'))
    {
        return true;
    }
    return false;
}

static bool
lsp_is_visible_from(const LspEntry *e, Str doc_path, const char *workspace_root)
{
    if (e == nullptr)
    {
        return false;
    }
    if (str_eq(e->path, doc_path) || e->is_pub)
    {
        return true;
    }
    if (!e->is_pkg || e->path.len == 0 || doc_path.len == 0)
    {
        return false;
    }
    if (e->path.len >= PATH_MAX || doc_path.len >= PATH_MAX)
    {
        return false;
    }
    char ep[PATH_MAX] = {};
    char dp[PATH_MAX] = {};
    memcpy(ep, e->path.ptr, e->path.len);
    memcpy(dp, doc_path.ptr, doc_path.len);
    if (workspace_root != nullptr && workspace_root[0] != '\0')
    {
        return lsp_path_within_root(ep, workspace_root) &&
               lsp_path_within_root(dp, workspace_root) &&
               strstr(ep, "/.tinoc/") == nullptr;
    }
    char edir[PATH_MAX] = {};
    char ddir[PATH_MAX] = {};
    lsp_doc_dir(ep, edir, sizeof(edir));
    lsp_doc_dir(dp, ddir, sizeof(ddir));
    return edir[0] != '\0' && strcmp(edir, ddir) == 0;
}

static bool lsp_mod_has_unsafe_chars(Str s)
{
    for (usize i = 0; i < s.len; i++)
    {
        char c = s.ptr[i];
        if (c == '\0' || c == '/' || c == '\\')
        {
            return true;
        }
    }
    return false;
}

static bool lsp_mod_has_dotdot(Str s)
{
    for (usize i = 0; i + 1 < s.len; i++)
    {
        if (s.ptr[i] == '.' && s.ptr[i + 1] == '.')
        {
            return true;
        }
    }
    return false;
}

static bool lsp_resolve_mod_path_to_file(
    Arena           *scratch,
    const BuildPlan *plan,
    const char      *doc_dir,
    const char      *std_path,
    Str              mod_spec,
    char            *out,
    usize            out_cap
)
{
    if (mod_spec.len == 0 || lsp_mod_has_unsafe_chars(mod_spec))
    {
        return false;
    }

    if (mod_spec.ptr[0] == '.')
    {
        usize rel = 0;
        while (rel < mod_spec.len && mod_spec.ptr[rel] == '.')
        {
            rel++;
        }
        Str rest = str_drop(mod_spec, rel);
        if (lsp_mod_has_dotdot(rest))
        {
            return false;
        }
        StrBuilder b = sb_init(scratch);
        sb_append_cstr(&b, doc_dir);
        for (usize d = 1; d < rel; d++)
        {
            sb_append_cstr(&b, "/..");
        }
        if (rest.len > 0)
        {
            sb_append_char(&b, '/');
            for (usize i = 0; i < rest.len; i++)
            {
                sb_append_char(&b, rest.ptr[i] == '.' ? '/' : rest.ptr[i]);
            }
        }
        if (!lsp_try_resolve_mod_file_base(
                scratch,
                sb_as_str(&b),
                out,
                out_cap
            ))
        {
            return false;
        }
        const char *boundary =
            (plan != nullptr && plan->workspace_root != nullptr &&
             plan->workspace_root[0] != '\0')
                ? plan->workspace_root
                : doc_dir;
        return lsp_path_within_root(out, boundary);
    }

    if (lsp_mod_has_dotdot(mod_spec))
    {
        return false;
    }

    if (str_eq_cstr(mod_spec, "std") ||
        str_starts_with(mod_spec, STR_LIT("std.")))
    {
        if (std_path == nullptr || std_path[0] == '\0')
        {
            return false;
        }
        if (str_eq_cstr(mod_spec, "std"))
        {
            StrBuilder b = sb_init(scratch);
            sb_append_fmt(&b, "%s/mod.tnc", std_path);
            if (lsp_file_exists_reg(sb_as_cstr(&b)))
            {
                (void)snprintf(out, out_cap, "%s", sb_as_cstr(&b));
                return lsp_path_within_root(out, std_path);
            }
            return false;
        }
        Str        sub = str_drop(mod_spec, 4);
        StrBuilder b   = sb_init(scratch);
        sb_append_cstr(&b, std_path);
        sb_append_char(&b, '/');
        for (usize i = 0; i < sub.len; i++)
        {
            sb_append_char(&b, sub.ptr[i] == '.' ? '/' : sub.ptr[i]);
        }
        if (!lsp_try_resolve_mod_file_base(
                scratch,
                sb_as_str(&b),
                out,
                out_cap
            ))
        {
            return false;
        }
        return lsp_path_within_root(out, std_path);
    }

    const char *roots[3] = { doc_dir, nullptr, nullptr };
    usize       rcount   = 1;
    if (plan != nullptr && plan->workspace_root != nullptr &&
        plan->workspace_root[0] != '\0')
    {
        roots[rcount++] = plan->workspace_root;
        StrBuilder srb  = sb_init(scratch);
        sb_append_fmt(&srb, "%s/src", plan->workspace_root);
        roots[rcount++] = sb_to_cstr(&srb, scratch);
    }

    for (usize r = 0; r < rcount; r++)
    {
        StrBuilder b = sb_init(scratch);
        sb_append_cstr(&b, roots[r]);
        sb_append_char(&b, '/');
        for (usize i = 0; i < mod_spec.len; i++)
        {
            sb_append_char(&b, mod_spec.ptr[i] == '.' ? '/' : mod_spec.ptr[i]);
        }
        if (lsp_try_resolve_mod_file_base(scratch, sb_as_str(&b), out, out_cap))
        {
            if (lsp_path_within_root(out, roots[r]))
            {
                return true;
            }
        }
    }
    return false;
}

// Emits visible (`pub` / `pkg`) top-level symbols from `target_file`.
static void lsp_emit_module_pub_exports(
    StrBuilder   *sb,
    Arena        *scratch,
    StrMap       *seen,
    bool         *first,
    const LspDoc *doc,
    const char   *workspace_root,
    const char   *target_file,
    Str           prefix
)
{
    char        real[PATH_MAX] = {};
    const char *canon =
        realpath(target_file, real) != nullptr ? real : target_file;
    Str canon_str = str_from_cstr(canon);
    Str doc_path  = (doc != nullptr && doc->path != nullptr)
                        ? str_from_cstr(doc->path)
                        : STR_EMPTY;

    bool emitted_from_idx = false;
    if (doc != nullptr && doc->has_index)
    {
        const LspFileIndex *fi = lsp_index_find_file(&doc->index, canon_str);
        if (fi != nullptr)
        {
            emitted_from_idx = true;
            for (usize i = 0; i < fi->count; i++)
            {
                const LspEntry *e = fi->entries[i];
                if (!e->is_def ||
                    !lsp_is_visible_from(e, doc_path, workspace_root))
                {
                    continue;
                }
                if (e->kind == LSP_SYM_VAR || e->kind == LSP_SYM_PARAM ||
                    e->kind == LSP_SYM_FIELD || e->kind == LSP_SYM_ENUM_VARIANT)
                {
                    continue;
                }
                if (!str_starts_with_ci(e->name, prefix) ||
                    strmap_get_ptr(seen, e->name) != nullptr)
                {
                    continue;
                }
                strmap_put_ptr(seen, e->name, (void *)1);
                emit_completion_item_doc(
                    sb,
                    first,
                    e->name,
                    lsp_completion_kind(e->kind),
                    e->hover,
                    e->doc
                );
            }
        }
        for (const LspImport *imp = doc->index.imports_head; imp != nullptr;
             imp                  = imp->next)
        {
            if (imp->kind != IMP_NAMESPACE ||
                !str_eq(imp->importer_path, canon_str))
            {
                continue;
            }
            if (!str_starts_with_ci(imp->alias, prefix) ||
                strmap_get_ptr(seen, imp->alias) != nullptr)
            {
                continue;
            }
            strmap_put_ptr(seen, imp->alias, (void *)1);
            emit_completion_item(sb, first, imp->alias, 9, STR_LIT("module"));
        }
    }

    if (emitted_from_idx)
    {
        return;
    }

    // Fast disk scan for `pub` top-level declarations in unopened/unindexed
    // file
    FILE *fp = fopen(canon, "rb");
    if (fp == nullptr)
    {
        return;
    }
    if (fseek(fp, 0, SEEK_END) != 0)
    {
        (void)fclose(fp);
        return;
    }
    long fsz = ftell(fp);
    if (fsz <= 0 || fsz > 4L * 1024L * 1024L)
    {
        (void)fclose(fp);
        return;
    }
    rewind(fp);
    char *buf = (char *)malloc((usize)fsz + 1);
    if (buf == nullptr)
    {
        (void)fclose(fp);
        return;
    }
    usize nread = fread(buf, 1, (usize)fsz, fp);
    (void)fclose(fp);
    buf[nread] = '\0';

    int        bdepth       = 0;
    bool       in_str       = false;
    bool       in_chr       = false;
    bool       in_lcom      = false;
    bool       in_bcom      = false;
    bool       saw_pub      = false;
    bool       want_ident   = false;
    LspSymKind pending_kind = LSP_SYM_PROC;

    for (usize i = 0; i < nread; i++)
    {
        char ch   = buf[i];
        char next = (i + 1 < nread) ? buf[i + 1] : '\0';
        if (ch == '\n')
        {
            in_lcom = false;
            continue;
        }
        if (in_lcom)
        {
            continue;
        }
        if (in_bcom)
        {
            if (ch == '*' && next == '/')
            {
                in_bcom = false;
                i++;
            }
            continue;
        }
        if (in_str)
        {
            if (ch == '\\' && i + 1 < nread)
            {
                i++;
            }
            else if (ch == '"')
            {
                in_str = false;
            }
            continue;
        }
        if (in_chr)
        {
            if (ch == '\\' && i + 1 < nread)
            {
                i++;
            }
            else if (ch == '\'')
            {
                in_chr = false;
            }
            continue;
        }
        if (ch == '/' && next == '/')
        {
            in_lcom = true;
            i++;
            continue;
        }
        if (ch == '/' && next == '*')
        {
            in_bcom = true;
            i++;
            continue;
        }
        if (ch == '"')
        {
            in_str = true;
            continue;
        }
        if (ch == '\'')
        {
            in_chr = true;
            continue;
        }
        if (ch == '{')
        {
            bdepth++;
            saw_pub    = false;
            want_ident = false;
            continue;
        }
        if (ch == '}')
        {
            if (bdepth > 0)
            {
                bdepth--;
            }
            saw_pub    = false;
            want_ident = false;
            continue;
        }
        if (bdepth != 0)
        {
            continue;
        }
        if (isalpha((unsigned char)ch) || ch == '_')
        {
            usize s = i;
            while (i + 1 < nread && is_ident_char(buf[i + 1]))
            {
                i++;
            }
            Str tok = str_from_parts(buf + s, i - s + 1);
            if (want_ident)
            {
                want_ident = false;
                saw_pub    = false;
                if (!lsp_is_keyword(tok) && str_starts_with_ci(tok, prefix) &&
                    strmap_get_ptr(seen, tok) == nullptr)
                {
                    Str dup = arena_push_str(scratch, tok);
                    strmap_put_ptr(seen, dup, (void *)1);
                    emit_completion_item(
                        sb,
                        first,
                        dup,
                        lsp_completion_kind(pending_kind),
                        STR_EMPTY
                    );
                }
            }
            else if (str_eq_cstr(tok, "pub"))
            {
                saw_pub = true;
            }
            else if (saw_pub)
            {
                if (str_eq_cstr(tok, "proc"))
                {
                    want_ident   = true;
                    pending_kind = LSP_SYM_PROC;
                }
                else if (str_eq_cstr(tok, "struct"))
                {
                    want_ident   = true;
                    pending_kind = LSP_SYM_STRUCT;
                }
                else if (str_eq_cstr(tok, "union"))
                {
                    want_ident   = true;
                    pending_kind = LSP_SYM_UNION;
                }
                else if (str_eq_cstr(tok, "enum"))
                {
                    want_ident   = true;
                    pending_kind = LSP_SYM_ENUM;
                }
                else if (str_eq_cstr(tok, "type"))
                {
                    want_ident   = true;
                    pending_kind = LSP_SYM_ALIAS;
                }
                else if (str_eq_cstr(tok, "const") || str_eq_cstr(tok, "mut"))
                {
                    want_ident   = true;
                    pending_kind = LSP_SYM_GLOBAL;
                }
                else if (!str_eq_cstr(tok, "extern"))
                {
                    saw_pub = false;
                }
            }
        }
        else if (ch == ';')
        {
            saw_pub    = false;
            want_ident = false;
        }
    }
    free(buf);
}

// Finds an enclosing `import <base> { ... }` header if `off` is inside one.
static bool
lsp_find_enclosing_import_block(const char *text, usize off, Str *out_base)
{
    int depth = 0;
    for (usize i = off; i > 0; i--)
    {
        char ch = text[i - 1];
        if (ch == '}')
        {
            depth++;
        }
        else if (ch == '{')
        {
            if (depth > 0)
            {
                depth--;
                continue;
            }
            // Found unmatched `{` at index `i - 1`. Scan backwards for header.
            usize hend = i - 1;
            while (hend > 0 &&
                   (text[hend - 1] == ' ' || text[hend - 1] == '\t' ||
                    text[hend - 1] == '\r' || text[hend - 1] == '\n'))
            {
                hend--;
            }
            usize bstart = hend;
            while (bstart > 0 &&
                   (is_ident_char(text[bstart - 1]) || text[bstart - 1] == '.'))
            {
                bstart--;
            }
            if (bstart == hend)
            {
                return false;
            }
            usize kw_end = bstart;
            while (kw_end > 0 &&
                   (text[kw_end - 1] == ' ' || text[kw_end - 1] == '\t'))
            {
                kw_end--;
            }
            if (kw_end >= 6 && memcmp(text + kw_end - 6, "import", 6) == 0 &&
                (kw_end == 6 || !is_ident_char(text[kw_end - 7])))
            {
                *out_base = str_from_parts(text + bstart, hend - bstart);
                return true;
            }
            return false;
        }
    }
    return false;
}

static bool lsp_try_import_completion(
    StrBuilder      *sb,
    bool            *first,
    const BuildPlan *plan,
    const LspDoc    *doc,
    usize            off
)
{
    usize line_start = off;
    while (line_start > 0 && doc->text[line_start - 1] != '\n')
    {
        line_start--;
    }

    const char *p   = doc->text + line_start;
    const char *end = doc->text + off;
    while (p < end && (*p == ' ' || *p == '\t'))
    {
        p++;
    }

    Str  group_base = STR_EMPTY;
    bool in_group   = false;

    if (end - p >= 4 &&
        (memcmp(p, "pub ", 4) == 0 || memcmp(p, "pkg ", 4) == 0))
    {
        p += 4;
        while (p < end && (*p == ' ' || *p == '\t'))
        {
            p++;
        }
    }

    if (end - p >= 7 && memcmp(p, "import", 6) == 0 &&
        (p[6] == ' ' || p[6] == '\t'))
    {
        p += 6;
        while (p < end && (*p == ' ' || *p == '\t'))
        {
            p++;
        }
        // Check inline grouped import: `import std { io`
        const char *lbrace = nullptr;
        for (const char *q = p; q < end; q++)
        {
            if (*q == '{')
            {
                lbrace = q;
                break;
            }
            if (*q == ';')
            {
                return false;
            }
        }
        if (lbrace != nullptr)
        {
            const char *be = lbrace;
            while (be > p && (be[-1] == ' ' || be[-1] == '\t'))
            {
                be--;
            }
            if (be == p)
            {
                return false;
            }
            group_base = str_from_parts(p, (usize)(be - p));
            in_group   = true;
            p          = lbrace + 1;
            // Jump past any earlier `;` on the same line inside `{ ... }`
            for (const char *q = end; q > p; q--)
            {
                if (q[-1] == ';')
                {
                    p = q;
                    break;
                }
            }
            while (p < end && (*p == ' ' || *p == '\t'))
            {
                p++;
            }
        }
    }
    else if (lsp_find_enclosing_import_block(doc->text, off, &group_base))
    {
        in_group = true;
        for (const char *q = end; q > p; q--)
        {
            if (q[-1] == ';' || q[-1] == '{')
            {
                p = q;
                break;
            }
        }
        while (p < end && (*p == ' ' || *p == '\t'))
        {
            p++;
        }
    }
    else
    {
        return false;
    }

    Arena  scratch           = arena_create(kb(64));
    StrMap seen              = strmap_init(&scratch);
    char   doc_dir[PATH_MAX] = {};
    lsp_doc_dir(doc->path, doc_dir, sizeof(doc_dir));
    const char *std_path = tinoc_resolve_std_path(&scratch, plan);

    // Check for selective import `: sym1, sym2`
    const char *colon = nullptr;
    for (const char *q = p; q < end; q++)
    {
        if (*q == ':')
        {
            colon = q;
            break;
        }
        if (*q == ';')
        {
            arena_destroy(&scratch);
            return false;
        }
    }

    if (colon != nullptr)
    {
        const char *me = colon;
        while (me > p && (me[-1] == ' ' || me[-1] == '\t'))
        {
            me--;
        }
        Str mod_part = str_from_parts(p, (usize)(me - p));
        Str full_mod = mod_part;
        if (in_group)
        {
            StrBuilder fb = sb_init(&scratch);
            sb_append_str(&fb, group_base);
            if (mod_part.len > 0)
            {
                sb_append_char(&fb, '.');
                sb_append_str(&fb, mod_part);
            }
            full_mod = sb_as_str(&fb);
        }

        const char *sym_start = end;
        while (sym_start > colon + 1 && is_ident_char(sym_start[-1]))
        {
            sym_start--;
        }
        Str sym_prefix = str_from_parts(sym_start, (usize)(end - sym_start));

        char target_file[PATH_MAX] = {};
        if (lsp_resolve_mod_path_to_file(
                &scratch,
                plan,
                doc_dir,
                std_path,
                full_mod,
                target_file,
                sizeof(target_file)
            ))
        {
            lsp_emit_module_pub_exports(
                sb,
                &scratch,
                &seen,
                first,
                doc,
                plan != nullptr ? plan->workspace_root : nullptr,
                target_file,
                sym_prefix
            );
        }
        arena_destroy(&scratch);
        return true;
    }

    // Reject if there's whitespace, `;`, or path separators inside the module
    // path
    for (const char *q = p; q < end; q++)
    {
        if (*q == ' ' || *q == '\t' || *q == ';' || *q == '/' || *q == '\\')
        {
            arena_destroy(&scratch);
            return false;
        }
    }

    Str imp_part = str_from_parts(p, (usize)(end - p));
    if (in_group)
    {
        StrBuilder fb = sb_init(&scratch);
        sb_append_str(&fb, group_base);
        sb_append_char(&fb, '.');
        sb_append_str(&fb, imp_part);
        imp_part = sb_as_str(&fb);
    }

    if (imp_part.len > 0 && imp_part.ptr[0] == '.')
    {
        usize rel_depth = 0;
        while (rel_depth < imp_part.len && imp_part.ptr[rel_depth] == '.')
        {
            rel_depth++;
        }
        Str   rest    = str_drop(imp_part, rel_depth);
        isize last_dt = -1;
        for (usize i = 0; i < rest.len; i++)
        {
            if (rest.ptr[i] == '.')
            {
                last_dt = (isize)i;
            }
        }
        Str sub    = last_dt >= 0 ? str_take(rest, (usize)last_dt) : STR_EMPTY;
        Str prefix = last_dt >= 0 ? str_drop(rest, (usize)last_dt + 1) : rest;
        StrBuilder dir_sb = sb_init(&scratch);
        sb_append_cstr(&dir_sb, doc_dir);
        for (usize d = 1; d < rel_depth; d++)
        {
            sb_append_cstr(&dir_sb, "/..");
        }
        if (sub.len > 0)
        {
            sb_append_char(&dir_sb, '/');
            for (usize i = 0; i < sub.len; i++)
            {
                sb_append_char(&dir_sb, sub.ptr[i] == '.' ? '/' : sub.ptr[i]);
            }
        }
        const char *boundary =
            (plan != nullptr && plan->workspace_root != nullptr &&
             plan->workspace_root[0] != '\0')
                ? plan->workspace_root
                : doc_dir;
        const char *target_dir = sb_as_cstr(&dir_sb);
        if (lsp_path_within_root(target_dir, boundary))
        {
            lsp_emit_dir_modules(
                sb,
                &scratch,
                &seen,
                first,
                target_dir,
                doc->path,
                prefix
            );
        }
    }
    else if (str_starts_with(imp_part, STR_LIT("std.")))
    {
        if (std_path != nullptr && std_path[0] != '\0')
        {
            Str   rest    = str_drop(imp_part, 4);
            isize last_dt = -1;
            for (usize i = 0; i < rest.len; i++)
            {
                if (rest.ptr[i] == '.')
                {
                    last_dt = (isize)i;
                }
            }
            Str sub = last_dt >= 0 ? str_take(rest, (usize)last_dt) : STR_EMPTY;
            Str prefix =
                last_dt >= 0 ? str_drop(rest, (usize)last_dt + 1) : rest;
            StrBuilder dir_sb = sb_init(&scratch);
            sb_append_cstr(&dir_sb, std_path);
            if (sub.len > 0)
            {
                sb_append_char(&dir_sb, '/');
                for (usize i = 0; i < sub.len; i++)
                {
                    sb_append_char(
                        &dir_sb,
                        sub.ptr[i] == '.' ? '/' : sub.ptr[i]
                    );
                }
            }
            const char *target_dir = sb_as_cstr(&dir_sb);
            if (lsp_path_within_root(target_dir, std_path))
            {
                lsp_emit_dir_modules(
                    sb,
                    &scratch,
                    &seen,
                    first,
                    target_dir,
                    nullptr,
                    prefix
                );
            }
        }
    }
    else
    {
        isize last_dt = -1;
        for (usize i = 0; i < imp_part.len; i++)
        {
            if (imp_part.ptr[i] == '.')
            {
                last_dt = (isize)i;
            }
        }
        if (last_dt < 0)
        {
            if (std_path != nullptr && std_path[0] != '\0' &&
                str_starts_with_ci(STR_LIT("std"), imp_part))
            {
                strmap_put_ptr(&seen, STR_LIT("std"), (void *)1);
                emit_completion_item(
                    sb,
                    first,
                    STR_LIT("std"),
                    9,
                    STR_LIT("standard library")
                );
            }
            lsp_emit_dir_modules(
                sb,
                &scratch,
                &seen,
                first,
                doc_dir,
                doc->path,
                imp_part
            );
            if (plan != nullptr && plan->workspace_root != nullptr &&
                plan->workspace_root[0] != '\0' &&
                strcmp(plan->workspace_root, doc_dir) != 0)
            {
                lsp_emit_dir_modules(
                    sb,
                    &scratch,
                    &seen,
                    first,
                    plan->workspace_root,
                    doc->path,
                    imp_part
                );
            }
        }
        else
        {
            Str        sub    = str_take(imp_part, (usize)last_dt);
            Str        prefix = str_drop(imp_part, (usize)last_dt + 1);
            StrBuilder dir_sb = sb_init(&scratch);
            sb_append_cstr(&dir_sb, doc_dir);
            sb_append_char(&dir_sb, '/');
            for (usize i = 0; i < sub.len; i++)
            {
                sb_append_char(&dir_sb, sub.ptr[i] == '.' ? '/' : sub.ptr[i]);
            }
            lsp_emit_dir_modules(
                sb,
                &scratch,
                &seen,
                first,
                sb_as_cstr(&dir_sb),
                doc->path,
                prefix
            );
            if (plan != nullptr && plan->workspace_root != nullptr &&
                plan->workspace_root[0] != '\0' &&
                strcmp(plan->workspace_root, doc_dir) != 0)
            {
                StrBuilder wb = sb_init(&scratch);
                sb_append_cstr(&wb, plan->workspace_root);
                sb_append_char(&wb, '/');
                for (usize i = 0; i < sub.len; i++)
                {
                    sb_append_char(&wb, sub.ptr[i] == '.' ? '/' : sub.ptr[i]);
                }
                lsp_emit_dir_modules(
                    sb,
                    &scratch,
                    &seen,
                    first,
                    sb_as_cstr(&wb),
                    doc->path,
                    prefix
                );
            }
        }
    }

    arena_destroy(&scratch);
    return true;
}

static Str lsp_strip_one_ptr_or_ref(Str ty)
{
    const char *p   = ty.ptr;
    const char *end = ty.ptr + ty.len;
    while (p < end && (*p == ' ' || *p == '\t'))
    {
        p++;
    }
    if (p < end && (*p == '*' || *p == '&'))
    {
        p++;
        while (p < end && (*p == ' ' || *p == '\t'))
        {
            p++;
        }
        if (end - p >= 4 && memcmp(p, "mut ", 4) == 0)
        {
            p += 4;
        }
    }
    return str_from_parts(p, (usize)(end - p));
}

static Str lsp_strip_one_index(Str ty)
{
    const char *p   = ty.ptr;
    const char *end = ty.ptr + ty.len;
    while (p < end && (*p == ' ' || *p == '\t'))
    {
        p++;
    }
    if ((usize)(end - p) == 3 && memcmp(p, "str", 3) == 0)
    {
        return STR_LIT("u8");
    }
    if (p < end && *p == '[')
    {
        while (p < end && *p != ']')
        {
            p++;
        }
        if (p < end && *p == ']')
        {
            p++;
        }
        while (p < end && (*p == ' ' || *p == '\t'))
        {
            p++;
        }
        if (end - p >= 4 && memcmp(p, "mut ", 4) == 0)
        {
            p += 4;
        }
    }
    return str_from_parts(p, (usize)(end - p));
}

static bool lsp_type_has_len_ptr(Str ty)
{
    const char *p   = ty.ptr;
    const char *end = ty.ptr + ty.len;
    while (p < end && (*p == ' ' || *p == '\t'))
    {
        p++;
    }
    usize rem = (usize)(end - p);
    if (rem == 3 && memcmp(p, "str", 3) == 0)
    {
        return true;
    }
    if (rem >= 2 && p[0] == '[' && p[1] == ']')
    {
        return true;
    }
    if (rem >= 2 && p[0] == '[' && isdigit((unsigned char)p[1]))
    {
        return true;
    }
    return false;
}

static Str lsp_strip_type_wrappers(Str ty)
{
    const char *p   = ty.ptr;
    const char *end = ty.ptr + ty.len;
    for (;;)
    {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '*' || *p == '&'))
        {
            p++;
        }
        if (end - p >= 4 && memcmp(p, "mut ", 4) == 0)
        {
            p += 4;
            continue;
        }
        if (p < end && *p == '[')
        {
            while (p < end && *p != ']')
            {
                p++;
            }
            if (p < end && *p == ']')
            {
                p++;
            }
            continue;
        }
        break;
    }
    while (end > p && (end[-1] == ' ' || end[-1] == '\t'))
    {
        end--;
    }
    return str_from_parts(p, (usize)(end - p));
}

static Str lsp_find_field_type(const LspDoc *doc, Str struct_name, Str fname)
{
    if (doc == nullptr || !doc->has_index || struct_name.len == 0 ||
        fname.len == 0)
    {
        return STR_EMPTY;
    }
    Str full = lsp_strip_type_wrappers(struct_name);
    Str base = lsp_unwrap_base_type(struct_name);
    for (const LspEntry *e = doc->index.head; e != nullptr; e = e->next)
    {
        if (e->is_def && e->kind == LSP_SYM_FIELD && str_eq(e->name, fname) &&
            (str_eq(e->owner, full) || str_eq(e->owner, base)))
        {
            return e->type_name.len > 0 ? e->type_name
                                        : lsp_extract_type_from_hover(e);
        }
    }
    return STR_EMPTY;
}

static Str
lsp_find_var_type(const LspDoc *doc, Str doc_path, Str name, u32 line)
{
    const LspEntry     *sym = nullptr;
    const LspFileIndex *fi  = lsp_index_find_file(&doc->index, doc_path);
    if (fi != nullptr)
    {
        for (usize idx = 0; idx < fi->count; idx++)
        {
            const LspEntry *e = fi->entries[idx];
            if (!str_eq(e->name, name))
            {
                continue;
            }
            if (e->kind != LSP_SYM_VAR && e->kind != LSP_SYM_PARAM &&
                e->kind != LSP_SYM_GLOBAL)
            {
                continue;
            }
            if ((e->kind == LSP_SYM_VAR || e->kind == LSP_SYM_PARAM) &&
                e->scope_end_line > 0 &&
                (line < e->scope_start_line || line > e->scope_end_line))
            {
                continue;
            }
            if (e->line <= line && (sym == nullptr || e->line >= sym->line))
            {
                sym = e;
            }
        }
    }
    if (sym != nullptr)
    {
        return sym->type_name.len > 0 ? sym->type_name
                                      : lsp_extract_type_from_hover(sym);
    }
    return STR_EMPTY;
}

static Str
lsp_find_proc_ret_type(const LspDoc *doc, Str mod_path, Str proc_name)
{
    if (doc == nullptr || !doc->has_index || proc_name.len == 0)
    {
        return STR_EMPTY;
    }
    for (const LspEntry *e = doc->index.head; e != nullptr; e = e->next)
    {
        if (!e->is_def || e->kind != LSP_SYM_PROC ||
            !str_eq(e->name, proc_name))
        {
            continue;
        }
        if (mod_path.len > 0 && !str_eq(e->path, mod_path))
        {
            continue;
        }
        return e->type_name.len > 0 ? e->type_name
                                    : lsp_extract_type_from_hover(e);
    }
    return STR_EMPTY;
}

// Resolves a dotted namespace chain (`std`, `std.io`) from `doc_path` to its
// target canonical file path, or STR_EMPTY if not a namespace chain.
static Str lsp_resolve_ns_chain(const LspDoc *doc, Str doc_path, Str chain)
{
    if (doc == nullptr || !doc->has_index || chain.len == 0)
    {
        return STR_EMPTY;
    }
    Str         cur_importer = doc_path;
    const char *p            = chain.ptr;
    const char *end          = chain.ptr + chain.len;
    while (p < end)
    {
        const char *dot = p;
        while (dot < end && *dot != '.')
        {
            dot++;
        }
        Str seg   = str_from_parts(p, (usize)(dot - p));
        Str found = STR_EMPTY;
        for (const LspImport *imp = doc->index.imports_head; imp != nullptr;
             imp                  = imp->next)
        {
            if (imp->kind != IMP_NAMESPACE)
            {
                continue;
            }
            if (str_eq(imp->importer_path, cur_importer) &&
                str_eq(imp->alias, seg))
            {
                found = imp->target_path;
                break;
            }
        }
        if (found.len == 0)
        {
            return STR_EMPTY;
        }
        cur_importer = found;
        p            = (dot < end) ? (dot + 1) : end;
    }
    return cur_importer;
}

static usize
lsp_skip_balanced_back(const char *text, usize pos, char open_ch, char close_ch)
{
    if (pos == 0 || text[pos - 1] != close_ch)
    {
        return pos;
    }
    int   depth = 1;
    usize i     = pos - 1;
    while (i > 0 && depth > 0)
    {
        i--;
        if (text[i] == close_ch)
        {
            depth++;
        }
        else if (text[i] == open_ch)
        {
            depth--;
        }
    }
    return i;
}

// Recursively resolves the type of a postfix receiver ending at `end_off`
// (e.g. `pt`, `r.origin`, `p.*`, `arr[0]`, `make_pt()`, `vec.add_vec(...)`).
static Str lsp_resolve_receiver_type(
    const LspDoc *doc,
    Str           doc_path,
    u32           line,
    usize         end_off,
    int           depth
)
{
    if (depth > 16 || end_off == 0 || doc == nullptr || doc->text == nullptr)
    {
        return STR_EMPTY;
    }
    const char *t = doc->text;
    while (end_off > 0 && (t[end_off - 1] == ' ' || t[end_off - 1] == '\t'))
    {
        end_off--;
    }
    if (end_off == 0)
    {
        return STR_EMPTY;
    }

    // 1. Deref `.*` or `.&`
    if (end_off >= 2 && t[end_off - 2] == '.' &&
        (t[end_off - 1] == '*' || t[end_off - 1] == '&'))
    {
        Str inner = lsp_resolve_receiver_type(
            doc,
            doc_path,
            line,
            end_off - 2,
            depth + 1
        );
        return inner.len > 0 ? lsp_strip_one_ptr_or_ref(inner) : STR_EMPTY;
    }

    // 1b. String literal `"name".`
    if (t[end_off - 1] == '"')
    {
        return STR_LIT("str");
    }

    // 2. Indexing `expr[...]` or array literal `[1, 2].`
    if (t[end_off - 1] == ']')
    {
        usize lb = lsp_skip_balanced_back(t, end_off, '[', ']');
        usize p  = lb;
        while (p > 0 && (t[p - 1] == ' ' || t[p - 1] == '\t'))
        {
            p--;
        }
        bool is_index = p > 0 && (is_ident_char(t[p - 1]) || t[p - 1] == ')' ||
                                  t[p - 1] == ']' || t[p - 1] == '*' ||
                                  t[p - 1] == '&' || t[p - 1] == '"');
        if (!is_index)
        {
            return STR_LIT("[1]u8");
        }
        Str inner =
            lsp_resolve_receiver_type(doc, doc_path, line, lb, depth + 1);
        return inner.len > 0 ? lsp_strip_one_index(inner) : STR_EMPTY;
    }

    // 3. Call `callee(...)` or parenthesized `(expr)`
    if (t[end_off - 1] == ')')
    {
        usize lp = lsp_skip_balanced_back(t, end_off, '(', ')');
        usize ce = lp;
        while (ce > 0 && (t[ce - 1] == ' ' || t[ce - 1] == '\t'))
        {
            ce--;
        }
        if (ce > 0 && is_ident_char(t[ce - 1]))
        {
            usize cs = ce;
            while (cs > 0 && is_ident_char(t[cs - 1]))
            {
                cs--;
            }
            Str callee   = str_from_parts(t + cs, ce - cs);
            Str mod_path = STR_EMPTY;
            if (cs > 0 && t[cs - 1] == '.')
            {
                usize ns_end   = cs - 1;
                usize ns_start = ns_end;
                while (ns_start > 0 && (is_ident_char(t[ns_start - 1]) ||
                                        t[ns_start - 1] == '.'))
                {
                    ns_start--;
                }
                Str ns_chain = str_from_parts(t + ns_start, ns_end - ns_start);
                mod_path     = lsp_resolve_ns_chain(doc, doc_path, ns_chain);
            }
            return lsp_find_proc_ret_type(doc, mod_path, callee);
        }
        return lsp_resolve_receiver_type(
            doc,
            doc_path,
            line,
            end_off - 1,
            depth + 1
        );
    }

    // 4. Identifier (possibly preceded by `lhs.`)
    if (is_ident_char(t[end_off - 1]))
    {
        usize s = end_off;
        while (s > 0 && is_ident_char(t[s - 1]))
        {
            s--;
        }
        Str ident = str_from_parts(t + s, end_off - s);

        if (s > 0 && t[s - 1] == '.')
        {
            // Check if `lhs` is a module namespace (e.g. `ns.GLOBAL`)
            usize ns_end   = s - 1;
            usize ns_start = ns_end;
            while (ns_start > 0 &&
                   (is_ident_char(t[ns_start - 1]) || t[ns_start - 1] == '.'))
            {
                ns_start--;
            }
            Str ns_chain = str_from_parts(t + ns_start, ns_end - ns_start);
            Str mod_path = lsp_resolve_ns_chain(doc, doc_path, ns_chain);
            if (mod_path.len > 0)
            {
                const LspFileIndex *fi =
                    lsp_index_find_file(&doc->index, mod_path);
                if (fi != nullptr)
                {
                    for (usize i = 0; i < fi->count; i++)
                    {
                        const LspEntry *e = fi->entries[i];
                        if (e->is_def && e->kind == LSP_SYM_GLOBAL &&
                            str_eq(e->name, ident))
                        {
                            return e->type_name.len > 0
                                       ? e->type_name
                                       : lsp_extract_type_from_hover(e);
                        }
                    }
                }
                return STR_EMPTY;
            }

            // Otherwise chained field access: `lhs.ident`
            Str lhs_ty = lsp_resolve_receiver_type(
                doc,
                doc_path,
                line,
                s - 1,
                depth + 1
            );
            if (lhs_ty.len == 0)
            {
                return STR_EMPTY;
            }
            if (lsp_type_has_len_ptr(lhs_ty) && str_eq_cstr(ident, "len"))
            {
                return STR_LIT("usize");
            }
            Str base = lsp_unwrap_base_type(lhs_ty);
            return lsp_find_field_type(doc, base, ident);
        }

        return lsp_find_var_type(doc, doc_path, ident, line);
    }

    return STR_EMPTY;
}

static Str
lsp_find_enclosing_proc_ret(const LspDoc *doc, Str doc_path, u32 line)
{
    const LspFileIndex *fi = lsp_index_find_file(&doc->index, doc_path);
    if (fi == nullptr)
    {
        return STR_EMPTY;
    }
    const LspEntry *best = nullptr;
    for (usize i = 0; i < fi->count; i++)
    {
        const LspEntry *e = fi->entries[i];
        if (e->is_def && e->kind == LSP_SYM_PROC && e->line <= line)
        {
            best = e;
        }
    }
    if (best == nullptr)
    {
        return STR_EMPTY;
    }
    return best->type_name.len > 0 ? best->type_name
                                   : lsp_extract_type_from_hover(best);
}

static Str lsp_extract_ok_or_err_type(Str ty, bool want_err)
{
    for (usize i = 0; i < ty.len; i++)
    {
        if (ty.ptr[i] == '!')
        {
            return want_err ? str_take(ty, i) : str_drop(ty, i + 1);
        }
    }
    return ty;
}

// Resolves struct type name for a struct literal whose `{` is at `lbrace`.
static Str lsp_resolve_struct_lit_type(
    const LspDoc *doc,
    Str           doc_path,
    u32           line,
    usize         lbrace,
    int           depth
)
{
    if (depth > 8 || lbrace == 0 || doc == nullptr || doc->text == nullptr)
    {
        return STR_EMPTY;
    }
    const char *t = doc->text;
    usize       p = lbrace;
    while (p > 0 && (t[p - 1] == ' ' || t[p - 1] == '\t' || t[p - 1] == '\r' ||
                     t[p - 1] == '\n'))
    {
        p--;
    }
    if (p == 0)
    {
        return STR_EMPTY;
    }

    // 1. Explicit `TypeName {`, `mod.TypeName {`, or `GenericType(Args) {`
    if (t[p - 1] == ')')
    {
        usize lp = lsp_skip_balanced_back(t, p, '(', ')');
        usize ie = lp;
        while (ie > 0 && (t[ie - 1] == ' ' || t[ie - 1] == '\t'))
        {
            ie--;
        }
        if (ie > 0 && is_ident_char(t[ie - 1]))
        {
            usize is = ie;
            while (is > 0 && is_ident_char(t[is - 1]))
            {
                is--;
            }
            Str base = str_from_parts(t + is, ie - is);
            if (!lsp_is_keyword(base))
            {
                return str_from_parts(t + is, p - is);
            }
        }
        return STR_EMPTY;
    }
    if (is_ident_char(t[p - 1]))
    {
        usize s = p;
        while (s > 0 && is_ident_char(t[s - 1]))
        {
            s--;
        }
        Str name = str_from_parts(t + s, p - s);
        if (!lsp_is_keyword(name))
        {
            return name;
        }
        return STR_EMPTY;
    }

    // 2. Anonymous `.{`
    if (t[p - 1] != '.')
    {
        return STR_EMPTY;
    }
    usize q = p - 1;
    while (q > 0 && (t[q - 1] == ' ' || t[q - 1] == '\t' || t[q - 1] == '\r' ||
                     t[q - 1] == '\n'))
    {
        q--;
    }
    if (q == 0)
    {
        return STR_EMPTY;
    }

    // 2a. `return .{`
    if (q >= 6 && memcmp(t + q - 6, "return", 6) == 0 &&
        (q == 6 || !is_ident_char(t[q - 7])))
    {
        Str ret = lsp_find_enclosing_proc_ret(doc, doc_path, line);
        return lsp_unwrap_base_type(lsp_extract_ok_or_err_type(ret, false));
    }

    // 2b. `= .{` (either `let x: Type = .{`, `x = .{`, or `.field = .{`)
    if (t[q - 1] == '=')
    {
        usize lhs_end = q - 1;
        while (lhs_end > 0 && (t[lhs_end - 1] == ' ' || t[lhs_end - 1] == '\t'))
        {
            lhs_end--;
        }
        usize ls = lhs_end;
        while (ls > 0 && is_ident_char(t[ls - 1]))
        {
            ls--;
        }
        Str lhs_id = str_from_parts(t + ls, lhs_end - ls);
        if (lhs_id.len > 0)
        {
            // Nested `.field = .{` inside an outer struct literal
            if (ls > 0 && t[ls - 1] == '.')
            {
                int bdepth = 0;
                for (usize k = ls - 1; k > 0; k--)
                {
                    if (t[k - 1] == '}')
                    {
                        bdepth++;
                    }
                    else if (t[k - 1] == '{')
                    {
                        if (bdepth > 0)
                        {
                            bdepth--;
                        }
                        else
                        {
                            Str outer = lsp_resolve_struct_lit_type(
                                doc,
                                doc_path,
                                line,
                                k - 1,
                                depth + 1
                            );
                            Str fty = lsp_find_field_type(doc, outer, lhs_id);
                            return lsp_unwrap_base_type(fty);
                        }
                    }
                }
            }
            // Check if preceded by `:` -> explicit type annotation `let x: T =
            // .{`
            usize col_pos = ls;
            while (col_pos > 0 &&
                   (t[col_pos - 1] == ' ' || t[col_pos - 1] == '\t' ||
                    t[col_pos - 1] == '.' || is_ident_char(t[col_pos - 1])))
            {
                col_pos--;
            }
            if (col_pos > 0 && t[col_pos - 1] == ':')
            {
                return lhs_id;
            }
            // Assignment to existing variable `v = .{`
            Str vty = lsp_find_var_type(doc, doc_path, lhs_id, line);
            if (vty.len > 0)
            {
                return lsp_unwrap_base_type(vty);
            }
        }
    }

    return STR_EMPTY;
}

static bool lsp_try_struct_init_completion(
    StrBuilder   *sb,
    Arena        *scratch,
    StrMap       *seen,
    bool         *first,
    const LspDoc *doc,
    Str           doc_path,
    const char   *workspace_root,
    u32           line,
    usize         dot_off,
    Str           prefix
)
{
    const char *t      = doc->text;
    int         bdepth = 0;
    usize       lbrace = USIZE_MAX_VAL;

    for (usize i = dot_off; i > 0; i--)
    {
        char ch = t[i - 1];
        if (ch == '}')
        {
            bdepth++;
        }
        else if (ch == '{')
        {
            if (bdepth > 0)
            {
                bdepth--;
            }
            else
            {
                lbrace = i - 1;
                break;
            }
        }
        else if (ch == ';' && bdepth == 0)
        {
            return false;
        }
    }

    if (lbrace == USIZE_MAX_VAL)
    {
        return false;
    }

    Str st_name = lsp_resolve_struct_lit_type(doc, doc_path, line, lbrace, 0);
    if (st_name.len == 0)
    {
        return false;
    }

    Str st_full = lsp_strip_type_wrappers(st_name);
    Str st_base = lsp_unwrap_base_type(st_name);

    // Verify `st_name` is a known struct/union in the index
    bool is_struct = false;
    for (const LspEntry *e = doc->index.head; e != nullptr; e = e->next)
    {
        if (e->is_def &&
            (e->kind == LSP_SYM_STRUCT || e->kind == LSP_SYM_UNION) &&
            (str_eq(e->name, st_full) || str_eq(e->name, st_base)))
        {
            is_struct = true;
            break;
        }
    }

    if (!is_struct)
    {
        return false;
    }

    // Collect already-initialized `.field =` names at depth 0 inside `{ ... }`
    int depth = 0;
    for (usize i = lbrace + 1; i < dot_off; i++)
    {
        char ch = t[i];
        if (ch == '{' || ch == '(' || ch == '[')
        {
            depth++;
        }
        else if (ch == '}' || ch == ')' || ch == ']')
        {
            if (depth > 0)
            {
                depth--;
            }
        }
        else if (ch == '.' && depth == 0 && i + 1 < dot_off &&
                 (isalpha((unsigned char)t[i + 1]) || t[i + 1] == '_'))
        {
            usize fs = i + 1;
            usize fe = fs;
            while (fe < dot_off && is_ident_char(t[fe]))
            {
                fe++;
            }
            usize eq = fe;
            while (eq < dot_off && (t[eq] == ' ' || t[eq] == '\t'))
            {
                eq++;
            }
            if (eq < dot_off && t[eq] == '=')
            {
                Str used =
                    arena_push_str(scratch, str_from_parts(t + fs, fe - fs));
                strmap_put_ptr(seen, used, (void *)1);
            }
        }
    }

    for (const LspEntry *e = doc->index.head; e != nullptr; e = e->next)
    {
        if (!e->is_def || e->kind != LSP_SYM_FIELD ||
            (!str_eq(e->owner, st_full) && !str_eq(e->owner, st_base)))
        {
            continue;
        }

        if (!lsp_is_visible_from(e, doc_path, workspace_root))
        {
            continue;
        }
        if (!str_starts_with_ci(e->name, prefix) ||
            strmap_get_ptr(seen, e->name) != nullptr)
        {
            continue;
        }
        strmap_put_ptr(seen, e->name, (void *)1);
        emit_completion_item_doc(
            sb,
            first,
            e->name,
            lsp_completion_kind(e->kind),
            e->hover,
            e->doc
        );
    }
    return true;
}

static Str lsp_infer_expected_enum(
    const LspDoc *doc,
    Str           doc_path,
    u32           line,
    usize         dot_off
)
{
    const char *t = doc->text;
    usize       p = dot_off;
    while (p > 0 && (t[p - 1] == ' ' || t[p - 1] == '\t'))
    {
        p--;
    }
    if (p == 0)
    {
        return STR_EMPTY;
    }

    // `return .` -> error enum or return enum of enclosing proc
    if (p >= 6 && memcmp(t + p - 6, "return", 6) == 0 &&
        (p == 6 || !is_ident_char(t[p - 7])))
    {
        Str ret = lsp_find_enclosing_proc_ret(doc, doc_path, line);
        return lsp_unwrap_base_type(lsp_extract_ok_or_err_type(ret, true));
    }

    // `x == .` or `x != .`
    if (p >= 2 && (t[p - 2] == '=' || t[p - 2] == '!') && t[p - 1] == '=')
    {
        Str lhs_ty = lsp_resolve_receiver_type(doc, doc_path, line, p - 2, 0);
        return lsp_unwrap_base_type(lhs_ty);
    }

    // `let x: EnumName = .` or `x = .`
    if (t[p - 1] == '=')
    {
        usize q = p - 1;
        while (q > 0 && (t[q - 1] == ' ' || t[q - 1] == '\t'))
        {
            q--;
        }
        usize s = q;
        while (s > 0 && is_ident_char(t[s - 1]))
        {
            s--;
        }
        Str id = str_from_parts(t + s, q - s);
        if (id.len > 0)
        {
            usize col_pos = s;
            while (col_pos > 0 &&
                   (t[col_pos - 1] == ' ' || t[col_pos - 1] == '\t' ||
                    t[col_pos - 1] == '.' || is_ident_char(t[col_pos - 1])))
            {
                col_pos--;
            }
            if (col_pos > 0 && t[col_pos - 1] == ':')
            {
                return id;
            }
            Str vty = lsp_find_var_type(doc, doc_path, id, line);
            if (vty.len > 0)
            {
                return lsp_unwrap_base_type(vty);
            }
        }
    }

    return STR_EMPTY;
}

static void lsp_handle_completion(
    Arena           *req_arena,
    const BuildPlan *plan,
    const LspState  *st,
    LspDoc          *doc,
    u32              line,
    u32              col,
    Str              id_raw
)
{
    StrBuilder sb = sb_init(req_arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);
    sb_append_cstr(&sb, ",\"result\":{\"isIncomplete\":false,\"items\":[");

    bool first = true;

    if (doc != nullptr && doc->text != nullptr)
    {
        usize off = doc_pos_to_offset(doc, line, col);
        if (lsp_try_import_completion(&sb, &first, plan, doc, off))
        {
            sb_append_cstr(&sb, "]}}");
            lsp_send(sb_as_str(&sb));
            return;
        }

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
                { "assert_eq", "@assert_eq(a, b): void" },
                { "error_name", "@error_name(err): str" },
                { "va_start", "@va_start(&mut ap): void" },
                { "va_arg", "@va_arg(T, &mut ap): T" },
                { "va_end", "@va_end(&mut ap): void" },
                { "va_copy", "@va_copy(&mut dst, &mut src): void" },
                { "compile_error", "@compile_error(msg): void" },
                { "is_int", "@is_int(T): bool" },
                { "is_float", "@is_float(T): bool" },
                { "is_signed", "@is_signed(T): bool" },
                { "is_unsigned", "@is_unsigned(T): bool" },
                { "is_bool", "@is_bool(T): bool" },
                { "is_pointer", "@is_pointer(T): bool" },
                { "is_ref", "@is_ref(T): bool" },
                { "is_slice", "@is_slice(T): bool" },
                { "is_array", "@is_array(T): bool" },
                { "is_struct", "@is_struct(T): bool" },
                { "is_union", "@is_union(T): bool" },
                { "is_enum", "@is_enum(T): bool" },
                { "has_field", "@has_field(T, field_name): bool" },
                { "type_name", "@type_name(T): str" },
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
        else if (trigger == '$')
        {
            // Collect in-scope `$Name` generic parameters from enclosing decl
            Arena  scratch = arena_create(kb(16));
            StrMap seen    = strmap_init(&scratch);

            usize decl_start = 0;
            int   bdepth     = 0;
            for (usize i = start; i > 0; i--)
            {
                char ch = doc->text[i - 1];
                if (ch == '}')
                {
                    bdepth++;
                }
                else if (ch == '{')
                {
                    if (bdepth > 0)
                    {
                        bdepth--;
                    }
                }
                else if (bdepth == 0 && (i == 1 || doc->text[i - 2] == '\n'))
                {
                    const char *lp = doc->text + (i - 1);
                    while (*lp == ' ' || *lp == '\t')
                    {
                        lp++;
                    }
                    if (strncmp(lp, "pub ", 4) == 0 ||
                        strncmp(lp, "pkg ", 4) == 0)
                    {
                        lp += 4;
                        while (*lp == ' ' || *lp == '\t')
                        {
                            lp++;
                        }
                    }
                    if (strncmp(lp, "proc ", 5) == 0 ||
                        strncmp(lp, "struct ", 7) == 0 ||
                        strncmp(lp, "union ", 6) == 0 ||
                        strncmp(lp, "enum ", 5) == 0 ||
                        strncmp(lp, "type ", 5) == 0 ||
                        strncmp(lp, "const ", 6) == 0)
                    {
                        decl_start = (usize)(lp - doc->text);
                        break;
                    }
                }
            }

            usize scan_end = start - 1;
            for (usize i = decl_start; i < scan_end; i++)
            {
                if (doc->text[i] == '$' && i + 1 < scan_end &&
                    (isalpha((unsigned char)doc->text[i + 1]) ||
                     doc->text[i + 1] == '_'))
                {
                    usize ns = i + 1;
                    usize ne = ns;
                    while (ne < scan_end && is_ident_char(doc->text[ne]))
                    {
                        ne++;
                    }
                    Str gname = str_from_parts(doc->text + ns, ne - ns);
                    if (str_starts_with_ci(gname, prefix) &&
                        strmap_get_ptr(&seen, gname) == nullptr)
                    {
                        Str dup = arena_push_str(&scratch, gname);
                        strmap_put_ptr(&seen, dup, (void *)1);
                        usize p = ne;
                        while (p < scan_end &&
                               (doc->text[p] == ' ' || doc->text[p] == '\t'))
                        {
                            p++;
                        }
                        bool is_const = (p < scan_end && doc->text[p] == ':');
                        emit_completion_item(
                            &sb,
                            &first,
                            dup,
                            is_const ? 21 : 25,
                            is_const ? STR_LIT("const generic parameter")
                                     : STR_LIT("generic type parameter")
                        );
                    }
                    i = ne;
                }
            }
            arena_destroy(&scratch);
        }
        else if (trigger == '#')
        {
            static const struct
            {
                const char *name;
                const char *sig;
            } TAGS[] = {
                { "align", "#align N — override struct alignment" },
                { "export", "#export \"sym\" — export symbol to C ABI" },
                { "cname", "#cname \"sym\" — bind to exact C symbol name" },
                { "c_struct", "#c_struct — emit unmangled C struct layout" },
                { "link", "#link \"lib\" — link native library (-llib)" },
                { "test", "#test \"label\" — register unit test procedure" },
            };

            for (usize ti = 0; ti < sizeof(TAGS) / sizeof(TAGS[0]); ti++)
            {
                Str nm = { .ptr = TAGS[ti].name, .len = strlen(TAGS[ti].name) };
                if (str_starts_with_ci(nm, prefix))
                {
                    Str dt = { .ptr = TAGS[ti].sig,
                               .len = strlen(TAGS[ti].sig) };
                    emit_completion_item(&sb, &first, nm, 14, dt);
                }
            }
        }

        else if (trigger == '.')
        {
            usize dot_off = start - 1;
            char  prev_ch = dot_off > 0 ? doc->text[dot_off - 1] : '\0';
            bool  has_lhs = is_ident_char(prev_ch) || prev_ch == ')' ||
                           prev_ch == ']' || prev_ch == '*' || prev_ch == '&' ||
                           prev_ch == '"';

            if (doc->has_index)
            {
                Arena  scratch = arena_create(kb(64));
                StrMap seen    = strmap_init(&scratch);
                Str doc_path   = { .ptr = doc->path, .len = strlen(doc->path) };

                if (!has_lhs)
                {
                    // 0. Struct initializer `.field` completion
                    if (!lsp_try_struct_init_completion(
                            &sb,
                            &scratch,
                            &seen,
                            &first,
                            doc,
                            doc_path,
                            plan != nullptr ? plan->workspace_root : nullptr,
                            line,
                            dot_off,
                            prefix
                        ))
                    {
                        // Leading-dot enum variant: narrow by expected enum if
                        // known
                        Str expected_enum = lsp_infer_expected_enum(
                            doc,
                            doc_path,
                            line,
                            dot_off
                        );
                        bool has_matching = false;
                        if (expected_enum.len > 0)
                        {
                            for (const LspEntry *e = doc->index.head;
                                 e != nullptr;
                                 e = e->next)
                            {
                                if (e->is_def &&
                                    e->kind == LSP_SYM_ENUM_VARIANT &&
                                    str_eq(e->owner, expected_enum))
                                {
                                    has_matching = true;
                                    break;
                                }
                            }
                        }

                        for (const LspEntry *e = doc->index.head; e != nullptr;
                             e                 = e->next)
                        {
                            if (!e->is_def || e->kind != LSP_SYM_ENUM_VARIANT)
                            {
                                continue;
                            }
                            if (has_matching &&
                                !str_eq(e->owner, expected_enum))
                            {
                                continue;
                            }
                            if (!str_starts_with_ci(e->name, prefix) ||
                                strmap_get_ptr(&seen, e->name) != nullptr)
                            {
                                continue;
                            }
                            strmap_put_ptr(&seen, e->name, (void *)1);
                            emit_completion_item_doc(
                                &sb,
                                &first,
                                e->name,
                                lsp_completion_kind(e->kind),
                                e->hover,
                                e->doc
                            );
                        }
                    }
                }
                else
                {
                    bool handled = false;

                    // 1. Imported module namespace chain (`helper.`, `std.io.`)
                    if (is_ident_char(prev_ch))
                    {
                        usize ns_start = dot_off;
                        while (ns_start > 0 &&
                               (is_ident_char(doc->text[ns_start - 1]) ||
                                doc->text[ns_start - 1] == '.'))
                        {
                            ns_start--;
                        }
                        Str ns_chain = str_from_parts(
                            doc->text + ns_start,
                            dot_off - ns_start
                        );
                        Str mod_target =
                            lsp_resolve_ns_chain(doc, doc_path, ns_chain);
                        if (mod_target.len > 0)
                        {
                            handled = true;
                            lsp_emit_module_pub_exports(
                                &sb,
                                &scratch,
                                &seen,
                                &first,
                                doc,
                                plan != nullptr ? plan->workspace_root
                                                : nullptr,
                                arena_push_cstr(&scratch, mod_target),
                                prefix
                            );
                        }
                    }

                    // 2. Enum type receiver (`CalcErr.`, `std.io.IoErr.`)
                    if (!handled && is_ident_char(prev_ch))
                    {
                        usize es = dot_off;
                        while (es > 0 && is_ident_char(doc->text[es - 1]))
                        {
                            es--;
                        }
                        Str ename =
                            str_from_parts(doc->text + es, dot_off - es);
                        bool is_enum = false;
                        for (const LspEntry *e = doc->index.head; e != nullptr;
                             e                 = e->next)
                        {
                            if (e->is_def && e->kind == LSP_SYM_ENUM &&
                                str_eq(e->name, ename))
                            {
                                is_enum = true;
                                break;
                            }
                        }
                        if (is_enum)
                        {
                            handled = true;
                            for (const LspEntry *e = doc->index.head;
                                 e != nullptr;
                                 e = e->next)
                            {
                                if (!e->is_def ||
                                    e->kind != LSP_SYM_ENUM_VARIANT ||
                                    !str_eq(e->owner, ename))
                                {
                                    continue;
                                }
                                if (!str_starts_with_ci(e->name, prefix) ||
                                    strmap_get_ptr(&seen, e->name) != nullptr)
                                {
                                    continue;
                                }
                                strmap_put_ptr(&seen, e->name, (void *)1);
                                emit_completion_item_doc(
                                    &sb,
                                    &first,
                                    e->name,
                                    lsp_completion_kind(e->kind),
                                    e->hover,
                                    e->doc
                                );
                            }
                        }
                    }

                    // 3. Chained receiver type (`v.`, `p.*.`, `a.b.`, `fn().`,
                    // `arr[0].`)
                    if (!handled)
                    {
                        Str ty = lsp_resolve_receiver_type(
                            doc,
                            doc_path,
                            line,
                            dot_off,
                            0
                        );
                        if (ty.len > 0)
                        {
                            handled = true;
                            if (lsp_type_has_len_ptr(ty))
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
                            else
                            {
                                Str full_ty = lsp_strip_type_wrappers(ty);
                                Str base_ty = lsp_unwrap_base_type(ty);
                                for (const LspEntry *e = doc->index.head;
                                     e != nullptr;
                                     e = e->next)
                                {
                                    if (!e->is_def ||
                                        e->kind != LSP_SYM_FIELD ||
                                        (!str_eq(e->owner, full_ty) &&
                                         !str_eq(e->owner, base_ty)))
                                    {
                                        continue;
                                    }

                                    if (!lsp_is_visible_from(
                                            e,
                                            doc_path,
                                            plan != nullptr
                                                ? plan->workspace_root
                                                : nullptr
                                        ))
                                    {
                                        continue;
                                    }
                                    if (!str_starts_with_ci(e->name, prefix) ||
                                        strmap_get_ptr(&seen, e->name) !=
                                            nullptr)
                                    {
                                        continue;
                                    }
                                    strmap_put_ptr(&seen, e->name, (void *)1);
                                    emit_completion_item_doc(
                                        &sb,
                                        &first,
                                        e->name,
                                        lsp_completion_kind(e->kind),
                                        e->hover,
                                        e->doc
                                    );
                                }
                            }
                        }
                    }

                    // 4. Fallback if receiver type could not be resolved
                    if (!handled)
                    {
                        for (const LspEntry *e = doc->index.head; e != nullptr;
                             e                 = e->next)
                        {
                            if (!e->is_def || e->kind != LSP_SYM_FIELD)
                            {
                                continue;
                            }
                            if (!str_starts_with_ci(e->name, prefix) ||
                                strmap_get_ptr(&seen, e->name) != nullptr)
                            {
                                continue;
                            }
                            strmap_put_ptr(&seen, e->name, (void *)1);
                            emit_completion_item_doc(
                                &sb,
                                &first,
                                e->name,
                                lsp_completion_kind(e->kind),
                                e->hover,
                                e->doc
                            );
                        }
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
                arena_destroy(&scratch);
            }
        }
        else
        {
            (void)st;
            Arena  scratch  = arena_create(kb(64));
            StrMap seen     = strmap_init(&scratch);
            Str    doc_path = { .ptr = doc->path, .len = strlen(doc->path) };
            if (doc->has_index)
            {
                const LspFileIndex *fi =
                    lsp_index_find_file(&doc->index, doc_path);
                if (fi != nullptr)
                {
                    for (usize idx = 0; idx < fi->count; idx++)
                    {
                        const LspEntry *e = fi->entries[idx];
                        if (!e->is_def || e->kind == LSP_SYM_FIELD ||
                            e->kind == LSP_SYM_ENUM_VARIANT)
                        {
                            continue;
                        }
                        if ((e->kind == LSP_SYM_VAR ||
                             e->kind == LSP_SYM_PARAM) &&
                            e->scope_end_line > 0 &&
                            (line < e->scope_start_line ||
                             line > e->scope_end_line))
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
                        emit_completion_item_doc(
                            &sb,
                            &first,
                            e->name,
                            lsp_completion_kind(e->kind),
                            e->hover,
                            e->doc
                        );
                    }
                }

                // Include imported namespaces, selective symbols, and glob
                // symbols
                for (const LspImport *imp = doc->index.imports_head;
                     imp != nullptr;
                     imp = imp->next)
                {
                    if (!str_eq(imp->importer_path, doc_path))
                    {
                        continue;
                    }
                    if (imp->kind == IMP_NAMESPACE)
                    {
                        if (!str_starts_with_ci(imp->alias, prefix) ||
                            strmap_get_ptr(&seen, imp->alias) != nullptr)
                        {
                            continue;
                        }
                        strmap_put_ptr(&seen, imp->alias, (void *)1);
                        emit_completion_item(
                            &sb,
                            &first,
                            imp->alias,
                            9,
                            STR_LIT("module")
                        );
                    }
                    else if (imp->kind == IMP_SELECTIVE)
                    {
                        if (!str_starts_with_ci(imp->alias, prefix) ||
                            strmap_get_ptr(&seen, imp->alias) != nullptr)
                        {
                            continue;
                        }
                        const LspFileIndex *tfi =
                            lsp_index_find_file(&doc->index, imp->target_path);
                        if (tfi != nullptr)
                        {
                            for (usize ti = 0; ti < tfi->count; ti++)
                            {
                                const LspEntry *e = tfi->entries[ti];
                                if (e->is_def &&
                                    str_eq(e->name, imp->orig_name))
                                {
                                    strmap_put_ptr(
                                        &seen,
                                        imp->alias,
                                        (void *)1
                                    );
                                    emit_completion_item_doc(
                                        &sb,
                                        &first,
                                        imp->alias,
                                        lsp_completion_kind(e->kind),
                                        e->hover,
                                        e->doc
                                    );
                                    break;
                                }
                            }
                        }
                    }
                    else if (imp->kind == IMP_GLOB)
                    {
                        const LspFileIndex *tfi =
                            lsp_index_find_file(&doc->index, imp->target_path);
                        if (tfi != nullptr)
                        {
                            for (usize ti = 0; ti < tfi->count; ti++)
                            {
                                const LspEntry *e = tfi->entries[ti];
                                if (!e->is_def ||
                                    !lsp_is_visible_from(
                                        e,
                                        doc_path,
                                        plan != nullptr ? plan->workspace_root
                                                        : nullptr
                                    ) ||
                                    e->kind == LSP_SYM_VAR ||
                                    e->kind == LSP_SYM_PARAM ||
                                    e->kind == LSP_SYM_FIELD ||
                                    e->kind == LSP_SYM_ENUM_VARIANT)
                                {
                                    continue;
                                }
                                if (!str_starts_with_ci(e->name, prefix) ||
                                    strmap_get_ptr(&seen, e->name) != nullptr)
                                {
                                    continue;
                                }
                                strmap_put_ptr(&seen, e->name, (void *)1);
                                emit_completion_item_doc(
                                    &sb,
                                    &first,
                                    e->name,
                                    lsp_completion_kind(e->kind),
                                    e->hover,
                                    e->doc
                                );
                            }
                        }
                    }
                }
            }

            static const char *const KEYWORDS[] = {
                "proc",   "struct",  "union",    "enum",   "type",  "let",
                "mut",    "const",   "if",       "else",   "when",  "where",
                "while",  "loop",    "for",      "switch", "break", "continue",
                "return", "defer",   "errdefer", "try",    "catch", "import",
                "extern", "pub",     "pkg",      "and",    "or",    "true",
                "false",  "nullptr",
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
                "i8",   "i16", "i32",   "i64",   "isize",   "u8",   "u16",
                "u32",  "u64", "usize", "f32",   "f64",     "bool", "char",
                "void", "str", "c_str", "c_int", "va_list",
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
            arena_destroy(&scratch);
        }
    }

    sb_append_cstr(&sb, "]}}");
    lsp_send(sb_as_str(&sb));
}

// === Tier 1 LSP Features ===

static bool str_contains_ci(Str hay, Str needle)
{
    if (needle.len == 0)
    {
        return true;
    }
    if (hay.len < needle.len)
    {
        return false;
    }
    for (usize i = 0; i + needle.len <= hay.len; i++)
    {
        bool ok = true;
        for (usize j = 0; j < needle.len; j++)
        {
            if (tolower((unsigned char)hay.ptr[i + j]) !=
                tolower((unsigned char)needle.ptr[j]))
            {
                ok = false;
                break;
            }
        }
        if (ok)
        {
            return true;
        }
    }
    return false;
}

static bool lsp_is_keyword(Str s)
{
    static const char *const KWS[] = {
        "proc",  "struct", "union",  "enum",     "type",   "let",   "mut",
        "const", "if",     "else",   "when",     "where",  "while", "loop",
        "for",   "switch", "break",  "continue", "return", "defer", "errdefer",
        "try",   "catch",  "import", "extern",   "pub",    "pkg",   "and",
        "or",    "true",   "false",  "nullptr",
    };
    for (usize i = 0; i < sizeof(KWS) / sizeof(KWS[0]); i++)
    {
        if (str_eq_cstr(s, KWS[i]))
        {
            return true;
        }
    }
    return false;
}

static bool lsp_is_valid_ident(Str s)
{
    if (s.len == 0)
    {
        return false;
    }
    if (!(isalpha((unsigned char)s.ptr[0]) || s.ptr[0] == '_'))
    {
        return false;
    }
    for (usize i = 1; i < s.len; i++)
    {
        if (!is_ident_char(s.ptr[i]))
        {
            return false;
        }
    }
    return !lsp_is_keyword(s);
}

static Str lsp_extract_type_from_hover(const LspEntry *e)
{
    if (e == nullptr || e->hover.len == 0)
    {
        return STR_EMPTY;
    }
    const char *p   = e->hover.ptr;
    const char *end = p + e->hover.len;

    if (e->kind == LSP_SYM_PROC)
    {
        for (const char *q = p; q + 2 < end; q++)
        {
            if (q[0] == ')' && q[1] == ':' && q[2] == ' ')
            {
                p = q + 3;
                return str_from_parts(p, (usize)(end - p));
            }
        }
        return STR_EMPTY;
    }

    for (const char *q = p; q + 1 < end; q++)
    {
        if (q[0] == ':' && q[1] == ' ')
        {
            p = q + 2;
            for (const char *r = p; r + 2 < end; r++)
            {
                if (r[0] == ' ' && r[1] == '=' && r[2] == ' ')
                {
                    end = r;
                    break;
                }
            }
            return str_from_parts(p, (usize)(end - p));
        }
    }
    return STR_EMPTY;
}

static Str lsp_unwrap_base_type(Str ty)
{
    const char *p   = ty.ptr;
    const char *end = ty.ptr + ty.len;
    for (;;)
    {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '*' || *p == '&'))
        {
            p++;
        }
        if (end - p >= 4 && memcmp(p, "mut ", 4) == 0)
        {
            p += 4;
            continue;
        }
        if (p < end && *p == '[')
        {
            while (p < end && *p != ']')
            {
                p++;
            }
            if (p < end && *p == ']')
            {
                p++;
            }
            continue;
        }
        break;
    }
    const char *start = p;
    while (p < end && is_ident_char(*p))
    {
        p++;
    }
    return str_from_parts(start, (usize)(p - start));
}

static const LspEntry *
lsp_find_type_def(const LspState *st, const LspDoc *doc, Str type_name)
{
    if (type_name.len == 0)
    {
        return nullptr;
    }
    if (doc != nullptr && doc->has_index)
    {
        for (const LspEntry *e = doc->index.head; e != nullptr; e = e->next)
        {
            if (e->is_def &&
                (e->kind == LSP_SYM_STRUCT || e->kind == LSP_SYM_UNION ||
                 e->kind == LSP_SYM_ENUM || e->kind == LSP_SYM_ALIAS) &&
                str_eq(e->name, type_name))
            {
                return e;
            }
        }
    }
    for (usize i = 0; i < st->count; i++)
    {
        const LspDoc *d = &st->docs[i];
        if (d == doc || !d->has_index)
        {
            continue;
        }
        for (const LspEntry *e = d->index.head; e != nullptr; e = e->next)
        {
            if (e->is_def &&
                (e->kind == LSP_SYM_STRUCT || e->kind == LSP_SYM_UNION ||
                 e->kind == LSP_SYM_ENUM || e->kind == LSP_SYM_ALIAS) &&
                str_eq(e->name, type_name))
            {
                return e;
            }
        }
    }
    return nullptr;
}

static void lsp_handle_type_definition(
    Arena        *req_arena,
    LspState     *st,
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

    if (e == nullptr)
    {
        sb_append_cstr(&sb, ",\"result\":null}");
        lsp_send(sb_as_str(&sb));
        return;
    }

    const LspEntry *tdef = nullptr;
    if (e->kind == LSP_SYM_STRUCT || e->kind == LSP_SYM_UNION ||
        e->kind == LSP_SYM_ENUM || e->kind == LSP_SYM_ALIAS)
    {
        if (e->def_path.len > 0)
        {
            Str def_uri = lsp_cached_path_to_uri(st, req_arena, e->def_path);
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
            return;
        }
    }

    Str ty =
        e->type_name.len > 0 ? e->type_name : lsp_extract_type_from_hover(e);
    if (ty.len > 0)
    {
        const char *bang = nullptr;
        for (usize i = 0; i < ty.len; i++)
        {
            if (ty.ptr[i] == '!')
            {
                bang = ty.ptr + i;
                break;
            }
        }
        if (bang != nullptr)
        {
            Str ok_part = str_from_parts(
                bang + 1,
                (usize)((ty.ptr + ty.len) - (bang + 1))
            );
            Str err_part = str_from_parts(ty.ptr, (usize)(bang - ty.ptr));
            tdef = lsp_find_type_def(st, doc, lsp_unwrap_base_type(ok_part));
            if (tdef == nullptr)
            {
                tdef =
                    lsp_find_type_def(st, doc, lsp_unwrap_base_type(err_part));
            }
        }
        else
        {
            tdef = lsp_find_type_def(st, doc, lsp_unwrap_base_type(ty));
        }
    }

    if (tdef == nullptr || tdef->def_path.len == 0)
    {
        sb_append_cstr(&sb, ",\"result\":null}");
        lsp_send(sb_as_str(&sb));
        return;
    }

    Str uri = lsp_cached_path_to_uri(st, req_arena, tdef->def_path);
    sb_append_cstr(&sb, ",\"result\":{\"uri\":");
    sb_append_json_str(&sb, uri);

    sb_append_fmt(
        &sb,
        ",\"range\":{\"start\":{\"line\":%u,\"character\":%u},"
        "\"end\":{\"line\":%u,\"character\":%u}}}}",
        tdef->def_line,
        tdef->def_col,
        tdef->def_end_line,
        tdef->def_end_col
    );
    lsp_send(sb_as_str(&sb));
}

static bool lsp_entry_is_write(LspDoc *doc, const LspEntry *e)
{
    if (e->is_def)
    {
        return true;
    }
    if (doc == nullptr || doc->text == nullptr)
    {
        return false;
    }
    usize off = doc_pos_to_offset(doc, e->end_line, e->end_col);
    while (off < doc->text_len &&
           (doc->text[off] == ' ' || doc->text[off] == '\t'))
    {
        off++;
    }
    if (off >= doc->text_len)
    {
        return false;
    }
    char c = doc->text[off];
    if (c == '=' && (off + 1 >= doc->text_len || doc->text[off + 1] != '='))
    {
        return true;
    }
    if ((c == '.' || c == '+' || c == '-' || c == '*' || c == '/' || c == '%' ||
         c == '&' || c == '|' || c == '^') &&
        off + 1 < doc->text_len && doc->text[off + 1] == '=')
    {
        return true;
    }
    return false;
}

static void lsp_handle_document_highlight(
    Arena  *req_arena,
    LspDoc *doc,
    u32     line,
    u32     col,
    Str     id_raw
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
        Str doc_path           = { .ptr = doc->path, .len = strlen(doc->path) };
        const LspFileIndex *fi = lsp_index_find_file(&doc->index, doc_path);
        if (fi != nullptr)
        {
            Arena  scratch = arena_create(kb(32));
            StrMap seen    = strmap_init(&scratch);
            bool   first   = true;
            for (usize idx = 0; idx < fi->count; idx++)
            {
                const LspEntry *e = fi->entries[idx];
                if (e->sym_id != target->sym_id)
                {
                    continue;
                }
                if (e->def_line != target->def_line ||
                    e->def_col != target->def_col ||
                    !str_eq(e->def_path, target->def_path))
                {
                    continue;
                }
                Str key = lsp_loc_key(&scratch, e->path, e->line, e->col);
                if (strmap_get_ptr(&seen, key) != nullptr)
                {
                    continue;
                }
                strmap_put_ptr(&seen, key, (void *)1);
                if (!first)
                {
                    sb_append_char(&sb, ',');
                }
                first    = false;
                u32 kind = lsp_entry_is_write(doc, e) ? 3U : 2U;
                sb_append_fmt(
                    &sb,
                    "{\"range\":{\"start\":{\"line\":%u,\"character\":%u},"
                    "\"end\":{\"line\":%u,\"character\":%u}},\"kind\":%u}",
                    e->line,
                    e->col,
                    e->end_line,
                    e->end_col,
                    kind
                );
            }
            arena_destroy(&scratch);
        }
    }

    sb_append_cstr(&sb, "]}");
    lsp_send(sb_as_str(&sb));
}

static void lsp_handle_prepare_rename(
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

    sb_append_fmt(
        &sb,
        ",\"result\":{\"range\":{\"start\":{\"line\":%u,\"character\":%u},"
        "\"end\":{\"line\":%u,\"character\":%u}},\"placeholder\":",
        e->line,
        e->col,
        e->end_line,
        e->end_col
    );
    sb_append_json_str(&sb, e->name);
    sb_append_cstr(&sb, "}}");
    lsp_send(sb_as_str(&sb));
}

typedef struct RenameLoc RenameLoc;

struct RenameLoc
{
    RenameLoc *next;
    Str        path;
    u32        line;
    u32        col;
    u32        end_line;
    u32        end_col;
};

static void lsp_handle_rename(
    Arena        *req_arena,
    LspState     *st,
    const LspDoc *doc,
    u32           line,
    u32           col,
    Str           new_name,
    Str           id_raw
)
{
    StrBuilder sb = sb_init(req_arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);

    if (!lsp_is_valid_ident(new_name))
    {
        sb_append_cstr(
            &sb,
            ",\"error\":{\"code\":-32602,\"message\":\"Invalid Tinoc "
            "identifier for rename\"}}"
        );
        lsp_send(sb_as_str(&sb));
        return;
    }

    const LspEntry *target = lsp_find_entry(doc, line, col);
    if (target == nullptr || target->def_path.len == 0)
    {
        sb_append_cstr(&sb, ",\"result\":null}");
        lsp_send(sb_as_str(&sb));
        return;
    }

    Arena      scratch   = arena_create(kb(64));
    StrMap     seen_locs = strmap_init(&scratch);
    RenameLoc *locs      = nullptr;
    for (usize di = 0; di < st->count; di++)
    {
        lsp_worker_peek_cancel(st);
        if (st->cancel_flag != 0)
        {
            arena_destroy(&scratch);
            lsp_send_error_code(req_arena, id_raw, -32800, "Request cancelled");
            return;
        }
        const LspDoc *d = &st->docs[di];
        if (!d->has_index)
        {
            continue;
        }
        usize                  scount = 0;
        const LspEntry *const *bucket =
            lsp_index_find_by_sym_id(&d->index, target->sym_id, &scount);
        for (usize bi = 0; bi < scount; bi++)
        {
            const LspEntry *e = bucket[bi];
            if (e->def_line != target->def_line ||
                e->def_col != target->def_col ||
                !str_eq(e->def_path, target->def_path))
            {
                continue;
            }
            Str key = lsp_loc_key(&scratch, e->path, e->line, e->col);
            if (strmap_get_ptr(&seen_locs, key) != nullptr)
            {
                continue;
            }
            strmap_put_ptr(&seen_locs, key, (void *)1);
            RenameLoc *rl = arena_push(&scratch, RenameLoc);
            *rl           = (RenameLoc){
                          .next     = locs,
                          .path     = e->path,
                          .line     = e->line,
                          .col      = e->col,
                          .end_line = e->end_line,
                          .end_col  = e->end_col,
            };
            locs = rl;
        }
    }

    sb_append_cstr(&sb, ",\"result\":{\"changes\":{");
    StrMap emitted_paths = strmap_init(&scratch);
    bool   first_file    = true;
    for (const RenameLoc *f = locs; f != nullptr; f = f->next)
    {
        if (strmap_get_ptr(&emitted_paths, f->path) != nullptr)
        {
            continue;
        }
        strmap_put_ptr(&emitted_paths, f->path, (void *)1);

        if (!first_file)
        {
            sb_append_char(&sb, ',');
        }
        first_file = false;

        ArenaTemp tmp = arena_temp_begin(&scratch);
        Str       uri = lsp_cached_path_to_uri(st, &scratch, f->path);
        sb_append_json_str(&sb, uri);
        arena_temp_end(tmp);
        sb_append_cstr(&sb, ":[");

        bool first_edit = true;
        for (const RenameLoc *rl = locs; rl != nullptr; rl = rl->next)
        {
            if (!str_eq(rl->path, f->path))
            {
                continue;
            }
            if (!first_edit)
            {
                sb_append_char(&sb, ',');
            }
            first_edit = false;
            sb_append_fmt(
                &sb,
                "{\"range\":{\"start\":{\"line\":%u,\"character\":%u},"
                "\"end\":{\"line\":%u,\"character\":%u}},\"newText\":",
                rl->line,
                rl->col,
                rl->end_line,
                rl->end_col
            );
            sb_append_json_str(&sb, new_name);
            sb_append_char(&sb, '}');
        }
        sb_append_char(&sb, ']');
    }
    arena_destroy(&scratch);
    sb_append_cstr(&sb, "}}}");
    lsp_send(sb_as_str(&sb));
}

// === Lazy workspace declaration scanner (unopened .tnc files) ===

constexpr usize WS_MAX_FILES = 4096;

static void ws_push_sym(LspState *st, WsSymbol sym)
{
    if (st->ws_sym_count >= st->ws_sym_cap)
    {
        usize     ncap = st->ws_sym_cap == 0 ? 256 : st->ws_sym_cap * 2;
        WsSymbol *g = (WsSymbol *)realloc(st->ws_syms, ncap * sizeof(WsSymbol));
        if (g == nullptr)
        {
            return;
        }
        st->ws_syms    = g;
        st->ws_sym_cap = ncap;
    }
    st->ws_syms[st->ws_sym_count++] = sym;
}

static void ws_scan_file(LspState *st, const char *filepath)
{
    FILE *fp = fopen(filepath, "rb");
    if (fp == nullptr)
    {
        return;
    }
    if (fseek(fp, 0, SEEK_END) != 0)
    {
        (void)fclose(fp);
        return;
    }
    long fsz = ftell(fp);
    if (fsz <= 0 || fsz > 16L * 1024L * 1024L)
    {
        (void)fclose(fp);
        return;
    }
    rewind(fp);
    char *buf = (char *)malloc((usize)fsz + 1);
    if (buf == nullptr)
    {
        (void)fclose(fp);
        return;
    }
    usize nread = fread(buf, 1, (usize)fsz, fp);
    (void)fclose(fp);
    buf[nread] = '\0';

    Str interned_path = arena_push_str(&st->ws_arena, str_from_cstr(filepath));

    u32        line         = 0;
    usize      line_start   = 0;
    int        brace_depth  = 0;
    bool       in_str       = false;
    bool       in_chr       = false;
    bool       in_lcom      = false;
    bool       in_bcom      = false;
    bool       want_ident   = false;
    LspSymKind pending_kind = LSP_SYM_PROC;

    for (usize i = 0; i < nread; i++)
    {
        char ch   = buf[i];
        char next = (i + 1 < nread) ? buf[i + 1] : '\0';

        if (ch == '\n')
        {
            line++;
            line_start = i + 1;
            in_lcom    = false;
            continue;
        }
        if (in_lcom)
        {
            continue;
        }
        if (in_bcom)
        {
            if (ch == '*' && next == '/')
            {
                in_bcom = false;
                i++;
            }
            continue;
        }
        if (in_str)
        {
            if (ch == '\\' && i + 1 < nread)
            {
                i++;
            }
            else if (ch == '"')
            {
                in_str = false;
            }
            continue;
        }
        if (in_chr)
        {
            if (ch == '\\' && i + 1 < nread)
            {
                i++;
            }
            else if (ch == '\'')
            {
                in_chr = false;
            }
            continue;
        }

        if (ch == '/' && next == '/')
        {
            in_lcom = true;
            i++;
            continue;
        }
        if (ch == '/' && next == '*')
        {
            in_bcom = true;
            i++;
            continue;
        }
        if (ch == '"')
        {
            in_str = true;
            continue;
        }
        if (ch == '\'')
        {
            in_chr = true;
            continue;
        }

        if (ch == '{')
        {
            brace_depth++;
            want_ident = false;
            continue;
        }
        if (ch == '}')
        {
            if (brace_depth > 0)
            {
                brace_depth--;
            }
            want_ident = false;
            continue;
        }

        if (brace_depth != 0)
        {
            continue;
        }

        if (isalpha((unsigned char)ch) || ch == '_')
        {
            usize s = i;
            while (i + 1 < nread && is_ident_char(buf[i + 1]))
            {
                i++;
            }
            Str tok = str_from_parts(buf + s, i - s + 1);
            if (want_ident)
            {
                want_ident = false;
                if (!lsp_is_keyword(tok))
                {
                    u32 col = lsp_utf8_to_utf16_cols(
                        buf + line_start,
                        s - line_start
                    );
                    u32 tok_u16 = lsp_utf8_to_utf16_cols(tok.ptr, tok.len);
                    ws_push_sym(
                        st,
                        (WsSymbol){
                            .name    = arena_push_str(&st->ws_arena, tok),
                            .path    = interned_path,
                            .kind    = pending_kind,
                            .line    = line,
                            .col     = col,
                            .end_col = col + tok_u16,
                        }
                    );
                }
            }
            else if (str_eq_cstr(tok, "proc"))
            {
                want_ident   = true;
                pending_kind = LSP_SYM_PROC;
            }
            else if (str_eq_cstr(tok, "struct"))
            {
                want_ident   = true;
                pending_kind = LSP_SYM_STRUCT;
            }
            else if (str_eq_cstr(tok, "union"))
            {
                want_ident   = true;
                pending_kind = LSP_SYM_UNION;
            }
            else if (str_eq_cstr(tok, "enum"))
            {
                want_ident   = true;
                pending_kind = LSP_SYM_ENUM;
            }
            else if (str_eq_cstr(tok, "type"))
            {
                want_ident   = true;
                pending_kind = LSP_SYM_ALIAS;
            }
            else if (str_eq_cstr(tok, "const") || str_eq_cstr(tok, "mut"))
            {
                want_ident   = true;
                pending_kind = LSP_SYM_GLOBAL;
            }
        }
        else if (ch == ';')
        {
            want_ident = false;
        }
    }

    free(buf);
}

static void
ws_scan_dir(LspState *st, const char *dir_path, usize *file_budget, u32 depth)
{
    if (depth >= 64 || *file_budget >= WS_MAX_FILES)
    {
        return;
    }
    DIR *dir = opendir(dir_path);
    if (dir == nullptr)
    {
        return;
    }

    struct dirent *ent = nullptr;
    while ((ent = readdir(dir)) != nullptr && *file_budget < WS_MAX_FILES)
    {
        const char *name = ent->d_name;
        if (name[0] == '.')
        {
            continue;
        }
        if (strcmp(name, "out") == 0 || strcmp(name, "build") == 0 ||
            strcmp(name, "target") == 0 || strcmp(name, "node_modules") == 0)
        {
            continue;
        }

        char child[PATH_MAX] = {};
        int  n = snprintf(child, sizeof(child), "%s/%s", dir_path, name);
        if (n <= 0 || (usize)n >= sizeof(child))
        {
            continue;
        }

        struct stat stbuf = {};
        if (lstat(child, &stbuf) != 0)
        {
            continue;
        }
        if (S_ISDIR(stbuf.st_mode))
        {
            ws_scan_dir(st, child, file_budget, depth + 1);
        }
        else if (S_ISREG(stbuf.st_mode))
        {
            usize len = strlen(name);
            if (len > 4 && strcmp(name + len - 4, ".tnc") == 0)
            {
                (*file_budget)++;
                ws_scan_file(st, child);
            }
        }
    }
    (void)closedir(dir);
}

static void ws_ensure_indexed(LspState *st)
{
    if (st->ws_indexed || st->workspace_root == nullptr ||
        st->workspace_root[0] == '\0')
    {
        return;
    }
    st->ws_indexed = true;
    st->ws_arena   = arena_create(kb(256));
    usize budget   = 0;
    ws_scan_dir(st, st->workspace_root, &budget, 0);
}

static void lsp_handle_workspace_symbol(
    Arena    *req_arena,
    LspState *st,
    Str       query,
    Str       id_raw
)
{
    StrBuilder sb = sb_init(req_arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);
    sb_append_cstr(&sb, ",\"result\":[");

    ws_ensure_indexed(st);

    Arena  scratch    = arena_create(kb(64));
    StrMap seen       = strmap_init(&scratch);
    StrMap open_paths = strmap_init(&scratch);
    bool   first      = true;
    usize  emitted    = 0;

    for (usize di = 0; di < st->count; di++)
    {
        if (st->docs[di].path != nullptr)
        {
            Str dp = { .ptr = st->docs[di].path,
                       .len = strlen(st->docs[di].path) };
            strmap_put_ptr(&open_paths, dp, (void *)1);
        }
    }

    for (usize di = 0; di < st->count && emitted < 256; di++)
    {
        lsp_worker_peek_cancel(st);
        if (st->cancel_flag != 0)
        {
            arena_destroy(&scratch);
            lsp_send_error_code(req_arena, id_raw, -32800, "Request cancelled");
            return;
        }
        const LspDoc *d = &st->docs[di];
        if (!d->has_index || d->path == nullptr)
        {
            continue;
        }
        const LspFileIndex *fi =
            lsp_index_find_file(&d->index, str_from_cstr(d->path));
        if (fi == nullptr)
        {
            continue;
        }
        for (usize ei = 0; ei < fi->count && emitted < 256; ei++)
        {
            const LspEntry *e = fi->entries[ei];
            if (!e->is_def || e->kind == LSP_SYM_VAR ||
                e->kind == LSP_SYM_PARAM || e->kind == LSP_SYM_TYPE_PARAM)
            {
                continue;
            }

            if (!str_contains_ci(e->name, query))
            {
                continue;
            }
            Str key = lsp_loc_key(&scratch, e->path, e->line, e->col);
            if (strmap_get_ptr(&seen, key) != nullptr)
            {
                continue;
            }
            strmap_put_ptr(&seen, key, (void *)1);

            if (!first)
            {
                sb_append_char(&sb, ',');
            }
            first = false;
            emitted++;

            ArenaTemp tmp = arena_temp_begin(&scratch);
            Str       uri = lsp_cached_path_to_uri(st, &scratch, e->path);
            sb_append_cstr(&sb, "{\"name\":");
            sb_append_json_str(&sb, e->name);
            sb_append_fmt(
                &sb,
                ",\"kind\":%u,\"location\":{\"uri\":",
                lsp_symbol_kind(e->kind)
            );
            sb_append_json_str(&sb, uri);
            arena_temp_end(tmp);
            sb_append_fmt(
                &sb,
                ",\"range\":{\"start\":{\"line\":%u,\"character\":%u},"
                "\"end\":{\"line\":%u,\"character\":%u}}}}",
                e->line,
                e->col,
                e->end_line,
                e->end_col
            );
        }
    }

    for (usize wi = 0; wi < st->ws_sym_count && emitted < 256; wi++)
    {
        const WsSymbol *ws = &st->ws_syms[wi];
        if (strmap_get_ptr(&open_paths, ws->path) != nullptr)
        {
            continue;
        }
        if (!str_contains_ci(ws->name, query))
        {
            continue;
        }
        Str key = lsp_loc_key(&scratch, ws->path, ws->line, ws->col);
        if (strmap_get_ptr(&seen, key) != nullptr)
        {
            continue;
        }
        strmap_put_ptr(&seen, key, (void *)1);

        if (!first)
        {
            sb_append_char(&sb, ',');
        }
        first = false;
        emitted++;

        ArenaTemp tmp = arena_temp_begin(&scratch);
        Str       uri = lsp_cached_path_to_uri(st, &scratch, ws->path);
        sb_append_cstr(&sb, "{\"name\":");
        sb_append_json_str(&sb, ws->name);
        sb_append_fmt(
            &sb,
            ",\"kind\":%u,\"location\":{\"uri\":",
            lsp_symbol_kind(ws->kind)
        );
        sb_append_json_str(&sb, uri);
        arena_temp_end(tmp);
        sb_append_fmt(
            &sb,
            ",\"range\":{\"start\":{\"line\":%u,\"character\":%u},"
            "\"end\":{\"line\":%u,\"character\":%u}}}}",
            ws->line,
            ws->col,
            ws->line,
            ws->end_col
        );
    }

    arena_destroy(&scratch);

    sb_append_cstr(&sb, "]}");
    lsp_send(sb_as_str(&sb));
}

static void lsp_handle_signature_help(
    Arena          *req_arena,
    const LspState *st,
    LspDoc         *doc,
    u32             line,
    u32             col,
    Str             id_raw
)
{
    StrBuilder sb = sb_init(req_arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);

    if (doc == nullptr || doc->text == nullptr)
    {
        sb_append_cstr(&sb, ",\"result\":null}");
        lsp_send(sb_as_str(&sb));
        return;
    }

    usize off          = doc_pos_to_offset(doc, line, col);
    u32   active_param = 0;
    bool  found_lparen = false;
    usize lparen_off   = 0;

    // Forward lexical scan from start of file (or bounded window) to ignore
    // strings, char literals, and comments accurately.
    usize open_stack[64]  = {};
    u32   comma_stack[64] = {};
    char  kind_stack[64]  = {};
    usize sp              = 0;

    bool in_str  = false;
    bool in_chr  = false;
    bool in_lcom = false;
    bool in_bcom = false;

    for (usize i = 0; i < off; i++)
    {
        char ch   = doc->text[i];
        char next = (i + 1 < off) ? doc->text[i + 1] : '\0';

        if (in_lcom)
        {
            if (ch == '\n')
            {
                in_lcom = false;
            }
            continue;
        }
        if (in_bcom)
        {
            if (ch == '*' && next == '/')
            {
                in_bcom = false;
                i++;
            }
            continue;
        }
        if (in_str)
        {
            if (ch == '\\' && i + 1 < off)
            {
                i++;
            }
            else if (ch == '"')
            {
                in_str = false;
            }
            continue;
        }
        if (in_chr)
        {
            if (ch == '\\' && i + 1 < off)
            {
                i++;
            }
            else if (ch == '\'')
            {
                in_chr = false;
            }
            continue;
        }

        if (ch == '/' && next == '/')
        {
            in_lcom = true;
            i++;
            continue;
        }
        if (ch == '/' && next == '*')
        {
            in_bcom = true;
            i++;
            continue;
        }
        if (ch == '"')
        {
            in_str = true;
            continue;
        }
        if (ch == '\'')
        {
            in_chr = true;
            continue;
        }

        if (ch == '(' || ch == '[' || ch == '{')
        {
            if (sp < 64)
            {
                open_stack[sp]  = i;
                comma_stack[sp] = 0;
                kind_stack[sp]  = ch;
                sp++;
            }
        }
        else if (ch == ')' || ch == ']' || ch == '}')
        {
            if (sp > 0)
            {
                sp--;
            }
        }
        else if (ch == ',' && sp > 0 && kind_stack[sp - 1] == '(')
        {
            comma_stack[sp - 1]++;
        }
        else if (ch == ';')
        {
            sp = 0;
        }
    }

    if (sp > 0 && kind_stack[sp - 1] == '(')
    {
        found_lparen = true;
        lparen_off   = open_stack[sp - 1];
        active_param = comma_stack[sp - 1];
    }

    if (!found_lparen)
    {
        sb_append_cstr(&sb, ",\"result\":null}");
        lsp_send(sb_as_str(&sb));
        return;
    }

    usize name_end = lparen_off;
    while (name_end > 0 &&
           (doc->text[name_end - 1] == ' ' || doc->text[name_end - 1] == '\t'))
    {
        name_end--;
    }
    usize name_start = name_end;
    while (name_start > 0 && is_ident_char(doc->text[name_start - 1]))
    {
        name_start--;
    }
    Str  callee = str_from_parts(doc->text + name_start, name_end - name_start);
    bool is_builtin = name_start > 0 && doc->text[name_start - 1] == '@';

    Str sig_label = STR_EMPTY;
    if (is_builtin)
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
            { "assert_eq", "@assert_eq(a, b): void" },
            { "error_name", "@error_name(err): str" },
            { "va_start", "@va_start(&mut ap): void" },
            { "va_arg", "@va_arg(T, &mut ap): T" },
            { "va_end", "@va_end(&mut ap): void" },
            { "va_copy", "@va_copy(&mut dst, &mut src): void" },
            { "compile_error", "@compile_error(msg): void" },
            { "is_int", "@is_int(T): bool" },
            { "is_float", "@is_float(T): bool" },
            { "is_signed", "@is_signed(T): bool" },
            { "is_unsigned", "@is_unsigned(T): bool" },
            { "is_bool", "@is_bool(T): bool" },
            { "is_pointer", "@is_pointer(T): bool" },
            { "is_ref", "@is_ref(T): bool" },
            { "is_slice", "@is_slice(T): bool" },
            { "is_array", "@is_array(T): bool" },
            { "is_struct", "@is_struct(T): bool" },
            { "is_union", "@is_union(T): bool" },
            { "is_enum", "@is_enum(T): bool" },
            { "has_field", "@has_field(T, field_name): bool" },
            { "type_name", "@type_name(T): str" },
        };

        for (usize i = 0; i < sizeof(BUILTINS) / sizeof(BUILTINS[0]); i++)
        {
            if (str_eq_cstr(callee, BUILTINS[i].name))
            {
                sig_label = (Str){ .ptr = BUILTINS[i].sig,
                                   .len = strlen(BUILTINS[i].sig) };
                break;
            }
        }
    }
    else if (callee.len > 0)
    {
        Str doc_path = { .ptr = doc->path, .len = strlen(doc->path) };

        // 1. Module-qualified call (`vec.add_vec(`, `std.io.println(`)
        if (doc->has_index && name_start > 0 &&
            doc->text[name_start - 1] == '.')
        {
            usize ns_end   = name_start - 1;
            usize ns_start = ns_end;
            while (ns_start > 0 && (is_ident_char(doc->text[ns_start - 1]) ||
                                    doc->text[ns_start - 1] == '.'))
            {
                ns_start--;
            }
            Str ns_chain =
                str_from_parts(doc->text + ns_start, ns_end - ns_start);
            Str mod_path = lsp_resolve_ns_chain(doc, doc_path, ns_chain);
            if (mod_path.len > 0)
            {
                const LspFileIndex *mfi =
                    lsp_index_find_file(&doc->index, mod_path);
                if (mfi != nullptr)
                {
                    for (usize i = 0; i < mfi->count; i++)
                    {
                        const LspEntry *e = mfi->entries[i];
                        if (e->is_def && e->kind == LSP_SYM_PROC &&
                            str_eq(e->name, callee))
                        {
                            sig_label = e->hover;
                            break;
                        }
                    }
                }
            }
        }

        // 2. Local file proc, generic type/concept, or function-pointer var
        if (sig_label.len == 0 && doc->has_index)
        {
            const LspFileIndex *dfi =
                lsp_index_find_file(&doc->index, doc_path);
            if (dfi != nullptr)
            {
                for (usize i = 0; i < dfi->count; i++)
                {
                    const LspEntry *e = dfi->entries[i];
                    if (!e->is_def || !str_eq(e->name, callee))
                    {
                        continue;
                    }
                    bool is_callable_decl =
                        e->kind == LSP_SYM_PROC ||
                        ((e->kind == LSP_SYM_STRUCT ||
                          e->kind == LSP_SYM_UNION || e->kind == LSP_SYM_ENUM ||
                          e->kind == LSP_SYM_ALIAS ||
                          e->kind == LSP_SYM_GLOBAL) &&
                         memchr(e->hover.ptr, '(', e->hover.len) != nullptr);
                    if (is_callable_decl)
                    {
                        sig_label = e->hover;
                        break;
                    }
                }
            }

            if (sig_label.len == 0)
            {
                Str vty = lsp_find_var_type(doc, doc_path, callee, line);
                if (str_starts_with(vty, STR_LIT("proc(")))
                {
                    sig_label = vty;
                }
            }
        }

        // 3. Imported or workspace open-doc proc fallback
        if (sig_label.len == 0 && doc->has_index)
        {
            for (const LspEntry *e = doc->index.head; e != nullptr; e = e->next)
            {
                if (e->is_def && e->kind == LSP_SYM_PROC &&
                    str_eq(e->name, callee))
                {
                    sig_label = e->hover;
                    break;
                }
            }
        }
        if (sig_label.len == 0)
        {
            for (usize di = 0; di < st->count && sig_label.len == 0; di++)
            {
                const LspDoc *d = &st->docs[di];
                if (!d->has_index)
                {
                    continue;
                }
                for (const LspEntry *e = d->index.head; e != nullptr;
                     e                 = e->next)
                {
                    if (e->is_def && e->kind == LSP_SYM_PROC &&
                        str_eq(e->name, callee))
                    {
                        sig_label = e->hover;
                        break;
                    }
                }
            }
        }
    }

    if (sig_label.len == 0)
    {
        sb_append_cstr(&sb, ",\"result\":null}");
        lsp_send(sb_as_str(&sb));
        return;
    }

    sb_append_cstr(&sb, ",\"result\":{\"signatures\":[{\"label\":");
    sb_append_json_str(&sb, sig_label);
    sb_append_cstr(&sb, ",\"parameters\":[");

    const char *lp = nullptr;
    const char *rp = nullptr;
    int         pd = 0;
    for (usize i = 0; i < sig_label.len; i++)
    {
        if (sig_label.ptr[i] == '(')
        {
            if (pd == 0 && lp == nullptr)
            {
                lp = sig_label.ptr + i;
            }
            pd++;
        }
        else if (sig_label.ptr[i] == ')')
        {
            pd--;
            if (pd == 0 && lp != nullptr)
            {
                rp = sig_label.ptr + i;
                break;
            }
        }
    }

    u32 param_count = 0;
    if (lp != nullptr && rp != nullptr && rp > lp + 1)
    {
        const char *p     = lp + 1;
        bool        first = true;
        while (p < rp)
        {
            while (p < rp && (*p == ' ' || *p == '\t'))
            {
                p++;
            }
            const char *ps = p;
            int         nd = 0;
            while (p < rp)
            {
                if (*p == '(' || *p == '[' || *p == '{')
                {
                    nd++;
                }
                else if (*p == ')' || *p == ']' || *p == '}')
                {
                    nd--;
                }
                else if (*p == ',' && nd == 0)
                {
                    break;
                }
                p++;
            }
            const char *pe = p;
            while (pe > ps && (pe[-1] == ' ' || pe[-1] == '\t'))
            {
                pe--;
            }
            if (pe > ps)
            {
                if (!first)
                {
                    sb_append_char(&sb, ',');
                }
                first = false;
                sb_append_cstr(&sb, "{\"label\":");
                sb_append_json_str(&sb, str_from_parts(ps, (usize)(pe - ps)));
                sb_append_char(&sb, '}');
                param_count++;
            }
            if (p < rp && *p == ',')
            {
                p++;
            }
        }
    }

    if (param_count > 0 && active_param >= param_count)
    {
        active_param = param_count - 1;
    }
    sb_append_fmt(
        &sb,
        "]}],\"activeSignature\":0,\"activeParameter\":%u}}",
        active_param
    );
    lsp_send(sb_as_str(&sb));
}

static usize lsp_parse_proc_param_names(Str hover, Str out_names[32])
{
    const char *lp = nullptr;
    const char *rp = nullptr;
    int         pd = 0;
    for (usize i = 0; i < hover.len; i++)
    {
        if (hover.ptr[i] == '(')
        {
            if (pd == 0 && lp == nullptr)
            {
                lp = hover.ptr + i;
            }
            pd++;
        }
        else if (hover.ptr[i] == ')')
        {
            pd--;
            if (pd == 0 && lp != nullptr)
            {
                rp = hover.ptr + i;
                break;
            }
        }
    }
    if (lp == nullptr || rp == nullptr || rp <= lp + 1)
    {
        return 0;
    }

    usize       count = 0;
    const char *p     = lp + 1;
    while (p < rp && count < 32)
    {
        while (p < rp && (*p == ' ' || *p == '\t'))
        {
            p++;
        }
        if (p < rp && *p == '$')
        {
            const char *ns = p++;
            while (p < rp && is_ident_char(*p))
            {
                p++;
            }
            out_names[count++] = str_from_parts(ns, (usize)(p - ns));
        }
        else
        {
            const char *ns = p;
            while (p < rp && is_ident_char(*p))
            {
                p++;
            }
            if (p > ns && p < rp && *p == ':')
            {
                out_names[count++] = str_from_parts(ns, (usize)(p - ns));
            }
        }

        int nd = 0;
        while (p < rp)
        {
            if (*p == '(' || *p == '[' || *p == '{')
            {
                nd++;
            }
            else if (*p == ')' || *p == ']' || *p == '}')
            {
                nd--;
            }
            else if (*p == ',' && nd == 0)
            {
                p++;
                break;
            }
            p++;
        }
    }
    return count;
}

static void lsp_emit_inlay_hint(
    StrBuilder *sb,
    bool       *first,
    u32         line,
    u32         col,
    Str         label,
    u32         kind,
    bool        padding_right
)
{
    if (!*first)
    {
        sb_append_char(sb, ',');
    }
    *first = false;
    sb_append_fmt(
        sb,
        "{\"position\":{\"line\":%u,\"character\":%u},\"label\":",
        line,
        col
    );
    sb_append_json_str(sb, label);
    if (padding_right)
    {
        sb_append_fmt(sb, ",\"kind\":%u,\"paddingRight\":true}", kind);
    }
    else
    {
        sb_append_fmt(sb, ",\"kind\":%u}", kind);
    }
}

static bool lsp_arg_matches_param(Str arg, Str pname)
{
    if (arg.len == 0 || pname.len == 0)
    {
        return false;
    }

    const char *p   = arg.ptr;
    const char *end = arg.ptr + arg.len;

    for (;;)
    {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '&'))
        {
            p++;
        }
        if (end - p >= 4 && memcmp(p, "raw", 3) == 0 &&
            (p[3] == ' ' || p[3] == '\t'))
        {
            p += 3;
            continue;
        }
        if (end - p >= 4 && memcmp(p, "mut", 3) == 0 &&
            (p[3] == ' ' || p[3] == '\t'))
        {
            p += 3;
            continue;
        }
        break;
    }

    for (;;)
    {
        while (end > p && (end[-1] == ' ' || end[-1] == '\t'))
        {
            end--;
        }
        if (end - p >= 2 && end[-2] == '.' &&
            (end[-1] == '*' || end[-1] == '&'))
        {
            end -= 2;
            continue;
        }
        break;
    }

    Str stripped = str_from_parts(p, (usize)(end - p));
    if (str_eq(stripped, pname))
    {
        return true;
    }
    if (stripped.len > pname.len &&
        stripped.ptr[stripped.len - pname.len - 1] == '.' &&
        memcmp(stripped.ptr + stripped.len - pname.len, pname.ptr, pname.len) ==
            0)
    {
        return true;
    }
    return false;
}

static void lsp_handle_inlay_hint(
    Arena  *req_arena,
    LspDoc *doc,
    u32     start_line,
    u32     end_line,
    Str     id_raw
)
{
    StrBuilder sb = sb_init(req_arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);
    sb_append_cstr(&sb, ",\"result\":[");

    if (doc != nullptr && doc->text != nullptr && doc->has_index)
    {
        Str doc_path           = { .ptr = doc->path, .len = strlen(doc->path) };
        const LspFileIndex *fi = lsp_index_find_file(&doc->index, doc_path);
        Arena               scratch = arena_create(kb(32));
        bool                first   = true;

        if (fi != nullptr)
        {
            for (usize fidx = 0; fidx < fi->count; fidx++)
            {
                const LspEntry *e = fi->entries[fidx];
                if (e->line < start_line)
                {
                    continue;
                }
                if (e->line > end_line)
                {
                    break;
                }

                // 1. Inferred type hint on `let`/`mut`/`const` and `-> c`
                // captures
                if (e->is_def &&
                    (e->kind == LSP_SYM_VAR || e->kind == LSP_SYM_GLOBAL))
                {
                    bool show_type = e->is_capture;
                    if (!show_type)
                    {
                        usize off =
                            doc_pos_to_offset(doc, e->end_line, e->end_col);
                        while (off < doc->text_len && (doc->text[off] == ' ' ||
                                                       doc->text[off] == '\t'))
                        {
                            off++;
                        }
                        show_type =
                            (off < doc->text_len && doc->text[off] == '=');
                    }
                    if (show_type)
                    {
                        Str ty = e->type_name.len > 0
                                     ? e->type_name
                                     : lsp_extract_type_from_hover(e);
                        if (ty.len > 0)
                        {
                            arena_reset(&scratch);
                            StrBuilder lbl = sb_init(&scratch);
                            sb_append_cstr(&lbl, ": ");
                            sb_append_str(&lbl, ty);
                            lsp_emit_inlay_hint(
                                &sb,
                                &first,
                                e->end_line,
                                e->end_col,
                                sb_as_str(&lbl),
                                1,
                                false
                            );
                        }
                    }
                    continue;
                }

                // 2. Struct literal field type hint (`.x: i32 = 1`)
                if (e->is_field_init && e->kind == LSP_SYM_FIELD)
                {
                    Str ty = e->type_name.len > 0
                                 ? e->type_name
                                 : lsp_extract_type_from_hover(e);
                    if (ty.len > 0)
                    {
                        arena_reset(&scratch);
                        StrBuilder lbl = sb_init(&scratch);
                        sb_append_cstr(&lbl, ": ");
                        sb_append_str(&lbl, ty);
                        lsp_emit_inlay_hint(
                            &sb,
                            &first,
                            e->end_line,
                            e->end_col,
                            sb_as_str(&lbl),
                            1,
                            false
                        );
                    }
                    continue;
                }

                // 3. Call-site parameter name hints (procs + function pointers)
                Str sig = STR_EMPTY;
                if (!e->is_def && e->kind == LSP_SYM_PROC)
                {
                    sig = e->hover;
                }
                else if (!e->is_def &&
                         (e->kind == LSP_SYM_VAR || e->kind == LSP_SYM_PARAM ||
                          e->kind == LSP_SYM_GLOBAL ||
                          e->kind == LSP_SYM_FIELD) &&
                         str_starts_with(e->type_name, STR_LIT("proc(")))
                {
                    sig = e->type_name;
                }

                if (sig.len > 0)
                {
                    Str   pnames[32] = {};
                    usize pcount     = lsp_parse_proc_param_names(sig, pnames);
                    if (pcount == 0)
                    {
                        continue;
                    }
                    usize off = doc_pos_to_offset(doc, e->end_line, e->end_col);
                    while (off < doc->text_len &&
                           (doc->text[off] == ' ' || doc->text[off] == '\t'))
                    {
                        off++;
                    }
                    if (off >= doc->text_len || doc->text[off] != '(')
                    {
                        continue;
                    }
                    off++;
                    usize arg_idx = 0;
                    while (off < doc->text_len && arg_idx < pcount)
                    {
                        while (off < doc->text_len && (doc->text[off] == ' ' ||
                                                       doc->text[off] == '\t' ||
                                                       doc->text[off] == '\n' ||
                                                       doc->text[off] == '\r'))
                        {
                            off++;
                        }
                        if (off >= doc->text_len || doc->text[off] == ')')
                        {
                            break;
                        }
                        usize arg_start = off;
                        int   nd        = 0;
                        bool  in_str    = false;
                        bool  in_chr    = false;
                        bool  in_lcom   = false;
                        bool  in_bcom   = false;
                        while (off < doc->text_len)
                        {
                            char c   = doc->text[off];
                            char nxt = (off + 1 < doc->text_len)
                                           ? doc->text[off + 1]
                                           : 0;
                            if (in_lcom)
                            {
                                if (c == '\n')
                                {
                                    in_lcom = false;
                                }
                                off++;
                                continue;
                            }
                            if (in_bcom)
                            {
                                if (c == '*' && nxt == '/')
                                {
                                    in_bcom = false;
                                    off += 2;
                                    continue;
                                }
                                off++;
                                continue;
                            }
                            if (in_str)
                            {
                                if (c == '\\' && off + 1 < doc->text_len)
                                {
                                    off += 2;
                                    continue;
                                }
                                if (c == '"')
                                {
                                    in_str = false;
                                }
                                off++;
                                continue;
                            }
                            if (in_chr)
                            {
                                if (c == '\\' && off + 1 < doc->text_len)
                                {
                                    off += 2;
                                    continue;
                                }
                                if (c == '\'')
                                {
                                    in_chr = false;
                                }
                                off++;
                                continue;
                            }
                            if (c == '/' && nxt == '/')
                            {
                                in_lcom = true;
                                off += 2;
                                continue;
                            }
                            if (c == '/' && nxt == '*')
                            {
                                in_bcom = true;
                                off += 2;
                                continue;
                            }
                            if (c == '"')
                            {
                                in_str = true;
                            }
                            else if (c == '\'')
                            {
                                in_chr = true;
                            }
                            else if (c == '(' || c == '[' || c == '{')
                            {
                                nd++;
                            }
                            else if (c == ')' || c == ']' || c == '}')
                            {
                                if (nd == 0)
                                {
                                    break;
                                }
                                nd--;
                            }
                            else if (c == ',' && nd == 0)
                            {
                                break;
                            }
                            off++;
                        }
                        usize arg_end = off;
                        while (arg_end > arg_start &&
                               (doc->text[arg_end - 1] == ' ' ||
                                doc->text[arg_end - 1] == '\t'))
                        {
                            arg_end--;
                        }
                        Str arg_str = str_from_parts(
                            doc->text + arg_start,
                            arg_end - arg_start
                        );
                        if (!lsp_arg_matches_param(arg_str, pnames[arg_idx]))
                        {
                            u32 al = 0;
                            u32 ac = 0;
                            doc_offset_to_pos(doc, arg_start, &al, &ac);
                            arena_reset(&scratch);
                            StrBuilder lbl = sb_init(&scratch);
                            sb_append_str(&lbl, pnames[arg_idx]);
                            sb_append_char(&lbl, ':');
                            lsp_emit_inlay_hint(
                                &sb,
                                &first,
                                al,
                                ac,
                                sb_as_str(&lbl),
                                2,
                                true
                            );
                        }
                        arg_idx++;
                        if (off < doc->text_len && doc->text[off] == ',')
                        {
                            off++;
                        }
                        else
                        {
                            break;
                        }
                    }
                }
            }
        }

        // 4. Array literal element index hints (`[0]=`, `[1]=`, ...)
        for (const LspHint *h = doc->index.hints_head; h != nullptr;
             h                = h->next)
        {
            if (h->kind != LSP_HINT_ARRAY_IDX || !str_eq(h->path, doc_path))
            {
                continue;
            }
            if (h->line < start_line || h->line > end_line)
            {
                continue;
            }
            arena_reset(&scratch);
            StrBuilder lbl = sb_init(&scratch);
            sb_append_fmt(&lbl, "[%u]=", h->index);
            lsp_emit_inlay_hint(
                &sb,
                &first,
                h->line,
                h->col,
                sb_as_str(&lbl),
                2,
                true
            );
        }

        arena_destroy(&scratch);
    }

    sb_append_cstr(&sb, "]}");
    lsp_send(sb_as_str(&sb));
}

static u32 lsp_line_utf16_len(const char *text, usize len, u32 target_line)
{
    usize off = lsp_pos_to_offset(text, len, target_line, 0);
    u32   col = 0;
    while (off < len && text[off] != '\n')
    {
        if (text[off] == '\r' && off + 1 < len && text[off + 1] == '\n')
        {
            break;
        }
        u32   u16_units = 0;
        usize step      = lsp_utf8_step(text, len, off, &u16_units);
        col += u16_units;
        off += step;
    }
    return col;
}

static void lsp_handle_code_action(
    Arena        *req_arena,
    const LspDoc *doc,
    u32           range_start_line,
    u32           range_end_line,
    Str           id_raw
)
{
    StrBuilder sb = sb_init(req_arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);
    sb_append_cstr(&sb, ",\"result\":[");

    if (doc != nullptr && doc->text != nullptr && doc->last_diags.count > 0)
    {
        Str  uri   = { .ptr = doc->uri, .len = strlen(doc->uri) };
        bool first = true;

        for (usize di = 0; di < doc->last_diags.count; di++)
        {
            const DiagCapture *cap = &doc->last_diags.items[di];
            if (!cap->has_error)
            {
                continue;
            }
            if (cap->path[0] != '\0' && strcmp(cap->path, "<input>") != 0 &&
                strcmp(cap->path, doc->path) != 0)
            {
                continue;
            }

            // 1. Direct compiler `fix:` line patch
            if (cap->has_fix && cap->fix_text[0] != '\0' &&
                cap->fix_line >= range_start_line &&
                cap->fix_line <= range_end_line)
            {
                u32 line_len =
                    lsp_line_utf16_len(doc->text, doc->text_len, cap->fix_line);
                if (!first)
                {
                    sb_append_char(&sb, ',');
                }
                first = false;
                sb_append_cstr(
                    &sb,
                    "{\"title\":\"Apply suggested "
                    "fix\",\"kind\":\"quickfix\","
                    "\"isPreferred\":true,\"edit\":{\"changes\":{"
                );
                sb_append_json_str(&sb, uri);
                sb_append_fmt(
                    &sb,
                    ":[{\"range\":{\"start\":{\"line\":%u,\"character\":0},"
                    "\"end\":{\"line\":%u,\"character\":%u}},\"newText\":",
                    cap->fix_line,
                    cap->fix_line,
                    line_len
                );
                sb_append_json_str(
                    &sb,
                    (Str){ .ptr = cap->fix_text, .len = strlen(cap->fix_text) }
                );
                sb_append_cstr(&sb, "}]}}}");
            }

            // 2. "did you mean '<name>'?" typo replacement
            const char *dym = strstr(cap->message, "did you mean '");
            if (dym != nullptr && cap->line >= range_start_line &&
                cap->line <= range_end_line)
            {
                const char *s  = dym + 14;
                const char *eq = strchr(s, '\'');
                if (eq != nullptr && eq > s)
                {
                    usize sugg_len = (usize)(eq - s);
                    if (sugg_len > 2 && s[sugg_len - 2] == '(' &&
                        s[sugg_len - 1] == ')')
                    {
                        sugg_len -= 2;
                    }
                    Str        sugg    = str_from_parts(s, sugg_len);
                    Arena      scratch = arena_create(sugg_len + 64);
                    StrBuilder title   = sb_init(&scratch);

                    sb_append_cstr(&title, "Replace with '");
                    sb_append_str(&title, sugg);
                    sb_append_char(&title, '\'');

                    if (!first)
                    {
                        sb_append_char(&sb, ',');
                    }
                    first = false;
                    sb_append_cstr(&sb, "{\"title\":");
                    sb_append_json_str(&sb, sb_as_str(&title));
                    arena_destroy(&scratch);

                    sb_append_cstr(
                        &sb,
                        ",\"kind\":\"quickfix\",\"isPreferred\":true,"
                        "\"edit\":{\"changes\":{"
                    );
                    sb_append_json_str(&sb, uri);
                    sb_append_fmt(
                        &sb,
                        ":[{\"range\":{\"start\":{\"line\":%u,"
                        "\"character\":%u}"
                        ","
                        "\"end\":{\"line\":%u,\"character\":%u}},"
                        "\"newText\":",
                        cap->line,
                        cap->col,
                        cap->end_line,
                        cap->end_col
                    );
                    sb_append_json_str(&sb, sugg);
                    sb_append_cstr(&sb, "}]}}}");
                }
            }
        }
    }
    sb_append_cstr(&sb, "]}");
    lsp_send(sb_as_str(&sb));
}

static u32 lsp_semantic_token_type(LspSymKind k)
{
    switch (k)
    {
        case LSP_SYM_NAMESPACE:
            return 0; // namespace
        case LSP_SYM_ALIAS:
            return 1; // type
        case LSP_SYM_STRUCT:
        case LSP_SYM_UNION:
            return 2; // struct
        case LSP_SYM_ENUM:
            return 3; // enum
        case LSP_SYM_ENUM_VARIANT:
            return 4; // enumMember
        case LSP_SYM_PROC:
            return 5; // function
        case LSP_SYM_VAR:
        case LSP_SYM_GLOBAL:
            return 6; // variable
        case LSP_SYM_PARAM:
            return 7; // parameter
        case LSP_SYM_FIELD:
            return 8; // property
        case LSP_SYM_TYPE_PARAM:
            return 9; // typeParameter
    }
    return 6;
}

static u32 lsp_semantic_token_mods(const LspEntry *e)
{
    u32 mods = 0;
    if (e->is_def)
    {
        mods |= 1U << 0; // declaration
    }
    if (e->is_const || e->kind == LSP_SYM_PARAM ||
        ((e->kind == LSP_SYM_VAR || e->kind == LSP_SYM_GLOBAL) && !e->is_mut))
    {
        mods |= 1U << 1; // readonly
    }
    if (e->kind == LSP_SYM_GLOBAL)
    {
        mods |= 1U << 2; // static
    }
    return mods;
}

static void lsp_handle_semantic_tokens(
    Arena        *req_arena,
    const LspDoc *doc,
    u32           start_line,
    u32           end_line,
    Str           id_raw
)
{
    StrBuilder sb = sb_init(req_arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);
    sb_append_cstr(&sb, ",\"result\":{\"data\":[");

    if (doc != nullptr && doc->has_index)
    {
        Str doc_path           = { .ptr = doc->path, .len = strlen(doc->path) };
        const LspFileIndex *fi = lsp_index_find_file(&doc->index, doc_path);
        if (fi != nullptr)
        {
            bool first        = true;
            u32  prev_line    = 0;
            u32  prev_col     = 0;
            u32  prev_end_col = 0;
            bool has_prev     = false;

            for (usize i = 0; i < fi->count; i++)
            {
                const LspEntry *e = fi->entries[i];
                if (e->line < start_line)
                {
                    continue;
                }
                if (e->line > end_line)
                {
                    break;
                }
                if (e->end_line != e->line || e->end_col <= e->col)
                {
                    continue;
                }
                if (has_prev && e->line == prev_line && e->col < prev_end_col)
                {
                    continue;
                }

                u32 delta_line  = has_prev ? (e->line - prev_line) : e->line;
                u32 delta_start = (has_prev && delta_line == 0)
                                      ? (e->col - prev_col)
                                      : e->col;
                u32 tok_len     = e->end_col - e->col;
                u32 tok_type    = lsp_semantic_token_type(e->kind);
                u32 tok_mods    = lsp_semantic_token_mods(e);

                if (!first)
                {
                    sb_append_char(&sb, ',');
                }
                first = false;
                sb_append_fmt(
                    &sb,
                    "%u,%u,%u,%u,%u",
                    delta_line,
                    delta_start,
                    tok_len,
                    tok_type,
                    tok_mods
                );

                prev_line    = e->line;
                prev_col     = e->col;
                prev_end_col = e->end_col;
                has_prev     = true;
            }
        }
    }

    sb_append_cstr(&sb, "]}}");
    lsp_send(sb_as_str(&sb));
}

static void
lsp_send_error_code(Arena *arena, Str id_raw, int code, const char *msg)
{
    if (id_raw.len == 0)
    {
        return;
    }
    StrBuilder sb = sb_init(arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);
    sb_append_fmt(&sb, ",\"error\":{\"code\":%d,\"message\":", code);
    sb_append_json_str(&sb, (Str){ .ptr = msg, .len = strlen(msg) });
    sb_append_cstr(&sb, "}}");
    lsp_send(sb_as_str(&sb));
}

static void lsp_send_cancelled(Arena *arena, Str id_raw)
{
    lsp_send_error_code(arena, id_raw, -32800, "Request cancelled");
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

    if (id_val != nullptr && id_val->kind != JSON_NUM &&
        id_val->kind != JSON_STR && id_val->kind != JSON_NULL)
    {
        lsp_send_error_code(
            req_arena,
            STR_LIT("null"),
            -32600,
            "Invalid Request"
        );
        return false;
    }

    if (method_val == nullptr || method_val->kind != JSON_STR)
    {
        if (json_obj_get(root, "result") == nullptr &&
            json_obj_get(root, "error") == nullptr)
        {
            Str err_id = (id_val != nullptr && id_val->raw.len > 0)
                             ? id_val->raw
                             : STR_LIT("null");
            lsp_send_error_code(req_arena, err_id, -32600, "Invalid Request");
        }
        return false;
    }

    Str method = method_val->sval;

    if (str_eq_cstr(method, "exit"))
    {
        *out_exit_code = state->shutting_down ? 0 : 1;
        return true;
    }

    if (state->shutting_down)
    {
        if (id_val != nullptr)
        {
            lsp_send_error_code(
                req_arena,
                id_val->raw,
                -32600,
                "Server is shutting down"
            );
        }
        return false;
    }

    if (str_eq_cstr(method, "initialize") && id_val != nullptr)
    {
        state->initialized = true;

        Str            root_uri = STR_EMPTY;
        const JsonVal *wfs      = json_obj_get(params, "workspaceFolders");
        if (wfs != nullptr && wfs->kind == JSON_ARR && wfs->items != nullptr)
        {
            const JsonVal *u = json_obj_get(wfs->items->val, "uri");
            if (u != nullptr && u->kind == JSON_STR && u->sval.len > 0)
            {
                root_uri = u->sval;
            }
        }
        if (root_uri.len == 0)
        {
            const JsonVal *ru = json_obj_get(params, "rootUri");
            if (ru != nullptr && ru->kind == JSON_STR && ru->sval.len > 0)
            {
                root_uri = ru->sval;
            }
        }
        if (root_uri.len > 0)
        {
            char *new_root = uri_to_fs_path(root_uri);
            if (plan->workspace_root == state->workspace_root)
            {
                plan->workspace_root = nullptr;
            }
            free(state->workspace_root);
            state->workspace_root = new_root;
            plan->workspace_root  = state->workspace_root;
        }
        else
        {
            const JsonVal *rp = json_obj_get(params, "rootPath");
            if (rp != nullptr && rp->kind == JSON_STR && rp->sval.len > 0)
            {
                char *new_root = (char *)malloc(rp->sval.len + 1);
                if (new_root != nullptr)
                {
                    memcpy(new_root, rp->sval.ptr, rp->sval.len);
                    new_root[rp->sval.len] = '\0';
                }
                if (plan->workspace_root == state->workspace_root)
                {
                    plan->workspace_root = nullptr;
                }
                free(state->workspace_root);
                state->workspace_root = new_root;
                plan->workspace_root  = state->workspace_root;
            }
        }

        if (plan->workspace_root != nullptr && plan->workspace_root[0] != '\0')
        {
            Arena       cfg_a = arena_create(kb(64));
            TinocConfig cfg   = {};
            jmp_buf     env;
            diag_trap_begin(&env, nullptr);
            if (setjmp(env) == 0 &&
                tncc_discover_and_load(&cfg_a, plan->workspace_root, &cfg))
            {
                if (!plan->fmt_style_set && cfg.has_fmt_style)
                {
                    plan->fmt_style = cfg.fmt_style;
                }
            }
            diag_trap_end();
            arena_destroy(&cfg_a);
        }

        const JsonVal *client_caps = json_obj_get(params, "capabilities");
        const JsonVal *gen_caps    = json_obj_get(client_caps, "general");
        const JsonVal *pos_encs = json_obj_get(gen_caps, "positionEncodings");
        (void)pos_encs;

        StrBuilder sb = sb_init(req_arena);
        sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
        sb_append_str(&sb, id_val->raw);
        sb_append_cstr(
            &sb,
            ",\"result\":{\"capabilities\":{"
            "\"positionEncoding\":\"utf-16\","
            "\"textDocumentSync\":2,"
            "\"documentFormattingProvider\":true,"
            "\"hoverProvider\":true,"
            "\"definitionProvider\":true,"
            "\"typeDefinitionProvider\":true,"
            "\"documentHighlightProvider\":true,"
            "\"documentSymbolProvider\":true,"
            "\"referencesProvider\":true,"
            "\"workspaceSymbolProvider\":true,"
            "\"renameProvider\":{\"prepareProvider\":true},"
            "\"signatureHelpProvider\":{\"triggerCharacters\":[\"(\",\",\"]"
            "},"
            "\"inlayHintProvider\":true,"
            "\"codeActionProvider\":{\"codeActionKinds\":[\"quickfix\"]},"
            "\"completionProvider\":{\"triggerCharacters\":[\".\",\"@\",\"#\","
            "\"$\"]}"
            ","
            "\"semanticTokensProvider\":{\"legend\":{\"tokenTypes\":["
            "\"namespace\",\"type\",\"struct\",\"enum\",\"enumMember\","
            "\"function\",\"variable\",\"parameter\",\"property\","
            "\"typeParameter\"],"
            "\"tokenModifiers\":[\"declaration\",\"readonly\",\"static\"]},"
            "\"full\":true,\"range\":true}"
            "},\"serverInfo\":{\"name\":\"tinoc-lsp\",\"version\":\"0.3."
            "0\"}}}"
        );
        lsp_send(sb_as_str(&sb));
        return false;
    }

    if (!state->initialized)
    {
        if (id_val != nullptr)
        {
            lsp_send_error_code(
                req_arena,
                id_val->raw,
                -32002,
                "Server not initialized"
            );
        }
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

    if (str_eq_cstr(method, "$/tinoc/sync") && id_val != nullptr)
    {
        StrBuilder sb = sb_init(req_arena);
        sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
        sb_append_str(&sb, id_val->raw);
        sb_append_cstr(&sb, ",\"result\":null}");
        lsp_send(sb_as_str(&sb));
        return false;
    }

    if (str_eq_cstr(method, "$/cancelRequest"))
    {
        const JsonVal *cid = json_obj_get(params, "id");
        if (cid != nullptr && cid->raw.len > 0)
        {
            if (state->active_req_id.len > 0 &&
                str_eq(cid->raw, state->active_req_id))
            {
                state->cancel_flag = 1;
            }
            else
            {
                cancelled_set_add(&state->cancelled, cid->raw);
            }
        }
        return false;
    }

    if (str_eq_cstr(method, "initialized") || str_eq_cstr(method, "$/setTrace"))
    {
        return false;
    }

    if (id_val != nullptr && id_val->raw.len > 0)
    {
        if (cancelled_set_consume(&state->cancelled, id_val->raw))
        {
            lsp_send_cancelled(req_arena, id_val->raw);
            return false;
        }
        state->active_req_id = id_val->raw;
        state->cancel_flag   = 0;
    }

    // Optional test hooks for verifying crash recovery & auto-restart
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
        const JsonVal *ver  = json_obj_get(td, "version");
        if (uri != nullptr && uri->kind == JSON_STR && text != nullptr &&
            text->kind == JSON_STR)
        {
            LspDoc *doc = doc_upsert(state, uri->sval, text->sval);
            if (doc != nullptr)
            {
                if (ver != nullptr && ver->kind == JSON_NUM)
                {
                    doc->version     = ver->ival;
                    doc->has_version = true;
                }
                tinoc_module_cache_invalidate(doc->path);
                lsp_check_and_publish(plan, state, doc);
            }
        }
    }
    else if (str_eq_cstr(method, "textDocument/didChange"))
    {
        const JsonVal *td      = json_obj_get(params, "textDocument");
        const JsonVal *uri     = json_obj_get(td, "uri");
        const JsonVal *ver     = json_obj_get(td, "version");
        const JsonVal *changes = json_obj_get(params, "contentChanges");
        if (uri != nullptr && uri->kind == JSON_STR && changes != nullptr &&
            changes->kind == JSON_ARR && changes->items != nullptr)
        {
            LspDoc *doc = doc_apply_changes(state, uri->sval, changes);
            if (doc != nullptr)
            {
                if (ver != nullptr && ver->kind == JSON_NUM)
                {
                    doc->version     = ver->ival;
                    doc->has_version = true;
                }
                tinoc_module_cache_invalidate(doc->path);
                doc->dirty       = true;
                doc->dirty_since = lsp_now_sec();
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
            if (doc != nullptr)
            {
                tinoc_module_cache_invalidate(doc->path);
                lsp_check_and_publish(plan, state, doc);
            }
        }
    }
    else if (str_eq_cstr(method, "textDocument/didClose"))
    {
        const JsonVal *td  = json_obj_get(params, "textDocument");
        const JsonVal *uri = json_obj_get(td, "uri");
        if (uri != nullptr && uri->kind == JSON_STR)
        {
            LspDoc *doc = doc_find(state, uri->sval);
            if (doc != nullptr)
            {
                for (usize fi = 0; fi < doc->last_foreign_count; fi++)
                {
                    Str furi = { .ptr = doc->last_foreign_uris[fi],
                                 .len = strlen(doc->last_foreign_uris[fi]) };
                    if (doc_find(state, furi) == nullptr &&
                        !lsp_any_other_doc_owns_foreign(state, doc, furi))
                    {
                        lsp_publish_diag(req_arena, furi, nullptr);
                    }
                }
                tinoc_module_cache_invalidate(doc->path);
                lsp_mark_reverse_importers_dirty(state, doc->path);
            }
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
        const JsonVal *td       = json_obj_get(params, "textDocument");
        const JsonVal *uri      = json_obj_get(td, "uri");
        const JsonVal *pos      = json_obj_get(params, "position");
        const JsonVal *line     = json_obj_get(pos, "line");
        const JsonVal *ch       = json_obj_get(pos, "character");
        LspDoc        *doc      = (uri != nullptr && uri->kind == JSON_STR)
                                      ? doc_find(state, uri->sval)
                                      : nullptr;
        bool           is_hover = str_eq_cstr(method, "textDocument/hover");
        u32            ln       = json_u32_clamped(line, 0);
        u32            col      = json_u32_clamped(ch, 0);
        if (is_hover)
        {
            lsp_flush_doc_interactive(plan, state, doc);
            if (doc != nullptr && doc->dirty && doc->has_index &&
                lsp_find_entry(doc, ln, col) == nullptr)
            {
                lsp_flush_doc(plan, state, doc);
            }
        }
        else
        {
            lsp_flush_doc(plan, state, doc);
        }
        if (state->cancel_flag != 0)
        {
            lsp_send_cancelled(req_arena, id_val->raw);
            return false;
        }
        if (is_hover)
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
        lsp_flush_doc(plan, state, doc);
        if (state->cancel_flag != 0)
        {
            lsp_send_cancelled(req_arena, id_val->raw);
            return false;
        }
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
        if (!lsp_flush_all_dirty(plan, state))
        {
            lsp_send_cancelled(req_arena, id_val->raw);
            return false;
        }
        u32  ln  = json_u32_clamped(line, 0);
        u32  col = json_u32_clamped(ch, 0);
        bool include_decl =
            (inc != nullptr && inc->kind == JSON_BOOL) ? inc->bval : true;
        lsp_handle_references(
            req_arena,
            state,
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
        lsp_flush_doc_interactive(plan, state, doc);
        if (state->cancel_flag != 0)
        {
            lsp_send_cancelled(req_arena, id_val->raw);
            return false;
        }
        u32 ln  = json_u32_clamped(line, 0);
        u32 col = json_u32_clamped(ch, 0);
        lsp_handle_completion(
            req_arena,
            plan,
            state,
            doc,
            ln,
            col,
            id_val->raw
        );
    }
    else if ((str_eq_cstr(method, "textDocument/typeDefinition") ||
              str_eq_cstr(method, "textDocument/documentHighlight") ||
              str_eq_cstr(method, "textDocument/prepareRename") ||
              str_eq_cstr(method, "textDocument/signatureHelp")) &&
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
        bool           is_interactive =
            str_eq_cstr(method, "textDocument/documentHighlight") ||
            str_eq_cstr(method, "textDocument/signatureHelp");
        if (is_interactive)
        {
            lsp_flush_doc_interactive(plan, state, doc);
        }
        else
        {
            lsp_flush_doc(plan, state, doc);
        }
        if (state->cancel_flag != 0)
        {
            lsp_send_cancelled(req_arena, id_val->raw);
            return false;
        }
        u32 ln  = json_u32_clamped(line, 0);
        u32 col = json_u32_clamped(ch, 0);
        if (str_eq_cstr(method, "textDocument/typeDefinition"))
        {
            lsp_handle_type_definition(
                req_arena,
                state,
                doc,
                ln,
                col,
                id_val->raw
            );
        }
        else if (str_eq_cstr(method, "textDocument/documentHighlight"))
        {
            lsp_handle_document_highlight(req_arena, doc, ln, col, id_val->raw);
        }
        else if (str_eq_cstr(method, "textDocument/prepareRename"))
        {
            lsp_handle_prepare_rename(req_arena, doc, ln, col, id_val->raw);
        }
        else
        {
            lsp_handle_signature_help(
                req_arena,
                state,
                doc,
                ln,
                col,
                id_val->raw
            );
        }
    }
    else if (str_eq_cstr(method, "textDocument/rename") && id_val != nullptr)
    {
        const JsonVal *td   = json_obj_get(params, "textDocument");
        const JsonVal *uri  = json_obj_get(td, "uri");
        const JsonVal *pos  = json_obj_get(params, "position");
        const JsonVal *line = json_obj_get(pos, "line");
        const JsonVal *ch   = json_obj_get(pos, "character");
        const JsonVal *nn   = json_obj_get(params, "newName");
        LspDoc        *doc  = (uri != nullptr && uri->kind == JSON_STR)
                                  ? doc_find(state, uri->sval)
                                  : nullptr;
        if (!lsp_flush_all_dirty(plan, state))
        {
            lsp_send_cancelled(req_arena, id_val->raw);
            return false;
        }
        u32 ln  = json_u32_clamped(line, 0);
        u32 col = json_u32_clamped(ch, 0);
        Str new_name =
            (nn != nullptr && nn->kind == JSON_STR) ? nn->sval : STR_EMPTY;
        lsp_handle_rename(
            req_arena,
            state,
            doc,
            ln,
            col,
            new_name,
            id_val->raw
        );
    }
    else if (str_eq_cstr(method, "workspace/symbol") && id_val != nullptr)
    {
        const JsonVal *q = json_obj_get(params, "query");
        Str query = (q != nullptr && q->kind == JSON_STR) ? q->sval : STR_EMPTY;
        if (!lsp_flush_all_dirty(plan, state))
        {
            lsp_send_cancelled(req_arena, id_val->raw);
            return false;
        }
        lsp_handle_workspace_symbol(req_arena, state, query, id_val->raw);
    }
    else if ((str_eq_cstr(method, "textDocument/inlayHint") ||
              str_eq_cstr(method, "textDocument/codeAction")) &&
             id_val != nullptr)
    {
        const JsonVal *td       = json_obj_get(params, "textDocument");
        const JsonVal *uri      = json_obj_get(td, "uri");
        const JsonVal *rng      = json_obj_get(params, "range");
        const JsonVal *st       = json_obj_get(rng, "start");
        const JsonVal *en       = json_obj_get(rng, "end");
        const JsonVal *sl       = json_obj_get(st, "line");
        const JsonVal *el       = json_obj_get(en, "line");
        LspDoc        *doc      = (uri != nullptr && uri->kind == JSON_STR)
                                      ? doc_find(state, uri->sval)
                                      : nullptr;
        bool           is_inlay = str_eq_cstr(method, "textDocument/inlayHint");
        if (is_inlay)
        {
            lsp_flush_doc_interactive(plan, state, doc);
        }
        else
        {
            lsp_flush_doc(plan, state, doc);
        }
        if (state->cancel_flag != 0)
        {
            lsp_send_cancelled(req_arena, id_val->raw);
            return false;
        }
        u32 start_ln = json_u32_clamped(sl, 0);
        u32 end_ln   = json_u32_clamped(el, UINT32_MAX);
        if (is_inlay)
        {
            lsp_handle_inlay_hint(
                req_arena,
                doc,
                start_ln,
                end_ln,
                id_val->raw
            );
        }
        else
        {
            lsp_handle_code_action(
                req_arena,
                doc,
                start_ln,
                end_ln,
                id_val->raw
            );
        }
    }
    else if (str_eq_cstr(method, "textDocument/semanticTokens/full") &&
             id_val != nullptr)
    {
        const JsonVal *td  = json_obj_get(params, "textDocument");
        const JsonVal *uri = json_obj_get(td, "uri");
        LspDoc        *doc = (uri != nullptr && uri->kind == JSON_STR)
                                 ? doc_find(state, uri->sval)
                                 : nullptr;
        lsp_flush_doc_interactive(plan, state, doc);
        if (state->cancel_flag != 0)
        {
            lsp_send_cancelled(req_arena, id_val->raw);
            return false;
        }
        lsp_handle_semantic_tokens(req_arena, doc, 0, UINT32_MAX, id_val->raw);
    }
    else if (str_eq_cstr(method, "textDocument/semanticTokens/range") &&
             id_val != nullptr)
    {
        const JsonVal *td  = json_obj_get(params, "textDocument");
        const JsonVal *uri = json_obj_get(td, "uri");
        const JsonVal *rng = json_obj_get(params, "range");
        const JsonVal *st  = json_obj_get(rng, "start");
        const JsonVal *en  = json_obj_get(rng, "end");
        const JsonVal *sl  = json_obj_get(st, "line");
        const JsonVal *el  = json_obj_get(en, "line");
        LspDoc        *doc = (uri != nullptr && uri->kind == JSON_STR)
                                 ? doc_find(state, uri->sval)
                                 : nullptr;
        lsp_flush_doc_interactive(plan, state, doc);
        if (state->cancel_flag != 0)
        {
            lsp_send_cancelled(req_arena, id_val->raw);
            return false;
        }
        u32 start_ln = json_u32_clamped(sl, 0);
        u32 end_ln   = json_u32_clamped(el, UINT32_MAX);
        lsp_handle_semantic_tokens(
            req_arena,
            doc,
            start_ln,
            end_ln,
            id_val->raw
        );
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

static int lsp_next_debounce_timeout_ms(const LspState *state)
{
    double now     = lsp_now_sec();
    double win_sec = (double)LSP_DEBOUNCE_MS / 1000.0;
    int    best_ms = -1;

    for (usize i = 0; i < state->count; i++)
    {
        if (!state->docs[i].dirty)
        {
            continue;
        }
        double rem_ms = (win_sec - (now - state->docs[i].dirty_since)) * 1000.0;
        int    ms     = rem_ms <= 0.0 ? 0 : (int)rem_ms + 1;
        if (best_ms < 0 || ms < best_ms)
        {
            best_ms = ms;
        }
    }
    return best_ms;
}

static void lsp_flush_ready_dirty(BuildPlan *plan, LspState *state)
{
    double now     = lsp_now_sec();
    double win_sec = (double)LSP_DEBOUNCE_MS / 1000.0;
    for (usize i = 0; i < state->count; i++)
    {
        if (state->docs[i].dirty &&
            (now - state->docs[i].dirty_since) >= win_sec)
        {
            lsp_check_and_publish(plan, state, &state->docs[i]);
        }
    }
}

static int lsp_worker_main(BuildPlan *plan)
{
    (void)signal(SIGPIPE, SIG_IGN);
    tinoc_module_cache_enable(true);
    lsp_set_nonblock(STDIN_FILENO);

    LspFrameReader reader = {};
    lsp_fr_init(&reader, STDIN_FILENO);
    LspState state = {};
    state.reader   = &reader;
    int exit_code  = 0;

    tinoc_set_cancel_flag(&state.cancel_flag);

    for (;;)
    {
        usize msg_len = 0;
        char *raw     = nullptr;

        if (!pending_queue_pop(&state.pending_msgs, &raw, &msg_len))
        {
            raw = lsp_fr_next_frame(&reader, &msg_len);
        }

        if (raw == nullptr)
        {
            if (reader.eof || reader.error)
            {
                break;
            }
            int timeout_ms = lsp_next_debounce_timeout_ms(&state);
            if (timeout_ms == 0)
            {
                lsp_flush_ready_dirty(plan, &state);
                continue;
            }
            struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN };
            int           pr  = poll(&pfd, 1, timeout_ms);
            if (pr == 0)
            {
                lsp_flush_ready_dirty(plan, &state);
                continue;
            }
            if (pr < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                break;
            }
            if ((pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0)
            {
                (void)lsp_fr_pump(&reader);
            }
            continue;
        }

        usize arena_cap = msg_len <= mb(1) ? (msg_len * 4 + mb(2)) : mb(4);
        if (arena_cap < mb(2))
        {
            arena_cap = mb(2);
        }
        if (arena_cap > mb(4))
        {
            arena_cap = mb(4);
        }
        Arena      req_arena = arena_create(arena_cap);
        JsonParser jp        = {
                   .arena = &req_arena,
                   .p     = raw,
                   .end   = raw + msg_len,
        };
        JsonVal *root = json_parse_val(&jp);
        if (root == nullptr)
        {
            lsp_send_error_code(
                &req_arena,
                STR_LIT("null"),
                -32700,
                "Parse error"
            );
            arena_destroy(&req_arena);
            free(raw);
            continue;
        }
        if (root->kind != JSON_OBJ)
        {
            lsp_send_error_code(
                &req_arena,
                STR_LIT("null"),
                -32600,
                "Invalid Request"
            );
            arena_destroy(&req_arena);
            free(raw);
            continue;
        }

        bool should_exit =
            lsp_dispatch_message(plan, &state, &req_arena, root, &exit_code);
        state.active_req_id = STR_EMPTY;
        state.cancel_flag   = 0;

        arena_destroy(&req_arena);
        free(raw);

        if (should_exit)
        {
            break;
        }
    }

    tinoc_set_cancel_flag(nullptr);
    lsp_fr_free(&reader);
    state_destroy(&state, plan);
    tinoc_module_cache_clear();
    return exit_code;
}

// === Stateful Auto-Restart Supervisor ===

enum
{
    LSP_MAX_RESTARTS   = 5,
    LSP_RESTART_WINDOW = 10, // seconds
};

typedef enum
{
    REPLAY_IDLE = 0,
    REPLAY_WAIT_INIT,
    REPLAY_DOC_SEND,
    REPLAY_DOC_SYNC,
} ReplayPhase;

typedef struct
{
    char **ids;
    usize  count;
    usize  cap;
} PendingIdList;

typedef struct
{
    char         *init_raw;
    usize         init_len;
    PendingIdList pending_ids;
    bool          saw_initialized;
    bool          saw_exit;
    LspState      mirror;
    double        restart_times[LSP_MAX_RESTARTS];
    usize         restart_count;
    LspWriteQueue to_worker_q;
    LspWriteQueue to_client_q;
    ReplayPhase   replay_phase;
    usize         replay_doc_idx;
} SupervisorState;

static void pending_ids_add(PendingIdList *list, Str id_raw)
{
    if (id_raw.len == 0)
    {
        return;
    }
    for (usize i = 0; i < list->count; i++)
    {
        if (str_eq_cstr(id_raw, list->ids[i]))
        {
            return;
        }
    }
    if (list->count >= list->cap)
    {
        usize  ncap = list->cap == 0 ? 16 : list->cap * 2;
        char **g    = (char **)realloc(list->ids, ncap * sizeof(char *));
        if (g == nullptr)
        {
            return;
        }
        list->ids = g;
        list->cap = ncap;
    }
    char *copy = (char *)malloc(id_raw.len + 1);
    if (copy == nullptr)
    {
        return;
    }
    memcpy(copy, id_raw.ptr, id_raw.len);
    copy[id_raw.len]         = '\0';
    list->ids[list->count++] = copy;
}

static void pending_ids_remove(PendingIdList *list, Str id_raw)
{
    if (id_raw.len == 0)
    {
        return;
    }
    for (usize i = 0; i < list->count; i++)
    {
        if (str_eq_cstr(id_raw, list->ids[i]))
        {
            free(list->ids[i]);
            list->ids[i] = list->ids[list->count - 1];
            list->count--;
            return;
        }
    }
}

static void pending_ids_fail_all(PendingIdList *list, LspWriteQueue *to_client)
{
    if (list->count == 0)
    {
        return;
    }
    Arena a = arena_create(kb(16));
    for (usize i = 0; i < list->count; i++)
    {
        ArenaTemp  tmp = arena_temp_begin(&a);
        StrBuilder sb  = sb_init(&a);
        sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
        sb_append_cstr(&sb, list->ids[i]);
        sb_append_cstr(
            &sb,
            ",\"error\":{\"code\":-32603,\"message\":\"LSP worker "
            "crashed and restarted\"}}"
        );
        (void)lsp_wq_enqueue_frame(to_client, sb_as_str(&sb));
        arena_temp_end(tmp);
        free(list->ids[i]);
    }
    list->count = 0;
    arena_destroy(&a);
}

static void pending_ids_free(PendingIdList *list)
{
    for (usize i = 0; i < list->count; i++)
    {
        free(list->ids[i]);
    }
    free(list->ids);
    *list = (PendingIdList){};
}

// Single-pass zero-allocation scanner for top-level `"id"` and `"method"`.
static void lsp_extract_top_level_id_and_method(
    const char *raw,
    usize       raw_len,
    Str        *out_id,
    Str        *out_method
)
{
    if (out_id != nullptr)
    {
        *out_id = STR_EMPTY;
    }
    if (out_method != nullptr)
    {
        *out_method = STR_EMPTY;
    }

    const char *p        = raw;
    const char *end      = raw + raw_len;
    bool        got_id   = (out_id == nullptr);
    bool        got_meth = (out_method == nullptr);

    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
    {
        p++;
    }
    if (p >= end || *p != '{')
    {
        return;
    }
    p++;

    while (p < end && !(got_id && got_meth))
    {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' ||
                           *p == '\n' || *p == ','))
        {
            p++;
        }
        if (p >= end || *p == '}')
        {
            return;
        }
        if (*p != '"')
        {
            return;
        }
        p++;
        const char *kstart = p;
        while (p < end && *p != '"')
        {
            if (*p == '\\' && p + 1 < end)
            {
                p += 2;
                continue;
            }
            p++;
        }
        if (p >= end)
        {
            return;
        }
        Str key = str_from_parts(kstart, (usize)(p - kstart));
        p++; // skip closing '"'

        while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
        {
            p++;
        }
        if (p >= end || *p != ':')
        {
            return;
        }
        p++;
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
        {
            p++;
        }
        if (p >= end)
        {
            return;
        }

        const char *vstart = p;
        if (*p == '"')
        {
            p++;
            while (p < end && *p != '"')
            {
                if (*p == '\\' && p + 1 < end)
                {
                    p += 2;
                    continue;
                }
                p++;
            }
            if (p >= end)
            {
                return;
            }
            p++;
        }
        else if (*p == '{' || *p == '[')
        {
            int  depth  = 0;
            bool in_str = false;
            while (p < end)
            {
                char ch = *p++;
                if (in_str)
                {
                    if (ch == '\\' && p < end)
                    {
                        p++;
                    }
                    else if (ch == '"')
                    {
                        in_str = false;
                    }
                    continue;
                }
                if (ch == '"')
                {
                    in_str = true;
                }
                else if (ch == '{' || ch == '[')
                {
                    depth++;
                }
                else if (ch == '}' || ch == ']')
                {
                    depth--;
                    if (depth == 0)
                    {
                        break;
                    }
                }
            }
            if (depth != 0)
            {
                return;
            }
        }
        else
        {
            while (p < end && *p != ',' && *p != '}' && *p != ' ' &&
                   *p != '\t' && *p != '\r' && *p != '\n')
            {
                p++;
            }
        }

        if (!got_id && str_eq_cstr(key, "id"))
        {
            *out_id = str_from_parts(vstart, (usize)(p - vstart));
            got_id  = true;
        }
        else if (!got_meth && str_eq_cstr(key, "method"))
        {
            usize vlen = (usize)(p - vstart);
            if (vlen >= 2 && vstart[0] == '"' && vstart[vlen - 1] == '"')
            {
                *out_method = str_from_parts(vstart + 1, vlen - 2);
            }
            got_meth = true;
        }
    }
}

static bool
lsp_extract_top_level_id(const char *raw, usize raw_len, Str *out_id)
{
    lsp_extract_top_level_id_and_method(raw, raw_len, out_id, nullptr);
    return out_id->len > 0;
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

static bool lsp_is_notification_method(Str method)
{
    return str_eq_cstr(method, "exit") || str_eq_cstr(method, "initialized") ||
           str_eq_cstr(method, "textDocument/didOpen") ||
           str_eq_cstr(method, "textDocument/didChange") ||
           str_eq_cstr(method, "textDocument/didClose") ||
           str_eq_cstr(method, "textDocument/didSave") ||
           str_eq_cstr(method, "$/cancelRequest") ||
           str_eq_cstr(method, "$/setTrace");
}

static void supervisor_track_client_msg(
    SupervisorState *sup,
    const char      *raw,
    usize            raw_len
)
{
    Str id_raw = STR_EMPTY;
    Str method = STR_EMPTY;
    lsp_extract_top_level_id_and_method(raw, raw_len, &id_raw, &method);
    if (method.len == 0)
    {
        return;
    }

    if (id_raw.len > 0 &&
        (id_raw.ptr[0] == '"' || id_raw.ptr[0] == '-' ||
         isdigit((unsigned char)id_raw.ptr[0])) &&
        !lsp_is_notification_method(method))
    {
        pending_ids_add(&sup->pending_ids, id_raw);
    }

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
        return;
    }
    if (str_eq_cstr(method, "initialized"))
    {
        sup->saw_initialized = true;
        return;
    }
    if (str_eq_cstr(method, "exit"))
    {
        sup->saw_exit = true;
        return;
    }

    bool is_open   = str_eq_cstr(method, "textDocument/didOpen");
    bool is_change = str_eq_cstr(method, "textDocument/didChange");
    bool is_save   = str_eq_cstr(method, "textDocument/didSave");
    bool is_close  = str_eq_cstr(method, "textDocument/didClose");
    if (!is_open && !is_change && !is_save && !is_close)
    {
        return;
    }

    usize cap = raw_len <= mb(1) ? (raw_len * 4 + kb(64)) : mb(4);
    if (cap > mb(4))
    {
        cap = mb(4);
    }
    Arena      a  = arena_create(cap);
    JsonParser jp = { .arena = &a, .p = raw, .end = raw + raw_len };
    JsonVal   *rt = json_parse_val(&jp);
    if (rt == nullptr || rt->kind != JSON_OBJ)
    {
        arena_destroy(&a);
        return;
    }

    const JsonVal *params = json_obj_get(rt, "params");
    if (is_open)
    {
        const JsonVal *td   = json_obj_get(params, "textDocument");
        const JsonVal *uri  = json_obj_get(td, "uri");
        const JsonVal *text = json_obj_get(td, "text");
        const JsonVal *ver  = json_obj_get(td, "version");
        if (uri != nullptr && uri->kind == JSON_STR && text != nullptr &&
            text->kind == JSON_STR)
        {
            LspDoc *d = doc_upsert(&sup->mirror, uri->sval, text->sval);
            if (d != nullptr && ver != nullptr && ver->kind == JSON_NUM)
            {
                d->version     = ver->ival;
                d->has_version = true;
            }
        }
    }
    else if (is_change)
    {
        const JsonVal *td      = json_obj_get(params, "textDocument");
        const JsonVal *uri     = json_obj_get(td, "uri");
        const JsonVal *ver     = json_obj_get(td, "version");
        const JsonVal *changes = json_obj_get(params, "contentChanges");
        if (uri != nullptr && uri->kind == JSON_STR && changes != nullptr &&
            changes->kind == JSON_ARR && changes->items != nullptr)
        {
            LspDoc *d = doc_apply_changes(&sup->mirror, uri->sval, changes);
            if (d != nullptr && ver != nullptr && ver->kind == JSON_NUM)
            {
                d->version     = ver->ival;
                d->has_version = true;
            }
        }
    }
    else if (is_save)
    {
        const JsonVal *td  = json_obj_get(params, "textDocument");
        const JsonVal *uri = json_obj_get(td, "uri");
        if (uri != nullptr && uri->kind == JSON_STR)
        {
            LspDoc *d = doc_find(&sup->mirror, uri->sval);
            if (d != nullptr)
            {
                d->quarantined = false;
            }
        }
    }
    else if (is_close)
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

static void supervisor_track_worker_msg(
    SupervisorState *sup,
    const char      *raw,
    usize            raw_len
)
{
    if (sup->pending_ids.count == 0)
    {
        return;
    }
    Str id_raw = STR_EMPTY;
    if (lsp_extract_top_level_id(raw, raw_len, &id_raw))
    {
        pending_ids_remove(&sup->pending_ids, id_raw);
    }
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
    lsp_set_nonblock(to_w[1]);
    lsp_set_nonblock(from_w[0]);
    *out_pid         = pid;
    *out_to_worker   = to_w[1];
    *out_from_worker = from_w[0];
    return true;
}

static void
supervisor_emit_quarantine_diag(SupervisorState *sup, const char *uri_cstr)
{
    Arena      a  = arena_create(kb(4));
    StrBuilder sb = sb_init(&a);
    sb_append_cstr(
        &sb,
        "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/"
        "publishDiagnostics\",\"params\":{\"uri\":"
    );
    sb_append_json_str(&sb, str_from_cstr(uri_cstr));
    sb_append_cstr(
        &sb,
        ",\"diagnostics\":[{\"range\":{\"start\":{\"line\":0,\"character\":0},"
        "\"end\":{\"line\":0,\"character\":1}},\"severity\":1,"
        "\"source\":\"tinoc-supervisor\","
        "\"message\":\"Internal compiler crash while analyzing this file "
        "(quarantined until edited)\"}]}}"
    );
    (void)lsp_wq_enqueue_frame(&sup->to_client_q, sb_as_str(&sb));
    arena_destroy(&a);
}

static void supervisor_replay_advance_doc(SupervisorState *sup)
{
    Str sync_req = STR_LIT(
        "{\"jsonrpc\":\"2.0\",\"id\":\"__tinoc_replay_sync__\","
        "\"method\":\"$/tinoc/sync\",\"params\":{}}"
    );
    usize sync_bytes = lsp_wq_frame_bytes(sync_req.len);

    while (sup->replay_doc_idx < sup->mirror.count)
    {
        LspDoc *doc = &sup->mirror.docs[sup->replay_doc_idx];
        if (doc->uri == nullptr || doc->text == nullptr || doc->quarantined)
        {
            sup->replay_doc_idx++;
            continue;
        }

        usize rcap =
            doc->text_len <= mb(2) ? (doc->text_len * 2 + kb(16)) : mb(4);
        if (rcap > mb(4))
        {
            rcap = mb(4);
        }
        Arena      replay_arena = arena_create(rcap);
        StrBuilder sb           = sb_init(&replay_arena);

        sb_append_cstr(
            &sb,
            "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\","
            "\"params\":{\"textDocument\":{\"uri\":"
        );
        sb_append_json_str(
            &sb,
            (Str){ .ptr = doc->uri, .len = strlen(doc->uri) }
        );
        sb_append_fmt(
            &sb,
            ",\"languageId\":\"tinoc\",\"version\":%lld,\"text\":",
            (long long)(doc->has_version ? doc->version : 1)
        );
        sb_append_json_str(
            &sb,
            (Str){ .ptr = doc->text, .len = doc->text_len }
        );
        sb_append_cstr(&sb, "}}}");

        Str   open_msg   = sb_as_str(&sb);
        usize open_bytes = lsp_wq_frame_bytes(open_msg.len);
        bool  too_large =
            (open_bytes > LSP_WQ_MAX_BYTES || sync_bytes > LSP_WQ_MAX_BYTES ||
             open_bytes > LSP_WQ_MAX_BYTES - sync_bytes);
        if (too_large)
        {
            doc->quarantined = true;
            supervisor_emit_quarantine_diag(sup, doc->uri);
            arena_destroy(&replay_arena);
            sup->replay_doc_idx++;
            continue;
        }

        usize needed = open_bytes + sync_bytes;
        if (sup->to_worker_q.len > LSP_WQ_MAX_BYTES - needed)
        {
            arena_destroy(&replay_arena);
            sup->replay_phase = REPLAY_DOC_SEND;
            return;
        }

        usize saved_len = sup->to_worker_q.len;
        bool  ok        = lsp_wq_enqueue_frame(&sup->to_worker_q, open_msg) &&
                  lsp_wq_enqueue_frame(&sup->to_worker_q, sync_req);
        arena_destroy(&replay_arena);
        if (!ok)
        {
            sup->to_worker_q.len = saved_len;
            doc->quarantined     = true;
            supervisor_emit_quarantine_diag(sup, doc->uri);
            sup->replay_doc_idx++;
            continue;
        }

        sup->replay_phase = REPLAY_DOC_SYNC;
        return;
    }

    sup->replay_phase = REPLAY_IDLE;
}

static void supervisor_begin_replay(SupervisorState *sup)
{
    lsp_wq_clear(&sup->to_worker_q);
    sup->replay_doc_idx = 0;

    if (sup->init_raw != nullptr && sup->init_len > 0)
    {
        Str init_s = { .ptr = sup->init_raw, .len = sup->init_len };
        if (lsp_wq_enqueue_frame(&sup->to_worker_q, init_s))
        {
            sup->replay_phase = REPLAY_WAIT_INIT;
            return;
        }
    }

    if (sup->saw_initialized)
    {
        Str notif = STR_LIT(
            "{\"jsonrpc\":\"2.0\",\"method\":\"initialized\","
            "\"params\":{}}"
        );
        (void)lsp_wq_enqueue_frame(&sup->to_worker_q, notif);
    }
    supervisor_replay_advance_doc(sup);
}

static int supervisor_reap_worker(pid_t pid, bool force_stop)
{
    int status = 0;
    if (pid <= 0)
    {
        return 0;
    }

    if (force_stop)
    {
        pid_t r = -1;
        do
        {
            r = waitpid(pid, &status, WNOHANG);
        } while (r < 0 && errno == EINTR);
        if (r == pid)
        {
            return status;
        }
        if (r == 0)
        {
            (void)kill(pid, SIGTERM);
            for (int i = 0; i < 20; i++)
            {
                struct timespec ts = { .tv_sec = 0, .tv_nsec = 10L * 1000000L };
                (void)nanosleep(&ts, nullptr);
                do
                {
                    r = waitpid(pid, &status, WNOHANG);
                } while (r < 0 && errno == EINTR);
                if (r == pid)
                {
                    return status;
                }
                if (r < 0)
                {
                    return 0;
                }
            }
            (void)kill(pid, SIGKILL);
        }
    }

    while (waitpid(pid, &status, 0) < 0)
    {
        if (errno != EINTR)
        {
            break;
        }
    }
    return status;
}

static void supervisor_drain_stdout(LspWriteQueue *q)
{
    while (q->len > 0)
    {
        if (!lsp_wq_flush(q, STDOUT_FILENO))
        {
            break;
        }
        if (q->len == 0)
        {
            break;
        }
        struct pollfd pfd = { .fd = STDOUT_FILENO, .events = POLLOUT };
        int           pr  = poll(&pfd, 1, 2000);
        if (pr <= 0)
        {
            if (pr < 0 && errno == EINTR)
            {
                continue;
            }
            break;
        }
    }
}

int tinoc_lsp_main(BuildPlan *plan)
{
    (void)signal(SIGPIPE, SIG_IGN);

    SupervisorState sup                  = {};
    pid_t           worker_pid           = -1;
    int             to_worker            = -1;
    int             from_worker          = -1;
    bool            client_eof           = false;
    bool            client_stdout_broken = false;
    int             final_code           = 0;

    if (!supervisor_spawn_worker(plan, &worker_pid, &to_worker, &from_worker))
    {
        return lsp_worker_main(plan);
    }

    lsp_set_nonblock(STDIN_FILENO);
    lsp_set_nonblock(STDOUT_FILENO);

    LspFrameReader client_reader = {};
    LspFrameReader worker_reader = {};
    lsp_fr_init(&client_reader, STDIN_FILENO);
    lsp_fr_init(&worker_reader, from_worker);

    Str sync_id = STR_LIT("\"__tinoc_replay_sync__\"");

    for (;;)
    {
        // Flush any already-queued bytes opportunistically before polling
        if (to_worker >= 0 && sup.to_worker_q.len > 0)
        {
            (void)lsp_wq_flush(&sup.to_worker_q, to_worker);
            if (client_eof && sup.to_worker_q.len == 0 &&
                !lsp_fr_prepare_frame(&client_reader, nullptr))
            {
                (void)close(to_worker);
                to_worker = -1;
            }
        }
        if (!client_stdout_broken && sup.to_client_q.len > 0)
        {
            if (!lsp_wq_flush(&sup.to_client_q, STDOUT_FILENO))
            {
                client_stdout_broken = true;
                lsp_wq_clear(&sup.to_client_q);
                break;
            }
        }

        // Drain a bounded batch of buffered worker & client frames fairly
        bool made_progress = false;

        if (sup.replay_phase == REPLAY_DOC_SEND)
        {
            supervisor_replay_advance_doc(&sup);
            if (sup.replay_phase != REPLAY_DOC_SEND)
            {
                made_progress = true;
            }
        }

        bool worker_drained        = false;
        bool worker_waiting_for_wq = false;
        for (int wi = 0; wi < 16 && sup.to_client_q.len < LSP_WQ_MAX_BYTES / 2;
             wi++)
        {
            usize wlen = 0;
            if (!lsp_fr_prepare_frame(&worker_reader, &wlen))
            {
                worker_drained = true;
                break;
            }
            if (sup.replay_phase != REPLAY_WAIT_INIT)
            {
                usize frame_bytes = lsp_wq_frame_bytes(wlen);
                if (frame_bytes > LSP_WQ_MAX_BYTES)
                {
                    lsp_fr_discard_frame(&worker_reader);
                    made_progress = true;
                    continue;
                }
                if (sup.to_client_q.len > LSP_WQ_MAX_BYTES - frame_bytes)
                {
                    worker_waiting_for_wq = true;
                    break;
                }
            }
            char *wmsg = lsp_fr_next_frame(&worker_reader, &wlen);
            if (wmsg == nullptr)
            {
                worker_drained = true;
                break;
            }
            made_progress = true;
            if (sup.replay_phase == REPLAY_WAIT_INIT)
            {
                free(wmsg);
                if (sup.saw_initialized)
                {
                    Str notif = STR_LIT(
                        "{\"jsonrpc\":\"2.0\",\"method\":\"initialized\","
                        "\"params\":{}}"
                    );
                    (void)lsp_wq_enqueue_frame(&sup.to_worker_q, notif);
                }
                supervisor_replay_advance_doc(&sup);
            }
            else if (sup.replay_phase == REPLAY_DOC_SYNC)
            {
                Str id_raw = STR_EMPTY;
                if (lsp_extract_top_level_id(wmsg, wlen, &id_raw) &&
                    str_eq(id_raw, sync_id))
                {
                    free(wmsg);
                    sup.replay_doc_idx++;
                    supervisor_replay_advance_doc(&sup);
                }
                else
                {
                    if (!client_stdout_broken)
                    {
                        (void)lsp_wq_enqueue_frame(
                            &sup.to_client_q,
                            (Str){ .ptr = wmsg, .len = wlen }
                        );
                    }
                    free(wmsg);
                }
            }
            else
            {
                supervisor_track_worker_msg(&sup, wmsg, wlen);
                if (!client_stdout_broken)
                {
                    (void)lsp_wq_enqueue_frame(
                        &sup.to_client_q,
                        (Str){ .ptr = wmsg, .len = wlen }
                    );
                }
                free(wmsg);
            }
        }

        bool client_waiting_for_wq = false;
        for (int ci = 0; ci < 16 && sup.replay_phase == REPLAY_IDLE &&
                         sup.to_worker_q.len < LSP_WQ_MAX_BYTES / 2;
             ci++)
        {
            usize clen = 0;
            if (!lsp_fr_prepare_frame(&client_reader, &clen))
            {
                break;
            }
            usize frame_bytes = lsp_wq_frame_bytes(clen);
            if (frame_bytes > LSP_WQ_MAX_BYTES)
            {
                lsp_fr_discard_frame(&client_reader);
                made_progress = true;
                continue;
            }
            if (sup.to_worker_q.len > LSP_WQ_MAX_BYTES - frame_bytes)
            {
                client_waiting_for_wq = true;
                break;
            }
            char *cmsg = lsp_fr_next_frame(&client_reader, &clen);
            if (cmsg == nullptr)
            {
                break;
            }
            made_progress = true;
            if (lsp_wq_enqueue_frame(
                    &sup.to_worker_q,
                    (Str){ .ptr = cmsg, .len = clen }
                ))
            {
                supervisor_track_client_msg(&sup, cmsg, clen);
            }
            free(cmsg);
        }

        // Check for worker death (only after all buffered complete frames are
        // drained)
        if (worker_reader.error || (worker_reader.eof && worker_drained))
        {
            if (to_worker >= 0)
            {
                (void)close(to_worker);
                to_worker = -1;
            }
            if (from_worker >= 0)
            {
                (void)close(from_worker);
                from_worker = -1;
            }

            int status = supervisor_reap_worker(worker_pid, false);
            worker_pid = -1;

            if (sup.replay_phase == REPLAY_DOC_SYNC &&
                sup.replay_doc_idx < sup.mirror.count)
            {
                LspDoc *bad      = &sup.mirror.docs[sup.replay_doc_idx];
                bad->quarantined = true;
                supervisor_emit_quarantine_diag(&sup, bad->uri);
            }
            else
            {
                pending_ids_fail_all(&sup.pending_ids, &sup.to_client_q);
            }

            if (sup.saw_exit || (client_eof && sup.to_worker_q.len == 0))
            {
                if (WIFEXITED(status))
                {
                    final_code = WEXITSTATUS(status);
                }
                else if (WIFSIGNALED(status))
                {
                    final_code = 128 + WTERMSIG(status);
                }
                else
                {
                    final_code = 0;
                }
                break;
            }

            (void)fprintf(
                stderr,
                "[tinoc-lsp] worker exited unexpectedly (status=%d), "
                "restarting...\n",
                status
            );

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
            if (!supervisor_spawn_worker(
                    plan,
                    &worker_pid,
                    &to_worker,
                    &from_worker
                ))
            {
                final_code = 1;
                break;
            }
            lsp_fr_reset(&worker_reader, from_worker);
            supervisor_begin_replay(&sup);
            continue;
        }

        if ((client_reader.eof || client_reader.error) && !client_eof)
        {
            client_eof = true;
            if (sup.to_worker_q.len == 0 && to_worker >= 0 &&
                !client_waiting_for_wq &&
                !lsp_fr_prepare_frame(&client_reader, nullptr))
            {
                (void)close(to_worker);
                to_worker = -1;
            }
        }

        // Flush newly enqueued bytes right away
        if (to_worker >= 0 && sup.to_worker_q.len > 0)
        {
            (void)lsp_wq_flush(&sup.to_worker_q, to_worker);
            if (client_eof && sup.to_worker_q.len == 0 &&
                !client_waiting_for_wq &&
                !lsp_fr_prepare_frame(&client_reader, nullptr))
            {
                (void)close(to_worker);
                to_worker = -1;
            }
        }
        if (!client_stdout_broken && sup.to_client_q.len > 0)
        {
            if (!lsp_wq_flush(&sup.to_client_q, STDOUT_FILENO))
            {
                client_stdout_broken = true;
                lsp_wq_clear(&sup.to_client_q);
                break;
            }
        }

        if (made_progress)
        {
            continue;
        }

        // Unified 4-fd poll()
        struct pollfd pfds[4] = {
            {
                .fd     = (!client_eof && !client_waiting_for_wq &&
                       sup.replay_phase == REPLAY_IDLE &&
                       sup.to_worker_q.len < LSP_WQ_MAX_BYTES / 2)
                              ? STDIN_FILENO
                              : -1,
                .events = POLLIN,
            },
            {
                .fd     = (from_worker >= 0 && !worker_reader.eof &&
                       !worker_reader.error && !worker_waiting_for_wq &&
                       sup.to_client_q.len < LSP_WQ_MAX_BYTES / 2)
                              ? from_worker
                              : -1,
                .events = POLLIN,
            },
            {
                .fd = (to_worker >= 0 && sup.to_worker_q.len > 0) ? to_worker
                                                                  : -1,
                .events = POLLOUT,
            },
            {
                .fd     = (!client_stdout_broken && sup.to_client_q.len > 0)
                              ? STDOUT_FILENO
                              : -1,
                .events = POLLOUT,
            },
        };

        int pr = poll(pfds, 4, -1);
        if (pr < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            break;
        }

        if (pfds[3].fd >= 0 &&
            (pfds[3].revents & (POLLOUT | POLLERR | POLLHUP)) != 0)
        {
            if (!lsp_wq_flush(&sup.to_client_q, STDOUT_FILENO))
            {
                client_stdout_broken = true;
                lsp_wq_clear(&sup.to_client_q);
                break;
            }
        }
        if (pfds[2].fd >= 0 &&
            (pfds[2].revents & (POLLOUT | POLLERR | POLLHUP)) != 0)
        {
            if (!lsp_wq_flush(&sup.to_worker_q, to_worker))
            {
                // Worker pipe broke; POLLIN/POLLHUP on from_worker will reap it
                (void)close(to_worker);
                to_worker = -1;
            }
            else if (client_eof && sup.to_worker_q.len == 0 &&
                     !client_waiting_for_wq &&
                     !lsp_fr_prepare_frame(&client_reader, nullptr))
            {
                (void)close(to_worker);
                to_worker = -1;
            }
        }
        if (pfds[1].fd >= 0 &&
            (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0)
        {
            (void)lsp_fr_pump(&worker_reader);
        }
        if (pfds[0].fd >= 0 &&
            (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) != 0)
        {
            (void)lsp_fr_pump(&client_reader);
        }
    }

    if (!client_stdout_broken)
    {
        supervisor_drain_stdout(&sup.to_client_q);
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
        (void)supervisor_reap_worker(worker_pid, true);
    }
    lsp_fr_free(&client_reader);
    lsp_fr_free(&worker_reader);
    lsp_wq_free(&sup.to_worker_q);
    lsp_wq_free(&sup.to_client_q);
    free(sup.init_raw);
    pending_ids_free(&sup.pending_ids);
    state_destroy(&sup.mirror, nullptr);
    return final_code;
}
