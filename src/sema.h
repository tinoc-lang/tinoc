#pragma once

#include "arena.h"
#include "parser.h"

// Runs semantic analysis and type checking on the procedure list.
// Fills `ty` / `ret_ty` fields and reports errors via the diagnostic system.
// On success the AST is fully typed and ready for codegen.
void sema_analyze(Arena *arena, Proc *procs);
