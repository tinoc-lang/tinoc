// term.h — Minimal ANSI terminal color codes and TTY / `NO_COLOR` checks.

#pragma once

#include "types.h"
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

// === minimal ansi sequences ===

#define ANSI_RESET  "\033[0m"
#define ANSI_BOLD   "\033[1m"
#define ANSI_DIM    "\033[2m"
#define ANSI_RED    "\033[31m"
#define ANSI_GREEN  "\033[32m"
#define ANSI_YELLOW "\033[33m"
#define ANSI_CYAN   "\033[36m"

// Returns true if `fd` is a TTY and colors are not disabled by `NO_COLOR` or
// `TERM=dumb`.
NODISCARD static inline bool term_has_color(int fd)
{
    const char *no_color = getenv("NO_COLOR");
    if (no_color != nullptr && no_color[0] != '\0')
    {
        return false;
    }

    const char *term = getenv("TERM");
    if (term != nullptr && strcmp(term, "dumb") == 0)
    {
        return false;
    }

#ifdef _WIN32
    return _isatty(fd) != 0;
#else
    return isatty(fd) != 0;
#endif
}

// Returns `code` when `enabled` is true, or an empty string otherwise.
NODISCARD static inline const char *term_code(bool enabled, const char *code)
{
    return enabled ? code : "";
}
