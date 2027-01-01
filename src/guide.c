// guide.c — Offline embedded reference cards for humans and AI coding agents.
// Reads static `GUIDE_TOPICS` from `guide_data.h` (zero heap, zero sidecar
// files).

#include "guide.h"
#include "guide_data.h"
#include "term.h"
#include "types.h"

#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#define GUIDE_STDOUT_FD 1
#define GUIDE_STDERR_FD 2
#else
#include <unistd.h>
#define GUIDE_STDOUT_FD STDOUT_FILENO
#define GUIDE_STDERR_FD STDERR_FILENO
#endif

typedef struct
{
    const char *bold;
    const char *red;
    const char *green;
    const char *yellow;
    const char *cyan;
    const char *dim;
    const char *reset;
} GuideTheme;

static GuideTheme guide_theme(bool use_color)
{
    return (GuideTheme){
        .bold   = term_code(use_color, ANSI_BOLD),
        .red    = term_code(use_color, ANSI_RED),
        .green  = term_code(use_color, ANSI_GREEN),
        .yellow = term_code(use_color, ANSI_YELLOW),
        .cyan   = term_code(use_color, ANSI_CYAN),
        .dim    = term_code(use_color, ANSI_DIM),
        .reset  = term_code(use_color, ANSI_RESET),
    };
}

static char guide_ascii_lower(char c)
{
    unsigned char uc = (unsigned char)c;
    if (uc >= 'A' && uc <= 'Z')
    {
        return (char)(uc + ('a' - 'A'));
    }
    return c;
}

static bool guide_is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static bool guide_streq_ci(const char *a, const char *b)
{
    if (a == nullptr || b == nullptr)
    {
        return false;
    }
    while (*a != '\0' && *b != '\0')
    {
        if (guide_ascii_lower(*a) != guide_ascii_lower(*b))
        {
            return false;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static bool guide_streq_ci_n(const char *a, size_t alen, const char *b)
{
    if (a == nullptr || b == nullptr)
    {
        return false;
    }
    size_t blen = strlen(b);
    if (alen != blen)
    {
        return false;
    }
    for (size_t i = 0; i < alen; i++)
    {
        if (guide_ascii_lower(a[i]) != guide_ascii_lower(b[i]))
        {
            return false;
        }
    }
    return true;
}

static bool guide_contains_ci(
    const char *hay,
    size_t      hay_len,
    const char *needle,
    size_t      needle_len
)
{
    if (needle_len == 0)
    {
        return true;
    }
    if (needle_len > hay_len)
    {
        return false;
    }
    size_t limit = hay_len - needle_len;
    for (size_t i = 0; i <= limit; i++)
    {
        size_t j = 0;
        while (j < needle_len &&
               guide_ascii_lower(hay[i + j]) == guide_ascii_lower(needle[j]))
        {
            j++;
        }
        if (j == needle_len)
        {
            return true;
        }
    }
    return false;
}

static size_t
guide_levenshtein_ci(const char *a, size_t alen, const char *b, size_t blen)
{
    if (alen > 63u)
    {
        alen = 63u;
    }
    if (blen > 63u)
    {
        blen = 63u;
    }
    size_t prev[64] = {};
    size_t curr[64] = {};
    for (size_t j = 0; j <= blen; j++)
    {
        prev[j] = j;
    }
    for (size_t i = 1; i <= alen; i++)
    {
        curr[0] = i;
        char ca = guide_ascii_lower(a[i - 1]);
        for (size_t j = 1; j <= blen; j++)
        {
            size_t cost = (ca == guide_ascii_lower(b[j - 1])) ? 0u : 1u;
            size_t del  = prev[j] + 1u;
            size_t ins  = curr[j - 1] + 1u;
            size_t sub  = prev[j - 1] + cost;
            size_t best = del < ins ? del : ins;
            if (sub < best)
            {
                best = sub;
            }
            curr[j] = best;
        }
        memcpy(prev, curr, (blen + 1u) * sizeof(size_t));
    }
    return prev[blen];
}

static bool guide_topic_has_alias(const GuideTopic *t, const char *name)
{
    const char *p = t->aliases;
    while (*p != '\0')
    {
        const char *comma = strchr(p, ',');
        size_t      len   = comma != nullptr ? (size_t)(comma - p) : strlen(p);
        if (guide_streq_ci_n(p, len, name))
        {
            return true;
        }
        if (comma == nullptr)
        {
            break;
        }
        p = comma + 1;
    }
    return false;
}

static const GuideTopic *guide_find_topic(const char *name)
{
    for (size_t i = 0; i < GUIDE_TOPIC_COUNT; i++)
    {
        if (guide_streq_ci(GUIDE_TOPICS[i].id, name))
        {
            return &GUIDE_TOPICS[i];
        }
    }
    for (size_t i = 0; i < GUIDE_TOPIC_COUNT; i++)
    {
        if (guide_topic_has_alias(&GUIDE_TOPICS[i], name))
        {
            return &GUIDE_TOPICS[i];
        }
    }
    return nullptr;
}

static size_t
guide_match_score(const char *name, size_t nlen, const char *cand, size_t clen)
{
    if (nlen == 0u || clen == 0u)
    {
        return 999u;
    }
    size_t d = guide_levenshtein_ci(name, nlen, cand, clen);
    if (nlen >= 3u && clen >= nlen && guide_streq_ci_n(cand, nlen, name))
    {
        if (d > 1u)
        {
            d = 1u;
        }
    }
    size_t max_d = (nlen <= 4u || clen <= 4u) ? 1u : 2u;
    if (d > max_d || d >= nlen || d >= clen)
    {
        return 999u;
    }
    return d;
}

static const char *guide_suggest_topic(const char *name)
{
    size_t      nlen      = strlen(name);
    const char *best_id   = nullptr;
    size_t      best_dist = 999u;

    for (size_t i = 0; i < GUIDE_TOPIC_COUNT; i++)
    {
        const GuideTopic *t = &GUIDE_TOPICS[i];
        size_t d = guide_match_score(name, nlen, t->id, strlen(t->id));
        if (d < best_dist)
        {
            best_dist = d;
            best_id   = t->id;
        }

        const char *p = t->aliases;
        while (*p != '\0')
        {
            const char *comma = strchr(p, ',');
            size_t alen = comma != nullptr ? (size_t)(comma - p) : strlen(p);
            size_t ad   = guide_match_score(name, nlen, p, alen);
            if (ad < best_dist)
            {
                best_dist = ad;
                best_id   = t->id;
            }
            if (comma == nullptr)
            {
                break;
            }
            p = comma + 1;
        }
    }
    return best_id;
}

static void guide_fprint_safe_text(FILE *out, const char *s)
{
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++)
    {
        if (*p < 0x20u || *p == 0x7fu)
        {
            (void)fprintf(out, "\\x%02x", (unsigned int)*p);
        }
        else
        {
            (void)fputc((int)*p, out);
        }
    }
}

static void guide_fprint_json_str(FILE *out, const char *s, size_t len)
{
    (void)fputc('"', out);
    for (size_t i = 0; i < len; i++)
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
            default:
                if (c < 0x20u || c == 0x7fu)
                {
                    (void)fprintf(out, "\\u%04x", (unsigned int)c);
                }
                else if (c < 0x80u)
                {
                    (void)fputc((int)c, out);
                }
                else
                {
                    // Validate UTF-8 sequence; replace invalid bytes with
                    // U+FFFD
                    size_t seq = 0u;
                    if ((c & 0xe0u) == 0xc0u && i + 1u < len &&
                        ((unsigned char)s[i + 1u] & 0xc0u) == 0x80u &&
                        c >= 0xc2u)
                    {
                        seq = 2u;
                    }
                    else if ((c & 0xf0u) == 0xe0u && i + 2u < len &&
                             ((unsigned char)s[i + 1u] & 0xc0u) == 0x80u &&
                             ((unsigned char)s[i + 2u] & 0xc0u) == 0x80u)
                    {
                        seq = 3u;
                    }
                    else if ((c & 0xf8u) == 0xf0u && i + 3u < len &&
                             c <= 0xf4u &&
                             ((unsigned char)s[i + 1u] & 0xc0u) == 0x80u &&
                             ((unsigned char)s[i + 2u] & 0xc0u) == 0x80u &&
                             ((unsigned char)s[i + 3u] & 0xc0u) == 0x80u)
                    {
                        seq = 4u;
                    }
                    if (seq > 0u)
                    {
                        (void)fwrite(s + i, 1u, seq, out);
                        i += seq - 1u;
                    }
                    else
                    {
                        (void)fputs("\\ufffd", out);
                    }
                }
                break;
        }
    }
    (void)fputc('"', out);
}

static void guide_fprint_json_aliases(FILE *out, const char *aliases)
{
    (void)fputc('[', out);
    const char *p     = aliases;
    bool        first = true;
    while (*p != '\0')
    {
        const char *comma = strchr(p, ',');
        size_t      len   = comma != nullptr ? (size_t)(comma - p) : strlen(p);
        if (len > 0u)
        {
            if (!first)
            {
                (void)fputc(',', out);
            }
            first = false;
            guide_fprint_json_str(out, p, len);
        }
        if (comma == nullptr)
        {
            break;
        }
        p = comma + 1;
    }
    (void)fputc(']', out);
}

static int guide_finish_stdout(void)
{
    if (fflush(stdout) != 0 || ferror(stdout) != 0)
    {
        return 1;
    }
    return 0;
}

static void guide_section(FILE *out, GuideTheme t, const char *title)
{
    (void)fprintf(
        out,
        "\n  %s╭─[%s %s%s%s %s]%s\n",
        t.dim,
        t.reset,
        t.bold,
        title,
        t.reset,
        t.dim,
        t.reset
    );
}

static void guide_row(
    FILE       *out,
    GuideTheme  t,
    bool        is_last,
    const char *color,
    const char *item,
    const char *desc
)
{
    (void)fprintf(
        out,
        "  %s%s%s %s%-16s%s %s\n",
        t.dim,
        is_last ? "╰─" : "├─",
        t.reset,
        color,
        item,
        t.reset,
        desc
    );
}

void guide_print_help(bool plain)
{
    bool       use_color = !plain && term_has_color(GUIDE_STDERR_FD);
    GuideTheme t         = guide_theme(use_color);

    (void)fprintf(
        stderr,
        "%s%stinoc[GUIDE]%s%s: %s — %zu offline reference cards%s\n"
        "  %susage:%s tinoc guide [topic | subcommand] [flags]\n",
        t.bold,
        t.cyan,
        t.reset,
        t.bold,
        TINOC_VERSION,
        GUIDE_TOPIC_COUNT,
        t.reset,
        t.dim,
        t.reset
    );

    guide_section(stderr, t, "subcommands");
    guide_row(
        stderr,
        t,
        false,
        t.bold,
        "(none)",
        "print 'start' quickstart card + topic index"
    );
    guide_row(
        stderr,
        t,
        false,
        t.bold,
        "<topic>",
        "show card by id or alias (e.g. memory, errors, std)"
    );
    guide_row(
        stderr,
        t,
        false,
        t.bold,
        "list, ls",
        "list all topics with summaries and aliases"
    );
    guide_row(
        stderr,
        t,
        false,
        t.bold,
        "search, find <q>",
        "search all cards (id, aliases, title, summary, body)"
    );
    guide_row(stderr, t, true, t.bold, "help", "show this guide help");

    guide_section(stderr, t, "flags");
    guide_row(
        stderr,
        t,
        false,
        t.yellow,
        "--all",
        "print all offline cards sequentially"
    );
    guide_row(
        stderr,
        t,
        false,
        t.yellow,
        "--json",
        "emit structured JSON on stdout"
    );
    guide_row(
        stderr,
        t,
        true,
        t.yellow,
        "--plain",
        "disable ANSI colors and box framing"
    );

    guide_section(stderr, t, "topics");
    for (size_t i = 0; i < GUIDE_TOPIC_COUNT; i++)
    {
        const GuideTopic *topic = &GUIDE_TOPICS[i];
        guide_row(
            stderr,
            t,
            i + 1u == GUIDE_TOPIC_COUNT,
            t.cyan,
            topic->id,
            topic->summary
        );
    }
}

static void guide_print_body(const GuideTopic *t, bool use_color)
{
    if (!use_color)
    {
        (void)fwrite(t->body, 1u, t->body_len, stdout);
        return;
    }

    const char *p        = t->body;
    const char *end      = t->body + t->body_len;
    bool        in_fence = false;
    while (p < end)
    {
        const char *nl   = (const char *)memchr(p, '\n', (size_t)(end - p));
        size_t      llen = nl != nullptr ? (size_t)(nl - p) : (size_t)(end - p);

        if (llen >= 3u && p[0] == '`' && p[1] == '`' && p[2] == '`')
        {
            in_fence = !in_fence;
            (void)fputs(ANSI_DIM, stdout);
            (void)fwrite(p, 1u, llen, stdout);
            (void)fputs(ANSI_RESET, stdout);
        }
        else if (!in_fence && llen >= 2u && p[0] == '#' && p[1] == ' ')
        {
            (void)fputs(ANSI_BOLD ANSI_CYAN, stdout);
            (void)fwrite(p, 1u, llen, stdout);
            (void)fputs(ANSI_RESET, stdout);
        }
        else if (!in_fence && llen >= 3u && p[0] == '#' && p[1] == '#' &&
                 p[2] == ' ')
        {
            (void)fputs(ANSI_BOLD, stdout);
            (void)fwrite(p, 1u, llen, stdout);
            (void)fputs(ANSI_RESET, stdout);
        }
        else
        {
            (void)fwrite(p, 1u, llen, stdout);
        }

        if (nl == nullptr)
        {
            break;
        }
        (void)fputc('\n', stdout);
        p = nl + 1;
    }
}

static void guide_print_topic_table(bool use_color, bool plain)
{
    if (plain)
    {
        (void)fputs(
            "Topics (run 'tinoc guide <topic>' or 'tinoc guide search "
            "<query>')\n",
            stdout
        );
        for (size_t i = 0; i < GUIDE_TOPIC_COUNT; i++)
        {
            const GuideTopic *topic = &GUIDE_TOPICS[i];
            (void)fprintf(stdout, "  %-12s  %s\n", topic->id, topic->summary);
        }
        return;
    }

    GuideTheme t = guide_theme(use_color);
    guide_section(stdout, t, "Topics");
    for (size_t i = 0; i < GUIDE_TOPIC_COUNT; i++)
    {
        const GuideTopic *topic = &GUIDE_TOPICS[i];
        (void)fprintf(
            stdout,
            "  %s%s%s %s%-12s%s  %s\n",
            t.dim,
            (i + 1u == GUIDE_TOPIC_COUNT) ? "╰─" : "├─",
            t.reset,
            t.cyan,
            topic->id,
            t.reset,
            topic->summary
        );
    }
    (void)fprintf(
        stdout,
        "\n  %shint:%s run 'tinoc guide <topic>', 'tinoc guide search "
        "<query>', or 'tinoc guide help'\n",
        t.dim,
        t.reset
    );
}

static int guide_cmd_list(bool json, bool use_color, bool plain)
{
    if (json)
    {
        (void)fputs("{\"version\":", stdout);
        guide_fprint_json_str(stdout, TINOC_VERSION, strlen(TINOC_VERSION));
        (void)fprintf(stdout, ",\"count\":%zu,\"topics\":[", GUIDE_TOPIC_COUNT);
        for (size_t i = 0; i < GUIDE_TOPIC_COUNT; i++)
        {
            const GuideTopic *t = &GUIDE_TOPICS[i];
            if (i > 0u)
            {
                (void)fputc(',', stdout);
            }
            (void)fputs("{\"id\":", stdout);
            guide_fprint_json_str(stdout, t->id, strlen(t->id));
            (void)fputs(",\"aliases\":", stdout);
            guide_fprint_json_aliases(stdout, t->aliases);
            (void)fputs(",\"title\":", stdout);
            guide_fprint_json_str(stdout, t->title, strlen(t->title));
            (void)fputs(",\"summary\":", stdout);
            guide_fprint_json_str(stdout, t->summary, strlen(t->summary));
            (void)fputc('}', stdout);
        }
        (void)fputs("]}\n", stdout);
        return guide_finish_stdout();
    }

    if (plain)
    {
        (void)fprintf(
            stdout,
            "tinoc[GUIDE]: %s — %zu offline cards\n\n",
            TINOC_VERSION,
            GUIDE_TOPIC_COUNT
        );
        for (size_t i = 0; i < GUIDE_TOPIC_COUNT; i++)
        {
            const GuideTopic *topic = &GUIDE_TOPICS[i];
            (void)fprintf(
                stdout,
                "  %-12s  %s  [%s]\n",
                topic->id,
                topic->summary,
                topic->aliases
            );
        }
        return guide_finish_stdout();
    }

    GuideTheme t = guide_theme(use_color);
    (void)fprintf(
        stdout,
        "%s%stinoc[GUIDE]%s%s: %s — %zu offline cards%s\n",
        t.bold,
        t.cyan,
        t.reset,
        t.bold,
        TINOC_VERSION,
        GUIDE_TOPIC_COUNT,
        t.reset
    );
    guide_section(stdout, t, "topics");
    for (size_t i = 0; i < GUIDE_TOPIC_COUNT; i++)
    {
        const GuideTopic *topic = &GUIDE_TOPICS[i];
        (void)fprintf(
            stdout,
            "  %s%s%s %s%-12s%s  %s  %s[%s]%s\n",
            t.dim,
            (i + 1u == GUIDE_TOPIC_COUNT) ? "╰─" : "├─",
            t.reset,
            t.cyan,
            topic->id,
            t.reset,
            topic->summary,
            t.dim,
            topic->aliases,
            t.reset
        );
    }
    return guide_finish_stdout();
}

static int guide_cmd_all(bool json, bool use_color)
{
    if (json)
    {
        (void)fputs("{\"version\":", stdout);
        guide_fprint_json_str(stdout, TINOC_VERSION, strlen(TINOC_VERSION));
        (void)fprintf(stdout, ",\"count\":%zu,\"topics\":[", GUIDE_TOPIC_COUNT);
        for (size_t i = 0; i < GUIDE_TOPIC_COUNT; i++)
        {
            const GuideTopic *t = &GUIDE_TOPICS[i];
            if (i > 0u)
            {
                (void)fputc(',', stdout);
            }
            (void)fputs("{\"id\":", stdout);
            guide_fprint_json_str(stdout, t->id, strlen(t->id));
            (void)fputs(",\"aliases\":", stdout);
            guide_fprint_json_aliases(stdout, t->aliases);
            (void)fputs(",\"title\":", stdout);
            guide_fprint_json_str(stdout, t->title, strlen(t->title));
            (void)fputs(",\"summary\":", stdout);
            guide_fprint_json_str(stdout, t->summary, strlen(t->summary));
            (void)fputs(",\"body\":", stdout);
            guide_fprint_json_str(stdout, t->body, t->body_len);
            (void)fputc('}', stdout);
        }
        (void)fputs("]}\n", stdout);
        return guide_finish_stdout();
    }

    for (size_t i = 0; i < GUIDE_TOPIC_COUNT; i++)
    {
        if (i > 0u)
        {
            (void)fputc('\n', stdout);
        }
        guide_print_body(&GUIDE_TOPICS[i], use_color);
    }
    return guide_finish_stdout();
}

static int guide_cmd_topic(
    const char *name,
    bool        include_table,
    bool        json,
    bool        use_color,
    bool        plain
)
{
    const GuideTopic *t = guide_find_topic(name);
    if (t == nullptr)
    {
        const char *sugg = guide_suggest_topic(name);
        if (json)
        {
            (void)fputs("{\"version\":", stdout);
            guide_fprint_json_str(stdout, TINOC_VERSION, strlen(TINOC_VERSION));
            (
                void
            )fputs(",\"error\":\"unknown guide topic\",\"topic\":", stdout);
            guide_fprint_json_str(stdout, name, strlen(name));
            if (sugg != nullptr)
            {
                (void)fputs(",\"suggestion\":", stdout);
                guide_fprint_json_str(stdout, sugg, strlen(sugg));
            }
            (void)fputs("}\n", stdout);
            (void)guide_finish_stdout();
            return 1;
        }
        bool       err_color = !plain && term_has_color(GUIDE_STDERR_FD);
        GuideTheme et        = guide_theme(err_color);
        (void)fprintf(
            stderr,
            "%s%serror[GUIDE]%s%s: unknown guide topic '",
            et.bold,
            et.red,
            et.reset,
            et.bold
        );
        guide_fprint_safe_text(stderr, name);
        (void)fprintf(stderr, "'%s\n", et.reset);
        if (sugg != nullptr)
        {
            (void)fprintf(
                stderr,
                "  %s├─%s %shelp:%s did you mean 'tinoc guide %s'?\n",
                et.dim,
                et.reset,
                et.cyan,
                et.reset,
                sugg
            );
        }
        (void)fprintf(
            stderr,
            "  %s╰─%s %shelp:%s run 'tinoc guide list' to see all %zu topics "
            "(or 'tinoc guide help')\n",
            et.dim,
            et.reset,
            et.cyan,
            et.reset,
            GUIDE_TOPIC_COUNT
        );
        return 1;
    }

    if (json)
    {
        (void)fputs("{\"version\":", stdout);
        guide_fprint_json_str(stdout, TINOC_VERSION, strlen(TINOC_VERSION));
        (void)fputs(",\"id\":", stdout);
        guide_fprint_json_str(stdout, t->id, strlen(t->id));
        (void)fputs(",\"aliases\":", stdout);
        guide_fprint_json_aliases(stdout, t->aliases);
        (void)fputs(",\"title\":", stdout);
        guide_fprint_json_str(stdout, t->title, strlen(t->title));
        (void)fputs(",\"summary\":", stdout);
        guide_fprint_json_str(stdout, t->summary, strlen(t->summary));
        (void)fputs(",\"body\":", stdout);
        guide_fprint_json_str(stdout, t->body, t->body_len);
        (void)fputs("}\n", stdout);
        return guide_finish_stdout();
    }

    guide_print_body(t, use_color);
    if (include_table)
    {
        (void)fputc('\n', stdout);
        guide_print_topic_table(use_color, plain);
    }
    return guide_finish_stdout();
}

static int
guide_cmd_search(const BuildPlan *plan, bool json, bool use_color, bool plain)
{
    char   query[256] = {};
    size_t qlen       = 0u;

    for (size_t i = 1u; i < plan->guide_arg_count; i++)
    {
        const char *part = plan->guide_args[i];
        size_t      plen = strlen(part);
        if (qlen > 0u)
        {
            if (qlen + 2u >= sizeof(query))
            {
                break;
            }
            query[qlen++] = ' ';
        }
        size_t avail = sizeof(query) - 1u - qlen;
        if (plen > avail)
        {
            plen = avail;
        }
        if (plen > 0u)
        {
            memcpy(query + qlen, part, plen);
            qlen += plen;
        }
    }
    query[qlen] = '\0';

    // Trim leading/trailing ASCII whitespace to reject whitespace-only queries
    size_t start = 0u;
    while (start < qlen && guide_is_space(query[start]))
    {
        start++;
    }
    while (qlen > start && guide_is_space(query[qlen - 1u]))
    {
        qlen--;
    }
    if (start > 0u && qlen > start)
    {
        memmove(query, query + start, qlen - start);
    }
    qlen -= start;
    query[qlen] = '\0';

    if (qlen == 0u)
    {
        if (json)
        {
            (void)fputs("{\"version\":", stdout);
            guide_fprint_json_str(stdout, TINOC_VERSION, strlen(TINOC_VERSION));
            (void)fputs(
                ",\"error\":\"expected search query after 'guide search'\"}\n",
                stdout
            );
            (void)guide_finish_stdout();
            return 1;
        }
        bool       err_color = !plain && term_has_color(GUIDE_STDERR_FD);
        GuideTheme et        = guide_theme(err_color);
        (void)fprintf(
            stderr,
            "%s%serror[GUIDE]%s%s: expected search query after 'guide "
            "search'%s\n"
            "  %s╰─%s %shelp:%s e.g. 'tinoc guide search Arena'\n",
            et.bold,
            et.red,
            et.reset,
            et.bold,
            et.reset,
            et.dim,
            et.reset,
            et.cyan,
            et.reset
        );
        return 1;
    }

    const size_t max_hits   = 100u;
    size_t       total_hits = 0u;
    bool         first_json = true;
    GuideTheme   gt         = guide_theme(use_color);

    if (json)
    {
        (void)fputs("{\"version\":", stdout);
        guide_fprint_json_str(stdout, TINOC_VERSION, strlen(TINOC_VERSION));
        (void)fputs(",\"query\":", stdout);
        guide_fprint_json_str(stdout, query, qlen);
        (void)fputs(",\"hits\":[", stdout);
    }
    else if (!plain)
    {
        (void)fprintf(
            stdout,
            "%s%stinoc[GUIDE]%s%s: search '",
            gt.bold,
            gt.cyan,
            gt.reset,
            gt.bold
        );
        guide_fprint_safe_text(stdout, query);
        (void)fprintf(stdout, "'%s\n", gt.reset);
    }

    for (size_t i = 0; i < GUIDE_TOPIC_COUNT; i++)
    {
        const GuideTopic *t         = &GUIDE_TOPICS[i];
        bool              topic_hdr = false;

        // Also match topic metadata (id, aliases, title, summary) as line 0
        bool meta_match =
            guide_contains_ci(t->id, strlen(t->id), query, qlen) ||
            guide_contains_ci(t->aliases, strlen(t->aliases), query, qlen) ||
            guide_contains_ci(t->title, strlen(t->title), query, qlen) ||
            guide_contains_ci(t->summary, strlen(t->summary), query, qlen);
        if (meta_match)
        {
            total_hits++;
            if (total_hits <= max_hits)
            {
                if (json)
                {
                    if (!first_json)
                    {
                        (void)fputc(',', stdout);
                    }
                    first_json = false;
                    (void)fputs("{\"id\":", stdout);
                    guide_fprint_json_str(stdout, t->id, strlen(t->id));
                    (void)fputs(",\"title\":", stdout);
                    guide_fprint_json_str(stdout, t->title, strlen(t->title));
                    (void)fputs(",\"line\":0,\"text\":", stdout);
                    guide_fprint_json_str(
                        stdout,
                        t->summary,
                        strlen(t->summary)
                    );
                    (void)fputc('}', stdout);
                }
                else if (plain)
                {
                    topic_hdr = true;
                    (void)fprintf(stdout, "%s — %s\n", t->id, t->title);
                    (void)fprintf(stdout, "  meta %s\n", t->summary);
                }
                else
                {
                    topic_hdr = true;
                    (void)fprintf(
                        stdout,
                        "\n  %s╭─[%s %s%s%s%s %s— %s%s %s]%s\n"
                        "  %s│%s %smeta%s %s\n",
                        gt.dim,
                        gt.reset,
                        gt.bold,
                        gt.cyan,
                        t->id,
                        gt.reset,
                        gt.dim,
                        t->title,
                        gt.reset,
                        gt.dim,
                        gt.reset,
                        gt.dim,
                        gt.reset,
                        gt.dim,
                        gt.reset,
                        t->summary
                    );
                }
            }
        }

        const char *p       = t->body;
        const char *end     = t->body + t->body_len;
        size_t      line_no = 1u;

        while (p < end)
        {
            const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
            size_t llen = nl != nullptr ? (size_t)(nl - p) : (size_t)(end - p);

            if (guide_contains_ci(p, llen, query, qlen))
            {
                total_hits++;
                if (total_hits <= max_hits)
                {
                    if (json)
                    {
                        if (!first_json)
                        {
                            (void)fputc(',', stdout);
                        }
                        first_json = false;
                        (void)fputs("{\"id\":", stdout);
                        guide_fprint_json_str(stdout, t->id, strlen(t->id));
                        (void)fputs(",\"title\":", stdout);
                        guide_fprint_json_str(
                            stdout,
                            t->title,
                            strlen(t->title)
                        );
                        (
                            void
                        )fprintf(stdout, ",\"line\":%zu,\"text\":", line_no);
                        guide_fprint_json_str(stdout, p, llen);
                        (void)fputc('}', stdout);
                    }
                    else if (plain)
                    {
                        if (!topic_hdr)
                        {
                            topic_hdr = true;
                            (void)fprintf(stdout, "%s — %s\n", t->id, t->title);
                        }
                        (void)fprintf(stdout, "  L%-3zu ", line_no);
                        (void)fwrite(p, 1u, llen, stdout);
                        (void)fputc('\n', stdout);
                    }
                    else
                    {
                        if (!topic_hdr)
                        {
                            topic_hdr = true;
                            (void)fprintf(
                                stdout,
                                "\n  %s╭─[%s %s%s%s%s %s— %s%s %s]%s\n",
                                gt.dim,
                                gt.reset,
                                gt.bold,
                                gt.cyan,
                                t->id,
                                gt.reset,
                                gt.dim,
                                t->title,
                                gt.reset,
                                gt.dim,
                                gt.reset
                            );
                        }
                        (void)fprintf(
                            stdout,
                            "  %s│%s %sL%-3zu%s ",
                            gt.dim,
                            gt.reset,
                            gt.dim,
                            line_no,
                            gt.reset
                        );
                        (void)fwrite(p, 1u, llen, stdout);
                        (void)fputc('\n', stdout);
                    }
                }
            }

            if (nl == nullptr)
            {
                break;
            }
            p = nl + 1;
            line_no++;
        }
    }

    if (json)
    {
        (void)fprintf(stdout, "],\"total_matches\":%zu}\n", total_hits);
        return guide_finish_stdout();
    }

    if (total_hits == 0u)
    {
        if (plain)
        {
            (void)fputs("No guide entries matched '", stdout);
            guide_fprint_safe_text(stdout, query);
            (
                void
            )fputs("'. Run 'tinoc guide list' to browse all topics.\n", stdout);
        }
        else
        {
            (void)fprintf(
                stdout,
                "  %s╰─%s %sno entries matched '",
                gt.dim,
                gt.reset,
                gt.dim
            );
            guide_fprint_safe_text(stdout, query);
            (void)fprintf(
                stdout,
                "'%s  (run 'tinoc guide list' to browse all %zu topics)\n",
                gt.reset,
                GUIDE_TOPIC_COUNT
            );
        }
    }
    else if (total_hits > max_hits)
    {
        (void)fprintf(
            stdout,
            "\n  %s╰─ showing %zu of %zu matches%s\n",
            gt.dim,
            max_hits,
            total_hits,
            gt.reset
        );
    }
    return guide_finish_stdout();
}

static int guide_extra_arg_error(const char *arg, bool json, bool plain)
{
    if (json)
    {
        (void)fputs("{\"version\":", stdout);
        guide_fprint_json_str(stdout, TINOC_VERSION, strlen(TINOC_VERSION));
        (void)fputs(
            ",\"error\":\"unexpected extra argument for 'tinoc "
            "guide'\",\"arg\":",
            stdout
        );
        guide_fprint_json_str(stdout, arg, strlen(arg));
        (void)fputs("}\n", stdout);
        (void)guide_finish_stdout();
        return 1;
    }
    bool       err_color = !plain && term_has_color(GUIDE_STDERR_FD);
    GuideTheme et        = guide_theme(err_color);
    (void)fprintf(
        stderr,
        "%s%serror[GUIDE]%s%s: unexpected extra argument '",
        et.bold,
        et.red,
        et.reset,
        et.bold
    );
    guide_fprint_safe_text(stderr, arg);
    (void)fprintf(
        stderr,
        "' for 'tinoc guide'%s\n"
        "  %s╰─%s %shelp:%s use 'tinoc guide <topic>', 'tinoc guide search "
        "<query>', or 'tinoc guide help'\n",
        et.reset,
        et.dim,
        et.reset,
        et.cyan,
        et.reset
    );
    return 1;
}

int run_guide_command(const BuildPlan *plan)
{
    bool json      = plan->json;
    bool plain     = plan->plain;
    bool use_color = !json && !plain && term_has_color(GUIDE_STDOUT_FD);

    if (plan->test_all)
    {
        if (plan->guide_arg_count > 0u)
        {
            return guide_extra_arg_error(plan->guide_args[0], json, plain);
        }
        return guide_cmd_all(json, use_color);
    }

    if (plan->guide_arg_count == 0u)
    {
        return guide_cmd_topic("start", true, json, use_color, plain);
    }

    const char *first = plan->guide_args[0];
    if (guide_streq_ci(first, "help"))
    {
        guide_print_help(plain);
        return 0;
    }
    if (guide_streq_ci(first, "list") || guide_streq_ci(first, "ls"))
    {
        if (plan->guide_arg_count > 1u)
        {
            return guide_extra_arg_error(plan->guide_args[1], json, plain);
        }
        return guide_cmd_list(json, use_color, plain);
    }
    if (guide_streq_ci(first, "search") || guide_streq_ci(first, "find"))
    {
        return guide_cmd_search(plan, json, use_color, plain);
    }
    if (plan->guide_arg_count > 1u)
    {
        return guide_extra_arg_error(plan->guide_args[1], json, plain);
    }

    return guide_cmd_topic(first, false, json, use_color, plain);
}
