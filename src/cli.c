#ifndef TINOC_UNITY_BUILD
#include "cli.h"
#include "arena.h"
#include "codegen.h"
#include "diag.h"
#include "lexer.h"
#include "map.h"
#include "parser.h"
#include "sema.h"
#include "str.h"
#include "term.h"
#include "vec.h"
#endif

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define TINOC_VERSION "0.1.0-p1"

// === timing & hashing ===

static double now_ms(void)
{
    struct timespec ts = {};
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return ((double)ts.tv_sec * 1000.0) + ((double)ts.tv_nsec / 1000000.0);
}

static u64 fnv1a_init(void)
{
    return 14695981039346656037ULL;
}

static u64 fnv1a_update(u64 h, const void *data, usize len)
{
    const u8 *bytes = (const u8 *)data;
    for (usize i = 0; i < len; i++)
    {
        h ^= (u64)bytes[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static u64 fnv1a_cstr(u64 h, const char *s)
{
    return fnv1a_update(h, s, strlen(s));
}

// === filesystem & process helpers ===

static bool file_exists(const char *path)
{
    struct stat st = {};
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static bool dir_exists(const char *path)
{
    struct stat st = {};
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool mkdir_p(const char *path)
{
    char  buf[512] = {};
    usize len      = strlen(path);
    if (len == 0 || len >= sizeof(buf))
    {
        return false;
    }
    memcpy(buf, path, len + 1);

    for (usize i = 1; i < len; i++)
    {
        if (buf[i] == '/')
        {
            buf[i] = '\0';
            if (!dir_exists(buf) && mkdir(buf, 0755U) != 0 && errno != EEXIST)
            {
                return false;
            }
            buf[i] = '/';
        }
    }

    if (!dir_exists(buf) && mkdir(buf, 0755U) != 0 && errno != EEXIST)
    {
        return false;
    }
    return true;
}

static void ensure_parent_dir(const char *filepath)
{
    const char *slash = strrchr(filepath, '/');
    if (slash == nullptr || slash == filepath)
    {
        return;
    }

    usize dlen = (usize)(slash - filepath);
    if (dlen >= 512)
    {
        return;
    }

    char dir[512] = {};
    memcpy(dir, filepath, dlen);
    dir[dlen] = '\0';
    (void)mkdir_p(dir);
}

static bool remove_tree(const char *path)
{
    struct stat st = {};
    if (lstat(path, &st) != 0)
    {
        return errno == ENOENT;
    }

    if (!S_ISDIR(st.st_mode))
    {
        return unlink(path) == 0;
    }

    DIR *dir = opendir(path);
    if (dir == nullptr)
    {
        return false;
    }

    bool           ok  = true;
    struct dirent *ent = nullptr;
    while ((ent = readdir(dir)) != nullptr)
    {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
        {
            continue;
        }

        char child[512] = {};
        (void)snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
        if (!remove_tree(child))
        {
            ok = false;
        }
    }

    (void)closedir(dir);
    return rmdir(path) == 0 && ok;
}

static char *read_file_text(Arena *arena, const char *path)
{
    FILE *fp = fopen(path, "rb");
    if (fp == nullptr)
    {
        char title_buf[160] = {};
        (void)snprintf(
            title_buf,
            sizeof(title_buf),
            "cannot open source file '%s'",
            path
        );
        Diag d = {
            .stage = DIAG_BUILD,
            .title = title_buf,
            .note  = strerror(errno),
        };
        diag_emit(&d);
    }

    if (fseek(fp, 0, SEEK_END) != 0)
    {
        (void)fclose(fp);
        diag_fatal(DIAG_BUILD, "failed to seek file '%s'", path);
    }

    long file_size = ftell(fp);
    if (file_size < 0)
    {
        (void)fclose(fp);
        diag_fatal(DIAG_BUILD, "failed to get size of '%s'", path);
    }

    if (fseek(fp, 0, SEEK_SET) != 0)
    {
        (void)fclose(fp);
        diag_fatal(DIAG_BUILD, "failed to seek file '%s'", path);
    }

    usize size       = (usize)file_size;
    char *buf        = arena_push_array(arena, char, size + 1);
    usize bytes_read = fread(buf, 1, size, fp);
    (void)fclose(fp);

    if (bytes_read != size)
    {
        diag_fatal(DIAG_BUILD, "failed to read file '%s'", path);
    }

    buf[size] = '\0';
    return buf;
}

static void write_file_bytes(const char *path, const char *data, usize len)
{
    ensure_parent_dir(path);
    FILE *fp = fopen(path, "wb");
    if (fp == nullptr)
    {
        char title_buf[160] = {};
        (
            void
        )snprintf(title_buf, sizeof(title_buf), "cannot write file '%s'", path);
        Diag d = {
            .stage = DIAG_BUILD,
            .title = title_buf,
            .note  = strerror(errno),
        };
        diag_emit(&d);
    }

    if (len > 0 && fwrite(data, 1, len, fp) != len)
    {
        (void)fclose(fp);
        diag_fatal(DIAG_BUILD, "failed while writing '%s'", path);
    }
    (void)fclose(fp);
}

static char *arena_strdup_mut(Arena *arena, const char *s)
{
    usize len = strlen(s);
    char *dst = arena_push_array(arena, char, len + 1);
    memcpy(dst, s, len + 1);
    return dst;
}

static bool run_process(char *const argv[], int *out_code)
{
    pid_t pid = fork();
    if (pid < 0)
    {
        return false;
    }

    if (pid == 0)
    {
        (void)execvp(argv[0], argv);
        _exit(127);
    }

    int status = 0;
    while (waitpid(pid, &status, 0) < 0)
    {
        if (errno != EINTR)
        {
            return false;
        }
    }

    if (WIFEXITED(status))
    {
        *out_code = WEXITSTATUS(status);
        return true;
    }
    if (WIFSIGNALED(status))
    {
        *out_code = 128 + WTERMSIG(status);
        return true;
    }

    *out_code = 1;
    return true;
}

// === theme & UI (synced with diag.c + term.h) ===

typedef struct
{
    const char *bold;
    const char *red;
    const char *green;
    const char *yellow;
    const char *cyan;
    const char *dim;
    const char *reset;
} UiTheme;

static UiTheme ui_theme(void)
{
    bool c = term_has_color(STDERR_FILENO);
    return (UiTheme){
        .bold   = term_code(c, ANSI_BOLD),
        .red    = term_code(c, ANSI_RED),
        .green  = term_code(c, ANSI_GREEN),
        .yellow = term_code(c, ANSI_YELLOW),
        .cyan   = term_code(c, ANSI_CYAN),
        .dim    = term_code(c, ANSI_DIM),
        .reset  = term_code(c, ANSI_RESET),
    };
}

static const char *profile_name(BuildProfile prof)
{
    switch (prof)
    {
        case PROF_DEBUG:
            return "debug";
        case PROF_RELEASE:
            return "release";
        case PROF_FAST:
            return "fast";
    }
    return "debug";
}

static void print_help(void)
{
    UiTheme t = ui_theme();

    (void)fprintf(
        stderr,
        "%s%stinoc%s %s%s%s %s— zero-config C23 compiler%s\n"
        "  %s╭─[%s %susage%s %s]%s\n"
        "  %s├─%s %stinoc build%s   [file.tnc] [flags]      compile to native "
        "binary\n"
        "  %s├─%s %stinoc run%s     [file.tnc] [-- args]    build (cached) and "
        "execute\n"
        "  %s├─%s %stinoc check%s   [file.tnc]              lex, parse, and "
        "type-check only\n"
        "  %s├─%s %stinoc emit%s    [file.tnc] [-o out.c]   emit C23 source\n"
        "  %s├─%s %stinoc clean%s                           remove .tinoc/ "
        "cache\n"
        "  %s╰─%s %stinoc -e%s      \"<code>\"                emit inline "
        "snippet\n\n"
        "  %s╭─[%s %sflags%s %s]%s\n"
        "  %s├─%s %s-o, --out <path>%s    output file path\n"
        "  %s├─%s %s--debug%s             unoptimized with debug info "
        "(default)\n"
        "  %s├─%s %s--release%s           optimized (-O2 -DNDEBUG)\n"
        "  %s├─%s %s--fast%s              max optimization (-O3 -DNDEBUG)\n"
        "  %s├─%s %s--cc <compiler>%s     override C23 backend ($CC or clang)\n"
        "  %s├─%s %s--keep-c%s            write generated .c next to binary\n"
        "  %s├─%s %s--no-cache%s          force clean C23 rebuild\n"
        "  %s├─%s %s-v, --verbose%s       print backend command & stage "
        "timings\n"
        "  %s╰─%s %s-q, --quiet%s         suppress build status output\n",
        t.bold,
        t.cyan,
        t.reset,
        t.dim,
        TINOC_VERSION,
        t.reset,
        t.dim,
        t.reset,
        t.dim,
        t.reset,
        t.bold,
        t.reset,
        t.dim,
        t.reset,
        t.dim,
        t.reset,
        t.bold,
        t.reset,
        t.dim,
        t.reset,
        t.bold,
        t.reset,
        t.dim,
        t.reset,
        t.bold,
        t.reset,
        t.dim,
        t.reset,
        t.bold,
        t.reset,
        t.dim,
        t.reset,
        t.bold,
        t.reset,
        t.dim,
        t.reset,
        t.bold,
        t.reset,
        t.dim,
        t.reset,
        t.bold,
        t.reset,
        t.dim,
        t.reset,
        t.dim,
        t.reset,
        t.yellow,
        t.reset,
        t.dim,
        t.reset,
        t.yellow,
        t.reset,
        t.dim,
        t.reset,
        t.yellow,
        t.reset,
        t.dim,
        t.reset,
        t.yellow,
        t.reset,
        t.dim,
        t.reset,
        t.yellow,
        t.reset,
        t.dim,
        t.reset,
        t.yellow,
        t.reset,
        t.dim,
        t.reset,
        t.yellow,
        t.reset,
        t.dim,
        t.reset,
        t.yellow,
        t.reset,
        t.dim,
        t.reset,
        t.yellow,
        t.reset
    );
}

// === path & zero-config entry discovery ===

static const char *resolve_input_path(const BuildPlan *plan)
{
    if (plan->input_path != nullptr)
    {
        return plan->input_path;
    }
    if (file_exists("src/main.tnc"))
    {
        return "src/main.tnc";
    }
    if (file_exists("main.tnc"))
    {
        return "main.tnc";
    }

    Diag d = {
        .stage = DIAG_BUILD,
        .title = "no input file specified and no entry file found",
        .note  = "checked 'src/main.tnc' and 'main.tnc' in current directory",
        .help  = "pass a file explicitly (e.g. 'tinoc build app.tnc') or "
                 "create 'src/main.tnc'",
    };
    diag_emit(&d);
}

static Str path_stem(const char *path)
{
    const char *slash = strrchr(path, '/');
    const char *base  = slash != nullptr ? slash + 1 : path;
    const char *dot   = strrchr(base, '.');
    usize       len =
        (dot != nullptr && dot > base) ? (usize)(dot - base) : strlen(base);
    return (Str){ .ptr = base, .len = len };
}

static const char *resolve_cc(const BuildPlan *plan)
{
    if (plan->cc != nullptr && plan->cc[0] != '\0')
    {
        return plan->cc;
    }
    const char *env_cc = getenv("CC");
    if (env_cc != nullptr && env_cc[0] != '\0')
    {
        return env_cc;
    }
    return "clang";
}

// === CLI parser ===

static BuildPlan parse_cli(int argc, char **argv)
{
    BuildPlan plan = {
        .cmd     = CMD_HELP,
        .profile = PROF_DEBUG,
    };

    if (argc < 2)
    {
        return plan;
    }

    int idx = 1;
    if (strcmp(argv[1], "build") == 0)
    {
        plan.cmd = CMD_BUILD;
        idx      = 2;
    }
    else if (strcmp(argv[1], "run") == 0)
    {
        plan.cmd = CMD_RUN;
        idx      = 2;
    }
    else if (strcmp(argv[1], "check") == 0)
    {
        plan.cmd = CMD_CHECK;
        idx      = 2;
    }
    else if (strcmp(argv[1], "emit") == 0)
    {
        plan.cmd = CMD_EMIT;
        idx      = 2;
    }
    else if (strcmp(argv[1], "clean") == 0)
    {
        plan.cmd = CMD_CLEAN;
        idx      = 2;
    }
    else if (strcmp(argv[1], "help") == 0 || strcmp(argv[1], "--help") == 0 ||
             strcmp(argv[1], "-h") == 0)
    {
        plan.cmd = CMD_HELP;
        return plan;
    }
    else if (strcmp(argv[1], "version") == 0 ||
             strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-V") == 0)
    {
        plan.cmd = CMD_VERSION;
        return plan;
    }
    else
    {
        // Backwards-compatible bare mode: `tinoc <file.tnc>` or `tinoc -e ...`
        plan.cmd = CMD_EMIT;
        idx      = 1;
    }

    for (int i = idx; i < argc; i++)
    {
        const char *arg = argv[i];

        if (strcmp(arg, "--") == 0)
        {
            plan.run_argc = argc - (i + 1);
            plan.run_argv = argv + (i + 1);
            break;
        }
        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0)
        {
            plan.cmd = CMD_HELP;
            return plan;
        }
        if (strcmp(arg, "-e") == 0)
        {
            if (i + 1 >= argc)
            {
                diag_fatal(DIAG_BUILD, "expected source snippet after '-e'");
            }
            plan.eval_code = argv[++i];
            continue;
        }
        if (strcmp(arg, "-o") == 0 || strcmp(arg, "--out") == 0)
        {
            if (i + 1 >= argc)
            {
                diag_fatal(DIAG_BUILD, "expected output path after '%s'", arg);
            }
            plan.out_path = argv[++i];
            continue;
        }
        if (strcmp(arg, "--cc") == 0)
        {
            if (i + 1 >= argc)
            {
                diag_fatal(DIAG_BUILD, "expected compiler name after '--cc'");
            }
            plan.cc = argv[++i];
            continue;
        }
        if (strcmp(arg, "--debug") == 0)
        {
            plan.profile = PROF_DEBUG;
            continue;
        }
        if (strcmp(arg, "--release") == 0)
        {
            plan.profile = PROF_RELEASE;
            continue;
        }
        if (strcmp(arg, "--fast") == 0)
        {
            plan.profile = PROF_FAST;
            continue;
        }
        if (strcmp(arg, "--keep-c") == 0)
        {
            plan.keep_c = true;
            continue;
        }
        if (strcmp(arg, "--no-cache") == 0)
        {
            plan.no_cache = true;
            continue;
        }
        if (strcmp(arg, "-v") == 0 || strcmp(arg, "--verbose") == 0)
        {
            plan.verbose = true;
            continue;
        }
        if (strcmp(arg, "-q") == 0 || strcmp(arg, "--quiet") == 0)
        {
            plan.quiet = true;
            continue;
        }
        if (arg[0] == '-')
        {
            char title_buf[96] = {};
            (
                void
            )snprintf(title_buf, sizeof(title_buf), "unknown flag '%s'", arg);
            Diag d = {
                .stage = DIAG_BUILD,
                .title = title_buf,
                .help  = "run 'tinoc help' to see available flags",
            };
            diag_emit(&d);
        }

        if (plan.input_path == nullptr)
        {
            plan.input_path = arg;
        }
        else
        {
            char title_buf[128] = {};
            (void)snprintf(
                title_buf,
                sizeof(title_buf),
                "unexpected extra argument '%s'",
                arg
            );
            Diag d = {
                .stage = DIAG_BUILD,
                .title = title_buf,
                .help  = plan.cmd == CMD_RUN
                             ? "pass program arguments after '--' (e.g. "
                               "'tinoc run app.tnc -- arg1')"
                             : "only one entry file can be passed",
            };
            diag_emit(&d);
        }
    }

    return plan;
}

// === frontend & backend pipeline ===

typedef struct
{
    double lex_ms;
    double parse_ms;
    double sema_ms;
    double codegen_ms;
    double cc_ms;
    bool   cache_hit;
} StageTimes;

static void merge_program(Program *dst, const Program *src)
{
    // Append lists (simple linear append)
    if (src->aliases != nullptr)
    {
        TypeAliasDecl *tail = dst->aliases;
        if (tail == nullptr)
        {
            dst->aliases = src->aliases;
        }
        else
        {
            while (tail->next != nullptr)
            {
                tail = tail->next;
            }
            tail->next = src->aliases;
        }
    }
    if (src->enums != nullptr)
    {
        EnumDecl *tail = dst->enums;
        if (tail == nullptr)
        {
            dst->enums = src->enums;
        }
        else
        {
            while (tail->next)
            {
                tail = tail->next;
            }
            tail->next = src->enums;
        }
    }
    if (src->structs != nullptr)
    {
        StructDecl *tail = dst->structs;
        if (tail == nullptr)
        {
            dst->structs = src->structs;
        }
        else
        {
            while (tail->next)
            {
                tail = tail->next;
            }
            tail->next = src->structs;
        }
    }
    if (src->globals != nullptr)
    {
        Node *tail = dst->globals;
        if (tail == nullptr)
        {
            dst->globals = src->globals;
        }
        else
        {
            while (tail->next)
            {
                tail = tail->next;
            }
            tail->next = src->globals;
        }
    }
    if (src->procs != nullptr)
    {
        Proc *tail = dst->procs;
        if (tail == nullptr)
        {
            dst->procs = src->procs;
        }
        else
        {
            while (tail->next)
            {
                tail = tail->next;
            }
            tail->next = src->procs;
        }
    }
}

static void dir_of_path(const char *path, char *out, usize out_cap)
{
    const char *slash = strrchr(path, '/');
    if (slash == nullptr)
    {
        (void)snprintf(out, out_cap, ".");
        return;
    }
    if (slash == path)
    {
        (void)snprintf(out, out_cap, "/");
        return;
    }

    usize len = (usize)(slash - path);
    if (len >= out_cap)
    {
        len = out_cap - 1;
    }
    memcpy(out, path, len);
    out[len] = '\0';
}

static void resolve_import_path(
    Arena      *arena,
    const char *cur_dir,
    Str         imp_path,
    char       *out,
    usize       out_cap
)
{
    StrBuilder sb = sb_init(arena);
    sb_append_cstr(&sb, cur_dir);
    sb_append_char(&sb, '/');

    usize i = 0;
    if (imp_path.len >= 2 && imp_path.ptr[0] == '.' && imp_path.ptr[1] == '.')
    {
        sb_append_cstr(&sb, "../");
        i = 2;
        if (i < imp_path.len &&
            (imp_path.ptr[i] == '.' || imp_path.ptr[i] == '/'))
        {
            i++;
        }
    }
    else if (imp_path.len >= 1 && imp_path.ptr[0] == '.')
    {
        i = 1;
        if (i < imp_path.len && imp_path.ptr[i] == '/')
        {
            i++;
        }
    }

    for (; i < imp_path.len; i++)
    {
        char ch = imp_path.ptr[i];
        sb_append_char(&sb, ch == '.' ? '/' : ch);
    }

    if (!str_ends_with(sb_as_str(&sb), STR_LIT(".tnc")))
    {
        sb_append_cstr(&sb, ".tnc");
    }

    Str resolved = sb_as_str(&sb);
    (void)snprintf(out, out_cap, STR_FMT, STR_ARG(resolved));
}

static Str canonical_module_key(Arena *arena, const char *path)
{
    char *real = realpath(path, nullptr);
    if (real != nullptr)
    {
        Str key = arena_push_str(arena, str_from_cstr(real));
        free(real);
        return key;
    }
    return arena_push_str(arena, str_from_cstr(path));
}

static Program load_and_merge(
    Arena      *arena,
    StrMap     *loaded,
    const char *entry_path,
    const char *source,
    StageTimes *times
)
{
    const char *saved_path = arena_strdup_mut(arena, entry_path);
    diag_set_source(saved_path, source);

    double  t0   = now_ms();
    Token  *tok  = lexme(arena, source);
    double  t1   = now_ms();
    Program prog = parse(arena, tok);
    double  t2   = now_ms();

    times->lex_ms += t1 - t0;
    times->parse_ms += t2 - t1;

    char cur_dir[512] = {};
    dir_of_path(saved_path, cur_dir, sizeof(cur_dir));

    for (ImportDecl *imp = prog.imports; imp != nullptr; imp = imp->next)
    {
        char import_path[512] = {};
        resolve_import_path(
            arena,
            cur_dir,
            imp->path,
            import_path,
            sizeof(import_path)
        );

        Str key = canonical_module_key(arena, import_path);
        if (strmap_get_ptr(loaded, key) != nullptr)
        {
            continue;
        }
        strmap_put_ptr(loaded, key, (void *)1);

        char   *imp_source = read_file_text(arena, import_path);
        Program imported =
            load_and_merge(arena, loaded, import_path, imp_source, times);
        merge_program(&prog, &imported);
    }

    return prog;
}

static void collect_tags_links(Arena *arena, const Tag *tags, StrVec *libs)
{
    for (const Tag *t = tags; t != nullptr; t = t->next)
    {
        if (t->kind != TAG_LINK || t->str_val.len == 0)
        {
            continue;
        }
        bool dup = false;
        for (usize i = 0; i < libs->len; i++)
        {
            if (str_eq(libs->items[i], t->str_val))
            {
                dup = true;
                break;
            }
        }
        if (!dup)
        {
            vec_push(libs, arena, t->str_val);
        }
    }
}

static void
collect_program_links(Arena *arena, const Program *prg, StrVec *libs)
{
    for (const Proc *fn = prg->procs; fn != nullptr; fn = fn->next)
    {
        collect_tags_links(arena, fn->tags, libs);
    }
    for (const Node *g = prg->globals; g != nullptr; g = g->next)
    {
        collect_tags_links(arena, g->tags, libs);
    }
    for (const StructDecl *sd = prg->structs; sd != nullptr; sd = sd->next)
    {
        collect_tags_links(arena, sd->tags, libs);
    }
    for (const EnumDecl *ed = prg->enums; ed != nullptr; ed = ed->next)
    {
        collect_tags_links(arena, ed->tags, libs);
    }
    for (const TypeAliasDecl *td = prg->aliases; td != nullptr; td = td->next)
    {
        collect_tags_links(arena, td->tags, libs);
    }
}

static Str run_frontend(
    Arena      *arena,
    const char *diag_file,
    const char *source,
    bool        do_codegen,
    StrVec     *link_libs,
    StageTimes *times
)
{
    times->lex_ms   = 0.0;
    times->parse_ms = 0.0;

    StrMap loaded    = strmap_init(arena);
    Str    entry_key = canonical_module_key(arena, diag_file);
    strmap_put_ptr(&loaded, entry_key, (void *)1);

    Program prg = load_and_merge(arena, &loaded, diag_file, source, times);

    double t2 = now_ms();
    sema_analyze(arena, &prg);
    double t3 = now_ms();

    times->sema_ms = t3 - t2;

    if (link_libs != nullptr)
    {
        collect_program_links(arena, &prg, link_libs);
    }

    if (!do_codegen)
    {
        times->codegen_ms = 0.0;
        return STR_EMPTY;
    }

    Str    c_src      = codegen(arena, &prg);
    double t4         = now_ms();
    times->codegen_ms = t4 - t3;
    return c_src;
}

static bool
check_cache_hit(const char *hash_path, const char *out_path, const char *hex)
{
    if (!file_exists(out_path) || !file_exists(hash_path))
    {
        return false;
    }

    FILE *fp = fopen(hash_path, "rb");
    if (fp == nullptr)
    {
        return false;
    }

    char  stored[32] = {};
    usize n          = fread(stored, 1, 16, fp);
    (void)fclose(fp);
    return n == 16 && memcmp(stored, hex, 16) == 0;
}

static const char *build_native_binary(
    Arena           *arena,
    const BuildPlan *plan,
    const char      *input_path,
    Str              c_src,
    const StrVec    *link_libs,
    StageTimes      *times
)
{
    Str         stem = path_stem(input_path);
    const char *cc   = resolve_cc(plan);

    const char *out_path = plan->out_path;
    if (out_path == nullptr)
    {
        StrBuilder ob = sb_init(arena);
        if (plan->cmd == CMD_RUN)
        {
            sb_append_cstr(&ob, ".tinoc/bin/");
        }
        else
        {
            sb_append_cstr(&ob, "./");
        }
        sb_append_str(&ob, stem);
        out_path = sb_to_cstr(&ob, arena);
    }

    // Content hash: generated C23 + CC + profile + output path + #link libs
    u64 h = fnv1a_init();
    h     = fnv1a_update(h, c_src.ptr, c_src.len);
    h     = fnv1a_cstr(h, cc);
    h     = fnv1a_cstr(h, profile_name(plan->profile));
    h     = fnv1a_cstr(h, out_path);
    if (link_libs != nullptr)
    {
        for (usize i = 0; i < link_libs->len; i++)
        {
            h = fnv1a_update(
                h,
                link_libs->items[i].ptr,
                link_libs->items[i].len
            );
            h = fnv1a_cstr(h, ";");
        }
    }

    char hex[17] = {};
    (void)snprintf(hex, sizeof(hex), "%016llx", (unsigned long long)h);

    u64 path_h = fnv1a_cstr(fnv1a_init(), out_path);

    StrBuilder gb = sb_init(arena);
    sb_append_fmt(
        &gb,
        ".tinoc/gen/" STR_FMT "_%08x.c",
        STR_ARG(stem),
        (unsigned int)(path_h & 0xFFFFFFFFU)
    );
    const char *gen_c_path = sb_to_cstr(&gb, arena);

    StrBuilder hb = sb_init(arena);
    sb_append_fmt(
        &hb,
        ".tinoc/cache/" STR_FMT "_%08x.hash",
        STR_ARG(stem),
        (unsigned int)(path_h & 0xFFFFFFFFU)
    );
    const char *hash_path = sb_to_cstr(&hb, arena);

    if (plan->keep_c)
    {
        StrBuilder kb = sb_init(arena);
        sb_append_fmt(&kb, "%s.c", out_path);
        write_file_bytes(sb_to_cstr(&kb, arena), c_src.ptr, c_src.len);
    }

    if (!plan->no_cache && check_cache_hit(hash_path, out_path, hex))
    {
        times->cache_hit = true;
        times->cc_ms     = 0.0;
        return out_path;
    }

    write_file_bytes(gen_c_path, c_src.ptr, c_src.len);
    ensure_parent_dir(out_path);

    usize  extra_libs = link_libs != nullptr ? link_libs->len : 0;
    char **cc_argv    = arena_push_array(arena, char *, 24 + extra_libs);
    usize  ac         = 0;

    cc_argv[ac++] = arena_strdup_mut(arena, cc);
    cc_argv[ac++] = arena_strdup_mut(arena, "-std=c23");
    cc_argv[ac++] = arena_strdup_mut(arena, "-Wall");
    cc_argv[ac++] = arena_strdup_mut(arena, "-Wextra");
    cc_argv[ac++] = arena_strdup_mut(arena, "-Wno-unused-variable");
    cc_argv[ac++] = arena_strdup_mut(arena, "-Wno-unused-const-variable");
    cc_argv[ac++] = arena_strdup_mut(arena, "-Wno-unused-but-set-variable");

    switch (plan->profile)
    {
        case PROF_DEBUG:
            cc_argv[ac++] = arena_strdup_mut(arena, "-O0");
            cc_argv[ac++] = arena_strdup_mut(arena, "-g");
            break;
        case PROF_RELEASE:
            cc_argv[ac++] = arena_strdup_mut(arena, "-O2");
            cc_argv[ac++] = arena_strdup_mut(arena, "-DNDEBUG");
            break;
        case PROF_FAST:
            cc_argv[ac++] = arena_strdup_mut(arena, "-O3");
            cc_argv[ac++] = arena_strdup_mut(arena, "-DNDEBUG");
            break;
    }

    cc_argv[ac++] = arena_strdup_mut(arena, gen_c_path);
    if (link_libs != nullptr)
    {
        for (usize i = 0; i < link_libs->len; i++)
        {
            StrBuilder lb = sb_init(arena);
            sb_append_cstr(&lb, "-l");
            sb_append_str(&lb, link_libs->items[i]);
            cc_argv[ac++] = sb_to_cstr(&lb, arena);
        }
    }
    cc_argv[ac++] = arena_strdup_mut(arena, "-o");
    cc_argv[ac++] = arena_strdup_mut(arena, out_path);
    cc_argv[ac]   = nullptr;

    if (plan->verbose && !plan->quiet)
    {
        UiTheme t = ui_theme();
        (
            void
        )fprintf(stderr, "  %s├─%s %scmd:%s", t.dim, t.reset, t.dim, t.reset);
        for (usize i = 0; i < ac; i++)
        {
            (void)fprintf(stderr, " %s", cc_argv[i]);
        }
        (void)fputc('\n', stderr);
    }

    double t0      = now_ms();
    int    cc_code = 0;
    bool   spawned = run_process(cc_argv, &cc_code);
    double t1      = now_ms();
    times->cc_ms   = t1 - t0;

    if (!spawned || cc_code == 127)
    {
        char title_buf[128] = {};
        (void)snprintf(
            title_buf,
            sizeof(title_buf),
            "failed to invoke C23 compiler '%s'",
            cc
        );
        Diag d = {
            .stage = DIAG_BUILD,
            .title = title_buf,
            .help  = "set --cc <compiler> or $CC to a valid C23 compiler "
                     "(e.g. clang)",
        };
        diag_emit(&d);
    }

    if (cc_code != 0)
    {
        char note_buf[160] = {};
        (void)snprintf(
            note_buf,
            sizeof(note_buf),
            "generated C23 source saved at '%s'",
            gen_c_path
        );
        Diag d = {
            .stage = DIAG_BUILD,
            .title = "C23 backend compilation failed",
            .note  = note_buf,
            .help  = "re-run with '--verbose' to inspect the compiler command",
        };
        diag_emit(&d);
    }

    write_file_bytes(hash_path, hex, 16);
    return out_path;
}

static void print_build_report(
    const char       *stage_tag,
    const char       *input_path,
    const char       *out_path,
    const BuildPlan  *plan,
    const StageTimes *times
)
{
    if (plan->quiet)
    {
        return;
    }

    UiTheme t = ui_theme();
    double  front =
        times->lex_ms + times->parse_ms + times->sema_ms + times->codegen_ms;
    double total = front + times->cc_ms;

    (void)fprintf(
        stderr,
        "%s%stinoc[%s]%s%s: %s%s\n",
        t.bold,
        t.cyan,
        stage_tag,
        t.reset,
        t.bold,
        input_path,
        t.reset
    );

    if (plan->cmd == CMD_CHECK)
    {
        (void)fprintf(
            stderr,
            "  %s╭─[%s %slex %.2f ms · parse %.2f ms · sema %.2f ms%s %s]%s\n",
            t.dim,
            t.reset,
            t.dim,
            times->lex_ms,
            times->parse_ms,
            times->sema_ms,
            t.reset,
            t.dim,
            t.reset
        );
        (void)fprintf(
            stderr,
            "  %s╰─%s %s%sok%s  %6.2f ms\n",
            t.dim,
            t.reset,
            t.bold,
            t.green,
            t.reset,
            total
        );
        return;
    }

    const char *cc = resolve_cc(plan);
    (void)fprintf(
        stderr,
        "  %s╭─[%s %s%s · %s%s %s]%s\n",
        t.dim,
        t.reset,
        t.cyan,
        profile_name(plan->profile),
        times->cache_hit ? "cached" : cc,
        t.reset,
        t.dim,
        t.reset
    );

    if (plan->verbose)
    {
        (void)fprintf(
            stderr,
            "  %s├─%s front  %6.2f ms  %s(lex %.2f · parse %.2f · sema %.2f · "
            "gen %.2f)%s\n",
            t.dim,
            t.reset,
            front,
            t.dim,
            times->lex_ms,
            times->parse_ms,
            times->sema_ms,
            times->codegen_ms,
            t.reset
        );
    }
    else
    {
        (void)fprintf(
            stderr,
            "  %s├─%s front  %6.2f ms  %slex · parse · sema · codegen%s\n",
            t.dim,
            t.reset,
            front,
            t.dim,
            t.reset
        );
    }

    if (times->cache_hit)
    {
        (void)fprintf(
            stderr,
            "  %s╰─%s %s%sok%s     %6.2f ms  %s%s (up to date)%s\n",
            t.dim,
            t.reset,
            t.bold,
            t.green,
            t.reset,
            total,
            t.dim,
            out_path,
            t.reset
        );
    }
    else
    {
        (void)fprintf(
            stderr,
            "  %s├─%s cc     %6.2f ms  %s%s%s\n",
            t.dim,
            t.reset,
            times->cc_ms,
            t.dim,
            out_path,
            t.reset
        );
        (void)fprintf(
            stderr,
            "  %s╰─%s %s%sok%s     %6.2f ms\n",
            t.dim,
            t.reset,
            t.bold,
            t.green,
            t.reset,
            total
        );
    }
}

// === main CLI dispatcher ===

int tinoc_cli_main(int argc, char **argv)
{
    BuildPlan plan = parse_cli(argc, argv);

    if (plan.cmd == CMD_HELP)
    {
        print_help();
        return argc < 2 ? 1 : 0;
    }

    if (plan.cmd == CMD_VERSION)
    {
        (void)printf("tinoc %s\n", TINOC_VERSION);
        return 0;
    }

    if (plan.cmd == CMD_CLEAN)
    {
        double  t0 = now_ms();
        bool    ok = remove_tree(".tinoc");
        double  ms = now_ms() - t0;
        UiTheme t  = ui_theme();
        if (!ok)
        {
            diag_fatal(DIAG_BUILD, "failed to remove '.tinoc' cache directory");
        }
        if (!plan.quiet)
        {
            (void)fprintf(
                stderr,
                "%s%stinoc[CLEAN]%s%s: .tinoc/%s\n"
                "  %s╰─%s %s%sok%s  %6.2f ms\n",
                t.bold,
                t.cyan,
                t.reset,
                t.bold,
                t.reset,
                t.dim,
                t.reset,
                t.bold,
                t.green,
                t.reset,
                ms
            );
        }
        return 0;
    }

    Arena       arena      = arena_create(mb(2));
    const char *input_path = nullptr;
    const char *source     = nullptr;
    const char *diag_file  = nullptr;

    if (plan.eval_code != nullptr)
    {
        source     = plan.eval_code;
        diag_file  = "<eval>";
        input_path = "<eval>";
    }
    else
    {
        input_path = resolve_input_path(&plan);
        source     = read_file_text(&arena, input_path);
        diag_file  = input_path;
    }

    StageTimes times     = {};
    StrVec     link_libs = {};

    if (plan.cmd == CMD_CHECK)
    {
        (void)run_frontend(&arena, diag_file, source, false, nullptr, &times);
        print_build_report("CHECK", input_path, nullptr, &plan, &times);
        arena_destroy(&arena);
        return 0;
    }

    Str c_src =
        run_frontend(&arena, diag_file, source, true, &link_libs, &times);

    if (plan.cmd == CMD_EMIT)
    {
        if (plan.out_path != nullptr)
        {
            write_file_bytes(plan.out_path, c_src.ptr, c_src.len);
        }
        else
        {
            (void)fwrite(c_src.ptr, 1, c_src.len, stdout);
        }
        arena_destroy(&arena);
        return 0;
    }

    const char *bin_path = build_native_binary(
        &arena,
        &plan,
        input_path,
        c_src,
        &link_libs,
        &times
    );

    if (plan.cmd == CMD_BUILD)
    {
        print_build_report("BUILD", input_path, bin_path, &plan, &times);
        arena_destroy(&arena);
        return 0;
    }

    // CMD_RUN: print compact status (unless quiet or cache hit), then execute
    if (!plan.quiet && (!times.cache_hit || plan.verbose))
    {
        print_build_report("RUN", input_path, bin_path, &plan, &times);
    }

    usize  run_total = (usize)plan.run_argc + 2;
    char **run_argv  = arena_push_array(&arena, char *, run_total);
    run_argv[0]      = arena_strdup_mut(&arena, bin_path);
    for (int i = 0; i < plan.run_argc; i++)
    {
        run_argv[i + 1] = plan.run_argv[i];
    }
    run_argv[plan.run_argc + 1] = nullptr;

    int  exit_code = 0;
    bool ran       = run_process(run_argv, &exit_code);
    arena_destroy(&arena);

    if (!ran)
    {
        diag_fatal(DIAG_BUILD, "failed to execute '%s'", bin_path);
    }

    return exit_code;
}
