// lsp.c — Full Language Server Protocol (LSP) implementation over stdio:
// diagnostics, hover, go-to-definition, completions, rename, semantic
// tokens, inlay hints, and formatting.

#ifndef TINOC_UNITY_BUILD
#include "lsp.h"
#include "arena.h"
#include "cli.h"
#include "diag.h"
#include "fmt.h"
#include "lexer.h"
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
                    else if (cp == 0U || (cp >= 0xDC00U && cp <= 0xDFFFU))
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
        bool has_frac_or_exp = false;
        if (jp->p < jp->end && *jp->p == '.')
        {
            has_frac_or_exp = true;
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
            has_frac_or_exp = true;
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
        usize nlen = (usize)(jp->p - start);
        if (has_frac_or_exp)
        {
            char num_buf[128] = {};
            if (nlen < sizeof(num_buf))
            {
                memcpy(num_buf, start, nlen);
                num_buf[nlen] = '\0';
                char  *ep     = nullptr;
                double dv     = strtod(num_buf, &ep);
                if (dv >= 9223372036854775808.0)
                {
                    v->ival = INT64_MAX;
                }
                else if (dv <= -9223372036854775808.0)
                {
                    v->ival = INT64_MIN;
                }
                else if (dv == dv)
                {
                    v->ival = (i64)dv;
                }
                else
                {
                    v->ival = 0;
                }
            }
            else
            {
                v->ival = neg ? INT64_MIN : INT64_MAX;
            }
        }
        else if (neg)
        {
            v->ival = (num >= (u64)INT64_MAX + 1ULL) ? INT64_MIN : -(i64)num;
        }
        else
        {
            v->ival = (i64)num;
        }
        v->raw = str_from_parts(start, nlen);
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
constexpr usize LSP_WQ_MAX_BYTES     = LSP_MAX_CONTENT_LEN + 65536ULL;
constexpr int   LSP_DEBOUNCE_MS      = 40;

static int lsp_set_nonblock(int fd)
{
    if (fd < 0)
    {
        return -1;
    }
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0 && (flags & O_NONBLOCK) == 0)
    {
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
    return flags;
}

static void lsp_restore_fd_flags(int fd, int orig_flags)
{
    if (fd >= 0 && orig_flags >= 0)
    {
        (void)fcntl(fd, F_SETFL, orig_flags);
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
    usize total = lsp_wq_frame_bytes(payload.len);
    if (total == ~(usize)0 || q->len > LSP_WQ_MAX_BYTES ||
        total > LSP_WQ_MAX_BYTES - q->len)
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
    usize          total_bytes;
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
    u32     *last_sem_tokens;
    usize    last_sem_token_count;
    u64      last_sem_result_id;
    bool     has_sem_tokens;
} LspDoc;

typedef struct
{
    Str        name;
    Str        path;
    Str        mod_path;
    LspSymKind kind;
    u32        line;
    u32        col;
    u32        end_col;
    bool       is_pub;
    bool       is_pkg;
} WsSymbol;

typedef struct
{
    char     *path;     // Heap-owned; key in ws_files_by_path
    char     *mod_path; // Heap-owned dot-separated module path
    i64       mtime_sec;
    i64       mtime_nsec;
    u64       file_size;
    Arena     arena;
    WsSymbol *syms;
    usize     sym_count;
    usize     sym_cap;
} WsFileEntry;

typedef struct
{
    LspDoc *docs;
    usize   count;
    usize   cap;
    StrMap  docs_by_uri;  // heap-backed: uri -> (u64)doc_index
    StrMap  docs_by_path; // heap-backed: fs_path -> (u64)doc_index
    char  **workspace_folders;
    usize   workspace_folder_count;
    usize   workspace_folder_cap;
    char   *workspace_root; // Aliased to workspace_folders[0] when non-empty
    Arena  *config_arena;   // Owns parsed tinoc.tncc config strings & deps
    bool    std_path_from_config;
    StrMap  uri_cache; // heap-backed: fs_path -> heap char* uri
    WsFileEntry    *ws_files;
    usize           ws_file_count;
    usize           ws_file_cap;
    StrMap          ws_files_by_path; // heap-backed: path -> (u64)file_index
    bool            ws_indexed;
    bool            cap_doc_changes;
    bool            cap_hier_doc_sym;
    bool            cap_completion_resolve;
    bool            cap_def_link;
    bool            cap_typedef_link;
    bool            cap_work_done_progress;
    u64             next_sem_result_id;
    u64             next_progress_token;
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

#define LSP_MAX_PENDING_MSGS  256U
#define LSP_MAX_PENDING_BYTES ((usize)64 * 1024 * 1024)
#define LSP_MAX_PEEK_FRAMES   64U

static void pending_queue_push(LspPendingQueue *q, char *raw, usize len)
{
    if (q->count >= LSP_MAX_PENDING_MSGS || len > LSP_MAX_PENDING_BYTES ||
        q->total_bytes > LSP_MAX_PENDING_BYTES - len)
    {
        free(raw);
        return;
    }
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
    q->total_bytes += len;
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
    q->total_bytes = q->total_bytes >= *out_len ? q->total_bytes - *out_len : 0;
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
static bool lsp_json_method_eq(Str raw_method, const char *lit);

static void lsp_worker_peek_cancel(LspState *state)
{
    if (state == nullptr || state->reader == nullptr)
    {
        return;
    }
    for (usize drained = 0; drained < LSP_MAX_PEEK_FRAMES; drained++)
    {
        if (state->pending_msgs.count >= LSP_MAX_PENDING_MSGS ||
            state->pending_msgs.total_bytes >= LSP_MAX_PENDING_BYTES / 2)
        {
            break;
        }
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
        if (lsp_json_method_eq(method, "$/cancelRequest"))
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
    if (c >= 0xC2U && c <= 0xDFU && rem >= 2)
    {
        unsigned char c1 = (unsigned char)text[i + 1];
        if ((c1 & 0xC0U) == 0x80U)
        {
            *out_u16 = 1;
            return 2;
        }
    }
    if ((c & 0xF0U) == 0xE0U && rem >= 3)
    {
        unsigned char c1 = (unsigned char)text[i + 1];
        unsigned char c2 = (unsigned char)text[i + 2];
        if ((c1 & 0xC0U) == 0x80U && (c2 & 0xC0U) == 0x80U)
        {
            u32 cp = ((u32)(c & 0x0FU) << 12) | ((u32)(c1 & 0x3FU) << 6) |
                     (u32)(c2 & 0x3FU);
            if (cp >= 0x800U && !(cp >= 0xD800U && cp <= 0xDFFFU))
            {
                *out_u16 = 1;
                return 3;
            }
        }
    }
    if (c >= 0xF0U && c <= 0xF4U && rem >= 4)
    {
        unsigned char c1 = (unsigned char)text[i + 1];
        unsigned char c2 = (unsigned char)text[i + 2];
        unsigned char c3 = (unsigned char)text[i + 3];
        if ((c1 & 0xC0U) == 0x80U && (c2 & 0xC0U) == 0x80U &&
            (c3 & 0xC0U) == 0x80U)
        {
            u32 cp = ((u32)(c & 0x07U) << 18) | ((u32)(c1 & 0x3FU) << 12) |
                     ((u32)(c2 & 0x3FU) << 6) | (u32)(c3 & 0x3FU);
            if (cp >= 0x10000U && cp <= 0x10FFFFU)
            {
                *out_u16 = 2;
                return 4;
            }
        }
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
        if (doc->text[i] == '\r' || doc->text[i] == '\n')
        {
            if (doc->text[i] == '\r' && i + 1 < scan_len &&
                doc->text[i + 1] == '\n')
            {
                i++;
            }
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
                    free(starts);
                    return;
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
        doc->text[line_end] == '\n' && doc->text[line_end - 1] == '\r')
    {
        line_end--;
    }
    u32 cur_col = 0;
    while (i < line_end && cur_col < col)
    {
        if (doc->text[i] == '\r' || doc->text[i] == '\n')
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
    free((void *)doc->last_foreign_uris);
    doc->last_foreign_uris  = nullptr;
    doc->last_foreign_count = 0;
}

static void doc_free_imports(LspDoc *doc)
{
    for (usize i = 0; i < doc->import_count; i++)
    {
        free(doc->imports[i]);
    }
    free((void *)doc->imports);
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

        usize idx = st->count;
        doc       = &st->docs[idx];
        *doc      = (LspDoc){};
        doc->uri  = uri_copy;
        doc->path = path_copy;
        Str uri_k = { .ptr = doc->uri, .len = uri.len };
        if (!strmap_put(&st->docs_by_uri, uri_k, (u64)idx))
        {
            free(uri_copy);
            free(path_copy);
            free(copy);
            *doc = (LspDoc){};
            return nullptr;
        }
        Str path_str = str_from_cstr(doc->path);
        (void)strmap_remove(&st->docs_by_path, path_str);
        if (!strmap_put(&st->docs_by_path, path_str, (u64)idx))
        {
            (void)strmap_remove(&st->docs_by_uri, uri_k);
            free(uri_copy);
            free(path_copy);
            free(copy);
            *doc = (LspDoc){};
            return nullptr;
        }
        st->count++;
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
    free(st->docs[i].last_sem_tokens);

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
        free(st->docs[i].last_sem_tokens);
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

    strmap_free(&st->ws_files_by_path);
    for (usize i = 0; i < st->ws_file_count; i++)
    {
        free(st->ws_files[i].path);
        free(st->ws_files[i].mod_path);
        free(st->ws_files[i].syms);
        arena_destroy(&st->ws_files[i].arena);
    }
    free(st->ws_files);

    if (plan != nullptr && plan->workspace_root == st->workspace_root)
    {
        plan->workspace_root = nullptr;
    }
    for (usize i = 0; i < st->workspace_folder_count; i++)
    {
        free(st->workspace_folders[i]);
    }
    free((void *)st->workspace_folders);
    st->workspace_root = nullptr;
    if (st->config_arena != nullptr)
    {
        if (plan != nullptr)
        {
            plan->has_config          = false;
            plan->project_root        = nullptr;
            plan->project_config_path = nullptr;
            plan->config_deps         = nullptr;
            if (st->std_path_from_config)
            {
                plan->std_path           = nullptr;
                st->std_path_from_config = false;
            }
        }
        arena_destroy(st->config_arena);
        free(st->config_arena);
        st->config_arena = nullptr;
    }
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
    if (strmap_get(&st->docs_by_path, str_from_cstr(path), &idx) &&
        idx < st->count)
    {
        return st->docs[(usize)idx].text;
    }
    char real_buf[PATH_MAX] = {};
    if (realpath(path, real_buf) != nullptr &&
        strmap_get(&st->docs_by_path, str_from_cstr(real_buf), &idx) &&
        idx < st->count)
    {
        return st->docs[(usize)idx].text;
    }
    return nullptr;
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
            char **g    = (char **)realloc((void *)list, ncap * sizeof(char *));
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

static const char             *
lsp_workspace_root_for_path(const LspState *st, const char *path);
static void lsp_doc_dir(const char *doc_path, char *out, usize out_cap);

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
    BuildPlan local_plan = (plan != nullptr) ? *plan : (BuildPlan){};
    if (state != nullptr && path != nullptr && path[0] != '\0')
    {
        const char *ws = lsp_workspace_root_for_path(state, path);
        if (ws != nullptr && ws[0] != '\0')
        {
            local_plan.workspace_root = ws;
        }
        char ddir[PATH_MAX] = {};
        lsp_doc_dir(path, ddir, sizeof(ddir));
        char found_root[PATH_MAX] = {};
        if (ddir[0] != '\0' &&
            tncc_find_root(ddir, found_root, sizeof(found_root)) &&
            (local_plan.project_root == nullptr ||
             strcmp(found_root, local_plan.project_root) != 0))
        {
            TinocConfig dcfg = {};
            jmp_buf     cenv;
            diag_trap_begin(&cenv, nullptr);
            if (setjmp(cenv) == 0 && tncc_discover_and_load(arena, ddir, &dcfg))
            {
                local_plan.has_config   = true;
                local_plan.project_root = arena_push_cstr(arena, dcfg.root_dir);
                local_plan.project_config_path =
                    arena_push_cstr(arena, dcfg.config_path);
                local_plan.config_deps = dcfg.deps;
                if (local_plan.std_path == nullptr && dcfg.std_path.len > 0)
                {
                    local_plan.std_path = arena_push_cstr(arena, dcfg.std_path);
                }
            }
            diag_trap_end();
        }
    }

    jmp_buf env;
    diag_reset_files();
    sema_set_lsp_index(idx);
    tinoc_set_read_overlay(lsp_read_overlay, state);
    diag_collect_begin(out_diags);
    diag_trap_begin(&env, nullptr);
    bool ok = false;
    if (setjmp(env) == 0)
    {
        tinoc_check_buffer(arena, &local_plan, path, text);
        ok = true;
        if (out_diags != nullptr)
        {
            for (usize di = 0; di < out_diags->count; di++)
            {
                if (out_diags->items[di].severity == DIAG_SEV_ERROR)
                {
                    ok = false;
                    break;
                }
            }
        }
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
            char **nf =
                (char **)realloc((void *)new_foreigns, ncap * sizeof(char *));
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

typedef struct
{
    const char *ptr;
    usize       len; // Byte length excluding trailing '\n'
    bool        has_nl;
} FmtLine;

static FmtLine *
lsp_split_fmt_lines(Arena *arena, const char *text, usize len, usize *out_count)
{
    usize count = 1;
    for (usize i = 0; i < len; i++)
    {
        if (text[i] == '\n')
        {
            count++;
        }
    }
    FmtLine *lines = arena_push_array(arena, FmtLine, count);
    usize    li    = 0;
    usize    start = 0;
    for (usize i = 0; i < len; i++)
    {
        if (text[i] == '\n')
        {
            lines[li++] = (FmtLine){
                .ptr    = text + start,
                .len    = i - start,
                .has_nl = true,
            };
            start = i + 1;
        }
    }
    lines[li++] = (FmtLine){
        .ptr    = text + start,
        .len    = len - start,
        .has_nl = false,
    };
    *out_count = li;
    return lines;
}

static bool fmt_line_eq(FmtLine a, FmtLine b)
{
    return a.len == b.len && a.has_nl == b.has_nl &&
           (a.len == 0 || memcmp(a.ptr, b.ptr, a.len) == 0);
}

static void lsp_emit_fmt_hunk(
    StrBuilder    *sb,
    Arena         *scratch,
    bool          *first,
    const FmtLine *orig_lines,
    usize          orig_n,
    usize          o_start,
    usize          o_end,
    const FmtLine *fmt_lines,
    usize          f_start,
    usize          f_end
)
{
    u32 start_line = (u32)o_start;
    u32 start_col  = 0;
    u32 end_line   = 0;
    u32 end_col    = 0;

    if (o_start == o_end)
    {
        end_line = start_line;
        end_col  = 0;
    }
    else if (o_end < orig_n)
    {
        end_line = (u32)o_end;
        end_col  = 0;
    }
    else
    {
        usize last = orig_n - 1;
        end_line   = (u32)last;
        end_col =
            lsp_utf8_to_utf16_cols(orig_lines[last].ptr, orig_lines[last].len);
    }

    ArenaTemp  tmp = arena_temp_begin(scratch);
    StrBuilder nt  = sb_init(scratch);
    for (usize fi = f_start; fi < f_end; fi++)
    {
        if (fmt_lines[fi].len > 0)
        {
            sb_append_str(
                &nt,
                str_from_parts(fmt_lines[fi].ptr, fmt_lines[fi].len)
            );
        }
        if (fmt_lines[fi].has_nl)
        {
            sb_append_char(&nt, '\n');
        }
    }

    if (!*first)
    {
        sb_append_char(sb, ',');
    }
    *first = false;
    sb_append_fmt(
        sb,
        "{\"range\":{\"start\":{\"line\":%u,\"character\":%u},"
        "\"end\":{\"line\":%u,\"character\":%u}},\"newText\":",
        start_line,
        start_col,
        end_line,
        end_col
    );
    sb_append_json_str(sb, sb_as_str(&nt));
    sb_append_char(sb, '}');
    arena_temp_end(tmp);
}

static void lsp_handle_formatting_impl(
    Arena        *req_arena,
    BuildPlan    *plan,
    const LspDoc *doc,
    bool          use_range,
    u32           range_start_line,
    u32           range_end_line,
    Str           id_raw
)
{
    StrBuilder sb = sb_init(req_arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);
    sb_append_cstr(&sb, ",\"result\":[");

    if (doc != nullptr && doc->text != nullptr)
    {
        usize fmt_cap = doc->text_len <= (mb(4) - kb(64)) / 4
                            ? (doc->text_len * 4 + kb(64))
                            : mb(4);
        if (fmt_cap > mb(4))
        {
            fmt_cap = mb(4);
        }
        Arena fmt_arena = arena_create(fmt_cap);
        Str   formatted = STR_EMPTY;
        bool  ok = lsp_run_format_trapped(&fmt_arena, plan, doc, &formatted);

        if (ok && formatted.ptr != nullptr &&
            (formatted.len != doc->text_len ||
             (doc->text_len > 0 &&
              memcmp(formatted.ptr, doc->text, doc->text_len) != 0)))
        {
            usize    orig_n     = 0;
            usize    fmt_n      = 0;
            FmtLine *orig_lines = lsp_split_fmt_lines(
                &fmt_arena,
                doc->text,
                doc->text_len,
                &orig_n
            );
            FmtLine *fmt_lines = lsp_split_fmt_lines(
                &fmt_arena,
                formatted.ptr,
                formatted.len,
                &fmt_n
            );

            usize prefix = 0;
            while (prefix < orig_n && prefix < fmt_n &&
                   fmt_line_eq(orig_lines[prefix], fmt_lines[prefix]))
            {
                prefix++;
            }

            usize suffix = 0;
            while (prefix + suffix < orig_n && prefix + suffix < fmt_n &&
                   fmt_line_eq(
                       orig_lines[orig_n - 1 - suffix],
                       fmt_lines[fmt_n - 1 - suffix]
                   ))
            {
                suffix++;
            }

            usize o_lo = prefix;
            usize o_hi = orig_n - suffix;
            usize f_lo = prefix;
            usize f_hi = fmt_n - suffix;

            bool first = true;
            if (o_lo < o_hi || f_lo < f_hi)
            {
                // Split into smaller hunks using greedy anchor matching on
                // identical lines when rangeFormatting is requested (or when
                // the changed window is bounded).
                usize oi = o_lo;
                usize fi = f_lo;
                while (oi < o_hi || fi < f_hi)
                {
                    if (oi < o_hi && fi < f_hi &&
                        fmt_line_eq(orig_lines[oi], fmt_lines[fi]))
                    {
                        oi++;
                        fi++;
                        continue;
                    }
                    usize hs_o = oi;
                    usize hs_f = fi;
                    // Look ahead up to 16 lines to resync on an identical line
                    bool found_sync = false;
                    for (usize dist = 1; dist <= 16 && !found_sync; dist++)
                    {
                        for (usize da = 0; da <= dist && !found_sync; da++)
                        {
                            usize db = dist - da;
                            if (hs_o + da < o_hi && hs_f + db < f_hi &&
                                fmt_line_eq(
                                    orig_lines[hs_o + da],
                                    fmt_lines[hs_f + db]
                                ))
                            {
                                oi         = hs_o + da;
                                fi         = hs_f + db;
                                found_sync = true;
                            }
                        }
                    }
                    if (!found_sync)
                    {
                        oi = o_hi;
                        fi = f_hi;
                    }

                    u32 h_start = (u32)hs_o;
                    u32 h_end   = (oi > hs_o) ? (u32)(oi - 1) : (u32)hs_o;
                    if (!use_range || (h_end >= range_start_line &&
                                       h_start <= range_end_line))
                    {
                        lsp_emit_fmt_hunk(
                            &sb,
                            &fmt_arena,
                            &first,
                            orig_lines,
                            orig_n,
                            hs_o,
                            oi,
                            fmt_lines,
                            hs_f,
                            fi
                        );
                    }
                }
            }
        }

        arena_destroy(&fmt_arena);
    }

    sb_append_cstr(&sb, "]}");
    lsp_send(sb_as_str(&sb));
}

static void lsp_handle_formatting(
    Arena        *req_arena,
    BuildPlan    *plan,
    const LspDoc *doc,
    Str           id_raw
)
{
    lsp_handle_formatting_impl(
        req_arena,
        plan,
        doc,
        false,
        0,
        UINT32_MAX,
        id_raw
    );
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

static bool is_ident_char(char c);
static bool lsp_offset_in_comment_or_string(const char *t, usize off);

static const char *lsp_lookup_builtin_or_prim_hover(Str word, bool is_at)
{
    if (is_at)
    {
        static const struct
        {
            const char *k;
            const char *v;
        } AT[] = {
            { "cast",
              "```tinoc\n@cast(T, expr): T\n```\n\nExplicit checked type "
              "conversion." },
            { "bit_cast",
              "```tinoc\n@bit_cast(T, expr): T\n```\n\nReinterprets the bit "
              "pattern of `expr` as type `T`." },
            { "size_of",
              "```tinoc\n@size_of(T): usize\n```\n\nReturns the ABI size of "
              "type `T` in bytes." },
            { "align_of",
              "```tinoc\n@align_of(T): usize\n```\n\nReturns the ABI alignment "
              "of type `T` in bytes." },
            { "min",
              "```tinoc\n@min(a, b)\n```\n\nReturns the smaller of `a` and "
              "`b`." },
            { "max",
              "```tinoc\n@max(a, b)\n```\n\nReturns the larger of `a` and "
              "`b`." },
            { "clamp",
              "```tinoc\n@clamp(x, lo, hi)\n```\n\nClamps `x` to the inclusive "
              "range `[lo, hi]`." },
            { "abs",
              "```tinoc\n@abs(x)\n```\n\nReturns the absolute value of `x`." },
            { "assert",
              "```tinoc\n@assert(cond): void\n```\n\nAborts execution if "
              "`cond` is false." },
            { "assert_eq",
              "```tinoc\n@assert_eq(a, b): void\n```\n\nAborts execution if `a "
              "!= b`." },
            { "error_name",
              "```tinoc\n@error_name(err): str\n```\n\nReturns the variant "
              "name of an error enum value as a `str`." },
            { "enum_name",
              "```tinoc\n@enum_name(val): str\n```\n\nReturns the variant name "
              "of any enum value (plain or error enum) as a `str`." },
            { "type_name",
              "```tinoc\n@type_name(T): str\n```\n\nReturns the canonical name "
              "of type `T` at compile time." },
            { "is_fn",
              "```tinoc\n@is_fn(T): bool\n```\n\nReturns `true` if `T` is a "
              "function pointer type." },
            { "is_void",
              "```tinoc\n@is_void(T): bool\n```\n\nReturns `true` if `T` is "
              "`void`." },
            { "has_decl",
              "```tinoc\n@has_decl(T, name): bool\n```\n\nCompile-time check "
              "whether type `T` defines a method named `name`." },
            { "offset_of",
              "```tinoc\n@offset_of(T, field_name): usize\n```\n\nReturns the "
              "byte offset of `field_name` within struct or union `T`." },
            { "type_of",
              "```tinoc\n@type_of(expr): str\n```\n\nReturns the canonical "
              "type name string of `expr`." },
            { "compile_warn",
              "```tinoc\n@compile_warn(msg): void\n```\n\nEmits a "
              "non-fatal compile-time warning." },
            { "has_field",
              "```tinoc\n@has_field(T, field_name): bool\n```\n\nCompile-time "
              "predicate checking if struct/union `T` has a field." },
            { "fields_of",
              "```tinoc\n@fields_of(T)\n```\n\nCompile-time struct field "
              "iterator for `when for @fields_of($T) -> f { ... }` (`f.name`, "
              "`f.index`, `f.is_pub`)." },
            { "field",
              "```tinoc\n@field(expr, name)\n```\n\nCompile-time field access "
              "by constant `str` name on a struct, union, or reference (`&T` / "
              "`&mut T`)." },
            { "compile_error",
              "```tinoc\n@compile_error(msg): void\n```\n\nEmits a "
              "compile-time error with message `msg`." },
            { "has_feature",
              "```tinoc\n@has_feature(name): bool\n```\n\nCompile-time "
              "predicate returning `true` if feature `name` is enabled." },
            { "target_os",
              "```tinoc\n@target_os(): str\n```\n\nCompile-time target "
              "operating system name (e.g. `\"linux\"`, `\"macos\"`, "
              "`\"windows\"`, `\"android\"`)." },
            { "target_arch",
              "```tinoc\n@target_arch(): str\n```\n\nCompile-time target "
              "CPU architecture (e.g. `\"x86_64\"`, `\"aarch64\"`)." },
            { "target_pointer_width",
              "```tinoc\n@target_pointer_width(): usize\n```\n\n"
              "Compile-time pointer width in bits (`64` or `32`)." },
            { "target_endian",
              "```tinoc\n@target_endian(): str\n```\n\nCompile-time "
              "target byte order (`\"little\"` or `\"big\"`)." },
            { "build_profile",
              "```tinoc\n@build_profile(): str\n```\n\nCompile-time "
              "active build profile name (e.g. `\"debug\"`, "
              "`\"release\"`)." },
        };

        for (usize i = 0; i < sizeof(AT) / sizeof(AT[0]); i++)
        {
            if (str_eq_cstr(word, AT[i].k))
            {
                return AT[i].v;
            }
        }
        return nullptr;
    }

    static const struct
    {
        const char *k;
        const char *v;
    } PRIMS[] = {
        { "i8",
          "```tinoc\nprimitive i8\n```\n\nSigned 8-bit integer (`-128` to "
          "`127`)." },
        { "i16", "```tinoc\nprimitive i16\n```\n\nSigned 16-bit integer." },
        { "i32", "```tinoc\nprimitive i32\n```\n\nSigned 32-bit integer." },
        { "i64", "```tinoc\nprimitive i64\n```\n\nSigned 64-bit integer." },
        { "u8",
          "```tinoc\nprimitive u8\n```\n\nUnsigned 8-bit integer (`0` to "
          "`255`)." },
        { "u16", "```tinoc\nprimitive u16\n```\n\nUnsigned 16-bit integer." },
        { "u32", "```tinoc\nprimitive u32\n```\n\nUnsigned 32-bit integer." },
        { "u64", "```tinoc\nprimitive u64\n```\n\nUnsigned 64-bit integer." },
        { "isize",
          "```tinoc\nprimitive isize\n```\n\nPointer-sized signed integer." },
        { "usize",
          "```tinoc\nprimitive usize\n```\n\nPointer-sized unsigned integer." },
        { "f32",
          "```tinoc\nprimitive f32\n```\n\nIEEE-754 32-bit floating-point "
          "number." },
        { "f64",
          "```tinoc\nprimitive f64\n```\n\nIEEE-754 64-bit floating-point "
          "number." },
        { "bool",
          "```tinoc\nprimitive bool\n```\n\nBoolean value (`true` or "
          "`false`)." },
        { "str",
          "```tinoc\nprimitive str\n```\n\nUTF-8 fat-pointer string slice "
          "(`ptr: *u8`, `len: usize`)." },
        { "void", "```tinoc\nprimitive void\n```\n\nEmpty return type." },
        { "c_int", "```tinoc\nprimitive c_int\n```\n\nC ABI `int` type." },
        { "c_str",
          "```tinoc\nprimitive c_str\n```\n\nNull-terminated C string pointer "
          "(`const char *`)." },
        { "c_void",
          "```tinoc\nprimitive c_void\n```\n\nOpaque C `void` target type for "
          "pointers." },
    };

    for (usize i = 0; i < sizeof(PRIMS) / sizeof(PRIMS[0]); i++)
    {
        if (str_eq_cstr(word, PRIMS[i].k))
        {
            return PRIMS[i].v;
        }
    }
    return nullptr;
}

static void lsp_handle_hover(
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

    if (doc != nullptr && doc->text != nullptr)
    {
        usize cur_off = doc_pos_to_offset((LspDoc *)doc, line, col);
        if (lsp_offset_in_comment_or_string(doc->text, cur_off))
        {
            sb_append_cstr(&sb, ",\"result\":null}");
            lsp_send(sb_as_str(&sb));
            return;
        }
    }

    const LspEntry *e = lsp_find_entry(doc, line, col);
    if (e == nullptr || e->hover.len == 0)
    {
        // Fallback hover for primitive types and @builtins
        if (doc != nullptr && doc->text != nullptr)
        {
            usize off = doc_pos_to_offset((LspDoc *)doc, line, col);
            usize s   = off;
            usize en  = off;
            while (s > 0 && is_ident_char(doc->text[s - 1]))
            {
                s--;
            }
            while (en < doc->text_len && is_ident_char(doc->text[en]))
            {
                en++;
            }
            if (en > s)
            {
                bool        is_at = (s > 0 && doc->text[s - 1] == '@');
                Str         word  = str_from_parts(doc->text + s, en - s);
                const char *doc_s =
                    lsp_lookup_builtin_or_prim_hover(word, is_at);
                if (doc_s != nullptr)
                {
                    sb_append_cstr(
                        &sb,
                        ",\"result\":{\"contents\":{\"kind\":\"markdown\","
                        "\"value\":"
                    );
                    sb_append_json_str(&sb, str_from_cstr(doc_s));
                    sb_append_cstr(&sb, "}}}");
                    lsp_send(sb_as_str(&sb));
                    return;
                }
            }
        }
        sb_append_cstr(&sb, ",\"result\":null}");
        lsp_send(sb_as_str(&sb));
        return;
    }

    Arena      scratch = arena_create(e->hover.len + e->doc.len + 256);
    StrBuilder md      = sb_init(&scratch);
    sb_append_cstr(&md, "```tinoc\n");
    sb_append_str(&md, e->hover);
    sb_append_cstr(&md, "\n```");
    if (e->has_layout)
    {
        if (e->kind == LSP_SYM_STRUCT || e->kind == LSP_SYM_UNION)
        {
            sb_append_fmt(
                &md,
                "\n\nLayout: size = %u bytes, align = %u bytes",
                e->layout_size,
                e->layout_align
            );
        }
        else if (e->kind == LSP_SYM_FIELD)
        {
            sb_append_fmt(
                &md,
                "\n\nLayout: offset = %u bytes, size = %u bytes, align = %u "
                "bytes",
                e->layout_offset,
                e->layout_size,
                e->layout_align
            );
        }
    }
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

static const LspEntry *
lsp_find_def_entry(const LspState *st, const LspDoc *doc, const LspEntry *e)
{
    if (e == nullptr)
    {
        return nullptr;
    }
    if (e->is_def && e->decl_end_line > e->def_line)
    {
        return e;
    }
    if (doc != nullptr && doc->has_index && e->sym_id != 0)
    {
        usize                  scount = 0;
        const LspEntry *const *bucket =
            lsp_index_find_by_sym_id(&doc->index, e->sym_id, &scount);
        for (usize i = 0; i < scount; i++)
        {
            const LspEntry *cand = bucket[i];
            if (cand->is_def && cand->def_line == e->def_line &&
                cand->def_col == e->def_col &&
                str_eq(cand->def_path, e->def_path))
            {
                return cand;
            }
        }
    }
    if (st != nullptr && e->sym_id != 0)
    {
        for (usize di = 0; di < st->count; di++)
        {
            const LspDoc *d = &st->docs[di];
            if (d == doc || !d->has_index)
            {
                continue;
            }
            usize                  scount = 0;
            const LspEntry *const *bucket =
                lsp_index_find_by_sym_id(&d->index, e->sym_id, &scount);
            for (usize i = 0; i < scount; i++)
            {
                const LspEntry *cand = bucket[i];
                if (cand->is_def && cand->def_line == e->def_line &&
                    cand->def_col == e->def_col &&
                    str_eq(cand->def_path, e->def_path))
                {
                    return cand;
                }
            }
        }
    }
    return e;
}

static void lsp_emit_location_link_result(
    StrBuilder     *sb,
    LspState       *st,
    Arena          *req_arena,
    const LspDoc   *doc,
    const LspEntry *origin,
    const LspEntry *target
)
{
    const LspEntry *def = lsp_find_def_entry(st, doc, target);
    u32 tgt_end_line = (def != nullptr && def->decl_end_line > target->def_line)
                           ? def->decl_end_line
                           : target->def_end_line;
    u32 tgt_end_col  = (def != nullptr && def->decl_end_line > target->def_line)
                           ? def->decl_end_col
                           : target->def_end_col;

    Str target_uri =
        st != nullptr ? lsp_cached_path_to_uri(st, req_arena, target->def_path)
                      : fs_path_to_uri(req_arena, target->def_path);

    sb_append_fmt(
        sb,
        ",\"result\":[{\"originSelectionRange\":{\"start\":{\"line\":%u,"
        "\"character\":%u},\"end\":{\"line\":%u,\"character\":%u}},"
        "\"targetUri\":",
        origin->line,
        origin->col,
        origin->end_line,
        origin->end_col
    );
    sb_append_json_str(sb, target_uri);
    sb_append_fmt(
        sb,
        ",\"targetRange\":{\"start\":{\"line\":%u,\"character\":%u},"
        "\"end\":{\"line\":%u,\"character\":%u}},"
        "\"targetSelectionRange\":{\"start\":{\"line\":%u,"
        "\"character\":%u},\"end\":{\"line\":%u,\"character\":%u}}}]}",
        target->def_line,
        target->def_col,
        tgt_end_line,
        tgt_end_col,
        target->def_line,
        target->def_col,
        target->def_end_line,
        target->def_end_col
    );
}

static void lsp_handle_definition(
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

    if (e == nullptr || e->def_path.len == 0)
    {
        sb_append_cstr(&sb, ",\"result\":null}");
        lsp_send(sb_as_str(&sb));
        return;
    }

    if (st != nullptr && st->cap_def_link)
    {
        lsp_emit_location_link_result(&sb, st, req_arena, doc, e, e);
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

static void lsp_emit_doc_sym_entry(
    StrBuilder     *sb,
    const LspDoc   *doc,
    Str             doc_path,
    const LspEntry *e,
    bool            emit_children
)
{
    u32 r_end_line = e->end_line;
    u32 r_end_col  = e->end_col;
    if (e->decl_end_line > 0 || e->decl_end_col > 0)
    {
        if (e->decl_end_line > e->line ||
            (e->decl_end_line == e->line && e->decl_end_col >= e->col))
        {
            r_end_line = e->decl_end_line;
            r_end_col  = e->decl_end_col;
        }
    }

    sb_append_cstr(sb, "{\"name\":");
    if (e->kind == LSP_SYM_PROC && e->is_assoc && e->owner.len > 0)
    {
        StrBuilder nsb = sb_init(nullptr);
        sb_append_str(&nsb, e->owner);
        sb_append_char(&nsb, '.');
        sb_append_str(&nsb, e->name);
        sb_append_json_str(sb, sb_as_str(&nsb));
        sb_free(&nsb);
    }
    else
    {
        sb_append_json_str(sb, e->name);
    }
    if (e->hover.len > 0)
    {
        sb_append_cstr(sb, ",\"detail\":");
        sb_append_json_str(sb, e->hover);
    }
    if (r_end_line < e->end_line ||
        (r_end_line == e->end_line && r_end_col < e->end_col))
    {
        r_end_line = e->end_line;
        r_end_col  = e->end_col;
    }
    u32 sym_kind = (e->kind == LSP_SYM_PROC && e->is_assoc)
                       ? 6u
                       : ((e->kind == LSP_SYM_GLOBAL && e->is_const)
                              ? 14u
                              : lsp_symbol_kind(e->kind));
    sb_append_fmt(
        sb,
        ",\"kind\":%u,"
        "\"range\":{\"start\":{\"line\":%u,\"character\":%u},"
        "\"end\":{\"line\":%u,\"character\":%u}},"
        "\"selectionRange\":{\"start\":{\"line\":%u,\"character\":%u},"
        "\"end\":{\"line\":%u,\"character\":%u}}",
        sym_kind,
        e->line,
        e->col,
        r_end_line,
        r_end_col,
        e->line,
        e->col,
        e->end_line,
        e->end_col
    );

    if (emit_children && (e->kind == LSP_SYM_STRUCT ||
                          e->kind == LSP_SYM_UNION || e->kind == LSP_SYM_ENUM))
    {
        usize                  mcount = 0;
        const LspEntry *const *members =
            lsp_index_find_members_by_owner(&doc->index, e->name, &mcount);
        bool first_child = true;
        for (usize mi = 0; mi < mcount; mi++)
        {
            const LspEntry *m = members[mi];
            if (!m->is_def || !str_eq(m->path, doc_path))
            {
                continue;
            }
            if (e->kind == LSP_SYM_ENUM && m->kind != LSP_SYM_ENUM_VARIANT)
            {
                continue;
            }
            if (e->kind != LSP_SYM_ENUM && m->kind != LSP_SYM_FIELD)
            {
                continue;
            }
            if (first_child)
            {
                sb_append_cstr(sb, ",\"children\":[");
                first_child = false;
            }
            else
            {
                sb_append_char(sb, ',');
            }
            lsp_emit_doc_sym_entry(sb, doc, doc_path, m, false);
        }
        if (!first_child)
        {
            sb_append_char(sb, ']');
        }
    }

    sb_append_char(sb, '}');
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
                    e->kind == LSP_SYM_PARAM || e->kind == LSP_SYM_TYPE_PARAM ||
                    e->kind == LSP_SYM_FIELD || e->kind == LSP_SYM_ENUM_VARIANT)
                {
                    continue;
                }

                if (!first)
                {
                    sb_append_char(&sb, ',');
                }
                first = false;
                lsp_emit_doc_sym_entry(&sb, doc, doc_path, e, true);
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
static void lsp_send_cancelled(Arena *arena, Str id_raw);
static void ws_ensure_indexed(LspState *st);
static const char             *
lsp_workspace_root_for_path(const LspState *st, const char *path);
static bool lsp_path_within_any_root(const LspState *st, const char *path);

static bool lsp_sym_is_local(LspSymKind k)
{
    return k == LSP_SYM_VAR || k == LSP_SYM_PARAM || k == LSP_SYM_TYPE_PARAM;
}

static bool lsp_buf_contains_ident(const char *buf, usize len, Str needle)
{
    if (buf == nullptr || needle.len == 0 || len < needle.len)
    {
        return false;
    }
    const char *p   = buf;
    const char *end = buf + len - needle.len;
    while (p <= end)
    {
        const char *hit = (const char *)
            memchr(p, (unsigned char)needle.ptr[0], (usize)(end - p + 1));
        if (hit == nullptr)
        {
            return false;
        }
        if (memcmp(hit, needle.ptr, needle.len) == 0)
        {
            bool left_ok = (hit == buf) ||
                           !(isalnum((unsigned char)hit[-1]) || hit[-1] == '_');
            bool right_ok = (hit + needle.len == buf + len) ||
                            !(isalnum((unsigned char)hit[needle.len]) ||
                              hit[needle.len] == '_');
            if (left_ok && right_ok)
            {
                return true;
            }
        }
        p = hit + 1;
    }
    return false;
}

static bool lsp_has_tnc_ext(const char *path)
{
    if (path == nullptr)
    {
        return false;
    }
    usize len = strlen(path);
    return len > 4 && strcmp(path + len - 4, ".tnc") == 0;
}

static char *lsp_read_disk_file(const char *path, usize *out_len)
{
    if (out_len != nullptr)
    {
        *out_len = 0;
    }
    if (path == nullptr || path[0] == '\0')
    {
        return nullptr;
    }
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0)
    {
        return nullptr;
    }
    struct stat st = {};
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        st.st_size > (off_t)(4L * 1024L * 1024L))
    {
        (void)close(fd);
        return nullptr;
    }
    usize fsz = (usize)st.st_size;
    char *buf = (char *)malloc(fsz + 1);
    if (buf == nullptr)
    {
        (void)close(fd);
        return nullptr;
    }
    usize total = 0;
    while (total < fsz)
    {
        ssize_t n = read(fd, buf + total, fsz - total);
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            free(buf);
            (void)close(fd);
            return nullptr;
        }
        if (n == 0)
        {
            break;
        }
        total += (usize)n;
    }
    (void)close(fd);
    buf[total] = '\0';
    if (out_len != nullptr)
    {
        *out_len = total;
    }
    return buf;
}

static void lsp_handle_references(
    Arena        *req_arena,
    BuildPlan    *plan,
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
        Arena  scratch    = arena_create(kb(64));
        StrMap seen       = strmap_init(&scratch);
        StrMap open_paths = strmap_init(&scratch);
        bool   first      = true;

        for (usize di = 0; di < st->count; di++)
        {
            if (st->docs[di].path != nullptr)
            {
                strmap_put_ptr(
                    &open_paths,
                    str_from_cstr(st->docs[di].path),
                    (void *)1
                );
            }
        }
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
            Str d_path =
                d->path != nullptr ? str_from_cstr(d->path) : STR_EMPTY;
            for (usize bi = 0; bi < scount; bi++)
            {
                const LspEntry *e = bucket[bi];
                if (d_path.len > 0 && !str_eq(e->path, d_path) &&
                    strmap_get_ptr(&open_paths, e->path) != nullptr)
                {
                    continue;
                }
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

        // Workspace-wide unopened disk files for non-local symbols
        if (!lsp_sym_is_local(target->kind) && target->name.len > 0 &&
            plan != nullptr)
        {
            ws_ensure_indexed(st);
            for (usize fi = 0; fi < st->ws_file_count; fi++)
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
                const WsFileEntry *wf = &st->ws_files[fi];
                if (wf->path == nullptr ||
                    !lsp_path_within_any_root(st, wf->path) ||
                    strmap_get_ptr(&open_paths, str_from_cstr(wf->path)) !=
                        nullptr)
                {
                    continue;
                }
                usize f_len = 0;
                char *buf   = lsp_read_disk_file(wf->path, &f_len);
                if (buf == nullptr)
                {
                    continue;
                }
                if (!lsp_buf_contains_ident(buf, f_len, target->name))
                {
                    free(buf);
                    continue;
                }

                Arena    tmp_arena = arena_create(mb(8));
                LspIndex tmp_idx   = { .arena = &tmp_arena };
                DiagList tmp_diags = {};
                (void)lsp_run_check_trapped(
                    &tmp_arena,
                    plan,
                    st,
                    wf->path,
                    buf,
                    &tmp_idx,
                    &tmp_diags
                );
                diag_list_free(&tmp_diags);
                lsp_worker_peek_cancel(st);
                if (st->cancel_flag != 0)
                {
                    arena_destroy(&tmp_arena);
                    free(buf);
                    arena_destroy(&scratch);
                    lsp_send_error_code(
                        req_arena,
                        id_raw,
                        -32800,
                        "Request cancelled"
                    );
                    return;
                }

                usize                  scount = 0;
                const LspEntry *const *bucket =
                    lsp_index_find_by_sym_id(&tmp_idx, target->sym_id, &scount);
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
                    Str loc_uri = lsp_cached_path_to_uri(st, &scratch, e->path);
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

                arena_destroy(&tmp_arena);
                free(buf);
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
        if (text[i] == '\r')
        {
            if (i + 1 < len && text[i + 1] == '\n')
            {
                i++;
            }
            cur_line++;
        }
        else if (text[i] == '\n')
        {
            cur_line++;
        }
        i++;
    }

    u32 cur_col = 0;
    while (i < len && text[i] != '\n' && text[i] != '\r' && cur_col < col)
    {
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
            // Only emit subdirectories that actually contain a .tnc module
            bool has_tnc = false;
            DIR *subd    = opendir(child);
            if (subd != nullptr)
            {
                struct dirent *sent = nullptr;
                while ((sent = readdir(subd)) != nullptr)
                {
                    const char *sn = sent->d_name;
                    if (sn[0] == '.')
                    {
                        continue;
                    }
                    usize sl = strlen(sn);
                    if (sl > 4 && strcmp(sn + sl - 4, ".tnc") == 0)
                    {
                        has_tnc = true;
                        break;
                    }
                    char ssub[PATH_MAX] = {};
                    int sn_n = snprintf(ssub, sizeof(ssub), "%s/%s", child, sn);
                    if (sn_n <= 0 || (usize)sn_n >= sizeof(ssub))
                    {
                        continue;
                    }
                    struct stat sst = {};
                    if (stat(ssub, &sst) == 0 && S_ISDIR(sst.st_mode))
                    {
                        DIR *sub2 = opendir(ssub);
                        if (sub2 != nullptr)
                        {
                            struct dirent *s2 = nullptr;
                            while ((s2 = readdir(sub2)) != nullptr)
                            {
                                usize sl2 = strlen(s2->d_name);
                                if (s2->d_name[0] != '.' && sl2 > 4 &&
                                    strcmp(s2->d_name + sl2 - 4, ".tnc") == 0)
                                {
                                    has_tnc = true;
                                    break;
                                }
                            }
                            (void)closedir(sub2);
                        }
                        if (has_tnc)
                        {
                            break;
                        }
                    }
                }
                (void)closedir(subd);
            }
            if (!has_tnc)
            {
                continue;
            }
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
        int n = snprintf(out, out_cap, "%s", sb_as_cstr(&c1));
        return n > 0 && (usize)n < out_cap;
    }
    StrBuilder c2 = sb_init(scratch);
    sb_append_str(&c2, base_no_ext);
    sb_append_cstr(&c2, "/mod.tnc");
    if (lsp_file_exists_reg(sb_as_cstr(&c2)))
    {
        int n = snprintf(out, out_cap, "%s", sb_as_cstr(&c2));
        return n > 0 && (usize)n < out_cap;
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
    if (realpath(root, real_root) == nullptr)
    {
        return false;
    }
    if (realpath(path, real_path) == nullptr)
    {
        // Unsaved in-memory buffer: canonicalize its parent directory instead
        const char *slash = strrchr(path, '/');
        if (slash == nullptr || slash == path)
        {
            return false;
        }
        usize dlen              = (usize)(slash - path);
        char  dir_buf[PATH_MAX] = {};
        if (dlen >= sizeof(dir_buf))
        {
            return false;
        }
        memcpy(dir_buf, path, dlen);
        dir_buf[dlen] = '\0';
        if (realpath(dir_buf, real_path) == nullptr)
        {
            return false;
        }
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

static char *lsp_canonicalize_folder(const char *path)
{
    if (path == nullptr || path[0] == '\0')
    {
        return nullptr;
    }
    char        real_buf[PATH_MAX] = {};
    const char *src_p              = path;
    if (realpath(path, real_buf) != nullptr)
    {
        src_p = real_buf;
    }
    usize len = strlen(src_p);
    while (len > 1 && src_p[len - 1] == '/')
    {
        len--;
    }
    char *copy = (char *)malloc(len + 1);
    if (copy == nullptr)
    {
        return nullptr;
    }
    memcpy(copy, src_p, len);
    copy[len] = '\0';
    return copy;
}

static bool
lsp_workspace_add_folder(LspState *st, BuildPlan *plan, const char *raw_path)
{
    char *canon = lsp_canonicalize_folder(raw_path);
    if (canon == nullptr)
    {
        return false;
    }
    for (usize i = 0; i < st->workspace_folder_count; i++)
    {
        if (strcmp(st->workspace_folders[i], canon) == 0)
        {
            free(canon);
            return false;
        }
    }
    if (st->workspace_folder_count >= st->workspace_folder_cap)
    {
        usize ncap =
            st->workspace_folder_cap == 0 ? 4 : st->workspace_folder_cap * 2;
        char **g = (char **)
            realloc((void *)st->workspace_folders, ncap * sizeof(char *));
        if (g == nullptr)
        {
            free(canon);
            return false;
        }
        st->workspace_folders    = g;
        st->workspace_folder_cap = ncap;
    }
    st->workspace_folders[st->workspace_folder_count++] = canon;
    st->workspace_root = st->workspace_folders[0];
    if (plan != nullptr)
    {
        plan->workspace_root = st->workspace_root;
    }
    return true;
}

static bool
lsp_workspace_remove_folder(LspState *st, BuildPlan *plan, const char *raw_path)
{
    char *canon = lsp_canonicalize_folder(raw_path);
    if (canon == nullptr)
    {
        return false;
    }
    bool removed = false;
    for (usize i = 0; i < st->workspace_folder_count; i++)
    {
        if (strcmp(st->workspace_folders[i], canon) == 0)
        {
            free(st->workspace_folders[i]);
            for (usize j = i + 1; j < st->workspace_folder_count; j++)
            {
                st->workspace_folders[j - 1] = st->workspace_folders[j];
            }
            st->workspace_folder_count--;
            removed = true;
            break;
        }
    }
    free(canon);
    st->workspace_root =
        (st->workspace_folder_count > 0) ? st->workspace_folders[0] : nullptr;
    if (plan != nullptr)
    {
        plan->workspace_root = st->workspace_root;
    }
    return removed;
}

static const char *
lsp_workspace_root_for_path(const LspState *st, const char *path)
{
    if (st == nullptr)
    {
        return nullptr;
    }
    const char *best     = nullptr;
    usize       best_len = 0;
    if (path != nullptr && path[0] != '\0')
    {
        for (usize i = 0; i < st->workspace_folder_count; i++)
        {
            const char *folder = st->workspace_folders[i];
            if (folder != nullptr && lsp_path_within_root(path, folder))
            {
                usize flen = strlen(folder);
                if (best == nullptr || flen > best_len)
                {
                    best     = folder;
                    best_len = flen;
                }
            }
        }
    }
    return best != nullptr ? best : st->workspace_root;
}

static bool lsp_path_within_any_root(const LspState *st, const char *path)
{
    if (st == nullptr || path == nullptr || path[0] == '\0')
    {
        return false;
    }
    if (st->workspace_folder_count > 0)
    {
        for (usize i = 0; i < st->workspace_folder_count; i++)
        {
            if (lsp_path_within_root(path, st->workspace_folders[i]))
            {
                return true;
            }
        }
        return false;
    }
    return lsp_path_within_root(path, st->workspace_root);
}

static bool lsp_dir_exists(const char *path)
{
    struct stat stbuf = {};
    return path != nullptr && path[0] != '\0' && stat(path, &stbuf) == 0 &&
           S_ISDIR(stbuf.st_mode);
}

static void
lsp_reload_project_config(LspState *st, BuildPlan *plan, const char *hint_dir)
{
    if (st == nullptr || plan == nullptr)
    {
        return;
    }
    const char *start = (hint_dir != nullptr && hint_dir[0] != '\0')
                            ? hint_dir
                            : plan->workspace_root;
    if (st->config_arena != nullptr)
    {
        arena_destroy(st->config_arena);
        free(st->config_arena);
        st->config_arena = nullptr;
    }
    plan->has_config          = false;
    plan->project_root        = nullptr;
    plan->project_config_path = nullptr;
    plan->config_deps         = nullptr;
    if (st->std_path_from_config)
    {
        plan->std_path           = nullptr;
        st->std_path_from_config = false;
    }

    if (start == nullptr || start[0] == '\0')
    {
        return;
    }

    Arena *ca = (Arena *)malloc(sizeof(Arena));
    if (ca == nullptr)
    {
        return;
    }
    *ca             = arena_create(kb(64));
    TinocConfig cfg = {};
    bool        ok  = false;
    jmp_buf     env;
    diag_trap_begin(&env, nullptr);
    if (setjmp(env) == 0 && tncc_discover_and_load(ca, start, &cfg))
    {
        ok = true;
    }
    diag_trap_end();

    if (!ok)
    {
        arena_destroy(ca);
        free(ca);
        return;
    }

    st->config_arena          = ca;
    plan->has_config          = true;
    plan->project_root        = arena_push_cstr(ca, cfg.root_dir);
    plan->project_config_path = arena_push_cstr(ca, cfg.config_path);
    plan->config_deps         = cfg.deps;
    if (!plan->fmt_style_set && cfg.has_fmt_style)
    {
        plan->fmt_style = cfg.fmt_style;
    }
    if (plan->std_path == nullptr && cfg.std_path.len > 0)
    {
        plan->std_path           = arena_push_cstr(ca, cfg.std_path);
        st->std_path_from_config = true;
    }
}

static bool lsp_name_is_safe(Str s)
{
    if (s.len == 0 || s.ptr[0] == '-' || str_eq_cstr(s, ".") ||
        str_eq_cstr(s, ".."))
    {
        return false;
    }
    for (usize i = 0; i < s.len; i++)
    {
        char c = s.ptr[i];
        if (c == '\0' || c == '/' || c == '\\')
        {
            return false;
        }
    }
    return true;
}

static bool lsp_member_rel_is_safe(Str s)
{
    if (s.len == 0 || s.ptr[0] == '/' || s.ptr[0] == '-')
    {
        return false;
    }
    usize seg_start = 0;
    for (usize i = 0; i <= s.len; i++)
    {
        if (i < s.len && (s.ptr[i] == '\0' || s.ptr[i] == '\\'))
        {
            return false;
        }
        if (i == s.len || s.ptr[i] == '/')
        {
            usize seg_len = i - seg_start;
            if (seg_len == 2 && s.ptr[seg_start] == '.' &&
                s.ptr[seg_start + 1] == '.')
            {
                return false;
            }
            seg_start = i + 1;
        }
    }
    return true;
}

static bool lsp_resolve_dep_root(
    Arena         *scratch,
    const char    *config_root,
    const TnccDep *dep,
    char          *out_dir,
    usize          out_cap
)
{
    if (dep == nullptr || !lsp_name_is_safe(dep->name))
    {
        return false;
    }
    const char *croot =
        (config_root != nullptr && config_root[0] != '\0') ? config_root : ".";
    if (dep->path.len > 0)
    {
        int n = 0;
        if (dep->path.ptr[0] == '/')
        {
            n = snprintf(out_dir, out_cap, STR_FMT, STR_ARG(dep->path));
        }
        else
        {
            n = snprintf(
                out_dir,
                out_cap,
                "%s/" STR_FMT,
                croot,
                STR_ARG(dep->path)
            );
        }
        return n > 0 && (usize)n < out_cap && lsp_dir_exists(out_dir);
    }
    if (dep->git.len > 0)
    {
        int n = snprintf(
            out_dir,
            out_cap,
            "%s/.tinoc/pkgs/" STR_FMT,
            croot,
            STR_ARG(dep->name)
        );
        return n > 0 && (usize)n < out_cap && lsp_dir_exists(out_dir) &&
               lsp_path_within_root(out_dir, croot);
    }
    if (dep->workspace && config_root != nullptr && config_root[0] != '\0')
    {
        char parent[PATH_MAX] = {};
        lsp_doc_dir(config_root, parent, sizeof(parent));
        TinocConfig ws_cfg = {};
        jmp_buf     env;
        bool        ws_ok = false;
        diag_trap_begin(&env, nullptr);
        if (setjmp(env) == 0 &&
            tncc_discover_and_load(scratch, parent, &ws_cfg) &&
            ws_cfg.kind == TNCC_KIND_WORKSPACE)
        {
            ws_ok = true;
        }
        diag_trap_end();
        if (ws_ok)
        {
            char ws_root_c[PATH_MAX] = {};
            int  wn                  = snprintf(
                ws_root_c,
                sizeof(ws_root_c),
                STR_FMT,
                STR_ARG(ws_cfg.root_dir)
            );
            if (wn <= 0 || (usize)wn >= sizeof(ws_root_c))
            {
                return false;
            }
            for (usize i = 0; i < ws_cfg.workspace_members.len; i++)
            {
                Str m = ws_cfg.workspace_members.items[i];
                if (!lsp_member_rel_is_safe(m))
                {
                    continue;
                }
                char mdir[PATH_MAX] = {};
                char mcfg[PATH_MAX] = {};
                int  mn             = snprintf(
                    mdir,
                    sizeof(mdir),
                    STR_FMT "/" STR_FMT,
                    STR_ARG(ws_cfg.root_dir),
                    STR_ARG(m)
                );
                if (mn <= 0 || (usize)mn >= sizeof(mdir) ||
                    !lsp_path_within_root(mdir, ws_root_c))
                {
                    continue;
                }
                int cn = snprintf(mcfg, sizeof(mcfg), "%s/tinoc.tncc", mdir);
                if (cn <= 0 || (usize)cn >= sizeof(mcfg))
                {
                    continue;
                }
                TinocConfig member_cfg = {};
                bool        mok        = false;
                diag_trap_begin(&env, nullptr);
                if (setjmp(env) == 0 &&
                    tncc_load_file(scratch, mcfg, &member_cfg) &&
                    str_eq(member_cfg.name, dep->name))
                {
                    mok = true;
                }
                diag_trap_end();
                if (mok)
                {
                    int on = snprintf(out_dir, out_cap, "%s", mdir);
                    return on > 0 && (usize)on < out_cap &&
                           lsp_dir_exists(out_dir) &&
                           lsp_path_within_root(out_dir, ws_root_c);
                }
            }
        }
    }
    return false;
}

static void lsp_collect_doc_deps(
    Arena           *scratch,
    const BuildPlan *plan,
    const char      *doc_dir,
    const char     **out_config_root,
    const TnccDep  **out_deps
)
{
    *out_config_root = (plan != nullptr) ? plan->project_root : nullptr;
    *out_deps        = (plan != nullptr) ? plan->config_deps : nullptr;

    if (doc_dir == nullptr || doc_dir[0] == '\0')
    {
        return;
    }
    char found_root[PATH_MAX] = {};
    if (tncc_find_root(doc_dir, found_root, sizeof(found_root)) &&
        (*out_config_root == nullptr ||
         strcmp(found_root, *out_config_root) != 0))
    {
        TinocConfig dcfg = {};
        jmp_buf     env;
        diag_trap_begin(&env, nullptr);
        if (setjmp(env) == 0 && tncc_discover_and_load(scratch, doc_dir, &dcfg))
        {
            *out_config_root = arena_push_cstr(scratch, dcfg.root_dir);
            *out_deps        = dcfg.deps;
        }
        diag_trap_end();
    }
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
    const char      *ws_root,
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

    const char    *cfg_root = nullptr;
    const TnccDep *deps     = nullptr;
    lsp_collect_doc_deps(scratch, plan, doc_dir, &cfg_root, &deps);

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
                sb_append_char(
                    &b,
                    (char)(rest.ptr[i] == '.' ? '/' : rest.ptr[i])
                );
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
            (ws_root != nullptr && ws_root[0] != '\0')
                ? ws_root
                : ((cfg_root != nullptr && cfg_root[0] != '\0') ? cfg_root
                                                                : doc_dir);
        return boundary != nullptr && boundary[0] != '\0' &&
               lsp_path_within_root(out, boundary);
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
                int n = snprintf(out, out_cap, "%s", sb_as_cstr(&b));
                return n > 0 && (usize)n < out_cap &&
                       lsp_path_within_root(out, std_path);
            }
            return false;
        }
        Str        sub = str_drop(mod_spec, 4);
        StrBuilder b   = sb_init(scratch);
        sb_append_cstr(&b, std_path);
        sb_append_char(&b, '/');
        for (usize i = 0; i < sub.len; i++)
        {
            sb_append_char(&b, (char)(sub.ptr[i] == '.' ? '/' : sub.ptr[i]));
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

    if (str_eq_cstr(mod_spec, "pkg") ||
        str_starts_with(mod_spec, STR_LIT("pkg.")))
    {
        const char *pkg_base =
            (cfg_root != nullptr && cfg_root[0] != '\0')
                ? cfg_root
                : ((ws_root != nullptr && ws_root[0] != '\0') ? ws_root
                                                              : doc_dir);
        if (pkg_base == nullptr || pkg_base[0] == '\0')
        {
            return false;
        }
        if (str_eq_cstr(mod_spec, "pkg"))
        {
            StrBuilder b = sb_init(scratch);
            sb_append_fmt(&b, "%s/mod.tnc", pkg_base);
            if (lsp_file_exists_reg(sb_as_cstr(&b)))
            {
                int n = snprintf(out, out_cap, "%s", sb_as_cstr(&b));
                return n > 0 && (usize)n < out_cap &&
                       lsp_path_within_root(out, pkg_base);
            }
            StrBuilder b2 = sb_init(scratch);
            sb_append_fmt(&b2, "%s/src/mod.tnc", pkg_base);
            if (lsp_file_exists_reg(sb_as_cstr(&b2)))
            {
                int n = snprintf(out, out_cap, "%s", sb_as_cstr(&b2));
                return n > 0 && (usize)n < out_cap &&
                       lsp_path_within_root(out, pkg_base);
            }
        }
        else
        {
            Str        sub = str_drop(mod_spec, 4);
            StrBuilder b   = sb_init(scratch);
            sb_append_cstr(&b, pkg_base);
            sb_append_char(&b, '/');
            for (usize i = 0; i < sub.len; i++)
            {
                sb_append_char(
                    &b,
                    (char)(sub.ptr[i] == '.' ? '/' : sub.ptr[i])
                );
            }
            if (lsp_try_resolve_mod_file_base(
                    scratch,
                    sb_as_str(&b),
                    out,
                    out_cap
                ))
            {
                return lsp_path_within_root(out, pkg_base);
            }
            StrBuilder b2 = sb_init(scratch);
            sb_append_fmt(&b2, "%s/src/", pkg_base);
            for (usize i = 0; i < sub.len; i++)
            {
                sb_append_char(
                    &b2,
                    (char)(sub.ptr[i] == '.' ? '/' : sub.ptr[i])
                );
            }
            if (lsp_try_resolve_mod_file_base(
                    scratch,
                    sb_as_str(&b2),
                    out,
                    out_cap
                ))
            {
                return lsp_path_within_root(out, pkg_base);
            }
        }
    }

    // Check tinoc.tncc package dependencies (`import dep;` / `import dep.sub;`)
    if (deps != nullptr)
    {
        usize dot_pos = 0;
        while (dot_pos < mod_spec.len && mod_spec.ptr[dot_pos] != '.')
        {
            dot_pos++;
        }
        Str first_seg = str_take(mod_spec, dot_pos);
        Str rest_seg  = (dot_pos < mod_spec.len)
                            ? str_drop(mod_spec, dot_pos + 1)
                            : STR_EMPTY;

        for (const TnccDep *d = deps; d != nullptr; d = d->next)
        {
            if (!str_eq(d->name, first_seg))
            {
                continue;
            }
            char dep_root[PATH_MAX] = {};
            if (!lsp_resolve_dep_root(
                    scratch,
                    cfg_root,
                    d,
                    dep_root,
                    sizeof(dep_root)
                ))
            {
                continue;
            }
            const char *dep_bases[2] = {};
            StrBuilder  dsb          = sb_init(scratch);
            sb_append_fmt(&dsb, "%s/src", dep_root);
            dep_bases[0] = sb_to_cstr(&dsb, scratch);
            dep_bases[1] = dep_root;
            for (usize bi = 0; bi < 2; bi++)
            {
                if (rest_seg.len == 0)
                {
                    StrBuilder mb = sb_init(scratch);
                    sb_append_fmt(&mb, "%s/mod.tnc", dep_bases[bi]);
                    if (lsp_file_exists_reg(sb_as_cstr(&mb)))
                    {
                        int n = snprintf(out, out_cap, "%s", sb_as_cstr(&mb));
                        return n > 0 && (usize)n < out_cap &&
                               lsp_path_within_root(out, dep_root);
                    }
                    StrBuilder lb = sb_init(scratch);
                    sb_append_fmt(
                        &lb,
                        "%s/" STR_FMT ".tnc",
                        dep_bases[bi],
                        STR_ARG(first_seg)
                    );
                    if (lsp_file_exists_reg(sb_as_cstr(&lb)))
                    {
                        int n = snprintf(out, out_cap, "%s", sb_as_cstr(&lb));
                        return n > 0 && (usize)n < out_cap &&
                               lsp_path_within_root(out, dep_root);
                    }
                }
                else
                {
                    StrBuilder b = sb_init(scratch);
                    sb_append_cstr(&b, dep_bases[bi]);
                    sb_append_char(&b, '/');
                    for (usize i = 0; i < rest_seg.len; i++)
                    {
                        sb_append_char(
                            &b,
                            (char)(rest_seg.ptr[i] == '.' ? '/'
                                                          : rest_seg.ptr[i])
                        );
                    }
                    if (lsp_try_resolve_mod_file_base(
                            scratch,
                            sb_as_str(&b),
                            out,
                            out_cap
                        ) &&
                        lsp_path_within_root(out, dep_root))
                    {
                        return true;
                    }
                }
            }
        }
    }

    const char *roots[5] = { doc_dir, nullptr, nullptr, nullptr, nullptr };
    usize       rcount   = 1;
    if (cfg_root != nullptr && cfg_root[0] != '\0')
    {
        roots[rcount++] = cfg_root;
        StrBuilder srb  = sb_init(scratch);
        sb_append_fmt(&srb, "%s/src", cfg_root);
        roots[rcount++] = sb_to_cstr(&srb, scratch);
    }
    if (ws_root != nullptr && ws_root[0] != '\0' &&
        (cfg_root == nullptr || strcmp(ws_root, cfg_root) != 0))
    {
        roots[rcount++] = ws_root;
        StrBuilder srb  = sb_init(scratch);
        sb_append_fmt(&srb, "%s/src", ws_root);
        roots[rcount++] = sb_to_cstr(&srb, scratch);
    }

    for (usize r = 0; r < rcount; r++)
    {
        StrBuilder b = sb_init(scratch);
        sb_append_cstr(&b, roots[r]);
        sb_append_char(&b, '/');
        for (usize i = 0; i < mod_spec.len; i++)
        {
            sb_append_char(
                &b,
                (char)(mod_spec.ptr[i] == '.' ? '/' : mod_spec.ptr[i])
            );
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
    StrMap       *visited,
    bool         *first,
    const LspDoc *doc,
    const char   *workspace_root,
    const char   *target_file,
    Str           prefix,
    int           depth
)
{
    if (depth > 24 || target_file == nullptr)
    {
        return;
    }
    char        real[PATH_MAX] = {};
    const char *canon =
        realpath(target_file, real) != nullptr ? real : target_file;
    Str canon_str = str_from_cstr(canon);
    if (visited != nullptr)
    {
        if (strmap_get_ptr(visited, canon_str) != nullptr)
        {
            return;
        }
        strmap_put_ptr(visited, arena_push_str(scratch, canon_str), (void *)1);
    }
    Str doc_path = (doc != nullptr && doc->path != nullptr)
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
                    e->kind == LSP_SYM_FIELD ||
                    e->kind == LSP_SYM_ENUM_VARIANT || e->is_assoc)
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
            if (!str_eq(imp->importer_path, canon_str))
            {
                continue;
            }
            bool vis_ok = imp->is_pub;
            if (!vis_ok && imp->is_pkg && workspace_root != nullptr &&
                workspace_root[0] != '\0')
            {
                vis_ok = doc != nullptr && doc->path != nullptr &&
                         lsp_path_within_root(canon, workspace_root) &&
                         lsp_path_within_root(doc->path, workspace_root) &&
                         strstr(canon, "/.tinoc/") == nullptr;
            }
            if (!vis_ok)
            {
                continue;
            }
            if (imp->kind == IMP_NAMESPACE)
            {
                if (!str_starts_with_ci(imp->alias, prefix) ||
                    strmap_get_ptr(seen, imp->alias) != nullptr)
                {
                    continue;
                }
                strmap_put_ptr(seen, imp->alias, (void *)1);
                emit_completion_item_doc(
                    sb,
                    first,
                    imp->alias,
                    9,
                    STR_LIT("module"),
                    imp->doc
                );
            }
            else if (imp->kind == IMP_SELECTIVE && imp->alias.len > 0)
            {
                if (!str_starts_with_ci(imp->alias, prefix) ||
                    strmap_get_ptr(seen, imp->alias) != nullptr)
                {
                    continue;
                }
                const LspFileIndex *tfi =
                    lsp_index_find_file(&doc->index, imp->target_path);
                if (tfi != nullptr)
                {
                    for (usize ti = 0; ti < tfi->count; ti++)
                    {
                        const LspEntry *te = tfi->entries[ti];
                        if (te->is_def && te->owner.len == 0 &&
                            str_eq(te->name, imp->orig_name))
                        {
                            strmap_put_ptr(seen, imp->alias, (void *)1);
                            emit_completion_item_doc(
                                sb,
                                first,
                                imp->alias,
                                lsp_completion_kind(te->kind),
                                te->hover,
                                te->doc
                            );
                            break;
                        }
                    }
                }
            }
            else if (imp->kind == IMP_GLOB && imp->target_path.len > 0)
            {
                const LspFileIndex *tfi =
                    lsp_index_find_file(&doc->index, imp->target_path);
                if (tfi != nullptr)
                {
                    for (usize ti = 0; ti < tfi->count; ti++)
                    {
                        const LspEntry *te = tfi->entries[ti];
                        if (!te->is_def || te->owner.len > 0 || !te->is_pub)
                        {
                            continue;
                        }
                        if (te->kind == LSP_SYM_VAR ||
                            te->kind == LSP_SYM_PARAM ||
                            te->kind == LSP_SYM_FIELD ||
                            te->kind == LSP_SYM_ENUM_VARIANT)
                        {
                            continue;
                        }
                        if (!str_starts_with_ci(te->name, prefix) ||
                            strmap_get_ptr(seen, te->name) != nullptr)
                        {
                            continue;
                        }
                        strmap_put_ptr(seen, te->name, (void *)1);
                        emit_completion_item_doc(
                            sb,
                            first,
                            te->name,
                            lsp_completion_kind(te->kind),
                            te->hover,
                            te->doc
                        );
                    }
                }
            }
        }
    }

    if (emitted_from_idx)
    {
        return;
    }

    // Fast disk scan for `pub` top-level declarations in unopened/unindexed
    // file
    usize nread = 0;
    char *buf   = lsp_read_disk_file(canon, &nread);
    if (buf == nullptr)
    {
        return;
    }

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
        char next = (char)((i + 1 < nread) ? buf[i + 1] : '\0');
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
                // Skip associated procs `pub proc Type.foo(...)` so `Type` is
                // not emitted as a top-level proc
                usize after = i + 1;
                while (after < nread &&
                       (buf[after] == ' ' || buf[after] == '\t'))
                {
                    after++;
                }
                if (pending_kind == LSP_SYM_PROC && after < nread &&
                    (buf[after] == '.' || buf[after] == '('))
                {
                    // Check if `(` is generic owner `Type($T).foo`
                    if (buf[after] == '.')
                    {
                        continue;
                    }
                    if (buf[after] == '(' && isupper((unsigned char)tok.ptr[0]))
                    {
                        usize k = after + 1;
                        int   d = 1;
                        while (k < nread && d > 0)
                        {
                            if (buf[k] == '(')
                            {
                                d++;
                            }
                            else if (buf[k] == ')')
                            {
                                d--;
                            }
                            k++;
                        }
                        while (k < nread && (buf[k] == ' ' || buf[k] == '\t'))
                        {
                            k++;
                        }
                        if (k < nread && buf[k] == '.')
                        {
                            continue;
                        }
                    }
                }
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
            else if (str_eq_cstr(tok, "pub") ||
                     (str_eq_cstr(tok, "pkg") && workspace_root != nullptr &&
                      workspace_root[0] != '\0' && doc != nullptr &&
                      doc->path != nullptr &&
                      lsp_path_within_root(canon, workspace_root) &&
                      lsp_path_within_root(doc->path, workspace_root) &&
                      strstr(canon, "/.tinoc/") == nullptr))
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
                else if (str_eq_cstr(tok, "import"))
                {
                    saw_pub = false;
                    // Parse `pub import mod_path [: item [as alias], ... | : *
                    // | as alias];`
                    usize p = i + 1;
                    while (p < nread && (buf[p] == ' ' || buf[p] == '\t'))
                    {
                        p++;
                    }
                    usize mstart = p;
                    while (p < nread &&
                           (is_ident_char(buf[p]) || buf[p] == '.'))
                    {
                        p++;
                    }
                    Str mod_ref = str_from_parts(buf + mstart, p - mstart);
                    while (p < nread && (buf[p] == ' ' || buf[p] == '\t'))
                    {
                        p++;
                    }
                    if (mod_ref.len > 0 && p < nread && buf[p] == ':')
                    {
                        p++;
                        while (p < nread && buf[p] != ';')
                        {
                            while (p < nread &&
                                   (buf[p] == ' ' || buf[p] == '\t' ||
                                    buf[p] == '\r' || buf[p] == '\n' ||
                                    buf[p] == ','))
                            {
                                p++;
                            }
                            if (p >= nread || buf[p] == ';')
                            {
                                break;
                            }
                            if (buf[p] == '*')
                            {
                                p++;
                                // Glob re-export: resolve relative to canon's
                                // dir
                                const char *sl = strrchr(canon, '/');
                                if (sl != nullptr)
                                {
                                    usize dlen           = (usize)(sl - canon);
                                    char  mdir[PATH_MAX] = {};
                                    char  tbuf[PATH_MAX] = {};
                                    if (dlen < sizeof(mdir) &&
                                        mod_ref.len > 0 &&
                                        mod_ref.len < PATH_MAX &&
                                        !lsp_mod_has_unsafe_chars(mod_ref))
                                    {
                                        memcpy(mdir, canon, dlen);
                                        mdir[dlen] = '\0';
                                        // Replace dots with '/'
                                        char mrel[PATH_MAX] = {};
                                        for (usize mi = 0; mi < mod_ref.len;
                                             mi++)
                                        {
                                            mrel[mi] =
                                                (char)(mod_ref.ptr[mi] == '.'
                                                           ? '/'
                                                           : mod_ref.ptr[mi]);
                                        }
                                        mrel[mod_ref.len] = '\0';
                                        int tn            = snprintf(
                                            tbuf,
                                            sizeof(tbuf),
                                            "%s/%s.tnc",
                                            mdir,
                                            mrel
                                        );
                                        bool has_tbuf =
                                            tn > 0 &&
                                            (usize)tn < sizeof(tbuf) &&
                                            access(tbuf, F_OK) == 0;
                                        if (!has_tbuf)
                                        {
                                            tn = snprintf(
                                                tbuf,
                                                sizeof(tbuf),
                                                "%s/%s/mod.tnc",
                                                mdir,
                                                mrel
                                            );
                                            has_tbuf =
                                                tn > 0 &&
                                                (usize)tn < sizeof(tbuf) &&
                                                access(tbuf, F_OK) == 0;
                                        }
                                        const char *check_root =
                                            (workspace_root != nullptr &&
                                             workspace_root[0] != '\0' &&
                                             lsp_path_within_root(
                                                 canon,
                                                 workspace_root
                                             ))
                                                ? workspace_root
                                                : mdir;
                                        if (has_tbuf &&
                                            strcmp(tbuf, canon) != 0 &&
                                            lsp_path_within_root(
                                                tbuf,
                                                check_root
                                            ))
                                        {
                                            lsp_emit_module_pub_exports(
                                                sb,
                                                scratch,
                                                seen,
                                                visited,
                                                first,
                                                doc,
                                                workspace_root,
                                                tbuf,
                                                prefix,
                                                depth + 1
                                            );
                                        }
                                    }
                                }
                                continue;
                            }
                            usize is0 = p;
                            while (p < nread && is_ident_char(buf[p]))
                            {
                                p++;
                            }
                            if (p == is0)
                            {
                                p++;
                                continue;
                            }
                            Str iname = str_from_parts(buf + is0, p - is0);
                            while (p < nread &&
                                   (buf[p] == ' ' || buf[p] == '\t'))
                            {
                                p++;
                            }
                            // Check `as alias`
                            if (p + 2 < nread && buf[p] == 'a' &&
                                buf[p + 1] == 's' &&
                                (buf[p + 2] == ' ' || buf[p + 2] == '\t'))
                            {
                                p += 2;
                                while (p < nread &&
                                       (buf[p] == ' ' || buf[p] == '\t'))
                                {
                                    p++;
                                }
                                usize as0 = p;
                                while (p < nread && is_ident_char(buf[p]))
                                {
                                    p++;
                                }
                                if (p > as0)
                                {
                                    iname = str_from_parts(buf + as0, p - as0);
                                }
                            }
                            u32 item_kind = 6;
                            if (str_eq_cstr(iname, "self"))
                            {
                                // Extract last segment of mod_ref
                                usize last_d = 0;
                                for (usize mi = 0; mi < mod_ref.len; mi++)
                                {
                                    if (mod_ref.ptr[mi] == '.')
                                    {
                                        last_d = mi + 1;
                                    }
                                }
                                iname     = str_drop(mod_ref, last_d);
                                item_kind = 9;
                            }
                            if (iname.len > 0 &&
                                str_starts_with_ci(iname, prefix) &&
                                strmap_get_ptr(seen, iname) == nullptr)
                            {
                                Str dup = arena_push_str(scratch, iname);
                                strmap_put_ptr(seen, dup, (void *)1);
                                emit_completion_item(
                                    sb,
                                    first,
                                    dup,
                                    item_kind,
                                    STR_EMPTY
                                );
                            }
                        }
                    }
                    else if (mod_ref.len > 0)
                    {
                        // Namespace re-export `pub import mod;` or `pub import
                        // mod as alias;`
                        Str ns_name = mod_ref;
                        for (usize mi = mod_ref.len; mi > 0; mi--)
                        {
                            if (mod_ref.ptr[mi - 1] == '.')
                            {
                                ns_name = str_from_parts(
                                    mod_ref.ptr + mi,
                                    mod_ref.len - mi
                                );
                                break;
                            }
                        }
                        if (p + 2 < nread && buf[p] == 'a' &&
                            buf[p + 1] == 's' &&
                            (buf[p + 2] == ' ' || buf[p + 2] == '\t'))
                        {
                            p += 2;
                            while (p < nread &&
                                   (buf[p] == ' ' || buf[p] == '\t'))
                            {
                                p++;
                            }
                            usize as0 = p;
                            while (p < nread && is_ident_char(buf[p]))
                            {
                                p++;
                            }
                            if (p > as0)
                            {
                                ns_name = str_from_parts(buf + as0, p - as0);
                            }
                        }
                        while (p < nread && buf[p] != ';')
                        {
                            p++;
                        }
                        if (ns_name.len > 0 &&
                            str_starts_with_ci(ns_name, prefix) &&
                            strmap_get_ptr(seen, ns_name) == nullptr)
                        {
                            Str dup = arena_push_str(scratch, ns_name);
                            strmap_put_ptr(seen, dup, (void *)1);
                            emit_completion_item(sb, first, dup, 9, STR_EMPTY);
                        }
                    }
                    i = (p < nread) ? p : nread - 1;
                }
                else if (!str_eq_cstr(tok, "extern"))
                {
                    saw_pub = false;
                }
            }
        }
        else if (ch == ';' ||
                 (ch == '(' && want_ident && pending_kind == LSP_SYM_PROC))
        {
            // Receiver proc `pub proc (self: &T) foo()` or stmt end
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
    const LspState  *st,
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
            // If `{ ... }` was already closed before cursor, not inside group
            for (const char *q = lbrace + 1; q < end; q++)
            {
                if (*q == '}')
                {
                    return false;
                }
            }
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
    const char *ws_root =
        (st != nullptr) ? lsp_workspace_root_for_path(st, doc->path)
                        : (plan != nullptr ? plan->workspace_root : nullptr);
    const char    *cfg_root = nullptr;
    const TnccDep *deps     = nullptr;
    lsp_collect_doc_deps(&scratch, plan, doc_dir, &cfg_root, &deps);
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
                if (group_base.len == 0 ||
                    group_base.ptr[group_base.len - 1] != '.')
                {
                    sb_append_char(&fb, '.');
                }
                sb_append_str(&fb, mod_part);
            }
            full_mod = sb_as_str(&fb);
        }

        const char *sym_start = end;
        while (sym_start > colon + 1 && is_ident_char(sym_start[-1]))
        {
            sym_start--;
        }
        // If immediately preceded by `as `, user is naming a local alias -> no
        // exports
        {
            const char *b = sym_start;
            while (b > colon + 1 && (b[-1] == ' ' || b[-1] == '\t'))
            {
                b--;
            }
            if (b - (colon + 1) >= 2 && memcmp(b - 2, "as", 2) == 0 &&
                (b - 2 == colon + 1 || !is_ident_char(b[-3])))
            {
                arena_destroy(&scratch);
                return true;
            }
        }
        // Pre-mark already-listed selective symbols in `seen` to avoid
        // duplicates
        {
            const char *q = colon + 1;
            while (q < sym_start)
            {
                while (q < sym_start && (*q == ' ' || *q == '\t' || *q == ',' ||
                                         *q == '\n' || *q == '\r'))
                {
                    q++;
                }
                const char *id0 = q;
                while (q < sym_start && is_ident_char(*q))
                {
                    q++;
                }
                if (q > id0)
                {
                    Str prev_sym = str_from_parts(id0, (usize)(q - id0));
                    if (!str_eq_cstr(prev_sym, "as"))
                    {
                        strmap_put_ptr(&seen, prev_sym, (void *)1);
                    }
                }
                while (q < sym_start && *q != ',')
                {
                    q++;
                }
            }
        }

        Str sym_prefix = str_from_parts(sym_start, (usize)(end - sym_start));

        char target_file[PATH_MAX] = {};
        if (lsp_resolve_mod_path_to_file(
                &scratch,
                plan,
                ws_root,
                doc_dir,
                std_path,
                full_mod,
                target_file,
                sizeof(target_file)
            ))
        {
            StrMap visited = strmap_init(&scratch);
            lsp_emit_module_pub_exports(
                sb,
                &scratch,
                &seen,
                &visited,
                first,
                doc,
                ws_root,
                target_file,
                sym_prefix,
                0
            );
            if (str_starts_with_ci(STR_LIT("self"), sym_prefix) &&
                strmap_get_ptr(&seen, STR_LIT("self")) == nullptr)
            {
                strmap_put_ptr(&seen, STR_LIT("self"), (void *)1);
                emit_completion_item(
                    sb,
                    first,
                    STR_LIT("self"),
                    14,
                    STR_LIT("module namespace")
                );
            }
        }
        arena_destroy(&scratch);
        return true;
    }

    // If user typed `import foo as |`, return empty import completion (don't
    // fall through)
    for (const char *q = p; q < end; q++)
    {
        if (*q == ' ' || *q == '\t')
        {
            const char *r = q;
            while (r < end && (*r == ' ' || *r == '\t'))
            {
                r++;
            }
            if (end - r >= 2 && memcmp(r, "as", 2) == 0 &&
                (end - r == 2 || r[2] == ' ' || r[2] == '\t'))
            {
                arena_destroy(&scratch);
                return true;
            }
            arena_destroy(&scratch);
            return false;
        }
        if (*q == ';' || *q == '/' || *q == '\\')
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
        if (group_base.len == 0 || group_base.ptr[group_base.len - 1] != '.')
        {
            sb_append_char(&fb, '.');
        }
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
                sb_append_char(
                    &dir_sb,
                    (char)(sub.ptr[i] == '.' ? '/' : sub.ptr[i])
                );
            }
        }
        const char *boundary =
            (ws_root != nullptr && ws_root[0] != '\0')
                ? ws_root
                : ((cfg_root != nullptr && cfg_root[0] != '\0') ? cfg_root
                                                                : doc_dir);
        const char *target_dir = sb_as_cstr(&dir_sb);
        if (boundary != nullptr && boundary[0] != '\0' &&
            lsp_path_within_root(target_dir, boundary))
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
                        (char)(sub.ptr[i] == '.' ? '/' : sub.ptr[i])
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
    else if (str_starts_with(imp_part, STR_LIT("pkg.")))
    {
        const char *pkg_base =
            (cfg_root != nullptr && cfg_root[0] != '\0')
                ? cfg_root
                : ((ws_root != nullptr && ws_root[0] != '\0') ? ws_root
                                                              : doc_dir);
        if (pkg_base != nullptr && pkg_base[0] != '\0')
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
            sb_append_cstr(&dir_sb, pkg_base);
            if (sub.len > 0)
            {
                sb_append_char(&dir_sb, '/');
                for (usize i = 0; i < sub.len; i++)
                {
                    sb_append_char(
                        &dir_sb,
                        (char)(sub.ptr[i] == '.' ? '/' : sub.ptr[i])
                    );
                }
            }
            const char *target_dir = sb_as_cstr(&dir_sb);
            if (lsp_path_within_root(target_dir, pkg_base))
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
            StrBuilder src_sb = sb_init(&scratch);
            sb_append_fmt(&src_sb, "%s/src", pkg_base);
            if (sub.len > 0)
            {
                sb_append_char(&src_sb, '/');
                for (usize i = 0; i < sub.len; i++)
                {
                    sb_append_char(
                        &src_sb,
                        (char)(sub.ptr[i] == '.' ? '/' : sub.ptr[i])
                    );
                }
            }
            const char *src_dir = sb_as_cstr(&src_sb);
            if (lsp_path_within_root(src_dir, pkg_base))
            {
                lsp_emit_dir_modules(
                    sb,
                    &scratch,
                    &seen,
                    first,
                    src_dir,
                    doc->path,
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
            if (str_starts_with_ci(STR_LIT("pkg"), imp_part) &&
                strmap_get_ptr(&seen, STR_LIT("pkg")) == nullptr)
            {
                strmap_put_ptr(&seen, STR_LIT("pkg"), (void *)1);
                emit_completion_item(
                    sb,
                    first,
                    STR_LIT("pkg"),
                    9,
                    STR_LIT("current package root")
                );
            }
            // Emit tinoc.tncc package dependencies (`tinoc pkg add ...`)
            for (const TnccDep *d = deps; d != nullptr; d = d->next)
            {
                if (d->name.len == 0 ||
                    !str_starts_with_ci(d->name, imp_part) ||
                    strmap_get_ptr(&seen, d->name) != nullptr)
                {
                    continue;
                }
                char dep_root[PATH_MAX] = {};
                if (!lsp_resolve_dep_root(
                        &scratch,
                        cfg_root,
                        d,
                        dep_root,
                        sizeof(dep_root)
                    ))
                {
                    continue;
                }
                Str dname = arena_push_str(&scratch, d->name);
                strmap_put_ptr(&seen, dname, (void *)1);
                emit_completion_item(sb, first, dname, 9, STR_LIT("package"));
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
            const char *scan_roots[4] = {};
            usize       scount        = 0;
            if (cfg_root != nullptr && cfg_root[0] != '\0')
            {
                scan_roots[scount++] = cfg_root;
                StrBuilder srb       = sb_init(&scratch);
                sb_append_fmt(&srb, "%s/src", cfg_root);
                scan_roots[scount++] = sb_to_cstr(&srb, &scratch);
            }
            if (ws_root != nullptr && ws_root[0] != '\0' &&
                (cfg_root == nullptr || strcmp(ws_root, cfg_root) != 0))
            {
                scan_roots[scount++] = ws_root;
                StrBuilder srb       = sb_init(&scratch);
                sb_append_fmt(&srb, "%s/src", ws_root);
                scan_roots[scount++] = sb_to_cstr(&srb, &scratch);
            }
            for (usize ri = 0; ri < scount; ri++)
            {
                if (strcmp(scan_roots[ri], doc_dir) != 0)
                {
                    lsp_emit_dir_modules(
                        sb,
                        &scratch,
                        &seen,
                        first,
                        scan_roots[ri],
                        doc->path,
                        imp_part
                    );
                }
            }
        }
        else
        {
            Str sub    = str_take(imp_part, (usize)last_dt);
            Str prefix = str_drop(imp_part, (usize)last_dt + 1);

            // Check if the first segment is a tinoc.tncc package dependency
            usize first_dt = 0;
            while (first_dt < sub.len && sub.ptr[first_dt] != '.')
            {
                first_dt++;
            }
            Str first_seg = str_take(sub, first_dt);
            Str dep_sub =
                (first_dt < sub.len) ? str_drop(sub, first_dt + 1) : STR_EMPTY;
            for (const TnccDep *d = deps; d != nullptr; d = d->next)
            {
                if (!str_eq(d->name, first_seg))
                {
                    continue;
                }
                char dep_root[PATH_MAX] = {};
                if (!lsp_resolve_dep_root(
                        &scratch,
                        cfg_root,
                        d,
                        dep_root,
                        sizeof(dep_root)
                    ))
                {
                    continue;
                }
                const char *dep_bases[2] = {};
                StrBuilder  dsb          = sb_init(&scratch);
                sb_append_fmt(&dsb, "%s/src", dep_root);
                dep_bases[0] = sb_to_cstr(&dsb, &scratch);
                dep_bases[1] = dep_root;
                for (usize bi = 0; bi < 2; bi++)
                {
                    StrBuilder db = sb_init(&scratch);
                    sb_append_cstr(&db, dep_bases[bi]);
                    if (dep_sub.len > 0)
                    {
                        sb_append_char(&db, '/');
                        for (usize i = 0; i < dep_sub.len; i++)
                        {
                            sb_append_char(
                                &db,
                                (char)(dep_sub.ptr[i] == '.' ? '/'
                                                             : dep_sub.ptr[i])
                            );
                        }
                    }
                    const char *dep_dir = sb_as_cstr(&db);
                    if (lsp_path_within_root(dep_dir, dep_root))
                    {
                        lsp_emit_dir_modules(
                            sb,
                            &scratch,
                            &seen,
                            first,
                            dep_dir,
                            nullptr,
                            prefix
                        );
                    }
                }
            }

            const char *scan_roots[5] = { doc_dir,
                                          nullptr,
                                          nullptr,
                                          nullptr,
                                          nullptr };
            usize       scount        = 1;
            if (cfg_root != nullptr && cfg_root[0] != '\0')
            {
                scan_roots[scount++] = cfg_root;
                StrBuilder srb       = sb_init(&scratch);
                sb_append_fmt(&srb, "%s/src", cfg_root);
                scan_roots[scount++] = sb_to_cstr(&srb, &scratch);
            }
            if (ws_root != nullptr && ws_root[0] != '\0' &&
                (cfg_root == nullptr || strcmp(ws_root, cfg_root) != 0))
            {
                scan_roots[scount++] = ws_root;
                StrBuilder srb       = sb_init(&scratch);
                sb_append_fmt(&srb, "%s/src", ws_root);
                scan_roots[scount++] = sb_to_cstr(&srb, &scratch);
            }
            for (usize ri = 0; ri < scount; ri++)
            {
                StrBuilder wb = sb_init(&scratch);
                sb_append_cstr(&wb, scan_roots[ri]);
                sb_append_char(&wb, '/');
                for (usize i = 0; i < sub.len; i++)
                {
                    sb_append_char(
                        &wb,
                        (char)(sub.ptr[i] == '.' ? '/' : sub.ptr[i])
                    );
                }
                const char *sub_dir = sb_as_cstr(&wb);
                if (lsp_path_within_root(sub_dir, scan_roots[ri]))
                {
                    lsp_emit_dir_modules(
                        sb,
                        &scratch,
                        &seen,
                        first,
                        sub_dir,
                        doc->path,
                        prefix
                    );
                }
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
    if (rem >= 2 && p[0] == '[')
    {
        for (usize i = 1; i < rem; i++)
        {
            if (p[i] == ']')
            {
                return true;
            }
        }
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
        break;
    }
    while (end > p && (end[-1] == ' ' || end[-1] == '\t'))
    {
        end--;
    }
    return str_from_parts(p, (usize)(end - p));
}

// Substitutes generic type parameters (e.g. `Option(Vec2)` + `$T`/`T` ->
// `Vec2`)
static Str lsp_substitute_generic_type(
    Arena        *scratch,
    const LspDoc *doc,
    Str           owner_inst_ty,
    Str           member_ty
)
{
    if (scratch == nullptr || doc == nullptr || owner_inst_ty.len == 0 ||
        member_ty.len == 0)
    {
        return member_ty;
    }
    Str stripped = lsp_strip_type_wrappers(owner_inst_ty);
    // Find '(' in owner_inst_ty (e.g. `Option(Vec2)` or `Pair(Vec2, Color)`)
    const char *lp = nullptr;
    for (usize i = 0; i < stripped.len; i++)
    {
        if (stripped.ptr[i] == '(')
        {
            lp = stripped.ptr + i;
            break;
        }
    }
    if (lp == nullptr || stripped.ptr[stripped.len - 1] != ')')
    {
        return member_ty;
    }
    Str owner_base = str_from_parts(stripped.ptr, (usize)(lp - stripped.ptr));
    // Strip module prefix if present (`mod.Option` -> `Option`)
    for (usize i = owner_base.len; i > 0; i--)
    {
        if (owner_base.ptr[i - 1] == '.')
        {
            owner_base = str_drop(owner_base, i);
            break;
        }
    }

    // Parse concrete args from `(...)`
    Str   args[16]  = {};
    usize arg_count = 0;
    {
        const char *p   = lp + 1;
        const char *end = stripped.ptr + stripped.len - 1;
        int         dep = 0;
        const char *as  = p;
        while (p <= end && arg_count < 16)
        {
            if (p == end || (*p == ',' && dep == 0))
            {
                const char *a0 = as;
                const char *a1 = p;
                while (a0 < a1 && (*a0 == ' ' || *a0 == '\t'))
                {
                    a0++;
                }
                while (a1 > a0 && (a1[-1] == ' ' || a1[-1] == '\t'))
                {
                    a1--;
                }
                if (a1 > a0)
                {
                    args[arg_count++] = str_from_parts(a0, (usize)(a1 - a0));
                }
                as = p + 1;
            }
            else if (*p == '(' || *p == '[')
            {
                dep++;
            }
            else if (*p == ')' || *p == ']')
            {
                if (dep > 0)
                {
                    dep--;
                }
            }
            p++;
        }
    }
    if (arg_count == 0)
    {
        return member_ty;
    }

    // Find generic param names from struct/union/enum/alias def hover
    Str                    params[16]  = {};
    usize                  param_count = 0;
    usize                  dcount      = 0;
    const LspEntry *const *defs =
        lsp_index_find_defs_by_name(&doc->index, owner_base, &dcount);
    for (usize di = 0; di < dcount && param_count == 0; di++)
    {
        const LspEntry *td = defs[di];
        if (!td->is_def ||
            (td->kind != LSP_SYM_STRUCT && td->kind != LSP_SYM_UNION &&
             td->kind != LSP_SYM_ENUM && td->kind != LSP_SYM_ALIAS))
        {
            continue;
        }
        const char *hp   = td->hover.ptr;
        const char *hend = hp + td->hover.len;
        const char *hlp  = nullptr;
        const char *hrp  = nullptr;
        for (const char *q = hp; q < hend; q++)
        {
            if (*q == '(')
            {
                hlp   = q;
                int d = 1;
                for (const char *r = q + 1; r < hend; r++)
                {
                    if (*r == '(')
                    {
                        d++;
                    }
                    else if (*r == ')')
                    {
                        d--;
                        if (d == 0)
                        {
                            hrp = r;
                            break;
                        }
                    }
                }
                break;
            }
        }
        if (hlp != nullptr && hrp != nullptr)
        {
            const char *q = hlp + 1;
            while (q < hrp && param_count < 16)
            {
                while (q < hrp && (*q == ' ' || *q == '\t' || *q == ','))
                {
                    q++;
                }
                if (q < hrp && *q == '$')
                {
                    q++;
                }
                const char *ps = q;
                while (q < hrp && is_ident_char(*q))
                {
                    q++;
                }
                if (q > ps)
                {
                    params[param_count++] = str_from_parts(ps, (usize)(q - ps));
                }
                while (q < hrp && *q != ',')
                {
                    q++;
                }
            }
        }
    }
    if (param_count == 0)
    {
        return member_ty;
    }

    // Perform token-boundary substitution of `$Param` or `Param` in `member_ty`
    StrBuilder out     = sb_init(scratch);
    bool       changed = false;
    usize      i       = 0;
    while (i < member_ty.len)
    {
        bool  had_dollar = (member_ty.ptr[i] == '$');
        usize ts         = had_dollar ? i + 1 : i;
        if (ts < member_ty.len && (isalpha((unsigned char)member_ty.ptr[ts]) ||
                                   member_ty.ptr[ts] == '_'))
        {
            usize te = ts;
            while (te < member_ty.len && is_ident_char(member_ty.ptr[te]))
            {
                te++;
            }
            Str   tok     = str_from_parts(member_ty.ptr + ts, te - ts);
            isize matched = -1;
            usize lim     = param_count < arg_count ? param_count : arg_count;
            for (usize pi = 0; pi < lim; pi++)
            {
                if (str_eq(tok, params[pi]))
                {
                    matched = (isize)pi;
                    break;
                }
            }
            if (matched >= 0)
            {
                sb_append_str(&out, args[matched]);
                changed = true;
            }
            else
            {
                sb_append_str(&out, str_from_parts(member_ty.ptr + i, te - i));
            }
            i = te;
        }
        else
        {
            sb_append_char(&out, member_ty.ptr[i]);
            i++;
        }
    }
    return changed ? sb_as_str(&out) : member_ty;
}

static Str lsp_find_field_type(const LspDoc *doc, Str struct_name, Str fname)
{
    if (doc == nullptr || !doc->has_index || struct_name.len == 0 ||
        fname.len == 0)
    {
        return STR_EMPTY;
    }
    Str   owners[2] = { lsp_strip_type_wrappers(struct_name),
                        lsp_unwrap_base_type(struct_name) };
    usize n_owners  = str_eq(owners[0], owners[1]) ? 1 : 2;
    for (usize oi = 0; oi < n_owners; oi++)
    {
        usize                  mcount = 0;
        const LspEntry *const *members =
            lsp_index_find_members_by_owner(&doc->index, owners[oi], &mcount);
        for (usize mi = 0; mi < mcount; mi++)
        {
            const LspEntry *e = members[mi];
            if (e->is_def && e->kind == LSP_SYM_FIELD && str_eq(e->name, fname))
            {
                return e->type_name.len > 0 ? e->type_name
                                            : lsp_extract_type_from_hover(e);
            }
        }
    }
    return STR_EMPTY;
}

static const LspEntry *lsp_resolve_reexport_rec(
    const LspDoc *doc,
    Str           file_path,
    Str           orig_name,
    bool          global_only,
    Arena        *scratch,
    StrMap       *visited,
    int           depth
)
{
    if (doc == nullptr || !doc->has_index || depth > 16 || file_path.len == 0 ||
        orig_name.len == 0)
    {
        return nullptr;
    }
    if (visited != nullptr)
    {
        if (strmap_get_ptr(visited, file_path) != nullptr)
        {
            return nullptr;
        }
        strmap_put_ptr(visited, arena_push_str(scratch, file_path), (void *)1);
    }
    const LspFileIndex *tfi = lsp_index_find_file(&doc->index, file_path);
    if (tfi != nullptr)
    {
        for (usize ti = 0; ti < tfi->count; ti++)
        {
            const LspEntry *e = tfi->entries[ti];
            if (!e->is_def || !str_eq(e->name, orig_name))
            {
                continue;
            }
            if (global_only && e->kind != LSP_SYM_GLOBAL)
            {
                continue;
            }
            if (!global_only &&
                (e->kind == LSP_SYM_FIELD || e->kind == LSP_SYM_ENUM_VARIANT ||
                 e->is_assoc))
            {
                continue;
            }
            return e;
        }
    }
    for (const LspImport *imp = doc->index.imports_head; imp != nullptr;
         imp                  = imp->next)
    {
        if (!str_eq(imp->importer_path, file_path) || !imp->is_pub)
        {
            continue;
        }
        if (imp->kind == IMP_SELECTIVE && str_eq(imp->alias, orig_name))
        {
            const LspEntry *found = lsp_resolve_reexport_rec(
                doc,
                imp->target_path,
                imp->orig_name,
                global_only,
                scratch,
                visited,
                depth + 1
            );
            if (found != nullptr)
            {
                return found;
            }
        }
        else if (imp->kind == IMP_GLOB && imp->target_path.len > 0)
        {
            const LspEntry *found = lsp_resolve_reexport_rec(
                doc,
                imp->target_path,
                orig_name,
                global_only,
                scratch,
                visited,
                depth + 1
            );
            if (found != nullptr)
            {
                return found;
            }
        }
    }
    return nullptr;
}

static void lsp_emit_glob_reexports_rec(
    StrBuilder   *sb,
    bool         *first,
    const LspDoc *doc,
    Str           doc_path,
    const char   *workspace_root,
    Str           file_path,
    Str           prefix,
    bool          in_type_pos,
    Arena        *scratch,
    StrMap       *seen,
    StrMap       *visited,
    int           depth
)
{
    if (doc == nullptr || !doc->has_index || depth > 16 || file_path.len == 0)
    {
        return;
    }
    if (strmap_get_ptr(visited, file_path) != nullptr)
    {
        return;
    }
    strmap_put_ptr(visited, arena_push_str(scratch, file_path), (void *)1);

    const LspFileIndex *tfi = lsp_index_find_file(&doc->index, file_path);
    if (tfi != nullptr)
    {
        for (usize ti = 0; ti < tfi->count; ti++)
        {
            const LspEntry *e = tfi->entries[ti];
            if (!e->is_def ||
                !lsp_is_visible_from(e, doc_path, workspace_root) ||
                e->kind == LSP_SYM_VAR || e->kind == LSP_SYM_PARAM ||
                e->kind == LSP_SYM_FIELD || e->kind == LSP_SYM_ENUM_VARIANT ||
                e->is_assoc)
            {
                continue;
            }
            if (in_type_pos &&
                (e->kind == LSP_SYM_GLOBAL || e->kind == LSP_SYM_PROC))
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
        if (!str_eq(imp->importer_path, file_path) || !imp->is_pub)
        {
            continue;
        }
        if (imp->kind == IMP_SELECTIVE && imp->alias.len > 0)
        {
            if (!str_starts_with_ci(imp->alias, prefix) ||
                strmap_get_ptr(seen, imp->alias) != nullptr)
            {
                continue;
            }
            StrMap          rvis  = strmap_init(scratch);
            const LspEntry *found = lsp_resolve_reexport_rec(
                doc,
                imp->target_path,
                imp->orig_name,
                false,
                scratch,
                &rvis,
                depth + 1
            );
            if (found != nullptr &&
                !(in_type_pos && (found->kind == LSP_SYM_GLOBAL ||
                                  found->kind == LSP_SYM_PROC)))
            {
                strmap_put_ptr(seen, imp->alias, (void *)1);
                emit_completion_item_doc(
                    sb,
                    first,
                    imp->alias,
                    lsp_completion_kind(found->kind),
                    found->hover,
                    found->doc
                );
            }
        }
        else if (imp->kind == IMP_GLOB && imp->target_path.len > 0)
        {
            lsp_emit_glob_reexports_rec(
                sb,
                first,
                doc,
                doc_path,
                workspace_root,
                imp->target_path,
                prefix,
                in_type_pos,
                scratch,
                seen,
                visited,
                depth + 1
            );
        }
    }
}

static const LspEntry *
lsp_find_var_entry(const LspDoc *doc, Str doc_path, Str name, u32 line)
{
    if (doc == nullptr || !doc->has_index || name.len == 0)
    {
        return nullptr;
    }
    const LspEntry     *best_def = nullptr;
    const LspEntry     *best_ref = nullptr;
    const LspFileIndex *fi       = lsp_index_find_file(&doc->index, doc_path);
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
            if (e->line <= line)
            {
                if (e->is_def)
                {
                    if (best_def == nullptr || e->line >= best_def->line)
                    {
                        best_def = e;
                    }
                }
                else if (best_ref == nullptr || e->line >= best_ref->line)
                {
                    best_ref = e;
                }
            }
        }
    }
    if (best_def != nullptr)
    {
        return best_def;
    }
    if (best_ref != nullptr)
    {
        return best_ref;
    }
    // Check globals imported via selective or glob imports
    for (const LspImport *imp = doc->index.imports_head; imp != nullptr;
         imp                  = imp->next)
    {
        if (!str_eq(imp->importer_path, doc_path))
        {
            continue;
        }
        Str target_name = STR_EMPTY;
        if (imp->kind == IMP_SELECTIVE && str_eq(imp->alias, name))
        {
            target_name = imp->orig_name;
        }
        else if (imp->kind == IMP_GLOB)
        {
            target_name = name;
        }
        else
        {
            continue;
        }
        Arena           vscratch = arena_create(kb(16));
        StrMap          vvis     = strmap_init(&vscratch);
        const LspEntry *te       = lsp_resolve_reexport_rec(
            doc,
            imp->target_path,
            target_name,
            true,
            &vscratch,
            &vvis,
            0
        );
        arena_destroy(&vscratch);
        if (te != nullptr)
        {
            return te;
        }
    }
    return nullptr;
}

static Str
lsp_find_var_type(const LspDoc *doc, Str doc_path, Str name, u32 line)
{
    const LspEntry *sym = lsp_find_var_entry(doc, doc_path, name, line);
    if (sym != nullptr)
    {
        return sym->type_name.len > 0 ? sym->type_name
                                      : lsp_extract_type_from_hover(sym);
    }
    return STR_EMPTY;
}

static bool lsp_find_var_mutability(
    const LspDoc *doc,
    Str           doc_path,
    Str           name,
    u32           line,
    bool         *out_is_mut
)
{
    const LspEntry *sym = lsp_find_var_entry(doc, doc_path, name, line);
    if (sym != nullptr)
    {
        *out_is_mut = sym->is_mut;
        return true;
    }
    return false;
}

static usize lsp_skip_balanced_back(
    const char *text,
    usize       pos,
    char        open_ch,
    char        close_ch
);

static bool lsp_extract_type_target_before_dot(
    const char *text,
    usize       dot_off,
    Str        *out_ns,
    Str        *out_type
)
{
    *out_ns   = STR_EMPTY;
    *out_type = STR_EMPTY;
    usize end = dot_off;
    while (end > 0 && (text[end - 1] == ' ' || text[end - 1] == '	'))
    {
        end--;
    }
    if (end == 0)
    {
        return false;
    }
    if (text[end - 1] == ')')
    {
        usize lp = lsp_skip_balanced_back(text, end, '(', ')');
        end      = lp;
        while (end > 0 && (text[end - 1] == ' ' || text[end - 1] == '	'))
        {
            end--;
        }
        if (end == 0)
        {
            return false;
        }
    }
    if (!is_ident_char(text[end - 1]))
    {
        return false;
    }
    usize ts = end;
    while (ts > 0 && is_ident_char(text[ts - 1]))
    {
        ts--;
    }
    *out_type = str_from_parts(text + ts, end - ts);
    if (ts > 0 && text[ts - 1] == '.')
    {
        usize ns_end   = ts - 1;
        usize ns_start = ns_end;
        while (ns_start > 0 &&
               (is_ident_char(text[ns_start - 1]) || text[ns_start - 1] == '.'))
        {
            ns_start--;
        }
        *out_ns = str_from_parts(text + ns_start, ns_end - ns_start);
    }
    return out_type->len > 0;
}

static bool lsp_recv_mode_compatible(
    Str          obj_ty,
    bool         has_mut_info,
    bool         is_mut_var,
    ReceiverKind meth_rk
)
{
    if (meth_rk == RECV_NONE)
    {
        return false;
    }
    // Raw pointers require explicit `.*` or UFCS (`Type.method(ptr, ...)`).
    if (str_starts_with(obj_ty, STR_LIT("*")))
    {
        return false;
    }
    // References require explicit `.&` before field or method access.
    if (str_starts_with(obj_ty, STR_LIT("&")))
    {
        return false;
    }
    // Value T
    if (meth_rk == RECV_VAL || meth_rk == RECV_REF)
    {
        return true;
    }
    if (meth_rk == RECV_MUT_REF)
    {
        return has_mut_info ? is_mut_var : false;
    }
    return false;
}

static Str lsp_format_ufcs_signature(Arena *a, const LspEntry *e)
{
    // Convert "proc (v: &mut Vec2) scale(factor: f32): void"
    // to      "proc Vec2.scale(v: &mut Vec2, factor: f32): void"
    Str h = e->hover;
    if (h.len == 0 || !e->is_assoc || e->recv_kind == RECV_NONE)
    {
        return h;
    }
    const char *lp1 = nullptr;
    const char *rp1 = nullptr;
    int         pd  = 0;
    for (usize i = 0; i < h.len; i++)
    {
        if (h.ptr[i] == '(')
        {
            if (pd == 0 && lp1 == nullptr)
            {
                lp1 = h.ptr + i;
            }
            pd++;
        }
        else if (h.ptr[i] == ')')
        {
            pd--;
            if (pd == 0 && lp1 != nullptr)
            {
                rp1 = h.ptr + i;
                break;
            }
        }
    }
    if (lp1 == nullptr || rp1 == nullptr || rp1 <= lp1 + 1)
    {
        return h;
    }
    usize       after1 = (usize)(rp1 - h.ptr) + 1;
    const char *lp2    = nullptr;
    for (usize i = after1; i < h.len; i++)
    {
        if (h.ptr[i] == '(')
        {
            lp2 = h.ptr + i;
            break;
        }
    }
    if (lp2 == nullptr)
    {
        return h;
    }
    Str        recv_param = str_from_parts(lp1 + 1, (usize)(rp1 - (lp1 + 1)));
    usize      rest_off   = (usize)(lp2 - h.ptr) + 1;
    bool       has_rest   = rest_off < h.len && h.ptr[rest_off] != ')';
    StrBuilder sb         = sb_init(a);
    sb_append_cstr(&sb, "proc ");
    if (e->owner.len > 0)
    {
        sb_append_str(&sb, e->owner);
        sb_append_char(&sb, '.');
    }
    sb_append_str(&sb, e->name);
    sb_append_char(&sb, '(');
    sb_append_str(&sb, recv_param);
    if (has_rest)
    {
        sb_append_cstr(&sb, ", ");
    }
    sb_append_str(&sb, str_from_parts(h.ptr + rest_off, h.len - rest_off));
    return sb_as_str(&sb);
}

static Str
lsp_find_proc_ret_type(const LspDoc *doc, Str mod_path, Str proc_name)
{
    if (doc == nullptr || !doc->has_index || proc_name.len == 0)
    {
        return STR_EMPTY;
    }
    usize                  dcount = 0;
    const LspEntry *const *defs =
        lsp_index_find_defs_by_name(&doc->index, proc_name, &dcount);
    for (usize di = 0; di < dcount; di++)
    {
        const LspEntry *e = defs[di];
        if (!e->is_def || e->kind != LSP_SYM_PROC)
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
    usize       hop          = 0;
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
            if (hop > 0 && !imp->is_pub && !imp->is_pkg)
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
        hop++;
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

static Str lsp_extract_ok_or_err_type(Str ty, bool want_err);

static bool lsp_preceded_by_try_kw(const char *t, usize expr_start)
{
    usize p = expr_start;
    while (p > 0 && (t[p - 1] == ' ' || t[p - 1] == '\t' || t[p - 1] == '\r' ||
                     t[p - 1] == '\n'))
    {
        p--;
    }
    if (p >= 3 && memcmp(t + p - 3, "try", 3) == 0 &&
        (p == 3 || !is_ident_char(t[p - 4])))
    {
        return true;
    }
    return false;
}

static Str lsp_find_member_proc_ret(
    Arena        *scratch,
    const LspDoc *doc,
    Str           owner_ty,
    Str           method_name
)
{
    if (doc == nullptr || !doc->has_index || owner_ty.len == 0 ||
        method_name.len == 0)
    {
        return STR_EMPTY;
    }
    Str   owners[2] = { lsp_strip_type_wrappers(owner_ty),
                        lsp_unwrap_base_type(owner_ty) };
    usize n_owners  = str_eq(owners[0], owners[1]) ? 1 : 2;
    for (usize oi = 0; oi < n_owners; oi++)
    {
        usize                  mcount = 0;
        const LspEntry *const *members =
            lsp_index_find_members_by_owner(&doc->index, owners[oi], &mcount);
        for (usize mi = 0; mi < mcount; mi++)
        {
            const LspEntry *e = members[mi];
            if (e->is_def && e->kind == LSP_SYM_PROC && e->is_assoc &&
                str_eq(e->name, method_name))
            {
                Str raw_ret = e->type_name.len > 0
                                  ? e->type_name
                                  : lsp_extract_type_from_hover(e);
                return lsp_substitute_generic_type(
                    scratch,
                    doc,
                    owner_ty,
                    raw_ret
                );
            }
        }
    }
    return STR_EMPTY;
}

// Recursively resolves the type of a postfix receiver ending at `end_off`
// (e.g. `pt`, `r.origin`, `p.*`, `arr[0]`, `make_pt()`, `vec.add_vec(...)`).
static Str lsp_resolve_receiver_type_ex(
    Arena        *scratch,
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
    while (end_off > 0 && (t[end_off - 1] == ' ' || t[end_off - 1] == '\t' ||
                           t[end_off - 1] == '\r' || t[end_off - 1] == '\n'))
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
        Str inner = lsp_resolve_receiver_type_ex(
            scratch,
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

    // 2. Indexing `expr[i]`, slicing `expr[a..b]`, or array literal `[1, 2].`
    if (t[end_off - 1] == ']')
    {
        usize lb = lsp_skip_balanced_back(t, end_off, '[', ']');
        usize p  = lb;
        while (p > 0 && (t[p - 1] == ' ' || t[p - 1] == '\t'))
        {
            p--;
        }
        bool is_index = false;
        if (p > 0)
        {
            if (t[p - 1] == ')' || t[p - 1] == ']' || t[p - 1] == '*' ||
                t[p - 1] == '&' || t[p - 1] == '"')
            {
                is_index = true;
            }
            else if (is_ident_char(t[p - 1]))
            {
                usize ks = p;
                while (ks > 0 && is_ident_char(t[ks - 1]))
                {
                    ks--;
                }
                Str kw = str_from_parts(t + ks, p - ks);
                if (!lsp_is_keyword(kw))
                {
                    is_index = true;
                }
            }
        }
        if (!is_index)
        {
            return STR_LIT("[1]u8");
        }
        // Check if `[...]` is a slice range (`..`)
        bool is_slice_range = false;
        for (usize k = lb + 1; k + 1 < end_off - 1; k++)
        {
            if (t[k] == '.' && t[k + 1] == '.')
            {
                is_slice_range = true;
                break;
            }
        }
        Str inner = lsp_resolve_receiver_type_ex(
            scratch,
            doc,
            doc_path,
            line,
            lb,
            depth + 1
        );
        if (inner.len == 0)
        {
            return STR_EMPTY;
        }
        if (is_slice_range)
        {
            if (str_eq_cstr(inner, "str"))
            {
                return STR_LIT("str");
            }
            Str elem = lsp_strip_one_index(inner);
            if (scratch != nullptr && elem.len > 0)
            {
                StrBuilder sb = sb_init(scratch);
                sb_append_cstr(&sb, "[]");
                sb_append_str(&sb, elem);
                return sb_as_str(&sb);
            }
            return inner;
        }
        // Only strip index if `inner` is actually indexable (`str`, `[...]`,
        // `*`)
        if (!lsp_type_has_len_ptr(inner) &&
            !str_starts_with(inner, STR_LIT("*")))
        {
            return STR_EMPTY;
        }
        return str_starts_with(inner, STR_LIT("*"))
                   ? lsp_strip_one_ptr_or_ref(inner)
                   : lsp_strip_one_index(inner);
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
            Str   callee     = str_from_parts(t + cs, ce - cs);
            usize expr_start = cs;
            Str   ret_ty     = STR_EMPTY;

            if (cs > 0 && t[cs - 1] == '.')
            {
                usize dot_pos = cs - 1;
                // 3a. Namespace call `geo.make_vec()`
                usize ns_start = dot_pos;
                while (ns_start > 0 && (is_ident_char(t[ns_start - 1]) ||
                                        t[ns_start - 1] == '.'))
                {
                    ns_start--;
                }
                Str ns_chain = str_from_parts(t + ns_start, dot_pos - ns_start);
                Str mod_path = lsp_resolve_ns_chain(doc, doc_path, ns_chain);
                if (mod_path.len > 0)
                {
                    expr_start = ns_start;
                    ret_ty     = lsp_find_proc_ret_type(doc, mod_path, callee);
                }
                else
                {
                    // 3b. Associated proc on a type: `Vec2.new()`,
                    // `Option(Vec2).some(v)`, `geo.Vec2.new()`
                    Str tns   = STR_EMPTY;
                    Str tname = STR_EMPTY;
                    if (lsp_extract_type_target_before_dot(
                            t,
                            dot_pos,
                            &tns,
                            &tname
                        ))
                    {
                        bool shadowed =
                            (tns.len == 0 &&
                             (dot_pos == 0 || t[dot_pos - 1] != ')') &&
                             lsp_find_var_type(doc, doc_path, tname, line).len >
                                 0);
                        if (!shadowed)
                        {
                            // Extract full generic type text if `Option(Vec2)`
                            Str full_ty = tname;
                            if (dot_pos > 0 && t[dot_pos - 1] == ')')
                            {
                                usize glp = lsp_skip_balanced_back(
                                    t,
                                    dot_pos,
                                    '(',
                                    ')'
                                );
                                usize ts = glp;
                                while (ts > 0 && is_ident_char(t[ts - 1]))
                                {
                                    ts--;
                                }
                                full_ty = str_from_parts(t + ts, dot_pos - ts);
                                expr_start = ts;
                            }
                            else
                            {
                                expr_start = ns_start;
                            }
                            ret_ty = lsp_find_member_proc_ret(
                                scratch,
                                doc,
                                full_ty,
                                callee
                            );
                        }
                    }
                    // 3c. Receiver method call: `v.add(w)`, `opt.unwrap()`
                    if (ret_ty.len == 0)
                    {
                        Str recv_ty = lsp_resolve_receiver_type_ex(
                            scratch,
                            doc,
                            doc_path,
                            line,
                            dot_pos,
                            depth + 1
                        );
                        if (recv_ty.len > 0)
                        {
                            ret_ty = lsp_find_member_proc_ret(
                                scratch,
                                doc,
                                recv_ty,
                                callee
                            );
                        }
                    }
                }
            }
            else
            {
                ret_ty = lsp_find_proc_ret_type(doc, STR_EMPTY, callee);
            }

            if (ret_ty.len > 0 && lsp_preceded_by_try_kw(t, expr_start))
            {
                ret_ty = lsp_extract_ok_or_err_type(ret_ty, false);
            }
            return ret_ty;
        }
        // Parenthesized `(expr)` — check if preceded by `try`
        Str inner = lsp_resolve_receiver_type_ex(
            scratch,
            doc,
            doc_path,
            line,
            end_off - 1,
            depth + 1
        );
        if (inner.len > 0 && lsp_preceded_by_try_kw(t, lp))
        {
            inner = lsp_extract_ok_or_err_type(inner, false);
        }
        return inner;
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
            Str lhs_ty = lsp_resolve_receiver_type_ex(
                scratch,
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
            if (lsp_type_has_len_ptr(lhs_ty))
            {
                if (str_eq_cstr(ident, "len"))
                {
                    return STR_LIT("usize");
                }
                if (str_eq_cstr(ident, "ptr"))
                {
                    Str elem = lsp_strip_one_index(lhs_ty);
                    if (scratch != nullptr && elem.len > 0)
                    {
                        StrBuilder pb = sb_init(scratch);
                        sb_append_char(&pb, '*');
                        sb_append_str(&pb, elem);
                        return sb_as_str(&pb);
                    }
                    return STR_EMPTY;
                }
            }
            Str raw_fty = lsp_find_field_type(doc, lhs_ty, ident);
            return lsp_substitute_generic_type(scratch, doc, lhs_ty, raw_fty);
        }

        Str vty = lsp_find_var_type(doc, doc_path, ident, line);
        if (vty.len > 0 && lsp_preceded_by_try_kw(t, s))
        {
            vty = lsp_extract_ok_or_err_type(vty, false);
        }
        return vty;
    }

    return STR_EMPTY;
}

static Str lsp_resolve_receiver_type(
    const LspDoc *doc,
    Str           doc_path,
    u32           line,
    usize         end_off,
    int           depth
)
{
    return lsp_resolve_receiver_type_ex(
        nullptr,
        doc,
        doc_path,
        line,
        end_off,
        depth
    );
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
        if (e->is_def && e->kind == LSP_SYM_PROC && e->line <= line &&
            (e->decl_end_line == 0 || line <= e->decl_end_line))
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
    usize       prev_p = dot_off;
    while (prev_p > 0 && (t[prev_p - 1] == ' ' || t[prev_p - 1] == '\t' ||
                          t[prev_p - 1] == '\r' || t[prev_p - 1] == '\n'))
    {
        prev_p--;
    }
    if (prev_p > 0 && t[prev_p - 1] != '{' && t[prev_p - 1] != ',')
    {
        return false;
    }
    int   bdepth = 0;
    usize lbrace = USIZE_MAX_VAL;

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

    // Verify `st_name` is a known struct/union in the index (O(1))
    bool  is_struct   = false;
    Str   st_names[2] = { st_full, st_base };
    usize st_ncount   = str_eq(st_full, st_base) ? 1 : 2;
    for (usize ni = 0; ni < st_ncount && !is_struct; ni++)
    {
        usize                  dcount = 0;
        const LspEntry *const *defs =
            lsp_index_find_defs_by_name(&doc->index, st_names[ni], &dcount);
        for (usize di = 0; di < dcount; di++)
        {
            const LspEntry *e = defs[di];
            if (e->is_def &&
                (e->kind == LSP_SYM_STRUCT || e->kind == LSP_SYM_UNION))
            {
                is_struct = true;
                break;
            }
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

    for (usize ni = 0; ni < st_ncount; ni++)
    {
        usize                  mcount = 0;
        const LspEntry *const *members =
            lsp_index_find_members_by_owner(&doc->index, st_names[ni], &mcount);
        for (usize mi = 0; mi < mcount; mi++)
        {
            const LspEntry *e = members[mi];
            if (!e->is_def || e->kind != LSP_SYM_FIELD)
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
    }
    return true;
}

static Str lsp_extract_proc_param_type_at(const LspEntry *pe, usize arg_idx)
{
    if (pe == nullptr || pe->hover.len == 0)
    {
        return STR_EMPTY;
    }
    const char *p   = pe->hover.ptr;
    const char *end = p + pe->hover.len;
    // Skip receiver `(self: &T)` if receiver method
    const char *lp = nullptr;
    for (const char *q = p; q < end; q++)
    {
        if (*q == '(')
        {
            if (pe->is_assoc && pe->recv_kind != RECV_NONE && lp == nullptr)
            {
                int d = 1;
                q++;
                while (q < end && d > 0)
                {
                    if (*q == '(')
                    {
                        d++;
                    }
                    else if (*q == ')')
                    {
                        d--;
                    }
                    q++;
                }
                q--;
                continue;
            }
            lp = q;
            break;
        }
    }
    if (lp == nullptr)
    {
        return STR_EMPTY;
    }
    const char *q   = lp + 1;
    usize       idx = 0;
    int         dep = 0;
    while (q < end)
    {
        const char *ps = q;
        while (q < end && !((*q == ',' || *q == ')') && dep == 0))
        {
            if (*q == '(' || *q == '[')
            {
                dep++;
            }
            else if (*q == ')' || *q == ']')
            {
                if (dep > 0)
                {
                    dep--;
                }
            }
            q++;
        }
        if (idx == arg_idx)
        {
            // Find `:` in `[ps, q)`
            for (const char *c = ps; c < q; c++)
            {
                if (*c == ':')
                {
                    const char *t0 = c + 1;
                    const char *t1 = q;
                    while (t0 < t1 && (*t0 == ' ' || *t0 == '\t'))
                    {
                        t0++;
                    }
                    while (t1 > t0 && (t1[-1] == ' ' || t1[-1] == '\t'))
                    {
                        t1--;
                    }
                    return str_from_parts(t0, (usize)(t1 - t0));
                }
            }
            return STR_EMPTY;
        }
        if (q >= end || *q == ')')
        {
            break;
        }
        q++;
        idx++;
    }
    return STR_EMPTY;
}

static Str lsp_infer_expected_enum(
    Arena        *scratch,
    const LspDoc *doc,
    Str           doc_path,
    u32           line,
    usize         dot_off,
    int           depth
)
{
    if (depth > 16)
    {
        return STR_EMPTY;
    }
    const char *t = doc->text;
    usize       p = dot_off;
    while (p > 0 && (t[p - 1] == ' ' || t[p - 1] == '\t' || t[p - 1] == '\r' ||
                     t[p - 1] == '\n'))
    {
        p--;
    }
    if (p == 0)
    {
        return STR_EMPTY;
    }

    // 1. `return .` -> error enum or return enum of enclosing proc
    if (p >= 6 && memcmp(t + p - 6, "return", 6) == 0 &&
        (p == 6 || !is_ident_char(t[p - 7])))
    {
        Str ret = lsp_find_enclosing_proc_ret(doc, doc_path, line);
        return lsp_unwrap_base_type(lsp_extract_ok_or_err_type(ret, true));
    }

    // 2. `x == .` or `x != .`
    if (p >= 2 && (t[p - 2] == '=' || t[p - 2] == '!') && t[p - 1] == '=')
    {
        Str lhs_ty = lsp_resolve_receiver_type_ex(
            scratch,
            doc,
            doc_path,
            line,
            p - 2,
            0
        );
        return lsp_unwrap_base_type(lhs_ty);
    }

    // 3. `let x: EnumName = .`, `x = .`, `v.field = .`, or struct-lit `.field =
    // .`
    if (t[p - 1] == '=' && (p < 2 || (t[p - 2] != '=' && t[p - 2] != '!' &&
                                      t[p - 2] != '<' && t[p - 2] != '>')))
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
            // 3a. Struct literal field initializer: `.field = .`
            if (s > 0 && t[s - 1] == '.')
            {
                // Could be `v.field = .` OR `.{ .field = .`
                usize before_dot = s - 1;
                if (before_dot > 0 &&
                    (is_ident_char(t[before_dot - 1]) ||
                     t[before_dot - 1] == ')' || t[before_dot - 1] == ']' ||
                     t[before_dot - 1] == '*' || t[before_dot - 1] == '&'))
                {
                    Str lhs_ty = lsp_resolve_receiver_type_ex(
                        scratch,
                        doc,
                        doc_path,
                        line,
                        q,
                        0
                    );
                    if (lhs_ty.len > 0)
                    {
                        return lsp_unwrap_base_type(lhs_ty);
                    }
                }
                else
                {
                    // Find enclosing `{` of struct literal
                    int   bd = 0;
                    usize lb = USIZE_MAX_VAL;
                    for (usize i = s - 1; i > 0; i--)
                    {
                        if (t[i - 1] == '}')
                        {
                            bd++;
                        }
                        else if (t[i - 1] == '{')
                        {
                            if (bd > 0)
                            {
                                bd--;
                            }
                            else
                            {
                                lb = i - 1;
                                break;
                            }
                        }
                        else if (t[i - 1] == ';' && bd == 0)
                        {
                            break;
                        }
                    }
                    if (lb != USIZE_MAX_VAL)
                    {
                        Str st_ty = lsp_resolve_struct_lit_type(
                            doc,
                            doc_path,
                            line,
                            lb,
                            0
                        );
                        if (st_ty.len == 0 && lb > 0 && t[lb - 1] == '.')
                        {
                            // Fallback: struct literal passed as call argument
                            // `foo(.{ .f = .| })`
                            st_ty = lsp_infer_expected_enum(
                                scratch,
                                doc,
                                doc_path,
                                line,
                                lb - 1,
                                depth + 1
                            );
                        }
                        if (st_ty.len > 0)
                        {
                            Str fty = lsp_find_field_type(doc, st_ty, id);
                            if (fty.len > 0)
                            {
                                return lsp_unwrap_base_type(fty);
                            }
                        }
                    }
                }
            }
            // 3b. `let x: EnumName = .`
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
            // 3c. `x = .`
            Str vty = lsp_find_var_type(doc, doc_path, id, line);
            if (vty.len > 0)
            {
                return lsp_unwrap_base_type(vty);
            }
        }
    }

    // 4. `switch <expr> { .|` or `switch <expr> { .A => ..., .|` or `.A, .|`
    if (t[p - 1] == '{' || t[p - 1] == ';' || t[p - 1] == ',' ||
        t[p - 1] == '}')
    {
        int   bd = 0;
        usize lb = USIZE_MAX_VAL;
        for (usize i = dot_off; i > 0; i--)
        {
            char ch = t[i - 1];
            if (ch == '}')
            {
                bd++;
            }
            else if (ch == '{')
            {
                if (bd > 0)
                {
                    bd--;
                }
                else
                {
                    lb = i - 1;
                    break;
                }
            }
        }
        if (lb != USIZE_MAX_VAL)
        {
            // Scan backward from `lb` to find `switch <expr>`
            usize expr_end = lb;
            while (expr_end > 0 &&
                   (t[expr_end - 1] == ' ' || t[expr_end - 1] == '\t' ||
                    t[expr_end - 1] == '\r' || t[expr_end - 1] == '\n'))
            {
                expr_end--;
            }
            // Walk back over the switch header expression until `switch`
            // keyword
            int   pdep  = 0;
            usize scan  = expr_end;
            bool  is_sw = false;
            while (scan > 0)
            {
                char ch = t[scan - 1];
                if (ch == ')' || ch == ']')
                {
                    pdep++;
                }
                else if (ch == '(' || ch == '[')
                {
                    if (pdep > 0)
                    {
                        pdep--;
                    }
                }
                else if (pdep == 0 && (ch == ';' || ch == '{' || ch == '}'))
                {
                    break;
                }
                if (pdep == 0 && scan >= 6 &&
                    memcmp(t + scan - 6, "switch", 6) == 0 &&
                    (scan == 6 || !is_ident_char(t[scan - 7])) &&
                    (scan < expr_end &&
                     (t[scan] == ' ' || t[scan] == '\t' || t[scan] == '(')))
                {
                    is_sw = true;
                    break;
                }
                scan--;
            }
            if (is_sw && expr_end > scan)
            {
                Str sw_ty = lsp_resolve_receiver_type_ex(
                    scratch,
                    doc,
                    doc_path,
                    line,
                    expr_end,
                    0
                );
                if (sw_ty.len > 0)
                {
                    return lsp_unwrap_base_type(sw_ty);
                }
            }
        }
    }

    // 5. Call argument `foo(.|` or `foo(a, .|`
    if (t[p - 1] == '(' || t[p - 1] == ',')
    {
        int   pdep    = 0;
        usize arg_idx = 0;
        usize lp      = USIZE_MAX_VAL;
        for (usize i = dot_off; i > 0; i--)
        {
            char ch = t[i - 1];
            if (ch == ')' || ch == ']' || ch == '}')
            {
                pdep++;
            }
            else if (ch == '(')
            {
                if (pdep > 0)
                {
                    pdep--;
                }
                else
                {
                    lp = i - 1;
                    break;
                }
            }
            else if (ch == '[' || ch == '{')
            {
                if (pdep > 0)
                {
                    pdep--;
                }
                else
                {
                    break;
                }
            }
            else if (ch == ',' && pdep == 0)
            {
                arg_idx++;
            }
            else if (ch == ';' && pdep == 0)
            {
                break;
            }
        }
        if (lp != USIZE_MAX_VAL)
        {
            usize ce = lp;
            while (ce > 0 && (t[ce - 1] == ' ' || t[ce - 1] == '\t'))
            {
                ce--;
            }
            usize cs = ce;
            while (cs > 0 && is_ident_char(t[cs - 1]))
            {
                cs--;
            }
            if (ce > cs)
            {
                Str             callee = str_from_parts(t + cs, ce - cs);
                const LspEntry *pe     = nullptr;
                // Check receiver/assoc method if preceded by `.`
                if (cs > 0 && t[cs - 1] == '.')
                {
                    Str rty = lsp_resolve_receiver_type_ex(
                        scratch,
                        doc,
                        doc_path,
                        line,
                        cs - 1,
                        0
                    );
                    if (rty.len > 0)
                    {
                        Str   owner = lsp_unwrap_base_type(rty);
                        usize mc    = 0;
                        const LspEntry *const *ms =
                            lsp_index_find_members_by_owner(
                                &doc->index,
                                owner,
                                &mc
                            );
                        for (usize mi = 0; mi < mc; mi++)
                        {
                            if (ms[mi]->is_def &&
                                ms[mi]->kind == LSP_SYM_PROC &&
                                str_eq(ms[mi]->name, callee))
                            {
                                pe = ms[mi];
                                break;
                            }
                        }
                    }
                }
                if (pe == nullptr)
                {
                    usize                  dc = 0;
                    const LspEntry *const *ds =
                        lsp_index_find_defs_by_name(&doc->index, callee, &dc);
                    for (usize di = 0; di < dc; di++)
                    {
                        if (ds[di]->is_def && ds[di]->kind == LSP_SYM_PROC)
                        {
                            pe = ds[di];
                            break;
                        }
                    }
                }
                if (pe != nullptr)
                {
                    Str pty = lsp_extract_proc_param_type_at(pe, arg_idx);
                    if (pty.len > 0)
                    {
                        return lsp_unwrap_base_type(pty);
                    }
                }
            }
        }
    }

    return STR_EMPTY;
}

static u32 lsp_find_import_insert_line(const char *text, usize len)
{
    if (text == nullptr || len == 0)
    {
        return 0;
    }
    u32   line           = 0;
    bool  saw_import     = false;
    u32   last_import_ln = 0;
    bool  saw_code       = false;
    u32   first_code_ln  = 0;
    usize i              = 0;

    while (i < len)
    {
        usize ls = i;
        while (i < len && text[i] != '\n')
        {
            i++;
        }
        usize le = i;
        if (le > ls && text[le - 1] == '\r')
        {
            le--;
        }
        usize p = ls;
        while (p < le && (text[p] == ' ' || text[p] == '\t'))
        {
            p++;
        }
        if (p + 7 <= le && memcmp(text + p, "import ", 7) == 0)
        {
            saw_import     = true;
            last_import_ln = line;
        }
        else if (!saw_code && p < le &&
                 !(p + 1 < le && text[p] == '/' && text[p + 1] == '/'))
        {
            saw_code      = true;
            first_code_ln = line;
        }
        if (i < len && text[i] == '\n')
        {
            i++;
        }
        line++;
    }
    if (saw_import)
    {
        return last_import_ln + 1;
    }
    return saw_code ? first_code_ln : 0;
}

static bool lsp_offset_in_comment_or_string(const char *t, usize off)
{
    if (t == nullptr || off == 0)
    {
        return false;
    }
    bool in_lcom = false;
    bool in_bcom = false;
    bool in_str  = false;
    bool in_chr  = false;
    for (usize i = 0; i < off; i++)
    {
        char ch   = t[i];
        char next = (char)((i + 1 < off) ? t[i + 1] : '\0');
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
        }
        else if (ch == '/' && next == '*')
        {
            in_bcom = true;
            i++;
        }
        else if (ch == '"')
        {
            in_str = true;
        }
        else if (ch == '\'')
        {
            in_chr = true;
        }
    }
    return in_lcom || in_bcom || in_str || in_chr;
}

static bool lsp_is_numeric_literal_before_dot(const char *t, usize dot_off)
{
    if (dot_off == 0 || !isdigit((unsigned char)t[dot_off - 1]))
    {
        return false;
    }
    usize s = dot_off;
    while (s > 0 && is_ident_char(t[s - 1]))
    {
        s--;
    }
    return s < dot_off && isdigit((unsigned char)t[s]);
}

static bool lsp_is_type_position(const char *t, usize start)
{
    usize p = start;
    while (p > 0 && (t[p - 1] == ' ' || t[p - 1] == '\t' || t[p - 1] == '*' ||
                     t[p - 1] == '&'))
    {
        p--;
    }
    // Skip `mut` before type (`&mut |`, `*mut |`)
    if (p >= 3 && memcmp(t + p - 3, "mut", 3) == 0 &&
        (p == 3 || !is_ident_char(t[p - 4])))
    {
        usize q = p - 3;
        while (q > 0 && (t[q - 1] == ' ' || t[q - 1] == '\t'))
        {
            q--;
        }
        if (q > 0 && (t[q - 1] == '&' || t[q - 1] == '*'))
        {
            return true;
        }
    }
    if (p == 0)
    {
        return false;
    }
    if (t[p - 1] == ':')
    {
        // Distinguish real type annotations (`let x: T`, `proc f(a: T)`, `):
        // T`) from ternary expressions (`cond ? a : |`) or `case` labels.
        usize q = p - 1;
        while (q > 0 && (t[q - 1] == ' ' || t[q - 1] == '\t'))
        {
            q--;
        }
        if (q == 0)
        {
            return false;
        }
        // Return type: `): |`
        if (t[q - 1] == ')')
        {
            return true;
        }
        // Walk backwards across the current line to check for ternary `?` or
        // `case`/`default`
        usize ls = q;
        while (ls > 0 && t[ls - 1] != '\n' && t[ls - 1] != ';')
        {
            if (t[ls - 1] == '?')
            {
                return false;
            }
            ls--;
        }
        while (ls < q && (t[ls] == ' ' || t[ls] == '\t'))
        {
            ls++;
        }
        if ((q - ls >= 4 && memcmp(t + ls, "case", 4) == 0 &&
             (ls + 4 == q || !is_ident_char(t[ls + 4]))) ||
            (q - ls >= 7 && memcmp(t + ls, "default", 7) == 0 &&
             (ls + 7 == q || !is_ident_char(t[ls + 7]))))
        {
            return false;
        }
        // Require an identifier directly before `:` for `name: Type`
        return is_ident_char(t[q - 1]);
    }
    return false;
}

static void lsp_handle_completion(
    Arena           *req_arena,
    const BuildPlan *plan,
    LspState        *st,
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
        if (lsp_offset_in_comment_or_string(doc->text, off))
        {
            sb_append_cstr(&sb, "]}}");
            lsp_send(sb_as_str(&sb));
            return;
        }
        if (lsp_try_import_completion(&sb, &first, st, plan, doc, off))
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
        char trigger = (char)(start > 0 ? doc->text[start - 1] : '\0');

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
                { "enum_name", "@enum_name(val): str" },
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
                { "is_fn", "@is_fn(T): bool" },
                { "is_void", "@is_void(T): bool" },
                { "has_field", "@has_field(T, field_name): bool" },
                { "has_decl", "@has_decl(T, name): bool" },
                { "offset_of", "@offset_of(T, field_name): usize" },
                { "type_of", "@type_of(expr): str" },
                { "compile_warn", "@compile_warn(msg): void" },
                { "fields_of", "@fields_of(T)" },
                { "field", "@field(expr, name)" },
                { "type_name", "@type_name(T): str" },
                { "has_feature", "@has_feature(name): bool" },
                { "target_os", "@target_os(): str" },
                { "target_arch", "@target_arch(): str" },
                { "target_pointer_width", "@target_pointer_width(): usize" },
                { "target_endian", "@target_endian(): str" },
                { "build_profile", "@build_profile(): str" },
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
            char  prev_ch = (char)(dot_off > 0 ? doc->text[dot_off - 1] : '\0');
            // Suppress completion on range operator (`..`) and float literals
            // (`3.`)
            if (prev_ch == '.' ||
                lsp_is_numeric_literal_before_dot(doc->text, dot_off))
            {
                sb_append_cstr(&sb, "]}}");
                lsp_send(sb_as_str(&sb));
                return;
            }
            usize lhs_end = dot_off;
            while (lhs_end > 0 && (doc->text[lhs_end - 1] == ' ' ||
                                   doc->text[lhs_end - 1] == '\t' ||
                                   doc->text[lhs_end - 1] == '\r' ||
                                   doc->text[lhs_end - 1] == '\n'))
            {
                lhs_end--;
            }
            char lhs_ch  = (char)(lhs_end > 0 ? doc->text[lhs_end - 1] : '\0');
            bool has_lhs = false;
            if (lhs_ch == ')' || lhs_ch == ']' || lhs_ch == '*' ||
                lhs_ch == '&' || lhs_ch == '"')
            {
                has_lhs = true;
            }
            else if (is_ident_char(lhs_ch))
            {
                usize id_s = lhs_end;
                while (id_s > 0 && is_ident_char(doc->text[id_s - 1]))
                {
                    id_s--;
                }
                Str lhs_id = str_from_parts(doc->text + id_s, lhs_end - id_s);
                if (!lsp_is_keyword(lhs_id))
                {
                    has_lhs = true;
                }
            }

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
                            lsp_workspace_root_for_path(st, doc->path),
                            line,
                            dot_off,
                            prefix
                        ))
                    {
                        // Leading-dot enum variant: ONLY emit variants of the
                        // inferred expected enum (never dump all enums
                        // globally)
                        Str expected_enum = lsp_infer_expected_enum(
                            &scratch,
                            doc,
                            doc_path,
                            line,
                            dot_off,
                            0
                        );
                        usize                  ecount    = 0;
                        const LspEntry *const *evariants = nullptr;
                        if (expected_enum.len > 0)
                        {
                            evariants = lsp_index_find_members_by_owner(
                                &doc->index,
                                expected_enum,
                                &ecount
                            );
                        }
                        if (evariants != nullptr && ecount > 0)
                        {
                            for (usize ei = 0; ei < ecount; ei++)
                            {
                                const LspEntry *e = evariants[ei];
                                if (!e->is_def ||
                                    e->kind != LSP_SYM_ENUM_VARIANT)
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
                            handled        = true;
                            StrMap visited = strmap_init(&scratch);
                            lsp_emit_module_pub_exports(
                                &sb,
                                &scratch,
                                &seen,
                                &visited,
                                &first,
                                doc,
                                lsp_workspace_root_for_path(st, doc->path),
                                arena_push_cstr(&scratch, mod_target),
                                prefix,
                                0
                            );
                        }
                    }

                    // 2. Type / UFCS receiver (`Vec2.`, `Option(i32).`,
                    // `CalcErr.`, `geo.Vec2.`, `std.io.IoErr.`)
                    if (!handled && (is_ident_char(prev_ch) || prev_ch == ')'))
                    {
                        Str tns   = STR_EMPTY;
                        Str tname = STR_EMPTY;
                        if (lsp_extract_type_target_before_dot(
                                doc->text,
                                dot_off,
                                &tns,
                                &tname
                            ))
                        {
                            Str tmod_path =
                                tns.len > 0
                                    ? lsp_resolve_ns_chain(doc, doc_path, tns)
                                    : STR_EMPTY;
                            bool shadowed_by_var =
                                (tns.len == 0 && prev_ch != ')' &&
                                 lsp_find_var_type(doc, doc_path, tname, line)
                                         .len > 0);
                            const LspEntry *type_def = nullptr;
                            if (!shadowed_by_var &&
                                (tns.len == 0 || tmod_path.len > 0))
                            {
                                usize                  dcount = 0;
                                const LspEntry *const *tdefs =
                                    lsp_index_find_defs_by_name(
                                        &doc->index,
                                        tname,
                                        &dcount
                                    );
                                for (usize di = 0; di < dcount; di++)
                                {
                                    const LspEntry *td = tdefs[di];
                                    if (!td->is_def)
                                    {
                                        continue;
                                    }
                                    if (td->kind != LSP_SYM_STRUCT &&
                                        td->kind != LSP_SYM_UNION &&
                                        td->kind != LSP_SYM_ENUM &&
                                        td->kind != LSP_SYM_ALIAS)
                                    {
                                        continue;
                                    }
                                    if (tmod_path.len > 0 &&
                                        !str_eq(td->path, tmod_path))
                                    {
                                        continue;
                                    }
                                    type_def = td;
                                    break;
                                }
                            }
                            if (type_def != nullptr)
                            {
                                handled = true;
                                const char *wroot =
                                    lsp_workspace_root_for_path(st, doc->path);
                                if (wroot == nullptr && plan != nullptr)
                                {
                                    wroot = plan->workspace_root;
                                }
                                usize                  mcount = 0;
                                const LspEntry *const *members =
                                    lsp_index_find_members_by_owner(
                                        &doc->index,
                                        tname,
                                        &mcount
                                    );
                                for (usize mi = 0; mi < mcount; mi++)
                                {
                                    const LspEntry *e = members[mi];
                                    if (!e->is_def)
                                    {
                                        continue;
                                    }
                                    bool is_variant =
                                        (type_def->kind == LSP_SYM_ENUM &&
                                         e->kind == LSP_SYM_ENUM_VARIANT);
                                    bool is_method =
                                        (e->kind == LSP_SYM_PROC &&
                                         e->is_assoc);
                                    if (!is_variant && !is_method)
                                    {
                                        continue;
                                    }
                                    if (is_method && !lsp_is_visible_from(
                                                         e,
                                                         doc_path,
                                                         wroot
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
                                    u32 ckind =
                                        is_method
                                            ? (e->recv_kind != RECV_NONE ? 2u
                                                                         : 3u)
                                            : lsp_completion_kind(e->kind);
                                    emit_completion_item_doc(
                                        &sb,
                                        &first,
                                        e->name,
                                        ckind,
                                        e->hover,
                                        e->doc
                                    );
                                }
                            }
                        }
                    }

                    // 3. Chained receiver type (`v.`, `p.*.`, `a.b.`, `fn().`,
                    // `arr[0].`, `opt.val.`, `try get_file().`)
                    if (!handled)
                    {
                        Str ty = lsp_resolve_receiver_type_ex(
                            &scratch,
                            doc,
                            doc_path,
                            line,
                            dot_off,
                            0
                        );
                        if (ty.len > 0)
                        {
                            handled = true;
                            if (str_starts_with(ty, STR_LIT("&")))
                            {
                                if (prefix.len == 0 ||
                                    str_starts_with_ci(STR_LIT("&"), prefix))
                                {
                                    emit_completion_item(
                                        &sb,
                                        &first,
                                        STR_LIT("&"),
                                        24,
                                        STR_LIT("dereference reference")
                                    );
                                }
                            }
                            else if (str_starts_with(ty, STR_LIT("*")) ||
                                     str_starts_with(ty, STR_LIT("[*]")))
                            {
                                if (prefix.len == 0 ||
                                    str_starts_with_ci(STR_LIT("*"), prefix))
                                {
                                    emit_completion_item(
                                        &sb,
                                        &first,
                                        STR_LIT("*"),
                                        24,
                                        STR_LIT("dereference raw pointer")
                                    );
                                }
                            }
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
                                bool has_mut_info = false;
                                bool is_mut_var   = false;
                                // Determine mutability for `v.`, `p.*.`,
                                // `r.&.`, `a.b.`, `arr[0].`
                                if (dot_off >= 2 &&
                                    doc->text[dot_off - 2] == '.' &&
                                    (doc->text[dot_off - 1] == '*' ||
                                     doc->text[dot_off - 1] == '&'))
                                {
                                    Str ptr_ty = lsp_resolve_receiver_type_ex(
                                        &scratch,
                                        doc,
                                        doc_path,
                                        line,
                                        dot_off - 2,
                                        0
                                    );
                                    if (ptr_ty.len > 0)
                                    {
                                        has_mut_info = true;
                                        is_mut_var   = str_starts_with(
                                                         ptr_ty,
                                                         STR_LIT("*mut ")
                                                     ) ||
                                                     str_starts_with(
                                                         ptr_ty,
                                                         STR_LIT("&mut ")
                                                     );
                                    }
                                }
                                else if (is_ident_char(prev_ch) ||
                                         prev_ch == ']')
                                {
                                    // Walk back to the root identifier of `v`,
                                    // `v.field`, `arr[0]`
                                    usize cur = dot_off;
                                    for (int steps = 0; steps < 8 && cur > 0;
                                         steps++)
                                    {
                                        if (doc->text[cur - 1] == ']')
                                        {
                                            cur = lsp_skip_balanced_back(
                                                doc->text,
                                                cur,
                                                '[',
                                                ']'
                                            );
                                            continue;
                                        }
                                        if (is_ident_char(doc->text[cur - 1]))
                                        {
                                            usize vs = cur;
                                            while (
                                                vs > 0 &&
                                                is_ident_char(doc->text[vs - 1])
                                            )
                                            {
                                                vs--;
                                            }
                                            if (vs > 0 &&
                                                doc->text[vs - 1] == '.')
                                            {
                                                cur = vs - 1;
                                                continue;
                                            }
                                            Str vname = str_from_parts(
                                                doc->text + vs,
                                                cur - vs
                                            );
                                            has_mut_info =
                                                lsp_find_var_mutability(
                                                    doc,
                                                    doc_path,
                                                    vname,
                                                    line,
                                                    &is_mut_var
                                                );
                                            if (!is_mut_var && cur != dot_off)
                                            {
                                                Str rty = lsp_find_var_type(
                                                    doc,
                                                    doc_path,
                                                    vname,
                                                    line
                                                );
                                                if (str_starts_with(
                                                        rty,
                                                        STR_LIT("&mut ")
                                                    ) ||
                                                    str_starts_with(
                                                        rty,
                                                        STR_LIT("*mut ")
                                                    ) ||
                                                    str_starts_with(
                                                        rty,
                                                        STR_LIT("[]mut ")
                                                    ))
                                                {
                                                    is_mut_var = true;
                                                }
                                            }
                                            break;
                                        }
                                        break;
                                    }
                                }
                                bool is_indir =
                                    str_starts_with(ty, STR_LIT("*")) ||
                                    str_starts_with(ty, STR_LIT("&"));
                                Str   owners[2] = { lsp_strip_type_wrappers(ty),
                                                    lsp_unwrap_base_type(ty) };
                                usize n_owners =
                                    str_eq(owners[0], owners[1]) ? 1 : 2;
                                const char *wroot =
                                    lsp_workspace_root_for_path(st, doc->path);
                                if (wroot == nullptr && plan != nullptr)
                                {
                                    wroot = plan->workspace_root;
                                }
                                for (usize oi = 0; oi < n_owners; oi++)
                                {
                                    usize                  mcount = 0;
                                    const LspEntry *const *members =
                                        lsp_index_find_members_by_owner(
                                            &doc->index,
                                            owners[oi],
                                            &mcount
                                        );
                                    for (usize mi = 0; mi < mcount; mi++)
                                    {
                                        const LspEntry *e = members[mi];
                                        if (!e->is_def)
                                        {
                                            continue;
                                        }
                                        bool is_field =
                                            (e->kind == LSP_SYM_FIELD &&
                                             !is_indir);
                                        bool is_method =
                                            (e->kind == LSP_SYM_PROC &&
                                             e->is_assoc &&
                                             lsp_recv_mode_compatible(
                                                 ty,
                                                 has_mut_info,
                                                 is_mut_var,
                                                 e->recv_kind
                                             ));
                                        if (!is_field && !is_method)
                                        {
                                            continue;
                                        }
                                        if (!lsp_is_visible_from(
                                                e,
                                                doc_path,
                                                wroot
                                            ))
                                        {
                                            continue;
                                        }
                                        if (!str_starts_with_ci(
                                                e->name,
                                                prefix
                                            ) ||
                                            strmap_get_ptr(&seen, e->name) !=
                                                nullptr)
                                        {
                                            continue;
                                        }
                                        strmap_put_ptr(
                                            &seen,
                                            e->name,
                                            (void *)1
                                        );
                                        u32 ckind =
                                            is_method
                                                ? 2u
                                                : lsp_completion_kind(e->kind);
                                        emit_completion_item_doc(
                                            &sb,
                                            &first,
                                            e->name,
                                            ckind,
                                            e->hover,
                                            e->doc
                                        );
                                    }
                                }
                            }
                        }
                    }

                    // No global field fallback: if receiver type is unknown or
                    // primitive (e.g. `i32.`), emit nothing rather than dumping
                    // unrelated fields from every struct in the project.
                    (void)handled;
                }
                arena_destroy(&scratch);
            }
        }
        else
        {
            bool   in_type_pos = lsp_is_type_position(doc->text, start);
            Arena  scratch     = arena_create(kb(64));
            StrMap seen        = strmap_init(&scratch);
            Str    doc_path    = { .ptr = doc->path, .len = strlen(doc->path) };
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
                            e->kind == LSP_SYM_ENUM_VARIANT || e->is_assoc)
                        {
                            continue;
                        }
                        if (in_type_pos && (e->kind == LSP_SYM_VAR ||
                                            e->kind == LSP_SYM_PARAM ||
                                            e->kind == LSP_SYM_GLOBAL ||
                                            e->kind == LSP_SYM_PROC))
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
                        emit_completion_item_doc(
                            &sb,
                            &first,
                            imp->alias,
                            9,
                            STR_LIT("module"),
                            imp->doc
                        );
                    }
                    else if (imp->kind == IMP_SELECTIVE)
                    {
                        if (!str_starts_with_ci(imp->alias, prefix) ||
                            strmap_get_ptr(&seen, imp->alias) != nullptr)
                        {
                            continue;
                        }
                        StrMap          rvis = strmap_init(&scratch);
                        const LspEntry *e    = lsp_resolve_reexport_rec(
                            doc,
                            imp->target_path,
                            imp->orig_name,
                            false,
                            &scratch,
                            &rvis,
                            0
                        );
                        if (e != nullptr &&
                            !(in_type_pos && (e->kind == LSP_SYM_VAR ||
                                              e->kind == LSP_SYM_PARAM ||
                                              e->kind == LSP_SYM_GLOBAL ||
                                              e->kind == LSP_SYM_PROC)))
                        {
                            strmap_put_ptr(&seen, imp->alias, (void *)1);
                            emit_completion_item_doc(
                                &sb,
                                &first,
                                imp->alias,
                                lsp_completion_kind(e->kind),
                                e->hover,
                                e->doc
                            );
                        }
                    }
                    else if (imp->kind == IMP_GLOB)
                    {
                        StrMap gvis = strmap_init(&scratch);
                        lsp_emit_glob_reexports_rec(
                            &sb,
                            &first,
                            doc,
                            doc_path,
                            plan != nullptr ? plan->workspace_root : nullptr,
                            imp->target_path,
                            prefix,
                            in_type_pos,
                            &scratch,
                            &seen,
                            &gvis,
                            0
                        );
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

            // Auto-import completions from other workspace files (prefix >= 2)
            if (prefix.len >= 2 && doc->path != nullptr)
            {
                ws_ensure_indexed(st);
                u32 ins_line =
                    lsp_find_import_insert_line(doc->text, doc->text_len);
                const char *doc_root =
                    lsp_workspace_root_for_path(st, doc->path);
                Str   doc_uri  = str_from_cstr(doc->uri);
                usize ai_count = 0;

                for (usize fi = 0; fi < st->ws_file_count && ai_count < 64;
                     fi++)
                {
                    const WsFileEntry *wf = &st->ws_files[fi];
                    if (wf->path == nullptr || wf->mod_path == nullptr ||
                        wf->mod_path[0] == '\0' ||
                        strcmp(wf->path, doc->path) == 0)
                    {
                        continue;
                    }
                    const char *wf_root =
                        lsp_workspace_root_for_path(st, wf->path);
                    bool same_pkg =
                        (doc_root != nullptr && wf_root != nullptr &&
                         strcmp(doc_root, wf_root) == 0);
                    Str mod_str = str_from_cstr(wf->mod_path);

                    for (usize si = 0; si < wf->sym_count && ai_count < 64;
                         si++)
                    {
                        const WsSymbol *ws = &wf->syms[si];
                        if (!ws->is_pub && !(ws->is_pkg && same_pkg))
                        {
                            continue;
                        }
                        if (!str_starts_with_ci(ws->name, prefix) ||
                            strmap_get_ptr(&seen, ws->name) != nullptr)
                        {
                            continue;
                        }
                        strmap_put_ptr(&seen, ws->name, (void *)1);
                        ai_count++;

                        ArenaTemp  tmp = arena_temp_begin(&scratch);
                        StrBuilder det = sb_init(&scratch);
                        sb_append_cstr(&det, "import ");
                        sb_append_str(&det, mod_str);
                        sb_append_cstr(&det, " : ");
                        sb_append_str(&det, ws->name);
                        sb_append_char(&det, ';');

                        StrBuilder stxt = sb_init(&scratch);
                        sb_append_cstr(&stxt, "1_");
                        sb_append_str(&stxt, ws->name);

                        if (!first)
                        {
                            sb_append_char(&sb, ',');
                        }
                        first = false;
                        sb_append_cstr(&sb, "{\"label\":");
                        sb_append_json_str(&sb, ws->name);
                        sb_append_fmt(
                            &sb,
                            ",\"kind\":%u,\"detail\":",
                            lsp_completion_kind(ws->kind)
                        );
                        sb_append_json_str(&sb, sb_as_str(&det));
                        sb_append_cstr(&sb, ",\"sortText\":");
                        sb_append_json_str(&sb, sb_as_str(&stxt));
                        sb_append_cstr(&sb, ",\"data\":{\"uri\":");
                        sb_append_json_str(&sb, doc_uri);
                        sb_append_cstr(&sb, ",\"sym\":");
                        sb_append_json_str(&sb, ws->name);
                        sb_append_cstr(&sb, ",\"mod\":");
                        sb_append_json_str(&sb, mod_str);
                        sb_append_cstr(&sb, ",\"path\":");
                        sb_append_json_str(&sb, str_from_cstr(wf->path));
                        sb_append_char(&sb, '}');

                        if (!st->cap_completion_resolve)
                        {
                            StrBuilder imp_edit = sb_init(&scratch);
                            sb_append_str(&imp_edit, sb_as_str(&det));
                            sb_append_char(&imp_edit, '\n');
                            sb_append_fmt(
                                &sb,
                                ",\"additionalTextEdits\":[{\"range\":{"
                                "\"start\":{\"line\":%u,\"character\":0},"
                                "\"end\":{\"line\":%u,\"character\":0}},"
                                "\"newText\":",
                                ins_line,
                                ins_line
                            );
                            sb_append_json_str(&sb, sb_as_str(&imp_edit));
                            sb_append_cstr(&sb, "}]");
                        }
                        sb_append_char(&sb, '}');
                        arena_temp_end(tmp);
                    }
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
    if (str_eq_cstr(s, "_"))
    {
        return false;
    }
    static const char *const PRIM_NAMES[] = {
        "i8",      "i16",    "i32",   "i64",    "u8",     "u16",
        "u32",     "u64",    "isize", "usize",  "f32",    "f64",
        "bool",    "str",    "void",  "c_int",  "c_uint", "c_long",
        "c_ulong", "c_char", "c_str", "c_void",
    };
    for (usize i = 0; i < sizeof(PRIM_NAMES) / sizeof(PRIM_NAMES[0]); i++)
    {
        if (str_eq_cstr(s, PRIM_NAMES[i]))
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
        // Find the LAST top-level `): ` so receiver `(self: &T)` and
        // fn-ptr params `cb: proc(i32): bool` don't match prematurely.
        int         pdepth = 0;
        const char *ret_p  = nullptr;
        for (const char *q = p; q < end; q++)
        {
            if (*q == '(')
            {
                pdepth++;
            }
            else if (*q == ')')
            {
                if (pdepth > 0)
                {
                    pdepth--;
                }
                if (pdepth == 0 && q + 2 < end && q[1] == ':' && q[2] == ' ')
                {
                    ret_p = q + 3;
                }
            }
        }
        if (ret_p != nullptr)
        {
            // Trim trailing ` where ...` if present
            const char *rend = end;
            for (const char *r = ret_p; r + 7 <= end; r++)
            {
                if (memcmp(r, " where ", 7) == 0)
                {
                    rend = r;
                    break;
                }
            }
            return str_from_parts(ret_p, (usize)(rend - ret_p));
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
        break;
    }
    // Skip module qualifier prefixes (`geo.Vec2` -> `Vec2`)
    const char *start = p;
    while (p < end && (is_ident_char(*p) || *p == '.'))
    {
        if (*p == '.')
        {
            start = p + 1;
        }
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
        usize                  dcount = 0;
        const LspEntry *const *defs =
            lsp_index_find_defs_by_name(&doc->index, type_name, &dcount);
        for (usize di = 0; di < dcount; di++)
        {
            const LspEntry *e = defs[di];
            if (e->is_def &&
                (e->kind == LSP_SYM_STRUCT || e->kind == LSP_SYM_UNION ||
                 e->kind == LSP_SYM_ENUM || e->kind == LSP_SYM_ALIAS))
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
        usize                  dcount = 0;
        const LspEntry *const *defs =
            lsp_index_find_defs_by_name(&d->index, type_name, &dcount);
        for (usize di = 0; di < dcount; di++)
        {
            const LspEntry *e = defs[di];
            if (e->is_def &&
                (e->kind == LSP_SYM_STRUCT || e->kind == LSP_SYM_UNION ||
                 e->kind == LSP_SYM_ENUM || e->kind == LSP_SYM_ALIAS))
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
            if (st != nullptr && st->cap_typedef_link)
            {
                lsp_emit_location_link_result(&sb, st, req_arena, doc, e, e);
                lsp_send(sb_as_str(&sb));
                return;
            }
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

    if (st != nullptr && st->cap_typedef_link)
    {
        lsp_emit_location_link_result(&sb, st, req_arena, doc, e, tdef);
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
    if (c == '=' && (off + 1 >= doc->text_len ||
                     (doc->text[off + 1] != '=' && doc->text[off + 1] != '>')))
    {
        return true;
    }
    if ((c == '+' || c == '-' || c == '*' || c == '/' || c == '%' || c == '&' ||
         c == '|' || c == '^') &&
        off + 1 < doc->text_len && doc->text[off + 1] == '=')
    {
        return true;
    }
    if ((c == '<' || c == '>') && off + 2 < doc->text_len &&
        doc->text[off + 1] == c && doc->text[off + 2] == '=')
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
        doc->path != nullptr && doc->has_index)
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

static bool lsp_str_contains_cstr(Str hay, const char *needle)
{
    usize nlen = strlen(needle);
    if (nlen == 0 || hay.len < nlen)
    {
        return false;
    }
    for (usize i = 0; i + nlen <= hay.len; i++)
    {
        if (memcmp(hay.ptr + i, needle, nlen) == 0)
        {
            return true;
        }
    }
    return false;
}

static bool lsp_entry_is_unrenameable(const LspEntry *e)
{
    if (e == nullptr || e->def_path.len == 0 || e->kind == LSP_SYM_NAMESPACE)
    {
        return true;
    }
    if (lsp_str_contains_cstr(e->def_path, "/.tinoc/pkgs/") ||
        lsp_str_contains_cstr(e->def_path, "/std/") ||
        str_starts_with(e->hover, STR_LIT("extern ")))
    {
        return true;
    }
    return false;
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

    if (lsp_entry_is_unrenameable(e))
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

static bool lsp_rename_has_collision(
    const LspState *st,
    const LspDoc   *doc,
    const LspEntry *target,
    Str             new_name
)
{
    if (doc == nullptr || target == nullptr || str_eq(target->name, new_name))
    {
        return false;
    }

    // Locate the best index containing target->def_path
    const LspDoc *def_doc = doc;
    u64           d_idx   = 0;
    if (strmap_get(&st->docs_by_path, target->def_path, &d_idx) &&
        d_idx < st->count && st->docs[d_idx].has_index)
    {
        def_doc = &st->docs[d_idx];
    }
    if (!def_doc->has_index)
    {
        return false;
    }

    if (target->kind == LSP_SYM_VAR || target->kind == LSP_SYM_PARAM)
    {
        const LspFileIndex *fi =
            lsp_index_find_file(&def_doc->index, target->def_path);
        if (fi != nullptr)
        {
            for (usize i = 0; i < fi->count; i++)
            {
                const LspEntry *e = fi->entries[i];
                if (!e->is_def || e->sym_id == target->sym_id ||
                    !str_eq(e->name, new_name))
                {
                    continue;
                }
                if (e->kind != LSP_SYM_VAR && e->kind != LSP_SYM_PARAM)
                {
                    continue;
                }
                if (target->scope_end_line > 0 && e->scope_end_line > 0)
                {
                    if (e->scope_start_line <= target->scope_end_line &&
                        target->scope_start_line <= e->scope_end_line)
                    {
                        return true;
                    }
                }
                else
                {
                    return true;
                }
            }
        }
        return false;
    }

    if (target->kind == LSP_SYM_FIELD || target->kind == LSP_SYM_ENUM_VARIANT ||
        (target->kind == LSP_SYM_PROC && target->is_assoc))
    {
        if (target->owner.len > 0)
        {
            usize                  mcount  = 0;
            const LspEntry *const *members = lsp_index_find_members_by_owner(
                &def_doc->index,
                target->owner,
                &mcount
            );
            for (usize i = 0; i < mcount; i++)
            {
                const LspEntry *e = members[i];
                if (!e->is_def || e->sym_id == target->sym_id ||
                    !str_eq(e->name, new_name))
                {
                    continue;
                }
                if (target->kind == LSP_SYM_PROC && target->is_assoc)
                {
                    if (e->kind == LSP_SYM_FIELD ||
                        e->kind == LSP_SYM_ENUM_VARIANT ||
                        (e->kind == LSP_SYM_PROC && e->is_assoc))
                    {
                        return true;
                    }
                }
                else if (e->kind == target->kind ||
                         (e->kind == LSP_SYM_PROC && e->is_assoc))
                {
                    return true;
                }
            }
        }
        return false;
    }

    // Module-level symbol collision check in target->def_path
    usize                  dcount = 0;
    const LspEntry *const *defs =
        lsp_index_find_defs_by_name(&def_doc->index, new_name, &dcount);
    for (usize i = 0; i < dcount; i++)
    {
        const LspEntry *e = defs[i];
        if (!e->is_def || e->sym_id == target->sym_id)
        {
            continue;
        }
        if (lsp_sym_is_local(e->kind) || e->kind == LSP_SYM_FIELD ||
            e->kind == LSP_SYM_ENUM_VARIANT || e->is_assoc)
        {
            continue;
        }
        if (str_eq(e->path, target->def_path))
        {
            return true;
        }
    }
    return false;
}

static void lsp_emit_workspace_edit_locs(
    StrBuilder      *sb,
    Arena           *scratch,
    LspState        *st,
    const RenameLoc *locs,
    Str              new_name
)
{
    StrMap emitted_paths = strmap_init(scratch);
    bool   first_file    = true;

    if (st->cap_doc_changes)
    {
        sb_append_cstr(sb, ",\"result\":{\"documentChanges\":[");
        for (const RenameLoc *f = locs; f != nullptr; f = f->next)
        {
            if (strmap_get_ptr(&emitted_paths, f->path) != nullptr)
            {
                continue;
            }
            strmap_put_ptr(&emitted_paths, f->path, (void *)1);

            if (!first_file)
            {
                sb_append_char(sb, ',');
            }
            first_file = false;

            ArenaTemp tmp = arena_temp_begin(scratch);
            Str       uri = lsp_cached_path_to_uri(st, scratch, f->path);
            sb_append_cstr(sb, "{\"textDocument\":{\"uri\":");
            sb_append_json_str(sb, uri);
            arena_temp_end(tmp);

            u64 d_idx = 0;
            if (strmap_get(&st->docs_by_path, f->path, &d_idx) &&
                d_idx < st->count && st->docs[d_idx].has_version)
            {
                sb_append_fmt(
                    sb,
                    ",\"version\":%lld},\"edits\":[",
                    (long long)st->docs[d_idx].version
                );
            }
            else
            {
                sb_append_cstr(sb, ",\"version\":null},\"edits\":[");
            }

            bool first_edit = true;
            for (const RenameLoc *rl = locs; rl != nullptr; rl = rl->next)
            {
                if (!str_eq(rl->path, f->path))
                {
                    continue;
                }
                if (!first_edit)
                {
                    sb_append_char(sb, ',');
                }
                first_edit = false;
                sb_append_fmt(
                    sb,
                    "{\"range\":{\"start\":{\"line\":%u,\"character\":%u},"
                    "\"end\":{\"line\":%u,\"character\":%u}},\"newText\":",
                    rl->line,
                    rl->col,
                    rl->end_line,
                    rl->end_col
                );
                sb_append_json_str(sb, new_name);
                sb_append_char(sb, '}');
            }
            sb_append_cstr(sb, "]}");
        }
        sb_append_cstr(sb, "]}}");
        return;
    }

    sb_append_cstr(sb, ",\"result\":{\"changes\":{");
    for (const RenameLoc *f = locs; f != nullptr; f = f->next)
    {
        if (strmap_get_ptr(&emitted_paths, f->path) != nullptr)
        {
            continue;
        }
        strmap_put_ptr(&emitted_paths, f->path, (void *)1);

        if (!first_file)
        {
            sb_append_char(sb, ',');
        }
        first_file = false;

        ArenaTemp tmp = arena_temp_begin(scratch);
        Str       uri = lsp_cached_path_to_uri(st, scratch, f->path);
        sb_append_json_str(sb, uri);
        arena_temp_end(tmp);
        sb_append_cstr(sb, ":[");

        bool first_edit = true;
        for (const RenameLoc *rl = locs; rl != nullptr; rl = rl->next)
        {
            if (!str_eq(rl->path, f->path))
            {
                continue;
            }
            if (!first_edit)
            {
                sb_append_char(sb, ',');
            }
            first_edit = false;
            sb_append_fmt(
                sb,
                "{\"range\":{\"start\":{\"line\":%u,\"character\":%u},"
                "\"end\":{\"line\":%u,\"character\":%u}},\"newText\":",
                rl->line,
                rl->col,
                rl->end_line,
                rl->end_col
            );
            sb_append_json_str(sb, new_name);
            sb_append_char(sb, '}');
        }
        sb_append_char(sb, ']');
    }
    sb_append_cstr(sb, "}}}");
}

static void lsp_handle_rename(
    Arena        *req_arena,
    BuildPlan    *plan,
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
    if (target == nullptr)
    {
        sb_append_cstr(&sb, ",\"result\":null}");
        lsp_send(sb_as_str(&sb));
        return;
    }
    if (lsp_entry_is_unrenameable(target))
    {
        sb_append_cstr(
            &sb,
            ",\"error\":{\"code\":-32602,\"message\":\"Cannot rename external "
            "or standard library symbol\"}}"
        );
        lsp_send(sb_as_str(&sb));
        return;
    }
    if (str_eq(new_name, target->name))
    {
        sb_append_cstr(&sb, ",\"result\":{\"changes\":{}}}");
        lsp_send(sb_as_str(&sb));
        return;
    }

    if (lsp_rename_has_collision(st, doc, target, new_name))
    {
        sb_append_cstr(
            &sb,
            ",\"error\":{\"code\":-32602,\"message\":\"Rename collision: "
            "symbol already exists in scope\"}}"
        );
        lsp_send(sb_as_str(&sb));
        return;
    }

    Arena      scratch    = arena_create(kb(64));
    StrMap     seen_locs  = strmap_init(&scratch);
    StrMap     open_paths = strmap_init(&scratch);
    RenameLoc *locs       = nullptr;
    for (usize di = 0; di < st->count; di++)
    {
        if (st->docs[di].path != nullptr)
        {
            strmap_put_ptr(
                &open_paths,
                str_from_cstr(st->docs[di].path),
                (void *)1
            );
        }
    }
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
        Str d_path = d->path != nullptr ? str_from_cstr(d->path) : STR_EMPTY;
        for (usize bi = 0; bi < scount; bi++)
        {
            const LspEntry *e = bucket[bi];
            if (d_path.len > 0 && !str_eq(e->path, d_path) &&
                strmap_get_ptr(&open_paths, e->path) != nullptr)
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

    // Workspace-wide unopened disk files for non-local symbols
    if (!lsp_sym_is_local(target->kind) && target->name.len > 0 &&
        plan != nullptr)
    {
        ws_ensure_indexed(st);
        for (usize fi = 0; fi < st->ws_file_count; fi++)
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
            const WsFileEntry *wf = &st->ws_files[fi];
            if (wf->path == nullptr ||
                !lsp_path_within_any_root(st, wf->path) ||
                strmap_get_ptr(&open_paths, str_from_cstr(wf->path)) != nullptr)
            {
                continue;
            }
            usize f_len = 0;
            char *buf   = lsp_read_disk_file(wf->path, &f_len);
            if (buf == nullptr)
            {
                continue;
            }
            if (!lsp_buf_contains_ident(buf, f_len, target->name))
            {
                free(buf);
                continue;
            }

            Arena    tmp_arena = arena_create(mb(8));
            LspIndex tmp_idx   = { .arena = &tmp_arena };
            DiagList tmp_diags = {};
            (void)lsp_run_check_trapped(
                &tmp_arena,
                plan,
                st,
                wf->path,
                buf,
                &tmp_idx,
                &tmp_diags
            );
            diag_list_free(&tmp_diags);
            lsp_worker_peek_cancel(st);
            if (st->cancel_flag != 0)
            {
                arena_destroy(&tmp_arena);
                free(buf);
                arena_destroy(&scratch);
                lsp_send_error_code(
                    req_arena,
                    id_raw,
                    -32800,
                    "Request cancelled"
                );
                return;
            }

            usize                  scount = 0;
            const LspEntry *const *bucket =
                lsp_index_find_by_sym_id(&tmp_idx, target->sym_id, &scount);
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
                              .path     = arena_push_str(&scratch, e->path),
                              .line     = e->line,
                              .col      = e->col,
                              .end_line = e->end_line,
                              .end_col  = e->end_col,
                };
                locs = rl;
            }

            arena_destroy(&tmp_arena);
            free(buf);
        }
    }

    lsp_emit_workspace_edit_locs(&sb, &scratch, st, locs, new_name);
    arena_destroy(&scratch);
    lsp_send(sb_as_str(&sb));
}

// === Real Lexer-Based Incremental Workspace Indexer ===

constexpr usize WS_MAX_FILES = 4096;

static char *ws_compute_mod_path(const LspState *st, const char *filepath)
{
    if (filepath == nullptr || filepath[0] == '\0')
    {
        return nullptr;
    }
    char        real_file[PATH_MAX] = {};
    char        real_dir[PATH_MAX]  = {};
    const char *fpath               = filepath;
    const char *root_lookup_path    = filepath;
    if (realpath(filepath, real_file) != nullptr)
    {
        fpath            = real_file;
        root_lookup_path = real_file;
    }
    else
    {
        usize flen = strlen(filepath);
        if (flen < PATH_MAX)
        {
            char tmp_path[PATH_MAX] = {};
            memcpy(tmp_path, filepath, flen + 1);
            char *slash = strrchr(tmp_path, '/');
            while (slash != nullptr && slash > tmp_path)
            {
                *slash = '\0';
                if (realpath(tmp_path, real_dir) != nullptr)
                {
                    const char *suffix =
                        filepath + (usize)(slash - tmp_path) + 1;
                    usize dlen     = strlen(real_dir);
                    usize slen     = strlen(suffix);
                    bool  need_sep = (dlen == 0 || real_dir[dlen - 1] != '/');
                    if (dlen + (need_sep ? 1 : 0) + slen < PATH_MAX)
                    {
                        (void)snprintf(
                            real_file,
                            sizeof(real_file),
                            "%s%s%s",
                            real_dir,
                            need_sep ? "/" : "",
                            suffix
                        );
                        fpath            = real_file;
                        root_lookup_path = real_dir;
                    }
                    break;
                }
                slash = strrchr(tmp_path, '/');
            }
        }
    }

    const char *root = lsp_workspace_root_for_path(st, root_lookup_path);
    const char *rel  = nullptr;
    char        real_root[PATH_MAX] = {};
    if (root != nullptr && root[0] != '\0')
    {
        const char *rpath = root;
        if (realpath(root, real_root) != nullptr)
        {
            rpath = real_root;
        }
        usize rlen = strlen(rpath);
        if (strncmp(fpath, rpath, rlen) == 0)
        {
            if (fpath[rlen] == '/')
            {
                rel = fpath + rlen + 1;
            }
            else if (rlen > 0 && rpath[rlen - 1] == '/')
            {
                rel = fpath + rlen;
            }
        }
        if (rel == nullptr && rpath != root)
        {
            usize ulen = strlen(root);
            if (strncmp(filepath, root, ulen) == 0)
            {
                if (filepath[ulen] == '/')
                {
                    rel = filepath + ulen + 1;
                }
                else if (ulen > 0 && root[ulen - 1] == '/')
                {
                    rel = filepath + ulen;
                }
            }
        }
    }
    if (rel == nullptr)
    {
        const char *slash = strrchr(fpath, '/');
        rel               = (slash != nullptr) ? slash + 1 : fpath;
    }

    if (strncmp(rel, "src/", 4) == 0)
    {
        rel += 4;
    }

    usize rlen = strlen(rel);
    if (rlen > 4 && strcmp(rel + rlen - 4, ".tnc") == 0)
    {
        rlen -= 4;
    }
    if (rlen > 4 && memcmp(rel + rlen - 4, "/mod", 4) == 0)
    {
        rlen -= 4;
    }
    if (rlen == 0)
    {
        return nullptr;
    }

    char *mod = (char *)malloc(rlen + 1);
    if (mod == nullptr)
    {
        return nullptr;
    }
    for (usize i = 0; i < rlen; i++)
    {
        mod[i] = (char)((rel[i] == '/' || rel[i] == '\\') ? '.' : rel[i]);
    }
    mod[rlen] = '\0';
    return mod;
}

static void ws_file_push_sym(WsFileEntry *wf, WsSymbol sym)
{
    if (wf->sym_count >= wf->sym_cap)
    {
        usize     ncap = wf->sym_cap == 0 ? 16 : wf->sym_cap * 2;
        WsSymbol *g    = (WsSymbol *)realloc(wf->syms, ncap * sizeof(WsSymbol));
        if (g == nullptr)
        {
            return;
        }
        wf->syms    = g;
        wf->sym_cap = ncap;
    }
    wf->syms[wf->sym_count++] = sym;
}

static void ws_remove_file(LspState *st, const char *filepath)
{
    if (st == nullptr || filepath == nullptr || filepath[0] == '\0')
    {
        return;
    }
    Str key = str_from_cstr(filepath);
    u64 idx = 0;
    if (!strmap_get(&st->ws_files_by_path, key, &idx) ||
        idx >= st->ws_file_count)
    {
        return;
    }
    usize i = (usize)idx;
    (
        void
    )strmap_remove(&st->ws_files_by_path, str_from_cstr(st->ws_files[i].path));
    free(st->ws_files[i].path);
    free(st->ws_files[i].mod_path);
    free(st->ws_files[i].syms);
    arena_destroy(&st->ws_files[i].arena);

    usize last = st->ws_file_count - 1;
    if (i != last)
    {
        st->ws_files[i] = st->ws_files[last];
        Str moved_key   = str_from_cstr(st->ws_files[i].path);
        (void)strmap_put(&st->ws_files_by_path, moved_key, (u64)i);
    }
    st->ws_file_count--;
}

static void ws_scan_file(LspState *st, const char *filepath)
{
    if (st == nullptr || filepath == nullptr || filepath[0] == '\0')
    {
        return;
    }

    struct stat stbuf = {};
    if (stat(filepath, &stbuf) != 0 || !S_ISREG(stbuf.st_mode))
    {
        ws_remove_file(st, filepath);
        return;
    }
    if (stbuf.st_size <= 0 || stbuf.st_size > 16L * 1024L * 1024L)
    {
        ws_remove_file(st, filepath);
        return;
    }

#if defined(__APPLE__) && \
    (!defined(_POSIX_C_SOURCE) || defined(_DARWIN_C_SOURCE))
    i64 mtime_sec  = (i64)stbuf.st_mtimespec.tv_sec;
    i64 mtime_nsec = (i64)stbuf.st_mtimespec.tv_nsec;
#elif defined(_WIN32)
    i64 mtime_sec  = (i64)stbuf.st_mtime;
    i64 mtime_nsec = 0;
#else
    i64 mtime_sec  = (i64)stbuf.st_mtim.tv_sec;
    i64 mtime_nsec = (i64)stbuf.st_mtim.tv_nsec;
#endif
    u64 file_size = (u64)stbuf.st_size;

    u64  existing_idx = 0;
    bool has_existing = strmap_get(
        &st->ws_files_by_path,
        str_from_cstr(filepath),
        &existing_idx
    );
    if (has_existing && existing_idx < st->ws_file_count)
    {
        const WsFileEntry *cur = &st->ws_files[existing_idx];
        if (cur->mtime_sec == mtime_sec && cur->mtime_nsec == mtime_nsec &&
            cur->file_size == file_size)
        {
            return;
        }
    }

    FILE *fp = fopen(filepath, "rb");
    if (fp == nullptr)
    {
        return;
    }
    char *buf = (char *)malloc((usize)file_size + 1);
    if (buf == nullptr)
    {
        (void)fclose(fp);
        return;
    }
    usize nread = fread(buf, 1, (usize)file_size, fp);
    (void)fclose(fp);
    buf[nread] = '\0';

    WsFileEntry *wf = nullptr;
    if (has_existing && existing_idx < st->ws_file_count)
    {
        wf = &st->ws_files[existing_idx];
        // Keep wf->path unchanged so ws_files_by_path key pointer stays valid!
        free(wf->mod_path);
        wf->mod_path = ws_compute_mod_path(st, wf->path);
        free(wf->syms);
        wf->syms      = nullptr;
        wf->sym_count = 0;
        wf->sym_cap   = 0;
        arena_destroy(&wf->arena);
        wf->arena = arena_create(kb(16));
    }
    else
    {
        if (st->ws_file_count >= st->ws_file_cap)
        {
            usize        ncap = st->ws_file_cap == 0 ? 64 : st->ws_file_cap * 2;
            WsFileEntry *g    = (WsFileEntry *)
                realloc(st->ws_files, ncap * sizeof(WsFileEntry));
            if (g == nullptr)
            {
                free(buf);
                return;
            }
            st->ws_files    = g;
            st->ws_file_cap = ncap;
        }
        usize plen = strlen(filepath);
        char *pcpy = (char *)malloc(plen + 1);
        if (pcpy == nullptr)
        {
            free(buf);
            return;
        }
        memcpy(pcpy, filepath, plen + 1);
        usize new_idx = st->ws_file_count++;
        wf            = &st->ws_files[new_idx];
        *wf           = (WsFileEntry){
                      .path     = pcpy,
                      .mod_path = ws_compute_mod_path(st, pcpy),
                      .arena    = arena_create(kb(16)),
        };
        (void)strmap_put(
            &st->ws_files_by_path,
            str_from_parts(pcpy, plen),
            (u64)new_idx
        );
    }

    wf->mtime_sec  = mtime_sec;
    wf->mtime_nsec = mtime_nsec;
    wf->file_size  = file_size;

    Str interned_path = str_from_cstr(wf->path);
    Str interned_mod =
        wf->mod_path != nullptr ? str_from_cstr(wf->mod_path) : STR_EMPTY;

    usize lex_cap =
        nread <= (mb(4) - kb(64)) / 4 ? (nread * 4 + kb(64)) : mb(4);
    Arena lex_arena      = arena_create(lex_cap);
    Token *volatile toks = nullptr;
    jmp_buf env;
    diag_trap_begin(&env, nullptr);
    if (setjmp(env) == 0)
    {
        toks = lexme(&lex_arena, buf);
    }
    diag_trap_end();

    int   brace_depth   = 0;
    int   paren_depth   = 0;
    int   bracket_depth = 0;
    bool  pending_pub   = false;
    bool  pending_pkg   = false;
    u32   cur_line      = 0;
    usize cur_line_off  = 0;
    usize cur_scan_off  = 0;

    for (Token *tok = toks; tok != nullptr && tok->kind != TK_EOF;
         tok        = tok->next)
    {
        if (tok->kind == TK_PUNCT)
        {
            if (tok->len == 1)
            {
                char ch = tok->loc[0];
                if (ch == '{')
                {
                    brace_depth++;
                    pending_pub = false;
                    pending_pkg = false;
                }
                else if (ch == '}')
                {
                    if (brace_depth > 0)
                    {
                        brace_depth--;
                    }
                    pending_pub = false;
                    pending_pkg = false;
                }
                else if (ch == '(')
                {
                    paren_depth++;
                }
                else if (ch == ')')
                {
                    if (paren_depth > 0)
                    {
                        paren_depth--;
                    }
                }
                else if (ch == '[')
                {
                    bracket_depth++;
                }
                else if (ch == ']')
                {
                    if (bracket_depth > 0)
                    {
                        bracket_depth--;
                    }
                }
                else if (ch == ';')
                {
                    pending_pub = false;
                    pending_pkg = false;
                }
            }
            continue;
        }

        if (brace_depth != 0 || paren_depth != 0 || bracket_depth != 0)
        {
            continue;
        }

        if (tok->kind == TK_KEYWORD || tok->kind == TK_IDENT)
        {
            Str kw = str_from_parts(tok->loc, (usize)tok->len);
            if (str_eq_cstr(kw, "pub"))
            {
                pending_pub = true;
                continue;
            }
            if (str_eq_cstr(kw, "pkg"))
            {
                pending_pkg = true;
                continue;
            }
            if (str_eq_cstr(kw, "extern"))
            {
                continue;
            }

            bool       is_decl = true;
            LspSymKind kind    = LSP_SYM_PROC;
            if (str_eq_cstr(kw, "proc"))
            {
                kind = LSP_SYM_PROC;
            }
            else if (str_eq_cstr(kw, "struct"))
            {
                kind = LSP_SYM_STRUCT;
            }
            else if (str_eq_cstr(kw, "union"))
            {
                kind = LSP_SYM_UNION;
            }
            else if (str_eq_cstr(kw, "enum"))
            {
                kind = LSP_SYM_ENUM;
            }
            else if (str_eq_cstr(kw, "type"))
            {
                kind = LSP_SYM_ALIAS;
            }
            else if (str_eq_cstr(kw, "const") || str_eq_cstr(kw, "mut"))
            {
                kind = LSP_SYM_GLOBAL;
            }
            else
            {
                is_decl = false;
            }

            Token *ntok = nullptr;
            if (is_decl && tok->next != nullptr)
            {
                if (kind == LSP_SYM_PROC && tok->next->kind == TK_PUNCT &&
                    tok->next->len == 1 && tok->next->loc[0] == '(')
                {
                    // Receiver proc: `proc (self: &T) method_name(...)`
                    Token *cur = tok->next->next;
                    int    pd  = 1;
                    while (cur != nullptr && cur->kind != TK_EOF && pd > 0)
                    {
                        if (cur->kind == TK_PUNCT && cur->len == 1)
                        {
                            if (cur->loc[0] == '(')
                            {
                                pd++;
                            }
                            else if (cur->loc[0] == ')')
                            {
                                pd--;
                            }
                        }
                        cur = cur->next;
                    }
                    if (cur != nullptr && cur->kind == TK_IDENT)
                    {
                        ntok = cur;
                    }
                }
                else if (tok->next->kind == TK_IDENT)
                {
                    ntok = tok->next;
                    if (kind == LSP_SYM_PROC && ntok->next != nullptr)
                    {
                        Token *after = ntok->next;
                        // Associated proc: `proc Type($T).foo()` or `proc
                        // Type.foo()`
                        if (after->kind == TK_PUNCT && after->len == 1 &&
                            after->loc[0] == '(' &&
                            isupper((unsigned char)ntok->loc[0]))
                        {
                            Token *cur = after->next;
                            int    pd  = 1;
                            while (cur != nullptr && cur->kind != TK_EOF &&
                                   pd > 0)
                            {
                                if (cur->kind == TK_PUNCT && cur->len == 1)
                                {
                                    if (cur->loc[0] == '(')
                                    {
                                        pd++;
                                    }
                                    else if (cur->loc[0] == ')')
                                    {
                                        pd--;
                                    }
                                }
                                cur = cur->next;
                            }
                            after = cur;
                        }
                        if (after != nullptr && after->kind == TK_PUNCT &&
                            after->len == 1 && after->loc[0] == '.' &&
                            after->next != nullptr &&
                            after->next->kind == TK_IDENT)
                        {
                            ntok = after->next;
                        }
                    }
                }
            }

            if (ntok != nullptr && ntok->loc >= buf && ntok->loc <= buf + nread)
            {
                usize tok_off = (usize)(ntok->loc - buf);
                while (cur_scan_off < tok_off && cur_scan_off < nread)
                {
                    if (buf[cur_scan_off] == '\n')
                    {
                        cur_line++;
                        cur_line_off = cur_scan_off + 1;
                    }
                    cur_scan_off++;
                }
                u32 col = lsp_utf8_to_utf16_cols(
                    buf + cur_line_off,
                    tok_off - cur_line_off
                );
                Str name_raw = str_from_parts(ntok->loc, (usize)ntok->len);
                u32 tok_u16 =
                    lsp_utf8_to_utf16_cols(name_raw.ptr, name_raw.len);
                ws_file_push_sym(
                    wf,
                    (WsSymbol){
                        .name     = arena_push_str(&wf->arena, name_raw),
                        .path     = interned_path,
                        .mod_path = interned_mod,
                        .kind     = kind,
                        .line     = cur_line,
                        .col      = col,
                        .end_col  = col + tok_u16,
                        .is_pub   = pending_pub,
                        .is_pkg   = pending_pkg,
                    }
                );
                tok = ntok;
            }
            pending_pub = false;
            pending_pkg = false;
        }
    }

    arena_destroy(&lex_arena);
    free(buf);
}

static void ws_reindex_file(LspState *st, const char *filepath)
{
    if (st == nullptr || !st->ws_indexed || filepath == nullptr ||
        filepath[0] == '\0')
    {
        return;
    }
    ws_scan_file(st, filepath);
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

static void lsp_send_progress_begin(
    Arena      *arena,
    Str         token_raw,
    const char *title,
    const char *message,
    bool        has_pct,
    u32         pct
)
{
    if (token_raw.len == 0)
    {
        return;
    }
    StrBuilder sb = sb_init(arena);
    sb_append_cstr(
        &sb,
        "{\"jsonrpc\":\"2.0\",\"method\":\"$/progress\",\"params\":{"
        "\"token\":"
    );
    sb_append_str(&sb, token_raw);
    sb_append_cstr(&sb, ",\"value\":{\"kind\":\"begin\",\"title\":");
    sb_append_json_str(&sb, str_from_cstr(title != nullptr ? title : ""));
    sb_append_cstr(&sb, ",\"cancellable\":false");
    if (message != nullptr && message[0] != '\0')
    {
        sb_append_cstr(&sb, ",\"message\":");
        sb_append_json_str(&sb, str_from_cstr(message));
    }
    if (has_pct)
    {
        sb_append_fmt(&sb, ",\"percentage\":%u", pct > 100 ? 100 : pct);
    }
    sb_append_cstr(&sb, "}}}");
    lsp_send(sb_as_str(&sb));
}

static void lsp_send_progress_report(
    Arena      *arena,
    Str         token_raw,
    const char *message,
    bool        has_pct,
    u32         pct
)
{
    if (token_raw.len == 0)
    {
        return;
    }
    StrBuilder sb = sb_init(arena);
    sb_append_cstr(
        &sb,
        "{\"jsonrpc\":\"2.0\",\"method\":\"$/progress\",\"params\":{"
        "\"token\":"
    );
    sb_append_str(&sb, token_raw);
    sb_append_cstr(
        &sb,
        ",\"value\":{\"kind\":\"report\",\"cancellable\":false"
    );
    if (message != nullptr && message[0] != '\0')
    {
        sb_append_cstr(&sb, ",\"message\":");
        sb_append_json_str(&sb, str_from_cstr(message));
    }
    if (has_pct)
    {
        sb_append_fmt(&sb, ",\"percentage\":%u", pct > 100 ? 100 : pct);
    }
    sb_append_cstr(&sb, "}}}");
    lsp_send(sb_as_str(&sb));
}

static void
lsp_send_progress_end(Arena *arena, Str token_raw, const char *message)
{
    if (token_raw.len == 0)
    {
        return;
    }
    StrBuilder sb = sb_init(arena);
    sb_append_cstr(
        &sb,
        "{\"jsonrpc\":\"2.0\",\"method\":\"$/progress\",\"params\":{"
        "\"token\":"
    );
    sb_append_str(&sb, token_raw);
    sb_append_cstr(&sb, ",\"value\":{\"kind\":\"end\"");
    if (message != nullptr && message[0] != '\0')
    {
        sb_append_cstr(&sb, ",\"message\":");
        sb_append_json_str(&sb, str_from_cstr(message));
    }
    sb_append_cstr(&sb, "}}}");
    lsp_send(sb_as_str(&sb));
}

typedef struct
{
    char **paths;
    usize  count;
    usize  cap;
} WsFileList;

static void
ws_collect_dir_files(const char *dir_path, WsFileList *out, u32 depth)
{
    if (depth >= 64 || out->count >= WS_MAX_FILES)
    {
        return;
    }
    DIR *dir = opendir(dir_path);
    if (dir == nullptr)
    {
        return;
    }
    struct dirent *ent = nullptr;
    while ((ent = readdir(dir)) != nullptr && out->count < WS_MAX_FILES)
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
            ws_collect_dir_files(child, out, depth + 1);
        }
        else if (S_ISREG(stbuf.st_mode))
        {
            usize len = strlen(name);
            if (len > 4 && strcmp(name + len - 4, ".tnc") == 0)
            {
                if (out->count >= out->cap)
                {
                    usize  ncap = out->cap == 0 ? 64 : out->cap * 2;
                    char **g    = (char **)
                        realloc((void *)out->paths, ncap * sizeof(char *));
                    if (g == nullptr)
                    {
                        break;
                    }
                    out->paths = g;
                    out->cap   = ncap;
                }
                usize clen = (usize)n;
                char *cpy  = (char *)malloc(clen + 1);
                if (cpy != nullptr)
                {
                    memcpy(cpy, child, clen + 1);
                    out->paths[out->count++] = cpy;
                }
            }
        }
    }
    (void)closedir(dir);
}

static void ws_ensure_indexed_with_token(LspState *st, Str work_done_token_raw)
{
    if (st->ws_indexed)
    {
        return;
    }
    if (st->workspace_folder_count == 0 &&
        (st->workspace_root == nullptr || st->workspace_root[0] == '\0'))
    {
        return;
    }
    st->ws_indexed = true;

    bool emit_prog = work_done_token_raw.len > 0;
    if (!emit_prog)
    {
        usize budget = 0;
        if (st->workspace_folder_count > 0)
        {
            for (usize i = 0; i < st->workspace_folder_count; i++)
            {
                ws_scan_dir(st, st->workspace_folders[i], &budget, 0);
            }
        }
        else
        {
            ws_scan_dir(st, st->workspace_root, &budget, 0);
        }
        return;
    }

    Arena prog_arena = arena_create(kb(16));
    Str   tok_raw    = work_done_token_raw;

    lsp_send_progress_begin(
        &prog_arena,
        tok_raw,
        "Indexing Tinoc workspace",
        "Scanning workspace files",
        true,
        0
    );

    WsFileList files = {};
    if (st->workspace_folder_count > 0)
    {
        for (usize i = 0; i < st->workspace_folder_count; i++)
        {
            ws_collect_dir_files(st->workspace_folders[i], &files, 0);
        }
    }
    else
    {
        ws_collect_dir_files(st->workspace_root, &files, 0);
    }

    u32 last_reported_pct = 0;
    for (usize i = 0; i < files.count; i++)
    {
        ws_scan_file(st, files.paths[i]);
        u32 pct = (u32)(((i + 1) * 100) / files.count);
        if (pct > last_reported_pct &&
            (files.count <= 20 || pct >= last_reported_pct + 10 ||
             i + 1 == files.count))
        {
            ArenaTemp tmp = arena_temp_begin(&prog_arena);
            char      msg[64];
            (void)snprintf(
                msg,
                sizeof(msg),
                "Indexed %zu/%zu files",
                i + 1,
                files.count
            );
            lsp_send_progress_report(&prog_arena, tok_raw, msg, true, pct);
            arena_temp_end(tmp);
            last_reported_pct = pct;
        }
        free(files.paths[i]);
    }
    free((void *)files.paths);

    lsp_send_progress_end(&prog_arena, tok_raw, "Workspace indexed");
    arena_destroy(&prog_arena);
}

static void ws_ensure_indexed(LspState *st)
{
    ws_ensure_indexed_with_token(st, STR_EMPTY);
}

static void lsp_handle_workspace_symbol(
    Arena    *req_arena,
    LspState *st,
    Str       query,
    Str       work_done_token_raw,
    Str       id_raw
)
{
    StrBuilder sb = sb_init(req_arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);
    sb_append_cstr(&sb, ",\"result\":[");

    bool was_indexed = st->ws_indexed;
    ws_ensure_indexed_with_token(st, work_done_token_raw);
    bool emit_sym_prog = was_indexed && work_done_token_raw.len > 0;
    if (emit_sym_prog)
    {
        lsp_send_progress_begin(
            req_arena,
            work_done_token_raw,
            "Searching workspace symbols",
            "Scanning symbols",
            true,
            0
        );
    }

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
            if (emit_sym_prog)
            {
                lsp_send_progress_end(
                    req_arena,
                    work_done_token_raw,
                    "Cancelled"
                );
            }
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

    for (usize fi = 0; fi < st->ws_file_count && emitted < 256; fi++)
    {
        const WsFileEntry *wf = &st->ws_files[fi];
        if (wf->path == nullptr ||
            strmap_get_ptr(&open_paths, str_from_cstr(wf->path)) != nullptr)
        {
            continue;
        }
        for (usize si = 0; si < wf->sym_count && emitted < 256; si++)
        {
            const WsSymbol *ws = &wf->syms[si];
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
    }

    arena_destroy(&scratch);

    if (emit_sym_prog)
    {
        lsp_send_progress_report(
            req_arena,
            work_done_token_raw,
            "Matching symbols",
            true,
            100
        );
        lsp_send_progress_end(
            req_arena,
            work_done_token_raw,
            "Workspace symbol search complete"
        );
    }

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
    usize overflow        = 0;

    bool in_str  = false;
    bool in_chr  = false;
    bool in_lcom = false;
    bool in_bcom = false;

    for (usize i = 0; i < off; i++)
    {
        char ch   = doc->text[i];
        char next = (char)((i + 1 < off) ? doc->text[i + 1] : '\0');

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
            if (sp < 64 && overflow == 0)
            {
                open_stack[sp]  = i;
                comma_stack[sp] = 0;
                kind_stack[sp]  = ch;
                sp++;
            }
            else
            {
                overflow++;
            }
        }
        else if (ch == ')' || ch == ']' || ch == '}')
        {
            char want = (char)((ch == ')') ? '(' : ((ch == ']') ? '[' : '{'));
            if (overflow > 0)
            {
                overflow--;
            }
            else if (sp > 0)
            {
                if (kind_stack[sp - 1] == want)
                {
                    sp--;
                }
                else
                {
                    usize k = sp;
                    while (k > 0 && kind_stack[k - 1] != want)
                    {
                        k--;
                    }
                    if (k > 0)
                    {
                        sp = k - 1;
                    }
                }
            }
        }
        else if (ch == ',' && overflow == 0 && sp > 0 &&
                 kind_stack[sp - 1] == '(')
        {
            comma_stack[sp - 1]++;
        }
        else if (ch == ';')
        {
            sp       = 0;
            overflow = 0;
        }
    }

    if (overflow == 0 && sp > 0 && kind_stack[sp - 1] == '(')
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

    Str  sig_label              = STR_EMPTY;
    Str  sig_doc                = STR_EMPTY;
    bool skip_first_paren_group = false;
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
            { "enum_name", "@enum_name(val): str" },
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
            { "is_fn", "@is_fn(T): bool" },
            { "is_void", "@is_void(T): bool" },
            { "has_field", "@has_field(T, field_name): bool" },
            { "has_decl", "@has_decl(T, name): bool" },
            { "offset_of", "@offset_of(T, field_name): usize" },
            { "type_of", "@type_of(expr): str" },
            { "compile_warn", "@compile_warn(msg): void" },
            { "fields_of", "@fields_of(T)" },
            { "field", "@field(expr, name)" },
            { "type_name", "@type_name(T): str" },
            { "has_feature", "@has_feature(name): bool" },
            { "target_os", "@target_os(): str" },
            { "target_arch", "@target_arch(): str" },
            { "target_pointer_width", "@target_pointer_width(): usize" },
            { "target_endian", "@target_endian(): str" },
            { "build_profile", "@build_profile(): str" },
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
    else if (callee.len > 0 && doc->path != nullptr)
    {
        Str doc_path = { .ptr = doc->path, .len = strlen(doc->path) };

        // 1. Dotted call: module (`vec.add(`), UFCS (`Vec2.scale(`,
        // `Option(i32).some(`, `geo.Vec2.new(`), or receiver dot-call
        // (`v.scale(`)
        if (doc->has_index && name_start > 0 &&
            doc->text[name_start - 1] == '.')
        {
            usize dot_off  = name_start - 1;
            usize ns_start = dot_off;
            while (ns_start > 0 && (is_ident_char(doc->text[ns_start - 1]) ||
                                    doc->text[ns_start - 1] == '.'))
            {
                ns_start--;
            }
            Str ns_chain =
                str_from_parts(doc->text + ns_start, dot_off - ns_start);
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
                            !e->is_assoc && str_eq(e->name, callee))
                        {
                            sig_label = e->hover;
                            sig_doc   = e->doc;
                            break;
                        }
                    }
                }
            }

            // 1b. Type / UFCS call (`Vec2.scale(`, `Option(i32).some(`,
            // `geo.Vec2.scale(`)
            if (sig_label.len == 0)
            {
                Str tns   = STR_EMPTY;
                Str tname = STR_EMPTY;
                if (lsp_extract_type_target_before_dot(
                        doc->text,
                        dot_off,
                        &tns,
                        &tname
                    ))
                {
                    Str  tmod = tns.len > 0
                                    ? lsp_resolve_ns_chain(doc, doc_path, tns)
                                    : STR_EMPTY;
                    bool shadowed =
                        (tns.len == 0 && dot_off > 0 &&
                         doc->text[dot_off - 1] != ')' &&
                         lsp_find_var_type(doc, doc_path, tname, line).len > 0);
                    if (!shadowed && (tns.len == 0 || tmod.len > 0))
                    {
                        usize                  mcount = 0;
                        const LspEntry *const *members =
                            lsp_index_find_members_by_owner(
                                &doc->index,
                                tname,
                                &mcount
                            );
                        for (usize mi = 0; mi < mcount; mi++)
                        {
                            const LspEntry *e = members[mi];
                            if (!e->is_def || e->kind != LSP_SYM_PROC ||
                                !e->is_assoc || !str_eq(e->name, callee))
                            {
                                continue;
                            }
                            if (tmod.len > 0 && !str_eq(e->path, tmod))
                            {
                                continue;
                            }
                            if (e->recv_kind != RECV_NONE)
                            {
                                sig_label =
                                    lsp_format_ufcs_signature(req_arena, e);
                            }
                            else
                            {
                                sig_label = e->hover;
                                // Generic assoc proc `proc FixedStack($T, $N:
                                // usize).init(...)` has a generic param group
                                // before `.name(`
                                const char *first_lp =
                                    (sig_label.len > 0 &&
                                     sig_label.ptr != nullptr)
                                        ? (const char *)memchr(
                                              sig_label.ptr,
                                              '(',
                                              sig_label.len
                                          )
                                        : nullptr;
                                const char *dot_p = (sig_label.len > 0 &&
                                                     sig_label.ptr != nullptr)
                                                        ? (const char *)memchr(
                                                              sig_label.ptr,
                                                              '.',
                                                              sig_label.len
                                                          )
                                                        : nullptr;
                                if (first_lp != nullptr && dot_p != nullptr &&
                                    first_lp < dot_p && dot_p > sig_label.ptr &&
                                    dot_p[-1] == ')')
                                {
                                    skip_first_paren_group = true;
                                }
                            }
                            sig_doc = e->doc;
                            break;
                        }
                    }
                }
            }

            // 1c. Value / receiver dot-call (`v.scale(`, `p.write_xy(`,
            // `opt.map(`)
            if (sig_label.len == 0)
            {
                Str rty =
                    lsp_resolve_receiver_type(doc, doc_path, line, dot_off, 0);
                if (rty.len > 0)
                {
                    Str   owners[2] = { lsp_strip_type_wrappers(rty),
                                        lsp_unwrap_base_type(rty) };
                    usize n_owners  = str_eq(owners[0], owners[1]) ? 1 : 2;
                    for (usize oi = 0; oi < n_owners && sig_label.len == 0;
                         oi++)
                    {
                        usize                  mcount = 0;
                        const LspEntry *const *members =
                            lsp_index_find_members_by_owner(
                                &doc->index,
                                owners[oi],
                                &mcount
                            );
                        for (usize mi = 0; mi < mcount; mi++)
                        {
                            const LspEntry *e = members[mi];
                            if (e->is_def && e->kind == LSP_SYM_PROC &&
                                e->is_assoc && e->recv_kind != RECV_NONE &&
                                str_eq(e->name, callee))
                            {
                                sig_label              = e->hover;
                                sig_doc                = e->doc;
                                skip_first_paren_group = true;
                                break;
                            }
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
                        (e->kind == LSP_SYM_PROC && !e->is_assoc) ||
                        ((e->kind == LSP_SYM_STRUCT ||
                          e->kind == LSP_SYM_UNION || e->kind == LSP_SYM_ENUM ||
                          e->kind == LSP_SYM_ALIAS ||
                          e->kind == LSP_SYM_GLOBAL) &&
                         e->hover.len > 0 && e->hover.ptr != nullptr &&
                         memchr(e->hover.ptr, '(', e->hover.len) != nullptr);
                    if (is_callable_decl)
                    {
                        sig_label = e->hover;
                        sig_doc   = e->doc;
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

        // 3. Imported or workspace open-doc proc fallback (O(1))
        if (sig_label.len == 0 && doc->has_index)
        {
            usize                  dcount = 0;
            const LspEntry *const *defs =
                lsp_index_find_defs_by_name(&doc->index, callee, &dcount);
            for (usize di = 0; di < dcount; di++)
            {
                if (defs[di]->is_def && defs[di]->kind == LSP_SYM_PROC &&
                    !defs[di]->is_assoc)
                {
                    sig_label = defs[di]->hover;
                    sig_doc   = defs[di]->doc;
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
                usize                  dcount = 0;
                const LspEntry *const *defs =
                    lsp_index_find_defs_by_name(&d->index, callee, &dcount);
                for (usize k = 0; k < dcount; k++)
                {
                    if (defs[k]->is_def && defs[k]->kind == LSP_SYM_PROC &&
                        !defs[k]->is_assoc)
                    {
                        sig_label = defs[k]->hover;
                        sig_doc   = defs[k]->doc;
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
    if (sig_doc.len > 0)
    {
        sb_append_cstr(
            &sb,
            ",\"documentation\":{\"kind\":\"markdown\",\"value\":"
        );
        sb_append_json_str(&sb, sig_doc);
        sb_append_char(&sb, '}');
    }
    sb_append_cstr(&sb, ",\"parameters\":[");

    const char *lp    = nullptr;
    const char *rp    = nullptr;
    int         pd    = 0;
    usize       start = 0;
    if (skip_first_paren_group)
    {
        int  spd    = 0;
        bool saw_lp = false;
        for (usize i = 0; i < sig_label.len; i++)
        {
            if (sig_label.ptr[i] == '(')
            {
                saw_lp = true;
                spd++;
            }
            else if (sig_label.ptr[i] == ')' && saw_lp)
            {
                spd--;
                if (spd == 0)
                {
                    start = i + 1;
                    break;
                }
            }
        }
    }
    for (usize i = start; i < sig_label.len; i++)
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
    // Detect receiver proc `...proc (self: ...) name(...)` or generic assoc
    // `...proc Type($T).name(...)` where the first `(...)` is NOT the param
    // list
    usize start = 0;
    {
        const char *first_lp = nullptr;
        const char *first_rp = nullptr;
        int         pd       = 0;
        for (usize i = 0; i < hover.len; i++)
        {
            if (hover.ptr[i] == '(')
            {
                if (pd == 0 && first_lp == nullptr)
                {
                    first_lp = hover.ptr + i;
                }
                pd++;
            }
            else if (hover.ptr[i] == ')')
            {
                pd--;
                if (pd == 0 && first_lp != nullptr)
                {
                    first_rp = hover.ptr + i;
                    break;
                }
            }
        }
        if (first_rp != nullptr)
        {
            // If `)` is followed by `.` (Type($T).method) or ` ident(`
            // (receiver proc), skip the first paren group!
            const char *after = first_rp + 1;
            const char *hend  = hover.ptr + hover.len;
            while (after < hend && (*after == ' ' || *after == '\t'))
            {
                after++;
            }
            if (after < hend && (*after == '.' || is_ident_char(*after)))
            {
                start = (usize)(after - hover.ptr);
            }
        }
    }

    const char *lp = nullptr;
    const char *rp = nullptr;
    int         pd = 0;
    for (usize i = start; i < hover.len; i++)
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
        if (rp - p >= 4 && memcmp(p, "mut ", 4) == 0)
        {
            p += 4;
            while (p < rp && (*p == ' ' || *p == '\t'))
            {
                p++;
            }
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

    if (doc != nullptr && doc->text != nullptr && doc->path != nullptr &&
        doc->has_index)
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
                            char nxt = (char)((off + 1 < doc->text_len)
                                                  ? doc->text[off + 1]
                                                  : 0);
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

static int lsp_cmp_import_lines(const void *a, const void *b)
{
    const Str *sa = (const Str *)a;
    const Str *sb = (const Str *)b;
    bool a_st     = (sa->len >= 11 && memcmp(sa->ptr, "import std.", 11) == 0);
    bool b_st     = (sb->len >= 11 && memcmp(sb->ptr, "import std.", 11) == 0);
    if (a_st != b_st)
    {
        return a_st ? -1 : 1;
    }
    usize mlen = sa->len < sb->len ? sa->len : sb->len;
    int   c    = mlen > 0 ? memcmp(sa->ptr, sb->ptr, mlen) : 0;
    if (c != 0)
    {
        return c;
    }
    return sa->len < sb->len ? -1 : (sa->len > sb->len ? 1 : 0);
}

static void lsp_handle_code_action(
    Arena        *req_arena,
    LspState     *st,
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

    if (doc != nullptr && doc->text != nullptr)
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
                (doc->path == nullptr || strcmp(cap->path, doc->path) != 0))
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

            // 3. W001 unused variable quickfix: prefix with '_'
            if (strcmp(cap->code, "W001") == 0 &&
                cap->line >= range_start_line && cap->line <= range_end_line)
            {
                if (!first)
                {
                    sb_append_char(&sb, ',');
                }
                first = false;
                sb_append_cstr(
                    &sb,
                    "{\"title\":\"Prefix with '_' to silence unused "
                    "variable\",\"kind\":\"quickfix\","
                    "\"isPreferred\":true,\"edit\":{\"changes\":{"
                );
                sb_append_json_str(&sb, uri);
                sb_append_fmt(
                    &sb,
                    ":[{\"range\":{\"start\":{\"line\":%u,"
                    "\"character\":%u},"
                    "\"end\":{\"line\":%u,\"character\":%u}},"
                    "\"newText\":\"_\"}]}}}",
                    cap->line,
                    cap->col,
                    cap->line,
                    cap->col
                );
            }

            // 4. Auto-import quickfix for undeclared identifier / unknown type
            if (cap->line >= range_start_line && cap->line <= range_end_line &&
                (strstr(cap->message, "undeclared") != nullptr ||
                 strstr(cap->message, "unknown type") != nullptr ||
                 strstr(cap->message, "unknown struct") != nullptr ||
                 strstr(cap->message, "undefined") != nullptr))
            {
                usize s_off = lsp_pos_to_offset(
                    doc->text,
                    doc->text_len,
                    cap->line,
                    cap->col
                );
                usize e_off = lsp_pos_to_offset(
                    doc->text,
                    doc->text_len,
                    cap->end_line,
                    cap->end_col
                );
                Str ident = STR_EMPTY;
                if (e_off > s_off && e_off <= doc->text_len)
                {
                    Str cand = str_from_parts(doc->text + s_off, e_off - s_off);
                    if (lsp_is_valid_ident(cand))
                    {
                        ident = cand;
                    }
                }
                if (ident.len > 0 && st != nullptr && doc->path != nullptr)
                {
                    ws_ensure_indexed(st);
                    u32 ins_line =
                        lsp_find_import_insert_line(doc->text, doc->text_len);
                    const char *doc_root =
                        lsp_workspace_root_for_path(st, doc->path);
                    Arena  scratch   = arena_create(kb(16));
                    StrMap seen_mods = strmap_init(&scratch);

                    for (usize fi = 0; fi < st->ws_file_count; fi++)
                    {
                        const WsFileEntry *wf = &st->ws_files[fi];
                        if (wf->path == nullptr || wf->mod_path == nullptr ||
                            wf->mod_path[0] == '\0' ||
                            strcmp(wf->path, doc->path) == 0)
                        {
                            continue;
                        }
                        const char *wf_root =
                            lsp_workspace_root_for_path(st, wf->path);
                        bool same_pkg =
                            (doc_root != nullptr && wf_root != nullptr &&
                             strcmp(doc_root, wf_root) == 0);
                        Str mod_str = str_from_cstr(wf->mod_path);
                        if (strmap_get_ptr(&seen_mods, mod_str) != nullptr)
                        {
                            continue;
                        }
                        for (usize si = 0; si < wf->sym_count; si++)
                        {
                            const WsSymbol *ws = &wf->syms[si];
                            if (!ws->is_pub && !(ws->is_pkg && same_pkg))
                            {
                                continue;
                            }
                            if (!str_eq(ws->name, ident))
                            {
                                continue;
                            }
                            strmap_put_ptr(&seen_mods, mod_str, (void *)1);

                            ArenaTemp  tmp   = arena_temp_begin(&scratch);
                            StrBuilder title = sb_init(&scratch);
                            sb_append_cstr(&title, "Import '");
                            sb_append_str(&title, ident);
                            sb_append_cstr(&title, "' from ");
                            sb_append_str(&title, mod_str);

                            StrBuilder imp_txt = sb_init(&scratch);
                            sb_append_cstr(&imp_txt, "import ");
                            sb_append_str(&imp_txt, mod_str);
                            sb_append_cstr(&imp_txt, " : ");
                            sb_append_str(&imp_txt, ident);
                            sb_append_cstr(&imp_txt, ";\n");

                            if (!first)
                            {
                                sb_append_char(&sb, ',');
                            }
                            first = false;
                            sb_append_cstr(&sb, "{\"title\":");
                            sb_append_json_str(&sb, sb_as_str(&title));
                            sb_append_cstr(
                                &sb,
                                ",\"kind\":\"quickfix\","
                                "\"edit\":{\"changes\":{"
                            );
                            sb_append_json_str(&sb, uri);
                            sb_append_fmt(
                                &sb,
                                ":[{\"range\":{\"start\":{\"line\":%u,"
                                "\"character\":0},"
                                "\"end\":{\"line\":%u,\"character\":0}},"
                                "\"newText\":",
                                ins_line,
                                ins_line
                            );
                            sb_append_json_str(&sb, sb_as_str(&imp_txt));
                            sb_append_cstr(&sb, "}]}}}");
                            arena_temp_end(tmp);
                            break;
                        }
                    }
                    arena_destroy(&scratch);
                }
            }
        }

        // 5. Organize imports (source.organizeImports)
        {
            Arena scratch             = arena_create(kb(32));
            Str  *imp_lines           = nullptr;
            usize imp_count           = 0;
            usize imp_cap             = 0;
            u32   first_ln            = 0;
            u32   last_ln             = 0;
            bool  has_imp             = false;
            bool  uses_crlf           = false;
            bool  in_block_comment    = false;
            bool  in_multiline_import = false;
            usize orig_start_off      = 0;
            usize orig_end_off        = 0;

            usize i    = 0;
            u32   line = 0;
            while (i < doc->text_len)
            {
                usize ls = i;
                while (i < doc->text_len && doc->text[i] != '\n')
                {
                    i++;
                }
                usize le = i;
                if (le > ls && doc->text[le - 1] == '\r')
                {
                    if (i < doc->text_len && doc->text[i] == '\n')
                    {
                        uses_crlf = true;
                    }
                    le--;
                }
                usize p           = ls;
                bool  had_comment = in_block_comment;
                while (p < le)
                {
                    if (in_block_comment)
                    {
                        if (p + 1 < le && doc->text[p] == '*' &&
                            doc->text[p + 1] == '/')
                        {
                            in_block_comment = false;
                            p += 2;
                            continue;
                        }
                        p++;
                        continue;
                    }
                    if (doc->text[p] == ' ' || doc->text[p] == '\t')
                    {
                        p++;
                        continue;
                    }
                    if (p + 1 < le && doc->text[p] == '/' &&
                        doc->text[p + 1] == '*')
                    {
                        in_block_comment = true;
                        had_comment      = true;
                        p += 2;
                        continue;
                    }
                    break;
                }
                usize q = le;
                while (q > p &&
                       (doc->text[q - 1] == ' ' || doc->text[q - 1] == '\t'))
                {
                    q--;
                }
                if (in_multiline_import)
                {
                    for (usize s = p; s < le;)
                    {
                        if (in_block_comment)
                        {
                            if (s + 1 < le && doc->text[s] == '*' &&
                                doc->text[s + 1] == '/')
                            {
                                in_block_comment = false;
                                s += 2;
                            }
                            else
                            {
                                s++;
                            }
                        }
                        else if (s + 1 < le && doc->text[s] == '/' &&
                                 doc->text[s + 1] == '/')
                        {
                            break;
                        }
                        else if (s + 1 < le && doc->text[s] == '/' &&
                                 doc->text[s + 1] == '*')
                        {
                            in_block_comment = true;
                            s += 2;
                        }
                        else
                        {
                            if (doc->text[s] == ';')
                            {
                                in_multiline_import = false;
                            }
                            s++;
                        }
                    }
                }
                else if (p == le)
                {
                    if (has_imp && had_comment)
                    {
                        break;
                    }
                }
                else if (p + 1 < le && doc->text[p] == '/' &&
                         doc->text[p + 1] == '/')
                {
                    if (has_imp)
                    {
                        break;
                    }
                }
                else if (!had_comment && q > p + 7 &&
                         memcmp(doc->text + p, "import ", 7) == 0 &&
                         doc->text[q - 1] == ';')
                {
                    bool single_imp = true;
                    for (usize s = p + 7; s + 1 < q; s++)
                    {
                        if (doc->text[s] == ';' ||
                            (s + 2 < q && doc->text[s] == '/' &&
                             (doc->text[s + 1] == '/' ||
                              doc->text[s + 1] == '*')))
                        {
                            single_imp = false;
                            break;
                        }
                    }
                    if (!single_imp)
                    {
                        break;
                    }
                    if (imp_count >= imp_cap)
                    {
                        usize ncap = imp_cap == 0 ? 16 : imp_cap * 2;
                        Str  *g = (Str *)realloc(imp_lines, ncap * sizeof(Str));
                        if (g == nullptr)
                        {
                            break;
                        }
                        imp_lines = g;
                        imp_cap   = ncap;
                    }
                    if (!has_imp)
                    {
                        has_imp        = true;
                        first_ln       = line;
                        orig_start_off = ls;
                    }
                    last_ln      = line;
                    orig_end_off = le;
                    imp_lines[imp_count++] =
                        str_from_parts(doc->text + p, q - p);
                }
                else if (!has_imp && p + 7 <= le &&
                         memcmp(doc->text + p, "import ", 7) == 0)
                {
                    bool found_semi = false;
                    for (usize s = p + 7; s < le;)
                    {
                        if (in_block_comment)
                        {
                            if (s + 1 < le && doc->text[s] == '*' &&
                                doc->text[s + 1] == '/')
                            {
                                in_block_comment = false;
                                s += 2;
                            }
                            else
                            {
                                s++;
                            }
                        }
                        else if (s + 1 < le && doc->text[s] == '/' &&
                                 doc->text[s + 1] == '/')
                        {
                            break;
                        }
                        else if (s + 1 < le && doc->text[s] == '/' &&
                                 doc->text[s + 1] == '*')
                        {
                            in_block_comment = true;
                            s += 2;
                        }
                        else
                        {
                            if (doc->text[s] == ';')
                            {
                                found_semi = true;
                            }
                            s++;
                        }
                    }
                    if (!found_semi)
                    {
                        in_multiline_import = true;
                    }
                }
                else
                {
                    // Stop at first non-import top-level declaration/statement
                    break;
                }
                if (i < doc->text_len && doc->text[i] == '\n')
                {
                    i++;
                }
                line++;
            }

            if (imp_count >= 1)
            {
                qsort(imp_lines, imp_count, sizeof(Str), lsp_cmp_import_lines);
                StrBuilder org = sb_init(&scratch);
                for (usize k = 0; k < imp_count; k++)
                {
                    if (k > 0 && str_eq(imp_lines[k], imp_lines[k - 1]))
                    {
                        continue;
                    }
                    if (org.len > 0)
                    {
                        if (uses_crlf)
                        {
                            sb_append_cstr(&org, "\r\n");
                        }
                        else
                        {
                            sb_append_char(&org, '\n');
                        }
                    }
                    sb_append_str(&org, imp_lines[k]);
                }
                Str org_str  = sb_as_str(&org);
                Str orig_str = str_from_parts(
                    doc->text + orig_start_off,
                    orig_end_off - orig_start_off
                );
                if (!str_eq(org_str, orig_str))
                {
                    u32 end_col =
                        lsp_line_utf16_len(doc->text, doc->text_len, last_ln);
                    if (!first)
                    {
                        sb_append_char(&sb, ',');
                    }
                    sb_append_cstr(
                        &sb,
                        "{\"title\":\"Organize imports\","
                        "\"kind\":\"source.organizeImports\","
                        "\"edit\":{\"changes\":{"
                    );
                    sb_append_json_str(&sb, uri);
                    sb_append_fmt(
                        &sb,
                        ":[{\"range\":{\"start\":{\"line\":%u,"
                        "\"character\":0},"
                        "\"end\":{\"line\":%u,\"character\":%u}},"
                        "\"newText\":",
                        first_ln,
                        last_ln,
                        end_col
                    );
                    sb_append_json_str(&sb, org_str);
                    sb_append_cstr(&sb, "}]}}}");
                }
            }
            free(imp_lines);
            arena_destroy(&scratch);
        }
    }
    sb_append_cstr(&sb, "]}");
    lsp_send(sb_as_str(&sb));
}

static bool lsp_is_valid_ident_str(Str s)
{
    if (s.len == 0 || (!isalpha((unsigned char)s.ptr[0]) && s.ptr[0] != '_'))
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
    return true;
}

static bool lsp_is_valid_mod_spec(Str s)
{
    if (s.len == 0)
    {
        return false;
    }
    usize i = 0;
    while (i < s.len && s.ptr[i] == '.')
    {
        i++;
    }
    if (i >= s.len)
    {
        return false;
    }
    bool expect_ident = true;
    for (; i < s.len; i++)
    {
        char c = s.ptr[i];
        if (expect_ident)
        {
            if (!isalpha((unsigned char)c) && c != '_')
            {
                return false;
            }
            expect_ident = false;
        }
        else if (c == '.')
        {
            expect_ident = true;
        }
        else if (!is_ident_char(c))
        {
            return false;
        }
    }
    return !expect_ident;
}

static void lsp_handle_completion_resolve(
    Arena         *req_arena,
    LspState      *st,
    const JsonVal *params,
    Str            id_raw
)
{
    StrBuilder sb = sb_init(req_arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);
    sb_append_cstr(&sb, ",\"result\":");

    if (params == nullptr || params->kind != JSON_OBJ || params->raw.len < 2)
    {
        sb_append_cstr(&sb, "null}");
        lsp_send(sb_as_str(&sb));
        return;
    }

    const JsonVal *data = json_obj_get(params, "data");
    const JsonVal *uri  = json_obj_get(data, "uri");
    const JsonVal *sym  = json_obj_get(data, "sym");
    const JsonVal *mod  = json_obj_get(data, "mod");

    if (uri != nullptr && uri->kind == JSON_STR && uri->sval.len > 0 &&
        sym != nullptr && sym->kind == JSON_STR &&
        lsp_is_valid_ident_str(sym->sval) && mod != nullptr &&
        mod->kind == JSON_STR && lsp_is_valid_mod_spec(mod->sval) &&
        json_obj_get(params, "additionalTextEdits") == nullptr)
    {
        const LspDoc *doc = doc_find(st, uri->sval);
        u32           ins_line =
            (doc != nullptr && doc->text != nullptr)
                          ? lsp_find_import_insert_line(doc->text, doc->text_len)
                          : 0;

        // Trim trailing '}' from params->raw and append additionalTextEdits
        usize raw_end = params->raw.len;
        while (raw_end > 0 && (params->raw.ptr[raw_end - 1] == ' ' ||
                               params->raw.ptr[raw_end - 1] == '\t' ||
                               params->raw.ptr[raw_end - 1] == '\r' ||
                               params->raw.ptr[raw_end - 1] == '\n'))
        {
            raw_end--;
        }
        if (raw_end > 0 && params->raw.ptr[raw_end - 1] == '}')
        {
            raw_end--;
        }
        sb_append_str(&sb, str_from_parts(params->raw.ptr, raw_end));

        Arena      scratch  = arena_create(mod->sval.len + sym->sval.len + 64);
        StrBuilder imp_edit = sb_init(&scratch);
        sb_append_cstr(&imp_edit, "import ");
        sb_append_str(&imp_edit, mod->sval);
        sb_append_cstr(&imp_edit, " : ");
        sb_append_str(&imp_edit, sym->sval);
        sb_append_cstr(&imp_edit, ";\n");

        sb_append_fmt(
            &sb,
            ",\"additionalTextEdits\":[{\"range\":{"
            "\"start\":{\"line\":%u,\"character\":0},"
            "\"end\":{\"line\":%u,\"character\":0}},"
            "\"newText\":",
            ins_line,
            ins_line
        );
        sb_append_json_str(&sb, sb_as_str(&imp_edit));
        sb_append_cstr(&sb, "}]}");
        arena_destroy(&scratch);
    }
    else
    {
        sb_append_str(&sb, params->raw);
    }

    sb_append_char(&sb, '}');
    lsp_send(sb_as_str(&sb));
}

typedef struct WillRenameEdit WillRenameEdit;

struct WillRenameEdit
{
    WillRenameEdit *next;
    Str             path;
    u32             line;
    u32             col;
    u32             end_col;
    Str             new_text;
};

static void lsp_scan_text_for_import_rename(
    Arena           *scratch,
    Str              file_path,
    const char      *text,
    usize            len,
    Str              old_mod,
    Str              new_mod,
    WillRenameEdit **out_edits
)
{
    if (text == nullptr || len == 0 || old_mod.len == 0 || new_mod.len == 0)
    {
        return;
    }
    bool  in_block_comment = false;
    u32   line             = 0;
    usize i                = 0;
    while (i < len)
    {
        usize ls = i;
        while (i < len && text[i] != '\n')
        {
            i++;
        }
        usize le = i;
        if (le > ls && text[le - 1] == '\r')
        {
            le--;
        }
        usize p = ls;
        while (p < le)
        {
            if (in_block_comment)
            {
                if (p + 1 < le && text[p] == '*' && text[p + 1] == '/')
                {
                    in_block_comment = false;
                    p += 2;
                    continue;
                }
                p++;
                continue;
            }
            if (text[p] == ' ' || text[p] == '\t')
            {
                p++;
                continue;
            }
            if (p + 1 < le && text[p] == '/' && text[p + 1] == '*')
            {
                in_block_comment = true;
                p += 2;
                continue;
            }
            break;
        }
        if (!in_block_comment && p + 7 <= le &&
            memcmp(text + p, "import ", 7) == 0)
        {
            usize mp = p + 7;
            while (mp < le && (text[mp] == ' ' || text[mp] == '\t'))
            {
                mp++;
            }
            if (mp + old_mod.len <= le &&
                memcmp(text + mp, old_mod.ptr, old_mod.len) == 0)
            {
                usize after  = mp + old_mod.len;
                bool  ok_end = (after == le) || text[after] == ';' ||
                              text[after] == ':' || text[after] == '{' ||
                              text[after] == ' ' || text[after] == '\t' ||
                              (text[after] == '.' && after + 1 < le &&
                               text[after + 1] == '*');
                if (ok_end)
                {
                    u32 col = lsp_utf8_to_utf16_cols(text + ls, mp - ls);
                    u32 w   = lsp_utf8_to_utf16_cols(old_mod.ptr, old_mod.len);
                    WillRenameEdit *ed = arena_push(scratch, WillRenameEdit);
                    *ed                = (WillRenameEdit){
                                       .next     = *out_edits,
                                       .path     = arena_push_str(scratch, file_path),
                                       .line     = line,
                                       .col      = col,
                                       .end_col  = col + w,
                                       .new_text = arena_push_str(scratch, new_mod),
                    };
                    *out_edits = ed;
                }
            }
        }
        for (usize s = p; s < le;)
        {
            if (in_block_comment)
            {
                if (s + 1 < le && text[s] == '*' && text[s + 1] == '/')
                {
                    in_block_comment = false;
                    s += 2;
                }
                else
                {
                    s++;
                }
            }
            else if (s + 1 < le && text[s] == '/' && text[s + 1] == '/')
            {
                break;
            }
            else if (s + 1 < le && text[s] == '/' && text[s + 1] == '*')
            {
                in_block_comment = true;
                s += 2;
            }
            else if (text[s] == '"' || text[s] == '\'')
            {
                char qch = text[s++];
                while (s < le && text[s] != qch)
                {
                    if (text[s] == '\\' && s + 1 < le)
                    {
                        s += 2;
                    }
                    else
                    {
                        s++;
                    }
                }
                if (s < le)
                {
                    s++;
                }
            }
            else
            {
                s++;
            }
        }
        if (i < len && text[i] == '\n')
        {
            i++;
        }
        line++;
    }
}

static void lsp_handle_will_rename_files(
    Arena         *req_arena,
    LspState      *st,
    const JsonVal *params,
    Str            id_raw
)
{
    StrBuilder sb = sb_init(req_arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);

    const JsonVal *files = json_obj_get(params, "files");
    if (files == nullptr || files->kind != JSON_ARR || files->items == nullptr)
    {
        sb_append_cstr(&sb, ",\"result\":null}");
        lsp_send(sb_as_str(&sb));
        return;
    }

    Arena           scratch     = arena_create(kb(64));
    Arena           edits_arena = arena_create(kb(16));
    WillRenameEdit *edits       = nullptr;
    StrMap          open_paths  = strmap_init(&scratch);
    for (usize di = 0; di < st->count; di++)
    {
        const LspDoc *d = &st->docs[di];
        if (d->path != nullptr && d->text != nullptr)
        {
            strmap_put_ptr(&open_paths, str_from_cstr(d->path), (void *)1);
        }
    }

    usize file_count = 0;
    for (const JsonItem *it = files->items; it != nullptr && file_count < 256U;
         it                 = it->next, file_count++)
    {
        lsp_worker_peek_cancel(st);
        if (st->cancel_flag != 0)
        {
            arena_destroy(&edits_arena);
            arena_destroy(&scratch);
            lsp_send_cancelled(req_arena, id_raw);
            return;
        }
        ArenaTemp iter_tmp = arena_temp_begin(&scratch);

        const JsonVal *ou = json_obj_get(it->val, "oldUri");
        const JsonVal *nu = json_obj_get(it->val, "newUri");
        if (ou == nullptr || ou->kind != JSON_STR || nu == nullptr ||
            nu->kind != JSON_STR)
        {
            arena_temp_end(iter_tmp);
            continue;
        }
        char *old_path = uri_to_fs_path(ou->sval);
        char *new_path = uri_to_fs_path(nu->sval);
        if (old_path == nullptr || new_path == nullptr)
        {
            free(old_path);
            free(new_path);
            arena_temp_end(iter_tmp);
            continue;
        }
        usize olen = strlen(old_path);
        usize nlen = strlen(new_path);
        if (olen <= 4 || strcmp(old_path + olen - 4, ".tnc") != 0 ||
            nlen <= 4 || strcmp(new_path + nlen - 4, ".tnc") != 0)
        {
            free(old_path);
            free(new_path);
            arena_temp_end(iter_tmp);
            continue;
        }

        char *old_mod_c = ws_compute_mod_path(st, old_path);
        char *new_mod_c = ws_compute_mod_path(st, new_path);
        if (old_mod_c != nullptr && new_mod_c != nullptr &&
            strcmp(old_mod_c, new_mod_c) != 0)
        {
            Str old_mod = str_from_cstr(old_mod_c);
            Str new_mod = str_from_cstr(new_mod_c);

            for (usize di = 0; di < st->count; di++)
            {
                const LspDoc *d = &st->docs[di];
                if (d->path == nullptr || d->text == nullptr ||
                    strcmp(d->path, old_path) == 0)
                {
                    continue;
                }
                lsp_scan_text_for_import_rename(
                    &edits_arena,
                    str_from_cstr(d->path),
                    d->text,
                    d->text_len,
                    old_mod,
                    new_mod,
                    &edits
                );
            }

            ws_ensure_indexed(st);
            for (usize fi = 0; fi < st->ws_file_count; fi++)
            {
                lsp_worker_peek_cancel(st);
                if (st->cancel_flag != 0)
                {
                    free(old_mod_c);
                    free(new_mod_c);
                    free(old_path);
                    free(new_path);
                    arena_temp_end(iter_tmp);
                    arena_destroy(&edits_arena);
                    arena_destroy(&scratch);
                    lsp_send_cancelled(req_arena, id_raw);
                    return;
                }
                const WsFileEntry *wf = &st->ws_files[fi];
                if (wf->path == nullptr || strcmp(wf->path, old_path) == 0 ||
                    !lsp_path_within_any_root(st, wf->path) ||
                    strmap_get_ptr(&open_paths, str_from_cstr(wf->path)) !=
                        nullptr)
                {
                    continue;
                }
                usize f_len = 0;
                char *buf   = lsp_read_disk_file(wf->path, &f_len);
                if (buf != nullptr)
                {
                    lsp_scan_text_for_import_rename(
                        &edits_arena,
                        str_from_cstr(wf->path),
                        buf,
                        f_len,
                        old_mod,
                        new_mod,
                        &edits
                    );
                    free(buf);
                }
            }
        }
        free(old_mod_c);
        free(new_mod_c);
        free(old_path);
        free(new_path);
        arena_temp_end(iter_tmp);
    }

    if (edits == nullptr)
    {
        arena_destroy(&edits_arena);
        arena_destroy(&scratch);
        sb_append_cstr(&sb, ",\"result\":null}");
        lsp_send(sb_as_str(&sb));
        return;
    }

    StrMap emitted_paths = strmap_init(&scratch);
    bool   first_file    = true;
    if (st->cap_doc_changes)
    {
        sb_append_cstr(&sb, ",\"result\":{\"documentChanges\":[");
        for (const WillRenameEdit *f = edits; f != nullptr; f = f->next)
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
            sb_append_cstr(&sb, "{\"textDocument\":{\"uri\":");
            sb_append_json_str(&sb, uri);
            arena_temp_end(tmp);

            u64 d_idx = 0;
            if (strmap_get(&st->docs_by_path, f->path, &d_idx) &&
                d_idx < st->count && st->docs[d_idx].has_version)
            {
                sb_append_fmt(
                    &sb,
                    ",\"version\":%lld},\"edits\":[",
                    (long long)st->docs[d_idx].version
                );
            }
            else
            {
                sb_append_cstr(&sb, ",\"version\":null},\"edits\":[");
            }

            bool first_edit = true;
            for (const WillRenameEdit *ed = edits; ed != nullptr; ed = ed->next)
            {
                if (!str_eq(ed->path, f->path))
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
                    ed->line,
                    ed->col,
                    ed->line,
                    ed->end_col
                );
                sb_append_json_str(&sb, ed->new_text);
                sb_append_char(&sb, '}');
            }
            sb_append_cstr(&sb, "]}");
        }
        sb_append_cstr(&sb, "]}}");
    }
    else
    {
        sb_append_cstr(&sb, ",\"result\":{\"changes\":{");
        for (const WillRenameEdit *f = edits; f != nullptr; f = f->next)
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
            for (const WillRenameEdit *ed = edits; ed != nullptr; ed = ed->next)
            {
                if (!str_eq(ed->path, f->path))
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
                    ed->line,
                    ed->col,
                    ed->line,
                    ed->end_col
                );
                sb_append_json_str(&sb, ed->new_text);
                sb_append_char(&sb, '}');
            }
            sb_append_char(&sb, ']');
        }
        sb_append_cstr(&sb, "}}}");
    }

    arena_destroy(&edits_arena);
    arena_destroy(&scratch);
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

static bool lsp_parse_u64_decimal(Str s, u64 *out)
{
    if (s.len == 0 || s.ptr == nullptr)
    {
        return false;
    }
    u64 val = 0;
    for (usize i = 0; i < s.len; i++)
    {
        char c = s.ptr[i];
        if (c < '0' || c > '9')
        {
            return false;
        }
        u64 d = (u64)(c - '0');
        if (val > (UINT64_MAX - d) / 10)
        {
            return false;
        }
        val = val * 10 + d;
    }
    *out = val;
    return true;
}

static u32 *lsp_encode_semantic_tokens(
    const LspDoc *doc,
    u32           start_line,
    u32           end_line,
    usize        *out_count
)
{
    *out_count = 0;
    if (doc == nullptr || !doc->has_index || doc->path == nullptr)
    {
        return nullptr;
    }
    Str                 doc_path = str_from_cstr(doc->path);
    const LspFileIndex *fi       = lsp_index_find_file(&doc->index, doc_path);
    if (fi == nullptr || fi->count == 0)
    {
        return nullptr;
    }

    if (fi->count > SIZE_MAX / (5 * sizeof(u32)))
    {
        return nullptr;
    }
    usize cap  = fi->count * 5;
    u32  *data = (u32 *)malloc(cap * sizeof(u32));
    if (data == nullptr)
    {
        return nullptr;
    }

    usize count        = 0;
    u32   prev_line    = 0;
    u32   prev_col     = 0;
    u32   prev_end_col = 0;
    bool  has_prev     = false;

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

        u32 delta_line = has_prev ? (e->line - prev_line) : e->line;
        u32 delta_start =
            (has_prev && delta_line == 0) ? (e->col - prev_col) : e->col;
        u32 tok_len  = e->end_col - e->col;
        u32 tok_type = lsp_semantic_token_type(e->kind);
        u32 tok_mods = lsp_semantic_token_mods(e);

        data[count++] = delta_line;
        data[count++] = delta_start;
        data[count++] = tok_len;
        data[count++] = tok_type;
        data[count++] = tok_mods;

        prev_line    = e->line;
        prev_col     = e->col;
        prev_end_col = e->end_col;
        has_prev     = true;
    }

    if (count == 0)
    {
        free(data);
        return nullptr;
    }
    *out_count = count;
    return data;
}

static void
lsp_sb_append_u32_array(StrBuilder *sb, const u32 *data, usize start, usize end)
{
    for (usize i = start; i < end; i++)
    {
        if (i > start)
        {
            sb_append_char(sb, ',');
        }
        sb_append_fmt(sb, "%u", data[i]);
    }
}

static void lsp_handle_semantic_tokens_full(
    Arena    *req_arena,
    LspState *st,
    LspDoc   *doc,
    Str       id_raw
)
{
    usize count  = 0;
    u32  *data   = lsp_encode_semantic_tokens(doc, 0, UINT32_MAX, &count);
    u64   res_id = ++st->next_sem_result_id;

    StrBuilder sb = sb_init(req_arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);
    sb_append_fmt(
        &sb,
        ",\"result\":{\"resultId\":\"%llu\",\"data\":[",
        (unsigned long long)res_id
    );
    lsp_sb_append_u32_array(&sb, data, 0, count);
    sb_append_cstr(&sb, "]}}");
    lsp_send(sb_as_str(&sb));

    if (doc != nullptr)
    {
        free(doc->last_sem_tokens);
        doc->last_sem_tokens      = data;
        doc->last_sem_token_count = count;
        doc->last_sem_result_id   = res_id;
        doc->has_sem_tokens       = true;
    }
    else
    {
        free(data);
    }
}

static void lsp_handle_semantic_tokens_full_delta(
    Arena    *req_arena,
    LspState *st,
    LspDoc   *doc,
    Str       prev_result_id,
    Str       id_raw
)
{
    usize new_count = 0;
    u32  *new_data = lsp_encode_semantic_tokens(doc, 0, UINT32_MAX, &new_count);
    u64   res_id   = ++st->next_sem_result_id;
    u64   prev_id  = 0;
    bool  has_prev = lsp_parse_u64_decimal(prev_result_id, &prev_id);

    StrBuilder sb = sb_init(req_arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);

    if (doc != nullptr && doc->has_sem_tokens && has_prev &&
        prev_id == doc->last_sem_result_id)
    {
        const u32 *old_data  = doc->last_sem_tokens;
        usize      old_count = doc->last_sem_token_count;

        usize prefix = 0;
        while (prefix < old_count && prefix < new_count &&
               old_data[prefix] == new_data[prefix])
        {
            prefix++;
        }

        usize old_end = old_count;
        usize new_end = new_count;
        while (old_end > prefix && new_end > prefix &&
               old_data[old_end - 1] == new_data[new_end - 1])
        {
            old_end--;
            new_end--;
        }

        sb_append_fmt(
            &sb,
            ",\"result\":{\"resultId\":\"%llu\",\"edits\":[",
            (unsigned long long)res_id
        );
        if (old_end > prefix || new_end > prefix)
        {
            sb_append_fmt(
                &sb,
                "{\"start\":%zu,\"deleteCount\":%zu,\"data\":[",
                prefix,
                old_end - prefix
            );
            lsp_sb_append_u32_array(&sb, new_data, prefix, new_end);
            sb_append_cstr(&sb, "]}");
        }
        sb_append_cstr(&sb, "]}}");
    }
    else
    {
        sb_append_fmt(
            &sb,
            ",\"result\":{\"resultId\":\"%llu\",\"data\":[",
            (unsigned long long)res_id
        );
        lsp_sb_append_u32_array(&sb, new_data, 0, new_count);
        sb_append_cstr(&sb, "]}}");
    }

    lsp_send(sb_as_str(&sb));

    if (doc != nullptr)
    {
        free(doc->last_sem_tokens);
        doc->last_sem_tokens      = new_data;
        doc->last_sem_token_count = new_count;
        doc->last_sem_result_id   = res_id;
        doc->has_sem_tokens       = true;
    }
    else
    {
        free(new_data);
    }
}

static void lsp_handle_semantic_tokens_range(
    Arena        *req_arena,
    const LspDoc *doc,
    u32           start_line,
    u32           end_line,
    Str           id_raw
)
{
    usize count = 0;
    u32  *data  = lsp_encode_semantic_tokens(doc, start_line, end_line, &count);

    StrBuilder sb = sb_init(req_arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);
    sb_append_cstr(&sb, ",\"result\":{\"data\":[");
    lsp_sb_append_u32_array(&sb, data, 0, count);
    sb_append_cstr(&sb, "]}}");
    lsp_send(sb_as_str(&sb));
    free(data);
}

// === Phase 4 LSP 3.17 Power-User Features ===

static Token *lsp_lex_trapped(Arena *arena, const char *text)
{
    Token *volatile toks = nullptr;
    jmp_buf env;
    diag_trap_begin(&env, nullptr);
    if (setjmp(env) == 0)
    {
        toks = lexme(arena, text);
    }
    diag_trap_end();
    return toks;
}

static void lsp_emit_fold(
    StrBuilder *sb,
    bool       *first,
    u32         start_line,
    u32         end_line,
    const char *kind
)
{
    if (start_line >= end_line)
    {
        return;
    }
    if (!*first)
    {
        sb_append_char(sb, ',');
    }
    *first = false;
    sb_append_fmt(
        sb,
        "{\"startLine\":%u,\"endLine\":%u,\"kind\":\"%s\"}",
        start_line,
        end_line,
        kind
    );
}

static void lsp_handle_folding_range(Arena *req_arena, LspDoc *doc, Str id_raw)
{
    StrBuilder sb = sb_init(req_arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);
    sb_append_cstr(&sb, ",\"result\":[");

    if (doc != nullptr && doc->text != nullptr && doc->text_len > 0)
    {
        doc_ensure_lines(doc);
        bool first = true;

        // 1. Multi-line { ... } brace blocks via trapped lexme()
        usize  lex_cap   = doc->text_len <= (mb(4) - kb(64)) / 4
                               ? (doc->text_len * 4 + kb(64))
                               : mb(4);
        Arena  lex_arena = arena_create(lex_cap);
        Token *toks      = lsp_lex_trapped(&lex_arena, doc->text);

        u32  *brace_stack = nullptr;
        usize brace_len   = 0;
        usize brace_cap   = 0;
        for (Token *tok = toks; tok != nullptr && tok->kind != TK_EOF;
             tok        = tok->next)
        {
            if (tok->kind == TK_PUNCT && tok->len == 1)
            {
                char ch = tok->loc[0];
                if (ch == '{')
                {
                    u32 ln  = 0;
                    u32 col = 0;
                    doc_offset_to_pos(
                        doc,
                        (usize)(tok->loc - doc->text),
                        &ln,
                        &col
                    );
                    if (brace_len >= brace_cap)
                    {
                        usize ncap = brace_cap == 0 ? 32 : brace_cap * 2;
                        u32  *g =
                            (u32 *)realloc(brace_stack, ncap * sizeof(u32));
                        if (g == nullptr)
                        {
                            break;
                        }
                        brace_stack = g;
                        brace_cap   = ncap;
                    }
                    brace_stack[brace_len++] = ln;
                }
                else if (ch == '}' && brace_len > 0)
                {
                    u32 start_ln = brace_stack[--brace_len];
                    u32 end_ln   = 0;
                    u32 col      = 0;
                    doc_offset_to_pos(
                        doc,
                        (usize)(tok->loc - doc->text),
                        &end_ln,
                        &col
                    );
                    if (start_ln < end_ln)
                    {
                        lsp_emit_fold(&sb, &first, start_ln, end_ln, "region");
                    }
                }
            }
        }
        free(brace_stack);
        arena_destroy(&lex_arena);

        // 2. Comments (multi-line /* ... */ and contiguous // runs) &
        //    contiguous top-level import runs, respecting string/char literals.
        const char *text          = doc->text;
        usize       len           = doc->text_len;
        u32         cur_line      = 0;
        bool        line_only_ws  = true;
        int         brace_depth   = 0;
        bool        in_sl_run     = false;
        u32         sl_run_start  = 0;
        u32         sl_run_end    = 0;
        bool        in_imp_run    = false;
        u32         imp_run_start = 0;
        u32         imp_run_end   = 0;

        usize i = 0;
        while (i < len)
        {
            char c = text[i];
            if (c == '\n')
            {
                cur_line++;
                line_only_ws = true;
                i++;
                continue;
            }
            if (c == ' ' || c == '\t' || c == '\r')
            {
                i++;
                continue;
            }

            // String literal
            if (c == '"')
            {
                line_only_ws = false;
                i++;
                while (i < len)
                {
                    if (text[i] == '\\' && i + 1 < len)
                    {
                        if (text[i + 1] == '\n')
                        {
                            cur_line++;
                        }
                        i += 2;
                        continue;
                    }
                    if (text[i] == '\n')
                    {
                        cur_line++;
                    }
                    if (text[i] == '"')
                    {
                        i++;
                        break;
                    }
                    i++;
                }
                continue;
            }

            // Char literal
            if (c == '\'')
            {
                line_only_ws = false;
                i++;
                while (i < len && text[i] != '\n')
                {
                    if (text[i] == '\\' && i + 1 < len)
                    {
                        i += 2;
                        continue;
                    }
                    if (text[i] == '\'')
                    {
                        i++;
                        break;
                    }
                    i++;
                }
                continue;
            }

            // Line comment //
            if (c == '/' && i + 1 < len && text[i + 1] == '/')
            {
                if (line_only_ws)
                {
                    if (in_sl_run && cur_line == sl_run_end + 1)
                    {
                        sl_run_end = cur_line;
                    }
                    else
                    {
                        if (in_sl_run && sl_run_end > sl_run_start)
                        {
                            lsp_emit_fold(
                                &sb,
                                &first,
                                sl_run_start,
                                sl_run_end,
                                "comment"
                            );
                        }
                        in_sl_run    = true;
                        sl_run_start = cur_line;
                        sl_run_end   = cur_line;
                    }
                }
                while (i < len && text[i] != '\n')
                {
                    i++;
                }
                continue;
            }

            // Block comment /* ... */
            if (c == '/' && i + 1 < len && text[i + 1] == '*')
            {
                u32 start_ln = cur_line;
                i += 2;
                while (i < len)
                {
                    if (text[i] == '\n')
                    {
                        cur_line++;
                        line_only_ws = true;
                        i++;
                        continue;
                    }
                    if (text[i] == '*' && i + 1 < len && text[i + 1] == '/')
                    {
                        i += 2;
                        break;
                    }
                    i++;
                }
                if (start_ln < cur_line)
                {
                    lsp_emit_fold(&sb, &first, start_ln, cur_line, "comment");
                }
                continue;
            }

            // Top-level import line
            if (line_only_ws && brace_depth == 0 && i + 6 < len &&
                memcmp(text + i, "import", 6) == 0 &&
                (text[i + 6] == ' ' || text[i + 6] == '\t'))
            {
                if (in_imp_run && cur_line == imp_run_end + 1)
                {
                    imp_run_end = cur_line;
                }
                else
                {
                    if (in_imp_run && imp_run_end > imp_run_start)
                    {
                        lsp_emit_fold(
                            &sb,
                            &first,
                            imp_run_start,
                            imp_run_end,
                            "imports"
                        );
                    }
                    in_imp_run    = true;
                    imp_run_start = cur_line;
                    imp_run_end   = cur_line;
                }
            }

            if (c == '{')
            {
                brace_depth++;
            }
            else if (c == '}' && brace_depth > 0)
            {
                brace_depth--;
            }

            line_only_ws = false;
            i++;
        }

        if (in_sl_run && sl_run_end > sl_run_start)
        {
            lsp_emit_fold(&sb, &first, sl_run_start, sl_run_end, "comment");
        }
        if (in_imp_run && imp_run_end > imp_run_start)
        {
            lsp_emit_fold(&sb, &first, imp_run_start, imp_run_end, "imports");
        }
    }

    sb_append_cstr(&sb, "]}");
    lsp_send(sb_as_str(&sb));
}

typedef struct
{
    u32 sl;
    u32 sc;
    u32 el;
    u32 ec;
} LspSelRange;

static bool sel_pos_le(u32 l1, u32 c1, u32 l2, u32 c2)
{
    return l1 < l2 || (l1 == l2 && c1 <= c2);
}

static bool sel_range_eq(LspSelRange a, LspSelRange b)
{
    return a.sl == b.sl && a.sc == b.sc && a.el == b.el && a.ec == b.ec;
}

static bool sel_range_strictly_contains(LspSelRange outer, LspSelRange inner)
{
    return sel_pos_le(outer.sl, outer.sc, inner.sl, inner.sc) &&
           sel_pos_le(inner.el, inner.ec, outer.el, outer.ec) &&
           !sel_range_eq(outer, inner);
}

static void
sel_chain_push(LspSelRange *chain, usize *len, usize cap, LspSelRange r)
{
    if (*len >= cap)
    {
        return;
    }
    if (*len == 0)
    {
        chain[(*len)++] = r;
        return;
    }
    if (sel_range_strictly_contains(r, chain[*len - 1]))
    {
        chain[(*len)++] = r;
    }
}

typedef struct
{
    usize start_off;
    usize end_off;
    char  kind; // '(' or '[' or '{'
} LspDelimPair;

static void lsp_handle_selection_range(
    Arena         *req_arena,
    LspState      *st,
    LspDoc        *doc,
    const JsonVal *positions,
    Str            id_raw
)
{
    StrBuilder sb = sb_init(req_arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);
    sb_append_cstr(&sb, ",\"result\":[");

    if (doc != nullptr && doc->text != nullptr && positions != nullptr &&
        positions->kind == JSON_ARR)
    {
        doc_ensure_lines(doc);

        // Lex once for all requested positions
        usize  lex_cap   = doc->text_len <= (mb(4) - kb(64)) / 4
                               ? (doc->text_len * 4 + kb(64))
                               : mb(4);
        Arena  lex_arena = arena_create(lex_cap);
        Token *toks      = lsp_lex_trapped(&lex_arena, doc->text);

        // Precompute balanced (), [], {} pairs from tokens (skips
        // strings/comments)
        LspDelimPair *pairs    = nullptr;
        usize         pair_cnt = 0;
        usize         pair_cap = 0;

        typedef struct
        {
            usize off;
            char  ch;
        } OpenDelim;

        OpenDelim *stack     = nullptr;
        usize      stack_len = 0;
        usize      stack_cap = 0;

        for (Token *tok = toks; tok != nullptr && tok->kind != TK_EOF;
             tok        = tok->next)
        {
            if (tok->kind == TK_PUNCT && tok->len == 1)
            {
                char ch = tok->loc[0];
                if (ch == '(' || ch == '[' || ch == '{')
                {
                    if (stack_len >= stack_cap)
                    {
                        usize      ncap = stack_cap == 0 ? 32 : stack_cap * 2;
                        OpenDelim *g    = (OpenDelim *)
                            realloc(stack, ncap * sizeof(OpenDelim));
                        if (g == nullptr)
                        {
                            break;
                        }
                        stack     = g;
                        stack_cap = ncap;
                    }
                    stack[stack_len++] = (OpenDelim){
                        .off = (usize)(tok->loc - doc->text),
                        .ch  = ch,
                    };
                }
                else if ((ch == ')' || ch == ']' || ch == '}') && stack_len > 0)
                {
                    char want =
                        (char)(ch == ')' ? '(' : (ch == ']' ? '[' : '{'));
                    usize k = stack_len;
                    while (k > 0 && stack[k - 1].ch != want)
                    {
                        k--;
                    }
                    if (k > 0)
                    {
                        OpenDelim od = stack[k - 1];
                        stack_len    = k - 1;
                        if (pair_cnt >= pair_cap)
                        {
                            usize ncap      = pair_cap == 0 ? 32 : pair_cap * 2;
                            LspDelimPair *g = (LspDelimPair *)
                                realloc(pairs, ncap * sizeof(LspDelimPair));
                            if (g == nullptr)
                            {
                                break;
                            }
                            pairs    = g;
                            pair_cap = ncap;
                        }
                        pairs[pair_cnt++] = (LspDelimPair){
                            .start_off = od.off,
                            .end_off   = (usize)(tok->loc - doc->text) + 1,
                            .kind      = od.ch,
                        };
                    }
                }
            }
        }
        free(stack);

        u32 doc_end_line = 0;
        u32 doc_end_col  = 0;
        doc_offset_to_pos(doc, doc->text_len, &doc_end_line, &doc_end_col);

        bool  first_pos = true;
        usize pos_count = 0;
        for (const JsonItem *it = positions->items;
             it != nullptr && pos_count < 4096U;
             it = it->next, pos_count++)
        {
            lsp_worker_peek_cancel(st);
            if (st != nullptr && st->cancel_flag != 0)
            {
                free(pairs);
                arena_destroy(&lex_arena);
                lsp_send_cancelled(req_arena, id_raw);
                return;
            }
            const JsonVal *ln_v = json_obj_get(it->val, "line");
            const JsonVal *ch_v = json_obj_get(it->val, "character");
            u32            ln   = json_u32_clamped(ln_v, 0);
            u32            col  = json_u32_clamped(ch_v, 0);
            usize          off  = doc_pos_to_offset(doc, ln, col);

            LspSelRange chain[128];
            usize       clen = 0;

            // 1. Innermost token / identifier at cursor
            const Token *best_tok = nullptr;
            for (Token *tok = toks; tok != nullptr && tok->kind != TK_EOF;
                 tok        = tok->next)
            {
                usize ts = (usize)(tok->loc - doc->text);
                usize te = ts + (usize)tok->len;
                if (ts <= off && off < te)
                {
                    best_tok = tok;
                    break;
                }
                if (ts <= off && off == te && best_tok == nullptr)
                {
                    best_tok = tok;
                }
            }
            if (best_tok != nullptr)
            {
                usize       ts = (usize)(best_tok->loc - doc->text);
                usize       te = ts + (usize)best_tok->len;
                LspSelRange tr = {};
                doc_offset_to_pos(doc, ts, &tr.sl, &tr.sc);
                doc_offset_to_pos(doc, te, &tr.el, &tr.ec);
                sel_chain_push(chain, &clen, 128, tr);
            }

            // 2. Single-line enclosing () / [] pairs (innermost to outermost)
            for (usize pi = 0; pi < pair_cnt; pi++)
            {
                if (pairs[pi].kind != '{' && pairs[pi].start_off <= off &&
                    off <= pairs[pi].end_off)
                {
                    LspSelRange pr = {};
                    doc_offset_to_pos(doc, pairs[pi].start_off, &pr.sl, &pr.sc);
                    doc_offset_to_pos(doc, pairs[pi].end_off, &pr.el, &pr.ec);
                    if (pr.sl == pr.el)
                    {
                        sel_chain_push(chain, &clen, 128, pr);
                    }
                }
            }

            // 3. Enclosing line range (trimmed non-whitespace span, then full
            // line)
            u32 clamped_ln = ln;
            if (doc->line_count > 0 && clamped_ln >= doc->line_count)
            {
                clamped_ln = doc->line_count - 1;
            }
            if (doc->line_starts != nullptr && doc->line_count > 0)
            {
                usize ls = (usize)doc->line_starts[clamped_ln];
                usize le = (clamped_ln + 1 < doc->line_count)
                               ? (usize)doc->line_starts[clamped_ln + 1] - 1
                               : doc->text_len;
                if (clamped_ln + 1 < doc->line_count && le > ls &&
                    doc->text[le - 1] == '\r')
                {
                    le--;
                }
                usize ts = ls;
                while (ts < le &&
                       (doc->text[ts] == ' ' || doc->text[ts] == '\t'))
                {
                    ts++;
                }
                usize te = le;
                while (te > ts &&
                       (doc->text[te - 1] == ' ' || doc->text[te - 1] == '\t'))
                {
                    te--;
                }
                if (ts < te && ts <= off && off <= te)
                {
                    LspSelRange tr = {};
                    doc_offset_to_pos(doc, ts, &tr.sl, &tr.sc);
                    doc_offset_to_pos(doc, te, &tr.el, &tr.ec);
                    sel_chain_push(chain, &clen, 128, tr);
                }
                LspSelRange lr = {};
                doc_offset_to_pos(doc, ls, &lr.sl, &lr.sc);
                doc_offset_to_pos(doc, le, &lr.el, &lr.ec);
                sel_chain_push(chain, &clen, 128, lr);
            }

            // 4. Multi-line () / [] and { ... } blocks (innermost to outermost)
            for (usize pi = 0; pi < pair_cnt; pi++)
            {
                if (pairs[pi].start_off <= off && off <= pairs[pi].end_off)
                {
                    LspSelRange br = {};
                    doc_offset_to_pos(doc, pairs[pi].start_off, &br.sl, &br.sc);
                    doc_offset_to_pos(doc, pairs[pi].end_off, &br.el, &br.ec);
                    if (pairs[pi].kind == '{' || br.sl < br.el)
                    {
                        sel_chain_push(chain, &clen, 128, br);
                    }
                }
            }

            // 5. Full document range
            LspSelRange dr = { 0, 0, doc_end_line, doc_end_col };
            sel_chain_push(chain, &clen, 128, dr);

            if (clen == 0)
            {
                chain[clen++] = (LspSelRange){ ln, col, ln, col };
            }

            if (!first_pos)
            {
                sb_append_char(&sb, ',');
            }
            first_pos = false;

            for (usize ci = 0; ci < clen; ci++)
            {
                sb_append_fmt(
                    &sb,
                    "{\"range\":{\"start\":{\"line\":%u,\"character\":%u},"
                    "\"end\":{\"line\":%u,\"character\":%u}}",
                    chain[ci].sl,
                    chain[ci].sc,
                    chain[ci].el,
                    chain[ci].ec
                );
                if (ci + 1 < clen)
                {
                    sb_append_cstr(&sb, ",\"parent\":");
                }
            }
            for (usize ci = 0; ci < clen; ci++)
            {
                sb_append_char(&sb, '}');
            }
        }

        free(pairs);
        arena_destroy(&lex_arena);
    }

    sb_append_cstr(&sb, "]}");
    lsp_send(sb_as_str(&sb));
}

static void lsp_handle_code_lens(Arena *req_arena, LspDoc *doc, Str id_raw)
{
    StrBuilder sb = sb_init(req_arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);
    sb_append_cstr(&sb, ",\"result\":[");

    if (doc != nullptr && doc->text != nullptr && doc->text_len > 0 &&
        doc->uri != nullptr)
    {
        doc_ensure_lines(doc);
        usize  lex_cap   = doc->text_len <= (mb(4) - kb(64)) / 4
                               ? (doc->text_len * 4 + kb(64))
                               : mb(4);
        Arena  lex_arena = arena_create(lex_cap);
        Token *toks      = lsp_lex_trapped(&lex_arena, doc->text);

        Str  doc_uri = str_from_cstr(doc->uri);
        bool first   = true;

        for (Token *tok = toks; tok != nullptr && tok->kind != TK_EOF;
             tok        = tok->next)
        {
            if (tok->kind != TK_PUNCT || tok->len != 1 || tok->loc[0] != '#')
            {
                continue;
            }
            Token *nt = tok->next;
            if (nt == nullptr || nt->kind != TK_IDENT || nt->len != 4 ||
                memcmp(nt->loc, "test", 4) != 0)
            {
                continue;
            }

            Token *end_tok     = nt;
            Token *cur         = nt->next;
            Str    custom_name = STR_EMPTY;
            if (cur != nullptr && cur->kind == TK_STR)
            {
                custom_name = cur->str;
                end_tok     = cur;
                cur         = cur->next;
            }

            // Skip optional extra attributes or visibility modifiers before
            // `proc`
            int skip_guard = 0;
            while (cur != nullptr && cur->kind != TK_EOF && skip_guard < 16)
            {
                skip_guard++;
                if (cur->kind == TK_PUNCT && cur->len == 1 &&
                    cur->loc[0] == '#')
                {
                    cur = cur->next;
                    if (cur != nullptr && cur->kind == TK_IDENT)
                    {
                        cur = cur->next;
                        if (cur != nullptr &&
                            (cur->kind == TK_STR || cur->kind == TK_NUM))
                        {
                            cur = cur->next;
                        }
                    }
                    continue;
                }
                if ((cur->kind == TK_KEYWORD || cur->kind == TK_IDENT) &&
                    cur->len == 3 &&
                    (memcmp(cur->loc, "pub", 3) == 0 ||
                     memcmp(cur->loc, "pkg", 3) == 0))
                {
                    cur = cur->next;
                    continue;
                }
                break;
            }

            if (cur == nullptr ||
                !(cur->kind == TK_KEYWORD || cur->kind == TK_IDENT) ||
                cur->len != 4 || memcmp(cur->loc, "proc", 4) != 0)
            {
                continue;
            }
            Token *name_tok = cur->next;
            if (name_tok == nullptr || name_tok->kind != TK_IDENT)
            {
                continue;
            }

            Str proc_name = str_from_parts(name_tok->loc, (usize)name_tok->len);
            Str test_name = custom_name.len > 0 ? custom_name : proc_name;

            u32 sl = 0;
            u32 sc = 0;
            u32 el = 0;
            u32 ec = 0;
            doc_offset_to_pos(doc, (usize)(tok->loc - doc->text), &sl, &sc);
            doc_offset_to_pos(
                doc,
                (usize)(end_tok->loc - doc->text) + (usize)end_tok->len,
                &el,
                &ec
            );

            if (!first)
            {
                sb_append_char(&sb, ',');
            }
            first = false;

            sb_append_fmt(
                &sb,
                "{\"range\":{\"start\":{\"line\":%u,\"character\":%u},"
                "\"end\":{\"line\":%u,\"character\":%u}},"
                "\"command\":{\"title\":\"\xe2\x96\xb6 Run test\","
                "\"command\":\"tinoc.runTest\",\"arguments\":[",
                sl,
                sc,
                el,
                ec
            );
            sb_append_json_str(&sb, doc_uri);
            sb_append_char(&sb, ',');
            sb_append_json_str(&sb, test_name);
            sb_append_cstr(&sb, "]}}");
        }

        arena_destroy(&lex_arena);
    }

    sb_append_cstr(&sb, "]}");
    lsp_send(sb_as_str(&sb));
}

// --- Call Hierarchy ---

typedef struct
{
    Str name;
    Str path;
    u64 sym_id;
    u32 line;
    u32 col;
    u32 end_line;
    u32 end_col;
    u32 decl_end_line;
    u32 decl_end_col;
} LspCallItem;

static void lsp_emit_call_item(
    StrBuilder        *sb,
    LspState          *st,
    Arena             *scratch,
    const LspCallItem *it
)
{
    u32 rng_el =
        it->decl_end_line > it->line ? it->decl_end_line : it->end_line;
    u32 rng_ec = it->decl_end_line > it->line ? it->decl_end_col : it->end_col;
    Str uri    = lsp_cached_path_to_uri(st, scratch, it->path);

    sb_append_cstr(sb, "{\"name\":");
    sb_append_json_str(sb, it->name);
    sb_append_cstr(sb, ",\"kind\":12,\"uri\":");
    sb_append_json_str(sb, uri);
    sb_append_fmt(
        sb,
        ",\"range\":{\"start\":{\"line\":%u,\"character\":%u},"
        "\"end\":{\"line\":%u,\"character\":%u}},"
        "\"selectionRange\":{\"start\":{\"line\":%u,\"character\":%u},"
        "\"end\":{\"line\":%u,\"character\":%u}},"
        "\"data\":{\"path\":",
        it->line,
        it->col,
        rng_el,
        rng_ec,
        it->line,
        it->col,
        it->end_line,
        it->end_col
    );
    sb_append_json_str(sb, it->path);
    sb_append_fmt(
        sb,
        ",\"symId\":\"%llu\",\"name\":",
        (unsigned long long)it->sym_id
    );
    sb_append_json_str(sb, it->name);
    sb_append_fmt(sb, ",\"line\":%u,\"endLine\":%u}}", it->line, rng_el);
}

static LspCallItem lsp_call_item_from_entry(
    const LspState *st,
    const LspDoc   *doc,
    const LspEntry *e
)
{
    const LspEntry *def = lsp_find_def_entry(st, doc, e);
    LspCallItem     it  = {};
    it.name             = e->name;
    it.path             = e->def_path.len > 0 ? e->def_path : e->path;
    it.sym_id           = e->sym_id;
    it.line             = e->def_line;
    it.col              = e->def_col;
    it.end_line         = e->def_end_line;
    it.end_col          = e->def_end_col;
    it.decl_end_line    = def != nullptr ? def->decl_end_line : 0;
    it.decl_end_col     = def != nullptr ? def->decl_end_col : 0;
    return it;
}

static void lsp_handle_prepare_call_hierarchy(
    Arena        *req_arena,
    LspState     *st,
    const LspDoc *doc,
    u32           line,
    u32           col,
    Str           id_raw
)
{
    StrBuilder sb = sb_init(req_arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);

    const LspEntry *e = lsp_find_entry(doc, line, col);
    if (e == nullptr || e->kind != LSP_SYM_PROC || e->def_path.len == 0)
    {
        sb_append_cstr(&sb, ",\"result\":null}");
        lsp_send(sb_as_str(&sb));
        return;
    }

    LspCallItem item = lsp_call_item_from_entry(st, doc, e);
    sb_append_cstr(&sb, ",\"result\":[");
    lsp_emit_call_item(&sb, st, req_arena, &item);
    sb_append_cstr(&sb, "]}");
    lsp_send(sb_as_str(&sb));
}

typedef struct
{
    u32 sl;
    u32 sc;
    u32 el;
    u32 ec;
} LspCallRange;

typedef struct
{
    LspCallItem   item;
    LspCallRange *ranges;
    usize         rcount;
    usize         rcap;
} LspCallGroup;

static Str lsp_arena_dup_str(Arena *a, Str s)
{
    if (s.len == 0)
    {
        return STR_EMPTY;
    }
    char *p = arena_push_array(a, char, s.len + 1);
    memcpy(p, s.ptr, s.len);
    p[s.len] = '\0';
    return str_from_parts(p, s.len);
}

static void lsp_call_group_add(
    Arena         *scratch,
    StrMap        *group_map,
    LspCallGroup **groups,
    usize         *gcount,
    usize         *gcap,
    LspCallItem    item,
    LspCallRange   rng
)
{
    Str key = lsp_loc_key(scratch, item.path, item.line, item.col);
    u64 idx = 0;
    if (!strmap_get(group_map, key, &idx))
    {
        if (*gcount >= *gcap)
        {
            usize         ncap = *gcap == 0 ? 16 : *gcap * 2;
            LspCallGroup *ng =
                (LspCallGroup *)realloc(*groups, ncap * sizeof(LspCallGroup));
            if (ng == nullptr)
            {
                return;
            }
            *groups = ng;
            *gcap   = ncap;
        }
        idx             = (u64)(*gcount);
        LspCallGroup *g = &(*groups)[(*gcount)++];
        *g              = (LspCallGroup){};
        g->item         = item;
        g->item.name    = lsp_arena_dup_str(scratch, item.name);
        g->item.path    = lsp_arena_dup_str(scratch, item.path);
        (void)strmap_put(group_map, key, idx);
    }

    LspCallGroup *g = &(*groups)[idx];
    if (g->rcount >= g->rcap)
    {
        usize         ncap = g->rcap == 0 ? 4 : g->rcap * 2;
        LspCallRange *nr =
            (LspCallRange *)realloc(g->ranges, ncap * sizeof(LspCallRange));
        if (nr == nullptr)
        {
            return;
        }
        g->ranges = nr;
        g->rcap   = ncap;
    }
    g->ranges[g->rcount++] = rng;
}

static const LspEntry *
lsp_find_enclosing_proc(const LspIndex *idx, Str file_path, u32 ref_line)
{
    const LspFileIndex *fi = lsp_index_find_file(idx, file_path);
    if (fi == nullptr)
    {
        return nullptr;
    }
    const LspEntry *best = nullptr;
    for (usize i = 0; i < fi->count; i++)
    {
        const LspEntry *e = fi->entries[i];
        if (!e->is_def || e->kind != LSP_SYM_PROC)
        {
            continue;
        }
        u32 end_ln =
            e->decl_end_line > e->line ? e->decl_end_line : e->end_line;
        if (e->line <= ref_line && ref_line <= end_ln)
        {
            if (best == nullptr || e->line >= best->line)
            {
                best = e;
            }
        }
    }
    return best;
}

static void lsp_collect_incoming_from_index(
    Arena          *scratch,
    const LspIndex *idx,
    u64             target_sym_id,
    StrMap         *seen_refs,
    StrMap         *group_map,
    LspCallGroup  **groups,
    usize          *gcount,
    usize          *gcap
)
{
    usize                  scount = 0;
    const LspEntry *const *bucket =
        lsp_index_find_by_sym_id(idx, target_sym_id, &scount);
    for (usize bi = 0; bi < scount; bi++)
    {
        const LspEntry *ref = bucket[bi];
        if (ref->is_def || ref->kind != LSP_SYM_PROC)
        {
            continue;
        }
        Str rkey = lsp_loc_key(scratch, ref->path, ref->line, ref->col);
        if (strmap_get_ptr(seen_refs, rkey) != nullptr)
        {
            continue;
        }
        const LspEntry *caller =
            lsp_find_enclosing_proc(idx, ref->path, ref->line);
        if (caller == nullptr)
        {
            continue;
        }
        strmap_put_ptr(seen_refs, rkey, (void *)1);

        LspCallItem citem = {
            .name = caller->name,
            .path = caller->def_path.len > 0 ? caller->def_path : caller->path,
            .sym_id        = caller->sym_id,
            .line          = caller->def_line,
            .col           = caller->def_col,
            .end_line      = caller->def_end_line,
            .end_col       = caller->def_end_col,
            .decl_end_line = caller->decl_end_line,
            .decl_end_col  = caller->decl_end_col,
        };
        LspCallRange crng = { ref->line,
                              ref->col,
                              ref->end_line,
                              ref->end_col };
        lsp_call_group_add(
            scratch,
            group_map,
            groups,
            gcount,
            gcap,
            citem,
            crng
        );
    }
}

static void lsp_handle_incoming_calls(
    Arena         *req_arena,
    BuildPlan     *plan,
    LspState      *st,
    const JsonVal *params,
    Str            id_raw
)
{
    StrBuilder sb = sb_init(req_arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);
    sb_append_cstr(&sb, ",\"result\":[");

    const JsonVal *item   = json_obj_get(params, "item");
    const JsonVal *data   = json_obj_get(item, "data");
    const JsonVal *sym_v  = json_obj_get(data, "symId");
    const JsonVal *name_v = json_obj_get(data, "name");
    u64            sym_id = 0;
    bool           has_sym =
        (sym_v != nullptr && sym_v->kind == JSON_STR &&
         lsp_parse_u64_decimal(sym_v->sval, &sym_id));
    Str tgt_name = (name_v != nullptr && name_v->kind == JSON_STR)
                       ? name_v->sval
                       : STR_EMPTY;

    if (has_sym && sym_id != 0)
    {
        Arena         scratch    = arena_create(kb(64));
        StrMap        seen_refs  = strmap_init(&scratch);
        StrMap        open_paths = strmap_init(&scratch);
        StrMap        group_map  = strmap_init(&scratch);
        LspCallGroup *groups     = nullptr;
        usize         gcount     = 0;
        usize         gcap       = 0;

        for (usize di = 0; di < st->count; di++)
        {
            lsp_worker_peek_cancel(st);
            if (st->cancel_flag != 0)
            {
                for (usize gi = 0; gi < gcount; gi++)
                {
                    free(groups[gi].ranges);
                }
                free(groups);
                arena_destroy(&scratch);
                lsp_send_cancelled(req_arena, id_raw);
                return;
            }
            const LspDoc *d = &st->docs[di];
            if (d->path != nullptr)
            {
                strmap_put_ptr(&open_paths, str_from_cstr(d->path), (void *)1);
            }
            if (!d->has_index)
            {
                continue;
            }
            lsp_collect_incoming_from_index(
                &scratch,
                &d->index,
                sym_id,
                &seen_refs,
                &group_map,
                &groups,
                &gcount,
                &gcap
            );
        }

        if (tgt_name.len > 0 && plan != nullptr)
        {
            ws_ensure_indexed(st);
            for (usize fi = 0; fi < st->ws_file_count; fi++)
            {
                lsp_worker_peek_cancel(st);
                if (st->cancel_flag != 0)
                {
                    for (usize gi = 0; gi < gcount; gi++)
                    {
                        free(groups[gi].ranges);
                    }
                    free(groups);
                    arena_destroy(&scratch);
                    lsp_send_cancelled(req_arena, id_raw);
                    return;
                }
                const WsFileEntry *wf = &st->ws_files[fi];
                if (wf->path == nullptr ||
                    !lsp_path_within_any_root(st, wf->path) ||
                    strmap_get_ptr(&open_paths, str_from_cstr(wf->path)) !=
                        nullptr)
                {
                    continue;
                }
                usize f_len = 0;
                char *buf   = lsp_read_disk_file(wf->path, &f_len);
                if (buf == nullptr)
                {
                    continue;
                }
                if (!lsp_buf_contains_ident(buf, f_len, tgt_name))
                {
                    free(buf);
                    continue;
                }

                Arena    tmp_arena = arena_create(mb(8));
                LspIndex tmp_idx   = { .arena = &tmp_arena };
                DiagList tmp_diags = {};
                (void)lsp_run_check_trapped(
                    &tmp_arena,
                    plan,
                    st,
                    wf->path,
                    buf,
                    &tmp_idx,
                    &tmp_diags
                );
                diag_list_free(&tmp_diags);
                lsp_worker_peek_cancel(st);
                if (st->cancel_flag != 0)
                {
                    arena_destroy(&tmp_arena);
                    free(buf);
                    for (usize gi = 0; gi < gcount; gi++)
                    {
                        free(groups[gi].ranges);
                    }
                    free(groups);
                    arena_destroy(&scratch);
                    lsp_send_cancelled(req_arena, id_raw);
                    return;
                }

                lsp_collect_incoming_from_index(
                    &scratch,
                    &tmp_idx,
                    sym_id,
                    &seen_refs,
                    &group_map,
                    &groups,
                    &gcount,
                    &gcap
                );

                arena_destroy(&tmp_arena);
                free(buf);
            }
        }

        for (usize gi = 0; gi < gcount; gi++)
        {
            if (gi > 0)
            {
                sb_append_char(&sb, ',');
            }
            sb_append_cstr(&sb, "{\"from\":");
            lsp_emit_call_item(&sb, st, &scratch, &groups[gi].item);
            sb_append_cstr(&sb, ",\"fromRanges\":[");
            for (usize ri = 0; ri < groups[gi].rcount; ri++)
            {
                if (ri > 0)
                {
                    sb_append_char(&sb, ',');
                }
                LspCallRange r = groups[gi].ranges[ri];
                sb_append_fmt(
                    &sb,
                    "{\"start\":{\"line\":%u,\"character\":%u},"
                    "\"end\":{\"line\":%u,\"character\":%u}}",
                    r.sl,
                    r.sc,
                    r.el,
                    r.ec
                );
            }
            sb_append_cstr(&sb, "]}");
            free(groups[gi].ranges);
        }
        free(groups);
        arena_destroy(&scratch);
    }

    sb_append_cstr(&sb, "]}");
    lsp_send(sb_as_str(&sb));
}

static void lsp_handle_outgoing_calls(
    Arena         *req_arena,
    BuildPlan     *plan,
    LspState      *st,
    const JsonVal *params,
    Str            id_raw
)
{
    StrBuilder sb = sb_init(req_arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);
    sb_append_cstr(&sb, ",\"result\":[");

    const JsonVal *item   = json_obj_get(params, "item");
    const JsonVal *data   = json_obj_get(item, "data");
    const JsonVal *path_v = json_obj_get(data, "path");
    const JsonVal *ln_v   = json_obj_get(data, "line");
    const JsonVal *el_v   = json_obj_get(data, "endLine");

    if (path_v != nullptr && path_v->kind == JSON_STR && path_v->sval.len > 0)
    {
        Str proc_path = path_v->sval;
        u32 proc_line = json_u32_clamped(ln_v, 0);
        u32 proc_end  = json_u32_clamped(el_v, proc_line);

        const LspIndex *use_idx   = nullptr;
        const LspDoc   *open_doc  = nullptr;
        Arena           tmp_arena = {};
        LspIndex        tmp_idx   = {};
        bool            has_tmp   = false;
        char           *disk_buf  = nullptr;

        u64 didx = 0;
        if (strmap_get(&st->docs_by_path, proc_path, &didx) &&
            didx < st->count && st->docs[didx].has_index)
        {
            open_doc = &st->docs[didx];
            use_idx  = &open_doc->index;
        }
        else if (plan != nullptr)
        {
            char *path_c = (char *)malloc(proc_path.len + 1);
            if (path_c != nullptr)
            {
                memcpy(path_c, proc_path.ptr, proc_path.len);
                path_c[proc_path.len] = '\0';
                if (lsp_has_tnc_ext(path_c) &&
                    lsp_path_within_any_root(st, path_c))
                {
                    usize f_len = 0;
                    disk_buf    = lsp_read_disk_file(path_c, &f_len);
                    if (disk_buf != nullptr)
                    {
                        tmp_arena       = arena_create(mb(8));
                        tmp_idx.arena   = &tmp_arena;
                        has_tmp         = true;
                        DiagList tdiags = {};
                        (void)lsp_run_check_trapped(
                            &tmp_arena,
                            plan,
                            st,
                            path_c,
                            disk_buf,
                            &tmp_idx,
                            &tdiags
                        );
                        diag_list_free(&tdiags);
                        lsp_worker_peek_cancel(st);
                        if (st->cancel_flag != 0)
                        {
                            arena_destroy(&tmp_arena);
                            free(disk_buf);
                            free(path_c);
                            lsp_send_cancelled(req_arena, id_raw);
                            return;
                        }
                        use_idx = &tmp_idx;
                    }
                }
                free(path_c);
            }
        }

        if (use_idx != nullptr)
        {
            const LspFileIndex *fi = lsp_index_find_file(use_idx, proc_path);
            if (fi != nullptr)
            {
                if (proc_end <= proc_line)
                {
                    for (usize i = 0; i < fi->count; i++)
                    {
                        const LspEntry *e = fi->entries[i];
                        if (e->is_def && e->kind == LSP_SYM_PROC &&
                            e->line == proc_line && e->decl_end_line > proc_end)
                        {
                            proc_end = e->decl_end_line;
                            break;
                        }
                    }
                }

                Arena         scratch   = arena_create(kb(64));
                StrMap        group_map = strmap_init(&scratch);
                LspCallGroup *groups    = nullptr;
                usize         gcount    = 0;
                usize         gcap      = 0;

                for (usize i = 0; i < fi->count; i++)
                {
                    const LspEntry *e = fi->entries[i];
                    if (e->line < proc_line)
                    {
                        continue;
                    }
                    if (e->line > proc_end)
                    {
                        break;
                    }
                    if (e->kind != LSP_SYM_PROC || e->is_def ||
                        e->def_path.len == 0)
                    {
                        continue;
                    }
                    LspCallItem callee =
                        lsp_call_item_from_entry(st, open_doc, e);
                    if (callee.decl_end_line == 0 && e->sym_id != 0)
                    {
                        usize                  sc = 0;
                        const LspEntry *const *bk =
                            lsp_index_find_by_sym_id(use_idx, e->sym_id, &sc);
                        for (usize bi = 0; bi < sc; bi++)
                        {
                            if (bk[bi]->is_def &&
                                bk[bi]->decl_end_line > callee.line)
                            {
                                callee.decl_end_line = bk[bi]->decl_end_line;
                                callee.decl_end_col  = bk[bi]->decl_end_col;
                                break;
                            }
                        }
                    }
                    LspCallRange crng = { e->line,
                                          e->col,
                                          e->end_line,
                                          e->end_col };
                    lsp_call_group_add(
                        &scratch,
                        &group_map,
                        &groups,
                        &gcount,
                        &gcap,
                        callee,
                        crng
                    );
                }

                for (usize gi = 0; gi < gcount; gi++)
                {
                    if (gi > 0)
                    {
                        sb_append_char(&sb, ',');
                    }
                    sb_append_cstr(&sb, "{\"to\":");
                    lsp_emit_call_item(&sb, st, &scratch, &groups[gi].item);
                    sb_append_cstr(&sb, ",\"fromRanges\":[");
                    for (usize ri = 0; ri < groups[gi].rcount; ri++)
                    {
                        if (ri > 0)
                        {
                            sb_append_char(&sb, ',');
                        }
                        LspCallRange r = groups[gi].ranges[ri];
                        sb_append_fmt(
                            &sb,
                            "{\"start\":{\"line\":%u,\"character\":%u},"
                            "\"end\":{\"line\":%u,\"character\":%u}}",
                            r.sl,
                            r.sc,
                            r.el,
                            r.ec
                        );
                    }
                    sb_append_cstr(&sb, "]}");
                    free(groups[gi].ranges);
                }
                free(groups);
                arena_destroy(&scratch);
            }
        }

        if (has_tmp)
        {
            arena_destroy(&tmp_arena);
        }
        free(disk_buf);
    }

    sb_append_cstr(&sb, "]}");
    lsp_send(sb_as_str(&sb));
}

// --- Type Hierarchy ---

static bool lsp_is_nominal_type_kind(LspSymKind k)
{
    return k == LSP_SYM_STRUCT || k == LSP_SYM_UNION || k == LSP_SYM_ENUM ||
           k == LSP_SYM_ALIAS;
}

static Str lsp_extract_alias_target_type(const LspEntry *e)
{
    if (e == nullptr)
    {
        return STR_EMPTY;
    }
    if (e->type_name.len > 0)
    {
        return e->type_name;
    }
    if (e->hover.len > 0)
    {
        for (usize i = 0; i < e->hover.len; i++)
        {
            if (e->hover.ptr[i] == '=')
            {
                const char *p   = e->hover.ptr + i + 1;
                const char *end = e->hover.ptr + e->hover.len;
                while (p < end && (*p == ' ' || *p == '\t'))
                {
                    p++;
                }
                const char *s = p;
                while (p < end && *p != '\n' && *p != '\r' && *p != ';')
                {
                    p++;
                }
                return str_from_parts(s, (usize)(p - s));
            }
        }
    }
    return STR_EMPTY;
}

static void lsp_emit_type_hierarchy_item(
    StrBuilder     *sb,
    LspState       *st,
    Arena          *scratch,
    const LspEntry *def
)
{
    Str path   = def->def_path.len > 0 ? def->def_path : def->path;
    u32 rng_el = def->decl_end_line > def->def_line ? def->decl_end_line
                                                    : def->def_end_line;
    u32 rng_ec = def->decl_end_line > def->def_line ? def->decl_end_col
                                                    : def->def_end_col;
    Str uri    = lsp_cached_path_to_uri(st, scratch, path);

    sb_append_cstr(sb, "{\"name\":");
    sb_append_json_str(sb, def->name);
    sb_append_fmt(sb, ",\"kind\":%u,\"uri\":", lsp_symbol_kind(def->kind));
    sb_append_json_str(sb, uri);
    sb_append_fmt(
        sb,
        ",\"range\":{\"start\":{\"line\":%u,\"character\":%u},"
        "\"end\":{\"line\":%u,\"character\":%u}},"
        "\"selectionRange\":{\"start\":{\"line\":%u,\"character\":%u},"
        "\"end\":{\"line\":%u,\"character\":%u}},"
        "\"data\":{\"path\":",
        def->def_line,
        def->def_col,
        rng_el,
        rng_ec,
        def->def_line,
        def->def_col,
        def->def_end_line,
        def->def_end_col
    );
    sb_append_json_str(sb, path);
    sb_append_cstr(sb, ",\"name\":");
    sb_append_json_str(sb, def->name);
    sb_append_fmt(sb, ",\"kind\":%u}}", (u32)def->kind);
}

static const LspEntry *lsp_find_nominal_in_index(const LspIndex *idx, Str name)
{
    if (idx == nullptr || name.len == 0)
    {
        return nullptr;
    }
    usize                  dcount = 0;
    const LspEntry *const *defs =
        lsp_index_find_defs_by_name(idx, name, &dcount);
    for (usize i = 0; i < dcount; i++)
    {
        if (defs[i]->is_def && lsp_is_nominal_type_kind(defs[i]->kind))
        {
            return defs[i];
        }
    }
    return nullptr;
}

static void lsp_handle_prepare_type_hierarchy(
    Arena        *req_arena,
    LspState     *st,
    const LspDoc *doc,
    u32           line,
    u32           col,
    Str           id_raw
)
{
    StrBuilder sb = sb_init(req_arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);

    const LspEntry *e = lsp_find_entry(doc, line, col);
    if (e == nullptr || !lsp_is_nominal_type_kind(e->kind) ||
        e->def_path.len == 0)
    {
        sb_append_cstr(&sb, ",\"result\":null}");
        lsp_send(sb_as_str(&sb));
        return;
    }

    const LspEntry *def = lsp_find_def_entry(st, doc, e);
    if (def == nullptr)
    {
        def = e;
    }
    sb_append_cstr(&sb, ",\"result\":[");
    lsp_emit_type_hierarchy_item(&sb, st, req_arena, def);
    sb_append_cstr(&sb, "]}");
    lsp_send(sb_as_str(&sb));
}

static void lsp_try_emit_supertype_for_ty(
    StrBuilder     *sb,
    bool           *first,
    LspState       *st,
    Arena          *scratch,
    const LspIndex *idx,
    Str             target_name,
    Str             ty,
    StrMap         *seen
)
{
    if (ty.len == 0)
    {
        return;
    }
    Str   parts[2] = { ty, STR_EMPTY };
    usize nparts   = 1;
    for (usize i = 0; i < ty.len; i++)
    {
        if (ty.ptr[i] == '!')
        {
            parts[0] = str_from_parts(ty.ptr, i);
            parts[1] = str_from_parts(ty.ptr + i + 1, ty.len - i - 1);
            nparts   = 2;
            break;
        }
    }
    for (usize pi = 0; pi < nparts; pi++)
    {
        Str base = lsp_unwrap_base_type(parts[pi]);
        if (base.len == 0 || str_eq(base, target_name))
        {
            continue;
        }
        const LspEntry *tdef = lsp_find_nominal_in_index(idx, base);
        if (tdef == nullptr)
        {
            tdef = lsp_find_type_def(st, nullptr, base);
        }
        if (tdef == nullptr || !lsp_is_nominal_type_kind(tdef->kind))
        {
            continue;
        }
        Str path = tdef->def_path.len > 0 ? tdef->def_path : tdef->path;
        Str key  = lsp_loc_key(scratch, path, tdef->def_line, tdef->def_col);
        if (strmap_get_ptr(seen, key) != nullptr)
        {
            continue;
        }
        strmap_put_ptr(seen, key, (void *)1);
        if (!*first)
        {
            sb_append_char(sb, ',');
        }
        *first = false;
        lsp_emit_type_hierarchy_item(sb, st, scratch, tdef);
    }
}

static void lsp_handle_supertypes(
    Arena         *req_arena,
    BuildPlan     *plan,
    LspState      *st,
    const JsonVal *params,
    Str            id_raw
)
{
    StrBuilder sb = sb_init(req_arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);
    sb_append_cstr(&sb, ",\"result\":[");

    const JsonVal *item   = json_obj_get(params, "item");
    const JsonVal *data   = json_obj_get(item, "data");
    const JsonVal *path_v = json_obj_get(data, "path");
    const JsonVal *name_v = json_obj_get(data, "name");
    const JsonVal *kind_v = json_obj_get(data, "kind");

    if (name_v != nullptr && name_v->kind == JSON_STR && name_v->sval.len > 0)
    {
        Str        tgt_name = name_v->sval;
        Str        tgt_path = (path_v != nullptr && path_v->kind == JSON_STR)
                                  ? path_v->sval
                                  : STR_EMPTY;
        LspSymKind tgt_kind =
            (LspSymKind)json_u32_clamped(kind_v, (u32)LSP_SYM_STRUCT);

        const LspIndex *use_idx   = nullptr;
        Arena           tmp_arena = {};
        LspIndex        tmp_idx   = {};
        bool            has_tmp   = false;
        char           *disk_buf  = nullptr;

        if (tgt_path.len > 0)
        {
            u64 didx = 0;
            if (strmap_get(&st->docs_by_path, tgt_path, &didx) &&
                didx < st->count && st->docs[didx].has_index)
            {
                use_idx = &st->docs[didx].index;
            }
        }
        if (use_idx == nullptr)
        {
            for (usize di = 0; di < st->count; di++)
            {
                if (!st->docs[di].has_index)
                {
                    continue;
                }
                const LspEntry *found =
                    lsp_find_nominal_in_index(&st->docs[di].index, tgt_name);
                if (found != nullptr &&
                    (tgt_path.len == 0 || str_eq(found->path, tgt_path)))
                {
                    use_idx = &st->docs[di].index;
                    break;
                }
            }
        }
        if (use_idx == nullptr && tgt_path.len > 0 && plan != nullptr)
        {
            char *path_c = (char *)malloc(tgt_path.len + 1);
            if (path_c != nullptr)
            {
                memcpy(path_c, tgt_path.ptr, tgt_path.len);
                path_c[tgt_path.len] = '\0';
                if (lsp_has_tnc_ext(path_c) &&
                    lsp_path_within_any_root(st, path_c))
                {
                    usize f_len = 0;
                    disk_buf    = lsp_read_disk_file(path_c, &f_len);
                    if (disk_buf != nullptr)
                    {
                        tmp_arena       = arena_create(mb(8));
                        tmp_idx.arena   = &tmp_arena;
                        has_tmp         = true;
                        DiagList tdiags = {};
                        (void)lsp_run_check_trapped(
                            &tmp_arena,
                            plan,
                            st,
                            path_c,
                            disk_buf,
                            &tmp_idx,
                            &tdiags
                        );
                        diag_list_free(&tdiags);
                        lsp_worker_peek_cancel(st);
                        if (st->cancel_flag != 0)
                        {
                            arena_destroy(&tmp_arena);
                            free(disk_buf);
                            free(path_c);
                            lsp_send_cancelled(req_arena, id_raw);
                            return;
                        }
                        use_idx = &tmp_idx;
                    }
                }
                free(path_c);
            }
        }

        if (use_idx != nullptr)
        {
            Arena  scratch = arena_create(kb(32));
            StrMap seen    = strmap_init(&scratch);
            bool   first   = true;

            if (tgt_kind == LSP_SYM_STRUCT || tgt_kind == LSP_SYM_UNION)
            {
                usize                  mcount = 0;
                const LspEntry *const *members =
                    lsp_index_find_members_by_owner(use_idx, tgt_name, &mcount);
                for (usize mi = 0; mi < mcount; mi++)
                {
                    const LspEntry *m = members[mi];
                    if (m->kind != LSP_SYM_FIELD)
                    {
                        continue;
                    }
                    Str ty = m->type_name.len > 0
                                 ? m->type_name
                                 : lsp_extract_type_from_hover(m);
                    lsp_try_emit_supertype_for_ty(
                        &sb,
                        &first,
                        st,
                        &scratch,
                        use_idx,
                        tgt_name,
                        ty,
                        &seen
                    );
                }
            }
            else if (tgt_kind == LSP_SYM_ALIAS)
            {
                const LspEntry *adef =
                    lsp_find_nominal_in_index(use_idx, tgt_name);
                if (adef != nullptr)
                {
                    Str ty = lsp_extract_alias_target_type(adef);
                    lsp_try_emit_supertype_for_ty(
                        &sb,
                        &first,
                        st,
                        &scratch,
                        use_idx,
                        tgt_name,
                        ty,
                        &seen
                    );
                }
            }

            arena_destroy(&scratch);
        }

        if (has_tmp)
        {
            arena_destroy(&tmp_arena);
        }
        free(disk_buf);
    }

    sb_append_cstr(&sb, "]}");
    lsp_send(sb_as_str(&sb));
}

static bool lsp_ty_matches_base_name(Str ty, Str target_name)
{
    if (ty.len == 0 || target_name.len == 0)
    {
        return false;
    }
    for (usize i = 0; i < ty.len; i++)
    {
        if (ty.ptr[i] == '!')
        {
            Str p0 = str_from_parts(ty.ptr, i);
            Str p1 = str_from_parts(ty.ptr + i + 1, ty.len - i - 1);
            return str_eq(lsp_unwrap_base_type(p0), target_name) ||
                   str_eq(lsp_unwrap_base_type(p1), target_name);
        }
    }
    return str_eq(lsp_unwrap_base_type(ty), target_name);
}

static void lsp_collect_subtypes_from_index(
    StrBuilder     *sb,
    bool           *first,
    LspState       *st,
    Arena          *scratch,
    const LspIndex *idx,
    Str             target_name,
    StrMap         *seen
)
{
    for (const LspEntry *e = idx->head; e != nullptr; e = e->next)
    {
        if (!e->is_def)
        {
            continue;
        }
        if (e->kind == LSP_SYM_FIELD && e->owner.len > 0 &&
            !str_eq(e->owner, target_name))
        {
            Str ty = e->type_name.len > 0 ? e->type_name
                                          : lsp_extract_type_from_hover(e);
            if (!lsp_ty_matches_base_name(ty, target_name))
            {
                continue;
            }
            const LspEntry *owner_def =
                lsp_find_nominal_in_index(idx, e->owner);
            if (owner_def == nullptr || (owner_def->kind != LSP_SYM_STRUCT &&
                                         owner_def->kind != LSP_SYM_UNION))
            {
                continue;
            }
            Str path = owner_def->def_path.len > 0 ? owner_def->def_path
                                                   : owner_def->path;
            Str key  = lsp_loc_key(
                scratch,
                path,
                owner_def->def_line,
                owner_def->def_col
            );
            if (strmap_get_ptr(seen, key) != nullptr)
            {
                continue;
            }
            strmap_put_ptr(seen, key, (void *)1);
            if (!*first)
            {
                sb_append_char(sb, ',');
            }
            *first = false;
            lsp_emit_type_hierarchy_item(sb, st, scratch, owner_def);
        }
        else if (e->kind == LSP_SYM_ALIAS && !str_eq(e->name, target_name))
        {
            Str ty = lsp_extract_alias_target_type(e);
            if (!lsp_ty_matches_base_name(ty, target_name))
            {
                continue;
            }
            Str path = e->def_path.len > 0 ? e->def_path : e->path;
            Str key  = lsp_loc_key(scratch, path, e->def_line, e->def_col);
            if (strmap_get_ptr(seen, key) != nullptr)
            {
                continue;
            }
            strmap_put_ptr(seen, key, (void *)1);
            if (!*first)
            {
                sb_append_char(sb, ',');
            }
            *first = false;
            lsp_emit_type_hierarchy_item(sb, st, scratch, e);
        }
    }
}

static void lsp_handle_subtypes(
    Arena         *req_arena,
    BuildPlan     *plan,
    LspState      *st,
    const JsonVal *params,
    Str            id_raw
)
{
    StrBuilder sb = sb_init(req_arena);
    sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    sb_append_str(&sb, id_raw);
    sb_append_cstr(&sb, ",\"result\":[");

    const JsonVal *item   = json_obj_get(params, "item");
    const JsonVal *data   = json_obj_get(item, "data");
    const JsonVal *name_v = json_obj_get(data, "name");

    if (name_v != nullptr && name_v->kind == JSON_STR && name_v->sval.len > 0)
    {
        Str    tgt_name   = name_v->sval;
        Arena  scratch    = arena_create(kb(64));
        StrMap seen       = strmap_init(&scratch);
        StrMap open_paths = strmap_init(&scratch);
        bool   first      = true;

        for (usize di = 0; di < st->count; di++)
        {
            lsp_worker_peek_cancel(st);
            if (st->cancel_flag != 0)
            {
                arena_destroy(&scratch);
                lsp_send_cancelled(req_arena, id_raw);
                return;
            }
            const LspDoc *d = &st->docs[di];
            if (d->path != nullptr)
            {
                strmap_put_ptr(&open_paths, str_from_cstr(d->path), (void *)1);
            }
            if (!d->has_index)
            {
                continue;
            }
            lsp_collect_subtypes_from_index(
                &sb,
                &first,
                st,
                &scratch,
                &d->index,
                tgt_name,
                &seen
            );
        }

        if (plan != nullptr)
        {
            ws_ensure_indexed(st);
            for (usize fi = 0; fi < st->ws_file_count; fi++)
            {
                lsp_worker_peek_cancel(st);
                if (st->cancel_flag != 0)
                {
                    arena_destroy(&scratch);
                    lsp_send_cancelled(req_arena, id_raw);
                    return;
                }
                const WsFileEntry *wf = &st->ws_files[fi];
                if (wf->path == nullptr ||
                    !lsp_path_within_any_root(st, wf->path) ||
                    strmap_get_ptr(&open_paths, str_from_cstr(wf->path)) !=
                        nullptr)
                {
                    continue;
                }
                usize f_len = 0;
                char *buf   = lsp_read_disk_file(wf->path, &f_len);
                if (buf == nullptr)
                {
                    continue;
                }
                if (!lsp_buf_contains_ident(buf, f_len, tgt_name))
                {
                    free(buf);
                    continue;
                }

                Arena    tmp_arena = arena_create(mb(8));
                LspIndex tmp_idx   = { .arena = &tmp_arena };
                DiagList tmp_diags = {};
                (void)lsp_run_check_trapped(
                    &tmp_arena,
                    plan,
                    st,
                    wf->path,
                    buf,
                    &tmp_idx,
                    &tmp_diags
                );
                diag_list_free(&tmp_diags);
                lsp_worker_peek_cancel(st);
                if (st->cancel_flag != 0)
                {
                    arena_destroy(&tmp_arena);
                    free(buf);
                    arena_destroy(&scratch);
                    lsp_send_cancelled(req_arena, id_raw);
                    return;
                }

                lsp_collect_subtypes_from_index(
                    &sb,
                    &first,
                    st,
                    &scratch,
                    &tmp_idx,
                    tgt_name,
                    &seen
                );

                arena_destroy(&tmp_arena);
                free(buf);
            }
        }

        arena_destroy(&scratch);
    }

    sb_append_cstr(&sb, "]}");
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

        const JsonVal *wfs = json_obj_get(params, "workspaceFolders");
        if (wfs != nullptr && wfs->kind == JSON_ARR)
        {
            for (const JsonItem *it = wfs->items; it != nullptr; it = it->next)
            {
                const JsonVal *u = json_obj_get(it->val, "uri");
                if (u != nullptr && u->kind == JSON_STR && u->sval.len > 0)
                {
                    char *p = uri_to_fs_path(u->sval);
                    if (p != nullptr)
                    {
                        (void)lsp_workspace_add_folder(state, plan, p);
                        free(p);
                    }
                }
            }
        }
        if (state->workspace_folder_count == 0)
        {
            const JsonVal *ru = json_obj_get(params, "rootUri");
            if (ru != nullptr && ru->kind == JSON_STR && ru->sval.len > 0)
            {
                char *p = uri_to_fs_path(ru->sval);
                if (p != nullptr)
                {
                    (void)lsp_workspace_add_folder(state, plan, p);
                    free(p);
                }
            }
            else
            {
                const JsonVal *rp = json_obj_get(params, "rootPath");
                if (rp != nullptr && rp->kind == JSON_STR && rp->sval.len > 0)
                {
                    char *p = (char *)malloc(rp->sval.len + 1);
                    if (p != nullptr)
                    {
                        memcpy(p, rp->sval.ptr, rp->sval.len);
                        p[rp->sval.len] = '\0';
                        (void)lsp_workspace_add_folder(state, plan, p);
                        free(p);
                    }
                }
            }
        }

        if (plan->workspace_root != nullptr && plan->workspace_root[0] != '\0')
        {
            lsp_reload_project_config(state, plan, plan->workspace_root);
        }

        const JsonVal *client_caps = json_obj_get(params, "capabilities");
        const JsonVal *gen_caps    = json_obj_get(client_caps, "general");
        const JsonVal *pos_encs = json_obj_get(gen_caps, "positionEncodings");
        (void)pos_encs;

        const JsonVal *ws_caps = json_obj_get(client_caps, "workspace");
        const JsonVal *we_caps = json_obj_get(ws_caps, "workspaceEdit");
        const JsonVal *dc_cap  = json_obj_get(we_caps, "documentChanges");
        state->cap_doc_changes =
            (dc_cap != nullptr && dc_cap->kind == JSON_BOOL && dc_cap->bval);

        const JsonVal *td_caps = json_obj_get(client_caps, "textDocument");
        const JsonVal *ds_caps = json_obj_get(td_caps, "documentSymbol");
        const JsonVal *hs_cap =
            json_obj_get(ds_caps, "hierarchicalDocumentSymbolSupport");
        state->cap_hier_doc_sym =
            (hs_cap != nullptr && hs_cap->kind == JSON_BOOL && hs_cap->bval);

        const JsonVal *cm_caps = json_obj_get(td_caps, "completion");
        const JsonVal *ci_caps = json_obj_get(cm_caps, "completionItem");
        const JsonVal *rs_cap  = json_obj_get(ci_caps, "resolveSupport");
        state->cap_completion_resolve =
            (rs_cap != nullptr && rs_cap->kind != JSON_NULL);

        const JsonVal *def_caps = json_obj_get(td_caps, "definition");
        const JsonVal *def_ls   = json_obj_get(def_caps, "linkSupport");
        state->cap_def_link =
            (def_ls != nullptr && def_ls->kind == JSON_BOOL && def_ls->bval);

        const JsonVal *tdef_caps = json_obj_get(td_caps, "typeDefinition");
        const JsonVal *tdef_ls   = json_obj_get(tdef_caps, "linkSupport");
        state->cap_typedef_link =
            (tdef_ls != nullptr && tdef_ls->kind == JSON_BOOL && tdef_ls->bval);

        const JsonVal *win_caps = json_obj_get(client_caps, "window");
        const JsonVal *wdp_cap  = json_obj_get(win_caps, "workDoneProgress");
        state->cap_work_done_progress =
            (wdp_cap != nullptr && wdp_cap->kind == JSON_BOOL && wdp_cap->bval);

        StrBuilder sb = sb_init(req_arena);
        sb_append_cstr(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
        sb_append_str(&sb, id_val->raw);
        sb_append_cstr(
            &sb,
            ",\"result\":{\"capabilities\":{"
            "\"positionEncoding\":\"utf-16\","
            "\"textDocumentSync\":2,"
            "\"documentFormattingProvider\":true,"
            "\"documentRangeFormattingProvider\":true,"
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
            "\"codeActionProvider\":{\"codeActionKinds\":[\"quickfix\","
            "\"source.organizeImports\"]},"
            "\"completionProvider\":{\"triggerCharacters\":[\".\",\"@\",\"#\","
            "\"$\"],\"resolveProvider\":true},"
            "\"workspace\":{\"workspaceFolders\":{\"supported\":true,"
            "\"changeNotifications\":true},\"fileOperations\":{"
            "\"willRename\":{\"filters\":[{\"scheme\":\"file\","
            "\"pattern\":{\"glob\":\"**/*.tnc\"}}]}}},"
            "\"foldingRangeProvider\":true,"
            "\"selectionRangeProvider\":true,"
            "\"codeLensProvider\":{\"resolveProvider\":false},"
            "\"callHierarchyProvider\":true,"
            "\"typeHierarchyProvider\":true,"
            "\"semanticTokensProvider\":{\"legend\":{\"tokenTypes\":["
            "\"namespace\",\"type\",\"struct\",\"enum\",\"enumMember\","
            "\"function\",\"variable\",\"parameter\",\"property\","
            "\"typeParameter\"],"
            "\"tokenModifiers\":[\"declaration\",\"readonly\",\"static\"]},"
            "\"full\":{\"delta\":true},\"range\":true}"
            "},\"serverInfo\":{\"name\":\"tinoc-lsp\",\"version\":\"0.3."
            "5-p1\"}}}"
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
                if (state->ws_indexed && doc->path != nullptr &&
                    lsp_has_tnc_ext(doc->path) &&
                    lsp_path_within_any_root(state, doc->path))
                {
                    ws_reindex_file(state, doc->path);
                }
                lsp_check_and_publish(plan, state, doc);
            }
        }
    }
    else if (str_eq_cstr(method, "workspace/didChangeWorkspaceFolders"))
    {
        const JsonVal *ev      = json_obj_get(params, "event");
        const JsonVal *removed = json_obj_get(ev, "removed");
        const JsonVal *added   = json_obj_get(ev, "added");
        bool           any_rm  = false;
        if (removed != nullptr && removed->kind == JSON_ARR)
        {
            for (const JsonItem *it = removed->items; it != nullptr;
                 it                 = it->next)
            {
                const JsonVal *u = json_obj_get(it->val, "uri");
                if (u != nullptr && u->kind == JSON_STR && u->sval.len > 0)
                {
                    char *p = uri_to_fs_path(u->sval);
                    if (p != nullptr)
                    {
                        if (lsp_workspace_remove_folder(state, plan, p))
                        {
                            any_rm = true;
                        }
                        free(p);
                    }
                }
            }
        }
        if (any_rm && state->ws_indexed)
        {
            usize fi = 0;
            while (fi < state->ws_file_count)
            {
                const char *fp = state->ws_files[fi].path;
                if (fp != nullptr && !lsp_path_within_any_root(state, fp))
                {
                    ws_remove_file(state, fp);
                }
                else
                {
                    fi++;
                }
            }
        }
        if (added != nullptr && added->kind == JSON_ARR)
        {
            for (const JsonItem *it = added->items; it != nullptr;
                 it                 = it->next)
            {
                const JsonVal *u = json_obj_get(it->val, "uri");
                if (u != nullptr && u->kind == JSON_STR && u->sval.len > 0)
                {
                    char *p = uri_to_fs_path(u->sval);
                    if (p != nullptr)
                    {
                        bool is_new = lsp_workspace_add_folder(state, plan, p);
                        if (is_new && state->ws_indexed)
                        {
                            usize budget = state->ws_file_count;
                            ws_scan_dir(
                                state,
                                state->workspace_folders
                                    [state->workspace_folder_count - 1],
                                &budget,
                                0
                            );
                        }
                        free(p);
                    }
                }
            }
        }
        lsp_reload_project_config(state, plan, plan->workspace_root);
    }
    else if (str_eq_cstr(method, "workspace/didChangeWatchedFiles"))
    {
        const JsonVal *changes = json_obj_get(params, "changes");
        if (changes != nullptr && changes->kind == JSON_ARR)
        {
            for (const JsonItem *it = changes->items; it != nullptr;
                 it                 = it->next)
            {
                const JsonVal *u  = json_obj_get(it->val, "uri");
                const JsonVal *ty = json_obj_get(it->val, "type");
                if (u == nullptr || u->kind != JSON_STR || u->sval.len == 0)
                {
                    continue;
                }
                char *p = uri_to_fs_path(u->sval);
                if (p == nullptr)
                {
                    continue;
                }
                usize plen = strlen(p);
                if ((plen >= 10 && strcmp(p + plen - 10, "tinoc.tncc") == 0) ||
                    (plen >= 10 && strcmp(p + plen - 10, "tinoc.lock") == 0))
                {
                    tinoc_module_cache_clear();
                    lsp_reload_project_config(
                        state,
                        plan,
                        plan->workspace_root
                    );
                    double now = lsp_now_sec();
                    for (usize di = 0; di < state->count; di++)
                    {
                        state->docs[di].dirty       = true;
                        state->docs[di].dirty_since = now;
                    }
                }
                else if (plen > 4 && strcmp(p + plen - 4, ".tnc") == 0)
                {
                    tinoc_module_cache_invalidate(p);
                    i64 ctype =
                        (ty != nullptr && ty->kind == JSON_NUM) ? ty->ival : 2;
                    if (ctype == 3)
                    {
                        ws_remove_file(state, p);
                    }
                    else if (state->ws_indexed &&
                             lsp_path_within_any_root(state, p))
                    {
                        ws_reindex_file(state, p);
                    }
                    lsp_mark_reverse_importers_dirty(state, p);
                }
                free(p);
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
    else if (str_eq_cstr(method, "textDocument/rangeFormatting") &&
             id_val != nullptr)
    {
        const JsonVal *td       = json_obj_get(params, "textDocument");
        const JsonVal *uri      = json_obj_get(td, "uri");
        const JsonVal *rng      = json_obj_get(params, "range");
        const JsonVal *st       = json_obj_get(rng, "start");
        const JsonVal *en       = json_obj_get(rng, "end");
        const JsonVal *sl       = json_obj_get(st, "line");
        const JsonVal *el       = json_obj_get(en, "line");
        const JsonVal *ec       = json_obj_get(en, "character");
        LspDoc        *doc      = (uri != nullptr && uri->kind == JSON_STR)
                                      ? doc_find(state, uri->sval)
                                      : nullptr;
        u32            start_ln = json_u32_clamped(sl, 0);
        u32            end_ln   = json_u32_clamped(el, UINT32_MAX);
        u32            end_char = json_u32_clamped(ec, UINT32_MAX);
        if (ec != nullptr && end_char == 0 && end_ln > start_ln &&
            end_ln != UINT32_MAX)
        {
            end_ln--;
        }
        lsp_handle_formatting_impl(
            req_arena,
            plan,
            doc,
            true,
            start_ln,
            end_ln,
            id_val->raw
        );
    }
    else if (str_eq_cstr(method, "completionItem/resolve") && id_val != nullptr)
    {
        lsp_handle_completion_resolve(req_arena, state, params, id_val->raw);
    }
    else if (str_eq_cstr(method, "workspace/willRenameFiles") &&
             id_val != nullptr)
    {
        lsp_handle_will_rename_files(req_arena, state, params, id_val->raw);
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
            lsp_handle_definition(req_arena, state, doc, ln, col, id_val->raw);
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
            plan,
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
            plan,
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
        const JsonVal *q   = json_obj_get(params, "query");
        const JsonVal *wdt = json_obj_get(params, "workDoneToken");
        Str query = (q != nullptr && q->kind == JSON_STR) ? q->sval : STR_EMPTY;
        Str wdt_raw =
            (wdt != nullptr && (wdt->kind == JSON_STR || wdt->kind == JSON_NUM))
                ? wdt->raw
                : STR_EMPTY;
        if (!lsp_flush_all_dirty(plan, state))
        {
            lsp_send_cancelled(req_arena, id_val->raw);
            return false;
        }
        lsp_handle_workspace_symbol(
            req_arena,
            state,
            query,
            wdt_raw,
            id_val->raw
        );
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
                state,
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
        lsp_flush_doc(plan, state, doc);
        if (state->cancel_flag != 0)
        {
            lsp_send_cancelled(req_arena, id_val->raw);
            return false;
        }
        lsp_handle_semantic_tokens_full(req_arena, state, doc, id_val->raw);
    }
    else if (str_eq_cstr(method, "textDocument/semanticTokens/full/delta") &&
             id_val != nullptr)
    {
        const JsonVal *td   = json_obj_get(params, "textDocument");
        const JsonVal *uri  = json_obj_get(td, "uri");
        const JsonVal *prev = json_obj_get(params, "previousResultId");
        LspDoc        *doc  = (uri != nullptr && uri->kind == JSON_STR)
                                  ? doc_find(state, uri->sval)
                                  : nullptr;
        lsp_flush_doc(plan, state, doc);
        if (state->cancel_flag != 0)
        {
            lsp_send_cancelled(req_arena, id_val->raw);
            return false;
        }
        Str prev_id = (prev != nullptr && prev->kind == JSON_STR) ? prev->sval
                                                                  : STR_EMPTY;
        lsp_handle_semantic_tokens_full_delta(
            req_arena,
            state,
            doc,
            prev_id,
            id_val->raw
        );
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
        lsp_handle_semantic_tokens_range(
            req_arena,
            doc,
            start_ln,
            end_ln,
            id_val->raw
        );
    }
    else if (str_eq_cstr(method, "textDocument/foldingRange") &&
             id_val != nullptr)
    {
        const JsonVal *td  = json_obj_get(params, "textDocument");
        const JsonVal *uri = json_obj_get(td, "uri");
        LspDoc        *doc = (uri != nullptr && uri->kind == JSON_STR)
                                 ? doc_find(state, uri->sval)
                                 : nullptr;
        lsp_handle_folding_range(req_arena, doc, id_val->raw);
    }
    else if (str_eq_cstr(method, "textDocument/selectionRange") &&
             id_val != nullptr)
    {
        const JsonVal *td        = json_obj_get(params, "textDocument");
        const JsonVal *uri       = json_obj_get(td, "uri");
        const JsonVal *positions = json_obj_get(params, "positions");
        LspDoc        *doc       = (uri != nullptr && uri->kind == JSON_STR)
                                       ? doc_find(state, uri->sval)
                                       : nullptr;
        lsp_handle_selection_range(
            req_arena,
            state,
            doc,
            positions,
            id_val->raw
        );
    }
    else if (str_eq_cstr(method, "textDocument/codeLens") && id_val != nullptr)
    {
        const JsonVal *td  = json_obj_get(params, "textDocument");
        const JsonVal *uri = json_obj_get(td, "uri");
        LspDoc        *doc = (uri != nullptr && uri->kind == JSON_STR)
                                 ? doc_find(state, uri->sval)
                                 : nullptr;
        lsp_handle_code_lens(req_arena, doc, id_val->raw);
    }
    else if ((str_eq_cstr(method, "textDocument/prepareCallHierarchy") ||
              str_eq_cstr(method, "textDocument/prepareTypeHierarchy")) &&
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
        lsp_flush_doc(plan, state, doc);
        if (state->cancel_flag != 0)
        {
            lsp_send_cancelled(req_arena, id_val->raw);
            return false;
        }
        u32 ln  = json_u32_clamped(line, 0);
        u32 col = json_u32_clamped(ch, 0);
        if (str_eq_cstr(method, "textDocument/prepareCallHierarchy"))
        {
            lsp_handle_prepare_call_hierarchy(
                req_arena,
                state,
                doc,
                ln,
                col,
                id_val->raw
            );
        }
        else
        {
            lsp_handle_prepare_type_hierarchy(
                req_arena,
                state,
                doc,
                ln,
                col,
                id_val->raw
            );
        }
    }
    else if (str_eq_cstr(method, "callHierarchy/incomingCalls") &&
             id_val != nullptr)
    {
        if (!lsp_flush_all_dirty(plan, state))
        {
            lsp_send_cancelled(req_arena, id_val->raw);
            return false;
        }
        lsp_handle_incoming_calls(req_arena, plan, state, params, id_val->raw);
    }
    else if (str_eq_cstr(method, "callHierarchy/outgoingCalls") &&
             id_val != nullptr)
    {
        if (!lsp_flush_all_dirty(plan, state))
        {
            lsp_send_cancelled(req_arena, id_val->raw);
            return false;
        }
        lsp_handle_outgoing_calls(req_arena, plan, state, params, id_val->raw);
    }
    else if (str_eq_cstr(method, "typeHierarchy/supertypes") &&
             id_val != nullptr)
    {
        if (!lsp_flush_all_dirty(plan, state))
        {
            lsp_send_cancelled(req_arena, id_val->raw);
            return false;
        }
        lsp_handle_supertypes(req_arena, plan, state, params, id_val->raw);
    }
    else if (str_eq_cstr(method, "typeHierarchy/subtypes") && id_val != nullptr)
    {
        if (!lsp_flush_all_dirty(plan, state))
        {
            lsp_send_cancelled(req_arena, id_val->raw);
            return false;
        }
        lsp_handle_subtypes(req_arena, plan, state, params, id_val->raw);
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
    char         *init_id;
    char        **ws_folder_msgs;
    usize        *ws_folder_lens;
    usize         ws_folder_count;
    usize         ws_folder_cap;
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

static void pending_ids_free(PendingIdList *list);

static void supervisor_state_free(SupervisorState *sup)
{
    lsp_wq_free(&sup->to_worker_q);
    lsp_wq_free(&sup->to_client_q);
    free(sup->init_raw);
    free(sup->init_id);
    for (usize i = 0; i < sup->ws_folder_count; i++)
    {
        free(sup->ws_folder_msgs[i]);
    }
    free((void *)sup->ws_folder_msgs);
    free(sup->ws_folder_lens);
    pending_ids_free(&sup->pending_ids);
    state_destroy(&sup->mirror, nullptr);
    *sup = (SupervisorState){};
}

static void supervisor_record_ws_folders_msg(
    SupervisorState *sup,
    const char      *raw,
    usize            raw_len
)
{
    if (sup->ws_folder_count >= 128)
    {
        free(sup->ws_folder_msgs[0]);
        memmove(
            (void *)&sup->ws_folder_msgs[0],
            (const void *)&sup->ws_folder_msgs[1],
            (sup->ws_folder_count - 1) * sizeof(char *)
        );
        memmove(
            &sup->ws_folder_lens[0],
            &sup->ws_folder_lens[1],
            (sup->ws_folder_count - 1) * sizeof(usize)
        );
        sup->ws_folder_count--;
    }
    if (sup->ws_folder_count >= sup->ws_folder_cap)
    {
        usize  ncap = sup->ws_folder_cap == 0 ? 8 : sup->ws_folder_cap * 2;
        char **nm   = (char **)malloc(ncap * sizeof(char *));
        usize *nl   = (usize *)malloc(ncap * sizeof(usize));
        if (nm == nullptr || nl == nullptr)
        {
            free((void *)nm);
            free(nl);
            return;
        }
        if (sup->ws_folder_count > 0)
        {
            memcpy(
                (void *)nm,
                (const void *)sup->ws_folder_msgs,
                sup->ws_folder_count * sizeof(char *)
            );
            memcpy(
                nl,
                sup->ws_folder_lens,
                sup->ws_folder_count * sizeof(usize)
            );
        }
        free((void *)sup->ws_folder_msgs);
        free(sup->ws_folder_lens);
        sup->ws_folder_msgs = nm;
        sup->ws_folder_lens = nl;
        sup->ws_folder_cap  = ncap;
    }
    char *copy = (char *)malloc(raw_len + 1);
    if (copy == nullptr)
    {
        return;
    }
    memcpy(copy, raw, raw_len);
    copy[raw_len]                             = '\0';
    sup->ws_folder_msgs[sup->ws_folder_count] = copy;
    sup->ws_folder_lens[sup->ws_folder_count] = raw_len;
    sup->ws_folder_count++;
}

static void supervisor_enqueue_post_init(SupervisorState *sup)
{
    if (sup->saw_initialized)
    {
        Str notif = STR_LIT(
            "{\"jsonrpc\":\"2.0\",\"method\":\"initialized\","
            "\"params\":{}}"
        );
        (void)lsp_wq_enqueue_frame(&sup->to_worker_q, notif);
    }
    for (usize i = 0; i < sup->ws_folder_count; i++)
    {
        if (sup->ws_folder_msgs[i] != nullptr && sup->ws_folder_lens[i] > 0)
        {
            (void)lsp_wq_enqueue_frame(
                &sup->to_worker_q,
                (Str){
                    .ptr = sup->ws_folder_msgs[i],
                    .len = sup->ws_folder_lens[i],
                }
            );
        }
    }
}

#define LSP_MAX_PENDING_IDS 4096U

static bool lsp_json_hex_val(char c, u32 *out)
{
    if (c >= '0' && c <= '9')
    {
        *out = (u32)(c - '0');
        return true;
    }
    if (c >= 'a' && c <= 'f')
    {
        *out = (u32)(c - 'a' + 10);
        return true;
    }
    if (c >= 'A' && c <= 'F')
    {
        *out = (u32)(c - 'A' + 10);
        return true;
    }
    return false;
}

static bool lsp_json_parse_u4(const char *p, const char *end, u32 *out)
{
    if (p + 4 > end)
    {
        return false;
    }
    u32 val = 0;
    for (int k = 0; k < 4; k++)
    {
        u32 d = 0;
        if (!lsp_json_hex_val(p[k], &d))
        {
            return false;
        }
        val = (val << 4) | d;
    }
    *out = val;
    return true;
}

static bool lsp_json_append_utf8(u32 cp, char *out, usize out_cap, usize *pos)
{
    char  tmp[4] = {};
    usize n      = 0;
    if (cp <= 0x7FU)
    {
        tmp[0] = (char)cp;
        n      = 1;
    }
    else if (cp <= 0x7FFU)
    {
        tmp[0] = (char)(0xC0U | (cp >> 6));
        tmp[1] = (char)(0x80U | (cp & 0x3FU));
        n      = 2;
    }
    else if (cp <= 0xFFFFU)
    {
        tmp[0] = (char)(0xE0U | (cp >> 12));
        tmp[1] = (char)(0x80U | ((cp >> 6) & 0x3FU));
        tmp[2] = (char)(0x80U | (cp & 0x3FU));
        n      = 3;
    }
    else if (cp <= 0x10FFFFU)
    {
        tmp[0] = (char)(0xF0U | (cp >> 18));
        tmp[1] = (char)(0x80U | ((cp >> 12) & 0x3FU));
        tmp[2] = (char)(0x80U | ((cp >> 6) & 0x3FU));
        tmp[3] = (char)(0x80U | (cp & 0x3FU));
        n      = 4;
    }
    else
    {
        return false;
    }
    if (out != nullptr)
    {
        if (*pos + n > out_cap)
        {
            return false;
        }
        memcpy(out + *pos, tmp, n);
    }
    *pos += n;
    return true;
}

// Validates RFC 8259 string body (without surrounding quotes) and optionally
// decodes escapes (including \uXXXX and UTF-16 surrogate pairs) into `out`.
static bool
lsp_json_unescape_str(Str inner, char *out, usize out_cap, usize *out_len)
{
    const char *p   = inner.ptr;
    const char *end = inner.ptr + inner.len;
    usize       pos = 0;

    while (p < end)
    {
        unsigned char c = (unsigned char)*p;
        if (c < 0x20U)
        {
            return false;
        }
        if (c != '\\')
        {
            if (out != nullptr)
            {
                if (pos >= out_cap)
                {
                    return false;
                }
                out[pos] = (char)c;
            }
            pos++;
            p++;
            continue;
        }
        p++;
        if (p >= end)
        {
            return false;
        }
        char esc = *p++;
        char ch  = 0;
        switch (esc)
        {
            case '"':
                ch = '"';
                break;
            case '\\':
                ch = '\\';
                break;
            case '/':
                ch = '/';
                break;
            case 'b':
                ch = '\b';
                break;
            case 'f':
                ch = '\f';
                break;
            case 'n':
                ch = '\n';
                break;
            case 'r':
                ch = '\r';
                break;
            case 't':
                ch = '\t';
                break;
            case 'u':
                {
                    u32 cp = 0;
                    if (!lsp_json_parse_u4(p, end, &cp))
                    {
                        return false;
                    }
                    p += 4;
                    if (cp >= 0xD800U && cp <= 0xDBFFU)
                    {
                        if (p + 2 > end || p[0] != '\\' || p[1] != 'u')
                        {
                            return false;
                        }
                        u32 lo = 0;
                        if (!lsp_json_parse_u4(p + 2, end, &lo) ||
                            lo < 0xDC00U || lo > 0xDFFFU)
                        {
                            return false;
                        }
                        p += 6;
                        cp = 0x10000U +
                             (((cp - 0xD800U) << 10) | (lo - 0xDC00U));
                    }
                    else if (cp >= 0xDC00U && cp <= 0xDFFFU)
                    {
                        return false;
                    }
                    if (!lsp_json_append_utf8(cp, out, out_cap, &pos))
                    {
                        return false;
                    }
                    continue;
                }
            default:
                return false;
        }
        if (out != nullptr)
        {
            if (pos >= out_cap)
            {
                return false;
            }
            out[pos] = ch;
        }
        pos++;
    }
    if (out_len != nullptr)
    {
        *out_len = pos;
    }
    return true;
}

static bool lsp_json_raw_str_eq(Str raw_inner, const char *lit)
{
    usize lit_len = strlen(lit);
    char  buf[128];
    if (lit_len > sizeof(buf))
    {
        return false;
    }
    usize out_len = 0;
    if (!lsp_json_unescape_str(raw_inner, buf, lit_len, &out_len))
    {
        return false;
    }
    return out_len == lit_len && memcmp(buf, lit, lit_len) == 0;
}

static bool lsp_json_validate_number(Str raw)
{
    if (raw.len == 0)
    {
        return false;
    }
    usize i = 0;
    if (raw.ptr[i] == '-')
    {
        i++;
        if (i >= raw.len)
        {
            return false;
        }
    }
    if (raw.ptr[i] == '0')
    {
        i++;
    }
    else if (raw.ptr[i] >= '1' && raw.ptr[i] <= '9')
    {
        i++;
        while (i < raw.len && raw.ptr[i] >= '0' && raw.ptr[i] <= '9')
        {
            i++;
        }
    }
    else
    {
        return false;
    }
    if (i < raw.len && raw.ptr[i] == '.')
    {
        i++;
        if (i >= raw.len || raw.ptr[i] < '0' || raw.ptr[i] > '9')
        {
            return false;
        }
        while (i < raw.len && raw.ptr[i] >= '0' && raw.ptr[i] <= '9')
        {
            i++;
        }
    }
    if (i < raw.len && (raw.ptr[i] == 'e' || raw.ptr[i] == 'E'))
    {
        i++;
        if (i < raw.len && (raw.ptr[i] == '+' || raw.ptr[i] == '-'))
        {
            i++;
        }
        if (i >= raw.len || raw.ptr[i] < '0' || raw.ptr[i] > '9')
        {
            return false;
        }
        while (i < raw.len && raw.ptr[i] >= '0' && raw.ptr[i] <= '9')
        {
            i++;
        }
    }
    return i == raw.len;
}

static bool lsp_json_is_valid_id(Str id_raw)
{
    if (id_raw.len == 0)
    {
        return false;
    }
    if (id_raw.ptr[0] == '"')
    {
        if (id_raw.len < 2 || id_raw.ptr[id_raw.len - 1] != '"')
        {
            return false;
        }
        Str inner = str_from_parts(id_raw.ptr + 1, id_raw.len - 2);
        return lsp_json_unescape_str(inner, nullptr, 0, nullptr);
    }
    return lsp_json_validate_number(id_raw);
}

static void pending_ids_add(PendingIdList *list, Str id_raw)
{
    if (!lsp_json_is_valid_id(id_raw) || list->count >= LSP_MAX_PENDING_IDS)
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
        char **g = (char **)realloc((void *)list->ids, ncap * sizeof(char *));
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
    free((void *)list->ids);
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

        if (!got_id && lsp_json_raw_str_eq(key, "id"))
        {
            Str cand = str_from_parts(vstart, (usize)(p - vstart));
            if (lsp_json_is_valid_id(cand))
            {
                *out_id = cand;
            }
            got_id = true;
        }
        else if (!got_meth && lsp_json_raw_str_eq(key, "method"))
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

static bool lsp_json_method_eq(Str raw_method, const char *lit)
{
    return lsp_json_raw_str_eq(raw_method, lit);
}

static bool lsp_is_notification_method(Str method)
{
    return lsp_json_method_eq(method, "exit") ||
           lsp_json_method_eq(method, "initialized") ||
           lsp_json_method_eq(method, "textDocument/didOpen") ||
           lsp_json_method_eq(method, "textDocument/didChange") ||
           lsp_json_method_eq(method, "textDocument/didClose") ||
           lsp_json_method_eq(method, "textDocument/didSave") ||
           lsp_json_method_eq(method, "workspace/didChangeWorkspaceFolders") ||
           lsp_json_method_eq(method, "workspace/didChangeWatchedFiles") ||
           lsp_json_method_eq(method, "$/cancelRequest") ||
           lsp_json_method_eq(method, "$/setTrace");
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

    bool valid_id = lsp_json_is_valid_id(id_raw);
    if (valid_id && !lsp_is_notification_method(method))
    {
        pending_ids_add(&sup->pending_ids, id_raw);
    }

    if (lsp_json_method_eq(method, "initialize"))
    {
        if (sup->init_raw == nullptr && valid_id)
        {
            sup->init_raw = (char *)malloc(raw_len + 1);
            if (sup->init_raw != nullptr)
            {
                memcpy(sup->init_raw, raw, raw_len);
                sup->init_raw[raw_len] = '\0';
                sup->init_len          = raw_len;
                free(sup->init_id);
                sup->init_id = (char *)malloc(id_raw.len + 1);
                if (sup->init_id != nullptr)
                {
                    memcpy(sup->init_id, id_raw.ptr, id_raw.len);
                    sup->init_id[id_raw.len] = '\0';
                }
            }
        }
        return;
    }
    if (lsp_json_method_eq(method, "initialized"))
    {
        sup->saw_initialized = true;
        return;
    }
    if (lsp_json_method_eq(method, "exit"))
    {
        sup->saw_exit = true;
        return;
    }
    if (lsp_json_method_eq(method, "workspace/didChangeWorkspaceFolders"))
    {
        supervisor_record_ws_folders_msg(sup, raw, raw_len);
        return;
    }

    bool is_open   = lsp_json_method_eq(method, "textDocument/didOpen");
    bool is_change = lsp_json_method_eq(method, "textDocument/didChange");
    bool is_save   = lsp_json_method_eq(method, "textDocument/didSave");
    bool is_close  = lsp_json_method_eq(method, "textDocument/didClose");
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
    BuildPlan       *plan,
    SupervisorState *sup_to_free,
    LspFrameReader  *client_reader_to_free,
    LspFrameReader  *worker_reader_to_free,
    pid_t           *out_pid,
    int             *out_to_worker,
    int             *out_from_worker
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
        if (dup2(to_w[0], STDIN_FILENO) < 0 ||
            dup2(from_w[1], STDOUT_FILENO) < 0)
        {
            _exit(126);
        }
        (void)close(to_w[0]);
        (void)close(to_w[1]);
        (void)close(from_w[0]);
        (void)close(from_w[1]);
        if (sup_to_free != nullptr)
        {
            supervisor_state_free(sup_to_free);
        }
        if (client_reader_to_free != nullptr)
        {
            lsp_fr_free(client_reader_to_free);
        }
        if (worker_reader_to_free != nullptr)
        {
            lsp_fr_free(worker_reader_to_free);
        }
        _exit(lsp_worker_main(plan));
    }

    (void)close(to_w[0]);
    (void)close(from_w[1]);
    (void)lsp_set_nonblock(to_w[1]);
    (void)lsp_set_nonblock(from_w[0]);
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

    supervisor_enqueue_post_init(sup);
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

    if (!supervisor_spawn_worker(
            plan,
            nullptr,
            nullptr,
            nullptr,
            &worker_pid,
            &to_worker,
            &from_worker
        ))
    {
        return lsp_worker_main(plan);
    }

    int stdin_orig_flags  = lsp_set_nonblock(STDIN_FILENO);
    int stdout_orig_flags = lsp_set_nonblock(STDOUT_FILENO);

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
                Str  id_raw  = STR_EMPTY;
                bool matched = (sup.init_id == nullptr) ||
                               (lsp_extract_top_level_id(wmsg, wlen, &id_raw) &&
                                str_eq_cstr(id_raw, sup.init_id));
                free(wmsg);
                if (matched)
                {
                    supervisor_enqueue_post_init(&sup);
                    supervisor_replay_advance_doc(&sup);
                }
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
                    &sup,
                    &client_reader,
                    &worker_reader,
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
            if (!lsp_wq_flush(&sup.to_worker_q, to_worker) ||
                (client_eof && sup.to_worker_q.len == 0 &&
                 !client_waiting_for_wq &&
                 !lsp_fr_prepare_frame(&client_reader, nullptr)))
            {
                // Worker pipe broke (reaped via POLLIN/POLLHUP) or client EOF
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
    lsp_restore_fd_flags(STDIN_FILENO, stdin_orig_flags);
    lsp_restore_fd_flags(STDOUT_FILENO, stdout_orig_flags);
    lsp_fr_free(&client_reader);
    lsp_fr_free(&worker_reader);
    supervisor_state_free(&sup);
    return final_code;
}
