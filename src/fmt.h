// fmt.h — Tinoc source code formatter styles (`modern`, `classic`) and
// `tinoc_format_source` entry point.

#pragma once

#include "arena.h"
#include "types.h"

typedef enum
{
    FMT_MODERN = 0, // Rust/Zig style: `{` on same line, `} else {`
    FMT_CLASSIC,    // Allman/C style: `{` and `else` on new lines
} FmtStyle;

// Lexes, parses (syntax-checks), and formats Tinoc source into `arena`.
Str tinoc_format_source(
    Arena      *arena,
    const char *filename,
    const char *source,
    FmtStyle    style
);
