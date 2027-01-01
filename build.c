// build.c — Self-contained C build tool for Tinoc (compiles the compiler,
// runs unit tests, formats C files, and manages debug/release builds).

#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <direct.h>
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <windows.h>
#define isatty _isatty
#define unlink _unlink
#define getcwd _getcwd
#define close  _close

struct dirent
{
    char d_name[MAX_PATH];
};

typedef struct TinocWinDir
{
    HANDLE           handle;
    WIN32_FIND_DATAA data;
    bool             first;
    struct dirent    ent;
} DIR;

static DIR *opendir(const char *path)
{
    char pat[MAX_PATH] = {};
    int  n             = snprintf(pat, sizeof(pat), "%s\\*", path);
    if (n < 0 || (size_t)n >= sizeof(pat))
    {
        return nullptr;
    }
    DIR *d = (DIR *)calloc(1, sizeof(DIR));
    if (d == nullptr)
    {
        return nullptr;
    }
    d->handle = FindFirstFileA(pat, &d->data);
    if (d->handle == INVALID_HANDLE_VALUE)
    {
        free(d);
        return nullptr;
    }
    d->first = true;
    return d;
}

static struct dirent *readdir(DIR *d)
{
    if (d == nullptr)
    {
        return nullptr;
    }
    if (!d->first)
    {
        if (!FindNextFileA(d->handle, &d->data))
        {
            return nullptr;
        }
    }
    d->first = false;
    (
        void
    )snprintf(d->ent.d_name, sizeof(d->ent.d_name), "%s", d->data.cFileName);
    return &d->ent;
}

static int closedir(DIR *d)
{
    if (d != nullptr)
    {
        FindClose(d->handle);
        free(d);
    }
    return 0;
}

static int tinoc_mkstemp(char *tmpl)
{
    size_t len = strlen(tmpl);
    if (len < 6)
    {
        return -1;
    }
    unsigned long pid = (unsigned long)GetCurrentProcessId();
    for (unsigned int i = 0; i < 1000; i++)
    {
        (
            void
        )snprintf(tmpl + len - 6, 7, "%04lx%02x", pid & 0xFFFFUL, i & 0xFFU);
        int fd = _open(
            tmpl,
            _O_CREAT | _O_EXCL | _O_RDWR | _O_BINARY,
            _S_IREAD | _S_IWRITE
        );
        if (fd >= 0)
        {
            return fd;
        }
    }
    return -1;
}

#define mkstemp tinoc_mkstemp

static int tinoc_mkdir(const char *p, unsigned int mode)
{
    (void)mode;
    return _mkdir(p);
}

#define mkdir tinoc_mkdir
#else
#include <dirent.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

// === constants & types ===

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

enum
{
    MAX_CMD_ARGS  = 1024,
    MAX_SRC_FILES = 256,
    MAX_PATH_LEN  = PATH_MAX,
};

static const char *const BUILD_DIR  = "out";
static const char *const OUT_BIN    = "out/tinoc";
static const char *const TEST_BIN   = "out/test_core";
static const char *const MODE_FILE  = "out/.last_mode";
static const char *const STAMP_FILE = "out/.build_stamp";
static const char *const UNITY_FILE = "src/unity.c";
static const char *const TEST_FILE  = "tests/test_core.c";
static const char *const COMPDB_OUT = "compile_commands.json";

static const char *const LINK_LIBS[] = {
    "-lm",
};

typedef enum
{
    MODE_DEBUG,
    MODE_FAST,
    MODE_RELEASE,
} BuildMode;

typedef struct
{
    const char *items[MAX_CMD_ARGS];
    size_t      count;
} Cmd;

typedef struct
{
    char   paths[MAX_SRC_FILES][MAX_PATH_LEN];
    size_t count;
} FileList;

typedef struct
{
    const char *name;
    int (*fn)(int argc, char **argv);
} Subcommand;

// === helpers ===

static bool use_color(int fd)
{
    const char *no_color = getenv("NO_COLOR");
    if (no_color != nullptr && no_color[0] != '\0')
    {
        return false;
    }

    return isatty(fd) != 0;
}

static const char *clr(bool enabled, const char *code)
{
    return enabled ? code : "";
}

[[noreturn, gnu::format(printf, 1, 2)]]
static void die(const char *fmt, ...)
{
    bool    c = use_color(STDERR_FILENO);
    va_list args;
    va_start(args, fmt);
    (void)fprintf(
        stderr,
        "%s[build]%s %serror:%s ",
        clr(c, "\033[36m"),
        clr(c, "\033[0m"),
        clr(c, "\033[1;31m"),
        clr(c, "\033[0m")
    );
    (
        void
    )vfprintf(stderr, fmt, args); // NOLINT(clang-analyzer-valist.Uninitialized)
    (void)fprintf(stderr, "\n");
    va_end(args);
    exit(1);
}

static bool str_ends_with(const char *str, const char *suffix)
{
    size_t str_len = strlen(str);
    size_t suf_len = strlen(suffix);
    if (suf_len > str_len)
    {
        return false;
    }

    return memcmp(str + (str_len - suf_len), suffix, suf_len) == 0;
}

static bool file_exists(const char *path)
{
    struct stat st = {};
    return stat(path, &st) == 0;
}

static bool cmd_in_path(const char *name)
{
    if (name == nullptr || name[0] == '\0')
    {
        return false;
    }
    if (strchr(name, '/') != nullptr)
    {
        return access(name, X_OK) == 0;
    }
    const char *path_env = getenv("PATH");
    if (path_env == nullptr || path_env[0] == '\0')
    {
        return false;
    }

    const char *p = path_env;
    while (*p != '\0')
    {
        const char *colon = strchr(p, ':');
        size_t      dlen  = colon != nullptr ? (size_t)(colon - p) : strlen(p);
        char        cand[MAX_PATH_LEN] = {};
        int         n                  = 0;
        if (dlen == 0)
        {
            n = snprintf(cand, sizeof(cand), "./%s", name);
        }
        else if (dlen >= sizeof(cand))
        {
            n = -1;
        }
        else
        {
            n = snprintf(cand, sizeof(cand), "%.*s/%s", (int)dlen, p, name);
        }
        if (n > 0 && (size_t)n < sizeof(cand) && access(cand, X_OK) == 0)
        {
            return true;
        }
        if (colon == nullptr)
        {
            break;
        }
        p = colon + 1;
    }
    return false;
}

static const char *resolve_cc(void)
{
    static const char *cached = nullptr;
    if (cached != nullptr)
    {
        return cached;
    }

    const char *env_cc = getenv("CC");
    if (env_cc != nullptr && env_cc[0] != '\0')
    {
        cached = env_cc;
        return cached;
    }

    cached = cmd_in_path("clang") ? "clang"
             : cmd_in_path("gcc") ? "gcc"
                                  : "clang";
    return cached;
}

static bool is_newer_than(const char *src_path, const char *dst_path)
{
    struct stat src_st = {};
    struct stat dst_st = {};

    if (stat(src_path, &src_st) != 0)
    {
        return false;
    }

    if (stat(dst_path, &dst_st) != 0)
    {
        return true;
    }

#if defined(__APPLE__) && \
    (!defined(_POSIX_C_SOURCE) || defined(_DARWIN_C_SOURCE))
    time_t src_sec  = src_st.st_mtimespec.tv_sec;
    long   src_nsec = src_st.st_mtimespec.tv_nsec;
    time_t dst_sec  = dst_st.st_mtimespec.tv_sec;
    long   dst_nsec = dst_st.st_mtimespec.tv_nsec;
#elif defined(_WIN32)
    time_t src_sec  = src_st.st_mtime;
    long   src_nsec = 0;
    time_t dst_sec  = dst_st.st_mtime;
    long   dst_nsec = 0;
#else
    time_t src_sec  = src_st.st_mtim.tv_sec;
    long   src_nsec = src_st.st_mtim.tv_nsec;
    time_t dst_sec  = dst_st.st_mtim.tv_sec;
    long   dst_nsec = dst_st.st_mtim.tv_nsec;
#endif

    if (src_sec != dst_sec)
    {
        return src_sec > dst_sec;
    }
    return src_nsec > dst_nsec;
}

static void ensure_dir(const char *path)
{
    if (mkdir(path, 0755) == 0)
    {
        return;
    }

    if (errno == EEXIST)
    {
        struct stat st = {};
        if (stat(path, &st) == 0 && S_ISDIR(st.st_mode))
        {
            return;
        }
        die("'%s' exists and is not a directory", path);
    }

    die("failed to create directory '%s': %s", path, strerror(errno));
}

static const char *mode_name(BuildMode mode)
{
    switch (mode)
    {
        case MODE_DEBUG:
            {
                return "debug";
            }
        case MODE_FAST:
            {
                return "fast";
            }
        case MODE_RELEASE:
            {
                return "release";
            }
    }

    return "debug";
}

// === command execution ===

static void cmd_push(Cmd *cmd, const char *arg)
{
    if (cmd->count + 1 >= MAX_CMD_ARGS)
    {
        die("command argument limit exceeded");
    }

    cmd->items[cmd->count++] = arg;
    cmd->items[cmd->count]   = nullptr;
}

static void cmd_push_common_flags(Cmd *cmd)
{
    cmd_push(cmd, "-std=c23");
    cmd_push(cmd, "-D_XOPEN_SOURCE=700");
#ifdef __APPLE__
    cmd_push(cmd, "-D_DARWIN_C_SOURCE");
#endif
#ifdef __FreeBSD__
    cmd_push(cmd, "-D__BSD_VISIBLE=1");
#endif
    cmd_push(cmd, "-Isrc");

    const char *prefix = getenv("PREFIX");
    if (prefix != nullptr && prefix[0] != '\0')
    {
        static char sys_inc[MAX_PATH_LEN] = {};
        int written = snprintf(sys_inc, sizeof(sys_inc), "%s/include", prefix);
        if (written > 0 && (size_t)written < sizeof(sys_inc))
        {
            cmd_push(cmd, "-isystem");
            cmd_push(cmd, sys_inc);
        }

        static char       arch_inc[MAX_PATH_LEN] = {};
        const char *const triplets[]             = {
#if defined(__aarch64__)
            "aarch64-linux-android",
            "aarch64-linux-gnu",
#elif defined(__arm__)
            "arm-linux-androideabi",
            "arm-linux-gnueabihf",
#elif defined(__x86_64__)
            "x86_64-linux-android",
            "x86_64-linux-gnu",
#elif defined(__i386__)
            "i686-linux-android",
            "i386-linux-gnu",
#elif defined(__riscv)
            "riscv64-linux-android",
            "riscv64-linux-gnu",
#else
            "aarch64-linux-android",
#endif
        };
        for (size_t ti = 0; ti < sizeof(triplets) / sizeof(triplets[0]); ti++)
        {
            int awritten = snprintf(
                arch_inc,
                sizeof(arch_inc),
                "%s/include/%s",
                prefix,
                triplets[ti]
            );
            if (awritten > 0 && (size_t)awritten < sizeof(arch_inc) &&
                file_exists(arch_inc))
            {
                cmd_push(cmd, "-isystem");
                cmd_push(cmd, arch_inc);
                break;
            }
        }
    }

    cmd_push(cmd, "-Wall");
    cmd_push(cmd, "-Wextra");
    cmd_push(cmd, "-Wpedantic");
    cmd_push(cmd, "-Wshadow");
    cmd_push(cmd, "-Wconversion");
    cmd_push(cmd, "-Wsign-conversion");
    cmd_push(cmd, "-Wundef");
    cmd_push(cmd, "-Wdouble-promotion");
    cmd_push(cmd, "-Wformat=2");
    cmd_push(cmd, "-fvisibility=hidden");
}

typedef struct
{
    bool enabled;
    char hdr_path[MAX_PATH_LEN];
    char inc_dir[MAX_PATH_LEN];
    char lib_dir[MAX_PATH_LEN];
    char lib_arg[MAX_PATH_LEN];
    bool is_path_arg;
} LibTccInfo;

static LibTccInfo detect_libtcc(void)
{
    LibTccInfo info = {};

    const char *disable = getenv("TINOC_NO_LIBTCC");
    if (disable != nullptr && disable[0] != '\0' && strcmp(disable, "0") != 0)
    {
        return info;
    }

    // 1. Vendored third_party/tinycc
    if (file_exists("third_party/tinycc/libtcc.h") &&
        file_exists("third_party/tinycc/libtcc.a"))
    {
        info.enabled     = true;
        info.is_path_arg = true;
        (void)snprintf(
            info.hdr_path,
            sizeof(info.hdr_path),
            "third_party/tinycc/libtcc.h"
        );
        (
            void
        )snprintf(info.inc_dir, sizeof(info.inc_dir), "third_party/tinycc");
        (void)snprintf(
            info.lib_arg,
            sizeof(info.lib_arg),
            "third_party/tinycc/libtcc.a"
        );
        return info;
    }

    // 2. Termux / custom $PREFIX
    const char *prefix = getenv("PREFIX");
    if (prefix != nullptr && prefix[0] != '\0')
    {
        char hdr[MAX_PATH_LEN]    = {};
        char stat_a[MAX_PATH_LEN] = {};
        char shar_s[MAX_PATH_LEN] = {};
        char shar_d[MAX_PATH_LEN] = {};
        int  n_hdr = snprintf(hdr, sizeof(hdr), "%s/include/libtcc.h", prefix);
        int n_sta = snprintf(stat_a, sizeof(stat_a), "%s/lib/libtcc.a", prefix);
        int n_shr =
            snprintf(shar_s, sizeof(shar_s), "%s/lib/libtcc.so", prefix);
        int n_dy =
            snprintf(shar_d, sizeof(shar_d), "%s/lib/libtcc.dylib", prefix);

        if (n_hdr > 0 && (size_t)n_hdr < sizeof(hdr) && n_sta > 0 &&
            (size_t)n_sta < sizeof(stat_a) && n_shr > 0 &&
            (size_t)n_shr < sizeof(shar_s) && n_dy > 0 &&
            (size_t)n_dy < sizeof(shar_d) && file_exists(hdr) &&
            (file_exists(stat_a) || file_exists(shar_s) || file_exists(shar_d)))
        {
            info.enabled = true;
            (void)snprintf(info.hdr_path, sizeof(info.hdr_path), "%s", hdr);
            (
                void
            )snprintf(info.inc_dir, sizeof(info.inc_dir), "%s/include", prefix);
            if (file_exists(stat_a))
            {
                int n_lib =
                    snprintf(info.lib_arg, sizeof(info.lib_arg), "%s", stat_a);
                if (n_lib < 0 || (size_t)n_lib >= sizeof(info.lib_arg))
                {
                    die("libtcc path too long: '%s'", stat_a);
                }
                info.is_path_arg = true;
            }
            else
            {
                (void)snprintf(
                    info.lib_dir,
                    sizeof(info.lib_dir),
                    "-L%s/lib",
                    prefix
                );
                (void)snprintf(info.lib_arg, sizeof(info.lib_arg), "-ltcc");
            }
            return info;
        }
    }

    // 3. Homebrew on Apple Silicon (/opt/homebrew)
    if (file_exists("/opt/homebrew/include/libtcc.h") &&
        (file_exists("/opt/homebrew/lib/libtcc.a") ||
         file_exists("/opt/homebrew/lib/libtcc.dylib") ||
         file_exists("/opt/homebrew/lib/libtcc.so")))
    {
        info.enabled = true;
        (void)snprintf(
            info.hdr_path,
            sizeof(info.hdr_path),
            "/opt/homebrew/include/libtcc.h"
        );
        (
            void
        )snprintf(info.inc_dir, sizeof(info.inc_dir), "/opt/homebrew/include");
        if (file_exists("/opt/homebrew/lib/libtcc.a"))
        {
            info.is_path_arg = true;
            (void)snprintf(
                info.lib_arg,
                sizeof(info.lib_arg),
                "/opt/homebrew/lib/libtcc.a"
            );
        }
        else
        {
            (void)snprintf(
                info.lib_dir,
                sizeof(info.lib_dir),
                "-L/opt/homebrew/lib"
            );
            (void)snprintf(info.lib_arg, sizeof(info.lib_arg), "-ltcc");
        }
        return info;
    }

    // 4. Standard Linux / macOS locations (keep header and library prefixes
    // paired)
    if (file_exists("/usr/include/libtcc.h") &&
        (file_exists("/usr/lib/libtcc.a") ||
         file_exists("/usr/lib/libtcc.so") ||
         file_exists("/usr/lib/libtcc.dylib") ||
         file_exists("/usr/lib64/libtcc.a") ||
         file_exists("/usr/lib64/libtcc.so") ||
         file_exists("/usr/lib/aarch64-linux-gnu/libtcc.a") ||
         file_exists("/usr/lib/aarch64-linux-gnu/libtcc.so") ||
         file_exists("/usr/lib/x86_64-linux-gnu/libtcc.a") ||
         file_exists("/usr/lib/x86_64-linux-gnu/libtcc.so")))
    {
        info.enabled = true;
        (void)snprintf(
            info.hdr_path,
            sizeof(info.hdr_path),
            "/usr/include/libtcc.h"
        );
        (void)snprintf(info.lib_arg, sizeof(info.lib_arg), "-ltcc");
        return info;
    }

    if (file_exists("/usr/local/include/libtcc.h") &&
        (file_exists("/usr/local/lib/libtcc.a") ||
         file_exists("/usr/local/lib/libtcc.so") ||
         file_exists("/usr/local/lib/libtcc.dylib")))
    {
        info.enabled = true;
        (void)snprintf(
            info.hdr_path,
            sizeof(info.hdr_path),
            "/usr/local/include/libtcc.h"
        );
        (
            void
        )snprintf(info.inc_dir, sizeof(info.inc_dir), "/usr/local/include");
        (void)snprintf(info.lib_dir, sizeof(info.lib_dir), "-L/usr/local/lib");
        (void)snprintf(info.lib_arg, sizeof(info.lib_arg), "-ltcc");
        return info;
    }

    return info;
}

static void cmd_push_tcc_compile_flags(Cmd *cmd, const LibTccInfo *tcc)
{
    if (!tcc->enabled)
    {
        return;
    }
    cmd_push(cmd, "-DTINOC_HAS_LIBTCC");
    if (tcc->inc_dir[0] != '\0')
    {
        cmd_push(cmd, "-isystem");
        cmd_push(cmd, tcc->inc_dir);
    }
}

static void cmd_push_tcc_link_flags(Cmd *cmd, const LibTccInfo *tcc)
{
    if (!tcc->enabled)
    {
        return;
    }
    if (tcc->lib_dir[0] != '\0')
    {
        cmd_push(cmd, tcc->lib_dir);
    }
    cmd_push(cmd, tcc->lib_arg);
#if defined(__linux__)
    cmd_push(cmd, "-ldl");
#endif
#if defined(__OpenBSD__) || defined(__FreeBSD__) || defined(__NetBSD__)
    cmd_push(cmd, "-lpthread");
#endif
}

static void cmd_push_mode_flags(Cmd *cmd, BuildMode mode)
{
    switch (mode)
    {
        case MODE_DEBUG:
            {
                cmd_push(cmd, "-O0");
                cmd_push(cmd, "-g3");
#if !defined(__CYGWIN__) && !defined(_WIN32) && !defined(__OpenBSD__)
                cmd_push(cmd, "-fsanitize=address,undefined");
#endif
                cmd_push(cmd, "-fno-omit-frame-pointer");
                break;
            }
        case MODE_FAST:
            {
                cmd_push(cmd, "-O1");
                cmd_push(cmd, "-g");
                break;
            }
        case MODE_RELEASE:
            {
                cmd_push(cmd, "-O3");
                cmd_push(cmd, "-DNDEBUG");
                cmd_push(cmd, "-ffunction-sections");
                cmd_push(cmd, "-fdata-sections");
                break;
            }
    }
}

static void cmd_push_link_flags(Cmd *cmd)
{
    size_t lib_count = sizeof(LINK_LIBS) / sizeof(LINK_LIBS[0]);
    for (size_t i = 0; i < lib_count; i++)
    {
        cmd_push(cmd, LINK_LIBS[i]);
    }

    const char *env_ldflags = getenv("LDFLAGS");
    if (env_ldflags == nullptr || env_ldflags[0] == '\0')
    {
        return;
    }

    static char ldflags_buf[1024] = {};
    size_t      len               = strlen(env_ldflags);
    if (len >= sizeof(ldflags_buf))
    {
        die("LDFLAGS environment variable too long");
    }

    memcpy(ldflags_buf, env_ldflags, len + 1);

    char *saveptr = nullptr;
    char *tok     = strtok_r(ldflags_buf, " \t\r\n", &saveptr);
    while (tok != nullptr)
    {
        cmd_push(cmd, tok);
        tok = strtok_r(nullptr, " \t\r\n", &saveptr);
    }
}

static bool cmd_run(const Cmd *cmd)
{
    if (cmd->count == 0)
    {
        die("cannot run empty command");
    }

    bool c = use_color(STDOUT_FILENO);
    (void)printf(
        "%s[build]%s%s",
        clr(c, "\033[36m"),
        clr(c, "\033[0m"),
        clr(c, "\033[2m")
    );
    for (size_t i = 0; i < cmd->count; i++)
    {
        (void)printf(" %s", cmd->items[i]);
    }
    (void)printf("%s\n", clr(c, "\033[0m"));
    (void)fflush(stdout);

#ifdef _WIN32
    intptr_t rc =
        _spawnvp(_P_WAIT, cmd->items[0], (const char *const *)cmd->items);
    if (rc < 0)
    {
        (void)fprintf(
            stderr,
            "[build] _spawnvp failed for '%s': %s\n",
            cmd->items[0],
            strerror(errno)
        );
        return false;
    }
    return rc == 0;
#else
    pid_t pid = fork();
    if (pid < 0)
    {
        die("fork failed: %s", strerror(errno));
    }

    if (pid == 0)
    {
        execvp(cmd->items[0], (char *const *)cmd->items);

        (void)fprintf(
            stderr,
            "[build] execvp failed for '%s': %s\n",
            cmd->items[0],
            strerror(errno)
        );
        _exit(127);
    }

    int status = 0;
    while (waitpid(pid, &status, 0) < 0)
    {
        if (errno != EINTR)
        {
            die("waitpid failed: %s", strerror(errno));
        }
    }

    if (WIFSIGNALED(status))
    {
        (void)fprintf(
            stderr,
            "[build] command '%s' terminated by signal %d\n",
            cmd->items[0],
            WTERMSIG(status)
        );
        return false;
    }

    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
#endif
}

// === atomic file writes & heap FileList ===

static FileList *filelist_alloc(void)
{
    FileList *fl = (FileList *)calloc(1, sizeof(FileList));
    if (fl == nullptr)
    {
        die("out of memory allocating file list");
    }
    return fl;
}

static FILE *open_atomic_tmp(const char *path, char *tmp_path, size_t tmp_cap)
{
    int n = snprintf(tmp_path, tmp_cap, "%s.tmp.XXXXXX", path);
    if (n < 0 || (size_t)n >= tmp_cap)
    {
        die("temporary path too long for '%s'", path);
    }
    int fd = mkstemp(tmp_path);
    if (fd < 0)
    {
        die("failed to create temporary file for '%s': %s",
            path,
            strerror(errno));
    }
    FILE *fp = fdopen(fd, "w");
    if (fp == nullptr)
    {
        int err = errno;
        (void)close(fd);
        (void)unlink(tmp_path);
        die("failed to open temporary file for '%s': %s", path, strerror(err));
    }
    return fp;
}

static void commit_atomic_tmp(FILE *fp, const char *tmp_path, const char *path)
{
    bool had_err   = ferror(fp) != 0;
    int  saved_err = errno;
    if (fclose(fp) != 0 && !had_err)
    {
        had_err   = true;
        saved_err = errno;
    }
    if (had_err)
    {
        (void)unlink(tmp_path);
        die("failed to write '%s': %s", path, strerror(saved_err));
    }
    if (rename(tmp_path, path) != 0)
    {
        int err = errno;
        (void)unlink(tmp_path);
        die("failed to replace '%s': %s", path, strerror(err));
    }
}

// === file discovery ===

static int cmp_paths(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

static void collect_files(const char *dir_path, const char *ext, FileList *out)
{
    DIR *dir = opendir(dir_path);
    if (dir == nullptr)
    {
        return;
    }

    struct dirent *entry = nullptr;
    for (;;)
    {
        errno = 0;
        entry = readdir(dir);
        if (entry == nullptr)
        {
            if (errno != 0)
            {
                int err = errno;
                (void)closedir(dir);
                die("failed to read directory '%s': %s",
                    dir_path,
                    strerror(err));
            }
            break;
        }

        if (entry->d_name[0] == '.')
        {
            continue;
        }

        if (!str_ends_with(entry->d_name, ext))
        {
            continue;
        }

        char cand[MAX_PATH_LEN] = {};
        int  written =
            snprintf(cand, sizeof(cand), "%s/%s", dir_path, entry->d_name);
        if (written < 0 || (size_t)written >= sizeof(cand))
        {
            (void)closedir(dir);
            die("file path too long in '%s'", dir_path);
        }

        struct stat st = {};
        if (stat(cand, &st) != 0 || !S_ISREG(st.st_mode))
        {
            continue;
        }

        if (out->count >= MAX_SRC_FILES)
        {
            (void)closedir(dir);
            die("too many files in '%s'", dir_path);
        }

        memcpy(out->paths[out->count], cand, (size_t)written + 1);
        out->count++;
    }

    (void)closedir(dir);

    if (out->count > 1)
    {
        qsort(out->paths, out->count, MAX_PATH_LEN, cmp_paths);
    }
}

// === compile_commands.json ===

static void write_json_escaped(FILE *fp, const char *s)
{
    (void)fputc('"', fp);
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++)
    {
        unsigned char c = *p;
        switch (c)
        {
            case '"':
                (void)fputs("\\\"", fp);
                break;
            case '\\':
                (void)fputs("\\\\", fp);
                break;
            case '\b':
                (void)fputs("\\b", fp);
                break;
            case '\f':
                (void)fputs("\\f", fp);
                break;
            case '\n':
                (void)fputs("\\n", fp);
                break;
            case '\r':
                (void)fputs("\\r", fp);
                break;
            case '\t':
                (void)fputs("\\t", fp);
                break;
            default:
                if (c < 0x20U)
                {
                    (void)fprintf(fp, "\\u00%02x", (unsigned int)c);
                }
                else
                {
                    (void)fputc((int)c, fp);
                }
                break;
        }
    }
    (void)fputc('"', fp);
}

static void write_compdb_entry(
    FILE       *fp,
    const char *cwd,
    const char *file,
    BuildMode   mode,
    bool       *first
)
{
    if (!*first)
    {
        (void)fprintf(fp, ",\n");
    }
    *first = false;

    static LibTccInfo tcc_compdb = {};
    static bool       tcc_inited = false;
    if (!tcc_inited)
    {
        tcc_compdb = detect_libtcc();
        tcc_inited = true;
    }

    Cmd cmd = {};
    cmd_push(&cmd, resolve_cc());
    cmd_push_common_flags(&cmd);
    if (strncmp(file, "src/", 4) == 0)
    {
        cmd_push_tcc_compile_flags(&cmd, &tcc_compdb);
    }
    cmd_push_mode_flags(&cmd, mode);
    cmd_push(&cmd, "-c");
    cmd_push(&cmd, file);

    (void)fprintf(fp, "  {\n");
    (void)fprintf(fp, "    \"directory\": ");
    write_json_escaped(fp, cwd);
    (void)fprintf(fp, ",\n    \"file\": ");
    write_json_escaped(fp, file);
    (void)fprintf(fp, ",\n    \"arguments\": [");

    for (size_t i = 0; i < cmd.count; i++)
    {
        if (i > 0)
        {
            (void)fputs(", ", fp);
        }
        write_json_escaped(fp, cmd.items[i]);
    }

    (void)fprintf(fp, "]\n");
    (void)fprintf(fp, "  }");
}

static void generate_compdb(BuildMode mode)
{
    char cwd[PATH_MAX] = {};
    if (getcwd(cwd, sizeof(cwd)) == nullptr)
    {
        die("getcwd failed: %s", strerror(errno));
    }

    FileList *c_files = filelist_alloc();
    collect_files("src", ".c", c_files);

    char  tmp_path[MAX_PATH_LEN] = {};
    FILE *fp = open_atomic_tmp(COMPDB_OUT, tmp_path, sizeof(tmp_path));

    bool first = true;
    (void)fprintf(fp, "[\n");

    if (file_exists(UNITY_FILE))
    {
        write_compdb_entry(fp, cwd, UNITY_FILE, mode, &first);
    }

    for (size_t i = 0; i < c_files->count; i++)
    {
        if (strcmp(c_files->paths[i], UNITY_FILE) == 0)
        {
            continue;
        }
        write_compdb_entry(fp, cwd, c_files->paths[i], mode, &first);
    }

    free(c_files);

    if (file_exists(TEST_FILE))
    {
        write_compdb_entry(fp, cwd, TEST_FILE, MODE_DEBUG, &first);
    }

    write_compdb_entry(fp, cwd, "build.c", MODE_FAST, &first);

    (void)fprintf(fp, "\n]\n");
    commit_atomic_tmp(fp, tmp_path, COMPDB_OUT);
}

// === whole-build cache ===

static bool
any_source_newer_depth(const char *dir_path, const char *target_path, int depth)
{
    if (depth > 64)
    {
        die("directory nesting too deep in '%s'", dir_path);
    }

    DIR *dir = opendir(dir_path);
    if (dir == nullptr)
    {
        return false;
    }

    FileList      *subdirs = nullptr;
    bool           newer   = false;
    struct dirent *entry   = nullptr;
    for (;;)
    {
        errno = 0;
        entry = readdir(dir);
        if (entry == nullptr)
        {
            if (errno != 0)
            {
                int err = errno;
                free(subdirs);
                (void)closedir(dir);
                die("failed to read directory '%s': %s",
                    dir_path,
                    strerror(err));
            }
            break;
        }

        if (entry->d_name[0] == '.')
        {
            continue;
        }

        char child_path[MAX_PATH_LEN] = {};
        int  written                  = snprintf(
            child_path,
            sizeof(child_path),
            "%s/%s",
            dir_path,
            entry->d_name
        );
        if (written < 0 || (size_t)written >= sizeof(child_path))
        {
            free(subdirs);
            (void)closedir(dir);
            die("path too long in '%s'", dir_path);
        }

        struct stat st = {};
        if (lstat(child_path, &st) != 0 || S_ISLNK(st.st_mode))
        {
            continue;
        }

        if (S_ISDIR(st.st_mode))
        {
            if (subdirs == nullptr)
            {
                subdirs = filelist_alloc();
            }
            if (subdirs->count >= MAX_SRC_FILES)
            {
                free(subdirs);
                (void)closedir(dir);
                die("too many subdirectories in '%s'", dir_path);
            }
            memcpy(
                subdirs->paths[subdirs->count],
                child_path,
                (size_t)written + 1
            );
            subdirs->count++;
            continue;
        }

        bool is_c_or_h = str_ends_with(entry->d_name, ".c") ||
                         str_ends_with(entry->d_name, ".h");
        if (is_c_or_h && is_newer_than(child_path, target_path))
        {
            newer = true;
            break;
        }
    }

    (void)closedir(dir);

    if (!newer && subdirs != nullptr)
    {
        for (size_t i = 0; i < subdirs->count; i++)
        {
            if (any_source_newer_depth(
                    subdirs->paths[i],
                    target_path,
                    depth + 1
                ))
            {
                newer = true;
                break;
            }
        }
    }

    free(subdirs);
    return newer;
}

static bool any_source_newer(const char *dir_path, const char *target_path)
{
    return any_source_newer_depth(dir_path, target_path, 0);
}

static bool matches_last_mode(BuildMode mode)
{
    FILE *fp = fopen(MODE_FILE, "r");
    if (fp == nullptr)
    {
        return false;
    }

    char buf[32] = {};
    bool ok      = fgets(buf, sizeof(buf), fp) != nullptr;
    (void)fclose(fp);

    if (!ok)
    {
        return false;
    }

    size_t nl = strcspn(buf, "\r\n");
    if (nl < sizeof(buf))
    {
        buf[nl] = '\0';
    }
    return strcmp(buf, mode_name(mode)) == 0;
}

static void write_last_mode(BuildMode mode)
{
    char  tmp_path[MAX_PATH_LEN] = {};
    FILE *fp = open_atomic_tmp(MODE_FILE, tmp_path, sizeof(tmp_path));
    (void)fprintf(fp, "%s\n", mode_name(mode));
    commit_atomic_tmp(fp, tmp_path, MODE_FILE);
}

static void format_build_stamp(
    BuildMode         mode,
    const LibTccInfo *tcc,
    char             *out,
    size_t            out_cap
)
{
    const char *cc        = resolve_cc();
    const char *prefix    = getenv("PREFIX");
    const char *ldflags   = getenv("LDFLAGS");
    const char *no_libtcc = getenv("TINOC_NO_LIBTCC");
    long long   tcc_mtime = 0;
    long long   tcc_size  = 0;
    long long   hdr_mtime = 0;
    long long   hdr_size  = 0;

    if (tcc->enabled && tcc->is_path_arg && tcc->lib_arg[0] != '\0')
    {
        struct stat st = {};
        if (stat(tcc->lib_arg, &st) == 0)
        {
            tcc_mtime = (long long)st.st_mtime;
            tcc_size  = (long long)st.st_size;
        }
    }
    if (tcc->enabled && tcc->hdr_path[0] != '\0')
    {
        struct stat st = {};
        if (stat(tcc->hdr_path, &st) == 0)
        {
            hdr_mtime = (long long)st.st_mtime;
            hdr_size  = (long long)st.st_size;
        }
    }

    int written = snprintf(
        out,
        out_cap,
        "mode=%s\ncc=%s\nprefix=%s\nldflags=%s\nno_libtcc=%s\n"
        "tcc=%d|%s|%s|%s|%lld|%lld|%s|%lld|%lld\n",
        mode_name(mode),
        cc != nullptr ? cc : "",
        prefix != nullptr ? prefix : "",
        ldflags != nullptr ? ldflags : "",
        no_libtcc != nullptr ? no_libtcc : "",
        tcc->enabled ? 1 : 0,
        tcc->enabled ? tcc->inc_dir : "",
        tcc->enabled ? tcc->lib_dir : "",
        tcc->enabled ? tcc->lib_arg : "",
        tcc_mtime,
        tcc_size,
        tcc->enabled ? tcc->hdr_path : "",
        hdr_mtime,
        hdr_size
    );
    if (written < 0 || (size_t)written >= out_cap)
    {
        die("build stamp exceeds buffer capacity (%zu bytes)", out_cap);
    }
}

static bool matches_build_stamp(BuildMode mode, const LibTccInfo *tcc)
{
    FILE *fp = fopen(STAMP_FILE, "r");
    if (fp == nullptr)
    {
        return false;
    }

    char   stored[4096] = {};
    size_t n            = fread(stored, 1, sizeof(stored) - 1, fp);
    (void)fclose(fp);
    stored[n] = '\0';

    char expected[4096] = {};
    format_build_stamp(mode, tcc, expected, sizeof(expected));
    return strcmp(stored, expected) == 0;
}

static void write_build_stamp(BuildMode mode, const LibTccInfo *tcc)
{
    char stamp[4096] = {};
    format_build_stamp(mode, tcc, stamp, sizeof(stamp));

    char  tmp_path[MAX_PATH_LEN] = {};
    FILE *fp = open_atomic_tmp(STAMP_FILE, tmp_path, sizeof(tmp_path));
    (void)fputs(stamp, fp);
    commit_atomic_tmp(fp, tmp_path, STAMP_FILE);
}

static bool is_build_up_to_date(BuildMode mode, const LibTccInfo *tcc)
{
    if (!file_exists(OUT_BIN))
    {
        return false;
    }

    if (!matches_last_mode(mode))
    {
        return false;
    }

    if (!matches_build_stamp(mode, tcc))
    {
        return false;
    }

    if (is_newer_than("build.c", OUT_BIN))
    {
        return false;
    }

    if (any_source_newer("src", OUT_BIN))
    {
        return false;
    }

    if (tcc->enabled && tcc->hdr_path[0] != '\0' &&
        is_newer_than(tcc->hdr_path, OUT_BIN))
    {
        return false;
    }

    if (tcc->enabled && tcc->is_path_arg && tcc->lib_arg[0] != '\0' &&
        is_newer_than(tcc->lib_arg, OUT_BIN))
    {
        return false;
    }

    return true;
}

// === build actions ===

static void rebuild_self(int argc, char **argv)
{
    if (argc < 1 || argv == nullptr || argv[0] == nullptr ||
        argv[0][0] == '\0' || getenv("TINOC_BUILD_REEXECED") != nullptr)
    {
        return;
    }
    const char *bin_path = argv[0];
    if (strchr(bin_path, '/') == nullptr)
    {
        return;
    }
    if (!file_exists(bin_path) || !is_newer_than("build.c", bin_path))
    {
        return;
    }

    bool c = use_color(STDOUT_FILENO);
    (void)printf(
        "%s[build]%s %s▸%s build.c changed, rebuilding...\n",
        clr(c, "\033[36m"),
        clr(c, "\033[0m"),
        clr(c, "\033[33m"),
        clr(c, "\033[0m")
    );

#ifdef _WIN32
    (void)bin_path;
    (void)argv;
    return;
#else
    char tmp_bin[MAX_PATH_LEN] = {};
    int  tmp_n = snprintf(tmp_bin, sizeof(tmp_bin), "%s.tmp.XXXXXX", bin_path);
    if (tmp_n < 0 || (size_t)tmp_n >= sizeof(tmp_bin))
    {
        die("temporary binary path too long for '%s'", bin_path);
    }
    int tmp_fd = mkstemp(tmp_bin);
    if (tmp_fd < 0)
    {
        die("failed to create temporary binary near '%s': %s",
            bin_path,
            strerror(errno));
    }
    (void)close(tmp_fd);

    Cmd cmd = {};
    cmd_push(&cmd, resolve_cc());
    cmd_push_common_flags(&cmd);
    cmd_push(&cmd, "-O1");
    cmd_push(&cmd, "build.c");
    cmd_push(&cmd, "-o");
    cmd_push(&cmd, tmp_bin);

    if (!cmd_run(&cmd))
    {
        (void)unlink(tmp_bin);
        die("failed to rebuild build.c");
    }

    if (chmod(tmp_bin, 0755) != 0)
    {
        (void)unlink(tmp_bin);
        die("failed to chmod '%s': %s", tmp_bin, strerror(errno));
    }

    if (rename(tmp_bin, bin_path) != 0)
    {
        (void)unlink(tmp_bin);
        die("failed to replace '%s': %s", bin_path, strerror(errno));
    }

    (void)setenv("TINOC_BUILD_REEXECED", "1", 1);
    execv(bin_path, argv);
    die("failed to restart '%s': %s", bin_path, strerror(errno));
#endif
}

static bool build_unity(BuildMode mode, bool force)
{
    if (!file_exists(UNITY_FILE))
    {
        die("missing '%s'", UNITY_FILE);
    }

    ensure_dir(BUILD_DIR);

    LibTccInfo tcc = detect_libtcc();

    if (!force && is_build_up_to_date(mode, &tcc))
    {
        if (!file_exists(COMPDB_OUT))
        {
            generate_compdb(mode);
        }
        bool c = use_color(STDOUT_FILENO);
        (void)printf(
            "%s[build]%s %s✓%s up to date (%s)\n",
            clr(c, "\033[36m"),
            clr(c, "\033[0m"),
            clr(c, "\033[32m"),
            clr(c, "\033[0m"),
            mode_name(mode)
        );

        return true;
    }

    generate_compdb(mode);

    Cmd cmd = {};
    cmd_push(&cmd, resolve_cc());
    cmd_push_common_flags(&cmd);
    cmd_push_tcc_compile_flags(&cmd, &tcc);
    cmd_push_mode_flags(&cmd, mode);
    cmd_push(&cmd, UNITY_FILE);
    cmd_push(&cmd, "-o");
    cmd_push(&cmd, OUT_BIN);
    cmd_push_link_flags(&cmd);
    cmd_push_tcc_link_flags(&cmd, &tcc);
    if (mode == MODE_RELEASE)
    {
#if defined(__APPLE__)
        cmd_push(&cmd, "-Wl,-dead_strip");
#else
        cmd_push(&cmd, "-Wl,--gc-sections");
        const char *no_strip = getenv("TINOC_NO_STRIP");
        if (no_strip == nullptr || no_strip[0] == '\0' ||
            strcmp(no_strip, "0") == 0)
        {
            cmd_push(&cmd, "-Wl,-s");
        }
#endif
    }

    if (!cmd_run(&cmd))
    {
        return false;
    }

    write_last_mode(mode);
    write_build_stamp(mode, &tcc);
    return true;
}

static int cmd_debug(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    return build_unity(MODE_DEBUG, false) ? 0 : 1;
}

static int cmd_fast(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    return build_unity(MODE_FAST, false) ? 0 : 1;
}

static int cmd_release(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    return build_unity(MODE_RELEASE, false) ? 0 : 1;
}

static int cmd_rebuild(int argc, char **argv)
{
    BuildMode   mode     = MODE_DEBUG;
    const char *mode_arg = argc > 2 ? argv[2] : "debug";

    if (strcmp(mode_arg, "fast") == 0)
    {
        mode = MODE_FAST;
    }
    else if (strcmp(mode_arg, "release") == 0)
    {
        mode = MODE_RELEASE;
    }
    else if (strcmp(mode_arg, "debug") != 0)
    {
        die("unknown mode for rebuild: '%s'", mode_arg);
    }

    return build_unity(mode, true) ? 0 : 1;
}

static int cmd_run_tinoc(int argc, char **argv)
{
    if (!build_unity(MODE_DEBUG, false))
    {
        return 1;
    }

    int start_idx = 2;
    if (start_idx < argc && strcmp(argv[start_idx], "--") == 0)
    {
        start_idx++;
    }

    Cmd run_cmd = {};
    cmd_push(&run_cmd, OUT_BIN);
    for (int i = start_idx; i < argc; i++)
    {
        cmd_push(&run_cmd, argv[i]);
    }

    return cmd_run(&run_cmd) ? 0 : 1;
}

static int cmd_check(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    FileList *c_files = filelist_alloc();
    collect_files("src", ".c", c_files);

    bool   all_ok  = true;
    size_t checked = 0;

    for (size_t i = 0; i < c_files->count; i++)
    {
        if (strcmp(c_files->paths[i], UNITY_FILE) == 0)
        {
            continue;
        }

        LibTccInfo tcc = detect_libtcc();

        Cmd cmd = {};
        cmd_push(&cmd, resolve_cc());
        cmd_push_common_flags(&cmd);
        cmd_push_tcc_compile_flags(&cmd, &tcc);
        cmd_push(&cmd, "-fsyntax-only");
        cmd_push(&cmd, c_files->paths[i]);

        if (!cmd_run(&cmd))
        {
            all_ok = false;
        }
        checked++;
    }

    free(c_files);
    (void)printf("[build] checked %zu standalone unit(s)\n", checked);
    return all_ok ? 0 : 1;
}

static int cmd_test(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    if (!file_exists(TEST_FILE))
    {
        die("missing '%s'", TEST_FILE);
    }

    ensure_dir(BUILD_DIR);
    generate_compdb(MODE_DEBUG);

    Cmd build_cmd = {};
    cmd_push(&build_cmd, resolve_cc());
    cmd_push_common_flags(&build_cmd);
    cmd_push_mode_flags(&build_cmd, MODE_DEBUG);
    cmd_push(&build_cmd, TEST_FILE);
    cmd_push(&build_cmd, "-o");
    cmd_push(&build_cmd, TEST_BIN);
    cmd_push_link_flags(&build_cmd);

    if (!cmd_run(&build_cmd))
    {
        return 1;
    }

    Cmd run_cmd = {};
    cmd_push(&run_cmd, TEST_BIN);
    return cmd_run(&run_cmd) ? 0 : 1;
}

static int cmd_fmt(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    FileList *c_files = filelist_alloc();
    FileList *h_files = filelist_alloc();
    collect_files("src", ".c", c_files);
    collect_files("src", ".h", h_files);

    Cmd cmd = {};
    cmd_push(&cmd, "clang-format");
    cmd_push(&cmd, "-i");
    cmd_push(&cmd, "build.c");

    if (file_exists(TEST_FILE))
    {
        cmd_push(&cmd, TEST_FILE);
    }

    for (size_t i = 0; i < h_files->count; i++)
    {
        cmd_push(&cmd, h_files->paths[i]);
    }

    for (size_t i = 0; i < c_files->count; i++)
    {
        cmd_push(&cmd, c_files->paths[i]);
    }

    bool ok = cmd_run(&cmd);
    free(h_files);
    free(c_files);
    return ok ? 0 : 1;
}

static int cmd_tidy(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    generate_compdb(MODE_DEBUG);

    Cmd cmd = {};
    cmd_push(&cmd, "clang-tidy");
    cmd_push(&cmd, "-p");
    cmd_push(&cmd, ".");
    cmd_push(&cmd, "build.c");

    if (file_exists(TEST_FILE))
    {
        cmd_push(&cmd, TEST_FILE);
    }

    FileList *c_files = nullptr;
    if (file_exists(UNITY_FILE))
    {
        cmd_push(&cmd, UNITY_FILE);
    }
    else
    {
        c_files = filelist_alloc();
        collect_files("src", ".c", c_files);
        for (size_t i = 0; i < c_files->count; i++)
        {
            cmd_push(&cmd, c_files->paths[i]);
        }
    }

    bool ok = cmd_run(&cmd);
    free(c_files);
    return ok ? 0 : 1;
}

static int cmd_compdb(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    generate_compdb(MODE_DEBUG);
    (void)printf("[build] wrote %s\n", COMPDB_OUT);
    return 0;
}

static int cmd_clean(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    if (file_exists(OUT_BIN) && unlink(OUT_BIN) == 0)
    {
        (void)printf("[build] removed %s\n", OUT_BIN);
    }

    if (file_exists(TEST_BIN) && unlink(TEST_BIN) == 0)
    {
        (void)printf("[build] removed %s\n", TEST_BIN);
    }

    if (file_exists(MODE_FILE) && unlink(MODE_FILE) == 0)
    {
        (void)printf("[build] removed %s\n", MODE_FILE);
    }

    if (file_exists(STAMP_FILE) && unlink(STAMP_FILE) == 0)
    {
        (void)printf("[build] removed %s\n", STAMP_FILE);
    }

    if (file_exists(COMPDB_OUT) && unlink(COMPDB_OUT) == 0)
    {
        (void)printf("[build] removed %s\n", COMPDB_OUT);
    }

    if (file_exists(BUILD_DIR) && rmdir(BUILD_DIR) == 0)
    {
        (void)printf("[build] removed %s/\n", BUILD_DIR);
    }

    return 0;
}

static int cmd_help(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    (void)printf(
        "Usage: ./build [command]\n\n"
        "Commands:\n"
        "  debug     Build with ASan + UBSan and debug symbols (default)\n"
        "  fast      Build with -O1 and debug symbols (no sanitizers)\n"
        "  release   Build optimized binary with -O3 and -DNDEBUG\n"
        "  rebuild   Force full rebuild (optional: debug|fast|release)\n"
        "  run       Build debug binary and run it (forwards extra args)\n"
        "  test      Build and run core data-structure tests\n"
        "  check     Syntax-check every .c file standalone\n"
        "  fmt       Format build.c and all src/ files with clang-format\n"
        "  tidy      Run clang-tidy with compile_commands.json\n"
        "  compdb    Regenerate compile_commands.json for clangd\n"
        "  clean     Remove build artifacts and compile_commands.json\n"
    );
    return 0;
}

// === entry point ===

static const Subcommand SUBCOMMANDS[] = {
    { "debug", cmd_debug },     { "fast", cmd_fast },
    { "release", cmd_release }, { "rebuild", cmd_rebuild },
    { "run", cmd_run_tinoc },   { "test", cmd_test },
    { "check", cmd_check },     { "fmt", cmd_fmt },
    { "tidy", cmd_tidy },       { "compdb", cmd_compdb },
    { "clean", cmd_clean },     { "help", cmd_help },
    { "--help", cmd_help },
};

int main(int argc, char **argv)
{
    rebuild_self(argc, argv);

    const char *subcmd = argc > 1 ? argv[1] : "debug";
    size_t      count  = sizeof(SUBCOMMANDS) / sizeof(SUBCOMMANDS[0]);

    for (size_t i = 0; i < count; i++)
    {
        if (strcmp(subcmd, SUBCOMMANDS[i].name) == 0)
        {
            return SUBCOMMANDS[i].fn(argc, argv);
        }
    }

    (void)fprintf(stderr, "[build] unknown command: '%s'\n", subcmd);
    (void)cmd_help(argc, argv);
    return 1;
}
