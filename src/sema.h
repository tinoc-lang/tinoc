#pragma once

#include "arena.h"
#include "parser.h"

// Runs semantic analysis and type checking on the procedure list.
// Fills `ty` / `ret_ty` fields and reports errors via the diagnostic system.
// On success the AST is fully typed and ready for codegen.
// Runs semantic analysis, global dependency/cycle resolution, and type
// checking. Reorders `prog->globals` into topological order so codegen emits
// valid C.
void    sema_analyze(Arena *arena, Program *prog);
Program sema_analyze_modules(Arena *arena, Module *entry_mod);
