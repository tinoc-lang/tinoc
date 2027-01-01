// inspect.c — One-shot semantic symbol and cursor inspection (`tinoc inspect`).
// Reuses the compiler frontend + `LspIndex` directly without starting JSON-RPC.

#include "inspect.h"
#include "arena.h"
#include "diag.h"
#include "sema.h"
#include "term.h"

#include <ctype.h>
#include <limits.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *inspect_sym_kind_str(LspSymKind k)
{
    switch (k)
    {
        case LSP_SYM_VAR:
            return "var";
        case LSP_SYM_PARAM:
            return "param";
        case LSP_SYM_GLOBAL:
            return "global";
        case LSP_SYM_PROC:
            return "proc";
        case LSP_SYM_STRUCT:
            return "struct";
        case LSP_SYM_UNION:
            return "union";
        case LSP_SYM_ENUM:
            return "enum";
        case LSP_SYM_ENUM_VARIANT:
            return "variant";
        case LSP_SYM_FIELD:
            return "field";
        case LSP_SYM_ALIAS:
            return "type";
        case LSP_SYM_NAMESPACE:
            return "namespace";
        case LSP_SYM_TYPE_PARAM:
            return "type_param";
    }
    return "symbol";
}

// Parses `<file>:<line>:<col>` (1-based). Returns true if `:line:col` suffix
// was found and sets `out_path`, `out_line` (1-based), `out_col` (1-based).
static bool inspect_parse_target(
    const char *raw,
    char       *out_path,
    usize       out_cap,
    u32        *out_line,
    u32        *out_col
)
{
    *out_line = 0;
    *out_col  = 0;
    if (raw == nullptr || raw[0] == '\0')
    {
        out_path[0] = '\0';
        return false;
    }

    const char *last_colon = strrchr(raw, ':');
    if (last_colon != nullptr && last_colon > raw)
    {
        const char *p2   = last_colon + 1;
        bool        c_ok = (*p2 != '\0');
        while (*p2 != '\0')
        {
            if (!isdigit((unsigned char)*p2))
            {
                c_ok = false;
                break;
            }
            p2++;
        }
        if (c_ok)
        {
            const char *prev_colon = nullptr;
            for (const char *q = last_colon - 1; q >= raw; q--)
            {
                if (*q == ':')
                {
                    prev_colon = q;
                    break;
                }
                if (!isdigit((unsigned char)*q))
                {
                    break;
                }
            }
            if (prev_colon != nullptr && prev_colon > raw &&
                prev_colon + 1 < last_colon)
            {
                usize plen = (usize)(prev_colon - raw);
                if (plen < out_cap)
                {
                    memcpy(out_path, raw, plen);
                    out_path[plen]   = '\0';
                    unsigned long ln = strtoul(prev_colon + 1, nullptr, 10);
                    unsigned long cl = strtoul(last_colon + 1, nullptr, 10);
                    *out_line        = (u32)ln;
                    *out_col         = (u32)cl;
                    return true;
                }
            }
        }
    }

    (void)snprintf(out_path, out_cap, "%s", raw);
    return false;
}

static bool inspect_path_matches(
    Str         entry_path,
    const char *target_path,
    const char *canon_target
)
{
    if (entry_path.len == 0)
    {
        return false;
    }
    if (str_eq_cstr(entry_path, target_path))
    {
        return true;
    }
    if (canon_target != nullptr && canon_target[0] != '\0' &&
        str_eq_cstr(entry_path, canon_target))
    {
        return true;
    }
    // Check suffix match when one is relative and one is canonicalized
    char ebuf[PATH_MAX] = {};
    if (entry_path.len < sizeof(ebuf))
    {
        memcpy(ebuf, entry_path.ptr, entry_path.len);
        ebuf[entry_path.len]  = '\0';
        char ecanon[PATH_MAX] = {};
        if (canon_target != nullptr && canon_target[0] != '\0' &&
            realpath(ebuf, ecanon) != nullptr &&
            strcmp(ecanon, canon_target) == 0)
        {
            return true;
        }
    }
    return false;
}

static void inspect_write_entry_json(FILE *out, const LspEntry *e)
{
    (void)fputs("{\"name\":", out);
    diag_write_json_str_n(out, e->name.ptr, e->name.len);
    (void)fputs(",\"kind\":", out);
    diag_write_json_str(out, inspect_sym_kind_str(e->kind));
    if (e->owner.len > 0)
    {
        (void)fputs(",\"owner\":", out);
        diag_write_json_str_n(out, e->owner.ptr, e->owner.len);
    }
    (void)fputs(",\"type\":", out);
    diag_write_json_str_n(out, e->type_name.ptr, e->type_name.len);
    (void)fputs(",\"hover\":", out);
    diag_write_json_str_n(out, e->hover.ptr, e->hover.len);
    (void)fprintf(
        out,
        ",\"is_def\":%s,\"pub\":%s,\"mut\":%s",
        e->is_def ? "true" : "false",
        e->is_pub ? "true" : "false",
        e->is_mut ? "true" : "false"
    );
    (void)fputs(",\"doc\":", out);
    diag_write_json_str_n(out, e->doc.ptr, e->doc.len);
    (void)fputs(",\"path\":", out);
    diag_write_json_str_n(out, e->path.ptr, e->path.len);
    (void)fprintf(
        out,
        ",\"line\":%u,\"col\":%u,\"end_line\":%u,\"end_col\":%u",
        e->line + 1U,
        e->col + 1U,
        e->end_line + 1U,
        e->end_col + 1U
    );
    (void)fputs(",\"def_path\":", out);
    diag_write_json_str_n(out, e->def_path.ptr, e->def_path.len);
    (void)fprintf(
        out,
        ",\"def_line\":%u,\"def_col\":%u",
        e->def_line + 1U,
        e->def_col + 1U
    );
    if (e->has_layout)
    {
        (void)fprintf(
            out,
            ",\"layout\":{\"size\":%u,\"align\":%u,\"offset\":%u}",
            e->layout_size,
            e->layout_align,
            e->layout_offset
        );
    }
    (void)fputc('}', out);
}

int run_inspect_command(const BuildPlan *plan)
{
    if (plan->inspect_target == nullptr || plan->inspect_target[0] == '\0')
    {
        diag_fatal(
            DIAG_BUILD,
            "expected '<file>' or '<file>:<line>:<col>' after 'tinoc inspect'"
        );
    }

    char file_path[PATH_MAX] = {};
    u32  req_line            = 0;
    u32  req_col             = 0;
    bool has_cursor          = inspect_parse_target(
        plan->inspect_target,
        file_path,
        sizeof(file_path),
        &req_line,
        &req_col
    );

    if (!file_exists(file_path))
    {
        if (plan->json)
        {
            (void)fputs("{\"schema_version\":1,\"version\":", stdout);
            diag_write_json_str(stdout, TINOC_VERSION);
            (
                void
            )fputs(",\"command\":\"inspect\",\"ok\":false,\"file\":", stdout);
            diag_write_json_str(stdout, file_path);
            (void)fputs(
                ",\"error\":\"file not found\",\"diagnostics\":[]}\n",
                stdout
            );
            (void)fflush(stdout);
            return 1;
        }
        diag_fatal(DIAG_BUILD, "file not found: '%s'", file_path);
    }

    char canon_path[PATH_MAX] = {};
    (void)realpath(file_path, canon_path);

    Arena     arena       = arena_create(mb(64));
    BuildPlan check_plan  = *plan;
    check_plan.cmd        = CMD_CHECK;
    check_plan.input_path = file_path;

    const char *source = read_file_text(&arena, file_path);
    LspIndex    idx    = { .arena = &arena };
    DiagList    diags  = {};
    jmp_buf     trap;

    diag_reset_files();
    diag_error_count_reset();
    diag_collect_begin(&diags);
    diag_trap_begin(&trap, nullptr);
    sema_set_lsp_index(&idx);

    if (setjmp(trap) == 0)
    {
        tinoc_check_buffer(&arena, &check_plan, file_path, source);
    }

    sema_set_lsp_index(nullptr);
    diag_trap_end();
    diag_collect_end();
    lsp_index_finalize(&idx);

    UiTheme t = plan->plain ? ui_theme_fd(-1) : ui_theme_fd(STDOUT_FILENO);

    if (has_cursor && !plan->inspect_symbols)
    {
        // 0-based cursor for LspEntry comparison
        u32             qline     = req_line > 0 ? req_line - 1U : 0U;
        u32             qcol      = req_col > 0 ? req_col - 1U : 0U;
        const LspEntry *best      = nullptr;
        u32             best_span = UINT_MAX;

        for (const LspEntry *e = idx.head; e != nullptr; e = e->next)
        {
            if (!inspect_path_matches(e->path, file_path, canon_path))
            {
                continue;
            }
            if (qline < e->line || qline > e->end_line)
            {
                continue;
            }
            if (qline == e->line && qcol < e->col)
            {
                continue;
            }
            if (qline == e->end_line && qcol > e->end_col)
            {
                continue;
            }
            u32 span = (e->end_line - e->line) * 10000U +
                       (e->end_col >= e->col ? (e->end_col - e->col) : 0U);
            if (best == nullptr || span < best_span ||
                (span == best_span && e->is_def && !best->is_def))
            {
                best      = e;
                best_span = span;
            }
        }

        if (plan->json)
        {
            (void)fputs("{\"schema_version\":1,\"version\":", stdout);
            diag_write_json_str(stdout, TINOC_VERSION);
            (void)fprintf(
                stdout,
                ",\"command\":\"inspect\",\"ok\":%s,\"file\":",
                best != nullptr ? "true" : "false"
            );
            diag_write_json_str(stdout, file_path);
            (void)fprintf(
                stdout,
                ",\"line\":%u,\"col\":%u,\"symbol\":",
                req_line,
                req_col
            );
            if (best != nullptr)
            {
                inspect_write_entry_json(stdout, best);
            }
            else
            {
                (void)fputs("null", stdout);
            }
            (void)fputs(",\"diagnostics\":", stdout);
            diag_print_json_items(stdout, &diags);
            (void)fputs("}\n", stdout);
            (void)fflush(stdout);
        }
        else if (best == nullptr)
        {
            (void)fprintf(
                stderr,
                "%s%stinoc[INSPECT]%s: no symbol at %s:%u:%u\n",
                t.bold,
                t.yellow,
                t.reset,
                file_path,
                req_line,
                req_col
            );
        }
        else
        {
            (void)printf(
                "%s%stinoc[INSPECT]%s %s" STR_FMT "%s (%s)\n",
                t.bold,
                t.cyan,
                t.reset,
                t.bold,
                STR_ARG(best->name),
                t.reset,
                inspect_sym_kind_str(best->kind)
            );
            if (best->hover.len > 0)
            {
                (void)printf(
                    "  %s├─%s sig   " STR_FMT "\n",
                    t.dim,
                    t.reset,
                    STR_ARG(best->hover)
                );
            }
            if (best->type_name.len > 0)
            {
                (void)printf(
                    "  %s├─%s type  " STR_FMT "\n",
                    t.dim,
                    t.reset,
                    STR_ARG(best->type_name)
                );
            }
            if (best->doc.len > 0)
            {
                (void)printf(
                    "  %s├─%s doc   " STR_FMT "\n",
                    t.dim,
                    t.reset,
                    STR_ARG(best->doc)
                );
            }
            (void)printf(
                "  %s╰─%s def   " STR_FMT ":%u:%u\n",
                t.dim,
                t.reset,
                STR_ARG(best->def_path),
                best->def_line + 1U,
                best->def_col + 1U
            );
        }

        int rc = best != nullptr ? 0 : 1;
        diag_list_free(&diags);
        arena_destroy(&arena);
        return rc;
    }

    // Symbol list mode (`tinoc inspect <file> [--symbols] [--json]`)
    if (plan->json)
    {
        (void)fputs("{\"schema_version\":1,\"version\":", stdout);
        diag_write_json_str(stdout, TINOC_VERSION);
        (void)fputs(",\"command\":\"inspect\",\"ok\":true,\"file\":", stdout);
        diag_write_json_str(stdout, file_path);
        (void)fputs(",\"symbols\":[", stdout);
        bool first = true;
        for (const LspEntry *e = idx.head; e != nullptr; e = e->next)
        {
            if (!e->is_def)
            {
                continue;
            }
            if (!inspect_path_matches(e->path, file_path, canon_path))
            {
                continue;
            }
            if (!first)
            {
                (void)fputc(',', stdout);
            }
            first = false;
            inspect_write_entry_json(stdout, e);
        }
        (void)fputs("],\"diagnostics\":", stdout);
        diag_print_json_items(stdout, &diags);
        (void)fputs("}\n", stdout);
        (void)fflush(stdout);
    }
    else
    {
        (void)printf(
            "%s%stinoc[INSPECT]%s%s: %s%s\n",
            t.bold,
            t.cyan,
            t.reset,
            t.bold,
            file_path,
            t.reset
        );
        usize count = 0;
        for (const LspEntry *e = idx.head; e != nullptr; e = e->next)
        {
            if (!e->is_def ||
                !inspect_path_matches(e->path, file_path, canon_path))
            {
                continue;
            }
            count++;
            (void)printf(
                "  %s├─%s %s%-8s%s %s" STR_FMT "%s  %s" STR_FMT
                "%s  %s:%u:%u%s\n",
                t.dim,
                t.reset,
                t.dim,
                inspect_sym_kind_str(e->kind),
                t.reset,
                t.bold,
                STR_ARG(e->name),
                t.reset,
                t.cyan,
                STR_ARG(e->type_name),
                t.reset,
                t.dim,
                e->line + 1U,
                e->col + 1U,
                t.reset
            );
        }
        (void)printf("  %s╰─%s %zu symbol(s)\n", t.dim, t.reset, count);
    }

    diag_list_free(&diags);
    arena_destroy(&arena);
    return 0;
}
