#pragma once

#include "types.h"

typedef enum
{
    DIAG_LEX,
    DIAG_PARSE,
    DIAG_SEMA,
    DIAG_TYPE,
    DIAG_CODEGEN,
    DIAG_BUILD,
} DiagStage;

typedef struct
{
    const char *loc;
    u32         len;
} Span;

typedef struct
{
    DiagStage   stage;
    const char *title;   // Optional header message (falls back to primary_msg)
    Span        primary; // Red ^^^^ span
    const char *primary_msg;   // Inline label next to ^^^^
    Span        secondary;     // Optional cyan ───┬─ span (len == 0 if unused)
    const char *secondary_msg; // Label on ╰── connector
    const char *found;         // Optional "found:" text
    const char *expected;      // Optional "expected:" text
    const char *note;          // Optional "note:" text
    const char *help;          // Optional "help:" actionable guidance
    u32         fix_line;      // Optional 1-based line number (0 = auto)
    Span        fix_span;      // Optional span to derive fix_line from
    const char *fix_text;      // Optional patched source line under "fix:"
} Diag;

// Sets the active source file path and buffer for diagnostic rendering.
void diag_set_source(const char *path, const char *source);

// Creates a Span from a source pointer and byte length.
NODISCARD Span span_make(const char *loc, u32 len);

// Creates a Span covering from `start` through the end of `end`.
NODISCARD Span span_join(Span start, Span end);

// Emits a full structured diagnostic to stderr and exits with status 1.
NORETURN void diag_emit(const Diag *diag);

// Convenience single-span diagnostic emitter.
NORETURN [[gnu::format(printf, 3, 4)]]
void diag_error(DiagStage stage, Span span, const char *fmt, ...);

// Convenience location-less diagnostic emitter.
NORETURN [[gnu::format(printf, 2, 3)]]
void diag_fatal(DiagStage stage, const char *fmt, ...);

// Case-insensitive Levenshtein distance (returns max_dist + 1 if exceeded).
NODISCARD u32 diag_edit_distance(Str a, Str b, u32 max_dist);

// Returns the closest C-string candidate within max_dist, or nullptr.
NODISCARD const char *diag_find_closest_cstr(
    Str                needle,
    const char *const *candidates,
    usize              count,
    u32                max_dist
);
