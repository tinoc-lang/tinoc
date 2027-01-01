// explain.c — Offline diagnostic code registry, inference, and `tinoc explain`.

#include "explain.h"
#include "term.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

static const ExplainEntry EXPLAIN_ENTRIES[] = {
    {
        .code     = "E0001",
        .alias    = nullptr,
        .category = "syntax",
        .title    = "Procedures use 'proc' instead of 'fn' or 'func'",
        .why = "Tinoc declares procedures with the 'proc' keyword, not 'fn', "
               "'func', 'function', or 'def'.",
        .bad_snippet = "fn add(a: i32, b: i32): i32 {\n    return a + b;\n}",
        .fix_snippet = "proc add(a: i32, b: i32): i32 {\n    return a + b;\n}",
        .guide_topic = "syntax",
    },
    {
        .code     = "E0002",
        .alias    = nullptr,
        .category = "syntax",
        .title    = "Boolean operators use 'and' / 'or' instead of '&&' / '||'",
        .why = "Tinoc uses word operators 'and', 'or', and 'not' for boolean "
               "logic. '&' and '|' are reserved for bitwise operations.",
        .bad_snippet = "if a > 0 && b > 0 || c == 0 { }",
        .fix_snippet = "if a > 0 and b > 0 or c == 0 { }",
        .guide_topic = "syntax",
    },
    {
        .code     = "E0003",
        .alias    = nullptr,
        .category = "syntax",
        .title = "Mutable parameter syntax uses 'mut' on the type or pointer",
        .why = "Tinoc does not put 'mut' before parameter names. Use a mutable "
               "pointer ('*mut T') or mutable slice ('[]mut T') when a proc "
               "mutates caller data.",
        .bad_snippet = "proc bump(mut x: i32): void { x += 1; }",
        .fix_snippet = "proc bump(x: *mut i32): void { x.* += 1; }",
        .guide_topic = "pointers",
    },
    {
        .code     = "E0004",
        .alias    = nullptr,
        .category = "syntax",
        .title    = "Struct literal syntax uses '.field = value'",
        .why      = "Struct literals in Tinoc use '.field = value' (designated "
                    "initializers) instead of 'field: value'.",
        .bad_snippet = "let p = Point { x: 1, y: 2 };",
        .fix_snippet = "let p = Point { .x = 1, .y = 2 };",
        .guide_topic = "structs",
    },
    {
        .code     = "E0005",
        .alias    = nullptr,
        .category = "syntax",
        .title = "Dangling doc comment ('///') not attached to a declaration",
        .why =
            "A '///' doc comment must appear directly above a proc, struct, "
            "enum, field, variant, type alias, or top-level binding. Use '//!' "
            "at the top of a file for module-level docs or '//' for normal "
            "comments.",
        .bad_snippet = "/// orphan comment\n\nproc main(): c_int { return 0; }",
        .fix_snippet = "//! Module overview.\n\n/// Entry point.\nproc main(): "
                       "c_int { return 0; }",
        .guide_topic = "syntax",
    },
    {
        .code     = "E0006",
        .alias    = nullptr,
        .category = "syntax",
        .title    = "Syntax or parse error",
        .why =
            "The parser hit an unexpected token. Check for missing semicolons, "
            "unclosed braces, or C/Rust syntax that differs in Tinoc.",
        .bad_snippet = "proc main(): c_int {\n    let x = 1\n    return x;\n}",
        .fix_snippet = "proc main(): c_int {\n    let x = 1;\n    return x;\n}",
        .guide_topic = "syntax",
    },
    {
        .code     = "E0101",
        .alias    = nullptr,
        .category = "type",
        .title    = "Type mismatch",
        .why = "Tinoc never silently coerces between incompatible types. Make "
               "both sides the same type or convert explicitly with '@cast(T, "
               "x)'.",
        .bad_snippet = "let x: i32 = \"hello\";",
        .fix_snippet = "let x: str = \"hello\";",
        .guide_topic = "types",
    },
    {
        .code     = "E0102",
        .alias    = nullptr,
        .category = "type",
        .title    = "Cannot mix signed and unsigned integers implicitly",
        .why =
            "Mixing signed (i32, i64, isize) and unsigned (u32, u64, usize) "
            "integers in arithmetic or comparisons is a common C bug. Cast one "
            "operand explicitly with '@cast' so the intended signedness is "
            "clear.",
        .bad_snippet = "let a: i32 = -1;\nlet b: usize = 4;\nlet ok = a < b;",
        .fix_snippet =
            "let a: i32 = -1;\nlet b: usize = 4;\nlet ok = a < @cast(i32, b);",
        .guide_topic = "types",
    },
    {
        .code     = "E0103",
        .alias    = nullptr,
        .category = "type",
        .title    = "Invalid '@cast' conversion",
        .why =
            "'@cast(Target, expr)' checks that the conversion is valid (for "
            "example, it rejects casting 'nullptr' to a non-null pointer, "
            "integers to error enums, or immutable pointers to mutable ones).",
        .bad_snippet = "let p: *mut u8 = @cast(*mut u8, nullptr);",
        .fix_snippet = "let p: ?*mut u8 = nullptr;",
        .guide_topic = "types",
    },
    {
        .code     = "E0104",
        .alias    = nullptr,
        .category = "type",
        .title    = "Cannot strip const / immutable qualifier",
        .why =
            "A read-only pointer ('*T') or slice ('[]T') cannot be passed or "
            "cast to a mutable pointer ('*mut T') or mutable slice ('[]mut "
            "T').",
        .bad_snippet =
            "proc write_one(p: *u8): void {\n    let m: *mut u8 = p;\n}",
        .fix_snippet = "proc write_one(p: *mut u8): void {\n    p.* = 1;\n}",
        .guide_topic = "pointers",
    },
    {
        .code     = "E0105",
        .alias    = nullptr,
        .category = "type",
        .title    = "Undefined identifier or undeclared type",
        .why =
            "The symbol or type is not in scope in this module. Check for "
            "typos, missing 'import' statements, or missing 'pub' visibility "
            "on an imported declaration.",
        .bad_snippet = "proc main(): c_int {\n    return unknown_val;\n}",
        .fix_snippet =
            "proc main(): c_int {\n    let val: c_int = 0;\n    return val;\n}",
        .guide_topic = "modules",
    },
    {
        .code     = "E0106",
        .alias    = nullptr,
        .category = "type",
        .title    = "Invalid pointer or dereference operation",
        .why = "Tinoc uses postfix '.&' to take an address and postfix '.*' to "
               "dereference a pointer (not prefix '&' or '*').",
        .bad_snippet = "var x: i32 = 1;\nlet p = &x;\nlet v = *p;",
        .fix_snippet = "var x: i32 = 1;\nlet p = x.&;\nlet v = p.*;",
        .guide_topic = "pointers",
    },
    {
        .code     = "E0201",
        .alias    = nullptr,
        .category = "memory",
        .title    = "Cannot return reference or slice to local variable",
        .why =
            "A stack-allocated local variable is destroyed when the procedure "
            "returns, so returning a pointer or slice into it would dangle. "
            "Return the value by copy, write into a caller-provided buffer, or "
            "allocate with an Allocator.",
        .bad_snippet =
            "proc bad(): *i32 {\n    var x: i32 = 7;\n    return x.&;\n}",
        .fix_snippet =
            "proc good(): i32 {\n    var x: i32 = 7;\n    return x;\n}",
        .guide_topic = "memory",
    },
    {
        .code     = "E0202",
        .alias    = nullptr,
        .category = "memory",
        .title    = "Cannot assign to immutable binding",
        .why =
            "Bindings declared with 'let' (and procedure parameters) are "
            "immutable by default. Declare a local with 'var' if you need to "
            "reassign it.",
        .bad_snippet = "let count: i32 = 0;\ncount += 1;",
        .fix_snippet = "var count: i32 = 0;\ncount += 1;",
        .guide_topic = "syntax",
    },
    {
        .code     = "E0203",
        .alias    = nullptr,
        .category = "memory",
        .title    = "Local reference escapes its scope",
        .why =
            "Storing a pointer or slice to a short-lived local inside an "
            "outer variable or struct would outlive the local. Keep the value "
            "in an outer scope or allocate it on an Arena/heap allocator.",
        .bad_snippet = "var out: ?*i32 = nullptr;\nif true {\n    var local: "
                       "i32 = 1;\n    out = local.&;\n}",
        .fix_snippet = "var local: i32 = 1;\nvar out: ?*i32 = local.&;",
        .guide_topic = "memory",
    },
    {
        .code     = "E0301",
        .alias    = nullptr,
        .category = "errors",
        .title    = "Error union value must be handled",
        .why =
            "A call returning 'Err!T' cannot be silently ignored. Propagate "
            "it with 'try', provide a fallback with 'catch', or branch on it "
            "with 'match'.",
        .bad_snippet = "proc f(): void {\n    may_fail();\n}",
        .fix_snippet = "proc f(): MyErr!void {\n    try may_fail();\n}",
        .guide_topic = "errors",
    },
    {
        .code     = "E0302",
        .alias    = nullptr,
        .category = "errors",
        .title    = "'try' requires a procedure returning an error union",
        .why =
            "'try expr' propagates an error to the caller, so the enclosing "
            "procedure must return an error union ('E!T') and 'try' cannot be "
            "used inside 'defer' or 'errdefer'. Use 'catch' instead if the "
            "procedure does not return an error union.",
        .bad_snippet = "proc main(): c_int {\n    let v = try may_fail();\n    "
                       "return v;\n}",
        .fix_snippet = "proc main(): c_int {\n    let v = may_fail() catch "
                       "0;\n    return v;\n}",
        .guide_topic = "errors",
    },
    {
        .code     = "E0303",
        .alias    = nullptr,
        .category = "errors",
        .title    = "'return' is not allowed inside 'defer' or 'errdefer'",
        .why =
            "Deferred cleanup blocks run automatically as the enclosing scope "
            "exits and cannot alter control flow with 'return'.",
        .bad_snippet = "defer {\n    return 0;\n}",
        .fix_snippet = "defer {\n    cleanup();\n}",
        .guide_topic = "errors",
    },
    {
        .code     = "E0304",
        .alias    = nullptr,
        .category = "errors",
        .title    = "Invalid error union type or operand",
        .why = "Error unions have the form 'ErrorEnum!Payload' where the error "
               "side is an enum type and the ok payload is distinct from it.",
        .bad_snippet = "proc bad(): i32!i32 { return 1; }",
        .fix_snippet =
            "enum MyErr { Failed }\nproc good(): MyErr!i32 { return 1; }",
        .guide_topic = "errors",
    },
    {
        .code     = "W0001",
        .alias    = "W001",
        .category = "warning",
        .title    = "Unused variable or binding",
        .why = "A declared local variable is never read. Remove it, use it, or "
               "prefix its name with '_' if ignoring it is intentional.",
        .bad_snippet = "proc f(): void {\n    let temp: i32 = 42;\n}",
        .fix_snippet = "proc f(): void {\n    let _temp: i32 = 42;\n}",
        .guide_topic = "syntax",
    },
};

static bool explain_str_contains_ci(const char *hay, const char *needle)
{
    if (hay == nullptr || needle == nullptr || needle[0] == '\0')
    {
        return false;
    }
    usize nlen = strlen(needle);
    for (const char *p = hay; *p != '\0'; p++)
    {
        usize i = 0;
        while (i < nlen && p[i] != '\0' &&
               tolower((unsigned char)p[i]) ==
                   tolower((unsigned char)needle[i]))
        {
            i++;
        }
        if (i == nlen)
        {
            return true;
        }
    }
    return false;
}

static bool diag_text_has(const Diag *d, const char *needle)
{
    return explain_str_contains_ci(d->title, needle) ||
           explain_str_contains_ci(d->primary_msg, needle) ||
           explain_str_contains_ci(d->note, needle) ||
           explain_str_contains_ci(d->help, needle);
}

const char *diag_infer_code(const Diag *diag)
{
    if (diag == nullptr)
    {
        return nullptr;
    }
    if (diag->code != nullptr && diag->code[0] != '\0')
    {
        return diag->code;
    }
    if (diag->severity == DIAG_SEV_WARN)
    {
        if (diag_text_has(diag, "unused"))
        {
            return "W0001";
        }
        return nullptr;
    }

    // Syntax / habit traps
    if (diag_text_has(diag, "use 'proc' instead"))
    {
        return "E0001";
    }
    if (diag_text_has(diag, "use 'and' instead") ||
        diag_text_has(diag, "use 'or' instead"))
    {
        return "E0002";
    }
    if (diag_text_has(diag, "dangling doc comment"))
    {
        return "E0005";
    }

    // Memory / mutability
    if (diag_text_has(diag, "dangling pointer") ||
        diag_text_has(diag, "local variable"))
    {
        return "E0201";
    }
    if (diag_text_has(diag, "cannot assign to immutable"))
    {
        return "E0202";
    }
    if (diag_text_has(diag, "escapes"))
    {
        return "E0203";
    }

    // Error union & defer
    if (diag_text_has(diag, "error union value must be handled"))
    {
        return "E0301";
    }
    if (diag_text_has(diag, "'try' is not allowed") ||
        diag_text_has(diag, "procedure returning an error union") ||
        diag_text_has(diag, "'try' operand must be an error union"))
    {
        return "E0302";
    }
    if (diag_text_has(diag, "'return' is not allowed inside 'defer'") ||
        diag_text_has(diag, "'return' is not allowed inside 'errdefer'"))
    {
        return "E0303";
    }
    if (diag_text_has(diag, "error union"))
    {
        return "E0304";
    }

    // Types & casts
    if (diag_text_has(diag, "signed and unsigned"))
    {
        return "E0102";
    }
    if (diag_text_has(diag, "cannot cast immutable") ||
        diag_text_has(diag, "cannot strip") ||
        diag_text_has(diag, "const qualifier"))
    {
        return "E0104";
    }
    if (diag_text_has(diag, "cannot cast"))
    {
        return "E0103";
    }
    if (diag_text_has(diag, "not declared") ||
        diag_text_has(diag, "undefined identifier") ||
        diag_text_has(diag, "unknown type") ||
        diag_text_has(diag, "undeclared"))
    {
        return "E0105";
    }
    if (diag_text_has(diag, "type mismatch") || diag->stage == DIAG_TYPE)
    {
        return "E0101";
    }
    if (diag->stage == DIAG_PARSE)
    {
        return "E0006";
    }
    return nullptr;
}

static bool explain_streq_ci(const char *a, const char *b)
{
    if (a == nullptr || b == nullptr)
    {
        return false;
    }
    while (*a != '\0' && *b != '\0')
    {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
        {
            return false;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

const ExplainEntry *explain_lookup(const char *code)
{
    if (code == nullptr || code[0] == '\0')
    {
        return nullptr;
    }
    usize count = sizeof(EXPLAIN_ENTRIES) / sizeof(EXPLAIN_ENTRIES[0]);
    for (usize i = 0; i < count; i++)
    {
        if (explain_streq_ci(EXPLAIN_ENTRIES[i].code, code) ||
            (EXPLAIN_ENTRIES[i].alias != nullptr &&
             explain_streq_ci(EXPLAIN_ENTRIES[i].alias, code)))
        {
            return &EXPLAIN_ENTRIES[i];
        }
    }
    return nullptr;
}

static void explain_print_json_entry(FILE *out, const ExplainEntry *e)
{
    (void)fputs("{\"code\":", out);
    diag_write_json_str(out, e->code);
    (void)fputs(",\"category\":", out);
    diag_write_json_str(out, e->category);
    (void)fputs(",\"title\":", out);
    diag_write_json_str(out, e->title);
    (void)fputs(",\"why\":", out);
    diag_write_json_str(out, e->why);
    (void)fputs(",\"bad_snippet\":", out);
    diag_write_json_str(out, e->bad_snippet);
    (void)fputs(",\"fix_snippet\":", out);
    diag_write_json_str(out, e->fix_snippet);
    (void)fputs(",\"guide_topic\":", out);
    diag_write_json_str(out, e->guide_topic);
    (void)fputc('}', out);
}

static void explain_print_indented(FILE *out, const char *s, const char *prefix)
{
    const char *p = s;
    while (*p != '\0')
    {
        const char *nl = strchr(p, '\n');
        (void)fputs(prefix, out);
        if (nl != nullptr)
        {
            (void)fwrite(p, 1, (usize)(nl - p), out);
            (void)fputc('\n', out);
            p = nl + 1;
        }
        else
        {
            (void)fputs(p, out);
            (void)fputc('\n', out);
            break;
        }
    }
}

int run_explain_command(const BuildPlan *plan)
{
    usize       count = sizeof(EXPLAIN_ENTRIES) / sizeof(EXPLAIN_ENTRIES[0]);
    const char *arg   = plan->explain_code;
    UiTheme     t = plan->plain ? ui_theme_fd(-1) : ui_theme_fd(STDOUT_FILENO);

    // List all codes when no code or "list" / "--list" is given
    if (arg == nullptr || arg[0] == '\0' || strcmp(arg, "list") == 0 ||
        strcmp(arg, "--list") == 0)
    {
        if (plan->json)
        {
            (void)fputs("{\"schema_version\":1,\"version\":", stdout);
            diag_write_json_str(stdout, TINOC_VERSION);
            (
                void
            )fputs(",\"command\":\"explain\",\"ok\":true,\"codes\":[", stdout);
            for (usize i = 0; i < count; i++)
            {
                if (i > 0)
                {
                    (void)fputc(',', stdout);
                }
                explain_print_json_entry(stdout, &EXPLAIN_ENTRIES[i]);
            }
            (void)fputs("]}\n", stdout);
            (void)fflush(stdout);
            return 0;
        }

        (void)printf(
            "%s%stinoc[EXPLAIN]%s%s: diagnostic codes (%zu)%s\n",
            t.bold,
            t.cyan,
            t.reset,
            t.bold,
            count,
            t.reset
        );
        for (usize i = 0; i < count; i++)
        {
            const ExplainEntry *e      = &EXPLAIN_ENTRIES[i];
            const char         *branch = (i + 1u == count) ? "╰─" : "├─";
            (void)printf(
                "  %s%s%s %s%-6s%s %s[%-7s]%s %s\n",
                t.dim,
                branch,
                t.reset,
                t.bold,
                e->code,
                t.reset,
                t.dim,
                e->category,
                t.reset,
                e->title
            );
        }
        return 0;
    }

    const ExplainEntry *e = explain_lookup(arg);
    if (e == nullptr)
    {
        if (plan->json)
        {
            (void)fputs("{\"schema_version\":1,\"version\":", stdout);
            diag_write_json_str(stdout, TINOC_VERSION);
            (
                void
            )fputs(",\"command\":\"explain\",\"ok\":false,\"error\":", stdout);
            diag_write_json_str(stdout, "unknown diagnostic code");
            (void)fputs(",\"code\":", stdout);
            diag_write_json_str(stdout, arg);
            (void)fputs("}\n", stdout);
            (void)fflush(stdout);
            return 1;
        }
        (void)fprintf(
            stderr,
            "%s%serror[EXPLAIN]%s: unknown diagnostic code '%s'\n"
            "  %s╰─%s help: run 'tinoc explain list' to see all codes\n",
            t.bold,
            t.red,
            t.reset,
            arg,
            t.dim,
            t.reset
        );
        return 1;
    }

    if (plan->json)
    {
        (void)fputs("{\"schema_version\":1,\"version\":", stdout);
        diag_write_json_str(stdout, TINOC_VERSION);
        (void)fputs(",\"command\":\"explain\",\"ok\":true,\"entry\":", stdout);
        explain_print_json_entry(stdout, e);
        (void)fputs("}\n", stdout);
        (void)fflush(stdout);
        return 0;
    }

    (void)printf(
        "%s%stinoc[EXPLAIN]%s %s%s%s — %s%s%s\n",
        t.bold,
        t.cyan,
        t.reset,
        t.bold,
        e->code,
        t.reset,
        t.bold,
        e->title,
        t.reset
    );
    (void)printf("  %s╭─[%s why %s]%s\n", t.dim, t.reset, t.dim, t.reset);
    (void)printf("  %s│%s %s\n", t.dim, t.reset, e->why);
    (void)printf("  %s├─[%s failing %s]%s\n", t.dim, t.reset, t.dim, t.reset);
    explain_print_indented(stdout, e->bad_snippet, "  │   ");
    (void)printf("  %s├─[%s fixed %s]%s\n", t.dim, t.reset, t.dim, t.reset);
    explain_print_indented(stdout, e->fix_snippet, "  │   ");
    (void)printf(
        "  %s╰─%s guide: %stinoc guide %s%s\n",
        t.dim,
        t.reset,
        t.cyan,
        e->guide_topic,
        t.reset
    );
    return 0;
}
