#pragma once

#include "arena.h"
#include "parser.h"
#include "types.h"

typedef struct
{
    bool test_mode;     // true for `tinoc test`: skip user `main`, emit harness
    bool test_all_mods; // include `#test` procs from imported modules
    Str  test_suite_name; // Display path shown in `tinoc[TEST]: <suite>`
    Str  test_filter;     // Optional substring filter on test name
    bool use_color;       // Emit ANSI colors matching Tinoc CLI theme
} CodegenOpts;

// Emits a complete C source program for `prog` into `arena`.
// Marks reachable procedures (`fn->is_live`) starting from entry roots
// (`main`, `#export`, or `#test` roots in `test_mode`) and global initializers.
void mark_live_program(Arena *arena, Program *prog, CodegenOpts opts);

Str codegen(Arena *arena, const Program *prog);
Str codegen_with_opts(Arena *arena, const Program *prog, CodegenOpts opts);
