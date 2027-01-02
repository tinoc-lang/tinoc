// cli.c — Implements all `tinoc` subcommands (`build`, `run`, `test`,
// `check`, `emit`, `fmt`, `pkg`, `new`, `init`, `clean`, `lsp`),
// multi-file module loading, caching, and C backend / `libtcc` JIT runs.

#ifndef TINOC_UNITY_BUILD
#include "cli.h"
#include "arena.h"
#include "codegen.h"
#include "diag.h"
#include "doc.h"
#include "fmt.h"
#include "lexer.h"
#include "lsp.h"
#include "map.h"
#include "parser.h"
#include "sema.h"
#include "str.h"
#include "term.h"
#include "tncc.h"
#include "vec.h"
#endif

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

#ifdef TINOC_HAS_LIBTCC
#include <libtcc.h>
#endif

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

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

[[gnu::format(printf, 3, 4)]]
static bool path_fmt_checked(char *buf, usize cap, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, cap, fmt, ap);
    va_end(ap);
    if (n < 0 || (usize)n >= cap)
    {
        if (cap > 0)
        {
            buf[0] = '\0';
        }
        return false;
    }
    return true;
}

static bool is_valid_dep_name(Str name)
{
    if (name.len == 0 || name.ptr[0] == '-')
    {
        return false;
    }
    for (usize i = 0; i < name.len; i++)
    {
        char c  = name.ptr[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok)
        {
            return false;
        }
    }
    return true;
}

static void require_valid_dep_name(Str name)
{
    if (!is_valid_dep_name(name))
    {
        diag_fatal(
            DIAG_BUILD,
            "invalid dependency name '" STR_FMT "' (allowed: [A-Za-z0-9_-]+)",
            STR_ARG(name)
        );
    }
}

static bool is_valid_project_name(const char *name)
{
    if (name == nullptr || name[0] == '\0' || name[0] == '-' ||
        strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
    {
        return false;
    }
    for (const char *p = name; *p != '\0'; p++)
    {
        char c  = *p;
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        if (!ok)
        {
            return false;
        }
    }
    return true;
}

static bool is_safe_single_segment(Str s)
{
    if (s.len == 0 || s.ptr == nullptr || s.ptr[0] == '-' ||
        (s.len == 1 && s.ptr[0] == '.') ||
        (s.len == 2 && s.ptr[0] == '.' && s.ptr[1] == '.'))
    {
        return false;
    }
    for (usize i = 0; i < s.len; i++)
    {
        unsigned char c = (unsigned char)s.ptr[i];
        if (c < 0x20U || c == 0x7FU || c == '/' || c == '\\')
        {
            return false;
        }
    }
    return true;
}

static bool is_safe_relative_subpath(Str rel)
{
    if (rel.len == 0 || rel.ptr[0] == '/' || rel.ptr[0] == '\\')
    {
        return false;
    }
    usize i = 0;
    while (i < rel.len)
    {
        usize start = i;
        while (i < rel.len && rel.ptr[i] != '/' && rel.ptr[i] != '\\')
        {
            if (rel.ptr[i] == '\0')
            {
                return false;
            }
            i++;
        }
        usize seg_len = i - start;
        if (seg_len == 2 && rel.ptr[start] == '.' && rel.ptr[start + 1] == '.')
        {
            return false;
        }
        if (i < rel.len && rel.ptr[i] == '\\')
        {
            return false;
        }
        while (i < rel.len && rel.ptr[i] == '/')
        {
            i++;
        }
    }
    return true;
}

static bool is_valid_link_lib(Str s)
{
    if (s.len == 0 || s.ptr[0] == '-')
    {
        return false;
    }
    for (usize i = 0; i < s.len; i++)
    {
        unsigned char c = (unsigned char)s.ptr[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '+' ||
              c == '-'))
        {
            return false;
        }
    }
    return true;
}

static bool is_strict_subdir_of(const char *target, const char *root)
{
    if (target == nullptr || root == nullptr)
    {
        return false;
    }

    char *real_root   = realpath(root, nullptr);
    char *real_target = realpath(target, nullptr);
    if (real_root == nullptr || real_target == nullptr)
    {
        free(real_root);
        free(real_target);
        return false;
    }

    usize rlen = strlen(real_root);
    bool  ok   = false;
    if (rlen > 1)
    {
        ok = strncmp(real_target, real_root, rlen) == 0 &&
             real_target[rlen] == '/' && real_target[rlen + 1] != '\0';
    }
    free(real_root);
    free(real_target);
    return ok;
}

static void sb_append_escaped_str(StrBuilder *sb, Str s)
{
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
            case '\0':
                sb_append_cstr(sb, "\\0");
                break;
            default:
                if (c < 0x20U || c == 0x7fU)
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
}

static bool ascii_ieq_n(const char *a, const char *b, usize n)
{
    for (usize i = 0; i < n; i++)
    {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        if (ca >= 'A' && ca <= 'Z')
        {
            ca = (unsigned char)(ca - 'A' + 'a');
        }
        if (cb >= 'A' && cb <= 'Z')
        {
            cb = (unsigned char)(cb - 'A' + 'a');
        }
        if (ca != cb)
        {
            return false;
        }
    }
    return true;
}

static bool is_allowed_git_url(const char *url)
{
    if (url == nullptr || url[0] == '\0' || url[0] == '-')
    {
        return false;
    }
    for (const unsigned char *p = (const unsigned char *)url; *p != '\0'; p++)
    {
        if (*p < 0x20U || *p == 0x7fU || *p == ' ' || *p == '\t')
        {
            return false;
        }
    }
    // Reject git remote-helper syntax (`ext::...`, `fd::...`, etc.)
    if (strstr(url, "::") != nullptr)
    {
        return false;
    }

    const char *scheme = strstr(url, "://");
    if (scheme != nullptr)
    {
        usize slen = (usize)(scheme - url);
        if (slen == 5 && ascii_ieq_n(url, "https", 5))
        {
            return scheme[3] != '\0';
        }
        if (slen == 3 && ascii_ieq_n(url, "ssh", 3))
        {
            const char *auth = scheme + 3;
            if (*auth == '\0')
            {
                return false;
            }
            const char *slash = strchr(auth, '/');
            const char *at    = strchr(auth, '@');
            const char *host =
                (at != nullptr && (slash == nullptr || at < slash)) ? at + 1
                                                                    : auth;
            if (*host == '\0' || *host == '-' || *host == '/')
            {
                return false;
            }
            return true;
        }
        if (slen == 4 && ascii_ieq_n(url, "file", 4))
        {
            return scheme[3] != '\0';
        }
        return false;
    }

    // Check SCP-like SSH syntax: `[user@]host:path` (colon before any slash)
    const char *colon = nullptr;
    for (const char *p = url; *p != '\0'; p++)
    {
        if (*p == '/')
        {
            break;
        }
        if (*p == ':')
        {
            colon = p;
            break;
        }
    }
    if (colon != nullptr)
    {
        if (colon == url || colon[1] == '\0')
        {
            return false;
        }
        const char *at   = memchr(url, '@', (usize)(colon - url));
        const char *host = at != nullptr ? at + 1 : url;
        if (host >= colon || *host == '-')
        {
            return false;
        }
        bool has_at_or_dot = false;
        for (const char *p = url; p < colon; p++)
        {
            if (*p == '@' || *p == '.')
            {
                has_at_or_dot = true;
            }
        }
        return has_at_or_dot;
    }

    // Local filesystem path (e.g. `/path/to/repo`, `./repo`, `../repo`)
    return true;
}

static bool is_remote_git_url(const char *url)
{
    if (url == nullptr || url[0] == '\0')
    {
        return false;
    }
    const char *scheme = strstr(url, "://");
    if (scheme != nullptr)
    {
        usize slen = (usize)(scheme - url);
        if (slen == 4 && (url[0] == 'f' || url[0] == 'F') &&
            (url[1] == 'i' || url[1] == 'I') &&
            (url[2] == 'l' || url[2] == 'L') &&
            (url[3] == 'e' || url[3] == 'E'))
        {
            return false;
        }
        return true;
    }
    // SCP-like syntax: user@host:path (colon before any slash)
    for (const char *p = url; *p != '\0'; p++)
    {
        if (*p == '/')
        {
            return false;
        }
        if (*p == ':')
        {
            return p > url;
        }
    }
    return false;
}

constexpr usize MAX_READ_FILE_BYTES = (usize)256 * 1024U * 1024U;
constexpr int   MAX_WALK_DEPTH      = 64;

static bool mkdir_p(const char *path)
{
    char  buf[PATH_MAX] = {};
    usize len           = strlen(path);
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
            if (!dir_exists(buf) &&
                ((mkdir(buf, 0755U) != 0 && errno != EEXIST) ||
                 !dir_exists(buf)))
            {
                return false;
            }
            buf[i] = '/';
        }
    }

    if (!dir_exists(buf) &&
        ((mkdir(buf, 0755U) != 0 && errno != EEXIST) || !dir_exists(buf)))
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
    if (dlen >= PATH_MAX)
    {
        return;
    }

    char dir[PATH_MAX] = {};
    memcpy(dir, filepath, dlen);
    dir[dlen] = '\0';
    (void)mkdir_p(dir);
}

static bool remove_tree_depth(const char *path, int depth)
{
    if (depth > MAX_WALK_DEPTH)
    {
        return false;
    }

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

    char *child = (char *)malloc(PATH_MAX);
    if (child == nullptr)
    {
        (void)closedir(dir);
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

        if (!path_fmt_checked(child, PATH_MAX, "%s/%s", path, ent->d_name))
        {
            ok = false;
            continue;
        }
        if (!remove_tree_depth(child, depth + 1))
        {
            ok = false;
        }
    }

    free(child);
    (void)closedir(dir);
    return rmdir(path) == 0 && ok;
}

static bool remove_tree(const char *path)
{
    return remove_tree_depth(path, 0);
}

static char *read_file_text(Arena *arena, const char *path)
{
    FILE *fp = fopen(path, "rb");
    if (fp == nullptr)
    {
        char title_buf[512] = {};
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
        return nullptr;
    }

    struct stat st = {};
    if (fstat(fileno(fp), &st) != 0)
    {
        (void)fclose(fp);
        diag_fatal(
            DIAG_BUILD,
            "failed to stat file '%s': %s",
            path,
            strerror(errno)
        );
    }
    if (S_ISDIR(st.st_mode))
    {
        (void)fclose(fp);
        diag_fatal(DIAG_BUILD, "cannot read '%s': is a directory", path);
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
    if ((usize)file_size > MAX_READ_FILE_BYTES)
    {
        (void)fclose(fp);
        diag_fatal(
            DIAG_BUILD,
            "file '%s' exceeds maximum supported size (%zu bytes)",
            path,
            MAX_READ_FILE_BYTES
        );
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
    static u64 tmp_seq = 0;

    ensure_parent_dir(path);

    char tmp_path[PATH_MAX] = {};
    if (!path_fmt_checked(
            tmp_path,
            sizeof(tmp_path),
            "%s.tmp.%ld.%llu",
            path,
            (long)getpid(),
            (unsigned long long)(++tmp_seq)
        ))
    {
        diag_fatal(DIAG_BUILD, "path too long while writing '%s'", path);
    }

    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_TRUNC, 0644);
    if (fd < 0)
    {
        char title_buf[512] = {};
        (
            void
        )snprintf(title_buf, sizeof(title_buf), "cannot write file '%s'", path);
        Diag d = {
            .stage = DIAG_BUILD,
            .title = title_buf,
            .note  = strerror(errno),
        };
        diag_emit(&d);
        return;
    }

    FILE *fp = fdopen(fd, "wb");
    if (fp == nullptr)
    {
        int saved_errno = errno;
        (void)close(fd);
        (void)unlink(tmp_path);
        diag_fatal(
            DIAG_BUILD,
            "cannot write file '%s': %s",
            path,
            strerror(saved_errno)
        );
    }

    if (len > 0 && fwrite(data, 1, len, fp) != len)
    {
        int saved_errno = errno;
        (void)fclose(fp);
        (void)unlink(tmp_path);
        diag_fatal(
            DIAG_BUILD,
            "failed while writing '%s': %s",
            path,
            saved_errno != 0 ? strerror(saved_errno) : "write error"
        );
    }

    int  ferr_errno = errno;
    bool write_err  = ferror(fp) != 0;
    if (write_err)
    {
        ferr_errno = errno;
    }
    int close_rc    = fclose(fp);
    int close_errno = close_rc != 0 ? errno : 0;
    if (write_err || close_rc != 0)
    {
        int saved_errno = close_errno != 0 ? close_errno : ferr_errno;
        (void)unlink(tmp_path);
        diag_fatal(
            DIAG_BUILD,
            "failed while closing '%s': %s",
            path,
            saved_errno != 0 ? strerror(saved_errno) : "I/O error"
        );
    }

    if (rename(tmp_path, path) != 0)
    {
        int saved_errno = errno;
        (void)unlink(tmp_path);
        diag_fatal(
            DIAG_BUILD,
            "failed to replace '%s': %s",
            path,
            strerror(saved_errno)
        );
    }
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

static bool run_process_quiet_stderr(char *const argv[], int *out_code)
{
    pid_t pid = fork();
    if (pid < 0)
    {
        return false;
    }

    if (pid == 0)
    {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0)
        {
            if (devnull != STDERR_FILENO)
            {
                if (dup2(devnull, STDERR_FILENO) < 0)
                {
                    (void)close(devnull);
                    _exit(127);
                }
                (void)close(devnull);
            }
        }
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

static void dump_and_unlink_err_log(const char *path, bool print_output)
{
    if (path == nullptr || path[0] == '\0')
    {
        return;
    }
    if (print_output)
    {
        FILE *fp = fopen(path, "rb");
        if (fp != nullptr)
        {
            char  buf[4096];
            usize nread = 0;
            while ((nread = fread(buf, 1, sizeof(buf), fp)) > 0)
            {
                (void)fwrite(buf, 1, nread, stderr);
            }
            (void)fclose(fp);
        }
    }
    (void)unlink(path);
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

static UiTheme ui_theme_fd(int fd)
{
    bool c = term_has_color(fd);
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

static UiTheme ui_theme(void)
{
    return ui_theme_fd(STDERR_FILENO);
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

static const char *effective_profile_name(const BuildPlan *plan)
{
    if (plan != nullptr && plan->eff_profile_name != nullptr &&
        plan->eff_profile_name[0] != '\0')
    {
        return plan->eff_profile_name;
    }
    if (plan != nullptr && plan->custom_profile_name != nullptr &&
        plan->custom_profile_name[0] != '\0')
    {
        return plan->custom_profile_name;
    }
    return profile_name(plan != nullptr ? plan->profile : PROF_DEBUG);
}

static const char *opt_level_flag(TnccOptLevel opt)
{
    switch (opt)
    {
        case TNCC_OPT_0:
            return "-O0";
        case TNCC_OPT_1:
            return "-O1";
        case TNCC_OPT_2:
            return "-O2";
        case TNCC_OPT_3:
            return "-O3";
        case TNCC_OPT_S:
            return "-Os";
        case TNCC_OPT_Z:
            return "-Oz";
        case TNCC_OPT_UNSET:
            return "-O0";
    }
    return "-O0";
}

static const char *lto_mode_flag(TnccLtoMode lto)
{
    switch (lto)
    {
        case TNCC_LTO_THIN:
            return "-flto=thin";
        case TNCC_LTO_FULL:
            return "-flto";
        case TNCC_LTO_NONE:
        case TNCC_LTO_UNSET:
            return nullptr;
    }
    return nullptr;
}

static void help_section(UiTheme t, const char *title)
{
    (void)fprintf(
        stderr,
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

static void help_row(
    UiTheme     t,
    bool        is_last,
    const char *color,
    const char *item,
    const char *desc
)
{
    (void)fprintf(
        stderr,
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

static void print_help(void)
{
    UiTheme t = ui_theme();

    (void)fprintf(
        stderr,
        "%s%stinoc%s %s%s%s %s— Tinoc compiler & toolchain%s\n"
        "  %susage:%s tinoc <command> [path] [flags]\n",
        t.bold,
        t.cyan,
        t.reset,
        t.dim,
        TINOC_VERSION,
        t.reset,
        t.dim,
        t.reset,
        t.dim,
        t.reset
    );

    help_section(t, "commands");
    help_row(t, false, t.bold, "new <name>", "create a new Tinoc project");
    help_row(
        t,
        false,
        t.bold,
        "init",
        "initialize tinoc.tncc in current directory"
    );
    help_row(
        t,
        false,
        t.bold,
        "pkg <subcmd>",
        "manage deps (add | remove | update | sync | list | tree | vendor)"
    );
    help_row(
        t,
        false,
        t.bold,
        "build [file]",
        "compile project or file to native binary"
    );
    help_row(
        t,
        false,
        t.bold,
        "run   [file]",
        "build (or JIT) and execute [-- args]"
    );
    help_row(
        t,
        false,
        t.bold,
        "test  [path]",
        "run '#test' procedures [--filter <str>]"
    );
    help_row(
        t,
        false,
        t.bold,
        "check [file]",
        "lex, parse, and type-check only"
    );
    help_row(
        t,
        false,
        t.bold,
        "emit  [file]",
        "emit generated C11 source [-o out.c]"
    );
    help_row(
        t,
        false,
        t.bold,
        "fmt   [paths]",
        "format .tnc files [--check | --stdin]"
    );
    help_row(t, false, t.bold, "lsp", "start Tinoc Language Server (stdio)");
    help_row(
        t,
        false,
        t.bold,
        "target <cmd>",
        "manage cross-compilation sysroots (list|add|remove|dir)"
    );
    help_row(
        t,
        false,
        t.bold,
        "clean [--all]",
        "remove tinoc-out/ (and .tinoc/ with --all)"
    );
    help_row(
        t,
        false,
        t.bold,
        "guide [topic]",
        "offline guide (list|search|help|--all) [--json] [--plain]"
    );
    help_row(
        t,
        false,
        t.bold,
        "doc [target]",
        "offline API docs (std|std.<mod>|<file>|.|search) [--json|--md|--html]"
    );
    help_row(
        t,
        false,
        t.bold,
        "explain",
        "explain a diagnostic error code (list|<CODE>) [--json] [--plain]"
    );
    help_row(
        t,
        false,
        t.bold,
        "inspect",
        "inspect resolved symbols & cursor types (<file[:line:col]>) [--json]"
    );
    help_row(
        t,
        true,
        t.bold,
        "-e \"<code>\"",
        "compile, check, run, or emit an inline snippet"
    );

    help_section(t, "build flags");
    help_row(
        t,
        false,
        t.yellow,
        "-o, --out <path>",
        "output binary or C11 file path"
    );
    help_row(
        t,
        false,
        t.yellow,
        "--debug",
        "unoptimized with debug info (default)"
    );
    help_row(t, false, t.yellow, "--release", "optimized (-O2 -DNDEBUG)");
    help_row(
        t,
        false,
        t.yellow,
        "--profile <name>",
        "use named profile from tinoc.tncc"
    );
    help_row(
        t,
        false,
        t.yellow,
        "--features <a,b>",
        "enable comma-separated feature flags"
    );
    help_row(
        t,
        false,
        t.yellow,
        "--no-default-features",
        "disable default features from tinoc.tncc"
    );
    help_row(
        t,
        false,
        t.yellow,
        "--all-features",
        "enable all features declared in tinoc.tncc"
    );
    help_row(t, false, t.yellow, "--fast", "max optimization (-O3 -DNDEBUG)");
    help_row(
        t,
        false,
        t.yellow,
        "--c11 / --c23",
        "select C backend standard (default: c11)"
    );
    help_row(
        t,
        false,
        t.yellow,
        "--cc <compiler>",
        "override C backend (builtin, $CC, clang)"
    );
    help_row(
        t,
        false,
        t.yellow,
        "-std=<path>",
        "standard library path ($TINOC_STD)"
    );
    help_row(
        t,
        false,
        t.yellow,
        "--target <triple>",
        "cross-compile target triple (e.g. wasm32-wasi)"
    );
    help_row(
        t,
        false,
        t.yellow,
        "--sysroot <dir>",
        "override target sysroot ($TINOC_SYSROOT_DIR)"
    );
    help_row(
        t,
        false,
        t.yellow,
        "-p, --package <n>",
        "select workspace member package"
    );
    help_row(
        t,
        false,
        t.yellow,
        "--no-build-script",
        "skip running project build.tnc script"
    );
    help_row(
        t,
        false,
        t.yellow,
        "--keep-c",
        "write generated .c next to binary"
    );
    help_row(
        t,
        false,
        t.yellow,
        "--no-cache",
        "bypass .tinoc/ incremental cache"
    );
    help_row(
        t,
        true,
        t.yellow,
        "--offline",
        "do not fetch missing git dependencies"
    );
    help_section(t, "command flags");
    help_row(
        t,
        false,
        t.yellow,
        "--bin [<name>]",
        "select named bin target (or bin kind for 'init'/'new')"
    );
    help_row(
        t,
        false,
        t.yellow,
        "--example <name>",
        "select named example target from tinoc.tncc or examples/"
    );
    help_row(
        t,
        false,
        t.yellow,
        "--lib",
        "build library target (or lib kind for 'init'/'new')"
    );
    help_row(
        t,
        false,
        t.yellow,
        "--static / --shared",
        "force static (.a) or shared (.so/.dylib) library output"
    );
    help_row(
        t,
        false,
        t.yellow,
        "--emit-header[=<path>]",
        "emit C11 header (.h) for #export procs"
    );
    help_row(
        t,
        false,
        t.yellow,
        "--name <name>",
        "override project name for 'init' / 'new'"
    );
    help_row(
        t,
        false,
        t.yellow,
        "--force",
        "overwrite existing files in 'init' / 'new'"
    );
    help_row(
        t,
        false,
        t.yellow,
        "--style <mode>",
        "fmt/lsp style: modern (default) | classic"
    );
    help_row(
        t,
        false,
        t.yellow,
        "--check / --stdin",
        "fmt: check diff or read/write stdio"
    );
    help_row(
        t,
        false,
        t.yellow,
        "--filter <str>",
        "test: run only matching '#test' names"
    );
    help_row(
        t,
        false,
        t.yellow,
        "--json",
        "check/test/guide/doc: emit structured JSON on stdout"
    );
    help_row(
        t,
        false,
        t.yellow,
        "--plain",
        "guide/doc: disable ANSI colors and box framing"
    );
    help_row(
        t,
        false,
        t.yellow,
        "--all",
        "test: imported mods | clean: .tinoc/ | guide: all cards"
    );
    help_row(
        t,
        false,
        t.yellow,
        "--include-std",
        "test: include imported std '#test' procs"
    );
    help_row(
        t,
        true,
        t.yellow,
        "--only-fail",
        "test: only print failing '#test' cases"
    );

    help_section(t, "general");
    help_row(
        t,
        false,
        t.yellow,
        "-j, --jobs <N>",
        "parallel C compile jobs (default: CPU count)"
    );
    help_row(
        t,
        false,
        t.yellow,
        "--timings",
        "show detailed per-stage & cache timings"
    );
    help_row(
        t,
        false,
        t.yellow,
        "-v, --verbose",
        "print backend command & stage timings"
    );
    help_row(
        t,
        false,
        t.yellow,
        "-q, --quiet",
        "suppress non-error status output"
    );
    help_row(t, false, t.yellow, "-V, --version", "print compiler version");
    help_row(t, true, t.yellow, "-h, --help", "show this help");

    (void)fprintf(
        stderr,
        "\n  %sconfig:%s auto-discovers tinoc.tncc upward (CLI flags override "
        "config)\n"
        "  %stip:%s    run 'tinoc help <command>' or 'tinoc <command> --help' "
        "for details\n",
        t.dim,
        t.reset,
        t.dim,
        t.reset
    );
}

static bool parse_subcommand_name(const char *s, CliCmd *out)
{
    if (strcmp(s, "build") == 0)
    {
        *out = CMD_BUILD;
        return true;
    }
    if (strcmp(s, "run") == 0)
    {
        *out = CMD_RUN;
        return true;
    }
    if (strcmp(s, "test") == 0)
    {
        *out = CMD_TEST;
        return true;
    }
    if (strcmp(s, "check") == 0)
    {
        *out = CMD_CHECK;
        return true;
    }
    if (strcmp(s, "emit") == 0)
    {
        *out = CMD_EMIT;
        return true;
    }
    if (strcmp(s, "fmt") == 0)
    {
        *out = CMD_FMT;
        return true;
    }
    if (strcmp(s, "lsp") == 0)
    {
        *out = CMD_LSP;
        return true;
    }
    if (strcmp(s, "init") == 0)
    {
        *out = CMD_INIT;
        return true;
    }
    if (strcmp(s, "new") == 0)
    {
        *out = CMD_NEW;
        return true;
    }
    if (strcmp(s, "pkg") == 0)
    {
        *out = CMD_PKG;
        return true;
    }
    if (strcmp(s, "target") == 0)
    {
        *out = CMD_TARGET;
        return true;
    }
    if (strcmp(s, "clean") == 0)
    {
        *out = CMD_CLEAN;
        return true;
    }
    if (strcmp(s, "guide") == 0)
    {
        *out = CMD_GUIDE;
        return true;
    }
    if (strcmp(s, "doc") == 0)
    {
        *out = CMD_DOC;
        return true;
    }
    if (strcmp(s, "explain") == 0)
    {
        *out = CMD_EXPLAIN;
        return true;
    }
    if (strcmp(s, "inspect") == 0)
    {
        *out = CMD_INSPECT;
        return true;
    }
    if (strcmp(s, "version") == 0)
    {
        *out = CMD_VERSION;
        return true;
    }
    return false;
}

static void print_subcmd_header(
    UiTheme     t,
    const char *tag,
    const char *desc,
    const char *usage
)
{
    (void)fprintf(
        stderr,
        "%s%stinoc[%s]%s%s: %s%s\n"
        "  %susage:%s %s\n",
        t.bold,
        t.cyan,
        tag,
        t.reset,
        t.bold,
        desc,
        t.reset,
        t.dim,
        t.reset,
        usage
    );
}

static void print_subcommand_help(CliCmd target, bool plain)
{
    if (target == CMD_GUIDE)
    {
        guide_print_help(plain);
        return;
    }
    if (target == CMD_DOC)
    {
        doc_print_help(plain);
        return;
    }

    UiTheme t = ui_theme();
    switch (target)
    {
        case CMD_NEW:
            print_subcmd_header(
                t,
                "NEW",
                "create a new Tinoc project directory",
                "tinoc new <name> [--bin | --lib] [flags]"
            );
            help_section(t, "flags");
            help_row(
                t,
                false,
                t.yellow,
                "--bin",
                "create an executable project (default)"
            );
            help_row(t, false, t.yellow, "--lib", "create a library project");
            help_row(
                t,
                false,
                t.yellow,
                "--name <name>",
                "override project name in tinoc.tncc"
            );
            help_row(t, true, t.yellow, "--force", "overwrite existing files");
            break;
        case CMD_INIT:
            print_subcmd_header(
                t,
                "INIT",
                "initialize tinoc.tncc in current directory",
                "tinoc init [--bin | --lib] [flags]"
            );
            help_section(t, "flags");
            help_row(
                t,
                false,
                t.yellow,
                "--bin",
                "initialize an executable project (default)"
            );
            help_row(
                t,
                false,
                t.yellow,
                "--lib",
                "initialize a library project"
            );
            help_row(
                t,
                false,
                t.yellow,
                "--name <name>",
                "override project name (default: directory name)"
            );
            help_row(
                t,
                true,
                t.yellow,
                "--force",
                "overwrite existing tinoc.tncc / entry file"
            );
            break;
        case CMD_PKG:
            print_subcmd_header(
                t,
                "PKG",
                "manage project and workspace dependencies",
                "tinoc pkg <subcommand> [args] [flags]"
            );
            help_section(t, "subcommands");
            help_row(
                t,
                false,
                t.bold,
                "list, ls",
                "list declared dependencies (default)"
            );
            help_row(
                t,
                false,
                t.bold,
                "add <name>",
                "add path or git dependency to tinoc.tncc"
            );
            help_row(
                t,
                false,
                t.bold,
                "remove, rm <n>",
                "remove dependency from tinoc.tncc"
            );
            help_row(
                t,
                false,
                t.bold,
                "update, up",
                "update git dependencies and refresh tinoc.lock"
            );
            help_row(
                t,
                false,
                t.bold,
                "sync",
                "sync git dependencies to locked revisions"
            );
            help_row(
                t,
                false,
                t.bold,
                "tree",
                "display resolved dependency tree"
            );
            help_row(
                t,
                true,
                t.bold,
                "vendor",
                "copy git dependencies into vendor/ for offline builds"
            );
            help_section(t, "flags");
            help_row(
                t,
                false,
                t.yellow,
                "--path <dir>",
                "add local path dependency"
            );
            help_row(
                t,
                false,
                t.yellow,
                "--git <url>",
                "add git repository dependency"
            );
            help_row(
                t,
                false,
                t.yellow,
                "--tag <tag>",
                "pin git dependency to a tag"
            );
            help_row(
                t,
                false,
                t.yellow,
                "--branch <name>",
                "pin git dependency to a branch"
            );
            help_row(
                t,
                false,
                t.yellow,
                "--rev <hash>",
                "pin git dependency to a commit hash"
            );
            help_row(
                t,
                false,
                t.yellow,
                "--workspace",
                "operate on workspace-level dependencies"
            );
            help_row(
                t,
                false,
                t.yellow,
                "--offline",
                "do not fetch from remote git repositories"
            );
            help_row(
                t,
                true,
                t.yellow,
                "--json",
                "emit structured JSON for list/tree on stdout"
            );
            break;
        case CMD_TARGET:
            print_subcmd_header(
                t,
                "TARGET",
                "manage cross-compilation sysroots",
                "tinoc target <subcommand> [triple]"
            );
            help_section(t, "subcommands");
            help_row(
                t,
                false,
                t.bold,
                "list, ls",
                "list built-in targets and install status (default)"
            );
            help_row(
                t,
                false,
                t.bold,
                "add, install <t>",
                "download and install sysroot for target triple"
            );
            help_row(
                t,
                false,
                t.bold,
                "remove, rm <t>",
                "remove an installed target sysroot"
            );
            help_row(
                t,
                true,
                t.bold,
                "dir",
                "print global sysroots directory path"
            );
            help_section(t, "flags");
            help_row(
                t,
                true,
                t.yellow,
                "--json",
                "emit structured JSON for target list on stdout"
            );
            break;
        case CMD_BUILD:
            print_subcmd_header(
                t,
                "BUILD",
                "compile project or file to native binary or library",
                "tinoc build [file.tnc] [flags]"
            );
            help_section(t, "flags");
            help_row(
                t,
                false,
                t.yellow,
                "-o, --out <path>",
                "output binary or library path"
            );
            help_row(
                t,
                false,
                t.yellow,
                "--debug/--release",
                "build profile (or --fast / --profile <name>)"
            );
            help_row(
                t,
                false,
                t.yellow,
                "--bin / --example",
                "select named binary or example target"
            );
            help_row(
                t,
                false,
                t.yellow,
                "--lib",
                "build library target (--static | --shared | --emit-header)"
            );
            help_row(
                t,
                false,
                t.yellow,
                "-p, --package <n>",
                "build a specific workspace member"
            );
            help_row(
                t,
                false,
                t.yellow,
                "--features <a,b>",
                "enable features (--no-default-features | --all-features)"
            );
            help_row(
                t,
                false,
                t.yellow,
                "--target <triple>",
                "cross-compile target (--sysroot <dir>)"
            );
            help_row(
                t,
                false,
                t.yellow,
                "--cc <compiler>",
                "override C backend (builtin, $CC, clang) | --c11 / --c23"
            );
            help_row(
                t,
                false,
                t.yellow,
                "--no-build-script",
                "skip running build.tnc"
            );
            help_row(
                t,
                false,
                t.yellow,
                "--keep-c",
                "save generated .c next to output"
            );
            help_row(
                t,
                false,
                t.yellow,
                "--no-cache",
                "bypass .tinoc/ incremental build cache"
            );
            help_row(
                t,
                true,
                t.yellow,
                "--json",
                "emit structured JSON build report on stdout"
            );
            break;
        case CMD_RUN:
            print_subcmd_header(
                t,
                "RUN",
                "build (or JIT) and execute a Tinoc program",
                "tinoc run [file.tnc] [flags] [-- program-args...]"
            );
            help_section(t, "flags");
            help_row(
                t,
                false,
                t.yellow,
                "--debug/--release",
                "build profile (or --fast / --profile <name>)"
            );
            help_row(
                t,
                false,
                t.yellow,
                "--bin / --example",
                "run named binary or example target"
            );
            help_row(
                t,
                false,
                t.yellow,
                "-p, --package <n>",
                "run a specific workspace member"
            );
            help_row(
                t,
                false,
                t.yellow,
                "-e \"<code>\"",
                "run an inline Tinoc snippet"
            );
            help_row(
                t,
                false,
                t.yellow,
                "--cc <compiler>",
                "override C backend (builtin, $CC, clang)"
            );
            help_row(
                t,
                true,
                t.yellow,
                "-- <args...>",
                "pass remaining arguments to the program"
            );
            break;
        case CMD_TEST:
            print_subcmd_header(
                t,
                "TEST",
                "compile and run '#test' procedures",
                "tinoc test [file_or_dir] [flags]"
            );
            help_section(t, "flags");
            help_row(
                t,
                false,
                t.yellow,
                "--filter <str>",
                "run only '#test' procedures matching substring"
            );
            help_row(
                t,
                false,
                t.yellow,
                "--json",
                "emit structured JSON test report on stdout"
            );
            help_row(
                t,
                false,
                t.yellow,
                "--all",
                "include '#test' procs from imported non-std modules"
            );
            help_row(
                t,
                false,
                t.yellow,
                "--include-std",
                "include '#test' procs from imported std modules"
            );
            help_row(
                t,
                false,
                t.yellow,
                "--only-fail",
                "print only failing '#test' cases"
            );
            help_row(
                t,
                true,
                t.yellow,
                "-p, --package <n>",
                "test a specific workspace member"
            );
            break;
        case CMD_CHECK:
            print_subcmd_header(
                t,
                "CHECK",
                "lex, parse, and type-check without codegen",
                "tinoc check [file.tnc] [flags]"
            );
            help_section(t, "flags");
            help_row(
                t,
                false,
                t.yellow,
                "--json",
                "emit structured JSON diagnostics on stdout"
            );
            help_row(
                t,
                false,
                t.yellow,
                "-e \"<code>\"",
                "check an inline Tinoc snippet"
            );
            help_row(
                t,
                false,
                t.yellow,
                "-p, --package <n>",
                "check a specific workspace member"
            );
            help_row(
                t,
                true,
                t.yellow,
                "-std=<path>",
                "override standard library path ($TINOC_STD)"
            );
            break;
        case CMD_EMIT:
            print_subcmd_header(
                t,
                "EMIT",
                "emit generated C11/C23 source code",
                "tinoc emit [file.tnc] [-o out.c] [flags]"
            );
            help_section(t, "flags");
            help_row(
                t,
                false,
                t.yellow,
                "-o, --out <path>",
                "write generated C to file (default: stdout)"
            );
            help_row(
                t,
                false,
                t.yellow,
                "--c11 / --c23",
                "select generated C standard (default: c11)"
            );
            help_row(
                t,
                false,
                t.yellow,
                "--emit-header",
                "also emit C header (.h) for #export procs"
            );
            help_row(
                t,
                true,
                t.yellow,
                "-e \"<code>\"",
                "emit C for an inline Tinoc snippet"
            );
            break;
        case CMD_FMT:
            print_subcmd_header(
                t,
                "FMT",
                "format Tinoc source files",
                "tinoc fmt [paths...] [flags]"
            );
            help_section(t, "flags");
            help_row(
                t,
                false,
                t.yellow,
                "--style <mode>",
                "modern (default, Allman) | classic (K&R)"
            );
            help_row(
                t,
                false,
                t.yellow,
                "--modern/--classic",
                "shorthand for --style=modern / --style=classic"
            );
            help_row(
                t,
                false,
                t.yellow,
                "--check",
                "exit non-zero if any file needs formatting"
            );
            help_row(
                t,
                false,
                t.yellow,
                "--stdin",
                "read source from stdin and write formatted output"
            );
            help_row(
                t,
                true,
                t.yellow,
                "--json",
                "emit structured JSON formatting report on stdout"
            );
            break;
        case CMD_LSP:
            print_subcmd_header(
                t,
                "LSP",
                "start the Tinoc Language Server over stdio",
                "tinoc lsp [flags]"
            );
            help_section(t, "flags");
            help_row(
                t,
                false,
                t.yellow,
                "--style <mode>",
                "formatting style: modern (default) | classic"
            );
            help_row(
                t,
                true,
                t.yellow,
                "-std=<path>",
                "standard library path ($TINOC_STD)"
            );
            break;
        case CMD_CLEAN:
            print_subcmd_header(
                t,
                "CLEAN",
                "remove build artifacts and caches",
                "tinoc clean [--all]"
            );
            help_section(t, "flags");
            help_row(
                t,
                false,
                t.yellow,
                "--all",
                "also wipe .tinoc/ incremental build cache"
            );
            help_row(
                t,
                true,
                t.yellow,
                "-q, --quiet",
                "suppress status output"
            );
            break;
        case CMD_VERSION:
            print_subcmd_header(
                t,
                "VERSION",
                "print the Tinoc compiler version",
                "tinoc version | tinoc -V | tinoc --version"
            );
            break;
        case CMD_EXPLAIN:
            print_subcmd_header(
                t,
                "EXPLAIN",
                "offline diagnostic error code reference",
                "tinoc explain [CODE|list] [flags]"
            );
            help_section(t, "subcommands");
            help_row(
                t,
                false,
                t.bold,
                "<CODE>",
                "show why an error occurs with failing & fixed examples (e.g. "
                "E0102)"
            );
            help_row(
                t,
                true,
                t.bold,
                "list",
                "list all diagnostic codes (default when no code given)"
            );
            help_section(t, "flags");
            help_row(
                t,
                false,
                t.yellow,
                "--json",
                "emit structured JSON explanation on stdout"
            );
            help_row(t, true, t.yellow, "--plain", "disable ANSI colors");
            break;
        case CMD_INSPECT:
            print_subcmd_header(
                t,
                "INSPECT",
                "one-shot semantic symbol and cursor type inspection",
                "tinoc inspect <file[:line:col]> [flags]"
            );
            help_section(t, "usage");
            help_row(
                t,
                false,
                t.bold,
                "<file> --symbols",
                "list resolved symbols with inferred types and spans"
            );
            help_row(
                t,
                true,
                t.bold,
                "<file>:<line>:<col>",
                "inspect symbol, type, doc, and definition at 1-based cursor"
            );
            help_section(t, "flags");
            help_row(
                t,
                false,
                t.yellow,
                "--symbols",
                "list all symbol definitions in the file"
            );
            help_row(
                t,
                false,
                t.yellow,
                "--json",
                "emit structured JSON output on stdout"
            );
            help_row(t, true, t.yellow, "--plain", "disable ANSI colors");
            break;
        case CMD_HELP:
        case CMD_GUIDE:
        case CMD_DOC:
            print_help();
            break;
    }
}

// === path & zero-config entry discovery ===

static const char *resolve_input_path(const BuildPlan *plan)
{
    if (plan->input_path != nullptr)
    {
        return plan->input_path;
    }
    if (plan->has_config && plan->project_entry != nullptr &&
        file_exists(plan->project_entry))
    {
        return plan->project_entry;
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
    const char *tinoc_cc = getenv("TINOC_CC");
    if (tinoc_cc != nullptr && tinoc_cc[0] != '\0')
    {
        return tinoc_cc;
    }
#ifdef TINOC_HAS_LIBTCC
    if (plan->profile == PROF_DEBUG && plan->artifact_kind == ARTIFACT_BIN &&
        plan->custom_profile_name == nullptr &&
        plan->target_triple == nullptr && plan->config_c_sources.len == 0 &&
        (!plan->eff_profile_resolved ||
         (plan->eff_opt == TNCC_OPT_0 && plan->eff_lto == TNCC_LTO_NONE &&
          !plan->eff_strip && plan->eff_profile_c_flags.len == 0)))
    {
        return "builtin";
    }
#endif
    const char *env_cc = getenv("CC");
    if (env_cc != nullptr && env_cc[0] != '\0')
    {
        return env_cc;
    }
    return "clang";
}

// === CLI parser ===

static const char **g_fmt_paths      = nullptr;
static usize        g_fmt_path_count = 0;
static usize        g_fmt_path_cap   = 0;

static void fmt_paths_reset(void)
{
    free((void *)g_fmt_paths);
    g_fmt_paths      = nullptr;
    g_fmt_path_count = 0;
    g_fmt_path_cap   = 0;
}

static void fmt_paths_push(const char *path)
{
    if (g_fmt_path_count >= g_fmt_path_cap)
    {
        usize        new_cap = g_fmt_path_cap == 0 ? 16 : g_fmt_path_cap * 2;
        const char **grown   = (const char **)
            realloc((void *)g_fmt_paths, new_cap * sizeof(const char *));
        if (grown == nullptr)
        {
            diag_fatal(DIAG_BUILD, "out of memory storing format paths");
        }
        g_fmt_paths    = grown;
        g_fmt_path_cap = new_cap;
    }
    g_fmt_paths[g_fmt_path_count++] = path;
}

static BuildPlan parse_cli(int argc, char **argv)
{
    fmt_paths_reset();
    BuildPlan plan = {
        .cmd     = CMD_HELP,
        .profile = PROF_DEBUG,
    };

    if (argc < 2)
    {
        return plan;
    }

    int  idx          = 1;
    bool explicit_cmd = true;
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
    else if (strcmp(argv[1], "test") == 0)
    {
        plan.cmd = CMD_TEST;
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
    else if (strcmp(argv[1], "fmt") == 0)
    {
        plan.cmd = CMD_FMT;
        idx      = 2;
    }
    else if (strcmp(argv[1], "lsp") == 0)
    {
        plan.cmd = CMD_LSP;
        idx      = 2;
    }
    else if (strcmp(argv[1], "init") == 0)
    {
        plan.cmd = CMD_INIT;
        idx      = 2;
    }
    else if (strcmp(argv[1], "new") == 0)
    {
        plan.cmd = CMD_NEW;
        idx      = 2;
    }
    else if (strcmp(argv[1], "pkg") == 0)
    {
        plan.cmd = CMD_PKG;
        idx      = 2;
        if (argc >= 3 && argv[2][0] != '-')
        {
            if (strcmp(argv[2], "list") == 0 || strcmp(argv[2], "ls") == 0)
            {
                plan.pkg_subcmd = PKG_CMD_LIST;
                idx             = 3;
            }
            else if (strcmp(argv[2], "add") == 0)
            {
                plan.pkg_subcmd = PKG_CMD_ADD;
                idx             = 3;
            }
            else if (strcmp(argv[2], "remove") == 0 ||
                     strcmp(argv[2], "rm") == 0)
            {
                plan.pkg_subcmd = PKG_CMD_REMOVE;
                idx             = 3;
            }
            else if (strcmp(argv[2], "update") == 0 ||
                     strcmp(argv[2], "up") == 0)
            {
                plan.pkg_subcmd = PKG_CMD_UPDATE;
                idx             = 3;
            }
            else if (strcmp(argv[2], "sync") == 0)
            {
                plan.pkg_subcmd = PKG_CMD_SYNC;
                idx             = 3;
            }
            else if (strcmp(argv[2], "tree") == 0)
            {
                plan.pkg_subcmd = PKG_CMD_TREE;
                idx             = 3;
            }
            else if (strcmp(argv[2], "vendor") == 0)
            {
                plan.pkg_subcmd = PKG_CMD_VENDOR;
                idx             = 3;
            }
            else if (strcmp(argv[2], "help") == 0)
            {
                plan.cmd             = CMD_HELP;
                plan.has_help_target = true;
                plan.help_target     = CMD_PKG;
                return plan;
            }
            else
            {
                diag_fatal(
                    DIAG_BUILD,
                    "unknown pkg subcommand '%s' (expected 'add', 'remove', "
                    "'update', 'sync', 'tree', 'vendor', 'list', or 'help')",
                    argv[2]
                );
            }
        }
        else
        {
            plan.pkg_subcmd = PKG_CMD_LIST;
        }
    }
    else if (strcmp(argv[1], "target") == 0)
    {
        plan.cmd = CMD_TARGET;
        idx      = 2;
        if (argc >= 3 && argv[2][0] != '-')
        {
            if (strcmp(argv[2], "list") == 0 || strcmp(argv[2], "ls") == 0)
            {
                plan.target_subcmd = TARGET_CMD_LIST;
                idx                = 3;
            }
            else if (strcmp(argv[2], "add") == 0 ||
                     strcmp(argv[2], "install") == 0)
            {
                plan.target_subcmd = TARGET_CMD_ADD;
                idx                = 3;
            }
            else if (strcmp(argv[2], "remove") == 0 ||
                     strcmp(argv[2], "rm") == 0)
            {
                plan.target_subcmd = TARGET_CMD_REMOVE;
                idx                = 3;
            }
            else if (strcmp(argv[2], "dir") == 0)
            {
                plan.target_subcmd = TARGET_CMD_DIR;
                idx                = 3;
            }
            else if (strcmp(argv[2], "help") == 0)
            {
                plan.cmd             = CMD_HELP;
                plan.has_help_target = true;
                plan.help_target     = CMD_TARGET;
                return plan;
            }
            else
            {
                diag_fatal(
                    DIAG_BUILD,
                    "unknown target subcommand '%s' (expected 'list', 'add', "
                    "'remove', 'dir', or 'help')",
                    argv[2]
                );
            }
        }
        else
        {
            plan.target_subcmd = TARGET_CMD_LIST;
        }
    }
    else if (strcmp(argv[1], "clean") == 0)
    {
        plan.cmd = CMD_CLEAN;
        idx      = 2;
    }
    else if (strcmp(argv[1], "guide") == 0)
    {
        plan.cmd = CMD_GUIDE;
        idx      = 2;
    }
    else if (strcmp(argv[1], "explain") == 0)
    {
        plan.cmd = CMD_EXPLAIN;
        idx      = 2;
        if (idx < argc &&
            (strcmp(argv[idx], "help") == 0 ||
             strcmp(argv[idx], "--help") == 0 || strcmp(argv[idx], "-h") == 0))
        {
            plan.cmd             = CMD_HELP;
            plan.help_target     = CMD_EXPLAIN;
            plan.has_help_target = true;
            return plan;
        }
    }
    else if (strcmp(argv[1], "inspect") == 0)
    {
        plan.cmd = CMD_INSPECT;
        idx      = 2;
        if (idx < argc &&
            (strcmp(argv[idx], "help") == 0 ||
             strcmp(argv[idx], "--help") == 0 || strcmp(argv[idx], "-h") == 0))
        {
            plan.cmd             = CMD_HELP;
            plan.help_target     = CMD_INSPECT;
            plan.has_help_target = true;
            return plan;
        }
    }
    else if (strcmp(argv[1], "doc") == 0)
    {
        plan.cmd = CMD_DOC;
        idx      = 2;
    }
    else if (strcmp(argv[1], "help") == 0 || strcmp(argv[1], "--help") == 0 ||
             strcmp(argv[1], "-h") == 0)
    {
        plan.cmd = CMD_HELP;
        if (strcmp(argv[1], "help") == 0 && argc >= 3)
        {
            CliCmd target = CMD_HELP;
            if (parse_subcommand_name(argv[2], &target))
            {
                plan.has_help_target = true;
                plan.help_target     = target;
                for (int j = 3; j < argc; j++)
                {
                    if (strcmp(argv[j], "--plain") == 0)
                    {
                        plan.plain = true;
                    }
                }
            }
        }
        return plan;
    }
    else if (strcmp(argv[1], "version") == 0 ||
             strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-V") == 0)
    {
        if (strcmp(argv[1], "version") == 0 && argc >= 3 &&
            (strcmp(argv[2], "-h") == 0 || strcmp(argv[2], "--help") == 0 ||
             strcmp(argv[2], "help") == 0))
        {
            plan.cmd             = CMD_HELP;
            plan.has_help_target = true;
            plan.help_target     = CMD_VERSION;
            return plan;
        }
        plan.cmd = CMD_VERSION;
        return plan;
    }
    else
    {
        // Backwards-compatible bare mode: `tinoc <file.tnc>` or `tinoc -e ...`
        plan.cmd     = CMD_EMIT;
        idx          = 1;
        explicit_cmd = false;
    }

    for (int i = idx; i < argc; i++)
    {
        const char *arg = argv[i];

        if (strcmp(arg, "--") == 0)
        {
            if (plan.cmd == CMD_GUIDE)
            {
                for (int j = i + 1; j < argc; j++)
                {
                    if (plan.guide_arg_count < 16)
                    {
                        plan.guide_args[plan.guide_arg_count++] = argv[j];
                    }
                    else
                    {
                        diag_fatal(
                            DIAG_BUILD,
                            "too many arguments for 'tinoc guide'"
                        );
                    }
                }
                break;
            }
            plan.run_argc = argc - (i + 1);
            plan.run_argv = argv + (i + 1);
            break;
        }
        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0)
        {
            if (explicit_cmd)
            {
                plan.has_help_target = true;
                plan.help_target     = plan.cmd;
                for (int j = i + 1; j < argc; j++)
                {
                    if (strcmp(argv[j], "--plain") == 0)
                    {
                        plan.plain = true;
                    }
                }
            }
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
        if (strncmp(arg, "-std=", 5) == 0)
        {
            plan.std_path = arg + 5;
            continue;
        }
        if (strncmp(arg, "--std=", 6) == 0)
        {
            plan.std_path = arg + 6;
            continue;
        }
        if (strcmp(arg, "-std") == 0 || strcmp(arg, "--std") == 0)
        {
            if (i + 1 >= argc)
            {
                diag_fatal(
                    DIAG_BUILD,
                    "expected std library path after '%s'",
                    arg
                );
            }
            plan.std_path = argv[++i];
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
            plan.profile             = PROF_DEBUG;
            plan.custom_profile_name = nullptr;
            continue;
        }
        if (strcmp(arg, "--release") == 0)
        {
            plan.profile             = PROF_RELEASE;
            plan.custom_profile_name = nullptr;
            continue;
        }
        if (strcmp(arg, "--fast") == 0)
        {
            plan.profile             = PROF_FAST;
            plan.custom_profile_name = nullptr;
            continue;
        }
        if (strcmp(arg, "--profile") == 0)
        {
            if (i + 1 >= argc)
            {
                diag_fatal(
                    DIAG_BUILD,
                    "expected profile name after '--profile'"
                );
            }
            plan.custom_profile_name = argv[++i];
            continue;
        }
        if (strncmp(arg, "--profile=", 10) == 0)
        {
            plan.custom_profile_name = arg + 10;
            continue;
        }
        if (strcmp(arg, "--features") == 0)
        {
            if (i + 1 >= argc)
            {
                diag_fatal(
                    DIAG_BUILD,
                    "expected feature list after '--features'"
                );
            }
            if (plan.cli_feature_spec_count >= 64)
            {
                diag_fatal(DIAG_BUILD, "too many '--features' flags (max 64)");
            }
            plan.cli_feature_specs[plan.cli_feature_spec_count++] = argv[++i];
            continue;
        }
        if (strncmp(arg, "--features=", 11) == 0)
        {
            if (plan.cli_feature_spec_count >= 64)
            {
                diag_fatal(DIAG_BUILD, "too many '--features' flags (max 64)");
            }
            plan.cli_feature_specs[plan.cli_feature_spec_count++] = arg + 11;
            continue;
        }
        if (strcmp(arg, "--no-default-features") == 0)
        {
            plan.no_default_features = true;
            continue;
        }
        if (strcmp(arg, "--all-features") == 0)
        {
            plan.all_features = true;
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
        if (strcmp(arg, "--all") == 0)
        {
            plan.test_all = true;
            continue;
        }
        if (strcmp(arg, "--include-std") == 0)
        {
            plan.test_include_std = true;
            continue;
        }
        if (strcmp(arg, "--only-fail") == 0)
        {
            plan.test_only_fail = true;
            continue;
        }
        if (strncmp(arg, "--filter=", 9) == 0)
        {
            plan.test_filter = arg + 9;
            continue;
        }
        if (strcmp(arg, "--filter") == 0)
        {
            if (i + 1 >= argc)
            {
                diag_fatal(
                    DIAG_BUILD,
                    "expected filter substring after '--filter'"
                );
            }
            plan.test_filter = argv[++i];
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
        if (strcmp(arg, "--check") == 0)
        {
            plan.fmt_check = true;
            continue;
        }
        if (strcmp(arg, "--stdin") == 0)
        {
            plan.fmt_stdin = true;
            continue;
        }
        if (strncmp(arg, "--target=", 9) == 0)
        {
            plan.target_triple = arg + 9;
            continue;
        }
        if (strcmp(arg, "--target") == 0)
        {
            if (i + 1 >= argc)
            {
                diag_fatal(
                    DIAG_BUILD,
                    "expected target triple after '--target'"
                );
            }
            plan.target_triple = argv[++i];
            continue;
        }
        if (strncmp(arg, "--sysroot=", 10) == 0)
        {
            plan.target_sysroot = arg + 10;
            continue;
        }
        if (strcmp(arg, "--sysroot") == 0)
        {
            if (i + 1 >= argc)
            {
                diag_fatal(
                    DIAG_BUILD,
                    "expected directory path after '--sysroot'"
                );
            }
            plan.target_sysroot = argv[++i];
            continue;
        }
        if (strcmp(arg, "--no-build-script") == 0)
        {
            plan.no_build_script = true;
            continue;
        }
        if (strncmp(arg, "--package=", 10) == 0)
        {
            plan.target_package = arg + 10;
            continue;
        }
        if (strcmp(arg, "-p") == 0 || strcmp(arg, "--package") == 0)
        {
            if (i + 1 >= argc)
            {
                diag_fatal(DIAG_BUILD, "expected package name after '%s'", arg);
            }
            plan.target_package = argv[++i];
            continue;
        }
        if (strncmp(arg, "--bin=", 6) == 0)
        {
            plan.target_bin = arg + 6;
            continue;
        }
        if (strcmp(arg, "--bin") == 0)
        {
            if (plan.cmd == CMD_INIT || plan.cmd == CMD_NEW)
            {
                plan.init_lib = false;
            }
            else
            {
                if (i + 1 >= argc)
                {
                    diag_fatal(
                        DIAG_BUILD,
                        "expected target name after '--bin'"
                    );
                }
                plan.target_bin = argv[++i];
            }
            continue;
        }
        if (strncmp(arg, "--example=", 10) == 0)
        {
            plan.target_example = arg + 10;
            continue;
        }
        if (strcmp(arg, "--example") == 0)
        {
            if (i + 1 >= argc)
            {
                diag_fatal(
                    DIAG_BUILD,
                    "expected example name after '--example'"
                );
            }
            plan.target_example = argv[++i];
            continue;
        }
        if (strcmp(arg, "--lib") == 0)
        {
            plan.init_lib   = true;
            plan.target_lib = true;
            continue;
        }
        if (strcmp(arg, "--static") == 0)
        {
            plan.force_static = true;
            continue;
        }
        if (strcmp(arg, "--shared") == 0)
        {
            plan.force_shared = true;
            continue;
        }
        if (strcmp(arg, "--emit-header") == 0)
        {
            plan.emit_header = true;
            continue;
        }
        if (strncmp(arg, "--emit-header=", 14) == 0)
        {
            plan.emit_header     = true;
            plan.header_out_path = arg + 14;
            continue;
        }
        if (strcmp(arg, "--timings") == 0)
        {
            plan.timings = true;
            continue;
        }
        if (strcmp(arg, "-j") == 0 || strcmp(arg, "--jobs") == 0)
        {
            if (i + 1 >= argc)
            {
                diag_fatal(DIAG_BUILD, "expected job count after '%s'", arg);
            }
            const char *val = argv[++i];
            char       *end = nullptr;
            long        n   = strtol(val, &end, 10);
            if (end == val || *end != '\0' || n < 1 || n > 256)
            {
                diag_fatal(
                    DIAG_BUILD,
                    "invalid job count '%s' (expected integer 1..256)",
                    val
                );
            }
            plan.jobs = (u32)n;
            continue;
        }
        if (strncmp(arg, "--jobs=", 7) == 0 ||
            (arg[0] == '-' && arg[1] == 'j' && arg[2] != '\0'))
        {
            const char *val = (arg[1] == 'j') ? (arg + 2) : (arg + 7);
            char       *end = nullptr;
            long        n   = strtol(val, &end, 10);
            if (end == val || *end != '\0' || n < 1 || n > 256)
            {
                diag_fatal(
                    DIAG_BUILD,
                    "invalid job count '%s' (expected integer 1..256)",
                    val
                );
            }
            plan.jobs = (u32)n;
            continue;
        }
        if (strcmp(arg, "--force") == 0)
        {
            plan.init_force = true;
            continue;
        }
        if (strcmp(arg, "--name") == 0)
        {
            if (i + 1 >= argc)
            {
                diag_fatal(DIAG_BUILD, "expected project name after '--name'");
            }
            plan.init_name = argv[++i];
            continue;
        }
        if (strcmp(arg, "--path") == 0)
        {
            if (i + 1 >= argc)
            {
                diag_fatal(
                    DIAG_BUILD,
                    "expected directory path after '--path'"
                );
            }
            plan.pkg_path = argv[++i];
            continue;
        }
        if (strcmp(arg, "--workspace") == 0)
        {
            plan.pkg_workspace = true;
            continue;
        }
        if (strcmp(arg, "--git") == 0)
        {
            if (i + 1 >= argc)
            {
                diag_fatal(DIAG_BUILD, "expected repository URL after '--git'");
            }
            plan.pkg_git = argv[++i];
            continue;
        }
        if (strcmp(arg, "--tag") == 0)
        {
            if (i + 1 >= argc)
            {
                diag_fatal(DIAG_BUILD, "expected tag name after '--tag'");
            }
            plan.pkg_tag = argv[++i];
            continue;
        }
        if (strcmp(arg, "--branch") == 0)
        {
            if (i + 1 >= argc)
            {
                diag_fatal(DIAG_BUILD, "expected branch name after '--branch'");
            }
            plan.pkg_branch = argv[++i];
            continue;
        }
        if (strcmp(arg, "--rev") == 0)
        {
            if (i + 1 >= argc)
            {
                diag_fatal(DIAG_BUILD, "expected commit hash after '--rev'");
            }
            plan.pkg_rev = argv[++i];
            continue;
        }
        if (strcmp(arg, "--offline") == 0)
        {
            plan.offline = true;
            continue;
        }
        if (strcmp(arg, "--json") == 0)
        {
            plan.json = true;
            continue;
        }
        if (strcmp(arg, "--symbols") == 0 && plan.cmd == CMD_INSPECT)
        {
            plan.inspect_symbols = true;
            continue;
        }
        if (strcmp(arg, "--plain") == 0)
        {
            plan.plain = true;
            continue;
        }
        if (strcmp(arg, "--private") == 0)
        {
            plan.doc_private = true;
            continue;
        }
        if (strcmp(arg, "--md") == 0)
        {
            plan.doc_md = true;
            continue;
        }
        if (strcmp(arg, "--html") == 0)
        {
            plan.doc_html = true;
            continue;
        }
        if (strcmp(arg, "--symbol") == 0)
        {
            if (i + 1 >= argc)
            {
                diag_fatal(DIAG_BUILD, "expected symbol name after '--symbol'");
            }
            plan.doc_symbol = argv[++i];
            continue;
        }
        if (strncmp(arg, "--symbol=", 9) == 0)
        {
            plan.doc_symbol = arg + 9;
            continue;
        }
        if (strcmp(arg, "--open") == 0)
        {
            plan.doc_open = true;
            continue;
        }
        if (strcmp(arg, "--no-readme") == 0)
        {
            plan.doc_no_readme = true;
            continue;
        }
        if (strcmp(arg, "--exclude") == 0)
        {
            if (i + 1 >= argc)
            {
                diag_fatal(DIAG_BUILD, "expected pattern after '--exclude'");
            }
            if (plan.doc_exclude_count < 16)
            {
                plan.doc_excludes[plan.doc_exclude_count++] = argv[++i];
            }
            else
            {
                i++;
            }
            continue;
        }
        if (strncmp(arg, "--exclude=", 10) == 0)
        {
            if (plan.doc_exclude_count < 16)
            {
                plan.doc_excludes[plan.doc_exclude_count++] = arg + 10;
            }
            continue;
        }

        if (strcmp(arg, "--c11") == 0)
        {
            plan.c_std = "c11";
            continue;
        }
        if (strcmp(arg, "--c23") == 0)
        {
            plan.c_std = "c23";
            continue;
        }
        if (strcmp(arg, "--modern") == 0)
        {
            plan.fmt_style     = FMT_MODERN;
            plan.fmt_style_set = true;
            continue;
        }
        if (strcmp(arg, "--classic") == 0)
        {
            plan.fmt_style     = FMT_CLASSIC;
            plan.fmt_style_set = true;
            continue;
        }
        if (strncmp(arg, "--style=", 8) == 0 || strcmp(arg, "--style") == 0)
        {
            const char *val = nullptr;
            if (strncmp(arg, "--style=", 8) == 0)
            {
                val = arg + 8;
            }
            else
            {
                if (i + 1 >= argc)
                {
                    diag_fatal(
                        DIAG_BUILD,
                        "expected 'modern' or 'classic' after '--style'"
                    );
                }
                val = argv[++i];
            }

            if (strcmp(val, "modern") == 0)
            {
                plan.fmt_style     = FMT_MODERN;
                plan.fmt_style_set = true;
            }
            else if (strcmp(val, "classic") == 0)
            {
                plan.fmt_style     = FMT_CLASSIC;
                plan.fmt_style_set = true;
            }
            else
            {
                diag_fatal(
                    DIAG_BUILD,
                    "unknown fmt style '%s' (expected 'modern' or 'classic')",
                    val
                );
            }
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

        if (plan.cmd == CMD_PKG)
        {
            if (plan.pkg_name == nullptr)
            {
                plan.pkg_name = arg;
                continue;
            }
            diag_fatal(
                DIAG_BUILD,
                "unexpected extra argument '%s' for 'tinoc pkg'",
                arg
            );
        }
        if (plan.cmd == CMD_TARGET)
        {
            if (plan.target_arg == nullptr)
            {
                plan.target_arg = arg;
                continue;
            }
            diag_fatal(
                DIAG_BUILD,
                "unexpected extra argument '%s' for 'tinoc target'",
                arg
            );
        }
        if (plan.cmd == CMD_GUIDE)
        {
            if (plan.guide_arg_count < 16)
            {
                plan.guide_args[plan.guide_arg_count++] = arg;
                continue;
            }
            diag_fatal(DIAG_BUILD, "too many arguments for 'tinoc guide'");
        }
        if (plan.cmd == CMD_EXPLAIN)
        {
            if (plan.explain_code == nullptr)
            {
                plan.explain_code = arg;
                continue;
            }
            diag_fatal(DIAG_BUILD, "too many arguments for 'tinoc explain'");
        }
        if (plan.cmd == CMD_INSPECT)
        {
            if (plan.inspect_target == nullptr)
            {
                plan.inspect_target = arg;
                continue;
            }
            diag_fatal(DIAG_BUILD, "too many arguments for 'tinoc inspect'");
        }
        if (plan.cmd == CMD_DOC)
        {
            if (plan.doc_arg_count < 16)
            {
                plan.doc_args[plan.doc_arg_count++] = arg;
                continue;
            }
            diag_fatal(DIAG_BUILD, "too many arguments for 'tinoc doc'");
        }
        if (plan.cmd == CMD_FMT)
        {
            fmt_paths_push(arg);
            if (plan.fmt_path_count < 256)
            {
                plan.fmt_paths[plan.fmt_path_count] = arg;
            }
            plan.fmt_path_count++;
            continue;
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
    double link_ms;
    u32    units_total;
    u32    units_compiled;
    u32    units_cached;
    u32    jobs_used;
    bool   modular;
    bool   cache_hit;
} StageTimes;

static TinocReadOverlayFn g_read_overlay_fn = nullptr;
static void              *g_read_overlay_ud = nullptr;

void tinoc_set_read_overlay(TinocReadOverlayFn fn, void *userdata)
{
    g_read_overlay_fn = fn;
    g_read_overlay_ud = userdata;
}

const char *tinoc_resolve_std_path(Arena *arena, const BuildPlan *plan)
{
    if (plan != nullptr && plan->std_path != nullptr &&
        plan->std_path[0] != '\0')
    {
        return plan->std_path;
    }
    const char *env_std = getenv("TINOC_STD");
    if (env_std != nullptr && env_std[0] != '\0')
    {
        return env_std;
    }

    const char *home = getenv("HOME");
    if (home == nullptr || home[0] == '\0')
    {
        home = getenv("USERPROFILE");
    }
    if (home != nullptr && home[0] != '\0')
    {
        StrBuilder sb = sb_init(arena);
        sb_append_fmt(&sb, "%s/.tinoc/std", home);
        const char *candidate = sb_to_cstr(&sb, arena);
        if (dir_exists(candidate))
        {
            return candidate;
        }
    }

    if (plan != nullptr && plan->workspace_root != nullptr &&
        plan->workspace_root[0] != '\0')
    {
        StrBuilder sb = sb_init(arena);
        sb_append_fmt(&sb, "%s/std", plan->workspace_root);
        const char *ws_std = sb_to_cstr(&sb, arena);
        if (dir_exists(ws_std))
        {
            return ws_std;
        }
    }

    return nullptr;
}

static const char *resolve_std_path(Arena *arena, const BuildPlan *plan)
{
    return tinoc_resolve_std_path(arena, plan);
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

// If `file_path` lives inside a local `std/` tree (a directory named `std`
// containing both `mod.tnc` and `mem.tnc`), return that `std` directory path.
// This prevents duplicate-module type mismatches when running `tinoc test`
// directly on files inside a repo's `std/` while another `~/.tinoc/std`
// installation exists.
static const char *find_enclosing_std_root(Arena *arena, const char *file_path)
{
    if (file_path == nullptr || file_path[0] == '\0')
    {
        return nullptr;
    }

    char resolved[PATH_MAX] = {};
    char dir[PATH_MAX]      = {};
    if (realpath(file_path, resolved) != nullptr)
    {
        dir_of_path(resolved, dir, sizeof(dir));
    }
    else
    {
        dir_of_path(file_path, dir, sizeof(dir));
    }

    for (usize depth = 0; depth < 32; depth++)
    {
        const char *slash = strrchr(dir, '/');
        const char *base  = slash != nullptr ? slash + 1 : dir;
        if (strcmp(base, "std") == 0)
        {
            char mod_p[PATH_MAX] = {};
            char mem_p[PATH_MAX] = {};
            if (path_fmt_checked(mod_p, sizeof(mod_p), "%s/mod.tnc", dir) &&
                path_fmt_checked(mem_p, sizeof(mem_p), "%s/mem.tnc", dir) &&
                file_exists(mod_p) && file_exists(mem_p))
            {
                return arena_push_cstr(arena, str_from_cstr(dir));
            }
        }
        if (slash == nullptr || slash == dir)
        {
            break;
        }
        dir[slash - dir] = '\0';
    }
    return nullptr;
}

// === persistent module lex & canonical-path cache (LSP) ===

constexpr usize MOD_CACHE_MAX_ENTRIES = 4096;
constexpr usize MOD_CACHE_MAX_BYTES   = (usize)64 * 1024 * 1024;

typedef struct
{
    char  *canon_path;
    Arena  arena;
    char  *source;
    usize  source_len;
    usize  mem_bytes;
    u64    last_used;
    u64    content_hash;
    time_t mtime_sec;
    long   mtime_nsec;
    off_t  file_size;
    bool   from_overlay;
    Token *tokens;
} CachedModule;

typedef struct
{
    bool        enabled;
    StrMap      files;       // heap-backed: canon_path -> CachedModule*
    StrMap      canon_paths; // heap-backed: raw_path -> heap char* canon_path
    usize       total_bytes;
    u64         access_tick;
    u64         pin_epoch;
    Arena       pending_arena;
    const char *pending_source;
    bool        has_pending;
} ModuleCache;

static ModuleCache         g_mod_cache   = {};
static const volatile int *g_cancel_flag = nullptr;

void tinoc_set_cancel_flag(const volatile int *flag)
{
    g_cancel_flag = flag;
}

bool tinoc_is_cancelled(void)
{
    return g_cancel_flag != nullptr && *g_cancel_flag != 0;
}

static usize mod_cache_arena_bytes(const Arena *a)
{
    if (a == nullptr)
    {
        return 0;
    }
    if (!a->owning)
    {
        return a->inline_chunk.cap;
    }
    usize total = 0;
    for (const ArenaChunk *c = a->first; c != nullptr; c = c->next)
    {
        total += sizeof(ArenaChunk) + c->cap;
    }
    return total;
}

static void mod_cache_discard_pending(void)
{
    if (g_mod_cache.has_pending)
    {
        if (g_mod_cache.pending_source != nullptr)
        {
            diag_unregister_source(g_mod_cache.pending_source);
            g_mod_cache.pending_source = nullptr;
        }
        arena_destroy(&g_mod_cache.pending_arena);
        g_mod_cache.has_pending = false;
    }
}

static void cached_module_free(CachedModule *cm)
{
    if (cm == nullptr)
    {
        return;
    }
    if (cm->source != nullptr)
    {
        diag_unregister_source(cm->source);
    }
    arena_destroy(&cm->arena);
    free(cm->canon_path);
    free(cm);
}

void tinoc_module_cache_enable(bool enabled)
{
    g_mod_cache.enabled = enabled;
    if (!enabled)
    {
        tinoc_module_cache_clear();
    }
}

void tinoc_module_cache_clear(void)
{
    mod_cache_discard_pending();

    for (usize i = 0; i < g_mod_cache.files.cap; i++)
    {
        if (g_mod_cache.files.slots[i].occupied)
        {
            CachedModule *cm =
                (CachedModule *)(uptr)g_mod_cache.files.slots[i].val;
            cached_module_free(cm);
        }
    }
    strmap_free(&g_mod_cache.files);

    for (usize i = 0; i < g_mod_cache.canon_paths.cap; i++)
    {
        if (g_mod_cache.canon_paths.slots[i].occupied)
        {
            free((void *)(uptr)g_mod_cache.canon_paths.slots[i].key.ptr);
            free((void *)(uptr)g_mod_cache.canon_paths.slots[i].val);
        }
    }
    strmap_free(&g_mod_cache.canon_paths);
    g_mod_cache.total_bytes = 0;
    g_mod_cache.access_tick = 0;
    g_mod_cache.pin_epoch   = 0;
}

static void mod_cache_account_remove(const CachedModule *cm)
{
    if (cm == nullptr)
    {
        return;
    }
    if (g_mod_cache.total_bytes >= cm->mem_bytes)
    {
        g_mod_cache.total_bytes -= cm->mem_bytes;
    }
    else
    {
        g_mod_cache.total_bytes = 0;
    }
}

static bool mod_cache_evict_lru_for(usize needed_bytes)
{
    if (needed_bytes > MOD_CACHE_MAX_BYTES)
    {
        return false;
    }

    while (g_mod_cache.files.len > 0 &&
           (g_mod_cache.files.len >= MOD_CACHE_MAX_ENTRIES ||
            g_mod_cache.total_bytes > MOD_CACHE_MAX_BYTES - needed_bytes))
    {
        CachedModule *victim     = nullptr;
        Str           victim_key = STR_EMPTY;
        for (usize i = 0; i < g_mod_cache.files.cap; i++)
        {
            if (!g_mod_cache.files.slots[i].occupied)
            {
                continue;
            }
            CachedModule *cm =
                (CachedModule *)(uptr)g_mod_cache.files.slots[i].val;
            if (cm == nullptr)
            {
                continue;
            }
            if (g_mod_cache.pin_epoch != 0 &&
                cm->last_used > g_mod_cache.pin_epoch)
            {
                continue;
            }
            if (victim == nullptr || cm->last_used < victim->last_used)
            {
                victim     = cm;
                victim_key = g_mod_cache.files.slots[i].key;
            }
        }
        if (victim == nullptr)
        {
            break;
        }
        (void)strmap_remove(&g_mod_cache.files, victim_key);
        mod_cache_account_remove(victim);
        cached_module_free(victim);
    }

    return g_mod_cache.files.len < MOD_CACHE_MAX_ENTRIES &&
           g_mod_cache.total_bytes <= MOD_CACHE_MAX_BYTES - needed_bytes;
}

static const char *export_hash_skip_ws_comments(const char *p)
{
    for (;;)
    {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' ||
               *p == '\v' || *p == '\f')
        {
            p++;
        }
        if (p[0] == '/' && p[1] == '/')
        {
            p += 2;
            while (*p != '\0' && *p != '\n')
            {
                p++;
            }
            continue;
        }
        if (p[0] == '/' && p[1] == '*')
        {
            p += 2;
            u32 depth = 1;
            while (*p != '\0' && depth > 0)
            {
                if (p[0] == '/' && p[1] == '*')
                {
                    depth++;
                    p += 2;
                }
                else if (p[0] == '*' && p[1] == '/')
                {
                    depth--;
                    p += 2;
                }
                else
                {
                    p++;
                }
            }
            continue;
        }
        return p;
    }
}

static const char *export_hash_next_tok(const char *p, usize *out_len)
{
    p = export_hash_skip_ws_comments(p);
    if (*p == '\0')
    {
        *out_len = 0;
        return p;
    }

    const char   *start = p;
    unsigned char ch    = (unsigned char)*p;

    if (ch == '"' || ch == '\'')
    {
        char quote = *p++;
        while (*p != '\0' && *p != quote)
        {
            if (*p == '\\' && p[1] != '\0')
            {
                p += 2;
            }
            else
            {
                p++;
            }
        }
        if (*p == quote)
        {
            p++;
        }
        *out_len = (usize)(p - start);
        return start;
    }

    if (ch == '`')
    {
        p++;
        while (*p != '\0' && *p != '`')
        {
            p++;
        }
        if (*p == '`')
        {
            p++;
        }
        *out_len = (usize)(p - start);
        return start;
    }

    if (isalpha(ch) || ch == '_' || ch == '$')
    {
        p++;
        while (isalnum((unsigned char)*p) || *p == '_')
        {
            p++;
        }
        *out_len = (usize)(p - start);
        return start;
    }

    if (isdigit(ch))
    {
        p++;
        while (isalnum((unsigned char)*p) || *p == '_' || *p == '.')
        {
            p++;
        }
        *out_len = (usize)(p - start);
        return start;
    }

    // Punctuator
    p++;
    *out_len = 1;
    return start;
}

static bool export_tok_eq(const char *tok, usize len, const char *lit)
{
    usize lit_len = strlen(lit);
    return len == lit_len && memcmp(tok, lit, len) == 0;
}

u64 tinoc_compute_export_hash(const char *source)
{
    if (source == nullptr)
    {
        return 0;
    }

    u64         h           = fnv1a_init();
    const char *p           = source;
    u32         brace_depth = 0;
    bool        in_proc_sig = false;

    for (;;)
    {
        usize       len = 0;
        const char *tok = export_hash_next_tok(p, &len);
        if (len == 0)
        {
            break;
        }
        p = tok + len;

        if (brace_depth == 0)
        {
            if (export_tok_eq(tok, len, "proc"))
            {
                in_proc_sig = true;
            }
            else if ((len == 1 && tok[0] == ';') ||
                     export_tok_eq(tok, len, "struct") ||
                     export_tok_eq(tok, len, "enum") ||
                     export_tok_eq(tok, len, "union") ||
                     export_tok_eq(tok, len, "extern") ||
                     export_tok_eq(tok, len, "import") ||
                     export_tok_eq(tok, len, "pub"))
            {
                in_proc_sig = false;
            }
            else if (len == 1 && tok[0] == '{')
            {
                if (in_proc_sig)
                {
                    // Skip procedure body `{ ... }` completely
                    u32 body_depth = 1;
                    while (body_depth > 0)
                    {
                        usize       blen = 0;
                        const char *btok = export_hash_next_tok(p, &blen);
                        if (blen == 0)
                        {
                            break;
                        }
                        p = btok + blen;
                        if (blen == 1 && btok[0] == '{')
                        {
                            body_depth++;
                        }
                        else if (blen == 1 && btok[0] == '}')
                        {
                            body_depth--;
                        }
                    }
                    in_proc_sig = false;
                    // Feed a body-placeholder sentinel so signature boundary is
                    // preserved without hashing body contents.
                    const char sentinel = ';';
                    h                   = fnv1a_update(h, &sentinel, 1);
                    continue;
                }
                brace_depth = 1;
            }
        }
        else
        {
            if (len == 1 && tok[0] == '{')
            {
                brace_depth++;
            }
            else if (len == 1 && tok[0] == '}')
            {
                brace_depth--;
            }
        }

        h                  = fnv1a_update(h, tok, len);
        const char tok_sep = '\x1f';
        h                  = fnv1a_update(h, &tok_sep, 1);
    }

    return h != 0 ? h : 1;
}

static void mod_cache_invalidate_canon_paths(const char *path, const char *real)
{
    if (g_mod_cache.canon_paths.len == 0)
    {
        return;
    }

    usize  cap     = g_mod_cache.canon_paths.cap;
    Str   *rm_keys = (Str *)malloc(cap * sizeof(Str));
    void **rm_vals = (void **)malloc(cap * sizeof(void *));
    if (rm_keys == nullptr || rm_vals == nullptr)
    {
        free(rm_keys);
        free((void *)rm_vals);
        return;
    }

    usize rm_count = 0;
    for (usize i = 0; i < cap; i++)
    {
        if (!g_mod_cache.canon_paths.slots[i].occupied)
        {
            continue;
        }
        Str         k = g_mod_cache.canon_paths.slots[i].key;
        const char *v =
            (const char *)(uptr)g_mod_cache.canon_paths.slots[i].val;
        bool match =
            str_eq_cstr(k, path) || (v != nullptr && strcmp(v, path) == 0) ||
            (real != nullptr &&
             (str_eq_cstr(k, real) || (v != nullptr && strcmp(v, real) == 0)));
        if (match)
        {
            rm_keys[rm_count] = k;
            rm_vals[rm_count] = (void *)(uptr)v;
            rm_count++;
        }
    }

    for (usize i = 0; i < rm_count; i++)
    {
        void *kptr = (void *)(uptr)rm_keys[i].ptr;
        (void)strmap_remove(&g_mod_cache.canon_paths, rm_keys[i]);
        free(kptr);
        free(rm_vals[i]);
    }
    free(rm_keys);
    free((void *)rm_vals);
}

void tinoc_module_cache_invalidate(const char *path)
{
    if (path == nullptr ||
        (g_mod_cache.files.len == 0 && g_mod_cache.canon_paths.len == 0))
    {
        return;
    }

    char *real = realpath(path, nullptr);
    mod_cache_invalidate_canon_paths(path, real);

    Str           key = str_from_cstr(path);
    CachedModule *cm  = (CachedModule *)strmap_get_ptr(&g_mod_cache.files, key);
    if (cm != nullptr)
    {
        (void)strmap_remove(&g_mod_cache.files, key);
        mod_cache_account_remove(cm);
        cached_module_free(cm);
    }

    if (real != nullptr)
    {
        Str rkey = str_from_cstr(real);
        cm       = (CachedModule *)strmap_get_ptr(&g_mod_cache.files, rkey);
        if (cm != nullptr)
        {
            (void)strmap_remove(&g_mod_cache.files, rkey);
            mod_cache_account_remove(cm);
            cached_module_free(cm);
        }
        free(real);
    }
}

static Str canonical_module_key(Arena *arena, const char *path)
{
    if (g_mod_cache.enabled)
    {
        Str         raw_key = str_from_cstr(path);
        const char *hit =
            (const char *)strmap_get_ptr(&g_mod_cache.canon_paths, raw_key);
        if (hit != nullptr)
        {
            return arena_push_str(arena, str_from_cstr(hit));
        }
    }

    char *real = realpath(path, nullptr);
    if (real != nullptr)
    {
        Str key = arena_push_str(arena, str_from_cstr(real));
        if (g_mod_cache.enabled &&
            g_mod_cache.canon_paths.len < MOD_CACHE_MAX_ENTRIES * 2)
        {
            usize plen = strlen(path);
            usize rlen = strlen(real);
            char *kbuf = (char *)malloc(plen + 1);
            char *vbuf = (char *)malloc(rlen + 1);
            if (kbuf != nullptr && vbuf != nullptr)
            {
                memcpy(kbuf, path, plen + 1);
                memcpy(vbuf, real, rlen + 1);
                if (!strmap_put_ptr(
                        &g_mod_cache.canon_paths,
                        (Str){ .ptr = kbuf, .len = plen },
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
        free(real);
        return key;
    }
    return arena_push_str(arena, str_from_cstr(path));
}

static bool try_module_file_candidates(
    Arena *arena,
    Str    base_no_ext,
    char  *out,
    usize  out_cap
)
{
    StrBuilder c1 = sb_init(arena);
    sb_append_str(&c1, base_no_ext);
    sb_append_cstr(&c1, ".tnc");
    if (file_exists(sb_as_cstr(&c1)) ||
        (g_read_overlay_fn != nullptr &&
         g_read_overlay_fn(sb_as_cstr(&c1), g_read_overlay_ud) != nullptr))
    {
        return path_fmt_checked(out, out_cap, "%s", sb_as_cstr(&c1));
    }

    StrBuilder c2 = sb_init(arena);
    sb_append_str(&c2, base_no_ext);
    sb_append_cstr(&c2, "/mod.tnc");
    if (file_exists(sb_as_cstr(&c2)) ||
        (g_read_overlay_fn != nullptr &&
         g_read_overlay_fn(sb_as_cstr(&c2), g_read_overlay_ud) != nullptr))
    {
        return path_fmt_checked(out, out_cap, "%s", sb_as_cstr(&c2));
    }

    (void)path_fmt_checked(out, out_cap, "%s", sb_as_cstr(&c1));
    return false;
}

static bool try_dep_root_resolution(
    Arena         *arena,
    const char    *config_root,
    const TnccDep *dep,
    char          *out_dir,
    usize          out_cap
)
{
    if (!is_valid_dep_name(dep->name))
    {
        return false;
    }

    if (dep->path.len > 0)
    {
        if (dep->path.ptr[0] == '/')
        {
            return path_fmt_checked(
                out_dir,
                out_cap,
                STR_FMT,
                STR_ARG(dep->path)
            );
        }
        return path_fmt_checked(
            out_dir,
            out_cap,
            "%s/" STR_FMT,
            config_root != nullptr ? config_root : ".",
            STR_ARG(dep->path)
        );
    }

    if (dep->git.len > 0)
    {
        const char *croot = config_root != nullptr ? config_root : ".";
        if (path_fmt_checked(
                out_dir,
                out_cap,
                "%s/vendor/" STR_FMT,
                croot,
                STR_ARG(dep->name)
            ) &&
            dir_exists(out_dir))
        {
            return true;
        }
        if (config_root != nullptr)
        {
            char parent[PATH_MAX] = {};
            dir_of_path(config_root, parent, sizeof(parent));
            TinocConfig ws_cfg = {};
            if (tncc_discover_and_load(arena, parent, &ws_cfg) &&
                ws_cfg.kind == TNCC_KIND_WORKSPACE &&
                path_fmt_checked(
                    out_dir,
                    out_cap,
                    STR_FMT "/vendor/" STR_FMT,
                    STR_ARG(ws_cfg.root_dir),
                    STR_ARG(dep->name)
                ) &&
                dir_exists(out_dir))
            {
                return true;
            }
        }
        if (!path_fmt_checked(
                out_dir,
                out_cap,
                "%s/.tinoc/pkgs/" STR_FMT,
                croot,
                STR_ARG(dep->name)
            ))
        {
            return false;
        }
        return dir_exists(out_dir);
    }

    if (dep->workspace && config_root != nullptr)
    {
        // Walk up from parent of config_root looking for a workspace manifest
        char parent[PATH_MAX] = {};
        dir_of_path(config_root, parent, sizeof(parent));
        TinocConfig ws_cfg = {};
        if (tncc_discover_and_load(arena, parent, &ws_cfg) &&
            ws_cfg.kind == TNCC_KIND_WORKSPACE)
        {
            for (usize i = 0; i < ws_cfg.workspace_members.len; i++)
            {
                Str  m              = ws_cfg.workspace_members.items[i];
                char mdir[PATH_MAX] = {};
                char mcfg[PATH_MAX] = {};
                if (!path_fmt_checked(
                        mdir,
                        sizeof(mdir),
                        STR_FMT "/" STR_FMT,
                        STR_ARG(ws_cfg.root_dir),
                        STR_ARG(m)
                    ) ||
                    !path_fmt_checked(
                        mcfg,
                        sizeof(mcfg),
                        "%s/tinoc.tncc",
                        mdir
                    ))
                {
                    continue;
                }
                TinocConfig member_cfg = {};
                if (tncc_load_file(arena, mcfg, &member_cfg) &&
                    str_eq(member_cfg.name, dep->name))
                {
                    return path_fmt_checked(out_dir, out_cap, "%s", mdir);
                }
            }
        }
    }

    return false;
}

typedef struct
{
    Arena         *arena;
    const char    *project_root;
    const char    *workspace_root;
    const char    *config_root;
    const TnccDep *deps;
    const char    *std_path;
    StrMap         by_canon; // canon_path -> Module*
    StrMap         state;    // canon_path -> (void*)1 loading, (void*)2 loaded
    StrMap         dep_pkg_ids; // canon dep_root -> (void*)(uintptr_t)PackageId
    u32            next_pkg_id; // starts at PKG_DEP_BASE (2)
    const char   **stack_paths; // active loading stack (for full cycle chains)
    Str           *stack_keys;
    usize          stack_len;
    usize          stack_cap;
    u32            next_id;
    Module        *head;
    Module        *tail;
    StageTimes    *times;
} ModuleLoader;

static Str canonical_module_key(Arena *arena, const char *path);

static PackageId alloc_dep_pkg_id(ModuleLoader *ldr, const char *dep_root)
{
    Str   key = canonical_module_key(ldr->arena, dep_root);
    void *val = strmap_get_ptr(&ldr->dep_pkg_ids, key);
    if (val != nullptr)
    {
        return (PackageId)(uptr)val;
    }
    PackageId id = ldr->next_pkg_id++;
    (void)strmap_put_ptr(&ldr->dep_pkg_ids, key, (void *)(uptr)id);
    return id;
}

static const char *short_cycle_label(const char *path)
{
    if (path == nullptr)
    {
        return "<unknown>";
    }
    const char *slash = strrchr(path, '/');
    return (slash != nullptr && slash[1] != '\0') ? slash + 1 : path;
}

static void resolve_import_target(
    ModuleLoader     *ldr,
    const char       *cur_dir,
    PackageId         importer_pkg,
    const char       *importer_pkg_root,
    const ImportDecl *imp,
    char             *out,
    usize             out_cap,
    PackageId        *out_pkg,
    const char      **out_pkg_root
)
{
    Arena         *arena          = ldr->arena;
    const char    *project_root   = ldr->project_root;
    const char    *workspace_root = ldr->workspace_root;
    const char    *config_root    = ldr->config_root;
    const TnccDep *deps           = ldr->deps;
    const char    *std_path       = ldr->std_path;

    // 0. Package-root import: `import pkg;` or `import pkg.foo.bar;`
    if (imp->rel_depth == 0 && (str_eq_cstr(imp->path, "pkg") ||
                                str_starts_with(imp->path, STR_LIT("pkg."))))
    {
        *out_pkg      = importer_pkg;
        *out_pkg_root = importer_pkg_root;
        const char *root =
            (importer_pkg_root != nullptr && importer_pkg_root[0] != '\0')
                ? importer_pkg_root
                : project_root;
        if (str_eq_cstr(imp->path, "pkg"))
        {
            StrBuilder c1 = sb_init(arena);
            sb_append_fmt(&c1, "%s/mod.tnc", root);
            if (file_exists(sb_as_cstr(&c1)))
            {
                (void)snprintf(out, out_cap, "%s", sb_as_cstr(&c1));
                return;
            }
            StrBuilder c2 = sb_init(arena);
            sb_append_fmt(&c2, "%s/src/mod.tnc", root);
            if (file_exists(sb_as_cstr(&c2)))
            {
                (void)snprintf(out, out_cap, "%s", sb_as_cstr(&c2));
                return;
            }
            // Fall through if a literal local `pkg.tnc` or `pkg/mod.tnc` exists
            StrBuilder loc = sb_init(arena);
            sb_append_fmt(&loc, "%s/pkg", cur_dir);
            if (try_module_file_candidates(
                    arena,
                    sb_as_str(&loc),
                    out,
                    out_cap
                ))
            {
                return;
            }
            (void)snprintf(out, out_cap, "%s/mod.tnc", root);
            return;
        }

        Str        sub = str_drop(imp->path, 4); // strip "pkg."
        StrBuilder sb  = sb_init(arena);
        sb_append_cstr(&sb, root);
        sb_append_char(&sb, '/');
        for (usize i = 0; i < sub.len; i++)
        {
            sb_append_char(&sb, (char)(sub.ptr[i] == '.' ? '/' : sub.ptr[i]));
        }
        if (try_module_file_candidates(arena, sb_as_str(&sb), out, out_cap))
        {
            return;
        }
        StrBuilder sb2 = sb_init(arena);
        sb_append_cstr(&sb2, root);
        sb_append_cstr(&sb2, "/src/");
        for (usize i = 0; i < sub.len; i++)
        {
            sb_append_char(&sb2, (char)(sub.ptr[i] == '.' ? '/' : sub.ptr[i]));
        }
        if (try_module_file_candidates(arena, sb_as_str(&sb2), out, out_cap))
        {
            return;
        }
        // Backwards-compatible fallback: literal local `pkg/<sub...>` folder
        StrBuilder loc = sb_init(arena);
        sb_append_fmt(&loc, "%s/pkg/", cur_dir);
        for (usize i = 0; i < sub.len; i++)
        {
            sb_append_char(&loc, (char)(sub.ptr[i] == '.' ? '/' : sub.ptr[i]));
        }
        if (try_module_file_candidates(arena, sb_as_str(&loc), out, out_cap))
        {
            return;
        }
        // Keep primary candidate path in `out` for clear missing-file diag
        (void)try_module_file_candidates(arena, sb_as_str(&sb), out, out_cap);
        return;
    }

    // 1. Standard library import: `import std;` or `import std.xxx;`
    if (imp->rel_depth == 0 && (str_eq_cstr(imp->path, "std") ||
                                str_starts_with(imp->path, STR_LIT("std."))))
    {
        if (std_path == nullptr || std_path[0] == '\0')
        {
            Diag d = {
                .stage       = DIAG_BUILD,
                .primary     = imp->span,
                .primary_msg = "standard library path not configured for "
                               "'std' import",
                .help        = "pass '-std=<path>' or set TINOC_STD",
            };
            diag_emit(&d);
        }

        *out_pkg      = PKG_STD;
        *out_pkg_root = std_path;
        if (str_eq_cstr(imp->path, "std"))
        {
            StrBuilder c1 = sb_init(arena);
            sb_append_fmt(&c1, "%s/mod.tnc", std_path);
            if (file_exists(sb_as_cstr(&c1)))
            {
                (void)snprintf(out, out_cap, "%s", sb_as_cstr(&c1));
                return;
            }
            (void)snprintf(out, out_cap, "%s/std.tnc", std_path);
            return;
        }

        Str        sub = str_drop(imp->path, 4); // strip "std."
        StrBuilder sb  = sb_init(arena);
        sb_append_cstr(&sb, std_path);
        sb_append_char(&sb, '/');
        for (usize i = 0; i < sub.len; i++)
        {
            sb_append_char(&sb, (char)(sub.ptr[i] == '.' ? '/' : sub.ptr[i]));
        }
        (void)try_module_file_candidates(arena, sb_as_str(&sb), out, out_cap);
        return;
    }

    // 2. Relative import (`.` or `..`)
    if (imp->rel_depth > 0)
    {
        *out_pkg      = importer_pkg;
        StrBuilder sb = sb_init(arena);
        sb_append_cstr(&sb, cur_dir);
        sb_append_char(&sb, '/');
        for (u32 d = 1; d < imp->rel_depth; d++)
        {
            sb_append_cstr(&sb, "../");
        }
        for (usize i = 0; i < imp->path.len; i++)
        {
            sb_append_char(
                &sb,
                (char)(imp->path.ptr[i] == '.' ? '/' : imp->path.ptr[i])
            );
        }
        bool found =
            try_module_file_candidates(arena, sb_as_str(&sb), out, out_cap);
        if (importer_pkg >= PKG_DEP_BASE && importer_pkg_root != nullptr &&
            importer_pkg_root[0] != '\0')
        {
            char *real_root   = realpath(importer_pkg_root, nullptr);
            char *real_target = found ? realpath(out, nullptr) : nullptr;
            bool  escapes     = false;
            if (found && real_root != nullptr && real_target != nullptr)
            {
                usize rlen = strlen(real_root);
                if (strcmp(real_target, real_root) != 0 &&
                    !(rlen > 1 && strncmp(real_target, real_root, rlen) == 0 &&
                      real_target[rlen] == '/'))
                {
                    escapes = true;
                }
            }
            free(real_root);
            free(real_target);
            if (escapes)
            {
                Diag d = {
                    .stage       = DIAG_BUILD,
                    .primary     = imp->span,
                    .primary_msg = "relative import escapes dependency package "
                                   "root",
                    .help        = "keep relative imports within the "
                                   "dependency's directory tree",
                };
                diag_emit(&d);
            }
        }
        return;
    }

    // 2.5. Dependency import from `tinoc.tncc` (`import <dep>;` / `import
    // <dep>.sub;`) — supports both direct and transitive package dependencies.
    const TnccDep *eff_deps        = deps;
    const char    *eff_config_root = config_root;
    if (importer_pkg >= PKG_DEP_BASE && importer_pkg_root != nullptr &&
        importer_pkg_root[0] != '\0')
    {
        char dep_tncc[PATH_MAX] = {};
        if (path_fmt_checked(
                dep_tncc,
                sizeof(dep_tncc),
                "%s/tinoc.tncc",
                importer_pkg_root
            ) &&
            file_exists(dep_tncc))
        {
            TinocConfig dep_cfg = {};
            if (tncc_load_file(arena, dep_tncc, &dep_cfg) &&
                dep_cfg.deps != nullptr)
            {
                eff_deps        = dep_cfg.deps;
                eff_config_root = importer_pkg_root;
            }
        }
    }
    if (eff_deps != nullptr && imp->rel_depth == 0)
    {
        usize dot_pos = imp->path.len;
        for (usize i = 0; i < imp->path.len; i++)
        {
            if (imp->path.ptr[i] == '.')
            {
                dot_pos = i;
                break;
            }
        }
        Str head = str_from_parts(imp->path.ptr, dot_pos);
        Str tail = dot_pos < imp->path.len ? str_drop(imp->path, dot_pos + 1)
                                           : STR_EMPTY;

        for (const TnccDep *dep = eff_deps; dep != nullptr; dep = dep->next)
        {
            if (!str_eq(dep->name, head))
            {
                continue;
            }
            char dep_root[PATH_MAX] = {};
            if (!try_dep_root_resolution(
                    arena,
                    eff_config_root,
                    dep,
                    dep_root,
                    sizeof(dep_root)
                ))
            {
                char msg[160] = {};
                (void)snprintf(
                    msg,
                    sizeof(msg),
                    "dependency '" STR_FMT "' could not be resolved",
                    STR_ARG(dep->name)
                );
                Diag d = {
                    .stage       = DIAG_BUILD,
                    .primary     = imp->span,
                    .primary_msg = msg,
                    .help        = "check 'deps' in tinoc.tncc",
                };
                diag_emit(&d);
            }

            *out_pkg      = alloc_dep_pkg_id(ldr, dep_root);
            *out_pkg_root = arena_push_cstr(arena, str_from_cstr(dep_root));
            if (tail.len == 0)
            {
                StrBuilder c1 = sb_init(arena);
                sb_append_fmt(&c1, "%s/src/mod.tnc", dep_root);
                if (file_exists(sb_as_cstr(&c1)))
                {
                    (void)snprintf(out, out_cap, "%s", sb_as_cstr(&c1));
                    return;
                }
                StrBuilder c2 = sb_init(arena);
                sb_append_fmt(&c2, "%s/mod.tnc", dep_root);
                if (file_exists(sb_as_cstr(&c2)))
                {
                    (void)snprintf(out, out_cap, "%s", sb_as_cstr(&c2));
                    return;
                }
                StrBuilder c3 = sb_init(arena);
                sb_append_fmt(
                    &c3,
                    "%s/src/" STR_FMT ".tnc",
                    dep_root,
                    STR_ARG(head)
                );
                if (file_exists(sb_as_cstr(&c3)))
                {
                    (void)snprintf(out, out_cap, "%s", sb_as_cstr(&c3));
                    return;
                }
                (void)snprintf(
                    out,
                    out_cap,
                    "%s/" STR_FMT ".tnc",
                    dep_root,
                    STR_ARG(head)
                );
                return;
            }

            StrBuilder sb1 = sb_init(arena);
            sb_append_fmt(&sb1, "%s/src/", dep_root);
            for (usize i = 0; i < tail.len; i++)
            {
                sb_append_char(
                    &sb1,
                    (char)(tail.ptr[i] == '.' ? '/' : tail.ptr[i])
                );
            }
            if (try_module_file_candidates(
                    arena,
                    sb_as_str(&sb1),
                    out,
                    out_cap
                ))
            {
                return;
            }

            StrBuilder sb2 = sb_init(arena);
            sb_append_fmt(&sb2, "%s/", dep_root);
            for (usize i = 0; i < tail.len; i++)
            {
                sb_append_char(
                    &sb2,
                    (char)(tail.ptr[i] == '.' ? '/' : tail.ptr[i])
                );
            }
            (
                void
            )try_module_file_candidates(arena, sb_as_str(&sb2), out, out_cap);
            return;
        }
    }

    // 3. Project-root import (`import math.vec;`)
    *out_pkg      = importer_pkg;
    *out_pkg_root = importer_pkg_root;
    const char *base_root =
        (importer_pkg != PKG_USER && importer_pkg_root != nullptr &&
         importer_pkg_root[0] != '\0')
            ? importer_pkg_root
            : project_root;
    StrBuilder sb = sb_init(arena);
    sb_append_cstr(&sb, base_root);
    sb_append_char(&sb, '/');
    for (usize i = 0; i < imp->path.len; i++)
    {
        sb_append_char(
            &sb,
            (char)(imp->path.ptr[i] == '.' ? '/' : imp->path.ptr[i])
        );
    }
    if (try_module_file_candidates(arena, sb_as_str(&sb), out, out_cap))
    {
        return;
    }

    // Fallback to workspace root (and workspace_root/src) for nested files
    if (workspace_root != nullptr && workspace_root[0] != '\0' &&
        strcmp(workspace_root, project_root) != 0)
    {
        char fallback[PATH_MAX] = {};

        StrBuilder wb = sb_init(arena);
        sb_append_cstr(&wb, workspace_root);
        sb_append_char(&wb, '/');
        for (usize i = 0; i < imp->path.len; i++)
        {
            sb_append_char(
                &wb,
                (char)(imp->path.ptr[i] == '.' ? '/' : imp->path.ptr[i])
            );
        }
        if (try_module_file_candidates(
                arena,
                sb_as_str(&wb),
                fallback,
                sizeof(fallback)
            ))
        {
            (void)snprintf(out, out_cap, "%s", fallback);
            return;
        }

        StrBuilder wsb = sb_init(arena);
        sb_append_cstr(&wsb, workspace_root);
        sb_append_cstr(&wsb, "/src/");
        for (usize i = 0; i < imp->path.len; i++)
        {
            sb_append_char(
                &wsb,
                (char)(imp->path.ptr[i] == '.' ? '/' : imp->path.ptr[i])
            );
        }
        if (try_module_file_candidates(
                arena,
                sb_as_str(&wsb),
                fallback,
                sizeof(fallback)
            ))
        {
            (void)snprintf(out, out_cap, "%s", fallback);
            return;
        }
    }
}

static Token *load_or_lex_module_tokens(
    Arena       *ldr_arena,
    const char  *saved_path,
    Str          canon,
    const char  *path,
    const char  *inline_source,
    const char **out_src_text,
    double      *out_lex_ms
)
{
    const char *ov_text = inline_source;
    if (ov_text == nullptr && g_read_overlay_fn != nullptr)
    {
        ov_text = g_read_overlay_fn(saved_path, g_read_overlay_ud);
        if (ov_text == nullptr)
        {
            ov_text = g_read_overlay_fn(path, g_read_overlay_ud);
        }
    }

    if (g_mod_cache.enabled)
    {
        mod_cache_discard_pending();

        if (g_mod_cache.files.len >= MOD_CACHE_MAX_ENTRIES)
        {
            (void)mod_cache_evict_lru_for(0);
        }

        CachedModule *hit =
            (CachedModule *)strmap_get_ptr(&g_mod_cache.files, canon);

        if (ov_text != nullptr)
        {
            usize ov_len = strlen(ov_text);
            u64   ov_h   = fnv1a_update(fnv1a_init(), ov_text, ov_len);
            if (hit != nullptr && hit->from_overlay &&
                hit->source_len == ov_len && hit->content_hash == ov_h)
            {
                hit->last_used = ++g_mod_cache.access_tick;
                *out_src_text  = hit->source;
                *out_lex_ms    = 0.0;
                return hit->tokens;
            }

            if (ov_len <= MAX_READ_FILE_BYTES &&
                ov_len <= (USIZE_MAX_VAL - kb(16)) / 4)
            {
                g_mod_cache.pending_arena = arena_create(ov_len * 4 + kb(16));
                g_mod_cache.has_pending   = true;
                char *cached_src =
                    arena_strdup_mut(&g_mod_cache.pending_arena, ov_text);
                g_mod_cache.pending_source = cached_src;
                diag_set_source(saved_path, cached_src);

                usize  errs_before = diag_error_count_get();
                double t0          = now_ms();
                Token *tok  = lexme(&g_mod_cache.pending_arena, cached_src);
                *out_lex_ms = now_ms() - t0;

                if (diag_error_count_get() == errs_before)
                {
                    usize entry_bytes =
                        mod_cache_arena_bytes(&g_mod_cache.pending_arena) +
                        sizeof(CachedModule) + canon.len + 1;
                    if (hit != nullptr &&
                        (g_mod_cache.pin_epoch == 0 ||
                         hit->last_used <= g_mod_cache.pin_epoch))
                    {
                        (void)strmap_remove(&g_mod_cache.files, canon);
                        mod_cache_account_remove(hit);
                        cached_module_free(hit);
                        hit = nullptr;
                    }
                    if (hit == nullptr && entry_bytes <= MOD_CACHE_MAX_BYTES &&
                        mod_cache_evict_lru_for(entry_bytes))
                    {
                        CachedModule *cm =
                            (CachedModule *)calloc(1, sizeof(*cm));
                        char *ck = (char *)malloc(canon.len + 1);
                        if (cm != nullptr && ck != nullptr)
                        {
                            memcpy(ck, canon.ptr, canon.len);
                            ck[canon.len]           = '\0';
                            cm->canon_path          = ck;
                            cm->arena               = g_mod_cache.pending_arena;
                            cm->source              = cached_src;
                            cm->source_len          = ov_len;
                            cm->mem_bytes           = entry_bytes;
                            cm->last_used           = ++g_mod_cache.access_tick;
                            cm->content_hash        = ov_h;
                            cm->from_overlay        = true;
                            cm->tokens              = tok;
                            g_mod_cache.has_pending = false;
                            g_mod_cache.pending_source = nullptr;
                            Str ckey = (Str){ .ptr = ck, .len = canon.len };
                            if (!strmap_put_ptr(&g_mod_cache.files, ckey, cm))
                            {
                                (void)strmap_remove(&g_mod_cache.files, ckey);
                                cached_module_free(cm);
                            }
                            else
                            {
                                g_mod_cache.total_bytes += entry_bytes;
                                *out_src_text = cached_src;
                                return tok;
                            }
                        }
                        else
                        {
                            free(ck);
                            free(cm);
                        }
                    }
                }

                diag_unregister_source(cached_src);
                mod_cache_discard_pending();
            }
        }
        else
        {
            FILE *fp = fopen(saved_path, "rb");
            if (fp != nullptr)
            {
                struct stat st = {};
                if (fstat(fileno(fp), &st) == 0 && S_ISREG(st.st_mode) &&
                    st.st_size >= 0 && (u64)st.st_size <= MAX_READ_FILE_BYTES &&
                    (usize)st.st_size <= (USIZE_MAX_VAL - kb(16)) / 4)
                {
#if defined(__APPLE__) && \
    (!defined(_POSIX_C_SOURCE) || defined(_DARWIN_C_SOURCE))
                    time_t mtime_sec  = st.st_mtimespec.tv_sec;
                    long   mtime_nsec = st.st_mtimespec.tv_nsec;
#elif defined(_WIN32)
                    time_t mtime_sec  = st.st_mtime;
                    long   mtime_nsec = 0;
#else
                    time_t mtime_sec  = st.st_mtim.tv_sec;
                    long   mtime_nsec = st.st_mtim.tv_nsec;
#endif
                    if (hit != nullptr && !hit->from_overlay &&
                        hit->file_size == st.st_size &&
                        hit->mtime_sec == mtime_sec &&
                        hit->mtime_nsec == mtime_nsec)
                    {
                        (void)fclose(fp);
                        hit->last_used = ++g_mod_cache.access_tick;
                        *out_src_text  = hit->source;
                        *out_lex_ms    = 0.0;
                        return hit->tokens;
                    }

                    usize est_cap             = (usize)st.st_size * 4 + kb(16);
                    g_mod_cache.pending_arena = arena_create(est_cap);
                    g_mod_cache.has_pending   = true;
                    usize fsz                 = (usize)st.st_size;
                    char *cached_src          = arena_push_array(
                        &g_mod_cache.pending_arena,
                        char,
                        fsz + 1
                    );
                    usize actual_len = fread(cached_src, 1, fsz, fp);
                    bool  read_err   = ferror(fp) != 0;
                    int   extra_ch   = fgetc(fp);
                    (void)fclose(fp);
                    fp = nullptr;
                    if (!read_err && actual_len == fsz && extra_ch == EOF)
                    {
                        cached_src[actual_len]     = '\0';
                        g_mod_cache.pending_source = cached_src;
                        diag_set_source(saved_path, cached_src);

                        usize  errs_before = diag_error_count_get();
                        double t0          = now_ms();
                        Token *tok =
                            lexme(&g_mod_cache.pending_arena, cached_src);
                        *out_lex_ms = now_ms() - t0;

                        if (diag_error_count_get() == errs_before)
                        {
                            usize entry_bytes = mod_cache_arena_bytes(
                                                    &g_mod_cache.pending_arena
                                                ) +
                                                sizeof(CachedModule) +
                                                canon.len + 1;
                            if (hit != nullptr &&
                                (g_mod_cache.pin_epoch == 0 ||
                                 hit->last_used <= g_mod_cache.pin_epoch))
                            {
                                (void)strmap_remove(&g_mod_cache.files, canon);
                                mod_cache_account_remove(hit);
                                cached_module_free(hit);
                                hit = nullptr;
                            }
                            if (hit == nullptr &&
                                entry_bytes <= MOD_CACHE_MAX_BYTES &&
                                mod_cache_evict_lru_for(entry_bytes))
                            {
                                CachedModule *cm =
                                    (CachedModule *)calloc(1, sizeof(*cm));
                                char *ck = (char *)malloc(canon.len + 1);
                                if (cm != nullptr && ck != nullptr)
                                {
                                    memcpy(ck, canon.ptr, canon.len);
                                    ck[canon.len]  = '\0';
                                    cm->canon_path = ck;
                                    cm->arena      = g_mod_cache.pending_arena;
                                    cm->source     = cached_src;
                                    cm->source_len = actual_len;
                                    cm->mem_bytes  = entry_bytes;
                                    cm->last_used  = ++g_mod_cache.access_tick;
                                    cm->mtime_sec  = mtime_sec;
                                    cm->mtime_nsec = mtime_nsec;
                                    cm->file_size  = (off_t)actual_len;
                                    cm->from_overlay           = false;
                                    cm->tokens                 = tok;
                                    g_mod_cache.has_pending    = false;
                                    g_mod_cache.pending_source = nullptr;
                                    Str ckey                   = {
                                                          .ptr = ck,
                                                          .len = canon.len,
                                    };
                                    if (!strmap_put_ptr(
                                            &g_mod_cache.files,
                                            ckey,
                                            cm
                                        ))
                                    {
                                        (void)strmap_remove(
                                            &g_mod_cache.files,
                                            ckey
                                        );
                                        cached_module_free(cm);
                                    }
                                    else
                                    {
                                        g_mod_cache.total_bytes += entry_bytes;
                                        *out_src_text = cached_src;
                                        return tok;
                                    }
                                }
                                else
                                {
                                    free(ck);
                                    free(cm);
                                }
                            }
                        }

                        diag_unregister_source(cached_src);
                    }
                    mod_cache_discard_pending();
                }
                if (fp != nullptr)
                {
                    (void)fclose(fp);
                }
            }
        }
    }

    const char *src_text = ov_text != nullptr
                               ? arena_strdup_mut(ldr_arena, ov_text)
                               : read_file_text(ldr_arena, saved_path);
    diag_set_source(saved_path, src_text);

    double t0     = now_ms();
    Token *tok    = lexme(ldr_arena, src_text);
    *out_lex_ms   = now_ms() - t0;
    *out_src_text = src_text;
    return tok;
}

constexpr usize MAX_IMPORT_DEPTH = 256;

static Module *load_module_recursive(
    ModuleLoader *ldr,
    const char   *path,
    const char   *source,
    PackageId     pkg,
    const char   *pkg_root,
    Span          import_span
)
{
    if (tinoc_is_cancelled())
    {
        return nullptr;
    }

    if (ldr->stack_len >= MAX_IMPORT_DEPTH)
    {
        diag_fatal(
            DIAG_BUILD,
            "module import depth limit (%zu) exceeded while importing '%s'",
            MAX_IMPORT_DEPTH,
            path != nullptr ? path : "<unknown>"
        );
    }

    Str   canon = canonical_module_key(ldr->arena, path);
    void *st    = strmap_get_ptr(&ldr->state, canon);
    if (st == (void *)2)
    {
        return (Module *)strmap_get_ptr(&ldr->by_canon, canon);
    }
    if (st == (void *)1)
    {
        StrBuilder cb = sb_init(ldr->arena);
        sb_append_cstr(&cb, "cyclic module import: ");
        usize start = 0;
        for (usize i = 0; i < ldr->stack_len; i++)
        {
            if (str_eq(ldr->stack_keys[i], canon))
            {
                start = i;
                break;
            }
        }
        for (usize i = start; i < ldr->stack_len; i++)
        {
            sb_append_cstr(&cb, short_cycle_label(ldr->stack_paths[i]));
            sb_append_cstr(&cb, " -> ");
        }
        sb_append_cstr(&cb, short_cycle_label(path));
        Diag d = {
            .stage       = DIAG_BUILD,
            .primary     = import_span,
            .primary_msg = sb_as_cstr(&cb),
            .help        = "break the cycle by moving shared types into a "
                           "separate module",
        };
        diag_emit(&d);
        return (Module *)strmap_get_ptr(&ldr->by_canon, canon);
    }

    const char *saved_path = arena_push_cstr(ldr->arena, canon);
    const char *src_text   = nullptr;
    double      lex_dt     = 0.0;
    Token      *tok        = load_or_lex_module_tokens(
        ldr->arena,
        saved_path,
        canon,
        path,
        source,
        &src_text,
        &lex_dt
    );
    diag_set_source(saved_path, src_text);

    Module *mod     = arena_push(ldr->arena, Module);
    mod->id         = ++ldr->next_id;
    mod->pkg        = pkg;
    mod->pkg_root   = pkg_root;
    mod->path       = str_from_cstr(saved_path);
    mod->canon_path = canon;

    (void)strmap_put_ptr(&ldr->by_canon, canon, mod);
    (void)strmap_put_ptr(&ldr->state, canon, (void *)1);

    if (ldr->stack_len >= ldr->stack_cap)
    {
        usize        ncap = ldr->stack_cap == 0 ? 16 : ldr->stack_cap * 2;
        const char **np   = arena_push_array(ldr->arena, const char *, ncap);
        Str         *nk   = arena_push_array(ldr->arena, Str, ncap);
        if (ldr->stack_len > 0)
        {
            memcpy(
                (void *)np,
                (const void *)ldr->stack_paths,
                ldr->stack_len * sizeof(const char *)
            );
            memcpy(nk, ldr->stack_keys, ldr->stack_len * sizeof(Str));
        }
        ldr->stack_paths = np;
        ldr->stack_keys  = nk;
        ldr->stack_cap   = ncap;
    }
    ldr->stack_paths[ldr->stack_len] = saved_path;
    ldr->stack_keys[ldr->stack_len]  = canon;
    ldr->stack_len++;

    double t1 = now_ms();
    mod->ast  = parse(ldr->arena, tok);
    double t2 = now_ms();

    ldr->times->lex_ms += lex_dt;
    ldr->times->parse_ms += t2 - t1;

    char cur_dir[PATH_MAX] = {};
    dir_of_path(saved_path, cur_dir, sizeof(cur_dir));

    for (ImportDecl *imp = mod->ast.imports; imp != nullptr; imp = imp->next)
    {
        if (tinoc_is_cancelled())
        {
            if (ldr->stack_len > 0)
            {
                ldr->stack_len--;
            }
            return nullptr;
        }
        char        imp_path[PATH_MAX] = {};
        PackageId   imp_pkg            = PKG_USER;
        const char *imp_pkg_root       = mod->pkg_root;
        resolve_import_target(
            ldr,
            cur_dir,
            mod->pkg,
            mod->pkg_root,
            imp,
            imp_path,
            sizeof(imp_path),
            &imp_pkg,
            &imp_pkg_root
        );

        imp->target = load_module_recursive(
            ldr,
            imp_path,
            nullptr,
            imp_pkg,
            imp_pkg_root,
            imp->span
        );
    }

    if (ldr->stack_len > 0)
    {
        ldr->stack_len--;
    }
    (void)strmap_put_ptr(&ldr->state, canon, (void *)2);

    // Append in post-order (dependencies before dependents)
    mod->next = nullptr;
    if (ldr->tail == nullptr)
    {
        ldr->head = mod;
        ldr->tail = mod;
    }
    else
    {
        ldr->tail->next = mod;
        ldr->tail       = mod;
    }
    return mod;
}

static void collect_tags_links(Arena *arena, const Tag *tags, StrVec *libs)
{
    for (const Tag *t = tags; t != nullptr; t = t->next)
    {
        if (t->kind != TAG_LINK || t->str_val.len == 0)
        {
            continue;
        }
        if (!is_valid_link_lib(t->str_val))
        {
            diag_fatal(
                DIAG_BUILD,
                "invalid #link library name '" STR_FMT
                "' (expected [A-Za-z0-9_.+-]+, not starting with '-')",
                STR_ARG(t->str_val)
            );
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
    for (const ExternHeader *eh = prg->extern_headers; eh != nullptr;
         eh                     = eh->next)
    {
        collect_tags_links(arena, eh->tags, libs);
    }
    for (const Proc *fn = prg->procs; fn != nullptr; fn = fn->next)
    {
        if (!fn->is_live)
        {
            continue;
        }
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

static usize
count_program_tests(const Program *prg, bool all_mods, bool include_std)
{
    usize cnt = 0;
    for (const Proc *fn = prg->procs; fn != nullptr; fn = fn->next)
    {
        bool selected = fn->is_entry_mod || (all_mods && !fn->is_std_mod) ||
                        (include_std && fn->is_std_mod);
        if (fn->is_test && !fn->is_extern && selected)
        {
            cnt++;
        }
    }
    return cnt;
}

static Str run_frontend_ext(
    Arena                *arena,
    const BuildPlan      *plan,
    const char           *diag_file,
    const char           *source,
    bool                  do_codegen,
    CodegenOpts           cg_opts,
    usize                *out_test_count,
    StrVec               *link_libs,
    Str                  *out_header,
    CodegenModularResult *out_modular,
    StageTimes           *times
)
{
    times->lex_ms   = 0.0;
    times->parse_ms = 0.0;
    if (!diag_is_collecting())
    {
        diag_error_count_reset();
    }

    u64 prev_pin_epoch = g_mod_cache.pin_epoch;
    if (g_mod_cache.enabled)
    {
        u64 check_epoch       = ++g_mod_cache.access_tick;
        g_mod_cache.pin_epoch = check_epoch;
    }

    char project_root[PATH_MAX] = {};
    dir_of_path(diag_file, project_root, sizeof(project_root));

    const char *enclosing_std = find_enclosing_std_root(arena, diag_file);
    const char *explicit_std  = (plan != nullptr && plan->std_path != nullptr &&
                                plan->std_path[0] != '\0')
                                    ? plan->std_path
                                    : nullptr;
    const char *std_root =
        explicit_std != nullptr
            ? explicit_std
            : (enclosing_std != nullptr ? enclosing_std
                                        : resolve_std_path(arena, plan));
    if (enclosing_std != nullptr && cg_opts.test_all_mods)
    {
        cg_opts.test_include_std = true;
    }

    ModuleLoader ldr = {
        .arena          = arena,
        .project_root   = project_root,
        .workspace_root = plan != nullptr ? plan->workspace_root : nullptr,
        .config_root    = plan != nullptr ? plan->project_root : nullptr,
        .deps           = plan != nullptr ? plan->config_deps : nullptr,
        .std_path       = std_root,
        .by_canon       = strmap_init(arena),
        .state          = strmap_init(arena),
        .dep_pkg_ids    = strmap_init(arena),
        .next_pkg_id    = PKG_DEP_BASE,
        .next_id        = 0,
        .times          = times,
    };

    const char *entry_pkg_root =
        (ldr.config_root != nullptr && ldr.config_root[0] != '\0')
            ? ldr.config_root
            : project_root;
    (void)load_module_recursive(
        &ldr,
        diag_file,
        source,
        PKG_USER,
        entry_pkg_root,
        (Span){}
    );
    if (tinoc_is_cancelled() || ldr.head == nullptr)
    {
        g_mod_cache.pin_epoch = prev_pin_epoch;
        return STR_EMPTY;
    }

    SemaBuildCfg sema_cfg = {
        .features         = plan != nullptr ? &plan->active_features : nullptr,
        .profile_name     = effective_profile_name(plan),
        .target_os        = plan != nullptr ? plan->target_os : nullptr,
        .target_arch      = plan != nullptr ? plan->target_arch : nullptr,
        .target_ptr_width = plan != nullptr ? plan->target_ptr_width : 0U,
        .target_endian    = plan != nullptr ? plan->target_endian : nullptr,
    };
    sema_set_build_cfg(&sema_cfg);
    double  t2  = now_ms();
    Program prg = sema_analyze_modules(arena, ldr.head);
    double  t3  = now_ms();
    sema_set_build_cfg(nullptr);

    times->sema_ms = t3 - t2;

    if (diag_error_count_get() > 0)
    {
        g_mod_cache.pin_epoch = prev_pin_epoch;
        if (!diag_is_collecting())
        {
            exit(1);
        }
        return STR_EMPTY;
    }

    if (out_test_count != nullptr)
    {
        *out_test_count = count_program_tests(
            &prg,
            cg_opts.test_all_mods,
            cg_opts.test_include_std
        );
    }

    if (do_codegen && !cg_opts.test_mode && !cg_opts.lib_mode &&
        plan != nullptr && (plan->cmd == CMD_RUN || plan->cmd == CMD_BUILD))
    {
        bool has_main = false;
        for (const Proc *fn = prg.procs; fn != nullptr; fn = fn->next)
        {
            if (fn->is_entry_mod && !fn->is_assoc && !fn->is_extern &&
                str_eq_cstr(fn->name, "main"))
            {
                has_main = true;
                break;
            }
        }
        if (!has_main)
        {
            char note_buf[PATH_MAX + 64] = {};
            (void)snprintf(
                note_buf,
                sizeof(note_buf),
                "entry file '%s' does not define 'proc main'",
                diag_file
            );
            Diag d = {
                .stage = DIAG_BUILD,
                .title = "missing 'main' procedure",
                .note  = note_buf,
                .help  = "add 'proc main(): i32 { return 0; }' or use "
                         "'tinoc check' / 'tinoc test' for libraries",
            };
            diag_emit(&d);
        }
    }

    mark_live_program(arena, &prg, cg_opts);

    if (link_libs != nullptr)
    {
        collect_program_links(arena, &prg, link_libs);
    }

    if (!do_codegen)
    {
        times->codegen_ms     = 0.0;
        g_mod_cache.pin_epoch = prev_pin_epoch;
        return STR_EMPTY;
    }

    Str c_src = STR_EMPTY;
    if (out_modular != nullptr)
    {
        *out_modular = codegen_modular(arena, &prg, cg_opts);
        if (out_modular->unit_count < 2)
        {
            out_modular->unit_count = 0;
            c_src                   = codegen_with_opts(arena, &prg, cg_opts);
        }
    }
    else
    {
        c_src = codegen_with_opts(arena, &prg, cg_opts);
    }
    if (out_header != nullptr && plan != nullptr && plan->emit_header)
    {
        Str guard   = plan->selected_target_name != nullptr
                          ? str_from_cstr(plan->selected_target_name)
                          : path_stem(diag_file);
        *out_header = codegen_emit_header(arena, &prg, guard);
    }
    double t4             = now_ms();
    times->codegen_ms     = t4 - t3;
    g_mod_cache.pin_epoch = prev_pin_epoch;
    return c_src;
}

static Str run_frontend(
    Arena                *arena,
    const BuildPlan      *plan,
    const char           *diag_file,
    const char           *source,
    bool                  do_codegen,
    StrVec               *link_libs,
    Str                  *out_header,
    CodegenModularResult *out_modular,
    StageTimes           *times
)
{
    CodegenOpts cg_opts = {
        .lib_mode = (plan != nullptr && plan->artifact_kind != ARTIFACT_BIN),
    };
    return run_frontend_ext(
        arena,
        plan,
        diag_file,
        source,
        do_codegen,
        cg_opts,
        nullptr,
        link_libs,
        out_header,
        out_modular,
        times
    );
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

static bool is_tcc_compiler(const char *cc)
{
    const char *slash = strrchr(cc, '/');
    const char *base  = slash != nullptr ? slash + 1 : cc;
    return strcmp(base, "tcc") == 0 || strncmp(base, "tcc-", 4) == 0;
}

static bool is_builtin_cc(const char *cc)
{
    return strcmp(cc, "builtin") == 0 || strcmp(cc, "libtcc") == 0;
}

#ifdef TINOC_HAS_LIBTCC
typedef struct
{
    char msg[512];
    bool has_err;
} TccErrBuf;

static void tcc_error_cb(void *opaque, const char *msg)
{
    TccErrBuf *eb = (TccErrBuf *)opaque;
    if (eb != nullptr && !eb->has_err && msg != nullptr)
    {
        (void)snprintf(eb->msg, sizeof(eb->msg), "%s", msg);
        eb->has_err = true;
    }
}

static void
apply_libtcc_flag_list(Arena *arena, TCCState *tcc, const StrVec *flags)
{
    if (flags == nullptr)
    {
        return;
    }
    for (usize i = 0; i < flags->len; i++)
    {
        const char *flag = arena_push_cstr(arena, flags->items[i]);
        if (flag[0] != '-' || flag[1] == '\0')
        {
            continue;
        }
        if (flag[1] == 'I')
        {
            const char *dir = nullptr;
            if (flag[2] != '\0')
            {
                dir = flag + 2;
            }
            else if (i + 1 < flags->len)
            {
                dir = arena_push_cstr(arena, flags->items[++i]);
            }
            if (dir != nullptr && dir[0] != '\0')
            {
                (void)tcc_add_include_path(tcc, dir);
            }
        }
        else if (strcmp(flag, "-isystem") == 0 && i + 1 < flags->len)
        {
            const char *dir = arena_push_cstr(arena, flags->items[++i]);
            if (dir != nullptr && dir[0] != '\0')
            {
                (void)tcc_add_sysinclude_path(tcc, dir);
            }
        }
        else if (flag[1] == 'D')
        {
            const char *def = nullptr;
            if (flag[2] != '\0')
            {
                def = flag + 2;
            }
            else if (i + 1 < flags->len)
            {
                def = arena_push_cstr(arena, flags->items[++i]);
            }
            if (def != nullptr && def[0] != '\0')
            {
                const char *eq = strchr(def, '=');
                if (eq != nullptr)
                {
                    const char *name = arena_push_cstr(
                        arena,
                        str_from_parts(def, (usize)(eq - def))
                    );
                    tcc_define_symbol(tcc, name, eq + 1);
                }
                else
                {
                    tcc_define_symbol(tcc, def, "1");
                }
            }
        }
        else if (flag[1] == 'U')
        {
            const char *sym = nullptr;
            if (flag[2] != '\0')
            {
                sym = flag + 2;
            }
            else if (i + 1 < flags->len)
            {
                sym = arena_push_cstr(arena, flags->items[++i]);
            }
            if (sym != nullptr && sym[0] != '\0')
            {
                tcc_undefine_symbol(tcc, sym);
            }
        }
        else if ((flag[1] == 'L' || flag[1] == 'l') && flag[2] == '\0' &&
                 i + 1 < flags->len)
        {
            i++;
        }
    }
}

static void
apply_libtcc_compile_flags(Arena *arena, TCCState *tcc, const BuildPlan *plan)
{
    if (plan->target_sysroot != nullptr && plan->target_sysroot[0] != '\0')
    {
        StrBuilder sb = sb_init(arena);
        sb_append_fmt(&sb, "%s/usr/include", plan->target_sysroot);
        const char *sys_inc = sb_to_cstr(&sb, arena);
        if (dir_exists(sys_inc))
        {
            (void)tcc_add_sysinclude_path(tcc, sys_inc);
        }
    }
    apply_libtcc_flag_list(arena, tcc, &plan->config_c_flags);
    apply_libtcc_flag_list(arena, tcc, &plan->eff_profile_c_flags);
}

static void
apply_libtcc_lib_paths(Arena *arena, TCCState *tcc, const BuildPlan *plan)
{
    for (usize i = 0; i < plan->config_c_flags.len; i++)
    {
        const char *flag =
            arena_push_cstr(arena, plan->config_c_flags.items[i]);
        if (flag[0] != '-' || flag[1] == '\0')
        {
            continue;
        }
        if (flag[1] == 'L')
        {
            const char *dir = nullptr;
            if (flag[2] != '\0')
            {
                dir = flag + 2;
            }
            else if (i + 1 < plan->config_c_flags.len)
            {
                dir = arena_push_cstr(arena, plan->config_c_flags.items[++i]);
            }
            if (dir != nullptr && dir[0] != '\0')
            {
                (void)tcc_add_library_path(tcc, dir);
            }
        }
        else if ((flag[1] == 'I' || flag[1] == 'D' || flag[1] == 'l') &&
                 flag[2] == '\0' && i + 1 < plan->config_c_flags.len)
        {
            i++;
        }
    }
}

static void apply_libtcc_link_libs(
    Arena           *arena,
    TCCState        *tcc,
    const BuildPlan *plan,
    const TccErrBuf *err_buf
)
{
    for (usize i = 0; i < plan->config_c_flags.len; i++)
    {
        const char *flag =
            arena_push_cstr(arena, plan->config_c_flags.items[i]);
        if (flag[0] != '-' || flag[1] == '\0')
        {
            continue;
        }
        if (flag[1] == 'l')
        {
            const char *lib = nullptr;
            if (flag[2] != '\0')
            {
                lib = flag + 2;
            }
            else if (i + 1 < plan->config_c_flags.len)
            {
                lib = arena_push_cstr(arena, plan->config_c_flags.items[++i]);
            }
            if (lib != nullptr && lib[0] != '\0' &&
                tcc_add_library(tcc, lib) < 0)
            {
                tcc_delete(tcc);
                Diag d = {
                    .stage = DIAG_BUILD,
                    .title = "built-in libtcc failed to link library",
                    .note  = err_buf->has_err ? err_buf->msg : lib,
                };
                diag_emit(&d);
            }
        }
        else if ((flag[1] == 'I' || flag[1] == 'D' || flag[1] == 'L') &&
                 flag[2] == '\0' && i + 1 < plan->config_c_flags.len)
        {
            i++;
        }
    }
}

static const char *resolve_tcc_runtime_dir(Arena *arena)
{
    const char *env_dir = getenv("TINOC_TCC_DIR");
    if (env_dir != nullptr && env_dir[0] != '\0')
    {
        return env_dir;
    }

    // Check bundled lib/tcc relative to the tinoc executable
    // (<prefix>/bin/tinoc -> <prefix>/lib/tcc)
    char exe_buf[PATH_MAX] = {};
    bool has_exe           = false;
#if defined(__linux__)
    ssize_t exe_len = readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
    if (exe_len > 0)
    {
        exe_buf[exe_len] = '\0';
        has_exe          = true;
    }
#elif defined(__APPLE__)
    uint32_t exe_sz = (uint32_t)sizeof(exe_buf);
    if (_NSGetExecutablePath(exe_buf, &exe_sz) == 0)
    {
        has_exe = true;
    }
#endif
    if (has_exe)
    {
        char exe_dir[PATH_MAX] = {};
        dir_of_path(exe_buf, exe_dir, sizeof(exe_dir));

        StrBuilder b1 = sb_init(arena);
        sb_append_fmt(&b1, "%s/../lib/tcc", exe_dir);
        const char *c1 = sb_to_cstr(&b1, arena);
        if (dir_exists(c1))
        {
            return c1;
        }

        StrBuilder b2 = sb_init(arena);
        sb_append_fmt(&b2, "%s/../third_party/tinycc", exe_dir);
        const char *c2 = sb_to_cstr(&b2, arena);
        if (dir_exists(c2))
        {
            return c2;
        }
    }

    const char *tinoc_home = getenv("TINOC_HOME");
    if (tinoc_home != nullptr && tinoc_home[0] != '\0')
    {
        StrBuilder hb = sb_init(arena);
        sb_append_fmt(&hb, "%s/lib/tcc", tinoc_home);
        const char *cand = sb_to_cstr(&hb, arena);
        if (dir_exists(cand))
        {
            return cand;
        }
    }

    const char *home = getenv("HOME");
    if (home != nullptr && home[0] != '\0')
    {
        StrBuilder hb = sb_init(arena);
        sb_append_fmt(&hb, "%s/.tinoc/lib/tcc", home);
        const char *cand = sb_to_cstr(&hb, arena);
        if (dir_exists(cand))
        {
            return cand;
        }
    }

    const char *prefix = getenv("PREFIX");
    if (prefix != nullptr && prefix[0] != '\0')
    {
        StrBuilder pb = sb_init(arena);
        sb_append_fmt(&pb, "%s/lib/tcc", prefix);
        const char *cand = sb_to_cstr(&pb, arena);
        if (dir_exists(cand))
        {
            return cand;
        }
    }

    if (dir_exists("third_party/tinycc"))
    {
        return "third_party/tinycc";
    }

    return nullptr;
}

static void build_with_libtcc(
    Arena           *arena,
    const BuildPlan *plan,
    const char      *input_path,
    const char      *out_path,
    Str              c_src,
    const StrVec    *link_libs,
    StageTimes      *times
)
{
    if (plan->artifact_kind != ARTIFACT_BIN)
    {
        Diag d = {
            .stage = DIAG_BUILD,
            .title = "built-in libtcc backend only supports executable builds",
            .help  = "pass '--cc clang' or '--cc gcc' when building static or "
                     "shared libraries",
        };
        diag_emit(&d);
    }

    double    t0  = now_ms();
    TCCState *tcc = tcc_new();
    if (tcc == nullptr)
    {
        diag_fatal(DIAG_BUILD, "failed to initialize built-in libtcc backend");
    }

    TccErrBuf err_buf = {};
    tcc_set_error_func(tcc, &err_buf, tcc_error_cb);

    const char *tcc_dir = resolve_tcc_runtime_dir(arena);
    if (tcc_dir != nullptr && tcc_dir[0] != '\0')
    {
        tcc_set_lib_path(tcc, tcc_dir);
        StrBuilder ib = sb_init(arena);
        sb_append_fmt(&ib, "%s/include", tcc_dir);
        const char *inc_dir = sb_to_cstr(&ib, arena);
        if (dir_exists(inc_dir))
        {
            (void)tcc_add_sysinclude_path(tcc, inc_dir);
        }
    }
    tcc_define_symbol(tcc, "__SIZE_MAX__", "((size_t)-1)");

    (void)tcc_set_options(tcc, "-w");
    if (plan->profile != PROF_DEBUG)
    {
        tcc_define_symbol(tcc, "NDEBUG", "1");
        tcc_define_symbol(tcc, "TINOC_RELEASE", "1");
    }

    (void)tcc_set_output_type(tcc, TCC_OUTPUT_EXE);

    char input_dir[PATH_MAX] = {};
    dir_of_path(input_path, input_dir, sizeof(input_dir));
    (void)tcc_add_include_path(tcc, input_dir);
    apply_libtcc_compile_flags(arena, tcc, plan);

    const char *c_src_z = arena_push_cstr(arena, c_src);
    if (tcc_compile_string(tcc, c_src_z) < 0)
    {
        tcc_delete(tcc);
        Diag d = {
            .stage = DIAG_BUILD,
            .title = "built-in libtcc compilation failed",
            .note  = err_buf.has_err ? err_buf.msg : nullptr,
            .help  = "re-run with '--keep-c' to inspect generated C11 or try "
                     "'--cc clang'",
        };
        diag_emit(&d);
    }

    for (usize i = 0; i < plan->config_c_sources.len; i++)
    {
        const char *cs =
            arena_push_cstr(arena, plan->config_c_sources.items[i]);
        err_buf.has_err = false;
        err_buf.msg[0]  = '\0';
        if (tcc_add_file(tcc, cs) < 0)
        {
            tcc_delete(tcc);
            Diag d = {
                .stage = DIAG_BUILD,
                .title = "built-in libtcc failed to compile C source",
                .note  = err_buf.has_err ? err_buf.msg : cs,
                .help  = "try '--cc clang' or '--cc gcc'",
            };
            diag_emit(&d);
        }
    }

    apply_libtcc_lib_paths(arena, tcc, plan);

    if (link_libs != nullptr)
    {
        for (usize i = 0; i < link_libs->len; i++)
        {
            const char *lib = arena_push_cstr(arena, link_libs->items[i]);
            if (tcc_add_library(tcc, lib) < 0)
            {
                tcc_delete(tcc);
                Diag d = {
                    .stage = DIAG_BUILD,
                    .title = "built-in libtcc failed to link library",
                    .note  = err_buf.has_err ? err_buf.msg : lib,
                };
                diag_emit(&d);
            }
        }
    }

    apply_libtcc_link_libs(arena, tcc, plan, &err_buf);

    ensure_parent_dir(out_path);
    StrBuilder tmpb = sb_init(arena);
    sb_append_fmt(&tmpb, "%s.tmp.XXXXXX", out_path);
    char *tmp_path = sb_to_cstr(&tmpb, arena);
    int   tmp_fd   = mkstemp(tmp_path);
    if (tmp_fd < 0)
    {
        int saved_errno = errno;
        tcc_delete(tcc);
        Diag d = {
            .stage = DIAG_BUILD,
            .title = "built-in libtcc failed to create temporary output file",
            .note  = strerror(saved_errno),
        };
        diag_emit(&d);
    }
    (void)close(tmp_fd);

    if (tcc_output_file(tcc, tmp_path) < 0)
    {
        (void)unlink(tmp_path);
        tcc_delete(tcc);
        Diag d = {
            .stage = DIAG_BUILD,
            .title = "built-in libtcc failed to emit executable",
            .note  = err_buf.has_err ? err_buf.msg : out_path,
        };
        diag_emit(&d);
    }

    tcc_delete(tcc);
    int cfd = open(tmp_path, O_RDONLY | O_NOFOLLOW);
    if (cfd < 0 || fchmod(cfd, 0755U) != 0)
    {
        int saved_errno = errno;
        if (cfd >= 0)
        {
            (void)close(cfd);
        }
        (void)unlink(tmp_path);
        diag_fatal(
            DIAG_BUILD,
            "failed to set executable permissions on '%s': %s",
            out_path,
            strerror(saved_errno)
        );
    }
    (void)close(cfd);
    if (rename(tmp_path, out_path) != 0)
    {
        int saved_errno = errno;
        (void)unlink(tmp_path);
        diag_fatal(
            DIAG_BUILD,
            "failed to replace executable '%s': %s",
            out_path,
            strerror(saved_errno)
        );
    }
    times->cc_ms = now_ms() - t0;
}

static void print_build_report(
    const char       *stage_tag,
    const char       *input_path,
    const char       *out_path,
    const BuildPlan  *plan,
    const StageTimes *times
);

// Compiles and executes `c_src` directly in memory (`TCC_OUTPUT_MEMORY` +
// `tcc_run`), skipping binary file emission and fork/exec. Returns false if
// the host OS denies executable memory mapping so caller can fall back safely.
static bool run_with_libtcc_jit(
    Arena           *arena,
    const BuildPlan *plan,
    const char      *input_path,
    Str              c_src,
    const StrVec    *link_libs,
    int              prog_argc,
    char           **prog_argv,
    StageTimes      *times,
    int             *out_exit_code
)
{
    double    t0  = now_ms();
    TCCState *tcc = tcc_new();
    if (tcc == nullptr)
    {
        return false;
    }

    TccErrBuf err_buf = {};
    tcc_set_error_func(tcc, &err_buf, tcc_error_cb);

    const char *tcc_dir = resolve_tcc_runtime_dir(arena);
    if (tcc_dir != nullptr && tcc_dir[0] != '\0')
    {
        tcc_set_lib_path(tcc, tcc_dir);
        StrBuilder ib = sb_init(arena);
        sb_append_fmt(&ib, "%s/include", tcc_dir);
        const char *inc_dir = sb_to_cstr(&ib, arena);
        if (dir_exists(inc_dir))
        {
            (void)tcc_add_sysinclude_path(tcc, inc_dir);
        }
    }
    tcc_define_symbol(tcc, "__SIZE_MAX__", "((size_t)-1)");

    (void)tcc_set_options(tcc, "-w");
    if (plan->profile != PROF_DEBUG)
    {
        tcc_define_symbol(tcc, "NDEBUG", "1");
        tcc_define_symbol(tcc, "TINOC_RELEASE", "1");
    }

    if (tcc_set_output_type(tcc, TCC_OUTPUT_MEMORY) < 0)
    {
        tcc_delete(tcc);
        return false;
    }

    char input_dir[PATH_MAX] = {};
    dir_of_path(input_path, input_dir, sizeof(input_dir));
    (void)tcc_add_include_path(tcc, input_dir);
    apply_libtcc_compile_flags(arena, tcc, plan);

    const char *c_src_z = arena_push_cstr(arena, c_src);
    if (tcc_compile_string(tcc, c_src_z) < 0)
    {
        tcc_delete(tcc);
        Diag d = {
            .stage = DIAG_BUILD,
            .title = "built-in libtcc JIT compilation failed",
            .note  = err_buf.has_err ? err_buf.msg : nullptr,
            .help  = "re-run with '--keep-c' to inspect generated C11 or try "
                     "'--cc clang'",
        };
        diag_emit(&d);
        return false;
    }

    for (usize i = 0; i < plan->config_c_sources.len; i++)
    {
        const char *cs =
            arena_push_cstr(arena, plan->config_c_sources.items[i]);
        err_buf.has_err = false;
        err_buf.msg[0]  = '\0';
        if (tcc_add_file(tcc, cs) < 0)
        {
            tcc_delete(tcc);
            Diag d = {
                .stage = DIAG_BUILD,
                .title = "built-in libtcc JIT failed to compile C source",
                .note  = err_buf.has_err ? err_buf.msg : cs,
                .help  = "try '--cc clang' or '--cc gcc'",
            };
            diag_emit(&d);
            return false;
        }
    }

    apply_libtcc_lib_paths(arena, tcc, plan);

    if (link_libs != nullptr)
    {
        for (usize i = 0; i < link_libs->len; i++)
        {
            const char *lib = arena_push_cstr(arena, link_libs->items[i]);
            if (tcc_add_library(tcc, lib) < 0)
            {
                tcc_delete(tcc);
                Diag d = {
                    .stage = DIAG_BUILD,
                    .title = "built-in libtcc failed to link library",
                    .note  = err_buf.has_err ? err_buf.msg : lib,
                };
                diag_emit(&d);
                return false;
            }
        }
    }

    apply_libtcc_link_libs(arena, tcc, plan, &err_buf);

#ifdef TCC_RELOCATE_AUTO
    if (tcc_relocate(tcc, TCC_RELOCATE_AUTO) < 0)
#else
    if (tcc_relocate(tcc) < 0)
#endif
    {
        tcc_delete(tcc);
        return false;
    }

    int (*entry_fn)(int, char **) =
        (int (*)(int, char **))tcc_get_symbol(tcc, "main");
    if (entry_fn == nullptr)
    {
        tcc_delete(tcc);
        return false;
    }

    times->cc_ms = now_ms() - t0;

    if (!plan->quiet && plan->cmd == CMD_RUN)
    {
        print_build_report("RUN", input_path, "<jit>", plan, times);
    }

    (void)fflush(stdout);
    (void)fflush(stderr);
    int rc = entry_fn(prog_argc, prog_argv);
    (void)fflush(stdout);
    (void)fflush(stderr);

    tcc_delete(tcc);
    *out_exit_code = rc;
    return true;
}
#endif

static const char *resolve_tinoc_dir(Arena *arena, const BuildPlan *plan)
{
    if (plan != nullptr && plan->project_root != nullptr &&
        plan->project_root[0] != '\0')
    {
        StrBuilder sb = sb_init(arena);
        sb_append_fmt(&sb, "%s/.tinoc", plan->project_root);
        return sb_to_cstr(&sb, arena);
    }
    return ".tinoc";
}

static u64 hash_stat_meta(u64 h, const char *path, const struct stat *st)
{
    u64 sz     = (u64)st->st_size;
    u64 mt_sec = (u64)st->st_mtime;
    u64 mt_ns  = 0;
#if defined(__APPLE__) && \
    (!defined(_POSIX_C_SOURCE) || defined(_DARWIN_C_SOURCE))
    mt_ns = (u64)st->st_mtimespec.tv_nsec;
#elif defined(_WIN32)
    mt_ns = 0;
#else
    mt_ns = (u64)st->st_mtim.tv_nsec;
#endif
    h = fnv1a_cstr(h, path);
    h = fnv1a_update(h, &sz, sizeof(sz));
    h = fnv1a_update(h, &mt_sec, sizeof(mt_sec));
    h = fnv1a_update(h, &mt_ns, sizeof(mt_ns));
    return h;
}

static u64 hash_file_stream(u64 h, const char *path, bool hash_contents)
{
    struct stat st = {};
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
    {
        return h;
    }
    h = hash_stat_meta(h, path, &st);
    if (hash_contents && st.st_size > 0)
    {
        FILE *fp = fopen(path, "rb");
        if (fp != nullptr)
        {
            char  buf[8192] = {};
            usize rd        = 0;
            while ((rd = fread(buf, 1, sizeof(buf), fp)) > 0)
            {
                h = fnv1a_update(h, buf, rd);
            }
            (void)fclose(fp);
        }
    }
    return h;
}

static bool resolve_local_header(
    const char      *inc_name,
    const char      *input_dir,
    const BuildPlan *plan,
    char            *out_path,
    usize            out_cap
)
{
    if (inc_name[0] == '/')
    {
        if (file_exists(inc_name) &&
            path_fmt_checked(out_path, out_cap, "%s", inc_name))
        {
            return true;
        }
        return false;
    }
    if (input_dir != nullptr && input_dir[0] != '\0' &&
        path_fmt_checked(out_path, out_cap, "%s/%s", input_dir, inc_name) &&
        file_exists(out_path))
    {
        return true;
    }
    if (plan != nullptr)
    {
        const StrVec *flag_lists[2] = {
            &plan->config_c_flags,
            &plan->eff_profile_c_flags,
        };
        for (usize li = 0; li < 2; li++)
        {
            const StrVec *flist = flag_lists[li];
            for (usize i = 0; i < flist->len; i++)
            {
                Str fl  = flist->items[i];
                Str dir = STR_EMPTY;
                if (fl.len >= 2 && fl.ptr[0] == '-' && fl.ptr[1] == 'I')
                {
                    if (fl.len > 2)
                    {
                        dir = str_from_parts(fl.ptr + 2, fl.len - 2);
                    }
                    else if (i + 1 < flist->len)
                    {
                        dir = flist->items[++i];
                    }
                }
                else if ((str_eq_cstr(fl, "-isystem") ||
                          str_eq_cstr(fl, "-iquote")) &&
                         i + 1 < flist->len)
                {
                    dir = flist->items[++i];
                }
                else if (fl.len > 8 && memcmp(fl.ptr, "-isystem", 8) == 0)
                {
                    dir = str_from_parts(fl.ptr + 8, fl.len - 8);
                }
                else if (fl.len > 7 && memcmp(fl.ptr, "-iquote", 7) == 0)
                {
                    dir = str_from_parts(fl.ptr + 7, fl.len - 7);
                }
                else
                {
                    continue;
                }
                if (dir.len == 0)
                {
                    continue;
                }
                if (path_fmt_checked(
                        out_path,
                        out_cap,
                        STR_FMT "/%s",
                        STR_ARG(dir),
                        inc_name
                    ) &&
                    file_exists(out_path))
                {
                    return true;
                }
                if (dir.ptr[0] != '/' && plan->project_root != nullptr &&
                    plan->project_root[0] != '\0' &&
                    path_fmt_checked(
                        out_path,
                        out_cap,
                        "%s/" STR_FMT "/%s",
                        plan->project_root,
                        STR_ARG(dir),
                        inc_name
                    ) &&
                    file_exists(out_path))
                {
                    return true;
                }
            }
        }
    }
    if (file_exists(inc_name) &&
        path_fmt_checked(out_path, out_cap, "%s", inc_name))
    {
        return true;
    }
    return false;
}

enum
{
    MAX_INC_DEPTH   = 16,
    MAX_INC_VISITED = 256,
};

typedef struct
{
    char *paths[MAX_INC_VISITED];
    usize count;
} IncVisited;

static bool inc_visited_add(IncVisited *v, const char *path)
{
    char        canon[PATH_MAX] = {};
    const char *key = realpath(path, canon) != nullptr ? canon : path;
    for (usize i = 0; i < v->count; i++)
    {
        if (strcmp(v->paths[i], key) == 0)
        {
            return false;
        }
    }
    if (v->count >= MAX_INC_VISITED)
    {
        return false;
    }
    usize len  = strlen(key);
    char *copy = (char *)malloc(len + 1);
    if (copy == nullptr)
    {
        return false;
    }
    memcpy(copy, key, len + 1);
    v->paths[v->count++] = copy;
    return true;
}

static void inc_visited_free(IncVisited *v)
{
    for (usize i = 0; i < v->count; i++)
    {
        free(v->paths[i]);
    }
    v->count = 0;
}

static bool extract_quoted_include(
    const char *line,
    usize       line_len,
    char       *out_name,
    usize       out_cap
)
{
    usize p = 0;
    while (p < line_len && (line[p] == ' ' || line[p] == '\t'))
    {
        p++;
    }
    if (p >= line_len || line[p] != '#')
    {
        return false;
    }
    p++;
    while (p < line_len && (line[p] == ' ' || line[p] == '\t'))
    {
        p++;
    }
    if (line_len - p < 7 || memcmp(line + p, "include", 7) != 0)
    {
        return false;
    }
    p += 7;
    while (p < line_len && (line[p] == ' ' || line[p] == '\t'))
    {
        p++;
    }
    if (p >= line_len || line[p] != '"')
    {
        return false;
    }
    p++;
    usize name_start = p;
    while (p < line_len && line[p] != '"')
    {
        p++;
    }
    if (p >= line_len || p == name_start)
    {
        return false;
    }
    usize name_len = p - name_start;
    if (name_len >= out_cap)
    {
        return false;
    }
    memcpy(out_name, line + name_start, name_len);
    out_name[name_len] = '\0';
    return true;
}

static u64 hash_header_recursive(
    u64              h,
    const char      *header_path,
    const BuildPlan *plan,
    IncVisited      *visited,
    int              depth
)
{
    if (depth > MAX_INC_DEPTH || !inc_visited_add(visited, header_path))
    {
        return h;
    }

    h = hash_file_stream(h, header_path, true);

    if (depth >= MAX_INC_DEPTH)
    {
        return h;
    }

    FILE *fp = fopen(header_path, "rb");
    if (fp == nullptr)
    {
        return h;
    }

    char *hdr_dir  = (char *)malloc(PATH_MAX);
    char *inc_name = (char *)malloc(PATH_MAX);
    char *resolved = (char *)malloc(PATH_MAX);
    if (hdr_dir == nullptr || inc_name == nullptr || resolved == nullptr)
    {
        free(hdr_dir);
        free(inc_name);
        free(resolved);
        (void)fclose(fp);
        return h;
    }
    dir_of_path(header_path, hdr_dir, PATH_MAX);

    char line_buf[4096] = {};
    while (fgets(line_buf, (int)sizeof(line_buf), fp) != nullptr)
    {
        usize llen = strlen(line_buf);
        if (extract_quoted_include(line_buf, llen, inc_name, PATH_MAX))
        {
            if (resolve_local_header(
                    inc_name,
                    hdr_dir,
                    plan,
                    resolved,
                    PATH_MAX
                ))
            {
                h = hash_header_recursive(
                    h,
                    resolved,
                    plan,
                    visited,
                    depth + 1
                );
            }
            else
            {
                h = fnv1a_cstr(h, "missing:");
                h = fnv1a_cstr(h, inc_name);
            }
            h = fnv1a_cstr(h, ";");
        }
    }

    free(hdr_dir);
    free(inc_name);
    free(resolved);
    (void)fclose(fp);
    return h;
}

static u64 hash_local_includes(
    u64              h,
    Str              c_src,
    const char      *input_dir,
    const BuildPlan *plan
)
{
    IncVisited visited  = {};
    char      *inc_name = (char *)malloc(PATH_MAX);
    char      *resolved = (char *)malloc(PATH_MAX);
    if (inc_name == nullptr || resolved == nullptr)
    {
        free(inc_name);
        free(resolved);
        return h;
    }

    usize i = 0;
    while (i < c_src.len)
    {
        usize line_start = i;
        while (i < c_src.len && c_src.ptr[i] != '\n')
        {
            i++;
        }
        usize line_end = i;
        if (i < c_src.len && c_src.ptr[i] == '\n')
        {
            i++;
        }

        if (extract_quoted_include(
                c_src.ptr + line_start,
                line_end - line_start,
                inc_name,
                PATH_MAX
            ))
        {
            if (resolve_local_header(
                    inc_name,
                    input_dir,
                    plan,
                    resolved,
                    PATH_MAX
                ))
            {
                h = hash_header_recursive(h, resolved, plan, &visited, 0);
            }
            else
            {
                h = fnv1a_cstr(h, "missing:");
                h = fnv1a_cstr(h, inc_name);
            }
            h = fnv1a_cstr(h, ";");
        }
    }

    free(inc_name);
    free(resolved);
    inc_visited_free(&visited);
    return h;
}

static bool str_is_link_archive_path(Str s)
{
    if (s.len < 3)
    {
        return false;
    }
    if ((s.len >= 2 && memcmp(s.ptr + s.len - 2, ".a", 2) == 0) ||
        (s.len >= 2 && memcmp(s.ptr + s.len - 2, ".o", 2) == 0) ||
        (s.len >= 3 && memcmp(s.ptr + s.len - 3, ".so", 3) == 0) ||
        (s.len >= 6 && memcmp(s.ptr + s.len - 6, ".dylib", 6) == 0))
    {
        return true;
    }
    for (usize i = 0; i + 4 <= s.len; i++)
    {
        if (memcmp(s.ptr + i, ".so.", 4) == 0)
        {
            return true;
        }
    }
    return false;
}

static u64 hash_named_link_lib(u64 h, Str lib_name, const BuildPlan *plan)
{
    if (plan == nullptr || lib_name.len == 0)
    {
        return h;
    }
    static const char *const EXTS[]         = { ".a", ".so", ".dylib" };
    char                     cand[PATH_MAX] = {};
    for (usize i = 0; i < plan->config_c_flags.len; i++)
    {
        Str fl = plan->config_c_flags.items[i];
        if (fl.len < 2 || fl.ptr[0] != '-' || fl.ptr[1] != 'L')
        {
            continue;
        }
        Str dir = STR_EMPTY;
        if (fl.len > 2)
        {
            dir = str_from_parts(fl.ptr + 2, fl.len - 2);
        }
        else if (i + 1 < plan->config_c_flags.len)
        {
            dir = plan->config_c_flags.items[++i];
        }
        if (dir.len == 0)
        {
            continue;
        }
        for (usize ei = 0; ei < sizeof(EXTS) / sizeof(EXTS[0]); ei++)
        {
            if (path_fmt_checked(
                    cand,
                    sizeof(cand),
                    STR_FMT "/lib" STR_FMT "%s",
                    STR_ARG(dir),
                    STR_ARG(lib_name),
                    EXTS[ei]
                ) &&
                file_exists(cand))
            {
                h = hash_file_stream(h, cand, false);
                h = fnv1a_cstr(h, ";");
                return h;
            }
            if (dir.ptr[0] != '/' && plan->project_root != nullptr &&
                plan->project_root[0] != '\0' &&
                path_fmt_checked(
                    cand,
                    sizeof(cand),
                    "%s/" STR_FMT "/lib" STR_FMT "%s",
                    plan->project_root,
                    STR_ARG(dir),
                    STR_ARG(lib_name),
                    EXTS[ei]
                ) &&
                file_exists(cand))
            {
                h = hash_file_stream(h, cand, false);
                h = fnv1a_cstr(h, ";");
                return h;
            }
        }
    }
    return h;
}

static u64
hash_linked_archives(u64 h, const BuildPlan *plan, const StrVec *link_libs)
{
    if (plan != nullptr)
    {
        char cand[PATH_MAX] = {};
        for (usize i = 0; i < plan->config_c_flags.len; i++)
        {
            Str fl = plan->config_c_flags.items[i];
            if (fl.len >= 2 && fl.ptr[0] == '-' && fl.ptr[1] == 'l')
            {
                Str lib = STR_EMPTY;
                if (fl.len > 2)
                {
                    lib = str_from_parts(fl.ptr + 2, fl.len - 2);
                }
                else if (i + 1 < plan->config_c_flags.len)
                {
                    lib = plan->config_c_flags.items[++i];
                }
                h = hash_named_link_lib(h, lib, plan);
            }
            else if (str_is_link_archive_path(fl))
            {
                if ((path_fmt_checked(
                         cand,
                         sizeof(cand),
                         STR_FMT,
                         STR_ARG(fl)
                     ) &&
                     file_exists(cand)) ||
                    (fl.ptr[0] != '/' && plan->project_root != nullptr &&
                     plan->project_root[0] != '\0' &&
                     path_fmt_checked(
                         cand,
                         sizeof(cand),
                         "%s/" STR_FMT,
                         plan->project_root,
                         STR_ARG(fl)
                     ) &&
                     file_exists(cand)))
                {
                    h = hash_file_stream(h, cand, false);
                    h = fnv1a_cstr(h, ";");
                }
            }
        }
    }
    if (link_libs != nullptr)
    {
        for (usize i = 0; i < link_libs->len; i++)
        {
            h = hash_named_link_lib(h, link_libs->items[i], plan);
        }
    }
    return h;
}

static u32 resolve_job_count(const BuildPlan *plan)
{
    if (plan != nullptr && plan->jobs > 0)
    {
        return plan->jobs > 256U ? 256U : plan->jobs;
    }
#ifdef _SC_NPROCESSORS_ONLN
    long n = sysconf(_SC_NPROCESSORS_ONLN);
#else
    long n = 4;
#endif
    if (n < 1)
    {
        return 4U;
    }
    if (n > 64)
    {
        n = 64;
    }
    return (u32)n;
}

static const char *resolve_artifact_out_path(
    Arena           *arena,
    const BuildPlan *plan,
    const char      *input_path,
    const char      *tinoc_dir
)
{
    if (plan->out_path != nullptr)
    {
        return plan->out_path;
    }
    Str        stem = path_stem(input_path);
    StrBuilder ob   = sb_init(arena);
    Str        target_name =
        plan->selected_target_name != nullptr
                   ? str_from_cstr(plan->selected_target_name)
                   : (plan->project_name != nullptr ? str_from_cstr(plan->project_name)
                                                    : stem);
    if (!is_safe_single_segment(target_name))
    {
        diag_fatal(
            DIAG_BUILD,
            "invalid output target name '" STR_FMT "'",
            STR_ARG(target_name)
        );
    }
    const char *eff_prof = effective_profile_name(plan);
    if (!is_safe_single_segment(str_from_cstr(eff_prof)))
    {
        diag_fatal(DIAG_BUILD, "invalid build profile name '%s'", eff_prof);
    }
    if (plan->target_triple != nullptr && plan->target_triple[0] != '\0' &&
        !is_safe_single_segment(str_from_cstr(plan->target_triple)))
    {
        diag_fatal(
            DIAG_BUILD,
            "invalid target triple '%s'",
            plan->target_triple
        );
    }
    if (plan->target_example != nullptr &&
        !is_safe_single_segment(str_from_cstr(plan->target_example)))
    {
        diag_fatal(
            DIAG_BUILD,
            "invalid example name '%s'",
            plan->target_example
        );
    }
    bool tgt_macos = plan->target_os != nullptr
                         ? strcmp(plan->target_os, "macos") == 0
                         : (
#ifdef __APPLE__
                               true
#else
                               false
#endif
                           );
    bool tgt_win = plan->target_os != nullptr
                       ? strcmp(plan->target_os, "windows") == 0
                       : (
#ifdef _WIN32
                             true
#else
                             false
#endif
                         );
    bool tgt_wasi =
        (plan->target_os != nullptr && strcmp(plan->target_os, "wasi") == 0);
    const char *lib_ext = tgt_macos ? ".dylib" : (tgt_win ? ".dll" : ".so");
    const char *bin_ext = tgt_win ? ".exe" : (tgt_wasi ? ".wasm" : "");

    StrBuilder prof_dir_sb = sb_init(arena);
    if (plan->target_triple != nullptr && plan->target_triple[0] != '\0')
    {
        sb_append_fmt(
            &prof_dir_sb,
            "%s/%s",
            plan->target_triple,
            effective_profile_name(plan)
        );
    }
    else
    {
        sb_append_cstr(&prof_dir_sb, effective_profile_name(plan));
    }
    const char *prof_dir = sb_to_cstr(&prof_dir_sb, arena);

    if (plan->artifact_kind == ARTIFACT_STATIC_LIB ||
        plan->artifact_kind == ARTIFACT_SHARED_LIB)
    {
        const char *ext =
            plan->artifact_kind == ARTIFACT_STATIC_LIB ? ".a" : lib_ext;
        if (plan->has_config && plan->project_out_dir != nullptr)
        {
            sb_append_fmt(
                &ob,
                "%s/%s/lib" STR_FMT "%s",
                plan->project_out_dir,
                prof_dir,
                STR_ARG(target_name),
                ext
            );
        }
        else
        {
            sb_append_fmt(&ob, "./lib" STR_FMT "%s", STR_ARG(target_name), ext);
        }
    }
    else if (plan->cmd == CMD_RUN)
    {
        sb_append_fmt(&ob, "%s/bin/", tinoc_dir);
        sb_append_str(&ob, target_name);
        sb_append_cstr(&ob, bin_ext);
    }
    else if (plan->has_config && plan->project_out_dir != nullptr &&
             plan->target_example != nullptr)
    {
        sb_append_fmt(
            &ob,
            "%s/%s/examples/%s%s",
            plan->project_out_dir,
            prof_dir,
            plan->target_example,
            bin_ext
        );
    }
    else if (plan->has_config && plan->project_out_dir != nullptr &&
             (plan->input_path == nullptr || plan->target_bin != nullptr))
    {
        sb_append_fmt(
            &ob,
            "%s/%s/" STR_FMT "%s",
            plan->project_out_dir,
            prof_dir,
            STR_ARG(target_name),
            bin_ext
        );
    }
    else
    {
        sb_append_cstr(&ob, "./");
        sb_append_str(&ob, stem);
        sb_append_cstr(&ob, bin_ext);
    }
    return sb_to_cstr(&ob, arena);
}

static bool flag_takes_value(Str flag)
{
    return str_eq_cstr(flag, "-I") || str_eq_cstr(flag, "-D") ||
           str_eq_cstr(flag, "-U") || str_eq_cstr(flag, "-L") ||
           str_eq_cstr(flag, "-l") || str_eq_cstr(flag, "-isystem") ||
           str_eq_cstr(flag, "-iquote") || str_eq_cstr(flag, "-include") ||
           str_eq_cstr(flag, "-MF") || str_eq_cstr(flag, "-MT") ||
           str_eq_cstr(flag, "-MQ") || str_eq_cstr(flag, "-framework");
}

static bool is_linker_only_flag(Str flag)
{
    if (flag.len >= 2 && flag.ptr[0] == '-' &&
        (flag.ptr[1] == 'l' || flag.ptr[1] == 'L'))
    {
        return true;
    }
    if (flag.len >= 4 && memcmp(flag.ptr, "-Wl,", 4) == 0)
    {
        return true;
    }
    if (str_eq_cstr(flag, "-framework"))
    {
        return true;
    }
    return false;
}

static bool is_link_step_flag(Str flag)
{
    if (flag.len == 0)
    {
        return false;
    }
    if (flag.ptr[0] != '-')
    {
        return true;
    }
    if (is_linker_only_flag(flag))
    {
        return true;
    }
    if (str_eq_cstr(flag, "-pthread") || str_eq_cstr(flag, "-static") ||
        str_eq_cstr(flag, "-rdynamic") || str_eq_cstr(flag, "-s"))
    {
        return true;
    }
    if ((flag.len >= 10 && memcmp(flag.ptr, "-fsanitize", 10) == 0) ||
        (flag.len >= 5 && memcmp(flag.ptr, "-flto", 5) == 0) ||
        (flag.len >= 8 && memcmp(flag.ptr, "-fuse-ld", 8) == 0))
    {
        return true;
    }
    return false;
}

static const char *safe_cli_path(Arena *arena, const char *path)
{
    if (path == nullptr || path[0] != '-')
    {
        return path;
    }
    StrBuilder sb = sb_init(arena);
    sb_append_cstr(&sb, "./");
    sb_append_cstr(&sb, path);
    return sb_to_cstr(&sb, arena);
}

typedef enum
{
    SYSROOT_NONE = 0,
    SYSROOT_MUSL,
    SYSROOT_WASI,
    SYSROOT_GENERIC,
} SysrootKind;

static SysrootKind detect_sysroot_kind(
    const char *sysroot,
    const char *target_os,
    char       *wasi_subdir_out,
    usize       wasi_subdir_cap
)
{
    if (wasi_subdir_out != nullptr && wasi_subdir_cap > 0)
    {
        wasi_subdir_out[0] = '\0';
    }
    if (sysroot == nullptr || sysroot[0] == '\0')
    {
        return SYSROOT_NONE;
    }

    char probe[PATH_MAX] = {};
    if (target_os != nullptr && strcmp(target_os, "wasi") == 0)
    {
        if (path_fmt_checked(
                probe,
                sizeof(probe),
                "%s/lib/wasm32-wasip1/libc.a",
                sysroot
            ) &&
            file_exists(probe))
        {
            if (wasi_subdir_out != nullptr && wasi_subdir_cap > 0)
            {
                (
                    void
                )snprintf(wasi_subdir_out, wasi_subdir_cap, "wasm32-wasip1");
            }
            return SYSROOT_WASI;
        }
        if (path_fmt_checked(
                probe,
                sizeof(probe),
                "%s/lib/wasm32-wasi/libc.a",
                sysroot
            ) &&
            file_exists(probe))
        {
            if (wasi_subdir_out != nullptr && wasi_subdir_cap > 0)
            {
                (void)snprintf(wasi_subdir_out, wasi_subdir_cap, "wasm32-wasi");
            }
            return SYSROOT_WASI;
        }
        return SYSROOT_GENERIC;
    }

    char probe_crt[PATH_MAX] = {};
    if (path_fmt_checked(probe, sizeof(probe), "%s/usr/lib/libc.a", sysroot) &&
        file_exists(probe) &&
        path_fmt_checked(
            probe_crt,
            sizeof(probe_crt),
            "%s/usr/lib/crt1.o",
            sysroot
        ) &&
        file_exists(probe_crt))
    {
        return SYSROOT_MUSL;
    }

    return SYSROOT_GENERIC;
}

static const char *effective_cc_target_triple(
    const BuildPlan *plan,
    SysrootKind      sr_kind,
    const char      *wasi_subdir
)
{
    if (sr_kind == SYSROOT_WASI && wasi_subdir != nullptr &&
        wasi_subdir[0] != '\0')
    {
        return wasi_subdir;
    }
    return plan->target_cc_triple;
}

static void append_sysroot_compile_flags(
    Arena           *arena,
    const BuildPlan *plan,
    SysrootKind      sr_kind,
    const char      *wasi_subdir,
    char           **argv,
    usize           *ac
)
{
    if (plan->target_sysroot == nullptr || plan->target_sysroot[0] == '\0')
    {
        return;
    }
    StrBuilder sb = sb_init(arena);
    sb_append_fmt(&sb, "--sysroot=%s", plan->target_sysroot);
    argv[(*ac)++] = sb_to_cstr(&sb, arena);

    if (sr_kind == SYSROOT_WASI)
    {
        if (wasi_subdir != nullptr && wasi_subdir[0] != '\0')
        {
            char inc_sub[PATH_MAX] = {};
            if (path_fmt_checked(
                    inc_sub,
                    sizeof(inc_sub),
                    "%s/include/%s",
                    plan->target_sysroot,
                    wasi_subdir
                ) &&
                dir_exists(inc_sub))
            {
                argv[(*ac)++] = arena_strdup_mut(arena, "-isystem");
                argv[(*ac)++] = arena_strdup_mut(arena, inc_sub);
            }
        }
        char inc_root[PATH_MAX] = {};
        if (path_fmt_checked(
                inc_root,
                sizeof(inc_root),
                "%s/include",
                plan->target_sysroot
            ) &&
            dir_exists(inc_root))
        {
            argv[(*ac)++] = arena_strdup_mut(arena, "-isystem");
            argv[(*ac)++] = arena_strdup_mut(arena, inc_root);
        }
    }
    else if (sr_kind == SYSROOT_MUSL)
    {
        char inc_usr[PATH_MAX] = {};
        if (path_fmt_checked(
                inc_usr,
                sizeof(inc_usr),
                "%s/usr/include",
                plan->target_sysroot
            ) &&
            dir_exists(inc_usr))
        {
            argv[(*ac)++] = arena_strdup_mut(arena, "-isystem");
            argv[(*ac)++] = arena_strdup_mut(arena, inc_usr);
        }
    }
}

static bool should_skip_sysroot_link_lib(SysrootKind sr_kind, Str lib)
{
    if (sr_kind == SYSROOT_WASI)
    {
        return str_eq_cstr(lib, "pthread") || str_eq_cstr(lib, "dl") ||
               str_eq_cstr(lib, "rt");
    }
    return false;
}

static bool should_skip_target_link_lib(
    const char *target_os,
    SysrootKind sr_kind,
    Str         lib
)
{
    if (should_skip_sysroot_link_lib(sr_kind, lib))
    {
        return true;
    }
    bool is_win = (target_os != nullptr && strcmp(target_os, "windows") == 0);
#ifdef _WIN32
    if (target_os == nullptr || target_os[0] == '\0')
    {
        is_win = true;
    }
#endif
    if (is_win && str_eq_cstr(lib, "m"))
    {
        return true;
    }
    return false;
}

static void append_sysroot_link_prefix(
    Arena           *arena,
    const BuildPlan *plan,
    SysrootKind      sr_kind,
    const char      *wasi_subdir,
    char           **argv,
    usize           *ac
)
{
    if (plan->target_sysroot == nullptr || plan->target_sysroot[0] == '\0')
    {
        return;
    }
    argv[(*ac)++] = arena_strdup_mut(arena, "-fuse-ld=lld");

    if (sr_kind == SYSROOT_MUSL && plan->artifact_kind == ARTIFACT_BIN)
    {
        argv[(*ac)++] = arena_strdup_mut(arena, "-static");
        argv[(*ac)++] = arena_strdup_mut(arena, "-nostdlib");

        StrBuilder lb = sb_init(arena);
        sb_append_fmt(&lb, "-L%s/usr/lib", plan->target_sysroot);
        argv[(*ac)++] = sb_to_cstr(&lb, arena);

        StrBuilder c1 = sb_init(arena);
        sb_append_fmt(&c1, "%s/usr/lib/crt1.o", plan->target_sysroot);
        argv[(*ac)++] = sb_to_cstr(&c1, arena);

        char crti[PATH_MAX] = {};
        if (path_fmt_checked(
                crti,
                sizeof(crti),
                "%s/usr/lib/crti.o",
                plan->target_sysroot
            ) &&
            file_exists(crti))
        {
            argv[(*ac)++] = arena_strdup_mut(arena, crti);
        }
    }
    else if (sr_kind == SYSROOT_WASI && plan->artifact_kind == ARTIFACT_BIN)
    {
        argv[(*ac)++] = arena_strdup_mut(arena, "-nostdlib");

        StrBuilder lb = sb_init(arena);
        sb_append_fmt(&lb, "-L%s/lib/%s", plan->target_sysroot, wasi_subdir);
        argv[(*ac)++] = sb_to_cstr(&lb, arena);

        StrBuilder c1 = sb_init(arena);
        sb_append_fmt(
            &c1,
            "%s/lib/%s/crt1.o",
            plan->target_sysroot,
            wasi_subdir
        );
        argv[(*ac)++] = sb_to_cstr(&c1, arena);
    }
}

static void append_sysroot_link_suffix(
    Arena           *arena,
    const BuildPlan *plan,
    SysrootKind      sr_kind,
    const char      *wasi_subdir,
    char           **argv,
    usize           *ac
)
{
    if (plan->target_sysroot == nullptr || plan->target_sysroot[0] == '\0' ||
        plan->artifact_kind != ARTIFACT_BIN)
    {
        return;
    }

    if (sr_kind == SYSROOT_MUSL)
    {
        StrBuilder libc = sb_init(arena);
        sb_append_fmt(&libc, "%s/usr/lib/libc.a", plan->target_sysroot);
        argv[(*ac)++] = sb_to_cstr(&libc, arena);

        char rt[PATH_MAX] = {};
        if (path_fmt_checked(
                rt,
                sizeof(rt),
                "%s/usr/lib/libclang_rt.builtins.a",
                plan->target_sysroot
            ) &&
            file_exists(rt))
        {
            argv[(*ac)++] = arena_strdup_mut(arena, rt);
        }

        char crtn[PATH_MAX] = {};
        if (path_fmt_checked(
                crtn,
                sizeof(crtn),
                "%s/usr/lib/crtn.o",
                plan->target_sysroot
            ) &&
            file_exists(crtn))
        {
            argv[(*ac)++] = arena_strdup_mut(arena, crtn);
        }
    }
    else if (sr_kind == SYSROOT_WASI)
    {
        StrBuilder libc = sb_init(arena);
        sb_append_fmt(
            &libc,
            "%s/lib/%s/libc.a",
            plan->target_sysroot,
            wasi_subdir
        );
        argv[(*ac)++] = sb_to_cstr(&libc, arena);

        char rt[PATH_MAX] = {};
        if ((path_fmt_checked(
                 rt,
                 sizeof(rt),
                 "%s/lib/%s/libclang_rt.builtins-wasm32.a",
                 plan->target_sysroot,
                 wasi_subdir
             ) &&
             file_exists(rt)) ||
            (path_fmt_checked(
                 rt,
                 sizeof(rt),
                 "%s/lib/libclang_rt.builtins-wasm32.a",
                 plan->target_sysroot
             ) &&
             file_exists(rt)))
        {
            argv[(*ac)++] = arena_strdup_mut(arena, rt);
        }
    }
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
    Str         stem      = path_stem(input_path);
    const char *cc        = resolve_cc(plan);
    const char *tinoc_dir = resolve_tinoc_dir(arena, plan);
    const char *out_path =
        resolve_artifact_out_path(arena, plan, input_path, tinoc_dir);

    // Content hash: compiler identity + generated C + CC + c_std + profile +
    // c_flags + out + links + transitive headers + linked archives
    u64 h = fnv1a_init();
    h     = fnv1a_cstr(h, "tinoc:" TINOC_VERSION ":" __DATE__ ":" __TIME__ ";");
#ifdef TINOC_HAS_LIBTCC
    h = fnv1a_cstr(h, "libtcc=1;");
#else
    h = fnv1a_cstr(h, "libtcc=0;");
#endif
    h = fnv1a_update(h, c_src.ptr, c_src.len);
    h = fnv1a_cstr(h, cc);
    if (strchr(cc, '/') != nullptr)
    {
        h = hash_file_stream(h, cc, false);
    }
    h = fnv1a_cstr(h, ";");
    h = fnv1a_cstr(h, plan->c_std != nullptr ? plan->c_std : "c11");
    h = fnv1a_cstr(h, ";");
    if (plan->target_cc_triple != nullptr)
    {
        h = fnv1a_cstr(h, "tgt:");
        h = fnv1a_cstr(h, plan->target_cc_triple);
        h = fnv1a_cstr(h, ";");
    }
    if (plan->target_sysroot != nullptr)
    {
        h = fnv1a_cstr(h, "sysroot:");
        h = fnv1a_cstr(h, plan->target_sysroot);
        h = fnv1a_cstr(h, ";");
    }
    h = fnv1a_cstr(h, effective_profile_name(plan));
    h = fnv1a_cstr(h, ";");
    h = fnv1a_cstr(h, opt_level_flag(plan->eff_opt));
    h = fnv1a_cstr(h, plan->eff_debug_info ? ";g=1;" : ";g=0;");
    h = fnv1a_cstr(
        h,
        lto_mode_flag(plan->eff_lto) != nullptr ? lto_mode_flag(plan->eff_lto)
                                                : "lto=0"
    );
    h = fnv1a_cstr(h, plan->eff_strip ? ";strip=1;" : ";strip=0;");
    for (usize i = 0; i < plan->eff_profile_c_flags.len; i++)
    {
        h = fnv1a_update(
            h,
            plan->eff_profile_c_flags.items[i].ptr,
            plan->eff_profile_c_flags.items[i].len
        );
        h = fnv1a_cstr(h, ";");
    }
    for (usize i = 0; i < plan->active_features.len; i++)
    {
        h = fnv1a_cstr(h, "feat:");
        h = fnv1a_update(
            h,
            plan->active_features.items[i].ptr,
            plan->active_features.items[i].len
        );
        h = fnv1a_cstr(h, ";");
    }
    h = fnv1a_cstr(
        h,
        plan->artifact_kind == ARTIFACT_STATIC_LIB
            ? "static_lib"
            : (plan->artifact_kind == ARTIFACT_SHARED_LIB ? "shared_lib"
                                                          : "bin")
    );
    h = fnv1a_cstr(h, ";");
    h = fnv1a_cstr(h, out_path);
    h = fnv1a_cstr(h, ";");
    for (usize i = 0; i < plan->config_c_flags.len; i++)
    {
        h = fnv1a_update(
            h,
            plan->config_c_flags.items[i].ptr,
            plan->config_c_flags.items[i].len
        );
        h = fnv1a_cstr(h, ";");
    }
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

    char inc_input_dir[PATH_MAX] = {};
    dir_of_path(input_path, inc_input_dir, sizeof(inc_input_dir));
    h = hash_local_includes(h, c_src, inc_input_dir, plan);
    for (usize i = 0; i < plan->config_c_sources.len; i++)
    {
        const char *cs_path =
            arena_push_cstr(arena, plan->config_c_sources.items[i]);
        if (!file_exists(cs_path))
        {
            char title_buf[256] = {};
            (void)snprintf(
                title_buf,
                sizeof(title_buf),
                "C source file not found: '%s'",
                cs_path
            );
            Diag d = {
                .stage = DIAG_BUILD,
                .title = title_buf,
                .help  = "check 'build.c_sources' / 'target.*.c_sources' in "
                         "tinoc.tncc",
            };
            diag_emit(&d);
        }
        h                            = fnv1a_cstr(h, "csrc:");
        h                            = fnv1a_cstr(h, cs_path);
        h                            = fnv1a_cstr(h, ";");
        const char *cs_text          = read_file_text(arena, cs_path);
        Str         cs_str           = str_from_cstr(cs_text);
        char        cs_dir[PATH_MAX] = {};
        dir_of_path(cs_path, cs_dir, sizeof(cs_dir));
        h = hash_local_includes(h, cs_str, cs_dir, plan);
        h = fnv1a_update(h, cs_str.ptr, cs_str.len);
        h = fnv1a_cstr(h, ";");
    }
    h = hash_linked_archives(h, plan, link_libs);

    char hex[17] = {};
    (void)snprintf(hex, sizeof(hex), "%016llx", (unsigned long long)h);

    u64 path_h = fnv1a_cstr(fnv1a_init(), out_path);

    StrBuilder gb = sb_init(arena);
    sb_append_fmt(
        &gb,
        "%s/gen/" STR_FMT "_%08x.c",
        tinoc_dir,
        STR_ARG(stem),
        (unsigned int)(path_h & 0xFFFFFFFFU)
    );
    const char *gen_c_path = sb_to_cstr(&gb, arena);

    StrBuilder hb = sb_init(arena);
    sb_append_fmt(
        &hb,
        "%s/cache/" STR_FMT "_%08x.hash",
        tinoc_dir,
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

    if (is_builtin_cc(cc))
    {
#ifdef TINOC_HAS_LIBTCC
        build_with_libtcc(
            arena,
            plan,
            input_path,
            out_path,
            c_src,
            link_libs,
            times
        );
        write_file_bytes(hash_path, hex, 16);
        return out_path;
#else
        Diag d = {
            .stage = DIAG_BUILD,
            .title = "built-in libtcc backend is not enabled in this build",
            .help  = "rebuild tinoc with '-DTINOC_HAS_LIBTCC -ltcc' or use "
                     "'--cc clang'",
        };
        diag_emit(&d);
#endif
    }

    write_file_bytes(gen_c_path, c_src.ptr, c_src.len);
    ensure_parent_dir(out_path);

    usize extra_libs = link_libs != nullptr ? link_libs->len : 0;
    usize extra_flags =
        plan->config_c_flags.len + plan->eff_profile_c_flags.len;
    char        wasi_subdir[64] = {};
    SysrootKind sr_kind         = detect_sysroot_kind(
        plan->target_sysroot,
        plan->target_os,
        wasi_subdir,
        sizeof(wasi_subdir)
    );
    const char *cc_tgt = effective_cc_target_triple(plan, sr_kind, wasi_subdir);

    usize  extra_csrcs = plan->config_c_sources.len * 2;
    char **cc_argv     = arena_push_array(
        arena,
        char *,
        56 + extra_libs + extra_flags + extra_csrcs
    );
    usize ac = 0;

    cc_argv[ac++] = arena_strdup_mut(arena, cc);
    if (is_tcc_compiler(cc))
    {
        cc_argv[ac++] = arena_strdup_mut(arena, "-w");
        if (plan->profile == PROF_DEBUG)
        {
            cc_argv[ac++] = arena_strdup_mut(arena, "-g");
        }
        else
        {
            cc_argv[ac++] = arena_strdup_mut(arena, "-DNDEBUG");
            cc_argv[ac++] = arena_strdup_mut(arena, "-DTINOC_RELEASE");
        }
    }
    else
    {
        if (cc_tgt != nullptr && cc_tgt[0] != '\0')
        {
            StrBuilder tb = sb_init(arena);
            sb_append_fmt(&tb, "--target=%s", cc_tgt);
            cc_argv[ac++] = sb_to_cstr(&tb, arena);
        }
        append_sysroot_compile_flags(
            arena,
            plan,
            sr_kind,
            wasi_subdir,
            cc_argv,
            &ac
        );
        const char *std_flag =
            (plan->c_std != nullptr && strcmp(plan->c_std, "c23") == 0)
                ? "-std=c23"
                : "-std=c11";
        cc_argv[ac++] = arena_strdup_mut(arena, std_flag);
        cc_argv[ac++] = arena_strdup_mut(arena, "-Wall");
        cc_argv[ac++] = arena_strdup_mut(arena, "-Wextra");
        cc_argv[ac++] = arena_strdup_mut(arena, "-Wno-unused-variable");
        cc_argv[ac++] = arena_strdup_mut(arena, "-Wno-unused-const-variable");
        cc_argv[ac++] = arena_strdup_mut(arena, "-Wno-unused-but-set-variable");
        cc_argv[ac++] = arena_strdup_mut(arena, "-Wno-pointer-sign");

        cc_argv[ac++] = arena_strdup_mut(arena, opt_level_flag(plan->eff_opt));
        if (plan->eff_debug_info)
        {
            cc_argv[ac++] = arena_strdup_mut(arena, "-g");
        }
        if (plan->eff_is_release)
        {
            cc_argv[ac++] = arena_strdup_mut(arena, "-DNDEBUG");
            cc_argv[ac++] = arena_strdup_mut(arena, "-DTINOC_RELEASE");
        }
        const char *lto_fl = lto_mode_flag(plan->eff_lto);
        if (lto_fl != nullptr)
        {
            cc_argv[ac++] = arena_strdup_mut(arena, lto_fl);
        }
        if (plan->eff_strip && plan->artifact_kind != ARTIFACT_STATIC_LIB)
        {
#ifdef __APPLE__
            cc_argv[ac++] = arena_strdup_mut(arena, "-Wl,-S");
#else
            cc_argv[ac++] = arena_strdup_mut(arena, "-s");
#endif
        }
    }

    char input_dir[PATH_MAX] = {};
    dir_of_path(input_path, input_dir, sizeof(input_dir));

    StrBuilder ib = sb_init(arena);
    sb_append_fmt(&ib, "-I%s", input_dir);
    cc_argv[ac++] = sb_to_cstr(&ib, arena);

    for (usize i = 0; i < plan->config_c_flags.len; i++)
    {
        cc_argv[ac++] = arena_strdup_mut(
            arena,
            arena_push_cstr(arena, plan->config_c_flags.items[i])
        );
    }
    for (usize i = 0; i < plan->eff_profile_c_flags.len; i++)
    {
        cc_argv[ac++] = arena_strdup_mut(
            arena,
            arena_push_cstr(arena, plan->eff_profile_c_flags.items[i])
        );
    }

    const char *obj_path = nullptr;
    if (plan->artifact_kind == ARTIFACT_STATIC_LIB)
    {
        StrBuilder ob_path = sb_init(arena);
        sb_append_fmt(
            &ob_path,
            "%s/obj/" STR_FMT "_%08x.o",
            tinoc_dir,
            STR_ARG(stem),
            (unsigned int)(path_h & 0xFFFFFFFFU)
        );
        obj_path = sb_to_cstr(&ob_path, arena);
        ensure_parent_dir(obj_path);
        if (!is_tcc_compiler(cc))
        {
            cc_argv[ac++] = arena_strdup_mut(arena, "-fPIC");
        }
        cc_argv[ac++] = arena_strdup_mut(arena, "-c");
        cc_argv[ac++] =
            arena_strdup_mut(arena, safe_cli_path(arena, gen_c_path));
        cc_argv[ac++] = arena_strdup_mut(arena, "-o");
        cc_argv[ac++] = arena_strdup_mut(arena, safe_cli_path(arena, obj_path));
        cc_argv[ac]   = nullptr;
    }
    else if (plan->artifact_kind == ARTIFACT_SHARED_LIB)
    {
        if (!is_tcc_compiler(cc))
        {
            cc_argv[ac++] = arena_strdup_mut(arena, "-fPIC");
        }
#ifdef __APPLE__
        cc_argv[ac++] = arena_strdup_mut(arena, "-dynamiclib");
#else
        cc_argv[ac++] = arena_strdup_mut(arena, "-shared");
#endif
        for (usize i = 0; i < plan->config_c_sources.len; i++)
        {
            const char *cs_path =
                arena_push_cstr(arena, plan->config_c_sources.items[i]);
            char cs_dir[PATH_MAX] = {};
            dir_of_path(cs_path, cs_dir, sizeof(cs_dir));
            StrBuilder cib = sb_init(arena);
            sb_append_fmt(&cib, "-I%s", cs_dir);
            cc_argv[ac++] = sb_to_cstr(&cib, arena);
        }
        cc_argv[ac++] =
            arena_strdup_mut(arena, safe_cli_path(arena, gen_c_path));
        for (usize i = 0; i < plan->config_c_sources.len; i++)
        {
            const char *cs_path =
                arena_push_cstr(arena, plan->config_c_sources.items[i]);
            cc_argv[ac++] =
                arena_strdup_mut(arena, safe_cli_path(arena, cs_path));
        }
        if (link_libs != nullptr)
        {
            for (usize i = 0; i < link_libs->len; i++)
            {
                if (should_skip_target_link_lib(
                        plan->target_os,
                        SYSROOT_NONE,
                        link_libs->items[i]
                    ))
                {
                    continue;
                }
                StrBuilder lb = sb_init(arena);
                sb_append_cstr(&lb, "-l");
                sb_append_str(&lb, link_libs->items[i]);
                cc_argv[ac++] = sb_to_cstr(&lb, arena);
            }
        }
        cc_argv[ac++] = arena_strdup_mut(arena, "-o");
        cc_argv[ac++] = arena_strdup_mut(arena, safe_cli_path(arena, out_path));
        cc_argv[ac]   = nullptr;
    }
    else
    {
        for (usize i = 0; i < plan->config_c_sources.len; i++)
        {
            const char *cs_path =
                arena_push_cstr(arena, plan->config_c_sources.items[i]);
            char cs_dir[PATH_MAX] = {};
            dir_of_path(cs_path, cs_dir, sizeof(cs_dir));
            StrBuilder cib = sb_init(arena);
            sb_append_fmt(&cib, "-I%s", cs_dir);
            cc_argv[ac++] = sb_to_cstr(&cib, arena);
        }
        if (!is_tcc_compiler(cc))
        {
            append_sysroot_link_prefix(
                arena,
                plan,
                sr_kind,
                wasi_subdir,
                cc_argv,
                &ac
            );
        }
        cc_argv[ac++] =
            arena_strdup_mut(arena, safe_cli_path(arena, gen_c_path));
        for (usize i = 0; i < plan->config_c_sources.len; i++)
        {
            const char *cs_path =
                arena_push_cstr(arena, plan->config_c_sources.items[i]);
            cc_argv[ac++] =
                arena_strdup_mut(arena, safe_cli_path(arena, cs_path));
        }
        if (link_libs != nullptr)
        {
            for (usize i = 0; i < link_libs->len; i++)
            {
                if (should_skip_target_link_lib(
                        plan->target_os,
                        sr_kind,
                        link_libs->items[i]
                    ))
                {
                    continue;
                }
                StrBuilder lb = sb_init(arena);
                sb_append_cstr(&lb, "-l");
                sb_append_str(&lb, link_libs->items[i]);
                cc_argv[ac++] = sb_to_cstr(&lb, arena);
            }
        }
        if (!is_tcc_compiler(cc))
        {
            append_sysroot_link_suffix(
                arena,
                plan,
                sr_kind,
                wasi_subdir,
                cc_argv,
                &ac
            );
        }
        cc_argv[ac++] = arena_strdup_mut(arena, "-o");
        cc_argv[ac++] = arena_strdup_mut(arena, safe_cli_path(arena, out_path));
        cc_argv[ac]   = nullptr;
    }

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
            "failed to invoke C compiler '%s'",
            cc
        );
        Diag d = {
            .stage = DIAG_BUILD,
            .title = title_buf,
            .help  = "set --cc <compiler> or $CC to a valid C11 compiler "
                     "(e.g. clang, gcc, tcc)",
        };
        diag_emit(&d);
    }

    if (cc_code != 0)
    {
        char note_buf[160] = {};
        (void)snprintf(
            note_buf,
            sizeof(note_buf),
            "generated C11 source saved at '%s'",
            gen_c_path
        );
        Diag d = {
            .stage = DIAG_BUILD,
            .title = "C11 backend compilation failed",
            .note  = note_buf,
            .help  = "re-run with '--verbose' to inspect the compiler command",
        };
        diag_emit(&d);
    }

    if (plan->artifact_kind == ARTIFACT_STATIC_LIB)
    {
        const char *ar_bin = getenv("AR");
        if (ar_bin == nullptr || ar_bin[0] == '\0')
        {
            ar_bin = "ar";
        }
        usize        cs_n = plan->config_c_sources.len;
        const char **extra_objs =
            cs_n > 0 ? arena_push_array(arena, const char *, cs_n) : nullptr;
        for (usize ci = 0; ci < cs_n; ci++)
        {
            const char *cs_path =
                arena_push_cstr(arena, plan->config_c_sources.items[ci]);
            char cs_dir[PATH_MAX] = {};
            dir_of_path(cs_path, cs_dir, sizeof(cs_dir));
            StrBuilder cob = sb_init(arena);
            sb_append_fmt(
                &cob,
                "%s/obj/" STR_FMT "_%08x_csrc_%zu.o",
                tinoc_dir,
                STR_ARG(stem),
                (unsigned int)(path_h & 0xFFFFFFFFU),
                ci
            );
            extra_objs[ci] = sb_to_cstr(&cob, arena);
            ensure_parent_dir(extra_objs[ci]);

            char **cs_argv = arena_push_array(arena, char *, 48 + extra_flags);
            usize  cac     = 0;
            cs_argv[cac++] = arena_strdup_mut(arena, cc);
            if (!is_tcc_compiler(cc))
            {
                if (cc_tgt != nullptr && cc_tgt[0] != '\0')
                {
                    StrBuilder tb = sb_init(arena);
                    sb_append_fmt(&tb, "--target=%s", cc_tgt);
                    cs_argv[cac++] = sb_to_cstr(&tb, arena);
                }
                append_sysroot_compile_flags(
                    arena,
                    plan,
                    sr_kind,
                    wasi_subdir,
                    cs_argv,
                    &cac
                );
                const char *std_flag =
                    (plan->c_std != nullptr && strcmp(plan->c_std, "c23") == 0)
                        ? "-std=c23"
                        : "-std=c11";
                cs_argv[cac++] = arena_strdup_mut(arena, std_flag);
                cs_argv[cac++] =
                    arena_strdup_mut(arena, opt_level_flag(plan->eff_opt));
                if (plan->eff_debug_info)
                {
                    cs_argv[cac++] = arena_strdup_mut(arena, "-g");
                }
                if (plan->eff_is_release)
                {
                    cs_argv[cac++] = arena_strdup_mut(arena, "-DNDEBUG");
                    cs_argv[cac++] = arena_strdup_mut(arena, "-DTINOC_RELEASE");
                }
                const char *lto_fl = lto_mode_flag(plan->eff_lto);
                if (lto_fl != nullptr)
                {
                    cs_argv[cac++] = arena_strdup_mut(arena, lto_fl);
                }
                cs_argv[cac++] = arena_strdup_mut(arena, "-fPIC");
            }
            StrBuilder cib1 = sb_init(arena);
            sb_append_fmt(&cib1, "-I%s", cs_dir);
            cs_argv[cac++]  = sb_to_cstr(&cib1, arena);
            StrBuilder cib2 = sb_init(arena);
            sb_append_fmt(&cib2, "-I%s", input_dir);
            cs_argv[cac++] = sb_to_cstr(&cib2, arena);
            for (usize fi = 0; fi < plan->config_c_flags.len; fi++)
            {
                Str  f = plan->config_c_flags.items[fi];
                bool has_value =
                    flag_takes_value(f) && (fi + 1 < plan->config_c_flags.len);
                if (!is_linker_only_flag(f))
                {
                    cs_argv[cac++] =
                        arena_strdup_mut(arena, arena_push_cstr(arena, f));
                    if (has_value)
                    {
                        cs_argv[cac++] = arena_strdup_mut(
                            arena,
                            arena_push_cstr(
                                arena,
                                plan->config_c_flags.items[++fi]
                            )
                        );
                    }
                }
                else if (has_value)
                {
                    fi++;
                }
            }
            for (usize fi = 0; fi < plan->eff_profile_c_flags.len; fi++)
            {
                Str  f         = plan->eff_profile_c_flags.items[fi];
                bool has_value = flag_takes_value(f) &&
                                 (fi + 1 < plan->eff_profile_c_flags.len);
                if (!is_linker_only_flag(f))
                {
                    cs_argv[cac++] =
                        arena_strdup_mut(arena, arena_push_cstr(arena, f));
                    if (has_value)
                    {
                        cs_argv[cac++] = arena_strdup_mut(
                            arena,
                            arena_push_cstr(
                                arena,
                                plan->eff_profile_c_flags.items[++fi]
                            )
                        );
                    }
                }
                else if (has_value)
                {
                    fi++;
                }
            }
            cs_argv[cac++] = arena_strdup_mut(arena, "-c");
            cs_argv[cac++] =
                arena_strdup_mut(arena, safe_cli_path(arena, cs_path));
            cs_argv[cac++] = arena_strdup_mut(arena, "-o");
            cs_argv[cac++] =
                arena_strdup_mut(arena, safe_cli_path(arena, extra_objs[ci]));
            cs_argv[cac] = nullptr;

            double tc0     = now_ms();
            int    cs_code = 0;
            bool   cs_ok   = run_process(cs_argv, &cs_code);
            times->cc_ms += (now_ms() - tc0);
            if (!cs_ok || cs_code != 0)
            {
                Diag d = {
                    .stage = DIAG_BUILD,
                    .title = "failed to compile native C source file",
                    .note  = cs_path,
                    .help  = "re-run with '--verbose' to inspect flags",
                };
                diag_emit(&d);
            }
        }

        char out_dir_buf[PATH_MAX] = {};
        dir_of_path(out_path, out_dir_buf, sizeof(out_dir_buf));
        char tmp_ar_dir[PATH_MAX] = {};
        if (!path_fmt_checked(
                tmp_ar_dir,
                sizeof(tmp_ar_dir),
                "%s/.tinoc_ar_XXXXXX",
                out_dir_buf
            ) ||
            mkdtemp(tmp_ar_dir) == nullptr)
        {
            diag_fatal(
                DIAG_BUILD,
                "failed to create temporary archive directory for '%s'",
                out_path
            );
        }
        char tmp_ar_path[PATH_MAX] = {};
        if (!path_fmt_checked(
                tmp_ar_path,
                sizeof(tmp_ar_path),
                "%s/lib.a",
                tmp_ar_dir
            ))
        {
            (void)rmdir(tmp_ar_dir);
            diag_fatal(DIAG_BUILD, "temporary archive path too long");
        }

        char **ar_argv = arena_push_array(arena, char *, 5 + cs_n);
        usize  aac     = 0;
        ar_argv[aac++] = arena_strdup_mut(arena, ar_bin);
        ar_argv[aac++] = arena_strdup_mut(arena, "rcs");
        ar_argv[aac++] = arena_strdup_mut(arena, tmp_ar_path);
        ar_argv[aac++] =
            arena_strdup_mut(arena, safe_cli_path(arena, obj_path));
        for (usize ci = 0; ci < cs_n; ci++)
        {
            ar_argv[aac++] =
                arena_strdup_mut(arena, safe_cli_path(arena, extra_objs[ci]));
        }
        ar_argv[aac]   = nullptr;
        double ta0     = now_ms();
        int    ar_code = 0;
        bool   ar_ok   = run_process(ar_argv, &ar_code);
        double ta1     = now_ms();
        times->cc_ms += (ta1 - ta0);
        if (!ar_ok || ar_code != 0)
        {
            (void)unlink(tmp_ar_path);
            (void)rmdir(tmp_ar_dir);
            Diag d = {
                .stage = DIAG_BUILD,
                .title = "failed to create static library archive with 'ar'",
                .help =
                    "ensure 'ar' (binutils/llvm-ar) is installed or set $AR",
            };
            diag_emit(&d);
        }
        if (rename(tmp_ar_path, out_path) != 0)
        {
            int saved_errno = errno;
            (void)unlink(tmp_ar_path);
            (void)rmdir(tmp_ar_dir);
            diag_fatal(
                DIAG_BUILD,
                "failed to replace static library '%s': %s",
                out_path,
                strerror(saved_errno)
            );
        }
        (void)rmdir(tmp_ar_dir);
    }

    write_file_bytes(hash_path, hex, 16);
    return out_path;
}

static const char *build_native_modular(
    Arena                      *arena,
    const BuildPlan            *plan,
    const char                 *input_path,
    const CodegenModularResult *mod_res,
    const StrVec               *link_libs,
    StageTimes                 *times
)
{
    const char *cc        = resolve_cc(plan);
    const char *tinoc_dir = resolve_tinoc_dir(arena, plan);
    const char *out_path =
        resolve_artifact_out_path(arena, plan, input_path, tinoc_dir);

    char input_dir[PATH_MAX] = {};
    dir_of_path(input_path, input_dir, sizeof(input_dir));

    // Base hash shared across all compilation units
    u64 base_h = fnv1a_init();
    base_h     = fnv1a_cstr(
        base_h,
        "tinoc:v2:" TINOC_VERSION ":" __DATE__ ":" __TIME__ ";"
    );
    base_h = fnv1a_cstr(base_h, cc);
    if (strchr(cc, '/') != nullptr)
    {
        base_h = hash_file_stream(base_h, cc, false);
    }
    base_h = fnv1a_cstr(base_h, ";");
    base_h = fnv1a_cstr(base_h, plan->c_std != nullptr ? plan->c_std : "c11");
    base_h = fnv1a_cstr(base_h, ";");
    if (plan->target_cc_triple != nullptr)
    {
        base_h = fnv1a_cstr(base_h, "tgt:");
        base_h = fnv1a_cstr(base_h, plan->target_cc_triple);
        base_h = fnv1a_cstr(base_h, ";");
    }
    if (plan->target_sysroot != nullptr)
    {
        base_h = fnv1a_cstr(base_h, "sysroot:");
        base_h = fnv1a_cstr(base_h, plan->target_sysroot);
        base_h = fnv1a_cstr(base_h, ";");
    }
    base_h = fnv1a_cstr(base_h, effective_profile_name(plan));
    base_h = fnv1a_cstr(base_h, ";");
    base_h = fnv1a_cstr(base_h, opt_level_flag(plan->eff_opt));
    base_h = fnv1a_cstr(base_h, plan->eff_debug_info ? ";g=1;" : ";g=0;");
    base_h = fnv1a_cstr(
        base_h,
        lto_mode_flag(plan->eff_lto) != nullptr ? lto_mode_flag(plan->eff_lto)
                                                : "lto=0"
    );
    base_h = fnv1a_cstr(base_h, ";");
    for (usize i = 0; i < plan->eff_profile_c_flags.len; i++)
    {
        Str  f = plan->eff_profile_c_flags.items[i];
        bool has_value =
            flag_takes_value(f) && (i + 1 < plan->eff_profile_c_flags.len);
        if (!is_linker_only_flag(f))
        {
            base_h = fnv1a_update(base_h, f.ptr, f.len);
            base_h = fnv1a_cstr(base_h, ";");
            if (has_value)
            {
                Str v  = plan->eff_profile_c_flags.items[++i];
                base_h = fnv1a_update(base_h, v.ptr, v.len);
                base_h = fnv1a_cstr(base_h, ";");
            }
        }
        else if (has_value)
        {
            i++;
        }
    }
    for (usize i = 0; i < plan->active_features.len; i++)
    {
        base_h = fnv1a_cstr(base_h, "feat:");
        base_h = fnv1a_update(
            base_h,
            plan->active_features.items[i].ptr,
            plan->active_features.items[i].len
        );
        base_h = fnv1a_cstr(base_h, ";");
    }
    base_h = fnv1a_cstr(
        base_h,
        plan->artifact_kind == ARTIFACT_STATIC_LIB
            ? "static_lib"
            : (plan->artifact_kind == ARTIFACT_SHARED_LIB ? "shared_lib"
                                                          : "bin")
    );
    base_h = fnv1a_cstr(base_h, ";");
    for (usize i = 0; i < plan->config_c_flags.len; i++)
    {
        Str  f = plan->config_c_flags.items[i];
        bool has_value =
            flag_takes_value(f) && (i + 1 < plan->config_c_flags.len);
        if (!is_linker_only_flag(f))
        {
            base_h = fnv1a_update(base_h, f.ptr, f.len);
            base_h = fnv1a_cstr(base_h, ";");
            if (has_value)
            {
                Str v  = plan->config_c_flags.items[++i];
                base_h = fnv1a_update(base_h, v.ptr, v.len);
                base_h = fnv1a_cstr(base_h, ";");
            }
        }
        else if (has_value)
        {
            i++;
        }
    }
    // Native C sources do not depend on `_tnc_common.h`, so edits to `.tnc`
    // files never force recompiling unchanged `c_sources`.
    u64 csrc_base_h = base_h;
    base_h = hash_local_includes(base_h, mod_res->common_h, input_dir, plan);
    base_h = fnv1a_update(base_h, mod_res->common_h.ptr, mod_res->common_h.len);

    char common_hex[17] = {};
    (void)snprintf(
        common_hex,
        sizeof(common_hex),
        "%016llx",
        (unsigned long long)base_h
    );

    usize        tn_count  = mod_res->unit_count;
    usize        cs_count  = plan->config_c_sources.len;
    usize        n         = tn_count + cs_count;
    const char **obj_paths = arena_push_array(arena, const char *, n);
    bool        *is_cached = arena_push_array(arena, bool, n);
    u64          link_h    = fnv1a_init();
    link_h                 = fnv1a_cstr(link_h, "link:v2:");
    link_h                 = fnv1a_cstr(link_h, out_path);
    link_h                 = fnv1a_cstr(link_h, ";");
    link_h                 = fnv1a_cstr(link_h, cc);
    link_h                 = fnv1a_cstr(link_h, ";");
    if (plan->target_cc_triple != nullptr)
    {
        link_h = fnv1a_cstr(link_h, "tgt:");
        link_h = fnv1a_cstr(link_h, plan->target_cc_triple);
        link_h = fnv1a_cstr(link_h, ";");
    }
    if (plan->target_sysroot != nullptr)
    {
        link_h = fnv1a_cstr(link_h, "sysroot:");
        link_h = fnv1a_cstr(link_h, plan->target_sysroot);
        link_h = fnv1a_cstr(link_h, ";");
    }

    link_h = fnv1a_cstr(
        link_h,
        plan->artifact_kind == ARTIFACT_STATIC_LIB
            ? "static_lib"
            : (plan->artifact_kind == ARTIFACT_SHARED_LIB ? "shared_lib"
                                                          : "bin")
    );
    link_h = fnv1a_cstr(link_h, ";");

    u32 cached_count = 0;
    for (usize i = 0; i < n; i++)
    {
        u64 uh = 0;
        if (i < tn_count)
        {
            const CodegenUnit *u = &mod_res->units[i];
            uh                   = base_h;
            uh                   = fnv1a_update(uh, u->name.ptr, u->name.len);
            uh                   = fnv1a_cstr(uh, ";");
            uh = hash_local_includes(uh, u->c_src, input_dir, plan);
            uh = fnv1a_update(uh, u->c_src.ptr, u->c_src.len);

            char uhex[17] = {};
            (
                void
            )snprintf(uhex, sizeof(uhex), "%016llx", (unsigned long long)uh);
            link_h = fnv1a_cstr(link_h, uhex);
            link_h = fnv1a_cstr(link_h, ";");

            StrBuilder opb = sb_init(arena);
            sb_append_fmt(
                &opb,
                "%s/cache/v2/obj/" STR_FMT "_%s.o",
                tinoc_dir,
                STR_ARG(u->name),
                uhex
            );
            obj_paths[i] = sb_to_cstr(&opb, arena);
        }
        else
        {
            usize       ci = i - tn_count;
            const char *cs_path =
                arena_push_cstr(arena, plan->config_c_sources.items[ci]);
            if (!file_exists(cs_path))
            {
                char title_buf[256] = {};
                (void)snprintf(
                    title_buf,
                    sizeof(title_buf),
                    "C source file not found: '%s'",
                    cs_path
                );
                Diag d = {
                    .stage = DIAG_BUILD,
                    .title = title_buf,
                    .help  = "check 'build.c_sources' / 'target.*.c_sources' "
                             "in tinoc.tncc",
                };
                diag_emit(&d);
            }
            const char *cs_text          = read_file_text(arena, cs_path);
            Str         cs_str           = str_from_cstr(cs_text);
            char        cs_dir[PATH_MAX] = {};
            dir_of_path(cs_path, cs_dir, sizeof(cs_dir));
            uh = csrc_base_h;
            uh = fnv1a_cstr(uh, "csrc:");
            uh = fnv1a_cstr(uh, cs_path);
            uh = fnv1a_cstr(uh, ";");
            uh = hash_local_includes(uh, cs_str, cs_dir, plan);
            uh = fnv1a_update(uh, cs_str.ptr, cs_str.len);

            char uhex[17] = {};
            (
                void
            )snprintf(uhex, sizeof(uhex), "%016llx", (unsigned long long)uh);
            link_h = fnv1a_cstr(link_h, uhex);
            link_h = fnv1a_cstr(link_h, ";");

            Str        cstem = path_stem(cs_path);
            StrBuilder opb   = sb_init(arena);
            sb_append_fmt(
                &opb,
                "%s/cache/v2/obj/csrc_" STR_FMT "_%zu_%s.o",
                tinoc_dir,
                STR_ARG(cstem),
                ci,
                uhex
            );
            obj_paths[i] = sb_to_cstr(&opb, arena);
        }

        struct stat st = {};
        if (!plan->no_cache && stat(obj_paths[i], &st) == 0 && st.st_size > 0)
        {
            is_cached[i] = true;
            cached_count++;
        }
        else
        {
            is_cached[i] = false;
        }
    }

    for (usize i = 0; i < plan->config_c_flags.len; i++)
    {
        Str  f = plan->config_c_flags.items[i];
        bool has_value =
            flag_takes_value(f) && (i + 1 < plan->config_c_flags.len);
        if (is_link_step_flag(f))
        {
            link_h = fnv1a_update(link_h, f.ptr, f.len);
            link_h = fnv1a_cstr(link_h, ";");
            if (has_value)
            {
                Str v  = plan->config_c_flags.items[++i];
                link_h = fnv1a_update(link_h, v.ptr, v.len);
                link_h = fnv1a_cstr(link_h, ";");
            }
        }
        else if (has_value)
        {
            i++;
        }
    }
    link_h = fnv1a_cstr(
        link_h,
        lto_mode_flag(plan->eff_lto) != nullptr ? lto_mode_flag(plan->eff_lto)
                                                : "lto=0"
    );
    link_h = fnv1a_cstr(link_h, plan->eff_strip ? ";strip=1;" : ";strip=0;");
    for (usize i = 0; i < plan->eff_profile_c_flags.len; i++)
    {
        Str  f = plan->eff_profile_c_flags.items[i];
        bool has_value =
            flag_takes_value(f) && (i + 1 < plan->eff_profile_c_flags.len);
        if (is_link_step_flag(f))
        {
            link_h = fnv1a_update(link_h, f.ptr, f.len);
            link_h = fnv1a_cstr(link_h, ";");
            if (has_value)
            {
                Str v  = plan->eff_profile_c_flags.items[++i];
                link_h = fnv1a_update(link_h, v.ptr, v.len);
                link_h = fnv1a_cstr(link_h, ";");
            }
        }
        else if (has_value)
        {
            i++;
        }
    }
    if (link_libs != nullptr)
    {
        for (usize i = 0; i < link_libs->len; i++)
        {
            link_h = fnv1a_update(
                link_h,
                link_libs->items[i].ptr,
                link_libs->items[i].len
            );
            link_h = fnv1a_cstr(link_h, ";");
        }
    }
    link_h = hash_linked_archives(link_h, plan, link_libs);

    char link_hex[17] = {};
    (void)snprintf(
        link_hex,
        sizeof(link_hex),
        "%016llx",
        (unsigned long long)link_h
    );

    u64        path_h = fnv1a_cstr(fnv1a_init(), out_path);
    StrBuilder lhb    = sb_init(arena);
    sb_append_fmt(
        &lhb,
        "%s/cache/v2/link_%08x.hash",
        tinoc_dir,
        (unsigned int)(path_h & 0xFFFFFFFFU)
    );
    const char *link_hash_path = sb_to_cstr(&lhb, arena);

    times->modular     = true;
    times->units_total = (u32)n;

    if (!plan->no_cache && check_cache_hit(link_hash_path, out_path, link_hex))
    {
        times->cache_hit      = true;
        times->units_cached   = (u32)n;
        times->units_compiled = 0;
        times->jobs_used      = 0;
        times->cc_ms          = 0.0;
        times->link_ms        = 0.0;
        return out_path;
    }

    u32 need_compile = (u32)n - cached_count;
    u32 max_jobs     = resolve_job_count(plan);
    if (need_compile > 0 && max_jobs > need_compile)
    {
        max_jobs = need_compile;
    }
    times->units_cached   = cached_count;
    times->units_compiled = need_compile;
    times->jobs_used      = need_compile > 0 ? max_jobs : 0;

    char        wasi_subdir[64] = {};
    SysrootKind sr_kind         = detect_sysroot_kind(
        plan->target_sysroot,
        plan->target_os,
        wasi_subdir,
        sizeof(wasi_subdir)
    );
    const char *cc_tgt = effective_cc_target_triple(plan, sr_kind, wasi_subdir);

    if (need_compile > 0)
    {
        StrBuilder sdb = sb_init(arena);
        sb_append_fmt(&sdb, "%s/cache/v2/src/%s", tinoc_dir, common_hex);
        const char *src_dir = sb_to_cstr(&sdb, arena);

        StrBuilder chb = sb_init(arena);
        sb_append_fmt(&chb, "%s/_tnc_common.h", src_dir);
        const char *common_h_path = sb_to_cstr(&chb, arena);
        ensure_parent_dir(common_h_path);
        write_file_bytes(
            common_h_path,
            mod_res->common_h.ptr,
            mod_res->common_h.len
        );

        ensure_parent_dir(obj_paths[0]);

        typedef struct
        {
            pid_t       pid;
            const char *tmp_obj;
            const char *final_obj;
            const char *src_path;
            const char *err_log;
        } ActiveJob;

        ActiveJob  *active       = arena_push_array(arena, ActiveJob, max_jobs);
        u32         active_count = 0;
        bool        any_failed   = false;
        bool        any_spawnerr = false;
        const char *failed_src   = nullptr;

        double t_cc0 = now_ms();

        for (usize i = 0; i < n; i++)
        {
            if (is_cached[i])
            {
                continue;
            }

            // Wait for a slot if pool is full
            while (active_count >= max_jobs)
            {
                int   st   = 0;
                pid_t done = waitpid(-1, &st, 0);
                if (done < 0)
                {
                    if (errno == EINTR)
                    {
                        continue;
                    }
                    any_failed = true;
                    for (u32 j = 0; j < active_count; j++)
                    {
                        (void)unlink(active[j].tmp_obj);
                        (void)unlink(active[j].err_log);
                    }
                    active_count = 0;
                    break;
                }
                for (u32 j = 0; j < active_count; j++)
                {
                    if (active[j].pid == done)
                    {
                        int code =
                            WIFEXITED(st)
                                ? WEXITSTATUS(st)
                                : (WIFSIGNALED(st) ? 128 + WTERMSIG(st) : 1);
                        dump_and_unlink_err_log(
                            active[j].err_log,
                            code != 0 || plan->verbose
                        );
                        if (code == 0)
                        {
                            if (rename(
                                    active[j].tmp_obj,
                                    active[j].final_obj
                                ) != 0)
                            {
                                (void)unlink(active[j].tmp_obj);
                                any_failed = true;
                                failed_src = active[j].src_path;
                            }
                        }
                        else
                        {
                            (void)unlink(active[j].tmp_obj);
                            any_failed = true;
                            if (code == 127)
                            {
                                any_spawnerr = true;
                            }
                            if (failed_src == nullptr)
                            {
                                failed_src = active[j].src_path;
                            }
                        }
                        active[j] = active[--active_count];
                        break;
                    }
                }
            }

            if (any_failed)
            {
                break;
            }

            bool        is_native_c      = (i >= tn_count);
            const char *unit_c_path      = nullptr;
            char        cs_dir[PATH_MAX] = {};
            if (!is_native_c)
            {
                const CodegenUnit *u   = &mod_res->units[i];
                StrBuilder         ucb = sb_init(arena);
                sb_append_fmt(
                    &ucb,
                    "%s/" STR_FMT ".c",
                    src_dir,
                    STR_ARG(u->name)
                );
                unit_c_path = sb_to_cstr(&ucb, arena);
                write_file_bytes(unit_c_path, u->c_src.ptr, u->c_src.len);
            }
            else
            {
                usize ci = i - tn_count;
                unit_c_path =
                    arena_push_cstr(arena, plan->config_c_sources.items[ci]);
                dir_of_path(unit_c_path, cs_dir, sizeof(cs_dir));
            }

            StrBuilder tob = sb_init(arena);
            sb_append_fmt(&tob, "%s.tmp.XXXXXX", obj_paths[i]);
            char *tmp_obj_path = sb_to_cstr(&tob, arena);
            int   tmp_obj_fd   = mkstemp(tmp_obj_path);
            if (tmp_obj_fd < 0)
            {
                any_failed   = true;
                any_spawnerr = true;
                failed_src   = unit_c_path;
                break;
            }
            (void)close(tmp_obj_fd);

            StrBuilder elb = sb_init(arena);
            sb_append_fmt(&elb, "%s.err.XXXXXX", obj_paths[i]);
            char *err_log_path = sb_to_cstr(&elb, arena);
            int   err_fd       = mkstemp(err_log_path);
            if (err_fd < 0)
            {
                (void)unlink(tmp_obj_path);
                any_failed   = true;
                any_spawnerr = true;
                failed_src   = unit_c_path;
                break;
            }

            usize extra_flags =
                plan->config_c_flags.len + plan->eff_profile_c_flags.len;
            char **cc_argv = arena_push_array(arena, char *, 48 + extra_flags);
            usize  ac      = 0;
            cc_argv[ac++]  = arena_strdup_mut(arena, cc);
            if (is_tcc_compiler(cc))
            {
                cc_argv[ac++] = arena_strdup_mut(arena, "-w");
                if (plan->profile == PROF_DEBUG)
                {
                    cc_argv[ac++] = arena_strdup_mut(arena, "-g");
                }
                else
                {
                    cc_argv[ac++] = arena_strdup_mut(arena, "-DNDEBUG");
                    cc_argv[ac++] = arena_strdup_mut(arena, "-DTINOC_RELEASE");
                }
            }
            else
            {
                if (cc_tgt != nullptr && cc_tgt[0] != '\0')
                {
                    StrBuilder tb = sb_init(arena);
                    sb_append_fmt(&tb, "--target=%s", cc_tgt);
                    cc_argv[ac++] = sb_to_cstr(&tb, arena);
                }
                append_sysroot_compile_flags(
                    arena,
                    plan,
                    sr_kind,
                    wasi_subdir,
                    cc_argv,
                    &ac
                );
                const char *std_flag =
                    (plan->c_std != nullptr && strcmp(plan->c_std, "c23") == 0)
                        ? "-std=c23"
                        : "-std=c11";
                cc_argv[ac++] = arena_strdup_mut(arena, std_flag);
                if (!is_native_c)
                {
                    cc_argv[ac++] = arena_strdup_mut(arena, "-Wall");
                    cc_argv[ac++] = arena_strdup_mut(arena, "-Wextra");
                    cc_argv[ac++] =
                        arena_strdup_mut(arena, "-Wno-unused-variable");
                    cc_argv[ac++] =
                        arena_strdup_mut(arena, "-Wno-unused-const-variable");
                    cc_argv[ac++] =
                        arena_strdup_mut(arena, "-Wno-unused-but-set-variable");
                    cc_argv[ac++] =
                        arena_strdup_mut(arena, "-Wno-pointer-sign");
                }
                cc_argv[ac++] =
                    arena_strdup_mut(arena, opt_level_flag(plan->eff_opt));
                if (plan->eff_debug_info)
                {
                    cc_argv[ac++] = arena_strdup_mut(arena, "-g");
                }
                if (plan->eff_is_release)
                {
                    cc_argv[ac++] = arena_strdup_mut(arena, "-DNDEBUG");
                    cc_argv[ac++] = arena_strdup_mut(arena, "-DTINOC_RELEASE");
                }
                const char *lto_fl = lto_mode_flag(plan->eff_lto);
                if (lto_fl != nullptr)
                {
                    cc_argv[ac++] = arena_strdup_mut(arena, lto_fl);
                }
            }

            if (!is_native_c)
            {
                StrBuilder ib1 = sb_init(arena);
                sb_append_fmt(&ib1, "-I%s", src_dir);
                cc_argv[ac++] = sb_to_cstr(&ib1, arena);
            }
            else if (cs_dir[0] != '\0')
            {
                StrBuilder ib1 = sb_init(arena);
                sb_append_fmt(&ib1, "-I%s", cs_dir);
                cc_argv[ac++] = sb_to_cstr(&ib1, arena);
            }

            StrBuilder ib2 = sb_init(arena);
            sb_append_fmt(&ib2, "-I%s", input_dir);
            cc_argv[ac++] = sb_to_cstr(&ib2, arena);

            if ((plan->artifact_kind == ARTIFACT_STATIC_LIB ||
                 plan->artifact_kind == ARTIFACT_SHARED_LIB) &&
                !is_tcc_compiler(cc))
            {
                cc_argv[ac++] = arena_strdup_mut(arena, "-fPIC");
            }

            for (usize fi = 0; fi < plan->config_c_flags.len; fi++)
            {
                Str  f = plan->config_c_flags.items[fi];
                bool has_value =
                    flag_takes_value(f) && (fi + 1 < plan->config_c_flags.len);
                if (!is_linker_only_flag(f))
                {
                    cc_argv[ac++] =
                        arena_strdup_mut(arena, arena_push_cstr(arena, f));
                    if (has_value)
                    {
                        cc_argv[ac++] = arena_strdup_mut(
                            arena,
                            arena_push_cstr(
                                arena,
                                plan->config_c_flags.items[++fi]
                            )
                        );
                    }
                }
                else if (has_value)
                {
                    fi++;
                }
            }
            for (usize fi = 0; fi < plan->eff_profile_c_flags.len; fi++)
            {
                Str  f         = plan->eff_profile_c_flags.items[fi];
                bool has_value = flag_takes_value(f) &&
                                 (fi + 1 < plan->eff_profile_c_flags.len);
                if (!is_linker_only_flag(f))
                {
                    cc_argv[ac++] =
                        arena_strdup_mut(arena, arena_push_cstr(arena, f));
                    if (has_value)
                    {
                        cc_argv[ac++] = arena_strdup_mut(
                            arena,
                            arena_push_cstr(
                                arena,
                                plan->eff_profile_c_flags.items[++fi]
                            )
                        );
                    }
                }
                else if (has_value)
                {
                    fi++;
                }
            }

            cc_argv[ac++] = arena_strdup_mut(arena, "-c");
            cc_argv[ac++] =
                arena_strdup_mut(arena, safe_cli_path(arena, unit_c_path));
            cc_argv[ac++] = arena_strdup_mut(arena, "-o");
            cc_argv[ac++] =
                arena_strdup_mut(arena, safe_cli_path(arena, tmp_obj_path));
            cc_argv[ac] = nullptr;

            if (plan->verbose && !plan->quiet)
            {
                UiTheme t = ui_theme();
                (void)fprintf(
                    stderr,
                    "  %s├─%s %scc[%zu/%zu]:%s",
                    t.dim,
                    t.reset,
                    t.dim,
                    i + 1,
                    n,
                    t.reset
                );
                for (usize ai = 0; ai < ac; ai++)
                {
                    (void)fprintf(stderr, " %s", cc_argv[ai]);
                }
                (void)fputc('\n', stderr);
            }

            (void)fflush(stdout);
            (void)fflush(stderr);
            pid_t pid = fork();
            if (pid < 0)
            {
                (void)close(err_fd);
                (void)unlink(tmp_obj_path);
                (void)unlink(err_log_path);
                any_failed   = true;
                any_spawnerr = true;
                failed_src   = unit_c_path;
                break;
            }
            if (pid == 0)
            {
                if (err_fd != STDERR_FILENO)
                {
                    if (dup2(err_fd, STDERR_FILENO) < 0)
                    {
                        (void)close(err_fd);
                        _exit(127);
                    }
                    (void)close(err_fd);
                }
                execvp(cc_argv[0], cc_argv);
                _exit(127);
            }
            (void)close(err_fd);
            active[active_count++] = (ActiveJob){
                .pid       = pid,
                .tmp_obj   = tmp_obj_path,
                .final_obj = obj_paths[i],
                .src_path  = unit_c_path,
                .err_log   = err_log_path,
            };
        }

        // Drain all remaining worker processes
        while (active_count > 0)
        {
            int   st   = 0;
            pid_t done = waitpid(-1, &st, 0);
            if (done < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                any_failed = true;
                for (u32 j = 0; j < active_count; j++)
                {
                    (void)unlink(active[j].tmp_obj);
                    (void)unlink(active[j].err_log);
                }
                break;
            }
            for (u32 j = 0; j < active_count; j++)
            {
                if (active[j].pid == done)
                {
                    int code = WIFEXITED(st)
                                   ? WEXITSTATUS(st)
                                   : (WIFSIGNALED(st) ? 128 + WTERMSIG(st) : 1);
                    dump_and_unlink_err_log(
                        active[j].err_log,
                        code != 0 || plan->verbose
                    );
                    if (code == 0)
                    {
                        if (rename(active[j].tmp_obj, active[j].final_obj) != 0)
                        {
                            (void)unlink(active[j].tmp_obj);
                            any_failed = true;
                            failed_src = active[j].src_path;
                        }
                    }
                    else
                    {
                        (void)unlink(active[j].tmp_obj);
                        any_failed = true;
                        if (code == 127)
                        {
                            any_spawnerr = true;
                        }
                        if (failed_src == nullptr)
                        {
                            failed_src = active[j].src_path;
                        }
                    }
                    active[j] = active[--active_count];
                    break;
                }
            }
        }

        times->cc_ms = now_ms() - t_cc0;

        if (any_spawnerr)
        {
            char title_buf[128] = {};
            (void)snprintf(
                title_buf,
                sizeof(title_buf),
                "failed to invoke C compiler '%s'",
                cc
            );
            Diag d = {
                .stage = DIAG_BUILD,
                .title = title_buf,
                .help  = "set --cc <compiler> or $CC to a valid C11 compiler "
                         "(e.g. clang, gcc, tcc)",
            };
            diag_emit(&d);
        }
        if (any_failed)
        {
            char note_buf[256] = {};
            (void)snprintf(
                note_buf,
                sizeof(note_buf),
                "generated C11 unit saved at '%s'",
                failed_src != nullptr ? failed_src : src_dir
            );
            Diag d = {
                .stage = DIAG_BUILD,
                .title = "C11 backend modular compilation failed",
                .note  = note_buf,
                .help =
                    "re-run with '--verbose' to inspect the compiler command",
            };
            diag_emit(&d);
        }
    }
    else
    {
        times->cc_ms = 0.0;
    }

    // Link / archive step
    ensure_parent_dir(out_path);
    double t_link0 = now_ms();

    if (plan->artifact_kind == ARTIFACT_STATIC_LIB)
    {
        const char *ar_bin = getenv("AR");
        if (ar_bin == nullptr || ar_bin[0] == '\0')
        {
            ar_bin = "ar";
        }
        char out_dir_buf[PATH_MAX] = {};
        dir_of_path(out_path, out_dir_buf, sizeof(out_dir_buf));
        char tmp_ar_dir[PATH_MAX] = {};
        if (!path_fmt_checked(
                tmp_ar_dir,
                sizeof(tmp_ar_dir),
                "%s/.tinoc_ar_XXXXXX",
                out_dir_buf
            ) ||
            mkdtemp(tmp_ar_dir) == nullptr)
        {
            diag_fatal(
                DIAG_BUILD,
                "failed to create temporary archive directory for '%s'",
                out_path
            );
        }
        char tmp_ar_path[PATH_MAX] = {};
        if (!path_fmt_checked(
                tmp_ar_path,
                sizeof(tmp_ar_path),
                "%s/lib.a",
                tmp_ar_dir
            ))
        {
            (void)rmdir(tmp_ar_dir);
            diag_fatal(DIAG_BUILD, "temporary archive path too long");
        }
        char **ar_argv = arena_push_array(arena, char *, n + 4);
        usize  ac      = 0;
        ar_argv[ac++]  = arena_strdup_mut(arena, ar_bin);
        ar_argv[ac++]  = arena_strdup_mut(arena, "rcs");
        ar_argv[ac++]  = arena_strdup_mut(arena, tmp_ar_path);
        for (usize i = 0; i < n; i++)
        {
            ar_argv[ac++] =
                arena_strdup_mut(arena, safe_cli_path(arena, obj_paths[i]));
        }
        ar_argv[ac] = nullptr;

        int  ar_code   = 0;
        bool ar_ok     = run_process(ar_argv, &ar_code);
        times->link_ms = now_ms() - t_link0;
        if (!ar_ok || ar_code != 0)
        {
            (void)unlink(tmp_ar_path);
            (void)rmdir(tmp_ar_dir);
            Diag d = {
                .stage = DIAG_BUILD,
                .title = "failed to create static library archive with 'ar'",
                .help =
                    "ensure 'ar' (binutils/llvm-ar) is installed or set $AR",
            };
            diag_emit(&d);
        }
        if (rename(tmp_ar_path, out_path) != 0)
        {
            int saved_errno = errno;
            (void)unlink(tmp_ar_path);
            (void)rmdir(tmp_ar_dir);
            diag_fatal(
                DIAG_BUILD,
                "failed to replace static library '%s': %s",
                out_path,
                strerror(saved_errno)
            );
        }
        (void)rmdir(tmp_ar_dir);
    }
    else
    {
        usize extra_libs = link_libs != nullptr ? link_libs->len : 0;
        usize extra_flags =
            plan->config_c_flags.len + plan->eff_profile_c_flags.len;
        char **ld_argv =
            arena_push_array(arena, char *, 40 + n + extra_libs + extra_flags);
        usize ac      = 0;
        ld_argv[ac++] = arena_strdup_mut(arena, cc);
        if (!is_tcc_compiler(cc))
        {
            if (cc_tgt != nullptr && cc_tgt[0] != '\0')
            {
                StrBuilder tb = sb_init(arena);
                sb_append_fmt(&tb, "--target=%s", cc_tgt);
                ld_argv[ac++] = sb_to_cstr(&tb, arena);
            }
            if (plan->target_sysroot != nullptr &&
                plan->target_sysroot[0] != '\0')
            {
                StrBuilder srb = sb_init(arena);
                sb_append_fmt(&srb, "--sysroot=%s", plan->target_sysroot);
                ld_argv[ac++] = sb_to_cstr(&srb, arena);
                append_sysroot_link_prefix(
                    arena,
                    plan,
                    sr_kind,
                    wasi_subdir,
                    ld_argv,
                    &ac
                );
            }
        }
        if (plan->artifact_kind == ARTIFACT_SHARED_LIB)
        {
            if (!is_tcc_compiler(cc))
            {
                ld_argv[ac++] = arena_strdup_mut(arena, "-fPIC");
            }
#ifdef __APPLE__
            ld_argv[ac++] = arena_strdup_mut(arena, "-dynamiclib");
#else
            ld_argv[ac++] = arena_strdup_mut(arena, "-shared");
#endif
        }
        for (usize i = 0; i < n; i++)
        {
            ld_argv[ac++] =
                arena_strdup_mut(arena, safe_cli_path(arena, obj_paths[i]));
        }
        for (usize fi = 0; fi < plan->config_c_flags.len; fi++)
        {
            Str  f = plan->config_c_flags.items[fi];
            bool has_value =
                flag_takes_value(f) && (fi + 1 < plan->config_c_flags.len);
            if (is_link_step_flag(f))
            {
                ld_argv[ac++] =
                    arena_strdup_mut(arena, arena_push_cstr(arena, f));
                if (has_value)
                {
                    ld_argv[ac++] = arena_strdup_mut(
                        arena,
                        arena_push_cstr(arena, plan->config_c_flags.items[++fi])
                    );
                }
            }
            else if (has_value)
            {
                fi++;
            }
        }
        if (!is_tcc_compiler(cc))
        {
            const char *lto_fl = lto_mode_flag(plan->eff_lto);
            if (lto_fl != nullptr)
            {
                ld_argv[ac++] = arena_strdup_mut(arena, lto_fl);
            }
            if (plan->eff_strip)
            {
#ifdef __APPLE__
                ld_argv[ac++] = arena_strdup_mut(arena, "-Wl,-S");
#else
                ld_argv[ac++] = arena_strdup_mut(arena, "-s");
#endif
            }
        }
        for (usize fi = 0; fi < plan->eff_profile_c_flags.len; fi++)
        {
            Str  f = plan->eff_profile_c_flags.items[fi];
            bool has_value =
                flag_takes_value(f) && (fi + 1 < plan->eff_profile_c_flags.len);
            if (is_link_step_flag(f))
            {
                ld_argv[ac++] =
                    arena_strdup_mut(arena, arena_push_cstr(arena, f));
                if (has_value)
                {
                    ld_argv[ac++] = arena_strdup_mut(
                        arena,
                        arena_push_cstr(
                            arena,
                            plan->eff_profile_c_flags.items[++fi]
                        )
                    );
                }
            }
            else if (has_value)
            {
                fi++;
            }
        }
        if (link_libs != nullptr)
        {
            for (usize i = 0; i < link_libs->len; i++)
            {
                if (should_skip_target_link_lib(
                        plan->target_os,
                        sr_kind,
                        link_libs->items[i]
                    ))
                {
                    continue;
                }
                StrBuilder lb = sb_init(arena);
                sb_append_cstr(&lb, "-l");
                sb_append_str(&lb, link_libs->items[i]);
                ld_argv[ac++] = sb_to_cstr(&lb, arena);
            }
        }
        if (!is_tcc_compiler(cc))
        {
            append_sysroot_link_suffix(
                arena,
                plan,
                sr_kind,
                wasi_subdir,
                ld_argv,
                &ac
            );
        }
        ld_argv[ac++] = arena_strdup_mut(arena, "-o");
        ld_argv[ac++] = arena_strdup_mut(arena, safe_cli_path(arena, out_path));
        ld_argv[ac]   = nullptr;

        if (plan->verbose && !plan->quiet)
        {
            UiTheme t = ui_theme();
            (void)fprintf(
                stderr,
                "  %s├─%s %slink:%s",
                t.dim,
                t.reset,
                t.dim,
                t.reset
            );
            for (usize ai = 0; ai < ac; ai++)
            {
                (void)fprintf(stderr, " %s", ld_argv[ai]);
            }
            (void)fputc('\n', stderr);
        }

        int  ld_code   = 0;
        bool ld_ok     = run_process(ld_argv, &ld_code);
        times->link_ms = now_ms() - t_link0;
        if (!ld_ok || ld_code != 0)
        {
            Diag d = {
                .stage = DIAG_BUILD,
                .title = "C11 backend linking failed",
                .help  = "re-run with '--verbose' to inspect the link command",
            };
            diag_emit(&d);
        }
    }

    ensure_parent_dir(link_hash_path);
    write_file_bytes(link_hash_path, link_hex, 16);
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
    double total = front + times->cc_ms + times->link_ms;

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
        effective_profile_name(plan),
        times->cache_hit ? "cached" : cc,
        t.reset,
        t.dim,
        t.reset
    );

    if (plan->verbose || plan->timings)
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
        if (times->modular && (plan->timings || plan->verbose))
        {
            (void)fprintf(
                stderr,
                "  %s╰─%s %s%sok%s     %6.2f ms  %s%s (up to date, %u/%u "
                "cached)%s\n",
                t.dim,
                t.reset,
                t.bold,
                t.green,
                t.reset,
                total,
                t.dim,
                out_path,
                (unsigned int)times->units_cached,
                (unsigned int)times->units_total,
                t.reset
            );
        }
        else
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
    }
    else if (times->modular)
    {
        (void)fprintf(
            stderr,
            "  %s├─%s cc     %6.2f ms  %s(%u/%u compiled, %u cached, %u "
            "jobs)%s\n",
            t.dim,
            t.reset,
            times->cc_ms,
            t.dim,
            (unsigned int)times->units_compiled,
            (unsigned int)times->units_total,
            (unsigned int)times->units_cached,
            (unsigned int)times->jobs_used,
            t.reset
        );
        (void)fprintf(
            stderr,
            "  %s├─%s link   %6.2f ms  %s%s%s\n",
            t.dim,
            t.reset,
            times->link_ms,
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

// === formatter command ===

typedef struct
{
    Arena *arena;
    StrVec unformatted;
    usize  checked;
    usize  changed;
} FmtStats;

static const char *fmt_style_name(FmtStyle style)
{
    return style == FMT_CLASSIC ? "classic" : "modern";
}

static char *read_stdin_text(Arena *arena)
{
    StrBuilder sb = sb_init(arena);
    char       buf[4096];
    for (;;)
    {
        usize n = fread(buf, 1, sizeof(buf), stdin);
        if (n > 0)
        {
            if (n > MAX_READ_FILE_BYTES - sb.len)
            {
                diag_fatal(
                    DIAG_BUILD,
                    "stdin exceeds maximum supported size (%zu bytes)",
                    MAX_READ_FILE_BYTES
                );
            }
            sb_append_bytes(&sb, buf, n);
        }
        if (n < sizeof(buf))
        {
            if (ferror(stdin))
            {
                diag_fatal(DIAG_BUILD, "failed to read from stdin");
            }
            break;
        }
    }
    return sb_to_cstr(&sb, arena);
}

static bool has_tnc_ext(const char *name)
{
    usize len = strlen(name);
    return len > 4 && strcmp(name + len - 4, ".tnc") == 0;
}

static bool should_skip_fmt_dir(const char *name, const BuildPlan *plan)
{
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
        strcmp(name, ".git") == 0 || strcmp(name, ".tinoc") == 0 ||
        strcmp(name, "tinoc-out") == 0 || strcmp(name, ".cache") == 0 ||
        strcmp(name, "out") == 0 || strcmp(name, "node_modules") == 0)
    {
        return true;
    }
    if (plan != nullptr)
    {
        for (usize i = 0; i < plan->config_fmt_ignore.len; i++)
        {
            if (str_eq_cstr(plan->config_fmt_ignore.items[i], name))
            {
                return true;
            }
        }
    }
    return false;
}

static void
format_single_file(const char *path, const BuildPlan *plan, FmtStats *stats)
{
    Arena       file_arena = arena_create(mb(16));
    const char *source     = read_file_text(&file_arena, path);
    Str         orig       = str_from_cstr(source);
    Str         formatted =
        tinoc_format_source(&file_arena, path, source, plan->fmt_style);

    stats->checked++;
    if (!str_eq(orig, formatted))
    {
        stats->changed++;
        if (stats->arena != nullptr)
        {
            vec_push(
                &stats->unformatted,
                stats->arena,
                arena_push_str(stats->arena, str_from_cstr(path))
            );
        }
        UiTheme t = ui_theme();
        if (plan->fmt_check)
        {
            if (!plan->quiet && !plan->json)
            {
                (void)fprintf(
                    stderr,
                    "  %s├─%s %sneeds format%s  %s\n",
                    t.dim,
                    t.reset,
                    t.yellow,
                    t.reset,
                    path
                );
            }
        }
        else
        {
            write_file_bytes(path, formatted.ptr, formatted.len);
            if (!plan->quiet && !plan->json && plan->verbose)
            {
                (void)fprintf(
                    stderr,
                    "  %s├─%s %sformatted%s  %s\n",
                    t.dim,
                    t.reset,
                    t.green,
                    t.reset,
                    path
                );
            }
        }
    }

    arena_destroy(&file_arena);
}

static void format_path_recursive_depth(
    const char      *path,
    const BuildPlan *plan,
    FmtStats        *stats,
    int              depth
)
{
    if (depth > MAX_WALK_DEPTH)
    {
        return;
    }

    struct stat st = {};
    if (lstat(path, &st) != 0)
    {
        diag_fatal(DIAG_BUILD, "cannot access '%s': %s", path, strerror(errno));
    }

    if (S_ISLNK(st.st_mode))
    {
        return;
    }

    if (S_ISREG(st.st_mode))
    {
        format_single_file(path, plan, stats);
        return;
    }

    if (!S_ISDIR(st.st_mode))
    {
        return;
    }

    DIR *dir = opendir(path);
    if (dir == nullptr)
    {
        diag_fatal(
            DIAG_BUILD,
            "cannot open directory '%s': %s",
            path,
            strerror(errno)
        );
    }

    struct dirent *ent = nullptr;
    while ((ent = readdir(dir)) != nullptr)
    {
        if (should_skip_fmt_dir(ent->d_name, plan))
        {
            continue;
        }

        char child[PATH_MAX] = {};
        if (!path_fmt_checked(child, sizeof(child), "%s/%s", path, ent->d_name))
        {
            continue;
        }

        struct stat cst = {};
        if (lstat(child, &cst) != 0 || S_ISLNK(cst.st_mode))
        {
            continue;
        }

        if (S_ISDIR(cst.st_mode))
        {
            format_path_recursive_depth(child, plan, stats, depth + 1);
        }
        else if (S_ISREG(cst.st_mode) && has_tnc_ext(ent->d_name))
        {
            format_single_file(child, plan, stats);
        }
    }

    (void)closedir(dir);
}

static void
format_path_recursive(const char *path, const BuildPlan *plan, FmtStats *stats)
{
    format_path_recursive_depth(path, plan, stats, 0);
}

static void emit_fmt_json(
    const BuildPlan *plan,
    const FmtStats  *stats,
    double           ms,
    const DiagList  *diags,
    bool             ok
)
{
    (void)fputs("{\"schema_version\":1,\"version\":", stdout);
    diag_write_json_str(stdout, TINOC_VERSION);
    (void)fprintf(
        stdout,
        ",\"command\":\"fmt\",\"ok\":%s,\"check\":%s,\"style\":",
        ok ? "true" : "false",
        plan->fmt_check ? "true" : "false"
    );
    diag_write_json_str(stdout, fmt_style_name(plan->fmt_style));
    (void)fprintf(
        stdout,
        ",\"checked\":%zu,\"unformatted_count\":%zu,\"unformatted\":[",
        stats != nullptr ? stats->checked : (usize)0,
        stats != nullptr ? stats->changed : (usize)0
    );
    if (stats != nullptr)
    {
        for (usize i = 0; i < stats->unformatted.len; i++)
        {
            if (i > 0)
            {
                (void)fputc(',', stdout);
            }
            diag_write_json_str_n(
                stdout,
                stats->unformatted.items[i].ptr,
                stats->unformatted.items[i].len
            );
        }
    }
    (void)fprintf(stdout, "],\"duration_ms\":%.2f,\"diagnostics\":", ms);
    diag_print_json_items(stdout, diags);
    (void)fputs("}\n", stdout);
    (void)fflush(stdout);
}

static int run_fmt_command(const BuildPlan *plan)
{
    if (plan->fmt_stdin)
    {
        Arena arena = arena_create(mb(32));

        const char *source = read_stdin_text(&arena);
        Str         orig   = str_from_cstr(source);
        Str         formatted =
            tinoc_format_source(&arena, "<stdin>", source, plan->fmt_style);
        bool diff = !str_eq(orig, formatted);

        if (!plan->fmt_check)
        {
            (void)fwrite(formatted.ptr, 1, formatted.len, stdout);
        }
        arena_destroy(&arena);
        fmt_paths_reset();
        return (plan->fmt_check && diff) ? 1 : 0;
    }

    double   t0        = now_ms();
    Arena    fmt_arena = arena_create(kb(64));
    FmtStats stats     = { .arena = &fmt_arena };

    if (g_fmt_path_count == 0)
    {
        format_path_recursive(".", plan, &stats);
    }
    else
    {
        for (usize i = 0; i < g_fmt_path_count; i++)
        {
            format_path_recursive(g_fmt_paths[i], plan, &stats);
        }
    }
    fmt_paths_reset();

    double ms = now_ms() - t0;
    bool   ok = !(plan->fmt_check && stats.changed > 0);

    if (plan->json)
    {
        emit_fmt_json(plan, &stats, ms, nullptr, ok);
        arena_destroy(&fmt_arena);
        return ok ? 0 : 1;
    }

    if (!plan->quiet)
    {
        UiTheme t = ui_theme();
        (void)fprintf(
            stderr,
            "%s%stinoc[FMT]%s%s: %zu file(s) · %s%s\n"
            "  %s╰─%s %s%s%s%s  %zu %s · %.2f ms\n",
            t.bold,
            t.cyan,
            t.reset,
            t.bold,
            stats.checked,
            fmt_style_name(plan->fmt_style),
            t.reset,
            t.dim,
            t.reset,
            t.bold,
            (plan->fmt_check && stats.changed > 0) ? t.yellow : t.green,
            (plan->fmt_check && stats.changed > 0) ? "diff" : "ok",
            t.reset,
            stats.changed,
            plan->fmt_check ? "unformatted" : "formatted",
            ms
        );
    }

    arena_destroy(&fmt_arena);
    return ok ? 0 : 1;
}

static bool is_global_tinoc_home(const char *path)
{
    if (path == nullptr || path[0] == '\0')
    {
        return false;
    }

    char probe[PATH_MAX] = {};
    if (!path_fmt_checked(probe, sizeof(probe), "%s/std", path))
    {
        return true;
    }
    if (dir_exists(probe))
    {
        return true;
    }
    if (!path_fmt_checked(probe, sizeof(probe), "%s/bin/tinoc", path))
    {
        return true;
    }
    if (file_exists(probe))
    {
        return true;
    }
    if (!path_fmt_checked(probe, sizeof(probe), "%s/bin/tinoc.exe", path))
    {
        return true;
    }
    if (file_exists(probe))
    {
        return true;
    }

    const char *home = getenv("HOME");
    if (home == nullptr || home[0] == '\0')
    {
        home = getenv("USERPROFILE");
    }
    if (home == nullptr || home[0] == '\0')
    {
        return false;
    }

    char home_tinoc[PATH_MAX] = {};
    if (!path_fmt_checked(home_tinoc, sizeof(home_tinoc), "%s/.tinoc", home))
    {
        return true;
    }

    char *real_target = realpath(path, nullptr);
    char *real_home   = realpath(home_tinoc, nullptr);
    bool  same =
        (real_target != nullptr && real_home != nullptr &&
         strcmp(real_target, real_home) == 0);
    free(real_target);
    free(real_home);
    return same;
}

void tinoc_check_buffer(
    Arena      *arena,
    BuildPlan  *plan,
    const char *path,
    const char *source
)
{
    StageTimes times = {};
    (void)run_frontend(
        arena,
        plan,
        path,
        source,
        false,
        nullptr,
        nullptr,
        nullptr,
        &times
    );
}

static void
merge_config_links(Arena *arena, const BuildPlan *plan, StrVec *out);

static void emit_test_json_error(
    const char     *suite,
    bool            suite_only,
    const DiagList *diags,
    const char     *err_msg
)
{
    if (!suite_only)
    {
        (void)fputs("{\"version\":", stdout);
        diag_write_json_str(stdout, TINOC_VERSION);
        (void)fputs(",\"command\":\"test\",\"suite\":", stdout);
    }
    else
    {
        (void)fputs("{\"suite\":", stdout);
    }
    diag_write_json_str(stdout, suite != nullptr ? suite : "");
    (void)fputs(
        ",\"cases\":[],\"passed\":0,\"failed\":0,\"total\":0,"
        "\"duration_ms\":0.00,\"ok\":false",
        stdout
    );
    if (err_msg != nullptr && err_msg[0] != '\0')
    {
        (void)fputs(",\"error\":", stdout);
        diag_write_json_str(stdout, err_msg);
    }
    if (diags != nullptr)
    {
        (void)fputs(",\"diagnostics\":", stdout);
        diag_print_json_items(stdout, diags);
    }
    (void)fputs(suite_only ? "}" : "}\n", stdout);
    (void)fflush(stdout);
}

static int run_single_test_file(
    const BuildPlan *plan,
    const char      *file_path,
    bool             skip_if_no_tests,
    bool             json_suite_only,
    bool            *json_need_comma,
    usize           *out_suites_run
)
{
    Arena      arena      = arena_create(mb(64));
    StageTimes times      = {};
    StrVec     link_libs  = {};
    usize      test_count = 0;
    Str        c_src      = STR_EMPTY;
    DiagList   json_diags = {};
    jmp_buf    json_trap;
    bool       json_mode = plan->json;

    if (json_mode)
    {
        diag_error_count_reset();
        diag_collect_begin(&json_diags);
        diag_trap_begin(&json_trap, nullptr);
        if (setjmp(json_trap) != 0)
        {
            diag_trap_end();
            diag_collect_end();
            if (json_suite_only && json_need_comma != nullptr)
            {
                if (*json_need_comma)
                {
                    (void)fputc(',', stdout);
                }
                *json_need_comma = true;
            }
            if (out_suites_run != nullptr)
            {
                (*out_suites_run)++;
            }
            emit_test_json_error(
                file_path,
                json_suite_only,
                &json_diags,
                nullptr
            );
            diag_list_free(&json_diags);
            arena_destroy(&arena);
            return 1;
        }
    }

    const char *source = read_file_text(&arena, file_path);
    if (skip_if_no_tests && !plan->test_all && !plan->test_include_std &&
        strstr(source, "#test") == nullptr)
    {
        if (json_mode)
        {
            diag_trap_end();
            diag_collect_end();
            diag_list_free(&json_diags);
        }
        arena_destroy(&arena);
        return 0;
    }

    CodegenOpts cg_opts = {
        .test_mode            = true,
        .test_all_mods        = plan->test_all,
        .test_include_std     = plan->test_include_std,
        .test_only_fail       = plan->test_only_fail,
        .test_suite_name      = str_from_cstr(file_path),
        .test_filter          = plan->test_filter != nullptr
                                    ? str_from_cstr(plan->test_filter)
                                    : STR_EMPTY,
        .use_color            = !json_mode && term_has_color(STDERR_FILENO),
        .test_json            = json_mode,
        .test_json_suite_only = json_suite_only,
    };

    c_src = run_frontend_ext(
        &arena,
        plan,
        file_path,
        source,
        true,
        cg_opts,
        &test_count,
        &link_libs,
        nullptr,
        nullptr,
        &times
    );
    if (json_mode)
    {
        usize err_cnt = 0;
        for (usize i = 0; i < json_diags.count; i++)
        {
            if (json_diags.items[i].severity == DIAG_SEV_ERROR ||
                json_diags.items[i].severity == 0)
            {
                err_cnt++;
            }
        }
        if (err_cnt > 0 || diag_error_count_get() > 0)
        {
            diag_trap_end();
            diag_collect_end();
            if (json_suite_only && json_need_comma != nullptr)
            {
                if (*json_need_comma)
                {
                    (void)fputc(',', stdout);
                }
                *json_need_comma = true;
            }
            if (out_suites_run != nullptr)
            {
                (*out_suites_run)++;
            }
            emit_test_json_error(
                file_path,
                json_suite_only,
                &json_diags,
                nullptr
            );
            diag_list_free(&json_diags);
            arena_destroy(&arena);
            return 1;
        }
    }

    merge_config_links(&arena, plan, &link_libs);

    if (skip_if_no_tests && test_count == 0)
    {
        if (json_mode)
        {
            diag_trap_end();
            diag_collect_end();
            diag_list_free(&json_diags);
        }
        arena_destroy(&arena);
        return 0;
    }

    if (out_suites_run != nullptr)
    {
        (*out_suites_run)++;
    }

    bool emitted_comma = false;
    if (json_mode && json_suite_only && json_need_comma != nullptr)
    {
        if (*json_need_comma)
        {
            (void)fputc(',', stdout);
        }
        *json_need_comma = true;
        emitted_comma    = true;
    }
    if (json_mode)
    {
        (void)fflush(stdout);
    }

#ifdef TINOC_HAS_LIBTCC
    const char *cc = resolve_cc(plan);
    if (is_builtin_cc(cc) && !plan->keep_c)
    {
        if (json_mode)
        {
            diag_trap_end();
            diag_collect_end();
            diag_list_free(&json_diags);
        }
        char *jit_argv[4] = {};
        int   jit_argc    = 1;
        jit_argv[0]       = arena_strdup_mut(&arena, file_path);
        if (plan->test_filter != nullptr)
        {
            jit_argv[jit_argc++] = arena_strdup_mut(&arena, "--filter");
            jit_argv[jit_argc++] = arena_strdup_mut(&arena, plan->test_filter);
        }
        jit_argv[jit_argc] = nullptr;

#ifndef _WIN32
        (void)fflush(stdout);
        (void)fflush(stderr);
        pid_t jit_pid = fork();
        if (jit_pid == 0)
        {
            DiagList child_diags = {};
            jmp_buf  child_trap;
            if (json_mode)
            {
                diag_error_count_reset();
                diag_collect_begin(&child_diags);
                diag_trap_begin(&child_trap, nullptr);
                if (setjmp(child_trap) != 0)
                {
                    diag_trap_end();
                    diag_collect_end();
                    emit_test_json_error(
                        file_path,
                        json_suite_only,
                        &child_diags,
                        nullptr
                    );
                    diag_list_free(&child_diags);
                    (void)fflush(stdout);
                    (void)fflush(stderr);
                    _exit(1);
                }
            }
            int  jit_rc = 0;
            bool jit_ok = run_with_libtcc_jit(
                &arena,
                plan,
                file_path,
                c_src,
                &link_libs,
                jit_argc,
                jit_argv,
                &times,
                &jit_rc
            );
            if (json_mode)
            {
                diag_trap_end();
                diag_collect_end();
                diag_list_free(&child_diags);
            }
            (void)fflush(stdout);
            (void)fflush(stderr);
            _exit(jit_ok ? (jit_rc & 0xFF) : 126);
        }
        if (jit_pid > 0)
        {
            int   wstatus = 0;
            pid_t wrc     = -1;
            while ((wrc = waitpid(jit_pid, &wstatus, 0)) < 0)
            {
                if (errno != EINTR)
                {
                    break;
                }
            }
            if (wrc == jit_pid && WIFEXITED(wstatus))
            {
                int code = WEXITSTATUS(wstatus);
                if (code != 126)
                {
                    arena_destroy(&arena);
                    return code;
                }
            }
            else if (wrc == jit_pid && WIFSIGNALED(wstatus))
            {
                int sig = WTERMSIG(wstatus);
                if (json_mode)
                {
                    char cbuf[128] = {};
                    (void)snprintf(
                        cbuf,
                        sizeof(cbuf),
                        "test suite crashed (signal %d)",
                        sig
                    );
                    emit_test_json_error(
                        file_path,
                        json_suite_only,
                        nullptr,
                        cbuf
                    );
                }
                else
                {
                    UiTheme ct = ui_theme();
                    (void)fprintf(
                        stderr,
                        "%s%serror[BUILD]%s%s: test suite '%s' crashed (signal "
                        "%d)%s\n",
                        ct.bold,
                        ct.red,
                        ct.reset,
                        ct.bold,
                        file_path,
                        sig,
                        ct.reset
                    );
                }
                arena_destroy(&arena);
                return 128 + sig;
            }
        }
        else
#endif
        {
            int jit_rc = 0;
            if (run_with_libtcc_jit(
                    &arena,
                    plan,
                    file_path,
                    c_src,
                    &link_libs,
                    jit_argc,
                    jit_argv,
                    &times,
                    &jit_rc
                ))
            {
                arena_destroy(&arena);
                return jit_rc;
            }
        }
        if (json_mode)
        {
            diag_error_count_reset();
            diag_collect_begin(&json_diags);
            diag_trap_begin(&json_trap, nullptr);
            if (setjmp(json_trap) != 0)
            {
                diag_trap_end();
                diag_collect_end();
                (void)emitted_comma;
                emit_test_json_error(
                    file_path,
                    json_suite_only,
                    &json_diags,
                    nullptr
                );
                diag_list_free(&json_diags);
                arena_destroy(&arena);
                return 1;
            }
        }
    }
#endif

    BuildPlan bin_plan    = *plan;
    bin_plan.cmd          = CMD_RUN;
    Str         stem      = path_stem(file_path);
    const char *tinoc_dir = resolve_tinoc_dir(&arena, plan);
    u64         file_h    = fnv1a_cstr(fnv1a_init(), file_path);
    StrBuilder  out_sb    = sb_init(&arena);
    sb_append_fmt(
        &out_sb,
        "%s/bin/" STR_FMT "_%08x_test",
        tinoc_dir,
        STR_ARG(stem),
        (unsigned int)(file_h & 0xFFFFFFFFU)
    );
    bin_plan.out_path = sb_to_cstr(&out_sb, &arena);

    const char *bin_path = build_native_binary(
        &arena,
        &bin_plan,
        file_path,
        c_src,
        &link_libs,
        &times
    );

    if (json_mode)
    {
        diag_trap_end();
        diag_collect_end();
        diag_list_free(&json_diags);
        (void)fflush(stdout);
    }

    char *run_argv[4] = {};
    int   run_argc    = 1;
    run_argv[0]       = arena_strdup_mut(&arena, bin_path);
    if (plan->test_filter != nullptr)
    {
        run_argv[run_argc++] = arena_strdup_mut(&arena, "--filter");
        run_argv[run_argc++] = arena_strdup_mut(&arena, plan->test_filter);
    }
    run_argv[run_argc] = nullptr;

    int  exit_code = 0;
    bool ran       = run_process(run_argv, &exit_code);
    if (!ran)
    {
        if (json_mode)
        {
            char ebuf[512] = {};
            (void)snprintf(
                ebuf,
                sizeof(ebuf),
                "failed to execute test runner '%s'",
                bin_path
            );
            emit_test_json_error(file_path, json_suite_only, nullptr, ebuf);
            arena_destroy(&arena);
            return 1;
        }
        diag_fatal(DIAG_BUILD, "failed to execute test runner '%s'", bin_path);
    }
    if (json_mode && exit_code > 128)
    {
        char cbuf[128] = {};
        (void)snprintf(
            cbuf,
            sizeof(cbuf),
            "test suite crashed (signal %d)",
            exit_code - 128
        );
        emit_test_json_error(file_path, json_suite_only, nullptr, cbuf);
    }

    (void)emitted_comma;
    arena_destroy(&arena);
    return exit_code;
}

static int cmp_cstr_ptr(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void collect_test_files_recursive_depth(
    Arena      *arena,
    const char *dir_path,
    StrVec     *out,
    int         depth
)
{
    if (depth > MAX_WALK_DEPTH)
    {
        return;
    }

    DIR *dir = opendir(dir_path);
    if (dir == nullptr)
    {
        diag_fatal(
            DIAG_BUILD,
            "cannot open test directory '%s': %s",
            dir_path,
            strerror(errno)
        );
    }

    struct dirent *ent = nullptr;
    while ((ent = readdir(dir)) != nullptr)
    {
        if (should_skip_fmt_dir(ent->d_name, nullptr))
        {
            continue;
        }
        char child[PATH_MAX] = {};
        if (!path_fmt_checked(
                child,
                sizeof(child),
                "%s/%s",
                dir_path,
                ent->d_name
            ))
        {
            continue;
        }

        struct stat st = {};
        if (lstat(child, &st) != 0 || S_ISLNK(st.st_mode))
        {
            continue;
        }
        if (S_ISDIR(st.st_mode))
        {
            collect_test_files_recursive_depth(arena, child, out, depth + 1);
        }
        else if (S_ISREG(st.st_mode) && has_tnc_ext(ent->d_name))
        {
            vec_push(out, arena, arena_push_str(arena, str_from_cstr(child)));
        }
    }
    (void)closedir(dir);
}

static void
collect_test_files_recursive(Arena *arena, const char *dir_path, StrVec *out)
{
    collect_test_files_recursive_depth(arena, dir_path, out, 0);
}

static int run_test_command(const BuildPlan *plan)
{
    const char *target = plan->input_path;
    if (target == nullptr)
    {
        if (plan->has_config && plan->project_test_dir != nullptr &&
            dir_exists(plan->project_test_dir))
        {
            target = plan->project_test_dir;
        }
        else if (plan->has_config && plan->project_entry != nullptr &&
                 file_exists(plan->project_entry))
        {
            target = plan->project_entry;
        }
        else if (dir_exists("tests"))
        {
            target = "tests";
        }
        else if (file_exists("src/main.tnc"))
        {
            target = "src/main.tnc";
        }
        else if (file_exists("main.tnc"))
        {
            target = "main.tnc";
        }
        else
        {
            if (plan->json)
            {
                emit_test_json_error(
                    "",
                    false,
                    nullptr,
                    "no test file or directory found"
                );
                return 1;
            }
            Diag d = {
                .stage = DIAG_BUILD,
                .title = "no test file or directory found",
                .help  = "pass a file or directory (e.g. 'tinoc test "
                         "math.tnc')",
            };
            diag_emit(&d);
        }
    }

    if (!dir_exists(target))
    {
        return run_single_test_file(
            plan,
            target,
            false,
            false,
            nullptr,
            nullptr
        );
    }

    Arena    arena     = arena_create(mb(8));
    StrVec   files     = {};
    DiagList dir_diags = {};
    jmp_buf  dir_trap;
    if (plan->json)
    {
        diag_error_count_reset();
        diag_collect_begin(&dir_diags);
        diag_trap_begin(&dir_trap, nullptr);
        if (setjmp(dir_trap) != 0)
        {
            diag_trap_end();
            diag_collect_end();
            emit_test_json_error(target, false, &dir_diags, nullptr);
            diag_list_free(&dir_diags);
            arena_destroy(&arena);
            return 1;
        }
    }
    collect_test_files_recursive(&arena, target, &files);
    if (plan->json)
    {
        diag_trap_end();
        diag_collect_end();
        diag_list_free(&dir_diags);
    }

    const char **sorted = arena_push_array(&arena, const char *, files.len + 1);
    for (usize i = 0; i < files.len; i++)
    {
        sorted[i] = arena_push_cstr(&arena, files.items[i]);
    }
    if (files.len > 1)
    {
        qsort((void *)sorted, files.len, sizeof(const char *), cmp_cstr_ptr);
    }

    usize suites_run    = 0;
    usize suites_failed = 0;
    bool  need_comma    = false;

    if (plan->json)
    {
        (void)fputs("{\"version\":", stdout);
        diag_write_json_str(stdout, TINOC_VERSION);
        (void)fputs(",\"command\":\"test\",\"target\":", stdout);
        diag_write_json_str(stdout, target);
        (void)fputs(",\"suites\":[", stdout);
        (void)fflush(stdout);
    }

    for (usize i = 0; i < files.len; i++)
    {
        int rc = run_single_test_file(
            plan,
            sorted[i],
            true,
            plan->json,
            &need_comma,
            &suites_run
        );
        if (rc != 0)
        {
            suites_failed++;
        }
    }

    if (plan->json)
    {
        (void)fprintf(
            stdout,
            "],\"suites_run\":%zu,\"suites_failed\":%zu,\"ok\":%s}\n",
            suites_run,
            suites_failed,
            suites_failed == 0 ? "true" : "false"
        );
        bool write_err = (fflush(stdout) != 0) || ferror(stdout);
        arena_destroy(&arena);
        if (write_err)
        {
            return 1;
        }
        return suites_failed > 0 ? 1 : 0;
    }

    if (suites_run == 0 && !plan->quiet)
    {
        UiTheme t = ui_theme();
        (void)fprintf(
            stderr,
            "%s%stinoc[TEST]%s%s: %s%s\n"
            "  %s╰─%s no '#test' procedures found\n",
            t.bold,
            t.cyan,
            t.reset,
            t.bold,
            target,
            t.reset,
            t.dim,
            t.reset
        );
    }

    arena_destroy(&arena);
    return suites_failed > 0 ? 1 : 0;
}

// === project init / new & tinoc.tncc integration ===

static const char *join_root_rel(Arena *arena, Str root, Str rel)
{
    if (rel.len == 0)
    {
        return nullptr;
    }
    if (rel.ptr[0] == '/')
    {
        return arena_push_cstr(arena, rel);
    }
    StrBuilder sb = sb_init(arena);
    sb_append_str(&sb, root);
    sb_append_char(&sb, '/');
    sb_append_str(&sb, rel);
    return sb_to_cstr(&sb, arena);
}

static const char *host_os_name(void)
{
#if defined(__ANDROID__)
    return "android";
#elif defined(__linux__)
    return "linux";
#elif defined(__APPLE__)
    return "macos";
#elif defined(_WIN32)
    return "windows";
#elif defined(__FreeBSD__)
    return "freebsd";
#elif defined(__OpenBSD__)
    return "openbsd";
#elif defined(__NetBSD__)
    return "netbsd";
#else
    return "unknown";
#endif
}

static const char *host_arch_name(void)
{
#if defined(__x86_64__) || defined(_M_X64)
    return "x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
    return "aarch64";
#elif defined(__arm__) || defined(_M_ARM)
    return "arm";
#elif defined(__riscv) && (__riscv_xlen == 64)
    return "riscv64";
#elif defined(__i386__) || defined(_M_IX86)
    return "x86";
#else
    return "unknown";
#endif
}

static void resolve_target_triple(Arena *arena, BuildPlan *plan)
{
    if (plan->target_triple == nullptr || plan->target_triple[0] == '\0')
    {
        return;
    }
    if (plan->target_os != nullptr && plan->target_arch != nullptr)
    {
        return;
    }

    const char *raw = plan->target_triple;
    if (raw[0] == '-')
    {
        diag_fatal(
            DIAG_BUILD,
            "invalid target triple '%s' (must not start with '-')",
            raw
        );
    }
    for (usize i = 0; raw[i] != '\0'; i++)
    {
        unsigned char c = (unsigned char)raw[i];
        if (c == '/' || c == '\\' || c <= 0x20U || c == 0x7fU ||
            (raw[i] == '.' && raw[i + 1] == '.'))
        {
            diag_fatal(
                DIAG_BUILD,
                "invalid target triple '%s' (contains forbidden character or "
                "'..')",
                raw
            );
        }
    }
    const char *parts[6] = {};
    usize       lens[6]  = {};
    usize       pcount   = 0;
    const char *p        = raw;
    while (*p != '\0' && pcount < 6)
    {
        const char *start = p;
        while (*p != '\0' && *p != '-')
        {
            p++;
        }
        parts[pcount] = start;
        lens[pcount]  = (usize)(p - start);
        pcount++;
        if (*p == '-')
        {
            p++;
        }
    }

    const char *arch      = nullptr;
    const char *os        = nullptr;
    u32         ptr_width = 64U;
    const char *endian    = "little";

    for (usize i = 0; i < pcount; i++)
    {
        Str tok = { .ptr = parts[i], .len = lens[i] };
        if (arch == nullptr)
        {
            if (str_eq_cstr(tok, "x86_64") || str_eq_cstr(tok, "amd64"))
            {
                arch      = "x86_64";
                ptr_width = 64U;
            }
            else if (str_eq_cstr(tok, "aarch64") || str_eq_cstr(tok, "arm64"))
            {
                arch      = "aarch64";
                ptr_width = 64U;
            }
            else if (str_eq_cstr(tok, "arm") || str_eq_cstr(tok, "armv7") ||
                     str_eq_cstr(tok, "armv7a") || str_eq_cstr(tok, "armhf"))
            {
                arch      = "arm";
                ptr_width = 32U;
            }
            else if (str_eq_cstr(tok, "riscv64"))
            {
                arch      = "riscv64";
                ptr_width = 64U;
            }
            else if (str_eq_cstr(tok, "riscv32"))
            {
                arch      = "riscv32";
                ptr_width = 32U;
            }
            else if (str_eq_cstr(tok, "i386") || str_eq_cstr(tok, "i686") ||
                     str_eq_cstr(tok, "x86"))
            {
                arch      = "x86";
                ptr_width = 32U;
            }
            else if (str_eq_cstr(tok, "wasm32"))
            {
                arch      = "wasm32";
                ptr_width = 32U;
            }
            else if (str_eq_cstr(tok, "wasm64"))
            {
                arch      = "wasm64";
                ptr_width = 64U;
            }
            else if (str_eq_cstr(tok, "s390x") ||
                     str_eq_cstr(tok, "powerpc64") || str_eq_cstr(tok, "ppc64"))
            {
                arch      = str_eq_cstr(tok, "s390x") ? "s390x" : "ppc64";
                ptr_width = 64U;
                endian    = "big";
            }
        }
        if (str_eq_cstr(tok, "android") || str_eq_cstr(tok, "androideabi") ||
            (tok.len > 7 && strncmp(tok.ptr, "android", 7) == 0))
        {
            os = "android";
        }
        else if (os == nullptr && str_eq_cstr(tok, "linux"))
        {
            os = "linux";
        }
        else if (str_eq_cstr(tok, "darwin") || str_eq_cstr(tok, "macos") ||
                 str_eq_cstr(tok, "apple"))
        {
            os = "macos";
        }
        else if (str_eq_cstr(tok, "windows") || str_eq_cstr(tok, "win32") ||
                 str_eq_cstr(tok, "mingw32") || str_eq_cstr(tok, "mingw"))
        {
            os = "windows";
        }
        else if (str_eq_cstr(tok, "freebsd"))
        {
            os = "freebsd";
        }
        else if (str_eq_cstr(tok, "openbsd"))
        {
            os = "openbsd";
        }
        else if (str_eq_cstr(tok, "netbsd"))
        {
            os = "netbsd";
        }
        else if (str_eq_cstr(tok, "wasi") || str_eq_cstr(tok, "freestanding") ||
                 str_eq_cstr(tok, "none"))
        {
            os = str_eq_cstr(tok, "wasi") ? "wasi" : "freestanding";
        }
    }

    if (arch == nullptr || os == nullptr)
    {
        char title_buf[192] = {};
        (void)snprintf(
            title_buf,
            sizeof(title_buf),
            "unrecognized target triple '%s'",
            raw
        );
        Diag d = {
            .stage = DIAG_BUILD,
            .title = title_buf,
            .help  = "examples: 'aarch64-linux-gnu', 'x86_64-linux-gnu', "
                     "'aarch64-linux-android', 'aarch64-apple-darwin', "
                     "'x86_64-windows-gnu', 'wasm32-wasi', or 'linux-aarch64'",
        };
        diag_emit(&d);
    }

    plan->target_os        = os;
    plan->target_arch      = arch;
    plan->target_ptr_width = ptr_width;
    plan->target_endian    = endian;

    // Normalize 2-part shorthand (e.g. `linux-aarch64`, `windows-x86_64`) into
    // a standard Clang `--target=` triple; keep 3+ part triples verbatim.
    if (pcount >= 3)
    {
        plan->target_cc_triple = arena_strdup_mut(arena, raw);
    }
    else
    {
        StrBuilder tb = sb_init(arena);
        if (strcmp(os, "linux") == 0)
        {
            sb_append_fmt(&tb, "%s-linux-gnu", arch);
        }
        else if (strcmp(os, "android") == 0)
        {
            sb_append_fmt(&tb, "%s-linux-android", arch);
        }
        else if (strcmp(os, "macos") == 0)
        {
            sb_append_fmt(&tb, "%s-apple-darwin", arch);
        }
        else if (strcmp(os, "windows") == 0)
        {
            sb_append_fmt(&tb, "%s-windows-gnu", arch);
        }
        else if (strcmp(os, "wasi") == 0)
        {
            sb_append_fmt(&tb, "%s-wasi", arch);
        }
        else
        {
            sb_append_fmt(&tb, "%s-unknown-%s", arch, os);
        }
        plan->target_cc_triple = sb_to_cstr(&tb, arena);
    }
}

static bool plan_matches_target_key(const BuildPlan *plan, Str key)
{
    const char *os   = (plan != nullptr && plan->target_os != nullptr)
                           ? plan->target_os
                           : host_os_name();
    const char *arch = (plan != nullptr && plan->target_arch != nullptr)
                           ? plan->target_arch
                           : host_arch_name();
    bool        is_unix =
        (strcmp(os, "linux") == 0 || strcmp(os, "macos") == 0 ||
         strcmp(os, "android") == 0 || strcmp(os, "freebsd") == 0 ||
         strcmp(os, "openbsd") == 0 || strcmp(os, "netbsd") == 0);

    if (str_eq_cstr(key, os) || str_eq_cstr(key, arch))
    {
        return true;
    }
    if (is_unix && str_eq_cstr(key, "unix"))
    {
        return true;
    }
    if (strcmp(os, "macos") == 0 && str_eq_cstr(key, "darwin"))
    {
        return true;
    }
    if (strcmp(os, "android") == 0 && str_eq_cstr(key, "linux"))
    {
        return true;
    }
    char combo[64] = {};
    (void)snprintf(combo, sizeof(combo), "%s-%s", os, arch);
    if (str_eq_cstr(key, combo))
    {
        return true;
    }
    if (strcmp(os, "macos") == 0)
    {
        (void)snprintf(combo, sizeof(combo), "darwin-%s", arch);
        if (str_eq_cstr(key, combo))
        {
            return true;
        }
    }
    if (strcmp(os, "android") == 0)
    {
        (void)snprintf(combo, sizeof(combo), "linux-%s", arch);
        if (str_eq_cstr(key, combo))
        {
            return true;
        }
    }
    return false;
}

static void append_str_vec(Arena *arena, StrVec *dst, const StrVec *src)
{
    for (usize i = 0; i < src->len; i++)
    {
        vec_push(dst, arena, arena_push_str(arena, src->items[i]));
    }
}

static void append_unique_str(Arena *arena, StrVec *dst, Str item)
{
    for (usize i = 0; i < dst->len; i++)
    {
        if (str_eq(dst->items[i], item))
        {
            return;
        }
    }
    vec_push(dst, arena, arena_push_str(arena, item));
}

static void append_resolved_paths(
    Arena        *arena,
    StrVec       *dst,
    Str           root_dir,
    const StrVec *rel_paths
)
{
    for (usize i = 0; i < rel_paths->len; i++)
    {
        const char *resolved =
            join_root_rel(arena, root_dir, rel_paths->items[i]);
        if (resolved != nullptr && resolved[0] != '\0')
        {
            append_unique_str(arena, dst, str_from_cstr(resolved));
        }
    }
}

static void parse_pkg_config_flags(Arena *arena, BuildPlan *plan, Str output)
{
    StrVec tokens = {};
    usize  i      = 0;
    while (i < output.len)
    {
        while (i < output.len &&
               (output.ptr[i] == ' ' || output.ptr[i] == '\t' ||
                output.ptr[i] == '\r' || output.ptr[i] == '\n'))
        {
            i++;
        }
        if (i >= output.len)
        {
            break;
        }
        StrBuilder tb = sb_init(arena);
        while (i < output.len)
        {
            char c = output.ptr[i];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
            {
                break;
            }
            if (c == '\'' || c == '"')
            {
                char q = c;
                i++;
                while (i < output.len && output.ptr[i] != q)
                {
                    if (q == '"' && output.ptr[i] == '\\' && i + 1 < output.len)
                    {
                        i++;
                    }
                    sb_append_char(&tb, output.ptr[i++]);
                }
                if (i < output.len && output.ptr[i] == q)
                {
                    i++;
                }
            }
            else if (c == '\\' && i + 1 < output.len)
            {
                i++;
                sb_append_char(&tb, output.ptr[i++]);
            }
            else
            {
                sb_append_char(&tb, output.ptr[i++]);
            }
        }
        Str tok = sb_as_str(&tb);
        if (tok.len > 0)
        {
            vec_push(&tokens, arena, tok);
        }
    }

    for (usize ti = 0; ti < tokens.len; ti++)
    {
        Str tok = tokens.items[ti];
        if ((str_eq_cstr(tok, "-I") || str_eq_cstr(tok, "-L") ||
             str_eq_cstr(tok, "-D") || str_eq_cstr(tok, "-l")) &&
            ti + 1 < tokens.len)
        {
            StrBuilder jb = sb_init(arena);
            sb_append_str(&jb, tok);
            sb_append_str(&jb, tokens.items[++ti]);
            tok = sb_as_str(&jb);
        }
        if (tok.len > 2 && tok.ptr[0] == '-' && tok.ptr[1] == 'l')
        {
            Str lib = str_from_parts(tok.ptr + 2, tok.len - 2);
            append_unique_str(arena, &plan->config_links, lib);
        }
        else
        {
            vec_push(&plan->config_c_flags, arena, tok);
        }
    }
}

static bool run_capture_stdout_stderr(
    Arena      *arena,
    char *const argv[],
    int        *out_code,
    Str        *out_stdout,
    Str        *out_stderr
)
{
    int out_pipe[2] = { -1, -1 };
    int err_pipe[2] = { -1, -1 };
    if (pipe(out_pipe) != 0)
    {
        return false;
    }
    if (pipe(err_pipe) != 0)
    {
        (void)close(out_pipe[0]);
        (void)close(out_pipe[1]);
        return false;
    }

    (void)fflush(stdout);
    (void)fflush(stderr);
    pid_t pid = fork();
    if (pid < 0)
    {
        (void)close(out_pipe[0]);
        (void)close(out_pipe[1]);
        (void)close(err_pipe[0]);
        (void)close(err_pipe[1]);
        return false;
    }
    if (pid == 0)
    {
        (void)close(out_pipe[0]);
        (void)close(err_pipe[0]);
        int out_fd = out_pipe[1];
        int err_fd = err_pipe[1];
        if (out_fd != STDOUT_FILENO)
        {
            if (out_fd == STDERR_FILENO)
            {
                int duped = dup(out_fd);
                if (duped < 0)
                {
                    _exit(126);
                }
                out_fd = duped;
            }
            if (dup2(out_fd, STDOUT_FILENO) < 0)
            {
                _exit(126);
            }
            (void)close(out_fd);
        }
        if (err_fd != STDERR_FILENO)
        {
            if (dup2(err_fd, STDERR_FILENO) < 0)
            {
                _exit(126);
            }
            (void)close(err_fd);
        }
        execvp(argv[0], argv);
        _exit(127);
    }

    (void)close(out_pipe[1]);
    (void)close(err_pipe[1]);

    StrBuilder    ob       = sb_init(arena);
    StrBuilder    eb       = sb_init(arena);
    char          buf[512] = {};
    const usize   max_cap  = mb(16);
    struct pollfd pfds[2]  = {
        { .fd = out_pipe[0], .events = POLLIN },
        { .fd = err_pipe[0], .events = POLLIN },
    };
    while (pfds[0].fd >= 0 || pfds[1].fd >= 0)
    {
        int prc = poll(pfds, 2, -1);
        if (prc < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            break;
        }
        for (int pi = 0; pi < 2; pi++)
        {
            if (pfds[pi].fd < 0 ||
                (pfds[pi].revents & (POLLIN | POLLHUP | POLLERR)) == 0)
            {
                continue;
            }
            ssize_t n = read(pfds[pi].fd, buf, sizeof(buf));
            if (n > 0)
            {
                StrBuilder *dst = (pi == 0) ? &ob : &eb;
                if (dst->len < max_cap)
                {
                    usize room = max_cap - dst->len;
                    sb_append_bytes(
                        dst,
                        buf,
                        (usize)n < room ? (usize)n : room
                    );
                }
            }
            else if (n < 0 && errno == EINTR)
            {
                continue;
            }
            else
            {
                (void)close(pfds[pi].fd);
                pfds[pi].fd = -1;
            }
        }
    }
    if (pfds[0].fd >= 0)
    {
        (void)close(pfds[0].fd);
    }
    if (pfds[1].fd >= 0)
    {
        (void)close(pfds[1].fd);
    }

    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
    {
    }
    if (out_code != nullptr)
    {
        if (WIFEXITED(st))
        {
            *out_code = WEXITSTATUS(st);
        }
        else if (WIFSIGNALED(st))
        {
            *out_code = 128 + WTERMSIG(st);
        }
        else
        {
            *out_code = 1;
        }
    }
    if (out_stdout != nullptr)
    {
        *out_stdout = sb_as_str(&ob);
    }
    if (out_stderr != nullptr)
    {
        *out_stderr = sb_as_str(&eb);
    }
    return true;
}

static void resolve_pkg_config(Arena *arena, BuildPlan *plan)
{
    if (plan->config_pkg_config.len == 0)
    {
        return;
    }
    if (plan->cmd != CMD_BUILD && plan->cmd != CMD_RUN && plan->cmd != CMD_TEST)
    {
        return;
    }

    const char *pkg_cfg_bin = getenv("PKG_CONFIG");
    if (pkg_cfg_bin == nullptr || pkg_cfg_bin[0] == '\0')
    {
        pkg_cfg_bin = "pkg-config";
    }

    for (usize i = 0; i < plan->config_pkg_config.len; i++)
    {
        Str         pstr     = plan->config_pkg_config.items[i];
        const char *pkg_name = arena_push_cstr(arena, pstr);
        if (pstr.len == 0 || pkg_name[0] == '-')
        {
            diag_fatal(
                DIAG_BUILD,
                "invalid pkg-config package name '%s'",
                pkg_name
            );
        }
        for (usize j = 0; j < pstr.len; j++)
        {
            unsigned char c = (unsigned char)pstr.ptr[j];
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.' ||
                  c == '+'))
            {
                diag_fatal(
                    DIAG_BUILD,
                    "invalid character in pkg-config package name '%s'",
                    pkg_name
                );
            }
        }
        char *argv[6] = {
            arena_strdup_mut(arena, pkg_cfg_bin),
            arena_strdup_mut(arena, "--cflags"),
            arena_strdup_mut(arena, "--libs"),
            arena_strdup_mut(arena, "--"),
            arena_strdup_mut(arena, pkg_name),
            nullptr,
        };
        int  code    = 0;
        Str  out_str = STR_EMPTY;
        Str  err_str = STR_EMPTY;
        bool ok =
            run_capture_stdout_stderr(arena, argv, &code, &out_str, &err_str);
        if (!ok || code == 127)
        {
            char title_buf[160] = {};
            (void)snprintf(
                title_buf,
                sizeof(title_buf),
                "failed to invoke '%s' for pkg_config package '%s'",
                pkg_cfg_bin,
                pkg_name
            );
            Diag d = {
                .stage = DIAG_BUILD,
                .title = title_buf,
                .help  = "install 'pkg-config' or set $PKG_CONFIG to a valid "
                         "pkg-config executable",
            };
            diag_emit(&d);
        }
        if (code != 0)
        {
            char title_buf[160] = {};
            (void)snprintf(
                title_buf,
                sizeof(title_buf),
                "pkg-config failed to resolve package '%s'",
                pkg_name
            );
            const char *note =
                err_str.len > 0 ? arena_push_cstr(arena, err_str) : nullptr;
            Diag d = {
                .stage = DIAG_BUILD,
                .title = title_buf,
                .note  = note,
                .help  = "install the development package or set "
                         "PKG_CONFIG_PATH",
            };
            diag_emit(&d);
        }
        parse_pkg_config_flags(arena, plan, out_str);
    }
}

static void apply_project_config(Arena *cfg_arena, BuildPlan *plan)
{
    if (plan->eval_code != nullptr || plan->cmd == CMD_HELP ||
        plan->cmd == CMD_VERSION || plan->cmd == CMD_INIT ||
        plan->cmd == CMD_NEW)
    {
        return;
    }

    TinocConfig cfg = {};
    if (!tncc_discover_and_load(cfg_arena, ".", &cfg))
    {
        return;
    }

    plan->has_config      = true;
    plan->config_kind     = cfg.kind;
    plan->config_has_lib  = cfg.has_lib;
    plan->config_lib_name = cfg.lib_name.len > 0
                                ? arena_push_cstr(cfg_arena, cfg.lib_name)
                                : nullptr;
    plan->config_lib_entry =
        join_root_rel(cfg_arena, cfg.root_dir, cfg.lib_entry);
    plan->config_lib_kind        = cfg.lib_kind;
    plan->config_lib_emit_header = cfg.lib_emit_header;
    plan->config_bins            = cfg.bins;
    plan->config_examples        = cfg.examples;
    plan->config_profiles        = cfg.profiles;
    plan->config_features        = cfg.features;
    plan->config_has_features    = cfg.has_features;
    plan->project_root           = arena_push_cstr(cfg_arena, cfg.root_dir);
    plan->project_config_path    = arena_push_cstr(cfg_arena, cfg.config_path);
    plan->project_name           = arena_push_cstr(cfg_arena, cfg.name);
    plan->config_deps            = cfg.deps;
    plan->config_workspace_members = cfg.workspace_members;
    plan->project_entry = join_root_rel(cfg_arena, cfg.root_dir, cfg.entry);
    if (cfg.out_dir.len > 0 && !is_safe_relative_subpath(cfg.out_dir))
    {
        diag_fatal(
            DIAG_BUILD,
            "invalid build.out_dir '" STR_FMT
            "' in tinoc.tncc (must be a relative path without '..')",
            STR_ARG(cfg.out_dir)
        );
    }
    plan->project_out_dir = join_root_rel(cfg_arena, cfg.root_dir, cfg.out_dir);
    plan->project_test_dir =
        join_root_rel(cfg_arena, cfg.root_dir, cfg.test_dir);

    if (plan->workspace_root == nullptr)
    {
        plan->workspace_root = arena_push_cstr(cfg_arena, cfg.root_dir);
    }
    if (plan->cc == nullptr && cfg.cc.len > 0)
    {
        plan->cc = arena_push_cstr(cfg_arena, cfg.cc);
    }
    if (plan->std_path == nullptr && cfg.std_path.len > 0)
    {
        plan->std_path = join_root_rel(cfg_arena, cfg.root_dir, cfg.std_path);
    }
    if (plan->c_std == nullptr && cfg.c_std.len > 0)
    {
        plan->c_std = arena_push_cstr(cfg_arena, cfg.c_std);
    }
    if (!plan->fmt_style_set && cfg.has_fmt_style)
    {
        plan->fmt_style = cfg.fmt_style;
    }
    plan->config_links      = cfg.links;
    plan->config_c_flags    = cfg.c_flags;
    plan->config_fmt_ignore = cfg.fmt_ignore;

    append_resolved_paths(
        cfg_arena,
        &plan->config_c_sources,
        cfg.root_dir,
        &cfg.c_sources
    );
    append_resolved_paths(
        cfg_arena,
        &plan->config_c_includes,
        cfg.root_dir,
        &cfg.c_includes
    );
    for (usize i = 0; i < cfg.pkg_config.len; i++)
    {
        append_unique_str(
            cfg_arena,
            &plan->config_pkg_config,
            cfg.pkg_config.items[i]
        );
    }

    resolve_target_triple(cfg_arena, plan);

    if (cfg.build_script.len > 0)
    {
        plan->config_build_script =
            join_root_rel(cfg_arena, cfg.root_dir, cfg.build_script);
    }
    else
    {
        const char *auto_bs =
            join_root_rel(cfg_arena, cfg.root_dir, STR_LIT("build.tnc"));
        if (auto_bs != nullptr && file_exists(auto_bs))
        {
            plan->config_build_script = auto_bs;
        }
    }

    for (const TnccTargetCfg *tc = cfg.target_cfgs; tc != nullptr;
         tc                      = tc->next)
    {
        if (!plan_matches_target_key(plan, tc->key))
        {
            continue;
        }
        if (tc->sysroot.len > 0 && plan->target_sysroot == nullptr)
        {
            if (tc->sysroot.len >= 2 && tc->sysroot.ptr[0] == '~' &&
                tc->sysroot.ptr[1] == '/')
            {
                const char *home = getenv("HOME");
                if (home != nullptr && home[0] != '\0')
                {
                    StrBuilder sb = sb_init(cfg_arena);
                    sb_append_cstr(&sb, home);
                    sb_append_bytes(
                        &sb,
                        tc->sysroot.ptr + 1,
                        tc->sysroot.len - 1
                    );
                    plan->target_sysroot = sb_to_cstr(&sb, cfg_arena);
                }
            }
            else
            {
                plan->target_sysroot =
                    join_root_rel(cfg_arena, cfg.root_dir, tc->sysroot);
            }
        }
        for (usize i = 0; i < tc->links.len; i++)
        {
            append_unique_str(
                cfg_arena,
                &plan->config_links,
                tc->links.items[i]
            );
        }
        append_str_vec(cfg_arena, &plan->config_c_flags, &tc->c_flags);
        append_resolved_paths(
            cfg_arena,
            &plan->config_c_sources,
            cfg.root_dir,
            &tc->c_sources
        );
        append_resolved_paths(
            cfg_arena,
            &plan->config_c_includes,
            cfg.root_dir,
            &tc->c_includes
        );
        for (usize i = 0; i < tc->pkg_config.len; i++)
        {
            append_unique_str(
                cfg_arena,
                &plan->config_pkg_config,
                tc->pkg_config.items[i]
            );
        }
    }

    for (usize i = 0; i < plan->config_c_includes.len; i++)
    {
        StrBuilder ib = sb_init(cfg_arena);
        sb_append_cstr(&ib, "-I");
        sb_append_str(&ib, plan->config_c_includes.items[i]);
        vec_push(&plan->config_c_flags, cfg_arena, sb_as_str(&ib));
    }
}

static void merge_config_links(Arena *arena, const BuildPlan *plan, StrVec *out)
{
    for (usize i = 0; i < plan->config_links.len; i++)
    {
        Str lib = plan->config_links.items[i];
        if (!is_valid_link_lib(lib))
        {
            diag_fatal(
                DIAG_BUILD,
                "invalid link library name '" STR_FMT
                "' (expected [A-Za-z0-9_.+-]+, not starting with '-')",
                STR_ARG(lib)
            );
        }
        bool dup = false;
        for (usize j = 0; j < out->len; j++)
        {
            if (str_eq(out->items[j], lib))
            {
                dup = true;
                break;
            }
        }
        if (!dup)
        {
            vec_push(out, arena, arena_push_str(arena, lib));
        }
    }
}

static int scaffold_project(
    const char *dir_path,
    const char *proj_name,
    bool        is_lib,
    bool        force,
    bool        quiet
)
{
    if (!is_valid_project_name(proj_name))
    {
        diag_fatal(
            DIAG_BUILD,
            "invalid project name '%s' (allowed: [A-Za-z0-9_.-]+, excluding "
            "'.' "
            "and '..')",
            proj_name != nullptr ? proj_name : ""
        );
    }

    char cfg_path[PATH_MAX] = {};
    if (!path_fmt_checked(
            cfg_path,
            sizeof(cfg_path),
            "%s/tinoc.tncc",
            dir_path
        ))
    {
        diag_fatal(DIAG_BUILD, "project path too long: '%s'", dir_path);
    }
    if (!force && file_exists(cfg_path))
    {
        Diag d = {
            .stage = DIAG_BUILD,
            .title = "project already initialized ('tinoc.tncc' exists)",
            .help  = "pass '--force' to overwrite 'tinoc.tncc'",
        };
        diag_emit(&d);
    }

    if (!mkdir_p(dir_path))
    {
        diag_fatal(DIAG_BUILD, "failed to create directory '%s'", dir_path);
    }

    Arena      arena       = arena_create(kb(64));
    StrBuilder esc_name_sb = sb_init(&arena);
    sb_append_escaped_str(&esc_name_sb, str_from_cstr(proj_name));
    const char *esc_proj_name = sb_to_cstr(&esc_name_sb, &arena);

    u64        fp  = tncc_generate_fingerprint(str_from_cstr(proj_name));
    StrBuilder cfg = sb_init(&arena);
    sb_append_fmt(
        &cfg,
        "{\n"
        "    // Project metadata (CLI flags always override values here)\n"
        "    package: {\n"
        "        name: \"%s\",\n"
        "        version: \"0.1.0\",\n"
        "        min_tinoc_version: \"" TINOC_VERSION "\",\n"
        "        fingerprint: \"0x%016llx\",\n"
        "        kind: \"%s\",              // \"bin\" | \"lib\" | "
        "\"workspace\"\n"
        "        entry: \"%s\",    // \"src/mod.tnc\" for libraries\n"
        "    },\n"
        "\n"
        "    // C backend & linker settings\n"
        "    build: {\n"
        "        c_std: \"c11\",             // \"c11\" (default, "
        "tcc/clang/gcc) | \"c23\"\n"
        "        out_dir: \"tinoc-out\",     // compiled binaries go here\n"
        "        links: [],                // native C libs, e.g. [\"m\", "
        "\"pthread\"]\n"
        "        c_flags: [],              // extra flags passed to the C "
        "compiler\n"
        "    },\n"
        "\n"
        "    // Formatter & LSP defaults (`tinoc fmt`)\n"
        "    fmt: {\n"
        "        style: \"modern\",          // \"modern\" | \"classic\"\n"
        "        ignore: [\"tinoc-out\", \".tinoc\"],\n"
        "    },\n"
        "\n"
        "    // Test discovery directory (`tinoc test`)\n"
        "    test: {\n"
        "        dir: \"tests\",\n"
        "    },\n"
        "\n"
        "    // Local or git dependencies (Phase 2: `tinoc pkg`)\n"
        "    deps: {},\n"
        "}\n",
        esc_proj_name,
        (unsigned long long)fp,
        is_lib ? "lib" : "bin",
        is_lib ? "src/mod.tnc" : "src/main.tnc"
    );
    Str cfg_s = sb_as_str(&cfg);
    write_file_bytes(cfg_path, cfg_s.ptr, cfg_s.len);

    char gi_path[PATH_MAX] = {};
    if (!path_fmt_checked(gi_path, sizeof(gi_path), "%s/.gitignore", dir_path))
    {
        arena_destroy(&arena);
        diag_fatal(DIAG_BUILD, "project path too long: '%s'", dir_path);
    }
    if (force || !file_exists(gi_path))
    {
        const char *gi =
            "# Local Tinoc cache, generated C, and fetched packages\n"
            ".tinoc/\n"
            "\n"
            "# Compiled build artifacts\n"
            "tinoc-out/\n"
            "\n"
            "*.o\n";
        write_file_bytes(gi_path, gi, strlen(gi));
    }

    char src_path[PATH_MAX] = {};
    if (!path_fmt_checked(
            src_path,
            sizeof(src_path),
            "%s/%s",
            dir_path,
            is_lib ? "src/mod.tnc" : "src/main.tnc"
        ))
    {
        arena_destroy(&arena);
        diag_fatal(DIAG_BUILD, "project path too long: '%s'", dir_path);
    }
    if (force || !file_exists(src_path))
    {
        StrBuilder src = sb_init(&arena);
        if (is_lib)
        {
            sb_append_fmt(
                &src,
                "//! %s — Tinoc library module\n"
                "//!\n"
                "//! Quick commands:\n"
                "//!   tinoc check   type-check the library\n"
                "//!   tinoc test    run `#test` procedures\n"
                "//!   tinoc fmt     format project source files\n"
                "\n"
                "// `pub` exports types, fields, and procedures to importers.\n"
                "// Items without `pub` stay private to this module.\n"
                "pub struct Counter {\n"
                "    pub value: i32;\n"
                "    step: i32;\n"
                "}\n"
                "\n"
                "/// Creates a new Counter with a starting value and increment "
                "step.\n"
                "pub proc counter_new(start: i32, step: i32): Counter {\n"
                "    return Counter { .value = start, .step = step };\n"
                "}\n"
                "\n"
                "/// Advances the counter by one step via an explicit mutable "
                "reference (`.&`).\n"
                "pub proc counter_next(c: &mut Counter): i32 {\n"
                "    c.&.value = add_i32(c.&.value, c.&.step);\n"
                "    return c.&.value;\n"
                "}\n"
                "\n"
                "// Private module helper (no `pub` modifier).\n"
                "proc add_i32(a: i32, b: i32): i32 {\n"
                "    return a + b;\n"
                "}\n"
                "\n"
                "#test \"counter increments by step\"\n"
                "proc test_counter(): void {\n"
                "    mut c: Counter = counter_new(10, 5);\n"
                "    @assert_eq(counter_next(&mut c), 15);\n"
                "    @assert_eq(counter_next(&mut c), 20);\n"
                "    @assert_eq(c.value, 20);\n"
                "}\n",
                proj_name
            );
        }
        else
        {
            sb_append_fmt(
                &src,
                "//! %s — Tinoc starter project\n"
                "//!\n"
                "//! Quick commands:\n"
                "//!   tinoc run              build (or JIT) and run\n"
                "//!   tinoc test             run all `#test` procedures\n"
                "//!   tinoc build --release  compile optimized binary to "
                "tinoc-out/release/\n"
                "//!   tinoc fmt              format project source files\n"
                "\n"
                "// Direct C interop: declare C functions inside an `extern "
                "<header>` block.\n"
                "extern <stdio.h> {\n"
                "    proc printf(fmt: c_str, ...): c_int;\n"
                "}\n"
                "\n"
                "// Procedural Programming (PP):\n"
                "// Structs hold pure data; procedures operate on values or "
                "explicit references.\n"
                "struct Vec2 {\n"
                "    x: i32;\n"
                "    y: i32;\n"
                "}\n"
                "\n"
                "/// Returns the component-wise sum of two vectors (value "
                "semantics).\n"
                "proc vec2_add(a: Vec2, b: Vec2): Vec2 {\n"
                "    return Vec2 { .x = a.x + b.x, .y = a.y + b.y };\n"
                "}\n"
                "\n"
                "/// Scales a vector in place via an explicit mutable "
                "reference (`&mut` + `.&`).\n"
                "proc vec2_scale(v: &mut Vec2, factor: i32): void {\n"
                "    v.&.x *= factor;\n"
                "    v.&.y *= factor;\n"
                "}\n"
                "\n"
                "// Built-in unit tests: run with `tinoc test`.\n"
                "#test \"vec2 math\"\n"
                "proc test_vec2(): void {\n"
                "    let a: Vec2 = .{ .x = 2, .y = 3 };\n"
                "    let b: Vec2 = .{ .x = 4, .y = 1 };\n"
                "    mut sum: Vec2 = vec2_add(a, b);\n"
                "\n"
                "    @assert_eq(sum.x, 6);\n"
                "    @assert_eq(sum.y, 4);\n"
                "\n"
                "    vec2_scale(&mut sum, 2);\n"
                "    @assert_eq(sum.x, 12);\n"
                "    @assert_eq(sum.y, 8);\n"
                "}\n"
                "\n"
                "proc main(): c_int {\n"
                "    let a: Vec2 = .{ .x = 2, .y = 3 };\n"
                "    let b: Vec2 = .{ .x = 4, .y = 1 };\n"
                "    mut res: Vec2 = vec2_add(a, b);\n"
                "    vec2_scale(&mut res, 2);\n"
                "\n"
                "    let app_name: c_str = \"%s\";\n"
                "    printf(\"Hello from %%s! res = (%%d, %%d)\\n\", "
                "app_name, res.x, res.y);\n"
                "    return 0;\n"
                "}\n",
                proj_name,
                esc_proj_name
            );
        }
        Str src_s = sb_as_str(&src);
        write_file_bytes(src_path, src_s.ptr, src_s.len);
    }

    arena_destroy(&arena);

    if (!quiet)
    {
        UiTheme t = ui_theme();
        (void)fprintf(
            stderr,
            "%s%stinoc[%s]%s%s: %s (%s)%s\n"
            "  %s├─%s tinoc.tncc\n"
            "  %s├─%s .gitignore\n"
            "  %s╰─%s %s\n",
            t.bold,
            t.cyan,
            is_lib ? "LIB" : "BIN",
            t.reset,
            t.bold,
            proj_name,
            dir_path,
            t.reset,
            t.dim,
            t.reset,
            t.dim,
            t.reset,
            t.dim,
            t.reset,
            is_lib ? "src/mod.tnc" : "src/main.tnc"
        );
    }
    return 0;
}

static int run_init_or_new_command(const BuildPlan *plan)
{
    if (plan->cmd == CMD_NEW)
    {
        if (plan->input_path == nullptr || plan->input_path[0] == '\0')
        {
            Diag d = {
                .stage = DIAG_BUILD,
                .title = "missing project name for 'tinoc new'",
                .help  = "usage: tinoc new <name> [--bin|--lib]",
            };
            diag_emit(&d);
        }
        if (dir_exists(plan->input_path) && !plan->init_force)
        {
            char title_buf[512] = {};
            (void)snprintf(
                title_buf,
                sizeof(title_buf),
                "directory '%s' already exists",
                plan->input_path
            );
            Diag d = {
                .stage = DIAG_BUILD,
                .title = title_buf,
                .help  = "choose another name or run 'tinoc init' inside it",
            };
            diag_emit(&d);
        }
        char  dir_buf[PATH_MAX] = {};
        usize in_len            = strlen(plan->input_path);
        while (in_len > 1 && plan->input_path[in_len - 1] == '/')
        {
            in_len--;
        }
        if (in_len >= sizeof(dir_buf))
        {
            diag_fatal(
                DIAG_BUILD,
                "project path too long: '%s'",
                plan->input_path
            );
        }
        memcpy(dir_buf, plan->input_path, in_len);
        dir_buf[in_len] = '\0';

        const char *slash = strrchr(dir_buf, '/');
        const char *name  = plan->init_name != nullptr
                                ? plan->init_name
                                : (slash != nullptr ? slash + 1 : dir_buf);
        return scaffold_project(
            dir_buf,
            name,
            plan->init_lib,
            plan->init_force,
            plan->quiet
        );
    }

    char        cwd[PATH_MAX] = {};
    const char *name          = plan->init_name;
    if (name == nullptr)
    {
        if (getcwd(cwd, sizeof(cwd)) != nullptr)
        {
            const char *slash = strrchr(cwd, '/');
            name = (slash != nullptr && slash[1] != '\0') ? slash + 1 : "app";
        }
        else
        {
            name = "app";
        }
    }
    return scaffold_project(
        ".",
        name,
        plan->init_lib,
        plan->init_force,
        plan->quiet
    );
}

// === package management (`tinoc pkg` + `tinoc.lock`) ===

static bool
run_process_capture(char *const argv[], char *out, usize out_cap, int *out_code)
{
    int pipefd[2] = { -1, -1 };
    if (pipe(pipefd) != 0)
    {
        return false;
    }

    pid_t pid = fork();
    if (pid < 0)
    {
        (void)close(pipefd[0]);
        (void)close(pipefd[1]);
        return false;
    }

    if (pid == 0)
    {
        (void)close(pipefd[0]);
        if (pipefd[1] != STDOUT_FILENO)
        {
            (void)dup2(pipefd[1], STDOUT_FILENO);
            (void)close(pipefd[1]);
        }
        (void)execvp(argv[0], argv);
        _exit(127);
    }

    (void)close(pipefd[1]);
    usize total    = 0;
    bool  read_eof = false;
    if (out != nullptr && out_cap > 0)
    {
        while (total + 1 < out_cap)
        {
            ssize_t n = read(pipefd[0], out + total, out_cap - 1 - total);
            if (n < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                read_eof = true;
                break;
            }
            if (n == 0)
            {
                read_eof = true;
                break;
            }
            total += (usize)n;
        }
        out[total] = '\0';
        while (total > 0 && (out[total - 1] == '\n' || out[total - 1] == '\r' ||
                             out[total - 1] == ' ' || out[total - 1] == '\t'))
        {
            out[--total] = '\0';
        }
    }

    if (!read_eof)
    {
        char drain[256] = {};
        for (;;)
        {
            ssize_t n = read(pipefd[0], drain, sizeof(drain));
            if (n < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                break;
            }
            if (n == 0)
            {
                break;
            }
        }
    }
    (void)close(pipefd[0]);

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

static bool find_deps_brace_span(
    const char *src,
    usize       len,
    usize      *out_open,
    usize      *out_close
)
{
    usize i     = 0;
    int   depth = 0;

    while (i < len)
    {
        char c = src[i];
        if (c == '/' && i + 1 < len && src[i + 1] == '/')
        {
            i += 2;
            while (i < len && src[i] != '\n')
            {
                i++;
            }
            continue;
        }
        if (c == '/' && i + 1 < len && src[i + 1] == '*')
        {
            i += 2;
            while (i + 1 < len && !(src[i] == '*' && src[i + 1] == '/'))
            {
                i++;
            }
            i = (i + 1 < len) ? i + 2 : len;
            continue;
        }
        if (c == '"')
        {
            usize s_start = i + 1;
            i++;
            while (i < len && src[i] != '"')
            {
                if (src[i] == '\\' && i + 1 < len)
                {
                    i += 2;
                    continue;
                }
                i++;
            }
            usize s_len = i - s_start;
            if (i < len)
            {
                i++;
            }
            if (depth == 1 && s_len == 4 &&
                memcmp(src + s_start, "deps", 4) == 0)
            {
                goto check_colon;
            }
            continue;
        }
        if (c == '{')
        {
            depth++;
            i++;
            continue;
        }
        if (c == '}')
        {
            depth--;
            i++;
            continue;
        }
        if (depth == 1 &&
            ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'))
        {
            usize id_start = i;
            while (i < len &&
                   ((src[i] >= 'a' && src[i] <= 'z') ||
                    (src[i] >= 'A' && src[i] <= 'Z') ||
                    (src[i] >= '0' && src[i] <= '9') || src[i] == '_'))
            {
                i++;
            }
            if (i - id_start == 4 && memcmp(src + id_start, "deps", 4) == 0)
            {
            check_colon:
                while (i < len && (src[i] == ' ' || src[i] == '\t' ||
                                   src[i] == '\r' || src[i] == '\n'))
                {
                    i++;
                }
                if (i < len && src[i] == ':')
                {
                    i++;
                    while (i < len && (src[i] == ' ' || src[i] == '\t' ||
                                       src[i] == '\r' || src[i] == '\n'))
                    {
                        i++;
                    }
                    if (i < len && src[i] == '{')
                    {
                        usize open_idx = i;
                        int   sub      = 1;
                        i++;
                        while (i < len && sub > 0)
                        {
                            if (src[i] == '/' && i + 1 < len &&
                                src[i + 1] == '/')
                            {
                                i += 2;
                                while (i < len && src[i] != '\n')
                                {
                                    i++;
                                }
                                continue;
                            }
                            if (src[i] == '/' && i + 1 < len &&
                                src[i + 1] == '*')
                            {
                                i += 2;
                                while (i + 1 < len &&
                                       !(src[i] == '*' && src[i + 1] == '/'))
                                {
                                    i++;
                                }
                                i = (i + 1 < len) ? i + 2 : len;
                                continue;
                            }
                            if (src[i] == '"')
                            {
                                i++;
                                while (i < len && src[i] != '"')
                                {
                                    if (src[i] == '\\' && i + 1 < len)
                                    {
                                        i += 2;
                                        continue;
                                    }
                                    i++;
                                }
                                if (i < len)
                                {
                                    i++;
                                }
                                continue;
                            }
                            if (src[i] == '{')
                            {
                                sub++;
                            }
                            else if (src[i] == '}')
                            {
                                sub--;
                                if (sub == 0)
                                {
                                    *out_open  = open_idx;
                                    *out_close = i;
                                    return true;
                                }
                            }
                            i++;
                        }
                    }
                }
            }
            continue;
        }
        i++;
    }
    return false;
}

static bool find_root_close_brace(
    const char *src,
    usize       len,
    usize      *out_close_idx,
    usize      *out_last_tok_end,
    bool       *out_needs_comma
)
{
    usize depth         = 0;
    bool  root_opened   = false;
    usize last_tok_end  = 0;
    char  last_tok_char = '\0';

    usize i = 0;
    while (i < len)
    {
        char c = src[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
        {
            i++;
            continue;
        }
        if (c == '/' && i + 1 < len && src[i + 1] == '/')
        {
            i += 2;
            while (i < len && src[i] != '\n')
            {
                i++;
            }
            continue;
        }
        if (c == '/' && i + 1 < len && src[i + 1] == '*')
        {
            i += 2;
            while (i + 1 < len && !(src[i] == '*' && src[i + 1] == '/'))
            {
                i++;
            }
            i = (i + 1 < len) ? (i + 2) : len;
            continue;
        }
        if (c == '"')
        {
            i++;
            while (i < len && src[i] != '"')
            {
                if (src[i] == '\\' && i + 1 < len)
                {
                    i += 2;
                }
                else
                {
                    i++;
                }
            }
            if (i < len)
            {
                i++;
            }
            last_tok_char = '"';
            last_tok_end  = i;
            continue;
        }
        if (c == '{')
        {
            if (!root_opened)
            {
                root_opened = true;
                depth       = 1;
            }
            else
            {
                depth++;
            }
            last_tok_char = '{';
            last_tok_end  = i + 1;
            i++;
            continue;
        }
        if (c == '}')
        {
            if (depth == 1)
            {
                *out_close_idx    = i;
                *out_last_tok_end = last_tok_end;
                *out_needs_comma =
                    (last_tok_char != '{' && last_tok_char != ',');
                return true;
            }
            if (depth > 1)
            {
                depth--;
            }
            last_tok_char = '}';
            last_tok_end  = i + 1;
            i++;
            continue;
        }
        last_tok_char = c;
        last_tok_end  = i + 1;
        i++;
    }
    return false;
}

static bool is_bare_tncc_ident(Str s)
{
    if (s.len == 0)
    {
        return false;
    }
    for (usize i = 0; i < s.len; i++)
    {
        char c  = s.ptr[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  c == '_' || (i > 0 && c >= '0' && c <= '9');
        if (!ok)
        {
            return false;
        }
    }
    return true;
}

static void
write_updated_deps_tncc(Arena *arena, const char *cfg_path, const TnccDep *deps)
{
    const char *orig     = read_file_text(arena, cfg_path);
    usize       orig_len = strlen(orig);

    StrBuilder body = sb_init(arena);
    if (deps == nullptr)
    {
        sb_append_cstr(&body, "{}");
    }
    else
    {
        sb_append_cstr(&body, "{\n");
        for (const TnccDep *d = deps; d != nullptr; d = d->next)
        {
            if (is_bare_tncc_ident(d->name))
            {
                sb_append_fmt(
                    &body,
                    "        " STR_FMT ": { ",
                    STR_ARG(d->name)
                );
            }
            else
            {
                sb_append_cstr(&body, "        \"");
                sb_append_escaped_str(&body, d->name);
                sb_append_cstr(&body, "\": { ");
            }
            bool first = true;
            if (d->path.len > 0)
            {
                sb_append_cstr(&body, "path: \"");
                sb_append_escaped_str(&body, d->path);
                sb_append_char(&body, '"');
                first = false;
            }
            if (d->workspace)
            {
                sb_append_fmt(&body, "%sworkspace: true", first ? "" : ", ");
                first = false;
            }
            if (d->git.len > 0)
            {
                sb_append_fmt(&body, "%sgit: \"", first ? "" : ", ");
                sb_append_escaped_str(&body, d->git);
                sb_append_char(&body, '"');
                first = false;
            }
            if (d->tag.len > 0)
            {
                sb_append_fmt(&body, "%stag: \"", first ? "" : ", ");
                sb_append_escaped_str(&body, d->tag);
                sb_append_char(&body, '"');
                first = false;
            }
            if (d->branch.len > 0)
            {
                sb_append_fmt(&body, "%sbranch: \"", first ? "" : ", ");
                sb_append_escaped_str(&body, d->branch);
                sb_append_char(&body, '"');
                first = false;
            }
            if (d->rev.len > 0)
            {
                sb_append_fmt(&body, "%srev: \"", first ? "" : ", ");
                sb_append_escaped_str(&body, d->rev);
                sb_append_char(&body, '"');
            }
            sb_append_cstr(&body, " },\n");
        }
        sb_append_cstr(&body, "    }");
    }

    Str        body_s    = sb_as_str(&body);
    StrBuilder out       = sb_init(arena);
    usize      open_idx  = 0;
    usize      close_idx = 0;

    if (find_deps_brace_span(orig, orig_len, &open_idx, &close_idx))
    {
        sb_append_bytes(&out, orig, open_idx);
        sb_append_str(&out, body_s);
        sb_append_bytes(&out, orig + close_idx + 1, orig_len - (close_idx + 1));
    }
    else
    {
        usize root_close   = 0;
        usize last_tok_end = 0;
        bool  needs_comma  = false;
        if (!find_root_close_brace(
                orig,
                orig_len,
                &root_close,
                &last_tok_end,
                &needs_comma
            ))
        {
            diag_fatal(
                DIAG_BUILD,
                "malformed '%s': missing closing '}'",
                cfg_path
            );
        }
        if (needs_comma)
        {
            sb_append_bytes(&out, orig, last_tok_end);
            sb_append_char(&out, ',');
            sb_append_bytes(
                &out,
                orig + last_tok_end,
                root_close - last_tok_end
            );
        }
        else
        {
            sb_append_bytes(&out, orig, root_close);
        }
        sb_append_cstr(&out, "\n    deps: ");
        sb_append_str(&out, body_s);
        sb_append_cstr(&out, ",\n");
        sb_append_bytes(&out, orig + root_close, orig_len - root_close);
    }

    Str final_s = sb_as_str(&out);
    write_file_bytes(cfg_path, final_s.ptr, final_s.len);
}

static int cmp_locked_pkg_ptr(const void *a, const void *b)
{
    const TnccLockEntry *pa = *(const TnccLockEntry *const *)a;
    const TnccLockEntry *pb = *(const TnccLockEntry *const *)b;
    usize m = pa->name.len < pb->name.len ? pa->name.len : pb->name.len;
    int   c = m > 0 ? memcmp(pa->name.ptr, pb->name.ptr, m) : 0;
    if (c != 0)
    {
        return c;
    }
    if (pa->name.len < pb->name.len)
    {
        return -1;
    }
    if (pa->name.len > pb->name.len)
    {
        return 1;
    }
    return 0;
}

typedef struct
{
    u32   state[8];
    u64   bitlen;
    u8    buf[64];
    usize buflen;
} Sha256Ctx;

static u32 sha256_rotr(u32 x, u32 n)
{
    return (x >> n) | (x << (32U - n));
}

static void sha256_transform(Sha256Ctx *ctx, const u8 block[64])
{
    static const u32 K[64] = {
        0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU,
        0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U, 0xd807aa98U, 0x12835b01U,
        0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U,
        0xc19bf174U, 0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU,
        0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU, 0x983e5152U,
        0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U,
        0x06ca6351U, 0x14292967U, 0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU,
        0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
        0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U,
        0xd6990624U, 0xf40e3585U, 0x106aa070U, 0x19a4c116U, 0x1e376c08U,
        0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU,
        0x682e6ff3U, 0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
        0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U,
    };
    u32 w[64] = {};
    for (usize i = 0; i < 16; i++)
    {
        w[i] = ((u32)block[i * 4] << 24) | ((u32)block[i * 4 + 1] << 16) |
               ((u32)block[i * 4 + 2] << 8) | (u32)block[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++)
    {
        u32 s0 = sha256_rotr(w[i - 15], 7) ^ sha256_rotr(w[i - 15], 18) ^
                 (w[i - 15] >> 3);
        u32 s1 = sha256_rotr(w[i - 2], 17) ^ sha256_rotr(w[i - 2], 19) ^
                 (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    u32 a = ctx->state[0];
    u32 b = ctx->state[1];
    u32 c = ctx->state[2];
    u32 d = ctx->state[3];
    u32 e = ctx->state[4];
    u32 f = ctx->state[5];
    u32 g = ctx->state[6];
    u32 h = ctx->state[7];
    for (int i = 0; i < 64; i++)
    {
        u32 s1    = sha256_rotr(e, 6) ^ sha256_rotr(e, 11) ^ sha256_rotr(e, 25);
        u32 ch    = (e & f) ^ ((~e) & g);
        u32 temp1 = h + s1 + ch + K[i] + w[i];
        u32 s0    = sha256_rotr(a, 2) ^ sha256_rotr(a, 13) ^ sha256_rotr(a, 22);
        u32 maj   = (a & b) ^ (a & c) ^ (b & c);
        u32 temp2 = s0 + maj;
        h         = g;
        g         = f;
        f         = e;
        e         = d + temp1;
        d         = c;
        c         = b;
        b         = a;
        a         = temp1 + temp2;
    }
    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
    ctx->state[5] += f;
    ctx->state[6] += g;
    ctx->state[7] += h;
}

static void sha256_init(Sha256Ctx *ctx)
{
    ctx->state[0] = 0x6a09e667U;
    ctx->state[1] = 0xbb67ae85U;
    ctx->state[2] = 0x3c6ef372U;
    ctx->state[3] = 0xa54ff53aU;
    ctx->state[4] = 0x510e527fU;
    ctx->state[5] = 0x9b05688cU;
    ctx->state[6] = 0x1f83d9abU;
    ctx->state[7] = 0x5be0cd19U;
    ctx->bitlen   = 0;
    ctx->buflen   = 0;
}

static void sha256_update(Sha256Ctx *ctx, const void *data, usize len)
{
    const u8 *p = (const u8 *)data;
    for (usize i = 0; i < len; i++)
    {
        ctx->buf[ctx->buflen++] = p[i];
        if (ctx->buflen == 64)
        {
            sha256_transform(ctx, ctx->buf);
            ctx->bitlen += 512;
            ctx->buflen = 0;
        }
    }
}

static void sha256_final(Sha256Ctx *ctx, u8 digest[32])
{
    ctx->bitlen += (u64)ctx->buflen * 8ULL;
    ctx->buf[ctx->buflen++] = 0x80U;
    if (ctx->buflen > 56)
    {
        while (ctx->buflen < 64)
        {
            ctx->buf[ctx->buflen++] = 0;
        }
        sha256_transform(ctx, ctx->buf);
        ctx->buflen = 0;
    }
    while (ctx->buflen < 56)
    {
        ctx->buf[ctx->buflen++] = 0;
    }
    for (int i = 0; i < 8; i++)
    {
        ctx->buf[56 + i] = (u8)(ctx->bitlen >> (56 - i * 8));
    }
    sha256_transform(ctx, ctx->buf);
    for (usize i = 0; i < 8; i++)
    {
        digest[i * 4]     = (u8)(ctx->state[i] >> 24);
        digest[i * 4 + 1] = (u8)(ctx->state[i] >> 16);
        digest[i * 4 + 2] = (u8)(ctx->state[i] >> 8);
        digest[i * 4 + 3] = (u8)(ctx->state[i]);
    }
}

static int cmp_str_lex(const void *a, const void *b)
{
    const Str *sa   = (const Str *)a;
    const Str *sb   = (const Str *)b;
    usize      mlen = sa->len < sb->len ? sa->len : sb->len;
    int        r    = mlen > 0 ? memcmp(sa->ptr, sb->ptr, mlen) : 0;
    if (r != 0)
    {
        return r;
    }
    if (sa->len < sb->len)
    {
        return -1;
    }
    if (sa->len > sb->len)
    {
        return 1;
    }
    return 0;
}

static void collect_tree_rel_files_depth(
    Arena      *arena,
    const char *root_dir,
    const char *rel_prefix,
    StrVec     *out_rel,
    int         depth
)
{
    if (depth > MAX_WALK_DEPTH)
    {
        diag_fatal(
            DIAG_BUILD,
            "directory nesting too deep while hashing '%s'",
            root_dir
        );
    }
    char cur_dir[PATH_MAX] = {};
    if (rel_prefix[0] == '\0')
    {
        if (!path_fmt_checked(cur_dir, sizeof(cur_dir), "%s", root_dir))
        {
            diag_fatal(
                DIAG_BUILD,
                "path too long while hashing '%s'",
                root_dir
            );
        }
    }
    else
    {
        if (!path_fmt_checked(
                cur_dir,
                sizeof(cur_dir),
                "%s/%s",
                root_dir,
                rel_prefix
            ))
        {
            diag_fatal(
                DIAG_BUILD,
                "path too long while hashing '%s'",
                root_dir
            );
        }
    }

    DIR *dir = opendir(cur_dir);
    if (dir == nullptr)
    {
        diag_fatal(
            DIAG_BUILD,
            "failed to open directory '%s' while hashing dependency",
            cur_dir
        );
    }
    for (;;)
    {
        errno                    = 0;
        const struct dirent *ent = readdir(dir);
        if (ent == nullptr)
        {
            if (errno != 0)
            {
                (void)closedir(dir);
                diag_fatal(
                    DIAG_BUILD,
                    "failed to read directory '%s' while hashing dependency",
                    cur_dir
                );
            }
            break;
        }
        const char *name = ent->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
            strcmp(name, ".git") == 0 || strcmp(name, ".tinoc") == 0 ||
            strcmp(name, "tinoc-out") == 0)
        {
            continue;
        }
        char rel[PATH_MAX]  = {};
        char full[PATH_MAX] = {};
        if (rel_prefix[0] == '\0')
        {
            if (!path_fmt_checked(rel, sizeof(rel), "%s", name))
            {
                (void)closedir(dir);
                diag_fatal(DIAG_BUILD, "dependency path too long");
            }
        }
        else
        {
            if (!path_fmt_checked(rel, sizeof(rel), "%s/%s", rel_prefix, name))
            {
                (void)closedir(dir);
                diag_fatal(DIAG_BUILD, "dependency path too long");
            }
        }
        if (!path_fmt_checked(full, sizeof(full), "%s/%s", root_dir, rel))
        {
            (void)closedir(dir);
            diag_fatal(DIAG_BUILD, "dependency path too long");
        }
        struct stat st = {};
        if (lstat(full, &st) != 0)
        {
            (void)closedir(dir);
            diag_fatal(
                DIAG_BUILD,
                "failed to stat '%s' while hashing dependency",
                full
            );
        }
        if (S_ISDIR(st.st_mode))
        {
            collect_tree_rel_files_depth(
                arena,
                root_dir,
                rel,
                out_rel,
                depth + 1
            );
        }
        else if (S_ISREG(st.st_mode) || S_ISLNK(st.st_mode))
        {
            vec_push(out_rel, arena, arena_push_str(arena, str_from_cstr(rel)));
        }
    }
    (void)closedir(dir);
}

static Str compute_dir_sha256(Arena *arena, const char *dir_path)
{
    StrVec rels = {};
    collect_tree_rel_files_depth(arena, dir_path, "", &rels, 0);
    if (rels.len > 1)
    {
        qsort(rels.items, rels.len, sizeof(Str), cmp_str_lex);
    }

    Sha256Ctx ctx = {};
    sha256_init(&ctx);

    u8 io_buf[4096] = {};
    for (usize i = 0; i < rels.len; i++)
    {
        Str  rel            = rels.items[i];
        char full[PATH_MAX] = {};
        if (!path_fmt_checked(
                full,
                sizeof(full),
                "%s/" STR_FMT,
                dir_path,
                STR_ARG(rel)
            ))
        {
            diag_fatal(DIAG_BUILD, "dependency path too long while hashing");
        }
        struct stat lst = {};
        if (lstat(full, &lst) != 0)
        {
            diag_fatal(
                DIAG_BUILD,
                "failed to stat '%s' while hashing dependency",
                full
            );
        }
        if (S_ISLNK(lst.st_mode))
        {
            char    link_buf[PATH_MAX] = {};
            ssize_t llen = readlink(full, link_buf, sizeof(link_buf));
            if (llen < 0 || (usize)llen >= sizeof(link_buf))
            {
                diag_fatal(
                    DIAG_BUILD,
                    "failed to read symlink '%s' while hashing dependency",
                    full
                );
            }
            u64 lsz = (u64)llen;
            sha256_update(&ctx, "L\0", 2);
            sha256_update(&ctx, rel.ptr, rel.len);
            sha256_update(&ctx, "\0", 1);
            u8 sz_le[8] = {};
            for (int b = 0; b < 8; b++)
            {
                sz_le[b] = (u8)((lsz >> (b * 8)) & 0xFFU);
            }
            sha256_update(&ctx, sz_le, 8);
            sha256_update(&ctx, link_buf, (usize)llen);
            continue;
        }
        FILE *fp = fopen(full, "rb");
        if (fp == nullptr)
        {
            diag_fatal(
                DIAG_BUILD,
                "failed to open '%s' while hashing dependency",
                full
            );
        }
        struct stat st = {};
        if (fstat(fileno(fp), &st) != 0 || st.st_size < 0)
        {
            (void)fclose(fp);
            diag_fatal(
                DIAG_BUILD,
                "failed to fstat '%s' while hashing dependency",
                full
            );
        }
        u64 sz = (u64)st.st_size;
        sha256_update(&ctx, "F\0", 2);
        sha256_update(&ctx, rel.ptr, rel.len);
        sha256_update(&ctx, "\0", 1);
        u8 sz_le[8] = {};
        for (int b = 0; b < 8; b++)
        {
            sz_le[b] = (u8)((sz >> (b * 8)) & 0xFFU);
        }
        sha256_update(&ctx, sz_le, 8);
        u64 total_read = 0;
        for (;;)
        {
            usize rd = fread(io_buf, 1, sizeof(io_buf), fp);
            if (rd > 0)
            {
                sha256_update(&ctx, io_buf, rd);
                total_read += (u64)rd;
            }
            if (rd < sizeof(io_buf))
            {
                if (ferror(fp))
                {
                    (void)fclose(fp);
                    diag_fatal(
                        DIAG_BUILD,
                        "read error on '%s' while hashing dependency",
                        full
                    );
                }
                break;
            }
        }
        (void)fclose(fp);
        if (total_read != sz)
        {
            diag_fatal(
                DIAG_BUILD,
                "size mismatch on '%s' while hashing dependency",
                full
            );
        }
    }

    u8 digest[32] = {};
    sha256_final(&ctx, digest);
    static const char HEX[] = "0123456789abcdef";
    char             *out   = arena_push_array(arena, char, 65);
    for (usize i = 0; i < 32; i++)
    {
        out[i * 2]     = HEX[(digest[i] >> 4) & 0x0FU];
        out[i * 2 + 1] = HEX[digest[i] & 0x0FU];
    }
    out[64] = '\0';
    return (Str){ .ptr = out, .len = 64 };
}

static bool copy_file_bytes(const char *src_path, const char *dst_path)
{
    FILE *in = fopen(src_path, "rb");
    if (in == nullptr)
    {
        return false;
    }
    ensure_parent_dir(dst_path);
    int out_fd =
        open(dst_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644U);
    if (out_fd < 0)
    {
        (void)fclose(in);
        return false;
    }
    FILE *out = fdopen(out_fd, "wb");
    if (out == nullptr)
    {
        (void)close(out_fd);
        (void)unlink(dst_path);
        (void)fclose(in);
        return false;
    }
    u8   buf[8192] = {};
    bool ok        = true;
    for (;;)
    {
        usize rd = fread(buf, 1, sizeof(buf), in);
        if (rd > 0 && fwrite(buf, 1, rd, out) != rd)
        {
            ok = false;
            break;
        }
        if (rd < sizeof(buf))
        {
            if (ferror(in))
            {
                ok = false;
            }
            break;
        }
    }
    struct stat st = {};
    if (ok && fstat(fileno(in), &st) == 0)
    {
        (void)fchmod(fileno(out), st.st_mode & 0777U);
    }
    (void)fclose(in);
    if (fclose(out) != 0)
    {
        ok = false;
    }
    if (!ok)
    {
        (void)unlink(dst_path);
    }
    return ok;
}

static bool
copy_tree_no_git_depth(const char *src_dir, const char *dst_dir, int depth)
{
    if (depth > MAX_WALK_DEPTH)
    {
        return false;
    }
    if (!mkdir_p(dst_dir))
    {
        return false;
    }
    DIR *dir = opendir(src_dir);
    if (dir == nullptr)
    {
        return false;
    }
    bool ok = true;
    for (;;)
    {
        const struct dirent *ent = readdir(dir);
        if (ent == nullptr)
        {
            break;
        }
        const char *name = ent->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
            strcmp(name, ".git") == 0 || strcmp(name, ".tinoc") == 0 ||
            strcmp(name, "tinoc-out") == 0)
        {
            continue;
        }
        char sp[PATH_MAX] = {};
        char dp[PATH_MAX] = {};
        if (!path_fmt_checked(sp, sizeof(sp), "%s/%s", src_dir, name) ||
            !path_fmt_checked(dp, sizeof(dp), "%s/%s", dst_dir, name))
        {
            ok = false;
            break;
        }
        struct stat st = {};
        if (lstat(sp, &st) != 0)
        {
            ok = false;
            break;
        }
        if (S_ISDIR(st.st_mode))
        {
            if (!copy_tree_no_git_depth(sp, dp, depth + 1))
            {
                ok = false;
                break;
            }
        }
        else if (S_ISREG(st.st_mode))
        {
            if (!copy_file_bytes(sp, dp))
            {
                ok = false;
                break;
            }
        }
    }
    (void)closedir(dir);
    return ok;
}

static bool copy_tree_no_git(const char *src_dir, const char *dst_dir)
{
    return copy_tree_no_git_depth(src_dir, dst_dir, 0);
}

static void
save_lockfile(Arena *arena, const char *lock_path, const TnccLockEntry *pkgs)
{
    if (pkgs == nullptr)
    {
        if (file_exists(lock_path))
        {
            (void)unlink(lock_path);
        }
        return;
    }

    usize count = 0;
    for (const TnccLockEntry *p = pkgs; p != nullptr; p = p->next)
    {
        count++;
    }

    const TnccLockEntry **arr =
        arena_push_array(arena, const TnccLockEntry *, count);
    usize idx = 0;
    for (const TnccLockEntry *p = pkgs; p != nullptr; p = p->next)
    {
        arr[idx++] = p;
    }
    if (count > 1)
    {
        qsort(
            (void *)arr,
            count,
            sizeof(const TnccLockEntry *),
            cmp_locked_pkg_ptr
        );
    }

    StrBuilder sb = sb_init(arena);
    sb_append_cstr(
        &sb,
        "// Auto-generated by `tinoc pkg` — commit this file for "
        "reproducible builds\n"
        "{\n"
        "    version: 1,\n"
        "    packages: {\n"
    );

    for (usize i = 0; i < count; i++)
    {
        const TnccLockEntry *p = arr[i];
        if (is_bare_tncc_ident(p->name))
        {
            sb_append_fmt(&sb, "        " STR_FMT ": {\n", STR_ARG(p->name));
        }
        else
        {
            sb_append_cstr(&sb, "        \"");
            sb_append_escaped_str(&sb, p->name);
            sb_append_cstr(&sb, "\": {\n");
        }
        sb_append_cstr(&sb, "            git: \"");
        sb_append_escaped_str(&sb, p->git);
        sb_append_cstr(&sb, "\",\n");
        if (p->tag.len > 0)
        {
            sb_append_cstr(&sb, "            tag: \"");
            sb_append_escaped_str(&sb, p->tag);
            sb_append_cstr(&sb, "\",\n");
        }
        if (p->branch.len > 0)
        {
            sb_append_cstr(&sb, "            branch: \"");
            sb_append_escaped_str(&sb, p->branch);
            sb_append_cstr(&sb, "\",\n");
        }
        sb_append_cstr(&sb, "            rev: \"");
        sb_append_escaped_str(&sb, p->rev);
        sb_append_cstr(&sb, "\",\n");
        if (p->fingerprint.len > 0)
        {
            sb_append_cstr(&sb, "            fingerprint: \"");
            sb_append_escaped_str(&sb, p->fingerprint);
            sb_append_cstr(&sb, "\",\n");
        }
        if (p->sha256.len > 0)
        {
            sb_append_cstr(&sb, "            sha256: \"");
            sb_append_escaped_str(&sb, p->sha256);
            sb_append_cstr(&sb, "\",\n");
        }
        sb_append_cstr(&sb, "        },\n");
    }

    sb_append_cstr(&sb, "    },\n}\n");
    Str out = sb_as_str(&sb);
    write_file_bytes(lock_path, out.ptr, out.len);
}

static void git_push_hardened_prefix(
    Arena *arena,
    char **argv,
    usize *idx,
    bool   allow_transport,
    bool   allow_file_proto
)
{
    argv[(*idx)++] = arena_strdup_mut(arena, "git");
    argv[(*idx)++] = arena_strdup_mut(arena, "-c");
    argv[(*idx)++] = arena_strdup_mut(arena, "core.hooksPath=/dev/null");
    argv[(*idx)++] = arena_strdup_mut(arena, "-c");
    argv[(*idx)++] = arena_strdup_mut(arena, "core.fsmonitor=false");
    argv[(*idx)++] = arena_strdup_mut(arena, "-c");
    argv[(*idx)++] = arena_strdup_mut(arena, "core.attributesFile=/dev/null");
    argv[(*idx)++] = arena_strdup_mut(arena, "-c");
    argv[(*idx)++] = arena_strdup_mut(arena, "diff.external=");
    argv[(*idx)++] = arena_strdup_mut(arena, "-c");
    argv[(*idx)++] = arena_strdup_mut(arena, "core.pager=cat");
    if (allow_transport)
    {
        argv[(*idx)++] = arena_strdup_mut(arena, "-c");
        argv[(*idx)++] = arena_strdup_mut(arena, "protocol.allow=never");
        argv[(*idx)++] = arena_strdup_mut(arena, "-c");
        argv[(*idx)++] = arena_strdup_mut(arena, "protocol.https.allow=always");
        argv[(*idx)++] = arena_strdup_mut(arena, "-c");
        argv[(*idx)++] = arena_strdup_mut(arena, "protocol.ssh.allow=always");
        if (allow_file_proto)
        {
            argv[(*idx)++] = arena_strdup_mut(arena, "-c");
            argv[(*idx)++] =
                arena_strdup_mut(arena, "protocol.file.allow=always");
        }
    }
}

static Str git_read_head_rev(Arena *arena, const char *pkg_dir)
{
    char *argv[32] = {};
    usize n        = 0;
    git_push_hardened_prefix(arena, argv, &n, false, false);
    argv[n++]     = arena_strdup_mut(arena, "-C");
    argv[n++]     = arena_strdup_mut(arena, pkg_dir);
    argv[n++]     = arena_strdup_mut(arena, "rev-parse");
    argv[n++]     = arena_strdup_mut(arena, "HEAD");
    argv[n]       = nullptr;
    char buf[128] = {};
    int  rc       = 0;
    if (run_process_capture(argv, buf, sizeof(buf), &rc) && rc == 0 &&
        buf[0] != '\0')
    {
        return arena_push_str(arena, str_from_cstr(buf));
    }
    return STR_EMPTY;
}

static Str git_read_origin_url(Arena *arena, const char *pkg_dir)
{
    char *argv[32] = {};
    usize n        = 0;
    git_push_hardened_prefix(arena, argv, &n, false, false);
    argv[n++]          = arena_strdup_mut(arena, "-C");
    argv[n++]          = arena_strdup_mut(arena, pkg_dir);
    argv[n++]          = arena_strdup_mut(arena, "remote");
    argv[n++]          = arena_strdup_mut(arena, "get-url");
    argv[n++]          = arena_strdup_mut(arena, "origin");
    argv[n]            = nullptr;
    char buf[PATH_MAX] = {};
    int  rc            = 0;
    if (run_process_capture(argv, buf, sizeof(buf), &rc) && rc == 0 &&
        buf[0] != '\0')
    {
        return arena_push_str(arena, str_from_cstr(buf));
    }
    return STR_EMPTY;
}

static void
git_run_fetch(Arena *arena, const char *pkg_dir, Str dep_name, bool is_remote)
{
    char *fetch_argv[40] = {};
    usize fa             = 0;
    git_push_hardened_prefix(arena, fetch_argv, &fa, true, !is_remote);
    fetch_argv[fa++] = arena_strdup_mut(arena, "-C");
    fetch_argv[fa++] = arena_strdup_mut(arena, pkg_dir);
    fetch_argv[fa++] = arena_strdup_mut(arena, "fetch");
    fetch_argv[fa++] = arena_strdup_mut(arena, "--quiet");
    fetch_argv[fa++] = arena_strdup_mut(arena, "--no-recurse-submodules");
    fetch_argv[fa++] = arena_strdup_mut(arena, "--all");
    fetch_argv[fa++] = arena_strdup_mut(arena, "--tags");
    fetch_argv[fa++] = arena_strdup_mut(arena, "--prune");
    fetch_argv[fa]   = nullptr;

    int rc = 0;
    if (!run_process(fetch_argv, &rc) || rc != 0)
    {
        diag_fatal(
            DIAG_BUILD,
            "git fetch failed for dependency '" STR_FMT "'",
            STR_ARG(dep_name)
        );
    }
}

static Str git_fetch_dep(
    Arena         *arena,
    const char    *config_root,
    const TnccDep *dep,
    Str            locked_rev,
    bool           force_update,
    bool           quiet
)
{
    require_valid_dep_name(dep->name);

    const char *root = config_root != nullptr ? config_root : ".";

    char pkgs_dir[PATH_MAX] = {};
    if (!path_fmt_checked(pkgs_dir, sizeof(pkgs_dir), "%s/.tinoc/pkgs", root))
    {
        diag_fatal(DIAG_BUILD, "packages directory path too long");
    }
    if (!mkdir_p(pkgs_dir))
    {
        diag_fatal(DIAG_BUILD, "failed to create packages directory");
    }

    char pkg_dir[PATH_MAX] = {};
    if (!path_fmt_checked(
            pkg_dir,
            sizeof(pkg_dir),
            "%s/" STR_FMT,
            pkgs_dir,
            STR_ARG(dep->name)
        ))
    {
        diag_fatal(
            DIAG_BUILD,
            "package path too long for dependency '" STR_FMT "'",
            STR_ARG(dep->name)
        );
    }

    char git_meta[PATH_MAX] = {};
    if (!path_fmt_checked(git_meta, sizeof(git_meta), "%s/.git", pkg_dir))
    {
        diag_fatal(
            DIAG_BUILD,
            "git metadata path too long for dependency '" STR_FMT "'",
            STR_ARG(dep->name)
        );
    }

    struct stat pkg_st = {};
    if (lstat(pkg_dir, &pkg_st) == 0 && S_ISLNK(pkg_st.st_mode))
    {
        diag_fatal(
            DIAG_BUILD,
            "refusing symlinked package directory '%s' for dependency '" STR_FMT
            "'",
            pkg_dir,
            STR_ARG(dep->name)
        );
    }
    struct stat gm_st = {};
    if (lstat(git_meta, &gm_st) == 0 && S_ISLNK(gm_st.st_mode))
    {
        diag_fatal(
            DIAG_BUILD,
            "refusing symlinked git metadata '%s' for dependency '" STR_FMT "'",
            git_meta,
            STR_ARG(dep->name)
        );
    }

    const char *git_url = arena_push_cstr(arena, dep->git);
    if (!is_allowed_git_url(git_url))
    {
        diag_fatal(
            DIAG_BUILD,
            "unsafe git URL '%s' for dependency '" STR_FMT "'",
            git_url,
            STR_ARG(dep->name)
        );
    }

    if (dir_exists(git_meta))
    {
        Str cur_url = git_read_origin_url(arena, pkg_dir);
        if (!str_eq(cur_url, dep->git))
        {
            (void)remove_tree(pkg_dir);
        }
    }

    bool cloned    = false;
    bool did_fetch = false;
    bool is_remote = is_remote_git_url(git_url);

    if (!dir_exists(git_meta))
    {
        if (dir_exists(pkg_dir))
        {
            (void)remove_tree(pkg_dir);
        }
        if (!quiet)
        {
            UiTheme t = ui_theme();
            (void)fprintf(
                stderr,
                "%s%stinoc[PKG]%s%s: fetching '" STR_FMT "'%s  %s%s%s\n",
                t.bold,
                t.cyan,
                t.reset,
                t.bold,
                STR_ARG(dep->name),
                t.reset,
                t.dim,
                git_url,
                t.reset
            );
        }

        char *clone_argv[40] = {};
        usize ca             = 0;
        git_push_hardened_prefix(arena, clone_argv, &ca, true, !is_remote);
        clone_argv[ca++] = arena_strdup_mut(arena, "clone");
        clone_argv[ca++] = arena_strdup_mut(arena, "--quiet");
        clone_argv[ca++] = arena_strdup_mut(arena, "--no-recurse-submodules");
        clone_argv[ca++] = arena_strdup_mut(arena, "--");
        clone_argv[ca++] = arena_strdup_mut(arena, git_url);
        clone_argv[ca++] = arena_strdup_mut(arena, pkg_dir);
        clone_argv[ca]   = nullptr;

        int  rc = 0;
        bool ok = run_process(clone_argv, &rc);
        if (!ok || rc == 127)
        {
            diag_fatal(
                DIAG_BUILD,
                "failed to invoke 'git' while fetching dependency '" STR_FMT
                "'",
                STR_ARG(dep->name)
            );
        }
        if (rc != 0)
        {
            diag_fatal(
                DIAG_BUILD,
                "git clone failed for dependency '" STR_FMT "' (%s)",
                STR_ARG(dep->name),
                git_url
            );
        }
        cloned = true;
    }
    else if (force_update || locked_rev.len == 0)
    {
        git_run_fetch(arena, pkg_dir, dep->name, is_remote);
        did_fetch = true;
    }

    const char *target_ref = nullptr;
    if (!force_update && locked_rev.len > 0)
    {
        target_ref = arena_push_cstr(arena, locked_rev);
    }
    else if (dep->rev.len > 0)
    {
        target_ref = arena_push_cstr(arena, dep->rev);
    }
    else if (dep->tag.len > 0)
    {
        target_ref = arena_push_cstr(arena, dep->tag);
    }
    else if (dep->branch.len > 0)
    {
        if (dep->branch.ptr[0] == '-')
        {
            diag_fatal(
                DIAG_BUILD,
                "invalid git branch '" STR_FMT "' for dependency '" STR_FMT "'",
                STR_ARG(dep->branch),
                STR_ARG(dep->name)
            );
        }
        StrBuilder br = sb_init(arena);
        sb_append_fmt(&br, "origin/" STR_FMT, STR_ARG(dep->branch));
        target_ref = sb_to_cstr(&br, arena);
    }
    else if (!cloned && force_update)
    {
        target_ref = "origin/HEAD";
    }

    if (target_ref != nullptr)
    {
        if (target_ref[0] == '-')
        {
            diag_fatal(
                DIAG_BUILD,
                "invalid git ref '%s' for dependency '" STR_FMT "'",
                target_ref,
                STR_ARG(dep->name)
            );
        }
        char *co_argv[32] = {};
        usize coa         = 0;
        git_push_hardened_prefix(arena, co_argv, &coa, false, false);
        co_argv[coa++] = arena_strdup_mut(arena, "-C");
        co_argv[coa++] = arena_strdup_mut(arena, pkg_dir);
        co_argv[coa++] = arena_strdup_mut(arena, "checkout");
        co_argv[coa++] = arena_strdup_mut(arena, "--quiet");
        co_argv[coa++] = arena_strdup_mut(arena, target_ref);
        co_argv[coa++] = arena_strdup_mut(arena, "--");
        co_argv[coa]   = nullptr;
        int rc         = 0;
        if (!run_process(co_argv, &rc) || rc != 0)
        {
            if (!cloned && !did_fetch)
            {
                git_run_fetch(arena, pkg_dir, dep->name, is_remote);
                rc = 0;
                if (!run_process(co_argv, &rc) || rc != 0)
                {
                    diag_fatal(
                        DIAG_BUILD,
                        "git checkout '%s' failed for dependency '" STR_FMT "'",
                        target_ref,
                        STR_ARG(dep->name)
                    );
                }
            }
            else
            {
                diag_fatal(
                    DIAG_BUILD,
                    "git checkout '%s' failed for dependency '" STR_FMT "'",
                    target_ref,
                    STR_ARG(dep->name)
                );
            }
        }
    }

    Str rev = git_read_head_rev(arena, pkg_dir);
    if (rev.len == 0)
    {
        diag_fatal(
            DIAG_BUILD,
            "failed to resolve HEAD commit for dependency '" STR_FMT "'",
            STR_ARG(dep->name)
        );
    }
    return rev;
}

static bool lock_matches_dep(const TnccLockEntry *lp, const TnccDep *dep)
{
    if (lp == nullptr || dep == nullptr)
    {
        return false;
    }
    if (!str_eq(lp->git, dep->git))
    {
        return false;
    }
    if (!str_eq(lp->tag, dep->tag))
    {
        return false;
    }
    if (!str_eq(lp->branch, dep->branch))
    {
        return false;
    }
    if (dep->rev.len > 0 && !str_eq(lp->rev, dep->rev))
    {
        return false;
    }
    return lp->rev.len > 0;
}

static void sync_all_git_deps(
    Arena         *arena,
    const char    *config_root,
    const TnccDep *deps,
    bool           force_update,
    const char    *only_pkg,
    bool           quiet
)
{
    if (only_pkg != nullptr && only_pkg[0] != '\0')
    {
        require_valid_dep_name(str_from_cstr(only_pkg));
    }

    const char *root = config_root != nullptr ? config_root : ".";
    char        lock_path[PATH_MAX] = {};
    if (!path_fmt_checked(lock_path, sizeof(lock_path), "%s/tinoc.lock", root))
    {
        diag_fatal(DIAG_BUILD, "lockfile path too long");
    }

    TnccLockEntry *existing     = tncc_load_lockfile(arena, lock_path);
    TnccLockEntry  new_head     = {};
    TnccLockEntry *new_tail     = &new_head;
    bool           has_any_git  = false;
    bool           lock_changed = false;

    for (const TnccDep *d = deps; d != nullptr; d = d->next)
    {
        if (d->git.len == 0)
        {
            continue;
        }
        require_valid_dep_name(d->name);
        has_any_git = true;

        const TnccLockEntry *prev = nullptr;
        for (const TnccLockEntry *lp = existing; lp != nullptr; lp = lp->next)
        {
            if (str_eq(lp->name, d->name))
            {
                prev = lp;
                break;
            }
        }

        bool is_target =
            (only_pkg == nullptr || str_eq_cstr(d->name, only_pkg));
        bool do_update = force_update && is_target;

        Str locked_rev = lock_matches_dep(prev, d) ? prev->rev : STR_EMPTY;

        char pkg_dir[PATH_MAX] = {};
        if (!path_fmt_checked(
                pkg_dir,
                sizeof(pkg_dir),
                "%s/.tinoc/pkgs/" STR_FMT,
                root,
                STR_ARG(d->name)
            ))
        {
            diag_fatal(
                DIAG_BUILD,
                "package path too long for dependency '" STR_FMT "'",
                STR_ARG(d->name)
            );
        }
        char git_meta[PATH_MAX] = {};
        if (!path_fmt_checked(git_meta, sizeof(git_meta), "%s/.git", pkg_dir))
        {
            diag_fatal(
                DIAG_BUILD,
                "package path too long for dependency '" STR_FMT "'",
                STR_ARG(d->name)
            );
        }

        struct stat pkg_st = {};
        if (lstat(pkg_dir, &pkg_st) == 0 && S_ISLNK(pkg_st.st_mode))
        {
            diag_fatal(
                DIAG_BUILD,
                "refusing symlinked package directory '%s' for dependency "
                "'" STR_FMT "'",
                pkg_dir,
                STR_ARG(d->name)
            );
        }
        struct stat gm_st = {};
        if (lstat(git_meta, &gm_st) == 0 && S_ISLNK(gm_st.st_mode))
        {
            diag_fatal(
                DIAG_BUILD,
                "refusing symlinked git metadata '%s' for dependency '" STR_FMT
                "'",
                git_meta,
                STR_ARG(d->name)
            );
        }

        bool needs_sync =
            do_update || !dir_exists(git_meta) || locked_rev.len == 0;
        if (!needs_sync)
        {
            Str cur_url  = git_read_origin_url(arena, pkg_dir);
            Str cur_head = git_read_head_rev(arena, pkg_dir);
            if (!str_eq(cur_url, d->git) || !str_eq(cur_head, locked_rev))
            {
                needs_sync = true;
            }
        }

        Str resolved_rev = locked_rev;
        if (needs_sync)
        {
            resolved_rev =
                git_fetch_dep(arena, root, d, locked_rev, do_update, quiet);
            if (!do_update && locked_rev.len > 0 &&
                !str_eq(resolved_rev, locked_rev))
            {
                diag_fatal(
                    DIAG_BUILD,
                    "lockfile revision mismatch for dependency '" STR_FMT
                    "' (locked " STR_FMT ", got " STR_FMT ")",
                    STR_ARG(d->name),
                    STR_ARG(locked_rev),
                    STR_ARG(resolved_rev)
                );
            }
        }

        Str  dep_fp                 = {};
        char dep_cfg_path[PATH_MAX] = {};
        if (path_fmt_checked(
                dep_cfg_path,
                sizeof(dep_cfg_path),
                "%s/.tinoc/pkgs/" STR_FMT "/tinoc.tncc",
                root,
                STR_ARG(d->name)
            ))
        {
            struct stat dcfg_st = {};
            if (lstat(dep_cfg_path, &dcfg_st) == 0)
            {
                if (S_ISLNK(dcfg_st.st_mode))
                {
                    diag_fatal(
                        DIAG_BUILD,
                        "refusing symlinked config '%s' for dependency "
                        "'" STR_FMT "'",
                        dep_cfg_path,
                        STR_ARG(d->name)
                    );
                }
                if (S_ISREG(dcfg_st.st_mode))
                {
                    TinocConfig dep_cfg = {};
                    if (tncc_load_file(arena, dep_cfg_path, &dep_cfg) &&
                        dep_cfg.has_fingerprint)
                    {
                        dep_fp = dep_cfg.fingerprint_str;
                    }
                }
            }
        }

        if (!do_update && prev != nullptr && lock_matches_dep(prev, d) &&
            prev->fingerprint.len > 0 && !str_eq(prev->fingerprint, dep_fp))
        {
            if (dep_fp.len == 0)
            {
                diag_fatal(
                    DIAG_BUILD,
                    "fingerprint missing for dependency '" STR_FMT
                    "' (locked " STR_FMT
                    ", but package.fingerprint was removed); run 'tinoc pkg "
                    "update' if the package identity changed intentionally",
                    STR_ARG(d->name),
                    STR_ARG(prev->fingerprint)
                );
            }
            diag_fatal(
                DIAG_BUILD,
                "fingerprint mismatch for dependency '" STR_FMT
                "' (locked " STR_FMT ", got " STR_FMT
                "); run 'tinoc pkg update' if the package identity changed "
                "intentionally",
                STR_ARG(d->name),
                STR_ARG(prev->fingerprint),
                STR_ARG(dep_fp)
            );
        }

        Str dep_sha = compute_dir_sha256(arena, pkg_dir);
        if (!do_update && prev != nullptr && lock_matches_dep(prev, d) &&
            prev->sha256.len > 0 && !str_eq(prev->sha256, dep_sha))
        {
            diag_fatal(
                DIAG_BUILD,
                "SHA-256 integrity mismatch for dependency '" STR_FMT
                "' (locked " STR_FMT ", got " STR_FMT
                "); run 'tinoc pkg update' if the dependency changed "
                "intentionally",
                STR_ARG(d->name),
                STR_ARG(prev->sha256),
                STR_ARG(dep_sha)
            );
        }

        if (prev == nullptr || !str_eq(prev->rev, resolved_rev) ||
            !str_eq(prev->fingerprint, dep_fp) ||
            !str_eq(prev->sha256, dep_sha) || !lock_matches_dep(prev, d))
        {
            lock_changed = true;
        }

        TnccLockEntry *entry = arena_push(arena, TnccLockEntry);
        *entry               = (TnccLockEntry){
                          .name        = d->name,
                          .git         = d->git,
                          .tag         = d->tag,
                          .branch      = d->branch,
                          .rev         = resolved_rev,
                          .fingerprint = dep_fp,
                          .sha256      = dep_sha,
        };
        new_tail = new_tail->next = entry;
    }

    usize prev_count = 0;
    for (const TnccLockEntry *lp = existing; lp != nullptr; lp = lp->next)
    {
        prev_count++;
    }
    usize new_count = 0;
    for (const TnccLockEntry *lp = new_head.next; lp != nullptr; lp = lp->next)
    {
        new_count++;
    }

    if (prev_count != new_count)
    {
        lock_changed = true;
    }

    if (!has_any_git)
    {
        if (file_exists(lock_path))
        {
            (void)unlink(lock_path);
        }
        return;
    }

    if (lock_changed || !file_exists(lock_path))
    {
        save_lockfile(arena, lock_path, new_head.next);
    }
}

static Str infer_git_pkg_name(Arena *arena, const char *git_url)
{
    usize len = strlen(git_url);
    while (len > 0 && git_url[len - 1] == '/')
    {
        len--;
    }
    if (len >= 4 && memcmp(git_url + len - 4, ".git", 4) == 0)
    {
        len -= 4;
    }
    usize start = len;
    while (start > 0 && git_url[start - 1] != '/' && git_url[start - 1] != ':')
    {
        start--;
    }
    if (start >= len)
    {
        return STR_EMPTY;
    }
    return arena_push_str(arena, str_from_parts(git_url + start, len - start));
}

static void print_pkg_tree_node(
    Arena               *arena,
    const char          *pkg_root,
    const TnccDep       *deps,
    const TnccLockEntry *locked,
    const char          *prefix,
    StrVec              *visited_stack,
    UiTheme              t
)
{
    for (const TnccDep *d = deps; d != nullptr; d = d->next)
    {
        bool        is_last = (d->next == nullptr);
        const char *branch  = is_last ? "╰─" : "├─";

        char dep_dir[PATH_MAX] = {};
        bool resolved          = try_dep_root_resolution(
            arena,
            pkg_root,
            d,
            dep_dir,
            sizeof(dep_dir)
        );

        char        canon[PATH_MAX] = {};
        const char *canon_p =
            (resolved && realpath(dep_dir, canon) != nullptr) ? canon : dep_dir;

        bool is_cycle = false;
        if (resolved)
        {
            for (usize vi = 0; vi < visited_stack->len; vi++)
            {
                if (str_eq_cstr(visited_stack->items[vi], canon_p))
                {
                    is_cycle = true;
                    break;
                }
            }
        }

        TinocConfig child_cfg     = {};
        bool        has_child_cfg = false;
        if (resolved && !is_cycle)
        {
            char child_tncc[PATH_MAX] = {};
            if (path_fmt_checked(
                    child_tncc,
                    sizeof(child_tncc),
                    "%s/tinoc.tncc",
                    dep_dir
                ) &&
                file_exists(child_tncc))
            {
                has_child_cfg = tncc_load_file(arena, child_tncc, &child_cfg);
            }
        }

        Str ver = has_child_cfg && child_cfg.version.len > 0 ? child_cfg.version
                                                             : STR_EMPTY;

        (void)fprintf(
            stderr,
            "%s%s%s%s %s" STR_FMT "%s",
            prefix,
            t.dim,
            branch,
            t.reset,
            t.bold,
            STR_ARG(d->name),
            t.reset
        );
        if (ver.len > 0)
        {
            (
                void
            )fprintf(stderr, " %sv" STR_FMT "%s", t.dim, STR_ARG(ver), t.reset);
        }

        if (d->path.len > 0)
        {
            (void)fprintf(
                stderr,
                "  %s(path: " STR_FMT ")%s",
                t.dim,
                STR_ARG(d->path),
                t.reset
            );
        }
        else if (d->workspace)
        {
            (void)fprintf(stderr, "  %s(workspace)%s", t.dim, t.reset);
        }
        else if (d->git.len > 0)
        {
            Str short_rev = STR_EMPTY;
            Str short_sha = STR_EMPTY;
            for (const TnccLockEntry *lp = locked; lp != nullptr; lp = lp->next)
            {
                if (str_eq(lp->name, d->name))
                {
                    if (lp->rev.len >= 7)
                    {
                        short_rev = str_from_parts(lp->rev.ptr, 7);
                    }
                    if (lp->sha256.len >= 12)
                    {
                        short_sha = str_from_parts(lp->sha256.ptr, 12);
                    }
                    break;
                }
            }
            char vdir[PATH_MAX] = {};
            bool vendored       = path_fmt_checked(
                                vdir,
                                sizeof(vdir),
                                "%s/vendor/" STR_FMT,
                                pkg_root,
                                STR_ARG(d->name)
                            ) &&
                            dir_exists(vdir);
            (void)fprintf(stderr, "  %s(git: " STR_FMT, t.dim, STR_ARG(d->git));
            if (short_rev.len > 0)
            {
                (void)fprintf(stderr, " @" STR_FMT, STR_ARG(short_rev));
            }
            if (short_sha.len > 0)
            {
                (void)fprintf(stderr, " sha256:" STR_FMT, STR_ARG(short_sha));
            }
            if (vendored)
            {
                (void)fprintf(stderr, " [vendored]");
            }
            (void)fprintf(stderr, ")%s", t.reset);
        }

        if (is_cycle)
        {
            (void)fprintf(stderr, " %s(*)%s", t.yellow, t.reset);
        }
        (void)fputc('\n', stderr);

        if (has_child_cfg && child_cfg.deps != nullptr && !is_cycle)
        {
            char                 child_lock[PATH_MAX] = {};
            const TnccLockEntry *child_locked         = locked;
            if (path_fmt_checked(
                    child_lock,
                    sizeof(child_lock),
                    "%s/tinoc.lock",
                    dep_dir
                ) &&
                file_exists(child_lock))
            {
                child_locked = tncc_load_lockfile(arena, child_lock);
            }
            StrBuilder np = sb_init(arena);
            sb_append_fmt(&np, "%s%s", prefix, is_last ? "   " : "│  ");
            usize saved_len = visited_stack->len;
            vec_push(
                visited_stack,
                arena,
                arena_push_str(arena, str_from_cstr(canon_p))
            );
            print_pkg_tree_node(
                arena,
                dep_dir,
                child_cfg.deps,
                child_locked,
                sb_to_cstr(&np, arena),
                visited_stack,
                t
            );
            visited_stack->len = saved_len;
        }
    }
}

static void emit_pkg_tree_nodes_json(
    Arena               *arena,
    const char          *pkg_root,
    const TnccDep       *deps,
    const TnccLockEntry *locked,
    StrVec              *visited_stack
)
{
    (void)fputc('[', stdout);
    bool first = true;
    for (const TnccDep *d = deps; d != nullptr; d = d->next)
    {
        if (!first)
        {
            (void)fputc(',', stdout);
        }
        first = false;

        char dep_dir[PATH_MAX] = {};
        bool resolved          = try_dep_root_resolution(
            arena,
            pkg_root,
            d,
            dep_dir,
            sizeof(dep_dir)
        );
        char        canon[PATH_MAX] = {};
        const char *canon_p =
            (resolved && realpath(dep_dir, canon) != nullptr) ? canon : dep_dir;

        bool is_cycle = false;
        if (resolved)
        {
            for (usize vi = 0; vi < visited_stack->len; vi++)
            {
                if (str_eq_cstr(visited_stack->items[vi], canon_p))
                {
                    is_cycle = true;
                    break;
                }
            }
        }

        TinocConfig child_cfg     = {};
        bool        has_child_cfg = false;
        if (resolved && !is_cycle)
        {
            char child_tncc[PATH_MAX] = {};
            if (path_fmt_checked(
                    child_tncc,
                    sizeof(child_tncc),
                    "%s/tinoc.tncc",
                    dep_dir
                ) &&
                file_exists(child_tncc))
            {
                has_child_cfg = tncc_load_file(arena, child_tncc, &child_cfg);
            }
        }

        const char *src_kind =
            d->path.len > 0
                ? "path"
                : (d->workspace ? "workspace" : (d->git.len > 0 ? "git" : ""));
        Str rev = STR_EMPTY;
        for (const TnccLockEntry *lp = locked; lp != nullptr; lp = lp->next)
        {
            if (str_eq(lp->name, d->name) && lp->rev.len > 0)
            {
                rev = lp->rev;
                break;
            }
        }

        (void)fputs("{\"name\":", stdout);
        diag_write_json_str_n(stdout, d->name.ptr, d->name.len);
        (void)fputs(",\"version\":", stdout);
        if (has_child_cfg && child_cfg.version.len > 0)
        {
            diag_write_json_str_n(
                stdout,
                child_cfg.version.ptr,
                child_cfg.version.len
            );
        }
        else
        {
            (void)fputs("\"\"", stdout);
        }
        (void)fputs(",\"source\":", stdout);
        diag_write_json_str(stdout, src_kind);
        (void)fputs(",\"path\":", stdout);
        if (d->path.len > 0)
        {
            diag_write_json_str_n(stdout, d->path.ptr, d->path.len);
        }
        else
        {
            (void)fputs("\"\"", stdout);
        }
        (void)fputs(",\"git\":", stdout);
        if (d->git.len > 0)
        {
            diag_write_json_str_n(stdout, d->git.ptr, d->git.len);
        }
        else
        {
            (void)fputs("\"\"", stdout);
        }
        (void)fputs(",\"rev\":", stdout);
        if (rev.len > 0)
        {
            diag_write_json_str_n(stdout, rev.ptr, rev.len);
        }
        else
        {
            (void)fputs("\"\"", stdout);
        }
        (void)fprintf(
            stdout,
            ",\"cycle\":%s,\"dependencies\":",
            is_cycle ? "true" : "false"
        );
        if (has_child_cfg && child_cfg.deps != nullptr && !is_cycle)
        {
            char                 child_lock[PATH_MAX] = {};
            const TnccLockEntry *child_locked         = locked;
            if (path_fmt_checked(
                    child_lock,
                    sizeof(child_lock),
                    "%s/tinoc.lock",
                    dep_dir
                ) &&
                file_exists(child_lock))
            {
                child_locked = tncc_load_lockfile(arena, child_lock);
            }
            usize saved_len = visited_stack->len;
            vec_push(
                visited_stack,
                arena,
                arena_push_str(arena, str_from_cstr(canon_p))
            );
            emit_pkg_tree_nodes_json(
                arena,
                dep_dir,
                child_cfg.deps,
                child_locked,
                visited_stack
            );
            visited_stack->len = saved_len;
        }
        else
        {
            (void)fputs("[]", stdout);
        }
        (void)fputc('}', stdout);
    }
    (void)fputc(']', stdout);
}

static int run_pkg_command(const BuildPlan *plan)
{
    if (plan->json && plan->pkg_subcmd != PKG_CMD_LIST &&
        plan->pkg_subcmd != PKG_CMD_TREE)
    {
        diag_fatal(
            DIAG_BUILD,
            "'--json' is only supported for 'pkg list' and 'pkg tree'"
        );
    }
    if (!plan->has_config || plan->project_config_path == nullptr)
    {
        Diag d = {
            .stage = DIAG_BUILD,
            .title = "no 'tinoc.tncc' found in current or parent directories",
            .help  = "run 'tinoc init' first to initialize a Tinoc project",
        };
        diag_emit(&d);
    }

    UiTheme t     = ui_theme();
    Arena   arena = arena_create(kb(256));

    if (plan->pkg_subcmd == PKG_CMD_LIST)
    {
        char lock_path[PATH_MAX] = {};
        if (!path_fmt_checked(
                lock_path,
                sizeof(lock_path),
                "%s/tinoc.lock",
                plan->project_root != nullptr ? plan->project_root : "."
            ))
        {
            arena_destroy(&arena);
            diag_fatal(DIAG_BUILD, "lockfile path too long");
        }
        const TnccLockEntry *locked = tncc_load_lockfile(&arena, lock_path);

        if (plan->json)
        {
            TinocConfig self_cfg = {};
            bool        has_self =
                tncc_load_file(&arena, plan->project_config_path, &self_cfg);
            (void)fputs("{\"schema_version\":1,\"version\":", stdout);
            diag_write_json_str(stdout, TINOC_VERSION);
            (void)fputs(
                ",\"command\":\"pkg list\",\"ok\":true,\"package\":",
                stdout
            );
            diag_write_json_str(
                stdout,
                plan->project_name != nullptr ? plan->project_name : "project"
            );
            (void)fputs(",\"package_version\":", stdout);
            if (has_self && self_cfg.version.len > 0)
            {
                diag_write_json_str_n(
                    stdout,
                    self_cfg.version.ptr,
                    self_cfg.version.len
                );
            }
            else
            {
                (void)fputs("\"\"", stdout);
            }
            (void)fputs(",\"dependencies\":[", stdout);
            bool first = true;
            for (const TnccDep *d = plan->config_deps; d != nullptr;
                 d                = d->next)
            {
                if (!first)
                {
                    (void)fputc(',', stdout);
                }
                first = false;
                const char *src_kind =
                    d->path.len > 0
                        ? "path"
                        : (d->workspace ? "workspace"
                                        : (d->git.len > 0 ? "git" : ""));
                Str rev = STR_EMPTY;
                for (const TnccLockEntry *lp = locked; lp != nullptr;
                     lp                      = lp->next)
                {
                    if (str_eq(lp->name, d->name) && lp->rev.len > 0)
                    {
                        rev = lp->rev;
                        break;
                    }
                }
                (void)fputs("{\"name\":", stdout);
                diag_write_json_str_n(stdout, d->name.ptr, d->name.len);
                (void)fputs(",\"source\":", stdout);
                diag_write_json_str(stdout, src_kind);
                (void)fputs(",\"path\":", stdout);
                if (d->path.len > 0)
                {
                    diag_write_json_str_n(stdout, d->path.ptr, d->path.len);
                }
                else
                {
                    (void)fputs("\"\"", stdout);
                }
                (void)fputs(",\"git\":", stdout);
                if (d->git.len > 0)
                {
                    diag_write_json_str_n(stdout, d->git.ptr, d->git.len);
                }
                else
                {
                    (void)fputs("\"\"", stdout);
                }
                (void)fputs(",\"rev\":", stdout);
                if (rev.len > 0)
                {
                    diag_write_json_str_n(stdout, rev.ptr, rev.len);
                }
                else
                {
                    (void)fputs("\"\"", stdout);
                }
                (void)fputc('}', stdout);
            }
            (void)fputs("]}\n", stdout);
            (void)fflush(stdout);
            arena_destroy(&arena);
            return 0;
        }

        (void)fprintf(
            stderr,
            "%s%stinoc[PKG]%s%s: %s%s\n",
            t.bold,
            t.cyan,
            t.reset,
            t.bold,
            plan->project_name != nullptr ? plan->project_name : "project",
            t.reset
        );
        if (plan->config_deps == nullptr)
        {
            (
                void
            )fprintf(stderr, "  %s╰─%s (no dependencies)\n", t.dim, t.reset);
            arena_destroy(&arena);
            return 0;
        }
        for (const TnccDep *d = plan->config_deps; d != nullptr; d = d->next)
        {
            const char *branch = d->next == nullptr ? "╰─" : "├─";
            if (d->path.len > 0)
            {
                (void)fprintf(
                    stderr,
                    "  %s%s%s %s" STR_FMT "%s  %spath: " STR_FMT "%s\n",
                    t.dim,
                    branch,
                    t.reset,
                    t.bold,
                    STR_ARG(d->name),
                    t.reset,
                    t.dim,
                    STR_ARG(d->path),
                    t.reset
                );
            }
            else if (d->workspace)
            {
                (void)fprintf(
                    stderr,
                    "  %s%s%s %s" STR_FMT "%s  %sworkspace%s\n",
                    t.dim,
                    branch,
                    t.reset,
                    t.bold,
                    STR_ARG(d->name),
                    t.reset,
                    t.dim,
                    t.reset
                );
            }
            else if (d->git.len > 0)
            {
                Str short_rev = STR_EMPTY;
                for (const TnccLockEntry *lp = locked; lp != nullptr;
                     lp                      = lp->next)
                {
                    if (str_eq(lp->name, d->name) && lp->rev.len >= 7)
                    {
                        short_rev = str_from_parts(lp->rev.ptr, 7);
                        break;
                    }
                }

                (void)fprintf(
                    stderr,
                    "  %s%s%s %s" STR_FMT "%s  %sgit: " STR_FMT "%s" STR_FMT
                    "%s\n",
                    t.dim,
                    branch,
                    t.reset,
                    t.bold,
                    STR_ARG(d->name),
                    t.reset,
                    t.dim,
                    STR_ARG(d->git),
                    short_rev.len > 0 ? " @" : "",
                    STR_ARG(short_rev),
                    t.reset
                );
            }
        }
        arena_destroy(&arena);
        return 0;
    }

    if (plan->pkg_subcmd == PKG_CMD_TREE)
    {
        const char *root =
            plan->project_root != nullptr ? plan->project_root : ".";
        StrVec visited              = {};
        char   canon_root[PATH_MAX] = {};
        if (realpath(root, canon_root) != nullptr)
        {
            vec_push(
                &visited,
                &arena,
                arena_push_str(&arena, str_from_cstr(canon_root))
            );
        }

        if (plan->json)
        {
            (void)fputs("{\"schema_version\":1,\"version\":", stdout);
            diag_write_json_str(stdout, TINOC_VERSION);
            (
                void
            )fputs(",\"command\":\"pkg tree\",\"ok\":true,\"root\":", stdout);
            diag_write_json_str(
                stdout,
                plan->project_name != nullptr ? plan->project_name : "workspace"
            );
            (void)fputs(",\"kind\":", stdout);
            diag_write_json_str(
                stdout,
                plan->config_kind == TNCC_KIND_WORKSPACE ? "workspace"
                                                         : "package"
            );
            (void)fputs(",\"nodes\":", stdout);
            if (plan->config_kind == TNCC_KIND_WORKSPACE)
            {
                (void)fputc('[', stdout);
                bool first_m = true;
                for (usize mi = 0; mi < plan->config_workspace_members.len;
                     mi++)
                {
                    Str m = plan->config_workspace_members.items[mi];
                    if (!is_safe_relative_subpath(m) ||
                        (m.len == 1 && m.ptr[0] == '.'))
                    {
                        continue;
                    }
                    char mdir[PATH_MAX] = {};
                    char mcfg[PATH_MAX] = {};
                    if (!path_fmt_checked(
                            mdir,
                            sizeof(mdir),
                            "%s/" STR_FMT,
                            root,
                            STR_ARG(m)
                        ) ||
                        !path_fmt_checked(
                            mcfg,
                            sizeof(mcfg),
                            "%s/tinoc.tncc",
                            mdir
                        ))
                    {
                        continue;
                    }
                    TinocConfig member_cfg = {};
                    if (!tncc_load_file(&arena, mcfg, &member_cfg))
                    {
                        continue;
                    }
                    char                 mlock[PATH_MAX] = {};
                    const TnccLockEntry *mlocked         = nullptr;
                    if (path_fmt_checked(
                            mlock,
                            sizeof(mlock),
                            "%s/tinoc.lock",
                            mdir
                        ))
                    {
                        mlocked = tncc_load_lockfile(&arena, mlock);
                    }
                    if (!first_m)
                    {
                        (void)fputc(',', stdout);
                    }
                    first_m = false;
                    (void)fputs("{\"name\":", stdout);
                    diag_write_json_str_n(
                        stdout,
                        member_cfg.name.ptr,
                        member_cfg.name.len
                    );
                    (void)fputs(",\"version\":", stdout);
                    diag_write_json_str_n(
                        stdout,
                        member_cfg.version.ptr,
                        member_cfg.version.len
                    );
                    (void)fputs(",\"path\":", stdout);
                    diag_write_json_str_n(stdout, m.ptr, m.len);
                    (void)fputs(",\"dependencies\":", stdout);
                    emit_pkg_tree_nodes_json(
                        &arena,
                        mdir,
                        member_cfg.deps,
                        mlocked,
                        &visited
                    );
                    (void)fputc('}', stdout);
                }
                (void)fputc(']', stdout);
            }
            else
            {
                char                 lock_path[PATH_MAX] = {};
                const TnccLockEntry *locked              = nullptr;
                if (path_fmt_checked(
                        lock_path,
                        sizeof(lock_path),
                        "%s/tinoc.lock",
                        root
                    ))
                {
                    locked = tncc_load_lockfile(&arena, lock_path);
                }
                emit_pkg_tree_nodes_json(
                    &arena,
                    root,
                    plan->config_deps,
                    locked,
                    &visited
                );
            }
            (void)fputs("}\n", stdout);
            (void)fflush(stdout);
            arena_destroy(&arena);
            return 0;
        }

        if (plan->config_kind == TNCC_KIND_WORKSPACE)
        {
            (void)fprintf(
                stderr,
                "%s%stinoc[PKG TREE]%s%s: workspace (%zu members)%s\n",
                t.bold,
                t.cyan,
                t.reset,
                t.bold,
                plan->config_workspace_members.len,
                t.reset
            );
            for (usize mi = 0; mi < plan->config_workspace_members.len; mi++)
            {
                Str  m       = plan->config_workspace_members.items[mi];
                bool is_last = (mi + 1 == plan->config_workspace_members.len);
                if (!is_safe_relative_subpath(m) ||
                    (m.len == 1 && m.ptr[0] == '.'))
                {
                    continue;
                }
                char mdir[PATH_MAX] = {};
                char mcfg[PATH_MAX] = {};
                if (!path_fmt_checked(
                        mdir,
                        sizeof(mdir),
                        "%s/" STR_FMT,
                        root,
                        STR_ARG(m)
                    ) ||
                    !path_fmt_checked(
                        mcfg,
                        sizeof(mcfg),
                        "%s/tinoc.tncc",
                        mdir
                    ))
                {
                    continue;
                }
                TinocConfig member_cfg = {};
                if (!tncc_load_file(&arena, mcfg, &member_cfg))
                {
                    continue;
                }
                char                 mlock[PATH_MAX] = {};
                const TnccLockEntry *mlocked         = nullptr;
                if (path_fmt_checked(
                        mlock,
                        sizeof(mlock),
                        "%s/tinoc.lock",
                        mdir
                    ))
                {
                    mlocked = tncc_load_lockfile(&arena, mlock);
                }
                (void)fprintf(
                    stderr,
                    "  %s%s%s %s" STR_FMT "%s %sv" STR_FMT " (" STR_FMT ")%s\n",
                    t.dim,
                    is_last ? "╰─" : "├─",
                    t.reset,
                    t.bold,
                    STR_ARG(member_cfg.name),
                    t.reset,
                    t.dim,
                    STR_ARG(member_cfg.version),
                    STR_ARG(m),
                    t.reset
                );
                if (member_cfg.deps != nullptr)
                {
                    print_pkg_tree_node(
                        &arena,
                        mdir,
                        member_cfg.deps,
                        mlocked,
                        is_last ? "     " : "  │  ",
                        &visited,
                        t
                    );
                }
            }
            arena_destroy(&arena);
            return 0;
        }

        char                 lock_path[PATH_MAX] = {};
        const TnccLockEntry *locked              = nullptr;
        if (path_fmt_checked(
                lock_path,
                sizeof(lock_path),
                "%s/tinoc.lock",
                root
            ))
        {
            locked = tncc_load_lockfile(&arena, lock_path);
        }
        (void)fprintf(
            stderr,
            "%s%stinoc[PKG TREE]%s%s: %s%s\n",
            t.bold,
            t.cyan,
            t.reset,
            t.bold,
            plan->project_name != nullptr ? plan->project_name : "project",
            t.reset
        );
        if (plan->config_deps == nullptr)
        {
            (
                void
            )fprintf(stderr, "  %s╰─%s (no dependencies)\n", t.dim, t.reset);
        }
        else
        {
            print_pkg_tree_node(
                &arena,
                root,
                plan->config_deps,
                locked,
                "  ",
                &visited,
                t
            );
        }
        arena_destroy(&arena);
        return 0;
    }

    if (plan->pkg_subcmd == PKG_CMD_VENDOR)
    {
        const char *root =
            plan->project_root != nullptr ? plan->project_root : ".";
        const char *vendor_rel =
            (plan->pkg_name != nullptr && plan->pkg_name[0] != '\0')
                ? plan->pkg_name
                : "vendor";
        char vendor_root[PATH_MAX] = {};
        if (vendor_rel[0] == '/')
        {
            if (!path_fmt_checked(
                    vendor_root,
                    sizeof(vendor_root),
                    "%s",
                    vendor_rel
                ))
            {
                arena_destroy(&arena);
                diag_fatal(DIAG_BUILD, "vendor directory path too long");
            }
        }
        else if (!path_fmt_checked(
                     vendor_root,
                     sizeof(vendor_root),
                     "%s/%s",
                     root,
                     vendor_rel
                 ))
        {
            arena_destroy(&arena);
            diag_fatal(DIAG_BUILD, "vendor directory path too long");
        }

        if (!mkdir_p(vendor_root))
        {
            arena_destroy(&arena);
            diag_fatal(
                DIAG_BUILD,
                "failed to create vendor directory '%s'",
                vendor_root
            );
        }

        usize vendored_count = 0;

        if (plan->config_kind == TNCC_KIND_WORKSPACE)
        {
            for (usize mi = 0; mi < plan->config_workspace_members.len; mi++)
            {
                Str m = plan->config_workspace_members.items[mi];
                if (!is_safe_relative_subpath(m) ||
                    (m.len == 1 && m.ptr[0] == '.'))
                {
                    continue;
                }
                char mdir[PATH_MAX] = {};
                char mcfg[PATH_MAX] = {};
                if (!path_fmt_checked(
                        mdir,
                        sizeof(mdir),
                        "%s/" STR_FMT,
                        root,
                        STR_ARG(m)
                    ) ||
                    !path_fmt_checked(
                        mcfg,
                        sizeof(mcfg),
                        "%s/tinoc.tncc",
                        mdir
                    ))
                {
                    continue;
                }
                TinocConfig member_cfg = {};
                if (!tncc_load_file(&arena, mcfg, &member_cfg) ||
                    member_cfg.deps == nullptr)
                {
                    continue;
                }
                if (!plan->offline)
                {
                    sync_all_git_deps(
                        &arena,
                        mdir,
                        member_cfg.deps,
                        false,
                        nullptr,
                        plan->quiet
                    );
                }
                for (const TnccDep *d = member_cfg.deps; d != nullptr;
                     d                = d->next)
                {
                    if (d->git.len == 0)
                    {
                        continue;
                    }
                    require_valid_dep_name(d->name);
                    char src_pkg[PATH_MAX] = {};
                    char dst_pkg[PATH_MAX] = {};
                    if (!path_fmt_checked(
                            src_pkg,
                            sizeof(src_pkg),
                            "%s/.tinoc/pkgs/" STR_FMT,
                            mdir,
                            STR_ARG(d->name)
                        ) ||
                        !path_fmt_checked(
                            dst_pkg,
                            sizeof(dst_pkg),
                            "%s/" STR_FMT,
                            vendor_root,
                            STR_ARG(d->name)
                        ))
                    {
                        arena_destroy(&arena);
                        diag_fatal(DIAG_BUILD, "vendor path too long");
                    }
                    if (!dir_exists(src_pkg))
                    {
                        arena_destroy(&arena);
                        diag_fatal(
                            DIAG_BUILD,
                            "dependency '" STR_FMT
                            "' is not fetched; run 'tinoc pkg sync' first",
                            STR_ARG(d->name)
                        );
                    }
                    if (dir_exists(dst_pkg))
                    {
                        (void)remove_tree(dst_pkg);
                    }
                    if (!copy_tree_no_git(src_pkg, dst_pkg))
                    {
                        arena_destroy(&arena);
                        diag_fatal(
                            DIAG_BUILD,
                            "failed to vendor dependency '" STR_FMT
                            "' into '%s'",
                            STR_ARG(d->name),
                            dst_pkg
                        );
                    }
                    vendored_count++;
                }
            }
        }
        else
        {
            if (!plan->offline && plan->config_deps != nullptr)
            {
                sync_all_git_deps(
                    &arena,
                    root,
                    plan->config_deps,
                    false,
                    nullptr,
                    plan->quiet
                );
            }
            for (const TnccDep *d = plan->config_deps; d != nullptr;
                 d                = d->next)
            {
                if (d->git.len == 0)
                {
                    continue;
                }
                require_valid_dep_name(d->name);
                char src_pkg[PATH_MAX] = {};
                char dst_pkg[PATH_MAX] = {};
                if (!path_fmt_checked(
                        src_pkg,
                        sizeof(src_pkg),
                        "%s/.tinoc/pkgs/" STR_FMT,
                        root,
                        STR_ARG(d->name)
                    ) ||
                    !path_fmt_checked(
                        dst_pkg,
                        sizeof(dst_pkg),
                        "%s/" STR_FMT,
                        vendor_root,
                        STR_ARG(d->name)
                    ))
                {
                    arena_destroy(&arena);
                    diag_fatal(DIAG_BUILD, "vendor path too long");
                }
                if (!dir_exists(src_pkg))
                {
                    arena_destroy(&arena);
                    diag_fatal(
                        DIAG_BUILD,
                        "dependency '" STR_FMT
                        "' is not fetched; run 'tinoc pkg sync' first",
                        STR_ARG(d->name)
                    );
                }
                if (dir_exists(dst_pkg))
                {
                    (void)remove_tree(dst_pkg);
                }
                if (!copy_tree_no_git(src_pkg, dst_pkg))
                {
                    arena_destroy(&arena);
                    diag_fatal(
                        DIAG_BUILD,
                        "failed to vendor dependency '" STR_FMT "' into '%s'",
                        STR_ARG(d->name),
                        dst_pkg
                    );
                }
                vendored_count++;
            }
        }

        if (!plan->quiet)
        {
            (void)fprintf(
                stderr,
                "%s%stinoc[PKG]%s%s: vendored %zu %s%s\n"
                "  %s╰─%s %s%sok%s  %s\n",
                t.bold,
                t.cyan,
                t.reset,
                t.bold,
                vendored_count,
                vendored_count == 1 ? "dependency" : "dependencies",
                t.reset,
                t.dim,
                t.reset,
                t.bold,
                t.green,
                t.reset,
                vendor_rel
            );
        }
        arena_destroy(&arena);
        return 0;
    }

    if (plan->pkg_subcmd == PKG_CMD_UPDATE || plan->pkg_subcmd == PKG_CMD_SYNC)
    {
        bool is_update = (plan->pkg_subcmd == PKG_CMD_UPDATE);
        if (plan->offline)
        {
            arena_destroy(&arena);
            diag_fatal(
                DIAG_BUILD,
                "cannot run 'tinoc pkg %s' while '--offline' is set",
                is_update ? "update" : "sync"
            );
        }
        if (plan->pkg_name != nullptr && plan->pkg_name[0] != '\0' &&
            !is_valid_dep_name(str_from_cstr(plan->pkg_name)))
        {
            arena_destroy(&arena);
            diag_fatal(
                DIAG_BUILD,
                "invalid dependency name '%s' (allowed: [A-Za-z0-9_-]+)",
                plan->pkg_name
            );
        }
        sync_all_git_deps(
            &arena,
            plan->project_root,
            plan->config_deps,
            is_update,
            plan->pkg_name,
            plan->quiet
        );
        if (!plan->quiet)
        {
            (void)fprintf(
                stderr,
                "%s%stinoc[PKG]%s%s: %s%s\n"
                "  %s╰─%s %s%sok%s  tinoc.lock up to date\n",
                t.bold,
                t.cyan,
                t.reset,
                t.bold,
                is_update ? "updated dependencies" : "synced dependencies",
                t.reset,
                t.dim,
                t.reset,
                t.bold,
                t.green,
                t.reset
            );
        }
        arena_destroy(&arena);
        return 0;
    }

    Str target_name = STR_EMPTY;
    if (plan->pkg_name != nullptr && plan->pkg_name[0] != '\0')
    {
        target_name = str_from_cstr(plan->pkg_name);
    }
    else if (plan->pkg_subcmd == PKG_CMD_ADD && plan->pkg_git != nullptr)
    {
        target_name = infer_git_pkg_name(&arena, plan->pkg_git);
    }

    if (target_name.len == 0)
    {
        arena_destroy(&arena);
        Diag d = {
            .stage = DIAG_BUILD,
            .title = "missing dependency name",
            .help  = plan->pkg_subcmd == PKG_CMD_ADD
                         ? "usage: tinoc pkg add <name> --path <dir> | "
                           "--git <url> | --workspace"
                         : "usage: tinoc pkg remove <name>",
        };
        diag_emit(&d);
    }

    if (!is_valid_dep_name(target_name))
    {
        char bad_name[128] = {};
        (
            void
        )snprintf(bad_name, sizeof(bad_name), STR_FMT, STR_ARG(target_name));
        arena_destroy(&arena);
        diag_fatal(
            DIAG_BUILD,
            "invalid dependency name '%s' (allowed: [A-Za-z0-9_-]+)",
            bad_name
        );
    }

    if (plan->pkg_subcmd == PKG_CMD_ADD)
    {
        if (plan->pkg_path == nullptr && plan->pkg_git == nullptr &&
            !plan->pkg_workspace)
        {
            arena_destroy(&arena);
            Diag d = {
                .stage = DIAG_BUILD,
                .title = "missing dependency source for 'tinoc pkg add'",
                .help  = "pass '--path <dir>', '--git <url>', or '--workspace'",
            };
            diag_emit(&d);
        }

        TnccDep  head     = {};
        TnccDep *tail     = &head;
        bool     replaced = false;

        TnccDep new_spec = {
            .name   = target_name,
            .path   = plan->pkg_path != nullptr ? str_from_cstr(plan->pkg_path)
                                                : STR_EMPTY,
            .git    = plan->pkg_git != nullptr ? str_from_cstr(plan->pkg_git)
                                               : STR_EMPTY,
            .tag    = plan->pkg_tag != nullptr ? str_from_cstr(plan->pkg_tag)
                                               : STR_EMPTY,
            .branch = plan->pkg_branch != nullptr
                          ? str_from_cstr(plan->pkg_branch)
                          : STR_EMPTY,
            .rev    = plan->pkg_rev != nullptr ? str_from_cstr(plan->pkg_rev)
                                               : STR_EMPTY,
            .workspace = plan->pkg_workspace,
        };

        for (const TnccDep *d = plan->config_deps; d != nullptr; d = d->next)
        {
            TnccDep *copy = arena_push(&arena, TnccDep);
            *copy         = *d;
            copy->next    = nullptr;
            if (str_eq(d->name, target_name))
            {
                *copy    = new_spec;
                replaced = true;
            }
            tail = tail->next = copy;
        }

        if (!replaced)
        {
            TnccDep *added = arena_push(&arena, TnccDep);
            *added         = new_spec;
            tail->next     = added;
        }

        if (plan->pkg_git != nullptr &&
            (plan->pkg_git[0] == '\0' || plan->pkg_git[0] == '-' ||
             !is_allowed_git_url(plan->pkg_git)))
        {
            char dep_buf[128] = {};
            (
                void
            )snprintf(dep_buf, sizeof(dep_buf), STR_FMT, STR_ARG(target_name));
            const char *bad_url = plan->pkg_git;
            arena_destroy(&arena);
            diag_fatal(
                DIAG_BUILD,
                "unsafe git URL '%s' for dependency '%s'",
                bad_url,
                dep_buf
            );
        }

        write_updated_deps_tncc(&arena, plan->project_config_path, head.next);
        if (plan->pkg_git != nullptr && !plan->offline)
        {
            const char *name_z = arena_push_cstr(&arena, target_name);
            sync_all_git_deps(
                &arena,
                plan->project_root,
                head.next,
                true,
                name_z,
                plan->quiet
            );
        }
        else if (plan->project_root != nullptr)
        {
            char pkg_dir[PATH_MAX] = {};
            if (path_fmt_checked(
                    pkg_dir,
                    sizeof(pkg_dir),
                    "%s/.tinoc/pkgs/" STR_FMT,
                    plan->project_root,
                    STR_ARG(target_name)
                ) &&
                dir_exists(pkg_dir))
            {
                (void)remove_tree(pkg_dir);
            }
            if (!plan->offline)
            {
                sync_all_git_deps(
                    &arena,
                    plan->project_root,
                    head.next,
                    false,
                    nullptr,
                    true
                );
            }
        }

        if (!plan->quiet)
        {
            (void)fprintf(
                stderr,
                "%s%stinoc[PKG]%s%s: %s '" STR_FMT "'%s\n"
                "  %s╰─%s %s%sok%s  updated %s\n",
                t.bold,
                t.cyan,
                t.reset,
                t.bold,
                replaced ? "updated" : "added",
                STR_ARG(target_name),
                t.reset,
                t.dim,
                t.reset,
                t.bold,
                t.green,
                t.reset,
                plan->project_config_path
            );
        }
        arena_destroy(&arena);
        return 0;
    }

    // PKG_CMD_REMOVE
    TnccDep  head    = {};
    TnccDep *tail    = &head;
    bool     removed = false;

    for (const TnccDep *d = plan->config_deps; d != nullptr; d = d->next)
    {
        if (str_eq(d->name, target_name))
        {
            removed = true;
            continue;
        }
        TnccDep *copy = arena_push(&arena, TnccDep);
        *copy         = *d;
        copy->next    = nullptr;
        tail = tail->next = copy;
    }

    if (!removed)
    {
        arena_destroy(&arena);
        char title_buf[128] = {};
        (void)snprintf(
            title_buf,
            sizeof(title_buf),
            "dependency '" STR_FMT "' not found in tinoc.tncc",
            STR_ARG(target_name)
        );
        Diag d = {
            .stage = DIAG_BUILD,
            .title = title_buf,
            .help  = "run 'tinoc pkg list' to see configured dependencies",
        };
        diag_emit(&d);
    }

    write_updated_deps_tncc(&arena, plan->project_config_path, head.next);
    if (plan->project_root != nullptr)
    {
        char pkg_dir[PATH_MAX] = {};
        if (!path_fmt_checked(
                pkg_dir,
                sizeof(pkg_dir),
                "%s/.tinoc/pkgs/" STR_FMT,
                plan->project_root,
                STR_ARG(target_name)
            ))
        {
            arena_destroy(&arena);
            diag_fatal(DIAG_BUILD, "package path too long");
        }
        if (dir_exists(pkg_dir))
        {
            (void)remove_tree(pkg_dir);
        }
        if (!plan->offline)
        {
            sync_all_git_deps(
                &arena,
                plan->project_root,
                head.next,
                false,
                nullptr,
                true
            );
        }
    }

    if (!plan->quiet)
    {
        (void)fprintf(
            stderr,
            "%s%stinoc[PKG]%s%s: removed '" STR_FMT "'%s\n"
            "  %s╰─%s %s%sok%s  updated %s\n",
            t.bold,
            t.cyan,
            t.reset,
            t.bold,
            STR_ARG(target_name),
            t.reset,
            t.dim,
            t.reset,
            t.bold,
            t.green,
            t.reset,
            plan->project_config_path
        );
    }
    arena_destroy(&arena);
    return 0;
}

// === main CLI dispatcher ===

static const TnccProfile *find_config_profile(const TnccProfile *head, Str name)
{
    for (const TnccProfile *p = head; p != nullptr; p = p->next)
    {
        if (str_eq(p->name, name))
        {
            return p;
        }
    }
    return nullptr;
}

static bool apply_profile_recursive(
    Arena             *arena,
    const TnccProfile *all_profiles,
    Str                name,
    u32                depth,
    TnccOptLevel      *opt,
    bool              *debug_info,
    TnccLtoMode       *lto,
    bool              *strip,
    bool              *is_release,
    StrVec            *c_flags
)
{
    if (depth > 16)
    {
        diag_fatal(
            DIAG_BUILD,
            "circular 'inherits' chain detected in profiles ('" STR_FMT "')",
            STR_ARG(name)
        );
    }

    const TnccProfile *cfg_p         = find_config_profile(all_profiles, name);
    bool               known_builtin = false;

    if (str_eq_cstr(name, "debug"))
    {
        known_builtin = true;
        *opt          = TNCC_OPT_0;
        *debug_info   = true;
        *lto          = TNCC_LTO_NONE;
        *strip        = false;
        *is_release   = false;
    }
    else if (str_eq_cstr(name, "release"))
    {
        known_builtin = true;
        *opt          = TNCC_OPT_2;
        *debug_info   = false;
        *lto          = TNCC_LTO_NONE;
        *strip        = false;
        *is_release   = true;
    }
    else if (str_eq_cstr(name, "fast"))
    {
        known_builtin = true;
        *opt          = TNCC_OPT_3;
        *debug_info   = false;
        *lto          = TNCC_LTO_NONE;
        *strip        = false;
        *is_release   = true;
    }

    if (cfg_p == nullptr)
    {
        return known_builtin;
    }

    if (cfg_p->inherits.len > 0)
    {
        if (!apply_profile_recursive(
                arena,
                all_profiles,
                cfg_p->inherits,
                depth + 1,
                opt,
                debug_info,
                lto,
                strip,
                is_release,
                c_flags
            ))
        {
            diag_fatal(
                DIAG_BUILD,
                "profile '" STR_FMT "' inherits unknown profile '" STR_FMT "'",
                STR_ARG(name),
                STR_ARG(cfg_p->inherits)
            );
        }
    }
    else if (!known_builtin)
    {
        *opt        = TNCC_OPT_0;
        *debug_info = true;
        *lto        = TNCC_LTO_NONE;
        *strip      = false;
        *is_release = false;
    }

    if (cfg_p->opt != TNCC_OPT_UNSET)
    {
        *opt = cfg_p->opt;
        if (cfg_p->opt != TNCC_OPT_0)
        {
            *is_release = true;
        }
    }
    if (cfg_p->debug_info >= 0)
    {
        *debug_info = (cfg_p->debug_info != 0);
    }
    if (cfg_p->lto != TNCC_LTO_UNSET)
    {
        *lto = cfg_p->lto;
    }
    if (cfg_p->strip >= 0)
    {
        *strip = (cfg_p->strip != 0);
    }
    for (usize i = 0; i < cfg_p->c_flags.len; i++)
    {
        vec_push(c_flags, arena, cfg_p->c_flags.items[i]);
    }
    return true;
}

static const TnccFeature *find_config_feature(const TnccFeature *head, Str name)
{
    for (const TnccFeature *f = head; f != nullptr; f = f->next)
    {
        if (str_eq(f->name, name))
        {
            return f;
        }
    }
    return nullptr;
}

static bool strvec_contains(const StrVec *v, Str s)
{
    for (usize i = 0; i < v->len; i++)
    {
        if (str_eq(v->items[i], s))
        {
            return true;
        }
    }
    return false;
}

static void enable_feature_recursive(
    Arena             *arena,
    const TnccFeature *all_features,
    bool               has_features_table,
    Str                name,
    u32                depth,
    StrVec            *visiting,
    StrVec            *visited,
    StrVec            *out
)
{
    if (name.len == 0)
    {
        return;
    }
    if (depth > 32 || strvec_contains(visiting, name))
    {
        diag_fatal(
            DIAG_BUILD,
            "circular feature dependency detected involving '" STR_FMT "'",
            STR_ARG(name)
        );
    }
    if (strvec_contains(visited, name))
    {
        return;
    }
    const TnccFeature *decl = find_config_feature(all_features, name);
    if (has_features_table && decl == nullptr && !str_eq_cstr(name, "default"))
    {
        diag_fatal(
            DIAG_BUILD,
            "unknown feature '" STR_FMT "' (not declared in tinoc.tncc)",
            STR_ARG(name)
        );
    }
    Str saved = arena_push_str(arena, name);
    if (!str_eq_cstr(name, "default") && !strvec_contains(out, name))
    {
        vec_push(out, arena, saved);
    }
    if (decl != nullptr)
    {
        vec_push(visiting, arena, saved);
        for (usize i = 0; i < decl->implies.len; i++)
        {
            enable_feature_recursive(
                arena,
                all_features,
                has_features_table,
                decl->implies.items[i],
                depth + 1,
                visiting,
                visited,
                out
            );
        }
        if (visiting->len > 0)
        {
            visiting->len--;
        }
    }
    vec_push(visited, arena, saved);
}

static void resolve_profile_and_features(Arena *arena, BuildPlan *plan)
{
    const char *pname = (plan->custom_profile_name != nullptr &&
                         plan->custom_profile_name[0] != '\0')
                            ? plan->custom_profile_name
                            : profile_name(plan->profile);

    TnccOptLevel opt        = TNCC_OPT_0;
    bool         debug_info = true;
    TnccLtoMode  lto        = TNCC_LTO_NONE;
    bool         strip      = false;
    bool         is_release = false;
    StrVec       pflags     = {};

    if (!apply_profile_recursive(
            arena,
            plan->config_profiles,
            str_from_cstr(pname),
            0,
            &opt,
            &debug_info,
            &lto,
            &strip,
            &is_release,
            &pflags
        ))
    {
        diag_fatal(
            DIAG_BUILD,
            "unknown build profile '%s' (expected debug, release, fast, or a "
            "profile declared under 'profiles' in tinoc.tncc)",
            pname
        );
    }

    plan->eff_profile_name     = pname;
    plan->eff_opt              = opt;
    plan->eff_debug_info       = debug_info;
    plan->eff_lto              = lto;
    plan->eff_strip            = strip;
    plan->eff_is_release       = is_release;
    plan->eff_profile_c_flags  = pflags;
    plan->eff_profile_resolved = true;

    // Resolve active feature flags
    StrVec active   = {};
    StrVec visiting = {};
    StrVec visited  = {};
    if (plan->all_features)
    {
        for (const TnccFeature *f = plan->config_features; f != nullptr;
             f                    = f->next)
        {
            enable_feature_recursive(
                arena,
                plan->config_features,
                plan->config_has_features,
                f->name,
                0,
                &visiting,
                &visited,
                &active
            );
        }
    }
    else if (!plan->no_default_features && plan->config_has_features)
    {
        const TnccFeature *def =
            find_config_feature(plan->config_features, STR_LIT("default"));
        if (def != nullptr)
        {
            enable_feature_recursive(
                arena,
                plan->config_features,
                plan->config_has_features,
                STR_LIT("default"),
                0,
                &visiting,
                &visited,
                &active
            );
        }
    }

    for (usize si = 0; si < plan->cli_feature_spec_count; si++)
    {
        const char *spec = plan->cli_feature_specs[si];
        if (spec == nullptr)
        {
            continue;
        }
        const char *p = spec;
        while (*p != '\0')
        {
            while (*p == ',' || *p == ' ' || *p == '\t')
            {
                p++;
            }
            if (*p == '\0')
            {
                break;
            }
            const char *start = p;
            while (*p != '\0' && *p != ',' && *p != ' ' && *p != '\t')
            {
                p++;
            }
            Str fname = { .ptr = start, .len = (usize)(p - start) };
            enable_feature_recursive(
                arena,
                plan->config_features,
                plan->config_has_features,
                fname,
                0,
                &visiting,
                &visited,
                &active
            );
        }
    }

    plan->active_features = active;
}

static const char *resolve_self_exe(Arena *arena, const char *argv0)
{
#if defined(__linux__)
    char    link_buf[PATH_MAX] = {};
    ssize_t n = readlink("/proc/self/exe", link_buf, sizeof(link_buf) - 1);
    if (n > 0)
    {
        link_buf[n] = '\0';
        return arena_strdup_mut(arena, link_buf);
    }
#endif
    char real_buf[PATH_MAX] = {};
    if (argv0 != nullptr && realpath(argv0, real_buf) != nullptr)
    {
        return arena_strdup_mut(arena, real_buf);
    }
    return argv0 != nullptr ? argv0 : "tinoc";
}

static bool
run_process_in_dir(const char *dir_path, char *const argv[], int *out_code)
{
    (void)fflush(stdout);
    (void)fflush(stderr);
    pid_t pid = fork();
    if (pid < 0)
    {
        return false;
    }
    if (pid == 0)
    {
        if (dir_path != nullptr && chdir(dir_path) != 0)
        {
            _exit(126);
        }
        execvp(argv[0], argv);
        _exit(127);
    }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0)
    {
        if (errno != EINTR)
        {
            return false;
        }
    }
    if (out_code != nullptr)
    {
        if (WIFEXITED(st))
        {
            *out_code = WEXITSTATUS(st);
        }
        else if (WIFSIGNALED(st))
        {
            *out_code = 128 + WTERMSIG(st);
        }
        else
        {
            *out_code = 1;
        }
    }
    return true;
}

static int run_workspace_command(
    Arena           *arena,
    const BuildPlan *plan,
    const char      *ws_root,
    const StrVec    *ws_members,
    int              argc,
    char           **argv
)
{
    typedef struct
    {
        Str         name;
        Str         rel_path;
        const char *abs_dir;
        TnccKind    kind;
    } WsMember;

    usize     mcount = ws_members->len;
    WsMember *members =
        mcount > 0 ? arena_push_array(arena, WsMember, mcount) : nullptr;
    usize loaded = 0;

    char ws_real[PATH_MAX] = {};
    bool have_ws_real      = (realpath(ws_root, ws_real) != nullptr);

    for (usize i = 0; i < mcount; i++)
    {
        Str rel = ws_members->items[i];
        if (!is_safe_relative_subpath(rel) ||
            (rel.len == 1 && rel.ptr[0] == '.'))
        {
            diag_fatal(
                DIAG_BUILD,
                "invalid workspace member path '" STR_FMT "'",
                STR_ARG(rel)
            );
        }
        char mdir[PATH_MAX] = {};
        char mcfg[PATH_MAX] = {};
        if (!path_fmt_checked(
                mdir,
                sizeof(mdir),
                "%s/" STR_FMT,
                ws_root,
                STR_ARG(rel)
            ) ||
            !path_fmt_checked(mcfg, sizeof(mcfg), "%s/tinoc.tncc", mdir))
        {
            diag_fatal(
                DIAG_BUILD,
                "workspace member path too long: '" STR_FMT "'",
                STR_ARG(rel)
            );
        }
        if (have_ws_real)
        {
            char mreal[PATH_MAX] = {};
            if (realpath(mdir, mreal) != nullptr && strcmp(mreal, ws_real) == 0)
            {
                diag_fatal(
                    DIAG_BUILD,
                    "workspace member '" STR_FMT "' resolves to workspace root",
                    STR_ARG(rel)
                );
            }
            if (!is_strict_subdir_of(mdir, ws_root))
            {
                diag_fatal(
                    DIAG_BUILD,
                    "workspace member '" STR_FMT "' escapes workspace root",
                    STR_ARG(rel)
                );
            }
        }
        if (!file_exists(mcfg))
        {
            diag_fatal(
                DIAG_BUILD,
                "workspace member '" STR_FMT
                "' is missing 'tinoc.tncc' at '%s'",
                STR_ARG(rel),
                mcfg
            );
        }
        TinocConfig m_cfg = {};
        if (!tncc_load_file(arena, mcfg, &m_cfg))
        {
            diag_fatal(
                DIAG_BUILD,
                "failed to load workspace member manifest '%s'",
                mcfg
            );
        }
        if (m_cfg.kind == TNCC_KIND_WORKSPACE)
        {
            diag_fatal(
                DIAG_BUILD,
                "nested workspace member '" STR_FMT "' is not allowed",
                STR_ARG(rel)
            );
        }
        members[loaded++] = (WsMember){
            .name     = m_cfg.name,
            .rel_path = rel,
            .abs_dir  = arena_strdup_mut(arena, mdir),
            .kind     = m_cfg.kind,
        };
    }

    if (loaded == 0)
    {
        diag_fatal(
            DIAG_BUILD,
            "workspace at '%s' has no members in 'workspace.members'",
            ws_root
        );
    }

    bool *selected = arena_push_array(arena, bool, loaded);
    usize sel_n    = 0;

    if (plan->target_package != nullptr && plan->target_package[0] != '\0')
    {
        for (usize i = 0; i < loaded; i++)
        {
            if (str_eq_cstr(members[i].name, plan->target_package) ||
                str_eq_cstr(members[i].rel_path, plan->target_package))
            {
                selected[i] = true;
                sel_n++;
            }
        }
        if (sel_n == 0)
        {
            StrBuilder avail = sb_init(arena);
            for (usize i = 0; i < loaded; i++)
            {
                if (i > 0)
                {
                    sb_append_cstr(&avail, ", ");
                }
                sb_append_str(&avail, members[i].name);
            }
            char title_buf[192] = {};
            (void)snprintf(
                title_buf,
                sizeof(title_buf),
                "workspace member '%s' not found",
                plan->target_package
            );
            StrBuilder hlp = sb_init(arena);
            sb_append_fmt(
                &hlp,
                "available workspace members: " STR_FMT,
                STR_ARG(sb_as_str(&avail))
            );
            Diag d = {
                .stage = DIAG_BUILD,
                .title = title_buf,
                .help  = sb_to_cstr(&hlp, arena),
            };
            diag_emit(&d);
        }
    }
    else if (plan->cmd == CMD_RUN)
    {
        usize bin_idx   = 0;
        usize bin_count = 0;
        for (usize i = 0; i < loaded; i++)
        {
            if (members[i].kind == TNCC_KIND_BIN)
            {
                bin_idx = i;
                bin_count++;
            }
        }
        if (bin_count == 1)
        {
            selected[bin_idx] = true;
            sel_n             = 1;
        }
        else
        {
            Diag d = {
                .stage = DIAG_BUILD,
                .title = "cannot run workspace without selecting a package",
                .help  = "pass '-p <member>' to choose which workspace member "
                         "to run",
            };
            diag_emit(&d);
        }
    }
    else
    {
        for (usize i = 0; i < loaded; i++)
        {
            selected[i] = true;
            sel_n++;
        }
    }

    const char *self_exe =
        resolve_self_exe(arena, argc > 0 ? argv[0] : "tinoc");

    // Forward original argv without -p/--package, normalizing relative -std=
    char **child_argv = arena_push_array(arena, char *, (usize)argc + 2);
    usize  cac        = 0;
    child_argv[cac++] = arena_strdup_mut(arena, self_exe);
    bool passthrough  = false;
    for (int i = 1; i < argc; i++)
    {
        const char *a = argv[i];
        if (!passthrough && strcmp(a, "--") == 0)
        {
            passthrough       = true;
            child_argv[cac++] = arena_strdup_mut(arena, a);
            continue;
        }
        if (!passthrough)
        {
            if (strcmp(a, "-p") == 0 || strcmp(a, "--package") == 0)
            {
                i++;
                continue;
            }
            if (strncmp(a, "--package=", 10) == 0)
            {
                continue;
            }
            if (strncmp(a, "-std=", 5) == 0 && a[5] != '/')
            {
                char real_std[PATH_MAX] = {};
                if (realpath(a + 5, real_std) != nullptr)
                {
                    StrBuilder sb = sb_init(arena);
                    sb_append_fmt(&sb, "-std=%s", real_std);
                    child_argv[cac++] = sb_to_cstr(&sb, arena);
                    continue;
                }
            }
        }
        child_argv[cac++] = arena_strdup_mut(arena, a);
    }
    child_argv[cac] = nullptr;

    UiTheme t      = ui_theme();
    usize   passed = 0;
    for (usize i = 0; i < loaded; i++)
    {
        if (!selected[i])
        {
            continue;
        }
        if (!plan->quiet)
        {
            (void)fprintf(
                stderr,
                "%s%stinoc[WORKSPACE]%s%s: " STR_FMT " %s(" STR_FMT ")%s\n",
                t.bold,
                t.cyan,
                t.reset,
                t.bold,
                STR_ARG(members[i].name),
                t.dim,
                STR_ARG(members[i].rel_path),
                t.reset
            );
        }
        int  code = 0;
        bool ok   = run_process_in_dir(members[i].abs_dir, child_argv, &code);
        if (!ok || code != 0)
        {
            return ok ? code : 1;
        }
        passed++;
    }

    if (!plan->quiet && sel_n > 1)
    {
        (void)fprintf(
            stderr,
            "%s%stinoc[WORKSPACE]%s%s: %zu/%zu members succeeded%s\n"
            "  %s╰─%s %s%sok%s\n",
            t.bold,
            t.cyan,
            t.reset,
            t.bold,
            passed,
            sel_n,
            t.reset,
            t.dim,
            t.reset,
            t.bold,
            t.green,
            t.reset
        );
    }
    return 0;
}

static void
apply_build_script_directives(Arena *arena, BuildPlan *plan, Str output)
{
    Str root_dir =
        str_from_cstr(plan->project_root != nullptr ? plan->project_root : ".");
    UiTheme t = ui_theme();
    usize   i = 0;
    while (i < output.len)
    {
        usize start = i;
        while (i < output.len && output.ptr[i] != '\n')
        {
            i++;
        }
        usize end = i;
        if (i < output.len && output.ptr[i] == '\n')
        {
            i++;
        }
        if (end > start && output.ptr[end - 1] == '\r')
        {
            end--;
        }
        Str line = { .ptr = output.ptr + start, .len = end - start };
        if (line.len == 0)
        {
            continue;
        }
        if (str_starts_with(line, STR_LIT("tinoc:")))
        {
            Str body = str_drop(line, 6);
            if (str_starts_with(body, STR_LIT("link-lib=")))
            {
                Str val = str_drop(body, 9);
                if (val.len > 0)
                {
                    append_unique_str(arena, &plan->config_links, val);
                }
            }
            else if (str_starts_with(body, STR_LIT("link-search=")))
            {
                Str         val = str_drop(body, 12);
                const char *dir = join_root_rel(arena, root_dir, val);
                if (dir != nullptr && dir[0] != '\0')
                {
                    StrBuilder fb = sb_init(arena);
                    sb_append_fmt(&fb, "-L%s", dir);
                    vec_push(&plan->config_c_flags, arena, sb_as_str(&fb));
                }
            }
            else if (str_starts_with(body, STR_LIT("c-flag=")))
            {
                Str val = str_drop(body, 7);
                if (val.len > 0)
                {
                    vec_push(
                        &plan->config_c_flags,
                        arena,
                        arena_push_str(arena, val)
                    );
                }
            }
            else if (str_starts_with(body, STR_LIT("c-include=")))
            {
                Str         val = str_drop(body, 10);
                const char *dir = join_root_rel(arena, root_dir, val);
                if (dir != nullptr && dir[0] != '\0')
                {
                    append_unique_str(
                        arena,
                        &plan->config_c_includes,
                        str_from_cstr(dir)
                    );
                    StrBuilder ib = sb_init(arena);
                    sb_append_fmt(&ib, "-I%s", dir);
                    vec_push(&plan->config_c_flags, arena, sb_as_str(&ib));
                }
            }
            else if (str_starts_with(body, STR_LIT("c-source=")))
            {
                Str         val  = str_drop(body, 9);
                const char *path = join_root_rel(arena, root_dir, val);
                if (path != nullptr && path[0] != '\0')
                {
                    append_unique_str(
                        arena,
                        &plan->config_c_sources,
                        str_from_cstr(path)
                    );
                }
            }
            else if (str_starts_with(body, STR_LIT("feature=")))
            {
                Str val = str_drop(body, 8);
                if (val.len > 0)
                {
                    append_unique_str(arena, &plan->active_features, val);
                }
            }
            else if (str_starts_with(body, STR_LIT("pkg-config=")))
            {
                Str val = str_drop(body, 11);
                if (val.len > 0)
                {
                    append_unique_str(arena, &plan->config_pkg_config, val);
                }
            }
            else if (str_starts_with(body, STR_LIT("warning=")))
            {
                Str val = str_drop(body, 8);
                if (!plan->quiet)
                {
                    (void)fprintf(
                        stderr,
                        "%s%swarning[BUILD.TNC]%s%s: " STR_FMT "%s\n",
                        t.bold,
                        t.yellow,
                        t.reset,
                        t.bold,
                        STR_ARG(val),
                        t.reset
                    );
                }
            }
            else if (str_starts_with(body, STR_LIT("error=")))
            {
                Str val = str_drop(body, 6);
                diag_fatal(
                    DIAG_BUILD,
                    "build.tnc failed: " STR_FMT,
                    STR_ARG(val)
                );
            }
        }
        else if (plan->verbose && !plan->quiet)
        {
            (void)fprintf(
                stderr,
                "  %s├─ build.tnc:%s " STR_FMT "\n",
                t.dim,
                t.reset,
                STR_ARG(line)
            );
        }
    }
}

static void run_build_script(Arena *cfg_arena, BuildPlan *plan)
{
    if (plan->no_build_script || plan->config_build_script == nullptr ||
        plan->config_build_script[0] == '\0')
    {
        return;
    }
    if (plan->cmd != CMD_BUILD && plan->cmd != CMD_RUN && plan->cmd != CMD_TEST)
    {
        return;
    }
    if (!file_exists(plan->config_build_script))
    {
        diag_fatal(
            DIAG_BUILD,
            "build script not found: '%s'",
            plan->config_build_script
        );
    }

    double t0       = now_ms();
    Arena  bs_arena = arena_create(mb(32));

    const char *bs_src = read_file_text(&bs_arena, plan->config_build_script);

    // Compile build.tnc for the HOST machine (never cross-target)
    BuildPlan bs_plan = {
        .cmd                  = CMD_RUN,
        .profile              = PROF_DEBUG,
        .eff_opt              = TNCC_OPT_0,
        .eff_debug_info       = true,
        .eff_lto              = TNCC_LTO_NONE,
        .eff_profile_name     = "debug",
        .eff_profile_resolved = true,
        .input_path           = plan->config_build_script,
        .std_path             = plan->std_path,
        .workspace_root       = plan->project_root,
        .project_root         = plan->project_root,
        .quiet                = true,
    };

    StrVec     bs_links = {};
    StageTimes bs_times = {};
    Str        bs_c     = run_frontend(
        &bs_arena,
        &bs_plan,
        plan->config_build_script,
        bs_src,
        true,
        &bs_links,
        nullptr,
        nullptr,
        &bs_times
    );

    const char *root = plan->project_root != nullptr ? plan->project_root : ".";
    char        out_dir[PATH_MAX] = {};
    if (!path_fmt_checked(
            out_dir,
            sizeof(out_dir),
            "%s/.tinoc/build_out",
            root
        ))
    {
        arena_destroy(&bs_arena);
        diag_fatal(DIAG_BUILD, "build script output directory path too long");
    }
    (void)mkdir_p(out_dir);

    StrBuilder feat_sb = sb_init(&bs_arena);
    for (usize i = 0; i < plan->active_features.len; i++)
    {
        if (i > 0)
        {
            sb_append_char(&feat_sb, ',');
        }
        sb_append_str(&feat_sb, plan->active_features.items[i]);
    }
    const char *feat_csv = sb_to_cstr(&feat_sb, &bs_arena);
    const char *tgt_os =
        plan->target_os != nullptr ? plan->target_os : host_os_name();
    const char *tgt_arch =
        plan->target_arch != nullptr ? plan->target_arch : host_arch_name();
    StrBuilder triple_sb = sb_init(&bs_arena);
    if (plan->target_triple != nullptr && plan->target_triple[0] != '\0')
    {
        sb_append_cstr(&triple_sb, plan->target_triple);
    }
    else
    {
        sb_append_fmt(&triple_sb, "%s-%s", tgt_os, tgt_arch);
    }
    const char *tgt_triple = sb_to_cstr(&triple_sb, &bs_arena);

#ifndef TINOC_HAS_LIBTCC
    const char *bs_bin = build_native_binary(
        &bs_arena,
        &bs_plan,
        plan->config_build_script,
        bs_c,
        &bs_links,
        &bs_times
    );
#endif

    int out_pipe[2] = { -1, -1 };
    if (pipe(out_pipe) != 0)
    {
        arena_destroy(&bs_arena);
        diag_fatal(DIAG_BUILD, "failed to create pipe for build.tnc");
    }

    (void)fflush(stdout);
    (void)fflush(stderr);
    pid_t pid = fork();
    if (pid < 0)
    {
        (void)close(out_pipe[0]);
        (void)close(out_pipe[1]);
        arena_destroy(&bs_arena);
        diag_fatal(DIAG_BUILD, "failed to fork process for build.tnc");
    }
    if (pid == 0)
    {
        (void)close(out_pipe[0]);
        if (out_pipe[1] != STDOUT_FILENO)
        {
            if (dup2(out_pipe[1], STDOUT_FILENO) < 0)
            {
                (void)close(out_pipe[1]);
                _exit(127);
            }
            (void)close(out_pipe[1]);
        }
        (void)setenv("TINOC_MANIFEST_DIR", root, 1);
        (void)setenv("TINOC_OUT_DIR", out_dir, 1);
        (void)setenv("TINOC_PROFILE", effective_profile_name(plan), 1);
        (void)setenv("TINOC_TARGET_OS", tgt_os, 1);
        (void)setenv("TINOC_TARGET_ARCH", tgt_arch, 1);
        (void)setenv("TINOC_TARGET_TRIPLE", tgt_triple, 1);
        (void)setenv("TINOC_FEATURES", feat_csv, 1);
        if (chdir(root) != 0)
        {
            _exit(126);
        }
#ifdef TINOC_HAS_LIBTCC
        char *jit_argv[2] = {
            arena_strdup_mut(&bs_arena, plan->config_build_script),
            nullptr,
        };
        int jit_exit = 0;
        if (run_with_libtcc_jit(
                &bs_arena,
                &bs_plan,
                plan->config_build_script,
                bs_c,
                &bs_links,
                1,
                jit_argv,
                &bs_times,
                &jit_exit
            ))
        {
            (void)fflush(stdout);
            (void)fflush(stderr);
            _exit(jit_exit);
        }
        _exit(1);
#else
        char *exec_argv[2] = {
            arena_strdup_mut(&bs_arena, bs_bin),
            nullptr,
        };
        execvp(exec_argv[0], exec_argv);
        _exit(127);
#endif
    }

    (void)close(out_pipe[1]);
    constexpr usize MAX_BUILD_SCRIPT_OUTPUT = (usize)16 * 1024U * 1024U;
    StrBuilder      out_sb                  = sb_init(&bs_arena);
    char            buf[1024]               = {};
    bool            out_overflow            = false;
    for (;;)
    {
        ssize_t n = read(out_pipe[0], buf, sizeof(buf));
        if (n > 0)
        {
            if ((usize)n > MAX_BUILD_SCRIPT_OUTPUT - out_sb.len)
            {
                out_overflow = true;
                break;
            }
            sb_append_bytes(&out_sb, buf, (usize)n);
        }
        else if (n < 0 && errno == EINTR)
        {
            continue;
        }
        else
        {
            break;
        }
    }
    (void)close(out_pipe[0]);
    if (out_overflow)
    {
        (void)kill(pid, SIGTERM);
    }

    int   st      = 0;
    pid_t wait_rc = -1;
    while ((wait_rc = waitpid(pid, &st, 0)) < 0 && errno == EINTR)
    {
    }
    if (out_overflow)
    {
        arena_destroy(&bs_arena);
        diag_fatal(
            DIAG_BUILD,
            "build script '%s' output exceeded maximum supported size (16 MiB)",
            plan->config_build_script
        );
    }
    int code = 1;
    if (wait_rc >= 0)
    {
        if (WIFEXITED(st))
        {
            code = WEXITSTATUS(st);
        }
        else if (WIFSIGNALED(st))
        {
            code = 128 + WTERMSIG(st);
        }
    }
    Str out_str = sb_as_str(&out_sb);
    apply_build_script_directives(cfg_arena, plan, out_str);
    if (code != 0)
    {
        arena_destroy(&bs_arena);
        diag_fatal(
            DIAG_BUILD,
            "build script '%s' exited with status %d",
            plan->config_build_script,
            code
        );
    }

    if (plan->verbose && !plan->quiet)
    {
        UiTheme t = ui_theme();
        (void)fprintf(
            stderr,
            "%s%stinoc[BUILD.TNC]%s%s: %s%s %s(%6.2f ms, %s)%s\n",
            t.bold,
            t.cyan,
            t.reset,
            t.bold,
            plan->config_build_script,
            t.reset,
            t.dim,
            now_ms() - t0,
#ifdef TINOC_HAS_LIBTCC
            "libtcc JIT"
#else
            "native"
#endif
            ,
            t.reset
        );
    }

    arena_destroy(&bs_arena);
}

// === global sysroots & `tinoc target` (100% Zig-free, official Alpine/WASI)
// ===

typedef struct
{
    const char *triple;
    const char *alpine_arch;
    const char *desc;
    bool        is_wasi;
    const char *rt_prefix;
} BuiltinTargetSpec;

static const BuiltinTargetSpec BUILTIN_TARGETS[] = {
    {
        .triple      = "wasm32-wasi",
        .alpine_arch = "x86_64",
        .desc        = "WebAssembly WASI Preview 1 (wasi-libc + compiler-rt)",
        .is_wasi     = true,
        .rt_prefix   = "libclang_rt.builtins-wasm32",
    },
    {
        .triple      = "aarch64-linux-musl",
        .alpine_arch = "aarch64",
        .desc      = "Static Linux ARM64 (musl + linux-headers + compiler-rt)",
        .is_wasi   = false,
        .rt_prefix = "libclang_rt.builtins-aarch64",
    },
    {
        .triple      = "x86_64-linux-musl",
        .alpine_arch = "x86_64",
        .desc      = "Static Linux x86_64 (musl + linux-headers + compiler-rt)",
        .is_wasi   = false,
        .rt_prefix = "libclang_rt.builtins-x86_64",
    },
    {
        .triple      = "riscv64-linux-musl",
        .alpine_arch = "riscv64",
        .desc = "Static Linux RISC-V 64 (musl + linux-headers + compiler-rt)",
        .is_wasi   = false,
        .rt_prefix = "libclang_rt.builtins-riscv64",
    },
    {
        .triple      = "arm-linux-musleabihf",
        .alpine_arch = "armv7",
        .desc        = "Static Linux ARMv7 hard-float (musl + linux-headers + "
                       "compiler-rt)",
        .is_wasi     = false,
        .rt_prefix   = "libclang_rt.builtins-arm",
    },
};

static const BuiltinTargetSpec *find_builtin_target(const char *triple)
{
    if (triple == nullptr || triple[0] == '\0')
    {
        return nullptr;
    }
    const char *norm = triple;
    if (strcmp(triple, "wasm32-wasip1") == 0)
    {
        norm = "wasm32-wasi";
    }
    else if (strcmp(triple, "arm64-linux-musl") == 0)
    {
        norm = "aarch64-linux-musl";
    }
    else if (strcmp(triple, "amd64-linux-musl") == 0)
    {
        norm = "x86_64-linux-musl";
    }
    else if (strcmp(triple, "armv7-linux-musleabihf") == 0 ||
             strcmp(triple, "armv7a-linux-musleabihf") == 0)
    {
        norm = "arm-linux-musleabihf";
    }

    usize count = sizeof(BUILTIN_TARGETS) / sizeof(BUILTIN_TARGETS[0]);
    for (usize i = 0; i < count; i++)
    {
        if (strcmp(BUILTIN_TARGETS[i].triple, norm) == 0)
        {
            return &BUILTIN_TARGETS[i];
        }
    }
    return nullptr;
}

static const char *resolve_global_sysroots_dir(Arena *arena)
{
    const char *env_dir = getenv("TINOC_SYSROOT_DIR");
    if (env_dir != nullptr && env_dir[0] != '\0')
    {
        return arena_strdup_mut(arena, env_dir);
    }

    const char *home = getenv("HOME");
    if (home == nullptr || home[0] == '\0')
    {
        home = getenv("USERPROFILE");
    }
    if (home != nullptr && home[0] != '\0')
    {
        StrBuilder sb = sb_init(arena);
        sb_append_fmt(&sb, "%s/.tinoc/sysroots", home);
        return sb_to_cstr(&sb, arena);
    }
    return ".tinoc/sysroots";
}

static const char *probe_sysroot_by_name(Arena *arena, const char *name)
{
    if (name == nullptr || name[0] == '\0')
    {
        return nullptr;
    }

    const char *env_dir = getenv("TINOC_SYSROOT_DIR");
    if (env_dir != nullptr && env_dir[0] != '\0')
    {
        StrBuilder sb = sb_init(arena);
        sb_append_fmt(&sb, "%s/%s", env_dir, name);
        const char *cand = sb_to_cstr(&sb, arena);
        if (dir_exists(cand))
        {
            return cand;
        }
    }

    const char *home = getenv("HOME");
    if (home == nullptr || home[0] == '\0')
    {
        home = getenv("USERPROFILE");
    }
    if (home != nullptr && home[0] != '\0')
    {
        StrBuilder sb = sb_init(arena);
        sb_append_fmt(&sb, "%s/.tinoc/sysroots/%s", home, name);
        const char *cand = sb_to_cstr(&sb, arena);
        if (dir_exists(cand))
        {
            return cand;
        }
    }

    const char *xdg = getenv("XDG_DATA_HOME");
    if (xdg != nullptr && xdg[0] != '\0')
    {
        StrBuilder sb = sb_init(arena);
        sb_append_fmt(&sb, "%s/tinoc/sysroots/%s", xdg, name);
        const char *cand = sb_to_cstr(&sb, arena);
        if (dir_exists(cand))
        {
            return cand;
        }
    }
    else if (home != nullptr && home[0] != '\0')
    {
        StrBuilder sb = sb_init(arena);
        sb_append_fmt(&sb, "%s/.local/share/tinoc/sysroots/%s", home, name);
        const char *cand = sb_to_cstr(&sb, arena);
        if (dir_exists(cand))
        {
            return cand;
        }
    }

    char    exe_buf[PATH_MAX] = {};
    ssize_t exe_len = readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
    if (exe_len > 0)
    {
        exe_buf[exe_len]       = '\0';
        char exe_dir[PATH_MAX] = {};
        dir_of_path(exe_buf, exe_dir, sizeof(exe_dir));

        StrBuilder sb1 = sb_init(arena);
        sb_append_fmt(&sb1, "%s/../sysroots/%s", exe_dir, name);
        const char *c1 = sb_to_cstr(&sb1, arena);
        if (dir_exists(c1))
        {
            return c1;
        }

        StrBuilder sb2 = sb_init(arena);
        sb_append_fmt(&sb2, "%s/sysroots/%s", exe_dir, name);
        const char *c2 = sb_to_cstr(&sb2, arena);
        if (dir_exists(c2))
        {
            return c2;
        }
    }

    return nullptr;
}

static bool is_foreign_target(const BuildPlan *plan)
{
    if (plan->target_triple == nullptr || plan->target_triple[0] == '\0')
    {
        return false;
    }
    if (plan->target_os != nullptr &&
        strcmp(plan->target_os, host_os_name()) != 0)
    {
        return true;
    }
    if (plan->target_arch != nullptr &&
        strcmp(plan->target_arch, host_arch_name()) != 0)
    {
        return true;
    }
    return false;
}

static void resolve_target_sysroot(Arena *arena, BuildPlan *plan)
{
    if (plan->target_sysroot != nullptr && plan->target_sysroot[0] != '\0')
    {
        if (!dir_exists(plan->target_sysroot))
        {
            char title_buf[256] = {};
            (void)snprintf(
                title_buf,
                sizeof(title_buf),
                "sysroot directory not found: '%s'",
                plan->target_sysroot
            );
            Diag d = {
                .stage = DIAG_BUILD,
                .title = title_buf,
                .help  = "check '--sysroot <dir>' or 'target.*.sysroot' in "
                         "tinoc.tncc",
            };
            diag_emit(&d);
        }
        return;
    }

    if (plan->target_triple == nullptr || plan->target_triple[0] == '\0')
    {
        return;
    }

    const char *found = probe_sysroot_by_name(arena, plan->target_triple);
    if (found == nullptr && plan->target_cc_triple != nullptr &&
        strcmp(plan->target_cc_triple, plan->target_triple) != 0)
    {
        found = probe_sysroot_by_name(arena, plan->target_cc_triple);
    }
    if (found == nullptr)
    {
        const BuiltinTargetSpec *spec =
            find_builtin_target(plan->target_triple);
        if (spec != nullptr)
        {
            found = probe_sysroot_by_name(arena, spec->triple);
        }
    }

    if (found != nullptr)
    {
        plan->target_sysroot = found;
        return;
    }

    bool needs_cc =
        (plan->cmd == CMD_BUILD || plan->cmd == CMD_RUN ||
         plan->cmd == CMD_TEST);
    if (!needs_cc)
    {
        return;
    }

    bool wants_musl = (strstr(plan->target_triple, "musl") != nullptr);
    if (!is_foreign_target(plan) && !wants_musl)
    {
        return;
    }

    const char              *sr_root = resolve_global_sysroots_dir(arena);
    const BuiltinTargetSpec *spec    = find_builtin_target(plan->target_triple);

    char title_buf[256] = {};
    (void)snprintf(
        title_buf,
        sizeof(title_buf),
        "missing sysroot for target '%s'",
        plan->target_triple
    );
    char note_buf[PATH_MAX + 64] = {};
    (void)snprintf(
        note_buf,
        sizeof(note_buf),
        "looked in '%s/%s'",
        sr_root,
        spec != nullptr ? spec->triple : plan->target_triple
    );
    char help_buf[320] = {};
    if (spec != nullptr)
    {
        (void)snprintf(
            help_buf,
            sizeof(help_buf),
            "install it with 'tinoc target add %s', or pass '--sysroot <dir>'",
            spec->triple
        );
    }
    else if (strstr(plan->target_triple, "linux-gnu") != nullptr &&
             plan->target_arch != nullptr)
    {
        (void)snprintf(
            help_buf,
            sizeof(help_buf),
            "for self-contained static Linux binaries, use '%s-linux-musl' "
            "(install via 'tinoc target add %s-linux-musl'), or pass "
            "'--sysroot <dir>'",
            plan->target_arch,
            plan->target_arch
        );
    }
    else
    {
        (void)snprintf(
            help_buf,
            sizeof(help_buf),
            "pass '--sysroot <dir>' or set 'target.%s.sysroot' in tinoc.tncc",
            plan->target_triple
        );
    }

    Diag d = {
        .stage = DIAG_BUILD,
        .title = title_buf,
        .note  = note_buf,
        .help  = help_buf,
    };
    diag_emit(&d);
}

// NOTE: In Alpine APKv2 indexes, `C:Q1<base64>` is the SHA-1 digest of the
// signature/control gzip member (not the full concatenated `.apk` archive).
// Verifying it cleanly requires gzip-member framing / APK signature parsing,
// which is intentionally omitted here to avoid external dependencies.
// Downloads remain HTTPS-only via curl (`--proto =https --proto-redir =https`).
static bool apkindex_find_version(
    const char *index_text,
    const char *pkg_name,
    char       *ver_out,
    usize       ver_cap
)
{
    if (index_text == nullptr || pkg_name == nullptr)
    {
        return false;
    }
    usize pkg_len = strlen(pkg_name);
    bool  matched = false;

    const char *p = index_text;
    while (*p != '\0')
    {
        const char *line = p;
        const char *nl   = strchr(p, '\n');
        usize       len  = nl != nullptr ? (usize)(nl - line) : strlen(line);
        if (len > 0 && line[len - 1] == '\r')
        {
            len--;
        }

        if (len == 0)
        {
            matched = false;
        }
        else if (len > 2 && line[0] == 'P' && line[1] == ':')
        {
            matched =
                ((len - 2) == pkg_len &&
                 memcmp(line + 2, pkg_name, pkg_len) == 0);
        }
        else if (matched && len > 2 && line[0] == 'V' && line[1] == ':')
        {
            usize vlen = len - 2;
            if (vlen == 0 || vlen >= ver_cap)
            {
                return false;
            }
            for (usize vi = 0; vi < vlen; vi++)
            {
                unsigned char c = (unsigned char)line[2 + vi];
                if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      (c >= '0' && c <= '9') || c == '.' || c == '_' ||
                      c == '+' || c == '-'))
                {
                    return false;
                }
            }
            memcpy(ver_out, line + 2, vlen);
            ver_out[vlen] = '\0';
            return true;
        }

        p = nl != nullptr ? nl + 1 : line + strlen(line);
    }
    return false;
}

static bool find_file_recursive(
    const char *dir_path,
    const char *prefix,
    const char *suffix,
    char       *out_path,
    usize       out_cap,
    int         depth
)
{
    if (depth > 16)
    {
        return false;
    }
    DIR *dp = opendir(dir_path);
    if (dp == nullptr)
    {
        return false;
    }
    usize plen = strlen(prefix);
    usize slen = strlen(suffix);

    struct dirent *de = nullptr;
    while ((de = readdir(dp)) != nullptr)
    {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
        {
            continue;
        }
        char child[PATH_MAX] = {};
        if (!path_fmt_checked(
                child,
                sizeof(child),
                "%s/%s",
                dir_path,
                de->d_name
            ))
        {
            continue;
        }
        struct stat st = {};
        if (lstat(child, &st) != 0)
        {
            continue;
        }
        if (S_ISDIR(st.st_mode))
        {
            if (find_file_recursive(
                    child,
                    prefix,
                    suffix,
                    out_path,
                    out_cap,
                    depth + 1
                ))
            {
                (void)closedir(dp);
                return true;
            }
        }
        else if (S_ISREG(st.st_mode))
        {
            usize nlen = strlen(de->d_name);
            if (nlen >= plen + slen && strncmp(de->d_name, prefix, plen) == 0 &&
                strcmp(de->d_name + nlen - slen, suffix) == 0)
            {
                (void)snprintf(out_path, out_cap, "%s", child);
                (void)closedir(dp);
                return true;
            }
        }
    }
    (void)closedir(dp);
    return false;
}

static bool copy_single_file(const char *src_path, const char *dst_path)
{
    FILE *in = fopen(src_path, "rb");
    if (in == nullptr)
    {
        return false;
    }
    ensure_parent_dir(dst_path);
    FILE *out = fopen(dst_path, "wb");
    if (out == nullptr)
    {
        (void)fclose(in);
        return false;
    }
    char  buf[8192];
    usize nread = 0;
    bool  ok    = true;
    while ((nread = fread(buf, 1, sizeof(buf), in)) > 0)
    {
        if (fwrite(buf, 1, nread, out) != nread)
        {
            ok = false;
            break;
        }
    }
    if (ferror(in))
    {
        ok = false;
    }
    (void)fclose(in);
    if (fclose(out) != 0)
    {
        ok = false;
    }
    return ok;
}

static bool download_url_to_file(const char *url, const char *out_path)
{
    char *argv[] = {
        (char *)"curl",
        (char *)"-fsSL",
        (char *)"--proto",
        (char *)"=https",
        (char *)"--proto-redir",
        (char *)"=https",
        (char *)"--connect-timeout",
        (char *)"15",
        (char *)"--max-time",
        (char *)"300",
        (char *)"--max-filesize",
        (char *)"268435456",
        (char *)"--retry",
        (char *)"2",
        (char *)"-o",
        (char *)out_path,
        (char *)"--",
        (char *)url,
        nullptr,
    };
    int code = 0;
    return run_process(argv, &code) && code == 0;
}

static bool extract_apk_to_dir(const char *apk_path, const char *dst_dir)
{
    char *argv[] = {
        (char *)"tar",
        (char *)"--no-same-owner",
        (char *)"--no-same-permissions",
        (char *)"-xzf",
        (char *)apk_path,
        (char *)"-C",
        (char *)dst_dir,
        nullptr,
    };
    int code = 0;
    return run_process_quiet_stderr(argv, &code) && code == 0;
}

static int run_target_command(const BuildPlan *plan)
{
    Arena       arena   = arena_create(kb(256));
    const char *sr_root = resolve_global_sysroots_dir(&arena);
    UiTheme     t       = ui_theme();

    if (plan->target_subcmd == TARGET_CMD_DIR)
    {
        (void)printf("%s\n", sr_root);
        arena_destroy(&arena);
        return 0;
    }

    if (plan->json && plan->target_subcmd != TARGET_CMD_LIST)
    {
        arena_destroy(&arena);
        diag_fatal(DIAG_BUILD, "'--json' is only supported for 'target list'");
    }

    if (plan->target_subcmd == TARGET_CMD_LIST)
    {
        if (plan->json)
        {
            char host_buf[128] = {};
            (void)snprintf(
                host_buf,
                sizeof(host_buf),
                "%s-%s",
                host_os_name(),
                host_arch_name()
            );
            (void)fputs("{\"schema_version\":1,\"version\":", stdout);
            diag_write_json_str(stdout, TINOC_VERSION);
            (void)fputs(
                ",\"command\":\"target list\",\"ok\":true,\"host\":",
                stdout
            );
            diag_write_json_str(stdout, host_buf);
            (void)fputs(",\"sysroot_dir\":", stdout);
            diag_write_json_str(stdout, sr_root);
            (void)fputs(",\"targets\":[", stdout);
            usize count = sizeof(BUILTIN_TARGETS) / sizeof(BUILTIN_TARGETS[0]);
            for (usize i = 0; i < count; i++)
            {
                const BuiltinTargetSpec *sp = &BUILTIN_TARGETS[i];
                char                     dir_buf[PATH_MAX] = {};
                bool                     installed         = path_fmt_checked(
                                     dir_buf,
                                     sizeof(dir_buf),
                                     "%s/%s",
                                     sr_root,
                                     sp->triple
                                 ) &&
                                 dir_exists(dir_buf);
                if (i > 0)
                {
                    (void)fputc(',', stdout);
                }
                (void)fputs("{\"triple\":", stdout);
                diag_write_json_str(stdout, sp->triple);
                (void)fputs(",\"desc\":", stdout);
                diag_write_json_str(stdout, sp->desc);
                (void)fprintf(
                    stdout,
                    ",\"installed\":%s,\"builtin\":true}",
                    installed ? "true" : "false"
                );
            }
            (void)fputs("]}\n", stdout);
            (void)fflush(stdout);
            arena_destroy(&arena);
            return 0;
        }
        UiTheme ot = ui_theme_fd(STDOUT_FILENO);
        (void)printf(
            "%s%stinoc[TARGET]%s%s: %s%s\n"
            "\n  %s╭─[%s %stargets%s %s]%s\n",
            ot.bold,
            ot.cyan,
            ot.reset,
            ot.bold,
            sr_root,
            ot.reset,
            ot.dim,
            ot.reset,
            ot.bold,
            ot.reset,
            ot.dim,
            ot.reset
        );
        usize count = sizeof(BUILTIN_TARGETS) / sizeof(BUILTIN_TARGETS[0]);
        for (usize i = 0; i < count; i++)
        {
            const BuiltinTargetSpec *sp                = &BUILTIN_TARGETS[i];
            char                     dir_buf[PATH_MAX] = {};
            bool                     installed         = path_fmt_checked(
                                 dir_buf,
                                 sizeof(dir_buf),
                                 "%s/%s",
                                 sr_root,
                                 sp->triple
                             ) &&
                             dir_exists(dir_buf);
            (void)printf(
                "  %s%s%s %s%-22s%s %s%s%s  %s%s%s\n",
                ot.dim,
                (i + 1u == count) ? "╰─" : "├─",
                ot.reset,
                ot.bold,
                sp->triple,
                ot.reset,
                installed ? ot.green : ot.dim,
                installed ? "[installed]    " : "[not installed]",
                ot.reset,
                ot.dim,
                sp->desc,
                ot.reset
            );
        }
        arena_destroy(&arena);
        return 0;
    }

    if (plan->target_subcmd == TARGET_CMD_REMOVE)
    {
        if (plan->target_arg == nullptr || plan->target_arg[0] == '\0')
        {
            arena_destroy(&arena);
            diag_fatal(
                DIAG_BUILD,
                "expected target triple (e.g. 'tinoc target remove "
                "wasm32-wasi')"
            );
        }
        if (!is_safe_single_segment(str_from_cstr(plan->target_arg)) ||
            strstr(plan->target_arg, "..") != nullptr)
        {
            arena_destroy(&arena);
            diag_fatal(
                DIAG_BUILD,
                "invalid target name '%s'",
                plan->target_arg
            );
        }
        const BuiltinTargetSpec *spec = find_builtin_target(plan->target_arg);
        const char *name = spec != nullptr ? spec->triple : plan->target_arg;

        char dst_dir[PATH_MAX] = {};
        if (!path_fmt_checked(dst_dir, sizeof(dst_dir), "%s/%s", sr_root, name))
        {
            arena_destroy(&arena);
            diag_fatal(DIAG_BUILD, "sysroot path too long");
        }
        if (!dir_exists(dst_dir) || !is_strict_subdir_of(dst_dir, sr_root))
        {
            arena_destroy(&arena);
            diag_fatal(
                DIAG_BUILD,
                "target '%s' is not installed in '%s'",
                name,
                sr_root
            );
        }
        if (!remove_tree(dst_dir))
        {
            arena_destroy(&arena);
            diag_fatal(DIAG_BUILD, "failed to remove sysroot '%s'", dst_dir);
        }
        if (!plan->quiet)
        {
            (void)fprintf(
                stderr,
                "%s%stinoc[TARGET]%s%s: removed %s%s\n"
                "  %s╰─%s %s%sok%s  %s\n",
                t.bold,
                t.cyan,
                t.reset,
                t.bold,
                name,
                t.reset,
                t.dim,
                t.reset,
                t.bold,
                t.green,
                t.reset,
                dst_dir
            );
        }
        arena_destroy(&arena);
        return 0;
    }

    if (plan->target_subcmd == TARGET_CMD_ADD)
    {
        if (plan->target_arg == nullptr || plan->target_arg[0] == '\0')
        {
            arena_destroy(&arena);
            diag_fatal(
                DIAG_BUILD,
                "expected target triple (e.g. 'tinoc target add wasm32-wasi')"
            );
        }
        if (plan->offline)
        {
            arena_destroy(&arena);
            diag_fatal(
                DIAG_BUILD,
                "cannot download target '%s' while '--offline' is set",
                plan->target_arg
            );
        }
        const BuiltinTargetSpec *spec = find_builtin_target(plan->target_arg);
        if (spec == nullptr)
        {
            char title_buf[192] = {};
            (void)snprintf(
                title_buf,
                sizeof(title_buf),
                "unsupported built-in target '%s'",
                plan->target_arg
            );
            arena_destroy(&arena);
            Diag d = {
                .stage = DIAG_BUILD,
                .title = title_buf,
                .help  = "supported targets: wasm32-wasi, aarch64-linux-musl, "
                         "x86_64-linux-musl, riscv64-linux-musl, "
                         "arm-linux-musleabihf (or pass '--sysroot <dir>')",
            };
            diag_emit(&d);
        }

        double t0 = now_ms();
        if (!mkdir_p(sr_root))
        {
            arena_destroy(&arena);
            diag_fatal(
                DIAG_BUILD,
                "failed to create sysroot root directory '%s'",
                sr_root
            );
        }

        char final_dir[PATH_MAX] = {};
        char work_dir[PATH_MAX]  = {};
        char stage_dir[PATH_MAX] = {};
        char rt_stage[PATH_MAX]  = {};
        char idx_tgz[PATH_MAX]   = {};
        char idx_txt[PATH_MAX]   = {};
        char bak_dir[PATH_MAX]   = {};
        if (!path_fmt_checked(
                final_dir,
                sizeof(final_dir),
                "%s/%s",
                sr_root,
                spec->triple
            ) ||
            !path_fmt_checked(
                work_dir,
                sizeof(work_dir),
                "%s/.tmp_%s_XXXXXX",
                sr_root,
                spec->triple
            ))
        {
            arena_destroy(&arena);
            diag_fatal(DIAG_BUILD, "sysroot path too long");
        }
        if (mkdtemp(work_dir) == nullptr)
        {
            arena_destroy(&arena);
            diag_fatal(
                DIAG_BUILD,
                "failed to create staging directory under '%s': %s",
                sr_root,
                strerror(errno)
            );
        }
        if (!path_fmt_checked(
                stage_dir,
                sizeof(stage_dir),
                "%s/sysroot",
                work_dir
            ) ||
            !path_fmt_checked(rt_stage, sizeof(rt_stage), "%s/rt", work_dir) ||
            !path_fmt_checked(
                idx_tgz,
                sizeof(idx_tgz),
                "%s/APKINDEX.tar.gz",
                work_dir
            ) ||
            !path_fmt_checked(
                idx_txt,
                sizeof(idx_txt),
                "%s/APKINDEX",
                work_dir
            ) ||
            !path_fmt_checked(
                bak_dir,
                sizeof(bak_dir),
                "%s/prev_sysroot",
                work_dir
            ))
        {
            (void)remove_tree(work_dir);
            arena_destroy(&arena);
            diag_fatal(DIAG_BUILD, "sysroot path too long");
        }

        if (!mkdir_p(stage_dir) || !mkdir_p(rt_stage))
        {
            (void)remove_tree(work_dir);
            arena_destroy(&arena);
            diag_fatal(
                DIAG_BUILD,
                "failed to create staging directory '%s'",
                work_dir
            );
        }

        char repo_url[256] = {};
        int  rn            = snprintf(
            repo_url,
            sizeof(repo_url),
            "https://dl-cdn.alpinelinux.org/alpine/latest-stable/main/%s",
            spec->alpine_arch
        );
        char idx_url[320] = {};
        int  in_n =
            snprintf(idx_url, sizeof(idx_url), "%s/APKINDEX.tar.gz", repo_url);
        if (rn < 0 || (usize)rn >= sizeof(repo_url) || in_n < 0 ||
            (usize)in_n >= sizeof(idx_url))
        {
            (void)remove_tree(work_dir);
            arena_destroy(&arena);
            diag_fatal(DIAG_BUILD, "Alpine repository URL too long");
        }

        if (!plan->quiet)
        {
            (void)fprintf(
                stderr,
                "%s%stinoc[TARGET]%s%s: fetching latest stable %s "
                "sysroot...%s\n",
                t.bold,
                t.cyan,
                t.reset,
                t.bold,
                spec->triple,
                t.reset
            );
        }

        if (!download_url_to_file(idx_url, idx_tgz))
        {
            (void)remove_tree(work_dir);
            arena_destroy(&arena);
            diag_fatal(
                DIAG_BUILD,
                "failed to download Alpine package index from '%s' (check "
                "network and 'curl')",
                idx_url
            );
        }

        char *tar_idx_argv[] = {
            (char *)"tar", (char *)"-xzf",     idx_tgz, (char *)"-C",
            work_dir,      (char *)"APKINDEX", nullptr,
        };
        int tar_rc = 0;
        if (!run_process_quiet_stderr(tar_idx_argv, &tar_rc) || tar_rc != 0 ||
            !file_exists(idx_txt))
        {
            (void)remove_tree(work_dir);
            arena_destroy(&arena);
            diag_fatal(DIAG_BUILD, "failed to extract APKINDEX with 'tar'");
        }

        const char *idx_data = read_file_text(&arena, idx_txt);

        if (spec->is_wasi)
        {
            char ver_libc[96] = {};
            char ver_rt[96]   = {};
            if (!apkindex_find_version(
                    idx_data,
                    "wasi-libc",
                    ver_libc,
                    sizeof(ver_libc)
                ) ||
                !apkindex_find_version(
                    idx_data,
                    "wasi-compiler-rt",
                    ver_rt,
                    sizeof(ver_rt)
                ))
            {
                (void)remove_tree(work_dir);
                arena_destroy(&arena);
                diag_fatal(
                    DIAG_BUILD,
                    "could not locate 'wasi-libc' / 'wasi-compiler-rt' in "
                    "Alpine APKINDEX"
                );
            }

            char url_libc[512]      = {};
            char url_rt[512]        = {};
            char apk_libc[PATH_MAX] = {};
            char apk_rt[PATH_MAX]   = {};
            int  ul_n               = snprintf(
                url_libc,
                sizeof(url_libc),
                "%s/wasi-libc-%s.apk",
                repo_url,
                ver_libc
            );
            int ur_n = snprintf(
                url_rt,
                sizeof(url_rt),
                "%s/wasi-compiler-rt-%s.apk",
                repo_url,
                ver_rt
            );
            if (ul_n < 0 || (usize)ul_n >= sizeof(url_libc) || ur_n < 0 ||
                (usize)ur_n >= sizeof(url_rt) ||
                !path_fmt_checked(
                    apk_libc,
                    sizeof(apk_libc),
                    "%s/wasi-libc.apk",
                    work_dir
                ) ||
                !path_fmt_checked(
                    apk_rt,
                    sizeof(apk_rt),
                    "%s/wasi-rt.apk",
                    work_dir
                ))
            {
                (void)remove_tree(work_dir);
                arena_destroy(&arena);
                diag_fatal(DIAG_BUILD, "WASI package path or URL too long");
            }

            if (!download_url_to_file(url_libc, apk_libc) ||
                !download_url_to_file(url_rt, apk_rt) ||
                !extract_apk_to_dir(apk_libc, stage_dir) ||
                !extract_apk_to_dir(apk_rt, rt_stage))
            {
                (void)remove_tree(work_dir);
                arena_destroy(&arena);
                diag_fatal(
                    DIAG_BUILD,
                    "failed to download or extract WASI sysroot packages"
                );
            }

            char extracted_root[PATH_MAX] = {};
            if (!path_fmt_checked(
                    extracted_root,
                    sizeof(extracted_root),
                    "%s/usr/share/wasi-sysroot",
                    stage_dir
                ))
            {
                (void)remove_tree(work_dir);
                arena_destroy(&arena);
                diag_fatal(DIAG_BUILD, "WASI sysroot path too long");
            }
            if (!dir_exists(extracted_root))
            {
                (void)remove_tree(work_dir);
                arena_destroy(&arena);
                diag_fatal(
                    DIAG_BUILD,
                    "unexpected WASI package layout (missing "
                    "usr/share/wasi-sysroot)"
                );
            }

            char rt_found[PATH_MAX] = {};
            if (find_file_recursive(
                    rt_stage,
                    spec->rt_prefix,
                    ".a",
                    rt_found,
                    sizeof(rt_found),
                    0
                ))
            {
                char dst_rt1[PATH_MAX] = {};
                char dst_rt2[PATH_MAX] = {};
                if (!path_fmt_checked(
                        dst_rt1,
                        sizeof(dst_rt1),
                        "%s/lib/wasm32-wasip1/libclang_rt.builtins-wasm32.a",
                        extracted_root
                    ) ||
                    !path_fmt_checked(
                        dst_rt2,
                        sizeof(dst_rt2),
                        "%s/lib/libclang_rt.builtins-wasm32.a",
                        extracted_root
                    ))
                {
                    (void)remove_tree(work_dir);
                    arena_destroy(&arena);
                    diag_fatal(
                        DIAG_BUILD,
                        "WASI runtime library path too long"
                    );
                }
                if (!copy_single_file(rt_found, dst_rt1) ||
                    !copy_single_file(rt_found, dst_rt2))
                {
                    (void)remove_tree(work_dir);
                    arena_destroy(&arena);
                    diag_fatal(
                        DIAG_BUILD,
                        "failed to install WASI compiler-rt builtins library"
                    );
                }
            }

            StrBuilder meta = sb_init(&arena);
            sb_append_fmt(
                &meta,
                "target=%s\nsource=alpine-latest-stable\nwasi-libc=%s\n"
                "wasi-compiler-rt=%s\n",
                spec->triple,
                ver_libc,
                ver_rt
            );
            char meta_path[PATH_MAX] = {};
            if (!path_fmt_checked(
                    meta_path,
                    sizeof(meta_path),
                    "%s/.tinoc-sysroot.txt",
                    extracted_root
                ))
            {
                (void)remove_tree(work_dir);
                arena_destroy(&arena);
                diag_fatal(DIAG_BUILD, "sysroot metadata path too long");
            }
            Str meta_s = sb_as_str(&meta);
            write_file_bytes(meta_path, meta_s.ptr, meta_s.len);

            struct stat final_st = {};
            bool        had_prev = (lstat(final_dir, &final_st) == 0);
            if (had_prev && rename(final_dir, bak_dir) != 0)
            {
                (void)remove_tree(work_dir);
                arena_destroy(&arena);
                diag_fatal(
                    DIAG_BUILD,
                    "failed to back up existing WASI sysroot '%s': %s",
                    final_dir,
                    strerror(errno)
                );
            }
            if (rename(extracted_root, final_dir) != 0)
            {
                int saved_errno = errno;
                if (had_prev)
                {
                    (void)rename(bak_dir, final_dir);
                }
                (void)remove_tree(work_dir);
                arena_destroy(&arena);
                diag_fatal(
                    DIAG_BUILD,
                    "failed to install WASI sysroot into '%s': %s",
                    final_dir,
                    strerror(saved_errno)
                );
            }
            (void)remove_tree(work_dir);

            if (!plan->quiet)
            {
                (void)fprintf(
                    stderr,
                    "  %s╰─%s %s%sok%s  %s (wasi-libc %s, compiler-rt %s)  "
                    "%6.2f ms\n",
                    t.dim,
                    t.reset,
                    t.bold,
                    t.green,
                    t.reset,
                    final_dir,
                    ver_libc,
                    ver_rt,
                    now_ms() - t0
                );
            }
        }
        else
        {
            char ver_musl[96] = {};
            char ver_hdr[96]  = {};
            char ver_rt[96]   = {};
            if (!apkindex_find_version(
                    idx_data,
                    "musl-dev",
                    ver_musl,
                    sizeof(ver_musl)
                ) ||
                !apkindex_find_version(
                    idx_data,
                    "linux-headers",
                    ver_hdr,
                    sizeof(ver_hdr)
                ) ||
                !apkindex_find_version(
                    idx_data,
                    "compiler-rt",
                    ver_rt,
                    sizeof(ver_rt)
                ))
            {
                (void)remove_tree(work_dir);
                arena_destroy(&arena);
                diag_fatal(
                    DIAG_BUILD,
                    "could not locate 'musl-dev' / 'linux-headers' / "
                    "'compiler-rt' in Alpine APKINDEX"
                );
            }

            char url_musl[512]      = {};
            char url_hdr[512]       = {};
            char url_rt[512]        = {};
            char apk_musl[PATH_MAX] = {};
            char apk_hdr[PATH_MAX]  = {};
            char apk_rt[PATH_MAX]   = {};
            int  um_n               = snprintf(
                url_musl,
                sizeof(url_musl),
                "%s/musl-dev-%s.apk",
                repo_url,
                ver_musl
            );
            int uh_n = snprintf(
                url_hdr,
                sizeof(url_hdr),
                "%s/linux-headers-%s.apk",
                repo_url,
                ver_hdr
            );
            int ur_n = snprintf(
                url_rt,
                sizeof(url_rt),
                "%s/compiler-rt-%s.apk",
                repo_url,
                ver_rt
            );
            if (um_n < 0 || (usize)um_n >= sizeof(url_musl) || uh_n < 0 ||
                (usize)uh_n >= sizeof(url_hdr) || ur_n < 0 ||
                (usize)ur_n >= sizeof(url_rt) ||
                !path_fmt_checked(
                    apk_musl,
                    sizeof(apk_musl),
                    "%s/musl-dev.apk",
                    work_dir
                ) ||
                !path_fmt_checked(
                    apk_hdr,
                    sizeof(apk_hdr),
                    "%s/linux-headers.apk",
                    work_dir
                ) ||
                !path_fmt_checked(
                    apk_rt,
                    sizeof(apk_rt),
                    "%s/compiler-rt.apk",
                    work_dir
                ))
            {
                (void)remove_tree(work_dir);
                arena_destroy(&arena);
                diag_fatal(DIAG_BUILD, "musl package path or URL too long");
            }

            if (!download_url_to_file(url_musl, apk_musl) ||
                !download_url_to_file(url_hdr, apk_hdr) ||
                !download_url_to_file(url_rt, apk_rt) ||
                !extract_apk_to_dir(apk_musl, stage_dir) ||
                !extract_apk_to_dir(apk_hdr, stage_dir) ||
                !extract_apk_to_dir(apk_rt, rt_stage))
            {
                (void)remove_tree(work_dir);
                arena_destroy(&arena);
                diag_fatal(
                    DIAG_BUILD,
                    "failed to download or extract musl sysroot packages"
                );
            }

            // Strip Alpine control files (.PKGINFO, .SIGN.*) from stage_dir
            DIR *sdir = opendir(stage_dir);
            if (sdir != nullptr)
            {
                struct dirent *ent = nullptr;
                while ((ent = readdir(sdir)) != nullptr)
                {
                    if (strcmp(ent->d_name, ".PKGINFO") == 0 ||
                        strncmp(ent->d_name, ".SIGN.", 6) == 0)
                    {
                        char ctrl_path[PATH_MAX] = {};
                        if (path_fmt_checked(
                                ctrl_path,
                                sizeof(ctrl_path),
                                "%s/%s",
                                stage_dir,
                                ent->d_name
                            ))
                        {
                            (void)unlink(ctrl_path);
                        }
                    }
                }
                (void)closedir(sdir);
            }

            char rt_found[PATH_MAX] = {};
            if (find_file_recursive(
                    rt_stage,
                    spec->rt_prefix,
                    ".a",
                    rt_found,
                    sizeof(rt_found),
                    0
                ))
            {
                char dst_rt[PATH_MAX] = {};
                if (!path_fmt_checked(
                        dst_rt,
                        sizeof(dst_rt),
                        "%s/usr/lib/libclang_rt.builtins.a",
                        stage_dir
                    ))
                {
                    (void)remove_tree(work_dir);
                    arena_destroy(&arena);
                    diag_fatal(
                        DIAG_BUILD,
                        "musl runtime library path too long"
                    );
                }
                if (!copy_single_file(rt_found, dst_rt))
                {
                    (void)remove_tree(work_dir);
                    arena_destroy(&arena);
                    diag_fatal(
                        DIAG_BUILD,
                        "failed to install musl compiler-rt builtins library"
                    );
                }
            }

            StrBuilder meta = sb_init(&arena);
            sb_append_fmt(
                &meta,
                "target=%s\nsource=alpine-latest-stable\nmusl-dev=%s\n"
                "linux-headers=%s\ncompiler-rt=%s\n",
                spec->triple,
                ver_musl,
                ver_hdr,
                ver_rt
            );
            char meta_path[PATH_MAX] = {};
            if (!path_fmt_checked(
                    meta_path,
                    sizeof(meta_path),
                    "%s/.tinoc-sysroot.txt",
                    stage_dir
                ))
            {
                (void)remove_tree(work_dir);
                arena_destroy(&arena);
                diag_fatal(DIAG_BUILD, "sysroot metadata path too long");
            }
            Str meta_s = sb_as_str(&meta);
            write_file_bytes(meta_path, meta_s.ptr, meta_s.len);

            struct stat final_st = {};
            bool        had_prev = (lstat(final_dir, &final_st) == 0);
            if (had_prev && rename(final_dir, bak_dir) != 0)
            {
                (void)remove_tree(work_dir);
                arena_destroy(&arena);
                diag_fatal(
                    DIAG_BUILD,
                    "failed to back up existing musl sysroot '%s': %s",
                    final_dir,
                    strerror(errno)
                );
            }
            if (rename(stage_dir, final_dir) != 0)
            {
                int saved_errno = errno;
                if (had_prev)
                {
                    (void)rename(bak_dir, final_dir);
                }
                (void)remove_tree(work_dir);
                arena_destroy(&arena);
                diag_fatal(
                    DIAG_BUILD,
                    "failed to install musl sysroot into '%s': %s",
                    final_dir,
                    strerror(saved_errno)
                );
            }
            (void)remove_tree(work_dir);

            if (!plan->quiet)
            {
                (void)fprintf(
                    stderr,
                    "  %s╰─%s %s%sok%s  %s (musl %s, linux-headers %s, "
                    "compiler-rt %s)  %6.2f ms\n",
                    t.dim,
                    t.reset,
                    t.bold,
                    t.green,
                    t.reset,
                    final_dir,
                    ver_musl,
                    ver_hdr,
                    ver_rt,
                    now_ms() - t0
                );
            }
        }

        arena_destroy(&arena);
        return 0;
    }

    arena_destroy(&arena);
    return 0;
}

static int run_doc_command(const BuildPlan *plan)
{
    if (plan->doc_arg_count >= 1 && strcmp(plan->doc_args[0], "help") == 0)
    {
        doc_print_help(plan->plain);
        return 0;
    }
    Arena       std_arena = arena_create(kb(16));
    const char *std_dir   = tinoc_resolve_std_path(&std_arena, plan);
    DocOptions  opts      = {
              .target          = nullptr,
              .symbol          = plan->doc_symbol,
              .search_query    = nullptr,
              .std_dir         = std_dir,
              .out_path        = plan->out_path,
              .include_private = plan->doc_private,
              .json            = plan->json,
              .md              = plan->doc_md,
              .html            = plan->doc_html,
              .excludes        = plan->doc_excludes,
              .exclude_count   = plan->doc_exclude_count,
              .plain           = plan->plain,
              .check           = plan->fmt_check,
              .open_browser    = plan->doc_open,
              .no_readme       = plan->doc_no_readme,
    };
    StrBuilder qsb = { .arena = &std_arena };
    if (plan->doc_arg_count >= 1 && strcmp(plan->doc_args[0], "search") == 0)
    {
        if (plan->doc_arg_count < 2)
        {
            arena_destroy(&std_arena);
            diag_fatal(
                DIAG_BUILD,
                "expected search query after 'tinoc doc search'"
            );
        }
        for (usize qi = 1; qi < plan->doc_arg_count; qi++)
        {
            if (qi > 1)
            {
                sb_append_char(&qsb, ' ');
            }
            sb_append_cstr(&qsb, plan->doc_args[qi]);
        }
        opts.search_query = qsb.items;
    }
    else if (plan->doc_arg_count >= 1)
    {
        opts.target = plan->doc_args[0];
    }
    int rc = doc_run(&opts);
    arena_destroy(&std_arena);
    return rc;
}

static const char *artifact_kind_str(BuildArtifactKind kind)
{
    if (kind == ARTIFACT_STATIC_LIB)
    {
        return "static_lib";
    }
    if (kind == ARTIFACT_SHARED_LIB)
    {
        return "shared_lib";
    }
    return "bin";
}

static void emit_build_json(
    const BuildPlan  *plan,
    const char       *input_path,
    const char       *out_path,
    const StageTimes *times,
    const DiagList   *diags,
    bool              ok
)
{
    double total  = 0.0;
    bool   cached = false;
    if (times != nullptr)
    {
        total = times->lex_ms + times->parse_ms + times->sema_ms +
                times->codegen_ms + times->cc_ms + times->link_ms;
        cached = times->cache_hit;
    }
    char target_buf[128] = {};
    if (plan->target_triple != nullptr && plan->target_triple[0] != '\0')
    {
        (
            void
        )snprintf(target_buf, sizeof(target_buf), "%s", plan->target_triple);
    }
    else
    {
        (void)snprintf(
            target_buf,
            sizeof(target_buf),
            "%s-%s",
            plan->target_os != nullptr ? plan->target_os : host_os_name(),
            plan->target_arch != nullptr ? plan->target_arch : host_arch_name()
        );
    }
    const char *cc   = resolve_cc(plan);
    const char *cstd = (plan->c_std != nullptr && plan->c_std[0] != '\0')
                           ? plan->c_std
                           : "c11";

    (void)fputs("{\"schema_version\":1,\"version\":", stdout);
    diag_write_json_str(stdout, TINOC_VERSION);
    (void)fprintf(
        stdout,
        ",\"command\":\"build\",\"ok\":%s,\"input\":",
        ok ? "true" : "false"
    );
    diag_write_json_str(stdout, input_path != nullptr ? input_path : "");
    (void)fputs(",\"output\":", stdout);
    diag_write_json_str(stdout, out_path != nullptr ? out_path : "");
    (void)fputs(",\"artifact_kind\":", stdout);
    diag_write_json_str(stdout, artifact_kind_str(plan->artifact_kind));
    (void)fputs(",\"profile\":", stdout);
    diag_write_json_str(stdout, effective_profile_name(plan));
    (void)fputs(",\"target\":", stdout);
    diag_write_json_str(stdout, target_buf);
    (void)fputs(",\"cc\":", stdout);
    diag_write_json_str(stdout, cc != nullptr ? cc : "");
    (void)fputs(",\"c_std\":", stdout);
    diag_write_json_str(stdout, cstd);
    (void)fprintf(
        stdout,
        ",\"cached\":%s,\"duration_ms\":%.2f,\"diagnostics\":",
        cached ? "true" : "false",
        total
    );
    diag_print_json_items(stdout, diags);
    (void)fputs("}\n", stdout);
    (void)fflush(stdout);
}

int tinoc_cli_main(int argc, char **argv)
{
    BuildPlan plan = parse_cli(argc, argv);

    if (plan.cmd == CMD_HELP)
    {
        if (plan.has_help_target)
        {
            print_subcommand_help(plan.help_target, plan.plain);
            return 0;
        }
        print_help();
        return argc < 2 ? 1 : 0;
    }

    if (plan.cmd == CMD_VERSION)
    {
        (void)printf("tinoc %s\n", TINOC_VERSION);
        return 0;
    }

    if (plan.cmd == CMD_INIT || plan.cmd == CMD_NEW)
    {
        return run_init_or_new_command(&plan);
    }

    if (plan.cmd == CMD_TARGET)
    {
        return run_target_command(&plan);
    }

    if (plan.cmd == CMD_GUIDE)
    {
        return run_guide_command(&plan);
    }

    if (plan.cmd == CMD_DOC)
    {
        return run_doc_command(&plan);
    }

    if (plan.cmd == CMD_EXPLAIN)
    {
        return run_explain_command(&plan);
    }

    if (plan.cmd == CMD_INSPECT)
    {
        return run_inspect_command(&plan);
    }

    if (plan.json && plan.cmd != CMD_CHECK && plan.cmd != CMD_TEST &&
        plan.cmd != CMD_BUILD && plan.cmd != CMD_FMT && plan.cmd != CMD_PKG)
    {
        diag_fatal(
            DIAG_BUILD,
            "'--json' is only supported for 'build', 'check', 'test', 'fmt', "
            "'pkg', 'target', 'guide', and 'doc'"
        );
    }

    if (plan.plain && plan.cmd != CMD_GUIDE)
    {
        diag_fatal(DIAG_BUILD, "'--plain' is only supported for 'guide'");
    }

    Arena    cfg_arena = arena_create(kb(128));
    DiagList cfg_diags = {};
    jmp_buf  cfg_trap;
    bool     cfg_json_trap =
        plan.json &&
        (plan.cmd == CMD_CHECK || plan.cmd == CMD_TEST ||
         plan.cmd == CMD_BUILD || plan.cmd == CMD_FMT || plan.cmd == CMD_PKG);
    const char *volatile cfg_file_hint =
        plan.input_path != nullptr ? plan.input_path : "";

    if (cfg_json_trap)
    {
        diag_error_count_reset();
        diag_collect_begin(&cfg_diags);
        diag_trap_begin(&cfg_trap, nullptr);
        if (setjmp(cfg_trap) != 0)
        {
            diag_trap_end();
            diag_collect_end();
            if (plan.cmd == CMD_TEST)
            {
                emit_test_json_error(cfg_file_hint, false, &cfg_diags, nullptr);
            }
            else if (plan.cmd == CMD_BUILD)
            {
                emit_build_json(
                    &plan,
                    cfg_file_hint,
                    "",
                    nullptr,
                    &cfg_diags,
                    false
                );
            }
            else if (plan.cmd == CMD_FMT)
            {
                emit_fmt_json(&plan, nullptr, 0.0, &cfg_diags, false);
            }
            else if (plan.cmd == CMD_PKG)
            {
                const char *pkg_cmd_name =
                    plan.pkg_subcmd == PKG_CMD_TREE ? "pkg tree" : "pkg list";
                diag_print_json_list(
                    stdout,
                    pkg_cmd_name,
                    "",
                    &cfg_diags,
                    false
                );
                (void)fflush(stdout);
            }
            else
            {
                diag_print_json_list(
                    stdout,
                    "check",
                    cfg_file_hint,
                    &cfg_diags,
                    false
                );
                (void)fflush(stdout);
            }
            diag_list_free(&cfg_diags);
            arena_destroy(&cfg_arena);
            return 1;
        }
    }

    apply_project_config(&cfg_arena, &plan);

    bool is_ws_cmd =
        (plan.cmd == CMD_BUILD || plan.cmd == CMD_TEST ||
         plan.cmd == CMD_CHECK || plan.cmd == CMD_FMT || plan.cmd == CMD_RUN ||
         plan.cmd == CMD_CLEAN);
    if (is_ws_cmd && plan.eval_code == nullptr)
    {
        if (plan.has_config && plan.config_kind == TNCC_KIND_WORKSPACE)
        {
            int rc = run_workspace_command(
                &cfg_arena,
                &plan,
                plan.project_root,
                &plan.config_workspace_members,
                argc,
                argv
            );
            arena_destroy(&cfg_arena);
            return rc;
        }
        if (plan.target_package != nullptr && plan.target_package[0] != '\0')
        {
            bool matches_self =
                (plan.has_config && plan.project_name != nullptr &&
                 strcmp(plan.project_name, plan.target_package) == 0);
            if (!matches_self)
            {
                char parent[PATH_MAX] = {};
                if (plan.has_config && plan.project_root != nullptr)
                {
                    dir_of_path(plan.project_root, parent, sizeof(parent));
                }
                else
                {
                    (void)snprintf(parent, sizeof(parent), "..");
                }
                TinocConfig ws_cfg = {};
                if (tncc_discover_and_load(&cfg_arena, parent, &ws_cfg) &&
                    ws_cfg.kind == TNCC_KIND_WORKSPACE)
                {
                    int rc = run_workspace_command(
                        &cfg_arena,
                        &plan,
                        arena_push_cstr(&cfg_arena, ws_cfg.root_dir),
                        &ws_cfg.workspace_members,
                        argc,
                        argv
                    );
                    arena_destroy(&cfg_arena);
                    return rc;
                }
                arena_destroy(&cfg_arena);
                diag_fatal(
                    DIAG_BUILD,
                    "package '%s' not found (current project is not a "
                    "workspace)",
                    plan.target_package
                );
            }
        }
    }

    resolve_target_triple(&cfg_arena, &plan);
    resolve_target_sysroot(&cfg_arena, &plan);
    resolve_profile_and_features(&cfg_arena, &plan);
    run_build_script(&cfg_arena, &plan);
    resolve_pkg_config(&cfg_arena, &plan);

    if (plan.cmd == CMD_CLEAN)
    {
        double t0 = now_ms();

        char        tinoc_dir_buf[PATH_MAX] = {};
        const char *tinoc_dir               = ".tinoc";
        if (plan.project_root != nullptr && plan.project_root[0] != '\0')
        {
            if (!path_fmt_checked(
                    tinoc_dir_buf,
                    sizeof(tinoc_dir_buf),
                    "%s/.tinoc",
                    plan.project_root
                ))
            {
                arena_destroy(&cfg_arena);
                diag_fatal(DIAG_BUILD, "cache directory path too long");
            }
            tinoc_dir = tinoc_dir_buf;
        }

        char tinoc_gen[PATH_MAX]   = {};
        char tinoc_cache[PATH_MAX] = {};
        if (!path_fmt_checked(
                tinoc_gen,
                sizeof(tinoc_gen),
                "%s/gen",
                tinoc_dir
            ) ||
            !path_fmt_checked(
                tinoc_cache,
                sizeof(tinoc_cache),
                "%s/cache",
                tinoc_dir
            ))
        {
            arena_destroy(&cfg_arena);
            diag_fatal(DIAG_BUILD, "cache directory path too long");
        }

        bool        is_home_dir = is_global_tinoc_home(tinoc_dir);
        bool        ok          = true;
        const char *label       = ".tinoc/";

        if (plan.has_config && plan.project_out_dir != nullptr)
        {
            struct stat out_st = {};
            if (lstat(plan.project_out_dir, &out_st) == 0)
            {
                if (S_ISLNK(out_st.st_mode) || !is_strict_subdir_of(
                                                   plan.project_out_dir,
                                                   plan.project_root
                                               ))
                {
                    const char *bad_out = plan.project_out_dir;
                    const char *root    = plan.project_root;
                    diag_fatal(
                        DIAG_BUILD,
                        "refusing to clean '%s': not a subdirectory of project "
                        "root '%s'",
                        bad_out,
                        root
                    );
                }
                ok = remove_tree(plan.project_out_dir);
            }
            else if (errno != ENOENT)
            {
                ok = false;
            }
            label = plan.project_out_dir;
            if (plan.test_all)
            {
                struct stat td_st = {};
                if (lstat(tinoc_dir, &td_st) == 0)
                {
                    if (S_ISLNK(td_st.st_mode) ||
                        !is_strict_subdir_of(tinoc_dir, plan.project_root))
                    {
                        diag_fatal(
                            DIAG_BUILD,
                            "refusing to clean '%s': not a subdirectory of "
                            "project root '%s'",
                            tinoc_dir,
                            plan.project_root
                        );
                    }
                    ok = ok && (is_home_dir ? (remove_tree(tinoc_gen) &&
                                               remove_tree(tinoc_cache))
                                            : remove_tree(tinoc_dir));
                }
                else if (errno != ENOENT)
                {
                    ok = false;
                }
                label = "tinoc-out/ + .tinoc/";
            }
        }
        else if (is_home_dir)
        {
            // Preserve toolchain install (~/.tinoc/bin and ~/.tinoc/std)
            ok    = remove_tree(tinoc_gen) && remove_tree(tinoc_cache);
            label = ".tinoc/{gen,cache}";
        }
        else
        {
            struct stat td_st = {};
            if (lstat(tinoc_dir, &td_st) == 0)
            {
                if (S_ISLNK(td_st.st_mode) ||
                    (plan.project_root != nullptr &&
                     plan.project_root[0] != '\0' &&
                     !is_strict_subdir_of(tinoc_dir, plan.project_root)))
                {
                    const char *root =
                        plan.project_root != nullptr ? plan.project_root : ".";
                    diag_fatal(
                        DIAG_BUILD,
                        "refusing to clean '%s': not a subdirectory of "
                        "project root '%s'",
                        tinoc_dir,
                        root
                    );
                }
                ok = remove_tree(tinoc_dir);
            }
            else if (errno != ENOENT)
            {
                ok = false;
            }
        }

        double  ms = now_ms() - t0;
        UiTheme t  = ui_theme();
        if (!ok)
        {
            arena_destroy(&cfg_arena);
            diag_fatal(DIAG_BUILD, "failed to remove build/cache directory");
        }
        if (!plan.quiet)
        {
            (void)fprintf(
                stderr,
                "%s%stinoc[CLEAN]%s%s: %s%s\n"
                "  %s╰─%s %s%sok%s  %6.2f ms%s\n",
                t.bold,
                t.cyan,
                t.reset,
                t.bold,
                label,
                t.reset,
                t.dim,
                t.reset,
                t.bold,
                t.green,
                t.reset,
                ms,
                is_home_dir ? "  (preserved ~/.tinoc toolchain)" : ""
            );
        }
        arena_destroy(&cfg_arena);
        return 0;
    }

    if (plan.cmd == CMD_PKG)
    {
        int rc = run_pkg_command(&plan);
        if (cfg_json_trap)
        {
            diag_trap_end();
            diag_collect_end();
            diag_list_free(&cfg_diags);
        }
        arena_destroy(&cfg_arena);
        return rc;
    }

    if (plan.cmd == CMD_FMT)
    {
        int rc = run_fmt_command(&plan);
        if (cfg_json_trap)
        {
            diag_trap_end();
            diag_collect_end();
            diag_list_free(&cfg_diags);
        }
        arena_destroy(&cfg_arena);
        return rc;
    }

    if (plan.cmd == CMD_LSP)
    {
        int rc = tinoc_lsp_main(&plan);
        arena_destroy(&cfg_arena);
        return rc;
    }

    if (plan.has_config && plan.config_deps != nullptr && !plan.offline &&
        plan.eval_code == nullptr)
    {
        sync_all_git_deps(
            &cfg_arena,
            plan.project_root,
            plan.config_deps,
            false,
            nullptr,
            plan.quiet
        );
    }

    if (cfg_json_trap)
    {
        diag_trap_end();
        diag_collect_end();
        diag_list_free(&cfg_diags);
    }

    if (plan.cmd == CMD_TEST)
    {
        int rc = run_test_command(&plan);
        arena_destroy(&cfg_arena);
        return rc;
    }

    Arena       arena       = arena_create(mb(128));
    const char *input_path  = nullptr;
    const char *source      = nullptr;
    const char *diag_file   = nullptr;
    DiagList    check_diags = {};
    jmp_buf     check_trap;
    bool        check_json =
        plan.json && (plan.cmd == CMD_CHECK || plan.cmd == CMD_BUILD);
    const char *volatile check_file_hint =
        plan.eval_code != nullptr
            ? "<eval>"
            : (plan.input_path != nullptr ? plan.input_path : "");

    if (check_json)
    {
        diag_error_count_reset();
        diag_collect_begin(&check_diags);
        diag_trap_begin(&check_trap, nullptr);
        if (setjmp(check_trap) != 0)
        {
            diag_trap_end();
            diag_collect_end();
            if (plan.cmd == CMD_BUILD)
            {
                emit_build_json(
                    &plan,
                    check_file_hint,
                    "",
                    nullptr,
                    &check_diags,
                    false
                );
            }
            else
            {
                diag_print_json_list(
                    stdout,
                    "check",
                    check_file_hint,
                    &check_diags,
                    false
                );
                (void)fflush(stdout);
            }
            diag_list_free(&check_diags);
            arena_destroy(&arena);
            arena_destroy(&cfg_arena);
            return 1;
        }
    }

    if (plan.eval_code != nullptr)
    {
        source     = plan.eval_code;
        diag_file  = "<eval>";
        input_path = "<eval>";
    }
    else
    {
        int target_flags = (plan.target_bin != nullptr ? 1 : 0) +
                           (plan.target_example != nullptr ? 1 : 0) +
                           (plan.target_lib ? 1 : 0);
        if (target_flags > 1)
        {
            diag_fatal(
                DIAG_BUILD,
                "cannot combine '--bin', '--example', and '--lib' in the same "
                "command"
            );
        }
        if (plan.force_static && plan.force_shared)
        {
            diag_fatal(DIAG_BUILD, "cannot combine '--static' and '--shared'");
        }

        if (plan.target_bin != nullptr)
        {
            const TnccTarget *found = nullptr;
            for (const TnccTarget *t = plan.config_bins; t != nullptr;
                 t                   = t->next)
            {
                if (str_eq_cstr(t->name, plan.target_bin))
                {
                    found = t;
                    break;
                }
            }
            if (found == nullptr)
            {
                char msg[256] = {};
                (void)snprintf(
                    msg,
                    sizeof(msg),
                    "binary target '%s' not found in tinoc.tncc 'bins'",
                    plan.target_bin
                );
                Diag d = {
                    .stage = DIAG_BUILD,
                    .title = msg,
                    .help  = "declare it under `bins: [ { name: \"...\", "
                             "entry: \"...\" } ]` in tinoc.tncc",
                };
                diag_emit(&d);
            }
            plan.artifact_kind        = ARTIFACT_BIN;
            plan.selected_target_name = plan.target_bin;
            plan.input_path           = join_root_rel(
                &arena,
                str_from_cstr(plan.project_root),
                found->entry
            );
        }
        else if (plan.target_example != nullptr)
        {
            if (!is_safe_single_segment(str_from_cstr(plan.target_example)))
            {
                diag_fatal(
                    DIAG_BUILD,
                    "invalid example name '%s'",
                    plan.target_example
                );
            }
            const TnccTarget *found = nullptr;
            for (const TnccTarget *t = plan.config_examples; t != nullptr;
                 t                   = t->next)
            {
                if (str_eq_cstr(t->name, plan.target_example))
                {
                    found = t;
                    break;
                }
            }
            plan.artifact_kind        = ARTIFACT_BIN;
            plan.selected_target_name = plan.target_example;
            if (found != nullptr)
            {
                plan.input_path = join_root_rel(
                    &arena,
                    str_from_cstr(plan.project_root),
                    found->entry
                );
            }
            else
            {
                const char *base =
                    plan.project_root != nullptr ? plan.project_root : ".";
                StrBuilder p1 = sb_init(&arena);
                sb_append_fmt(
                    &p1,
                    "%s/examples/%s.tnc",
                    base,
                    plan.target_example
                );
                const char *c1 = sb_to_cstr(&p1, &arena);
                StrBuilder  p2 = sb_init(&arena);
                sb_append_fmt(
                    &p2,
                    "%s/examples/%s/main.tnc",
                    base,
                    plan.target_example
                );
                const char *c2 = sb_to_cstr(&p2, &arena);
                if (file_exists(c1))
                {
                    plan.input_path = c1;
                }
                else if (file_exists(c2))
                {
                    plan.input_path = c2;
                }
                else
                {
                    char msg[256] = {};
                    (void)snprintf(
                        msg,
                        sizeof(msg),
                        "example '%s' not found",
                        plan.target_example
                    );
                    Diag d = {
                        .stage = DIAG_BUILD,
                        .title = msg,
                        .help  = "create 'examples/<name>.tnc' or declare it "
                                 "under 'examples' in tinoc.tncc",
                    };
                    diag_emit(&d);
                }
            }
        }
        else if (plan.target_lib || plan.force_static || plan.force_shared ||
                 (plan.cmd == CMD_BUILD && plan.input_path == nullptr &&
                  plan.has_config && plan.config_kind == TNCC_KIND_LIB))
        {
            bool want_shared =
                plan.force_shared ||
                (!plan.force_static && plan.config_lib_kind == TNCC_LIB_SHARED);
            plan.artifact_kind =
                want_shared ? ARTIFACT_SHARED_LIB : ARTIFACT_STATIC_LIB;
            if (plan.config_lib_emit_header)
            {
                plan.emit_header = true;
            }
            plan.selected_target_name = plan.config_lib_name != nullptr
                                            ? plan.config_lib_name
                                            : plan.project_name;
            if (plan.input_path == nullptr)
            {
                if (plan.config_lib_entry != nullptr)
                {
                    plan.input_path = plan.config_lib_entry;
                }
                else if (plan.has_config && plan.config_kind == TNCC_KIND_LIB &&
                         plan.project_entry != nullptr)
                {
                    plan.input_path = plan.project_entry;
                }
                else if (plan.project_root != nullptr)
                {
                    const char *mod_p = join_root_rel(
                        &arena,
                        str_from_cstr(plan.project_root),
                        STR_LIT("src/mod.tnc")
                    );
                    if (file_exists(mod_p))
                    {
                        plan.input_path = mod_p;
                    }
                }
            }
        }

        if (plan.cmd == CMD_RUN &&
            (plan.artifact_kind != ARTIFACT_BIN ||
             (plan.input_path == nullptr && plan.has_config &&
              plan.config_kind == TNCC_KIND_LIB)))
        {
            Diag d = {
                .stage = DIAG_BUILD,
                .title = "cannot run a library package (\'kind: \"lib\"\')",
                .note  = "library packages do not produce a standalone "
                         "executable",
                .help  = "use 'tinoc build' for a library (.a/.so), "
                         "'tinoc test', or pass '--bin <name>' / "
                         "'--example <name>'",
            };
            diag_emit(&d);
        }

        input_path      = resolve_input_path(&plan);
        check_file_hint = input_path;
        source          = read_file_text(&arena, input_path);
        diag_file       = input_path;
    }

    StageTimes times     = {};
    StrVec     link_libs = {};
    Str        c_header  = STR_EMPTY;

    if (plan.cmd == CMD_CHECK)
    {
        (void)run_frontend(
            &arena,
            &plan,
            diag_file,
            source,
            false,
            nullptr,
            nullptr,
            nullptr,
            &times
        );
        if (check_json)
        {
            diag_trap_end();
            diag_collect_end();
            usize err_cnt = 0;
            for (usize i = 0; i < check_diags.count; i++)
            {
                if (check_diags.items[i].severity == DIAG_SEV_ERROR ||
                    check_diags.items[i].severity == 0)
                {
                    err_cnt++;
                }
            }
            bool ok = (err_cnt == 0 && diag_error_count_get() == 0);
            diag_print_json_list(stdout, "check", input_path, &check_diags, ok);
            bool write_err = (fflush(stdout) != 0) || ferror(stdout);
            diag_list_free(&check_diags);
            arena_destroy(&arena);
            arena_destroy(&cfg_arena);
            if (write_err)
            {
                return 1;
            }
            return ok ? 0 : 1;
        }
        print_build_report("CHECK", input_path, nullptr, &plan, &times);
        arena_destroy(&arena);
        arena_destroy(&cfg_arena);
        return 0;
    }

    bool want_modular = (plan.cmd == CMD_BUILD || plan.cmd == CMD_RUN) &&
                        !plan.keep_c && !is_builtin_cc(resolve_cc(&plan));
    CodegenModularResult mod_res = {};
    Str                  c_src   = run_frontend(
        &arena,
        &plan,
        diag_file,
        source,
        true,
        &link_libs,
        &c_header,
        want_modular ? &mod_res : nullptr,
        &times
    );
    if (check_json)
    {
        usize err_cnt = 0;
        for (usize i = 0; i < check_diags.count; i++)
        {
            if (check_diags.items[i].severity == DIAG_SEV_ERROR ||
                check_diags.items[i].severity == 0)
            {
                err_cnt++;
            }
        }
        if (err_cnt > 0 || diag_error_count_get() > 0)
        {
            diag_trap_end();
            diag_collect_end();
            emit_build_json(
                &plan,
                input_path,
                "",
                &times,
                &check_diags,
                false
            );
            diag_list_free(&check_diags);
            arena_destroy(&arena);
            arena_destroy(&cfg_arena);
            return 1;
        }
    }

    merge_config_links(&arena, &plan, &link_libs);

    if (plan.cmd == CMD_EMIT)
    {
        if (plan.out_path != nullptr)
        {
            write_file_bytes(plan.out_path, c_src.ptr, c_src.len);
        }
        else
        {
            if ((c_src.len > 0 &&
                 fwrite(c_src.ptr, 1, c_src.len, stdout) != c_src.len) ||
                fflush(stdout) != 0)
            {
                arena_destroy(&arena);
                arena_destroy(&cfg_arena);
                diag_fatal(DIAG_BUILD, "failed to write emitted C to stdout");
            }
        }
        arena_destroy(&arena);
        arena_destroy(&cfg_arena);
        return 0;
    }

#ifdef TINOC_HAS_LIBTCC
    if (plan.cmd == CMD_RUN && is_builtin_cc(resolve_cc(&plan)) && !plan.keep_c)
    {
        usize  jit_total = (usize)plan.run_argc + 2;
        char **jit_argv  = arena_push_array(&arena, char *, jit_total);
        jit_argv[0]      = arena_strdup_mut(&arena, input_path);
        for (int i = 0; i < plan.run_argc; i++)
        {
            jit_argv[i + 1] = plan.run_argv[i];
        }
        jit_argv[plan.run_argc + 1] = nullptr;

        int jit_exit = 0;
        if (run_with_libtcc_jit(
                &arena,
                &plan,
                input_path,
                c_src,
                &link_libs,
                plan.run_argc + 1,
                jit_argv,
                &times,
                &jit_exit
            ))
        {
            arena_destroy(&arena);
            arena_destroy(&cfg_arena);
            return jit_exit;
        }
        if (plan.cc == nullptr || plan.cc[0] == '\0')
        {
            const char *env_cc = getenv("CC");
            plan.cc =
                (env_cc != nullptr && env_cc[0] != '\0') ? env_cc : "clang";
        }
    }
#endif

    const char *bin_path =
        (want_modular &&
         (mod_res.unit_count >= 2 ||
          (mod_res.unit_count >= 1 && plan.config_c_sources.len > 0)))
            ? build_native_modular(
                  &arena,
                  &plan,
                  input_path,
                  &mod_res,
                  &link_libs,
                  &times
              )
            : build_native_binary(
                  &arena,
                  &plan,
                  input_path,
                  c_src,
                  &link_libs,
                  &times
              );

    if (plan.cmd == CMD_BUILD)
    {
        if (plan.emit_header && c_header.len > 0)
        {
            const char *hdr_path = plan.header_out_path;
            if (hdr_path == nullptr)
            {
                char out_dir_buf[PATH_MAX] = {};
                dir_of_path(bin_path, out_dir_buf, sizeof(out_dir_buf));
                Str hname = plan.selected_target_name != nullptr
                                ? str_from_cstr(plan.selected_target_name)
                                : path_stem(input_path);
                if (!is_safe_single_segment(hname))
                {
                    diag_fatal(
                        DIAG_BUILD,
                        "invalid header output name '" STR_FMT "'",
                        STR_ARG(hname)
                    );
                }
                StrBuilder hb = sb_init(&arena);
                sb_append_fmt(
                    &hb,
                    "%s/" STR_FMT ".h",
                    out_dir_buf,
                    STR_ARG(hname)
                );
                hdr_path = sb_to_cstr(&hb, &arena);
            }
            ensure_parent_dir(hdr_path);
            write_file_bytes(hdr_path, c_header.ptr, c_header.len);
        }
        if (check_json)
        {
            diag_trap_end();
            diag_collect_end();
            emit_build_json(
                &plan,
                input_path,
                bin_path,
                &times,
                &check_diags,
                true
            );
            diag_list_free(&check_diags);
        }
        else
        {
            print_build_report("BUILD", input_path, bin_path, &plan, &times);
        }
        arena_destroy(&arena);
        arena_destroy(&cfg_arena);
        return 0;
    }

    // CMD_RUN: print compact status (unless quiet or cache hit), then execute
    if (!plan.quiet && (!times.cache_hit || plan.verbose || plan.timings))
    {
        print_build_report("RUN", input_path, bin_path, &plan, &times);
    }

    const char *exec_path = bin_path;
    if (strchr(bin_path, '/') == nullptr)
    {
        StrBuilder eb = sb_init(&arena);
        sb_append_cstr(&eb, "./");
        sb_append_cstr(&eb, bin_path);
        exec_path = sb_to_cstr(&eb, &arena);
    }

    usize  run_total = (usize)plan.run_argc + 2;
    char **run_argv  = arena_push_array(&arena, char *, run_total);
    run_argv[0]      = arena_strdup_mut(&arena, exec_path);
    for (int i = 0; i < plan.run_argc; i++)
    {
        run_argv[i + 1] = plan.run_argv[i];
    }
    run_argv[plan.run_argc + 1] = nullptr;

    int  exit_code = 0;
    bool ran       = run_process(run_argv, &exit_code);
    if (!ran)
    {
        diag_fatal(DIAG_BUILD, "failed to execute '%s'", bin_path);
    }

    arena_destroy(&arena);
    arena_destroy(&cfg_arena);
    return exit_code;
}
