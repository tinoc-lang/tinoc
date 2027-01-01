// diag.h — Structured compiler diagnostics (error/warning spans, notes,
// fix hints, multi-error collection for LSP, and typo suggestions).

#pragma once

#include <setjmp.h>
#include <stdio.h>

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

typedef enum
{
    DIAG_SEV_ERROR = 1,
    DIAG_SEV_WARN  = 2,
    DIAG_SEV_INFO  = 3,
    DIAG_SEV_HINT  = 4,
} DiagSeverity;

typedef enum
{
    DIAG_TAG_NONE        = 0,
    DIAG_TAG_UNNECESSARY = 1,
    DIAG_TAG_DEPRECATED  = 2,
} DiagTag;

typedef struct
{
    const char *loc;
    u32         len;
} Span;

typedef struct
{
    DiagStage    stage;
    DiagSeverity severity; // 0 defaults to DIAG_SEV_ERROR
    u32          tags;     // Bitmask of DiagTag (0 = DIAG_TAG_NONE)
    const char  *code;     // Optional diagnostic code (e.g. "W001")
    const char  *title;   // Optional header message (falls back to primary_msg)
    Span         primary; // Red ^^^^ span
    const char  *primary_msg;   // Inline label next to ^^^^
    Span         secondary;     // Optional cyan ───┬─ span (len == 0 if unused)
    const char  *secondary_msg; // Label on ╰── connector
    const char  *found;         // Optional "found:" text
    const char  *expected;      // Optional "expected:" text
    const char  *note;          // Optional "note:" text
    const char  *help;          // Optional "help:" actionable guidance
    u32          fix_line;      // Optional 1-based line number (0 = auto)
    Span         fix_span;      // Optional span to derive fix_line from
    const char  *fix_text;      // Optional patched source line under "fix:"
} Diag;

typedef struct
{
    bool         has_error;
    bool         has_span;
    DiagStage    stage;
    DiagSeverity severity;
    u32          tags;
    char         code[32];
    u32          line;     // 0-based LSP line
    u32          col;      // 0-based UTF-16 column
    u32          end_line; // 0-based LSP end line
    u32          end_col;  // 0-based UTF-16 end column
    char         path[512];
    char         title[256];
    char         primary_msg[512];
    char         found[256];
    char         expected[256];
    char         note[512];
    char         help[512];
    char         message[1024];
    bool         has_secondary;
    u32          sec_line;     // 0-based LSP secondary line
    u32          sec_col;      // 0-based UTF-16 secondary column
    u32          sec_end_line; // 0-based LSP secondary end line
    u32          sec_end_col;  // 0-based UTF-16 secondary end column
    char         sec_path[512];
    char         sec_message[512];
    bool         has_fix;
    u32          fix_line; // 0-based LSP line for fix_text replacement
    char         fix_text[512];
} DiagCapture;

// Sets the active source file path and buffer for diagnostic rendering.
void diag_set_source(const char *path, const char *source);

// Clears registered source file buffers (used between LSP check cycles).
void diag_reset_files(void);

// Removes a single registered source buffer from diag_files[] (freeing its line
// table).
void diag_unregister_source(const char *source);

typedef struct
{
    bool        ok;
    const char *path;
    u32         line;     // 0-based LSP line
    u32         col;      // 0-based UTF-16 column
    u32         end_line; // 0-based LSP end line
    u32         end_col;  // 0-based UTF-16 end column
} SpanLoc;

// Resolves a source Span to its file path and 0-based UTF-16 LSP range.
NODISCARD SpanLoc diag_locate_span(Span sp);

enum
{
    MAX_DIAG_CAPTURES = 64,
};

typedef struct
{
    DiagCapture *items;
    usize        count;
    usize        cap;
    bool         truncated;
} DiagList;

// Releases heap storage owned by `list` and resets it to empty.
void diag_list_free(DiagList *list);

// Resets `list->count` to 0 while keeping allocated capacity for reuse.
void diag_list_clear(DiagList *list);

// Installs/clears a non-exiting diagnostic trap for LSP mode.
void diag_trap_begin(jmp_buf *env, DiagCapture *out);
void diag_trap_end(void);

// Multi-error diagnostic collector (used by LSP and CLI error recovery).
void  diag_collect_begin(DiagList *out);
void  diag_collect_end(void);
bool  diag_is_collecting(void);
usize diag_error_count_get(void);
void  diag_error_count_reset(void);

// Temporarily suppresses diagnostic recording and error counting (used when
// indexing uninstantiated generic templates for LSP).
void diag_suppress_begin(void);
void diag_suppress_end(void);
bool diag_is_suppressed(void);

// Nested error-recovery jump targets for parser/sema multi-error passes.
bool diag_recover_push(jmp_buf *env);
void diag_recover_pop(void);

// Creates a Span from a source pointer and byte length.
NODISCARD Span span_make(const char *loc, u32 len);

// Creates a Span covering from `start` through the end of `end`.
NODISCARD Span span_join(Span start, Span end);

// Emits a full structured diagnostic to stderr and exits with status 1.
NORETURN void diag_emit(const Diag *diag);

// Records a non-fatal diagnostic into the active DiagList when collecting
// without longjmping or incrementing the fatal error count.
void diag_emit_soft(const Diag *diag);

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

// Structured JSON formatting helpers for CLI `--json` output.
const char *diag_stage_str(DiagStage stage);
const char *diag_severity_str(DiagSeverity sev);
void        diag_write_json_str(FILE *out, const char *s);
void        diag_write_json_str_n(FILE *out, const char *s, usize len);
void        diag_print_json_items(FILE *out, const DiagList *list);
void        diag_print_json_list(
           FILE           *out,
           const char     *command,
           const char     *file,
           const DiagList *list,
           bool            ok
       );
