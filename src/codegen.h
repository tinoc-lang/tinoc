// codegen.h — C11/C23 code generator options (`CodegenOpts`), dead-code
// liveness marking, and codegen entry points.

#pragma once

#include "arena.h"
#include "parser.h"
#include "types.h"

typedef struct
{
    bool test_mode; // true for `tinoc test`: skip user `main`, emit test runner
    bool lib_mode;  // true for library builds (.a/.so): omit `main`, export
                    // `#export`
    bool test_all_mods; // include `#test` procs from imported non-std modules
    bool test_include_std; // include `#test` procs from imported std modules
    bool test_only_fail;   // only print failing `#test` cases
    Str  test_suite_name;  // Display path shown in `tinoc[TEST]: <suite>`
    Str  test_filter;      // Optional substring filter on test name
    bool use_color;        // Emit ANSI colors matching Tinoc CLI theme
} CodegenOpts;

// Emits a complete C source program for `prog` into `arena`.
// Marks reachable procedures (`fn->is_live`) starting from entry roots
// (`main`, `#export`, or `#test` roots in `test_mode`) and global initializers.
void mark_live_program(Arena *arena, Program *prog, CodegenOpts opts);

// Emits C source code for `prog` with default options.
Str codegen(Arena *arena, const Program *prog);

// Emits C source code for `prog` using explicit `opts` (e.g. test mode).
Str codegen_with_opts(Arena *arena, const Program *prog, CodegenOpts opts);

// Emits a C11 header (.h) declaring all `#export` procedures and their
// referenced ABI types (`struct`, `union`, `enum`, `str_t`, slices).
Str codegen_emit_header(Arena *arena, const Program *prog, Str guard_name);
