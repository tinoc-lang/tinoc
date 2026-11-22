#pragma once

#include "arena.h"
#include "parser.h"
#include "types.h"

// Emits a complete C source program for `procs` into `arena`.
Str codegen(Arena *arena, const Program *prog);
